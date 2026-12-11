#include "ai/coordinator/unifiedteamvalue.h"
#include "ai/coordinator/bundlebuilder.h"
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
#include <utility>

namespace Coordinator
{
    namespace
    {
        constexpr int DEFAULT_FERRY_CAP_PTS = UNIT_HP_STEPS * 2;
        constexpr int UNLOAD_DELAY_SAME_TURN_REFRESH = 0;
        constexpr int UNLOAD_DELAY_NEXT_TURN = 1;
        constexpr std::size_t TRANSPORT_MEMO_INITIAL_BUCKETS = 128;
        constexpr std::size_t UNLOAD_DROP_INITIAL_BUCKETS = 64;
        constexpr std::size_t EMBARK_REDUCE_INITIAL_BUCKETS = 128;
        constexpr std::size_t WORKER_SIDE_CACHE_MAX_ENTRIES = 65536;
        constexpr std::int64_t TRANSPORT_CACHE_HIT_WORK = 1;
        constexpr int NO_VIRTUAL_SPAWN = -1;
        constexpr int ADJACENT_DIR_COUNT = static_cast<int>(ENTRY_DIRECTIONS.size());

        struct EmbarkReduceKey
        {
            int trKi{NO_UNIT};
            TilePoint trPos{INVALID_TILE};
            int passGrid{0};
            TilePoint passPos{INVALID_TILE};
            int passMove{1};
            int unloadDelay{1};
            int horizon{1};
            int virtualSpawnOffset{NO_VIRTUAL_SPAWN};
            int trStartTurn{0};

            friend bool operator==(const EmbarkReduceKey &, const EmbarkReduceKey &) = default;
        };

        struct EmbarkReduceKeyHash
        {
            std::size_t operator()(const EmbarkReduceKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.trKi);
                h = hashCombine(h, static_cast<std::size_t>(k.trPos.x));
                h = hashCombine(h, static_cast<std::size_t>(k.trPos.y));
                h = hashCombine(h, static_cast<std::size_t>(k.passGrid));
                h = hashCombine(h, static_cast<std::size_t>(k.passPos.x));
                h = hashCombine(h, static_cast<std::size_t>(k.passPos.y));
                h = hashCombine(h, static_cast<std::size_t>(k.passMove));
                h = hashCombine(h, static_cast<std::size_t>(k.unloadDelay));
                h = hashCombine(h, static_cast<std::size_t>(k.horizon));
                h = hashCombine(h, static_cast<std::size_t>(k.virtualSpawnOffset));
                h = hashCombine(h, static_cast<std::size_t>(k.trStartTurn));
                return h;
            }
        };

        struct ReducedDropEntry
        {
            std::size_t dropIdx{0};
            std::size_t embIdx{0};
            int actTurn{UNIFIED_UNREACHABLE_COST};
            int tLoad{0};
            int sailDist{UNIFIED_UNREACHABLE_COST};
            int trDist{UNIFIED_UNREACHABLE_COST};
        };

        struct InterceptAttacker
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            MilliFunds cost{0};
            int grid{0};
            int move{0};
            int minR{1};
            int maxR{1};
            bool spentTurn0{false};
            bool enemy{false};
        };

        struct InterceptHullKey
        {
            int targetKi{NO_UNIT};
            std::uint64_t hpBits{0};
            TilePoint tile{INVALID_TILE};
            int turns{1};
            bool applyOvermatch{false};

            friend bool operator==(const InterceptHullKey &, const InterceptHullKey &) = default;
        };

        struct InterceptHullKeyHash
        {
            std::size_t operator()(const InterceptHullKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.targetKi);
                h = hashCombine(h, static_cast<std::size_t>(k.hpBits));
                h = hashCombine(h, static_cast<std::size_t>(k.tile.x));
                h = hashCombine(h, static_cast<std::size_t>(k.tile.y));
                h = hashCombine(h, static_cast<std::size_t>(k.turns));
                return hashCombine(h, static_cast<std::size_t>(k.applyOvermatch));
            }
        };

        struct InterceptHullVal
        {
            double remHp{0.0};
            MilliFunds oppCtr{0};
            std::vector<int> spentAttackers;
            std::int64_t chargedWork{0};
            std::uint64_t evalStamp{0};
        };

        struct InterceptCargoKey
        {
            int targetKi{NO_UNIT};
            std::uint64_t hpBits{0};
            TilePoint tile{INVALID_TILE};
            TilePoint blockedAdj{INVALID_TILE};
            int turns{1};
            bool applyOvermatch{false};
            std::vector<int> spentAttackers;

            friend bool operator==(const InterceptCargoKey &, const InterceptCargoKey &) = default;
        };

        struct InterceptCargoKeyHash
        {
            std::size_t operator()(const InterceptCargoKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.targetKi);
                h = hashCombine(h, static_cast<std::size_t>(k.hpBits));
                h = hashCombine(h, static_cast<std::size_t>(k.tile.x));
                h = hashCombine(h, static_cast<std::size_t>(k.tile.y));
                h = hashCombine(h, static_cast<std::size_t>(k.blockedAdj.x));
                h = hashCombine(h, static_cast<std::size_t>(k.blockedAdj.y));
                h = hashCombine(h, static_cast<std::size_t>(k.turns));
                h = hashCombine(h, static_cast<std::size_t>(k.applyOvermatch));
                for (const int ki : k.spentAttackers)
                    h = hashCombine(h, static_cast<std::size_t>(ki));
                return h;
            }
        };

        struct InterceptCargoEmptyKey
        {
            int targetKi{NO_UNIT};
            std::uint64_t hpBits{0};
            TilePoint tile{INVALID_TILE};
            TilePoint blockedAdj{INVALID_TILE};
            int turns{1};
            bool applyOvermatch{false};

            friend bool operator==(const InterceptCargoEmptyKey &, const InterceptCargoEmptyKey &) = default;
        };

        struct InterceptCargoEmptyKeyHash
        {
            std::size_t operator()(const InterceptCargoEmptyKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.targetKi);
                h = hashCombine(h, static_cast<std::size_t>(k.hpBits));
                h = hashCombine(h, static_cast<std::size_t>(k.tile.x));
                h = hashCombine(h, static_cast<std::size_t>(k.tile.y));
                h = hashCombine(h, static_cast<std::size_t>(k.blockedAdj.x));
                h = hashCombine(h, static_cast<std::size_t>(k.blockedAdj.y));
                h = hashCombine(h, static_cast<std::size_t>(k.turns));
                return hashCombine(h, static_cast<std::size_t>(k.applyOvermatch));
            }
        };

        struct InterceptCargoVal
        {
            double remHp{0.0};
            MilliFunds oppCtr{0};
            std::vector<std::pair<int, double>> attPostHp;
            std::int64_t chargedWork{0};
            std::uint64_t evalStamp{0};
        };

        struct CapperDropFinishKey
        {
            TilePoint tile{INVALID_TILE};
            int arrT{1};
            int minFinish{1};
            int capKi{NO_UNIT};
            std::uint64_t capHpBits{0};
            int virtualTemplateIdx{NO_UNIT};
            int virtualCapTurns{1};
            qint32 transportOwnerId{NO_OWNER};
            bool isSilo{false};
            bool forEnemy{false};
            bool useConvoyPool{false};

            friend bool operator==(const CapperDropFinishKey &, const CapperDropFinishKey &) = default;
        };

        struct CapperDropFinishKeyHash
        {
            std::size_t operator()(const CapperDropFinishKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.tile.x);
                h = hashCombine(h, static_cast<std::size_t>(k.tile.y));
                h = hashCombine(h, static_cast<std::size_t>(k.arrT));
                h = hashCombine(h, static_cast<std::size_t>(k.minFinish));
                h = hashCombine(h, static_cast<std::size_t>(k.capKi));
                h = hashCombine(h, static_cast<std::size_t>(k.capHpBits));
                h = hashCombine(h, static_cast<std::size_t>(k.virtualTemplateIdx));
                h = hashCombine(h, static_cast<std::size_t>(k.virtualCapTurns));
                h = hashCombine(h, static_cast<std::size_t>(k.transportOwnerId));
                return hashCombine(h, (static_cast<std::size_t>(k.isSilo) << 2) |
                                          (static_cast<std::size_t>(k.forEnemy) << 1) |
                                          static_cast<std::size_t>(k.useConvoyPool));
            }
        };

        struct GuardedPropKey
        {
            TilePoint tile{INVALID_TILE};
            int guardHorizon{1};
            int excludingCargoKi{NO_UNIT};
            int convoyPoolBonus{0};
            qint32 transportOwnerId{NO_OWNER};
            bool forEnemy{false};
            bool requireMeleeScreen{false};
            bool useConvoyPool{false};

            friend bool operator==(const GuardedPropKey &, const GuardedPropKey &) = default;
        };

        struct GuardedPropKeyHash
        {
            std::size_t operator()(const GuardedPropKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.tile.x);
                h = hashCombine(h, static_cast<std::size_t>(k.tile.y));
                h = hashCombine(h, static_cast<std::size_t>(k.guardHorizon));
                h = hashCombine(h, static_cast<std::size_t>(k.excludingCargoKi));
                h = hashCombine(h, static_cast<std::size_t>(k.convoyPoolBonus));
                h = hashCombine(h, static_cast<std::size_t>(k.transportOwnerId));
                return hashCombine(h, (static_cast<std::size_t>(k.forEnemy) << 2) |
                                          (static_cast<std::size_t>(k.requireMeleeScreen) << 1) |
                                          static_cast<std::size_t>(k.useConvoyPool));
            }
        };

        struct InterceptionEvalCache
        {
            std::vector<InterceptAttacker> attackers;
            std::vector<UnifiedTeamEvaluator::DropLiveUnitView> liveUnits;
            std::vector<std::uint8_t> oppOccCell;
            std::vector<std::uint8_t> anyOccCell;
            std::vector<std::uint8_t> friendlyOccCell;
            std::vector<std::uint8_t> enemyOccCell;
            std::vector<std::uint64_t> lastAttackersSig;
            std::vector<std::uint64_t> lastLiveUnitsSig;
            std::vector<std::uint64_t> sigScratch;
            std::uint64_t curEvalStamp{0};
            std::unordered_map<InterceptHullKey, InterceptHullVal, InterceptHullKeyHash> hullCache;
            std::unordered_map<InterceptCargoEmptyKey, InterceptCargoVal, InterceptCargoEmptyKeyHash> cargoEmptyCache;
            std::unordered_map<InterceptCargoKey, InterceptCargoVal, InterceptCargoKeyHash> cargoCache;
            std::unordered_map<CapperDropFinishKey, int, CapperDropFinishKeyHash> capperDropFinishCache;
            std::unordered_map<GuardedPropKey, bool, GuardedPropKeyHash> guardedPropCache;
            std::vector<int> spentScratch;
        };

        struct EmbarkReduceCachedValue
        {
            std::vector<ReducedDropEntry> entries;
            std::int64_t chargedWork{0};
        };

        struct TransportContinueKey
        {
            std::vector<std::uint64_t> words;
            friend bool operator==(const TransportContinueKey &, const TransportContinueKey &) = default;
        };

        struct TransportContinueKeyHash
        {
            std::size_t operator()(const TransportContinueKey & k) const noexcept
            {
                std::size_t h = k.words.size();
                for (const std::uint64_t w : k.words)
                    h = hashCombine(h, w);
                return h;
            }
        };

        struct UnloadExactDropKey
        {
            int cGrid{0};
            std::size_t uCell{0};
            bool forEnemy{false};
            bool asCapper{false};
            bool isNested{false};
            int move{0};
            int capTurns{0};
            int minR{1};
            int maxR{1};

            friend bool operator==(const UnloadExactDropKey &, const UnloadExactDropKey &) = default;
        };

        struct UnloadExactDropKeyHash
        {
            std::size_t operator()(const UnloadExactDropKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.cGrid);
                h = hashCombine(h, k.uCell);
                h = hashCombine(h, (static_cast<std::size_t>(k.forEnemy) << 2) |
                                       (static_cast<std::size_t>(k.asCapper) << 1) |
                                       static_cast<std::size_t>(k.isNested));
                h = hashCombine(h, static_cast<std::size_t>(k.move));
                h = hashCombine(h, static_cast<std::size_t>(k.capTurns));
                h = hashCombine(h, static_cast<std::size_t>(k.minR));
                h = hashCombine(h, static_cast<std::size_t>(k.maxR));
                return h;
            }
        };

        struct TransportCachedValue
        {
            MilliFunds total{0};
            std::int64_t chargedWork{0};
            std::vector<UnifiedTeamEvaluator::WorkerEvalResult::TransportWinEntry> winEntries;
        };

        struct UnloadDropRecord
        {
            int trKi{NO_UNIT};
            int cargoKi{NO_UNIT};
            TilePoint unloadTile{INVALID_TILE};
            bool forEnemy{false};
        };

        struct LoadActionRecord
        {
            int trKi{NO_UNIT};
            int passKi{NO_UNIT};
            TilePoint originTile{INVALID_TILE};
        };

        struct FerryPropertyReservation
        {
            std::size_t property;
            int before;
            int after;
        };

        struct EmbarkDropCandidate
        {
            int dropIdx{-1};
            int embIdx{-1};
            int actTurn{UNIFIED_UNREACHABLE_COST};
            int tLoad{0};
            int sailCost{UNIFIED_UNREACHABLE_COST};
            int trCost{UNIFIED_UNREACHABLE_COST};
            MilliFunds estimatedValue{0};
        };

        int roundUpCapTurnsTr(int pts, int rate)
        {
            const int eff = std::max(1, rate);
            return std::max(1, (std::max(0, pts) + eff - 1) / eff);
        }

        std::uint64_t packHpBits(double hp) noexcept
        {
            // Normalize -0.0 to +0.0 before bit_cast so IEEE-754 bit identity is strictly canonical (P0-2).
            const double norm = (hp == 0.0) ? 0.0 : hp;
            return std::bit_cast<std::uint64_t>(norm);
        }
    } // namespace

    struct UnifiedTeamEvaluator::TransportMemoState
    {
        static constexpr std::size_t WORKER_EMBARK_CACHE_MAX_ENTRIES = 1024;
        std::unordered_map<TransportContinueKey, TransportCachedValue, TransportContinueKeyHash> trValCache;
        std::array<std::unordered_map<TransportContinueKey, TransportCachedValue, TransportContinueKeyHash>, 2> sideValCache;
        std::array<std::vector<std::pair<TransportContinueKey, TransportCachedValue>>, 2> deltaSideEntries;
        std::unordered_map<EmbarkReduceKey, EmbarkReduceCachedValue, EmbarkReduceKeyHash> embarkReduceCache;
        std::vector<std::pair<EmbarkReduceKey, EmbarkReduceCachedValue>> deltaEmbarkEntries;
        std::unordered_map<UnloadExactDropKey, FerryDropOption, UnloadExactDropKeyHash> unloadExactDropCache;
        std::unordered_map<std::uint64_t, MilliFunds> trCapperDropMemo;
        std::vector<std::uint8_t> nestVisited;
        std::vector<std::uint8_t> enemyClaimedProps;
        std::vector<std::uint8_t> claimedGuarded;
        std::vector<std::vector<std::uint8_t>> claimedDepthScratch;
        std::vector<std::vector<std::uint8_t>> guardedDepthScratch;
        std::uint32_t indepGen{0};
        std::vector<std::uint32_t> indepTileGen;
        std::vector<int> indepTileOwner;
        std::vector<std::uint32_t> indepPropGen;
        std::vector<int> indepPropOwner;
        std::vector<std::uint32_t> indepTargetGen;
        std::vector<int> indepTargetOwner;
        std::array<InterceptionEvalCache, 2> interceptCacheScratch;
        std::vector<FerryPropertyReservation> ferryTrialProperties;
        std::vector<std::pair<int, MilliFunds>> ferryTrialReservations;
        std::vector<std::pair<int, int>> ferryBestSafeUnload;
        std::vector<int> ferryBestVirtUnloadAct;
        std::vector<std::uint8_t> evalUsedPassenger;
        std::vector<int> evalUsedVirtualCount;
        std::vector<int> evalLoadedNowMask;
        std::vector<int> evalConvoyCombatKis;

        void init()
        {
            trValCache.reserve(TRANSPORT_MEMO_INITIAL_BUCKETS);
            sideValCache[0].reserve(TRANSPORT_MEMO_INITIAL_BUCKETS);
            sideValCache[1].reserve(TRANSPORT_MEMO_INITIAL_BUCKETS);
            embarkReduceCache.reserve(EMBARK_REDUCE_INITIAL_BUCKETS);
            unloadExactDropCache.reserve(UNLOAD_DROP_INITIAL_BUCKETS);
            trCapperDropMemo.reserve(TRANSPORT_MEMO_INITIAL_BUCKETS);
        }

        void clear()
        {
            trValCache.clear();
            sideValCache[0].clear();
            sideValCache[1].clear();
            deltaSideEntries[0].clear();
            deltaSideEntries[1].clear();
            embarkReduceCache.clear();
            deltaEmbarkEntries.clear();
            unloadExactDropCache.clear();
            trCapperDropMemo.clear();
            for (auto & ic : interceptCacheScratch)
            {
                ic.attackers.clear();
                ic.liveUnits.clear();
                ic.lastAttackersSig.clear();
                ic.lastLiveUnitsSig.clear();
                ic.curEvalStamp = 0;
                ic.hullCache.clear();
                ic.cargoEmptyCache.clear();
                ic.cargoCache.clear();
                ic.capperDropFinishCache.clear();
                ic.guardedPropCache.clear();
                ic.spentScratch.clear();
            }
        }
    };

    struct TransportHelper
    {
        static bool fundFerryChoice(const UnifiedTeamEvaluator & self)
        {
            if (self.m_work <= 0)
                return false;
            --self.m_work;
            return true;
        }

        static int capTurnsAtHp(const UnifiedTeamEvaluator & self, int ki, double hp)
        {
            const int capPts = self.m_stockField.capturePointsToCapture() > 0
                ? self.m_stockField.capturePointsToCapture() : DEFAULT_FERRY_CAP_PTS;
            if (ki < 0 || static_cast<std::size_t>(ki) >= self.m_knowledge.units().size())
                return roundUpCapTurnsTr(capPts, UNIT_HP_STEPS);
            const auto & ku = self.m_knowledge.units()[static_cast<std::size_t>(ki)];
            const int origHp = ku.hpRounded > 0 ? ku.hpRounded : UNIT_HP_STEPS;
            const int origRate = ku.captureRate > 0 ? ku.captureRate : origHp;
            const int steps = std::max(1, ceilHpSteps(hp));
            const int effRate = std::max(1, replyCaptureRate(origRate, std::max(0, origHp - steps), false, origHp));
            return roundUpCapTurnsTr(capPts, effRate);
        }

        static MilliFunds ferryStrategicBonusForProp(
            const UnifiedTeamEvaluator & self,
            TilePoint tile, bool isHq, bool isSilo,
            MilliFunds linearStratBonus, MilliFunds staticStratBonus,
            int ownTurn, int horizon, bool isOwnProp, bool forEnemy)
        {
            if (ownTurn >= horizon || horizon <= 0)
                return 0;
            MilliFunds total = linearStratBonus > 0
                ? (linearStratBonus * static_cast<MilliFunds>(horizon - ownTurn)) / horizon
                : 0;
            if (self.m_productionModel != nullptr && self.m_productionModel->valid())
            {
                // Match strategicPropNetAtTurn 1:1 so dynamic survivingHqCascadeValue==0 never resurrects static HQ scalar.
                if (isOwnProp)
                {
                    const bool includeScalar = !isHq || staticStratBonus <= 0;
                    checkedAdd(total, self.m_productionModel->ownStrategicCaptureLoss(tile, ownTurn, horizon, includeScalar));
                    checkedAdd(total, self.m_productionModel->siteCaptureProductionSurplus(tile, ownTurn, horizon, TeamSide::Enemy));
                }
                else if (!forEnemy)
                {
                    const bool includeScalar = !isHq && !isSilo;
                    checkedAdd(total, self.m_productionModel->siteCaptureProductionSurplus(tile, ownTurn, horizon, TeamSide::Own));
                    checkedAdd(total, self.m_productionModel->enemySiteProductionLoss(tile, ownTurn, horizon));
                    checkedAdd(total, self.m_productionModel->combatBonusCaptureValue(tile, ownTurn, horizon, false, includeScalar));
                }
                else
                {
                    const bool includeScalar = !isHq && !isSilo;
                    checkedAdd(total, self.m_productionModel->siteCaptureProductionSurplus(tile, ownTurn, horizon, TeamSide::Enemy));
                    checkedAdd(total, self.m_productionModel->combatBonusCaptureValue(tile, ownTurn, horizon, true, includeScalar));
                }
            }
            return total;
        }

        static MilliFunds propValueAtTurn(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::StaticCache & st,
            std::size_t pi, int ownTurn, int horizon,
            const UnifiedTeamEvaluator::PostReplyBoardState * state = nullptr)
        {
            if (pi >= st.ferryProperties.size() || ownTurn >= horizon || horizon <= 0)
                return 0;
            const auto & fp = st.ferryProperties[pi];
            if ((!fp.isHq || state == nullptr) && ownTurn >= 0 && horizon == st.ferryHorizon && !st.ferryPropValueTable.empty())
            {
                const std::size_t idx = pi * static_cast<std::size_t>(horizon) + static_cast<std::size_t>(ownTurn);
                if (idx < st.ferryPropValueTable.size())
                    return st.ferryPropValueTable[idx];
            }
            const MilliFunds rawStream = fp.oneTurnSwing * static_cast<MilliFunds>(std::max(0, horizon - ownTurn));
            const MilliFunds scaledStream = scalePaybackToRelevanceHorizon(rawStream, horizon);
            const MilliFunds linearStrat = (fp.isHq && state != nullptr)
                ? self.survivingHqCascadeValue(fp.tile, ownTurn, horizon, *state)
                : fp.strategicBonus;
            const MilliFunds scaledStrat = ferryStrategicBonusForProp(
                self, fp.tile, fp.isHq, fp.isSilo, linearStrat, fp.strategicBonus, ownTurn, horizon,
                fp.isOwnProp, pi >= st.friendlyFerryPropEnd);
            return scaledStream + scaledStrat;
        }

        static MilliFunds propMarginalAtTurn(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::StaticCache & st,
            std::size_t pi, int ownTurn, int horizon, bool useSecondBest,
            const UnifiedTeamEvaluator::PostReplyBoardState * state = nullptr)
        {
            if (pi >= st.ferryProperties.size() || ownTurn >= horizon)
                return 0;
            const auto & fp = st.ferryProperties[pi];
            const int oldT = useSecondBest ? fp.secondBestWalkTurn : fp.walkClaimTurn;
            if (ownTurn >= oldT)
                return 0;
            return std::max<MilliFunds>(0, propValueAtTurn(self, st, pi, ownTurn, horizon, state) - propValueAtTurn(self, st, pi, oldT, horizon, state));
        }

        static bool canAnyCargoUseDrop(
            const UnifiedTeamEvaluator & self,
            const CombatPawn & trPawn,
            const UnifiedTeamEvaluator::FerryDropOption & drop)
        {
            for (const int cKi : trPawn.loadedCargoKis)
            {
                if (cKi < 0 || static_cast<std::size_t>(cKi) >= self.m_local.units.size())
                    continue;
                const auto & cp = self.m_local.units[static_cast<std::size_t>(cKi)];
                if (UnifiedTeamEvaluator::pawnTravelGrid(cp) == drop.passengerGridId &&
                    drop.forCapper == transportHasCapperCargo(self, cKi))
                    return true;
            }
            return false;
        }

        static bool tileOccupiedByOpponent(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            TilePoint tile,
            bool forEnemy,
            const InterceptionEvalCache * evalCache = nullptr)
        {
            if (tile == INVALID_TILE)
                return false;
            if (evalCache != nullptr && !evalCache->oppOccCell.empty() && self.m_local.width > 0 && self.m_local.height > 0)
            {
                if (tile.x >= 0 && tile.x < self.m_local.width && tile.y >= 0 && tile.y < self.m_local.height)
                {
                    const auto w = static_cast<std::size_t>(self.m_local.width);
                    return evalCache->oppOccCell[static_cast<std::size_t>(tile.y) * w + static_cast<std::size_t>(tile.x)] != 0;
                }
                return false;
            }
            for (std::size_t u = 0; u < self.m_local.units.size(); ++u)
            {
                const auto & up = self.m_local.units[u];
                if (!up.present || state.aliveAfterReply[u] == 0)
                    continue;
                if (!up.enemy && state.isLoadBundled[u] != 0)
                    continue;
                if (up.enemy != forEnemy && state.posAfterReply[u] == tile)
                    return true;
            }
            return false;
        }

        static bool dropBlockedByOpponent(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            const UnifiedTeamEvaluator::FerryDropOption & drop,
            bool forEnemy,
            const InterceptionEvalCache * evalCache = nullptr)
        {
            if (drop.dropTile == INVALID_TILE || drop.unloadTile == INVALID_TILE)
                return true;
            return tileOccupiedByOpponent(self, state, drop.dropTile, forEnemy, evalCache) ||
                tileOccupiedByOpponent(self, state, drop.unloadTile, forEnemy, evalCache);
        }

        static void collectNestedCargoRec(
            const UnifiedTeamEvaluator & self,
            int rootKi,
            std::vector<std::uint8_t> & visited,
            std::vector<int> & outKis)
        {
            if (rootKi < 0 || static_cast<std::size_t>(rootKi) >= self.m_local.units.size())
                return;
            if (visited[static_cast<std::size_t>(rootKi)] != 0)
                return;
            visited[static_cast<std::size_t>(rootKi)] = 1;
            const auto & rp = self.m_local.units[static_cast<std::size_t>(rootKi)];
            for (const int cKi : rp.loadedCargoKis)
            {
                if (cKi < 0 || static_cast<std::size_t>(cKi) >= self.m_local.units.size())
                    continue;
                const auto & cp = self.m_local.units[static_cast<std::size_t>(cKi)];
                if (cp.transportCapacity && cp.loadingPlace > 0)
                    collectNestedCargoRec(self, cKi, visited, outKis);
                else
                    outKis.push_back(cKi);
            }
            visited[static_cast<std::size_t>(rootKi)] = 0;
        }

        static bool transportHasCapperCargo(const UnifiedTeamEvaluator & self, int rootKi)
        {
            if (rootKi < 0 || static_cast<std::size_t>(rootKi) >= self.m_local.units.size())
                return false;
            const auto & rp = self.m_local.units[static_cast<std::size_t>(rootKi)];
            if (rp.loadedCargoKis.empty())
                return rp.capper;
            std::vector<std::uint8_t> visited(self.m_unitCount, 0);
            std::vector<int> cargo;
            collectNestedCargoRec(self, rootKi, visited, cargo);
            for (const int cKi : cargo)
            {
                if (self.m_local.units[static_cast<std::size_t>(cKi)].capper)
                    return true;
            }
            return rp.capper;
        }

        static std::optional<MilliFunds> combatDropValueFor(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            int uKi, double uHp, int driveMove, int baseActTurn, int horizon,
            const UnifiedTeamEvaluator::FerryDropOption & drop,
            bool forEnemy,
            bool isNestedUnit,
            std::vector<MilliFunds> & remTargetCap,
            std::vector<std::pair<int, MilliFunds>> * usedTargetsOut,
            std::span<const std::pair<int, double>> interceptedEnemyHp = {})
        {
            if (uKi < 0 || static_cast<std::size_t>(uKi) >= self.m_local.units.size() || baseActTurn >= horizon)
                return 0;
            const auto & up = self.m_local.units[static_cast<std::size_t>(uKi)];
            if (up.replacementCost <= 0 || !self.unitHasNativeWeapon(uKi))
                return 0;
            if (combatCapitalLoss(up.replacementCost, uHp, 0.0) <= 0)
                return 0;
            const auto [uMinR, uMaxR] = self.unitAttackRange(uKi);
            const int effMinR = std::max(1, uMinR);
            const int effMaxR = std::max(effMinR, uMaxR);
            const bool canMoveAndFire = self.unitCanMoveAndFire(uKi);
            const int uGridId = UnifiedTeamEvaluator::pawnTravelGrid(up);
            const int uMove = std::max(1, up.movement);
            const TilePoint postReplyPos = static_cast<std::size_t>(uKi) < state.posAfterReply.size()
                ? state.posAfterReply[static_cast<std::size_t>(uKi)] : INVALID_TILE;

            int bestTargetKi = NO_UNIT;
            int bestArriveTurn = horizon;
            MilliFunds bestDelta = 0;
            MilliFunds bestReserve = 0;

            for (const auto & [targetKi, cachedWalkCost] : drop.reachableEnemies)
            {
                if (!fundFerryChoice(self))
                    return std::nullopt;
                (void)cachedWalkCost;
                if (targetKi < 0 || static_cast<std::size_t>(targetKi) >= self.m_local.units.size())
                    continue;
                const auto & tp = self.m_local.units[static_cast<std::size_t>(targetKi)];
                if (tp.enemy == forEnemy || state.aliveAfterReply[static_cast<std::size_t>(targetKi)] == 0 || tp.replacementCost <= 0)
                    continue;
                double tHp = state.hpAfterReply[static_cast<std::size_t>(targetKi)];
                for (const auto & [iKi, postHp] : interceptedEnemyHp)
                {
                    if (iKi == targetKi)
                    {
                        tHp = std::min(tHp, postHp);
                        break;
                    }
                }
                const TilePoint tPos = state.posAfterReply[static_cast<std::size_t>(targetKi)];
                if (tHp <= 0.0 || tPos == INVALID_TILE)
                    continue;
                int bestFireDist = effMinR;
                double bestBaseDmg = 0.0;
                bool bestUncountered = false;
                const bool targetHasWep = self.unitHasNativeWeapon(targetKi);
                for (int d = effMinR; d <= effMaxR; ++d)
                {
                    const double dmg = self.maxWeaponBaseDamage(uKi, targetKi, d);
                    if (dmg <= 0.0)
                        continue;
                    const bool targetCtrsAtD = targetHasWep && (d == 1
                        ? self.unitCanCounterAtDistance(targetKi, 1)
                        : (self.unitCanCounterOnRangeAttacks(targetKi) && self.unitCanCounterAtDistance(targetKi, d)));
                    const bool uncountered = !targetCtrsAtD || self.maxWeaponBaseDamage(targetKi, uKi, d) <= 0.0;
                    if (dmg > bestBaseDmg || (dmg == bestBaseDmg && uncountered && !bestUncountered))
                    {
                        bestBaseDmg = dmg;
                        bestFireDist = d;
                        bestUncountered = uncountered;
                    }
                }
                if (bestBaseDmg <= 0.0)
                    continue;
                // Use combat unit's own travel grid so nested cargo never inherits its carrier's grid.
                const int ringTurns = self.gridAttackRingTurnSteppedTurns(uGridId, drop.unloadTile, tPos, driveMove, effMinR, effMaxR);
                if (ringTurns >= UNIFIED_UNREACHABLE_COST)
                    continue;
                const int arriveTurn = baseActTurn + (canMoveAndFire ? std::max(0, ringTurns - 1) : ringTurns);
                if (arriveTurn >= horizon)
                    continue;
                MilliFunds tCap = combatCapitalLoss(tp.replacementCost, tHp, 0.0);
                if (static_cast<std::size_t>(targetKi) < remTargetCap.size())
                    tCap = std::min(tCap, remTargetCap[static_cast<std::size_t>(targetKi)]);
                if (tCap <= 0)
                    continue;

                const TerrainDefenseRule tDef = self.m_local.defense ? self.m_local.defense(targetKi, tPos) : TerrainDefenseRule{};
                const TerrainDefenseRule uDef = (ringTurns == 0 && self.m_local.defense)
                    ? self.m_local.defense(uKi, drop.unloadTile) : TerrainDefenseRule{};
                const bool targetCanCtr = targetHasWep && (bestFireDist == 1
                    ? self.unitCanCounterAtDistance(targetKi, 1)
                    : (self.unitCanCounterOnRangeAttacks(targetKi) && self.unitCanCounterAtDistance(targetKi, bestFireDist)));
                const double cBase = targetCanCtr ? self.maxWeaponBaseDamage(targetKi, uKi, bestFireDist) : 0.0;
                const double rawDmgFirst = terrainReducedDamage(tDef, bestBaseDmg, uHp, ceilHpSteps(tHp));
                const double hitFirst = engineShotDamage(rawDmgFirst);
                if (hitFirst <= 0.0)
                    continue;
                const double tAfterFirst = engineHpAfterReply(tHp, hitFirst);
                const MilliFunds eLossFirst = combatCapitalLoss(tp.replacementCost, tHp, tAfterFirst);
                MilliFunds sLossFirst = 0;
                if (tAfterFirst > 0.0 && cBase > 0.0)
                {
                    const double rawCtr = sameActionCounterDamage(uDef, cBase, tHp, rawDmgFirst, ceilHpSteps(uHp));
                    sLossFirst = combatCapitalLoss(up.replacementCost, uHp, engineHpAfterReply(uHp, engineShotDamage(rawCtr)));
                }
                if (eLossFirst <= sLossFirst)
                    continue;
                // Simulate multi-turn duel directly at post-interception uHp and book conserved net trade.
                double simU = uHp;
                double simT = tHp;
                const int maxDuelTurns = std::max(1, horizon - arriveTurn);
                for (int turn = 0; turn < maxDuelTurns && simU > 0.0 && simT > 0.0; ++turn)
                {
                    const double sRaw = terrainReducedDamage(tDef, bestBaseDmg, simU, ceilHpSteps(simT));
                    const double sHit = engineShotDamage(sRaw);
                    if (sHit <= 0.0)
                        break;
                    const double nextT = engineHpAfterReply(simT, sHit);
                    if (nextT > 0.0 && cBase > 0.0)
                    {
                        const double sCtr = sameActionCounterDamage(uDef, cBase, simT, sRaw, ceilHpSteps(simU));
                        simU = engineHpAfterReply(simU, engineShotDamage(sCtr));
                    }
                    simT = nextT;
                }
                const MilliFunds duelEnemyLoss = std::min(tCap, combatCapitalLoss(tp.replacementCost, tHp, simT));
                const MilliFunds duelSelfLoss = combatCapitalLoss(up.replacementCost, uHp, simU);
                const MilliFunds stake = std::max<MilliFunds>(0, duelEnemyLoss - duelSelfLoss);
                if (stake <= 0)
                    continue;

                int walkArriveTurn = horizon;
                if (!isNestedUnit && up.present && postReplyPos != INVALID_TILE)
                {
                    const int wT = self.gridAttackRingTurnSteppedTurns(uGridId, postReplyPos, tPos, uMove, effMinR, effMaxR);
                    if (wT < UNIFIED_UNREACHABLE_COST)
                        walkArriveTurn = 1 + (canMoveAndFire ? std::max(0, wT - 1) : wT);
                }
                if (arriveTurn >= walkArriveTurn)
                    continue;

                const MilliFunds ferryVal = (stake * static_cast<MilliFunds>(horizon - arriveTurn)) / horizon;
                const MilliFunds walkVal = walkArriveTurn < horizon
                    ? (stake * static_cast<MilliFunds>(horizon - walkArriveTurn)) / horizon : 0;
                const MilliFunds delta = std::max<MilliFunds>(0, ferryVal - walkVal);
                if (delta > bestDelta || (delta == bestDelta && arriveTurn < bestArriveTurn))
                {
                    bestDelta = delta;
                    bestArriveTurn = arriveTurn;
                    bestTargetKi = targetKi;
                    bestReserve = duelEnemyLoss;
                }
            }
            if (bestDelta > 0 && bestTargetKi != NO_UNIT)
            {
                if (static_cast<std::size_t>(bestTargetKi) < remTargetCap.size())
                {
                    if (usedTargetsOut != nullptr)
                        usedTargetsOut->emplace_back(bestTargetKi, bestReserve);
                    remTargetCap[static_cast<std::size_t>(bestTargetKi)] -= bestReserve;
                }
            }
            return bestDelta;
        }

        static void changeDropTargetReservations(
            std::span<const std::pair<int, MilliFunds>> reservations, std::span<MilliFunds> remaining, bool accept)
        {
            for (const auto & [target, stake] : reservations)
                remaining[static_cast<std::size_t>(target)] += accept ? -stake : stake;
        }

        static void restoreDropPropertyClaims(std::span<const FerryPropertyReservation> reservations, std::span<int> claims)
        {
            for (auto item = reservations.rbegin(); item != reservations.rend(); ++item)
                claims[item->property] = item->before;
        }

        static void acceptDropPropertyClaims(std::span<const FerryPropertyReservation> reservations, std::span<int> claims)
        {
            for (const auto & claim : reservations)
                claims[claim.property] = claim.after;
        }

        static bool tryAugmentGuardMatch(
            std::size_t ci,
            std::span<const std::vector<std::size_t>> adj,
            std::vector<int> & matchGuard,
            std::vector<std::uint8_t> & seen)
        {
            for (const std::size_t gi : adj[ci])
            {
                if (seen[gi] != 0)
                    continue;
                seen[gi] = 1;
                if (matchGuard[gi] == NO_UNIT ||
                    tryAugmentGuardMatch(static_cast<std::size_t>(matchGuard[gi]), adj, matchGuard, seen))
                {
                    matchGuard[gi] = static_cast<int>(ci);
                    return true;
                }
            }
            return false;
        }

        static int queryDropCapperFinishTurn(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            TilePoint propTile,
            int arrT,
            int minFinish,
            int capKi,
            double capHp,
            int virtualTemplateIdx,
            int virtualCapTurns,
            bool isSilo,
            bool forEnemy,
            qint32 transportOwnerId,
            std::span<const int> convoyGuardAttackers,
            InterceptionEvalCache * evalCache)
        {
            if (propTile == INVALID_TILE || arrT >= minFinish)
                return minFinish;
            const int capPts = self.m_stockField.capturePointsToCapture() > 0
                ? self.m_stockField.capturePointsToCapture() : DEFAULT_FERRY_CAP_PTS;
            const CapperDropFinishKey cKey{
                propTile, arrT, minFinish, capKi, packHpBits(capHp),
                virtualTemplateIdx, virtualCapTurns, transportOwnerId,
                isSilo, forEnemy, !convoyGuardAttackers.empty()};
            if (evalCache != nullptr)
            {
                if (const auto hit = evalCache->capperDropFinishCache.find(cKey);
                    hit != evalCache->capperDropFinishCache.end())
                {
                    return hit->second;
                }
            }
            int result = minFinish;
            if (evalCache != nullptr)
            {
                result = self.simulateTransportDropCapperFinishTurn(
                    propTile, arrT, capPts, minFinish, capKi, capHp,
                    virtualTemplateIdx, virtualCapTurns, isSilo, forEnemy, transportOwnerId,
                    convoyGuardAttackers, evalCache->liveUnits,
                    evalCache->friendlyOccCell, evalCache->enemyOccCell);
                evalCache->capperDropFinishCache.emplace(cKey, result);
                return result;
            }
            std::vector<UnifiedTeamEvaluator::DropLiveUnitView> localLive;
            std::vector<std::uint8_t> fOcc(self.m_cellCount, 0);
            std::vector<std::uint8_t> eOcc(self.m_cellCount, 0);
            const auto w = static_cast<std::size_t>(std::max(0, self.m_local.width));
            for (std::size_t u = 0; u < self.m_local.units.size(); ++u)
            {
                const auto & up = self.m_local.units[u];
                if (!up.present || state.aliveAfterReply[u] == 0)
                    continue;
                if (!up.enemy && state.isLoadBundled[u] != 0)
                    continue;
                const TilePoint uPos = state.posAfterReply[u];
                const double uHp = state.hpAfterReply[u];
                if (uPos == INVALID_TILE || uHp <= 0.0)
                    continue;
                if (uPos.x >= 0 && uPos.x < self.m_local.width && uPos.y >= 0 && uPos.y < self.m_local.height)
                {
                    const std::size_t cell = static_cast<std::size_t>(uPos.y) * w + static_cast<std::size_t>(uPos.x);
                    if (cell < fOcc.size())
                    {
                        if (up.enemy)
                            eOcc[cell] = 1;
                        else
                            fOcc[cell] = 1;
                    }
                }
                const bool uHasWep = self.unitHasNativeWeapon(static_cast<int>(u));
                const auto [uMinR, uMaxR] = uHasWep ? self.unitAttackRange(static_cast<int>(u)) : std::pair{1, 1};
                const int uMv = (uHasWep && self.unitCanMoveAndFire(static_cast<int>(u))) ? std::max(0, up.movement) : 0;
                const qint32 ownerId = u < self.m_knowledge.units().size() ? self.m_knowledge.units()[u].ownerId : NO_OWNER;
                const bool firedE0 = up.enemy && state.firedInE0[u] != 0 && state.isDeterredShooter[u] == 0;
                localLive.push_back(UnifiedTeamEvaluator::DropLiveUnitView{
                    static_cast<int>(u), uPos, uHp, up.replacementCost, uMv, uMinR, uMaxR,
                    UnifiedTeamEvaluator::pawnTravelGrid(up), ownerId, up.enemy, uHasWep, firedE0});
            }
            return self.simulateTransportDropCapperFinishTurn(
                propTile, arrT, capPts, minFinish, capKi, capHp,
                virtualTemplateIdx, virtualCapTurns, isSilo, forEnemy, transportOwnerId,
                convoyGuardAttackers, localLive, fOcc, eOcc);
        }

        static bool unitRingWithinTurnsFastReject(
            const UnifiedTeamEvaluator & self,
            int gridId, TilePoint from, TilePoint target,
            int move, int minR, int maxR, int maxTurns)
        {
            const int effMin = std::max(1, minR);
            const int effMax = std::max(effMin, maxR);
            const int md = manhattanDistance(from, target);
            if (md >= effMin && md <= effMax)
                return false;
            if (move <= 0 || maxTurns <= 0)
                return true;
            const int effGrid = self.effectiveGridId(gridId);
            const int minStep = effGrid >= 0 ? self.gridMinStepCost(effGrid) : 0;
            if (minStep < 1)
                return false;
            const int maxStepsPerTurn = move / minStep;
            const std::int64_t maxReachSteps = static_cast<std::int64_t>(maxTurns) * static_cast<std::int64_t>(maxStepsPerTurn);
            const int ringDelta = std::max(0, std::max(md - effMax, effMin - md));
            return static_cast<std::int64_t>(ringDelta) > maxReachSteps;
        }

        struct GuardEntry
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            MilliFunds cost{0};
            int minR{1};
            int maxR{1};
            bool hasWeapon{false};
            bool occupiesProp{false};
        };

        static void appendGuardIfThreatens(
            const UnifiedTeamEvaluator & self,
            TilePoint propTile,
            int guardHorizon,
            int excludingCargoKi,
            int eKi, bool eEnemy, TilePoint ePos, double eHp, MilliFunds eCost,
            int eGrid, int eMv, int eMinR, int eMaxR, bool eHasWeapon,
            std::vector<GuardEntry> & guards,
            bool & hasMeleeOrDirectGuard)
        {
            const double effHp = self.postOvermatchSurvivalHpForUnit(eKi, eEnemy, eHp, eCost, guardHorizon);
            if (effHp <= 0.0)
                return;
            const bool occupiesProp = (ePos == propTile);
            bool threatensProp = occupiesProp;
            if (!threatensProp && eHasWeapon)
            {
                if ((excludingCargoKi < 0 || self.maxWeaponBaseDamage(eKi, excludingCargoKi, eMinR) > 0.0) &&
                    !unitRingWithinTurnsFastReject(self, eGrid, ePos, propTile, eMv, eMinR, eMaxR, guardHorizon))
                {
                    const int arr = (eMv == 0)
                        ? 0
                        : self.unitAttackRingTurnSteppedTurns(eKi, ePos, propTile, eMv, eMinR, eMaxR);
                    if (arr <= guardHorizon)
                        threatensProp = true;
                }
            }
            if (!threatensProp)
                return;
            guards.push_back({eKi, ePos, effHp, eCost, eMinR, eMaxR, eHasWeapon, occupiesProp});
            if (eHasWeapon && eMinR <= 1)
                hasMeleeOrDirectGuard = true;
        }

        static bool isDropPropertyGuardedAndUncovered(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            TilePoint propTile,
            int capFinishTurn,
            int excludingCargoKi,
            std::span<const int> convoyGuardAttackers,
            bool forEnemy,
            bool requireMeleeScreenForArtillery,
            int convoyPoolBonus,
            InterceptionEvalCache * evalCache = nullptr,
            qint32 transportOwnerId = NO_OWNER)
        {
            if (propTile == INVALID_TILE)
                return false;
            const int guardHorizon = std::max(1, capFinishTurn);
            const GuardedPropKey gKey{
                propTile, guardHorizon, excludingCargoKi, convoyPoolBonus, transportOwnerId,
                forEnemy, requireMeleeScreenForArtillery, !convoyGuardAttackers.empty()};
            if (evalCache != nullptr)
            {
                if (const auto hit = evalCache->guardedPropCache.find(gKey); hit != evalCache->guardedPropCache.end())
                    return hit->second;
            }
            const auto storeResult = [&](bool guarded) {
                if (evalCache != nullptr)
                    evalCache->guardedPropCache.emplace(gKey, guarded);
                return guarded;
            };
            std::vector<GuardEntry> guards;
            bool hasMeleeOrDirectGuard = false;
            if (evalCache != nullptr && !evalCache->liveUnits.empty())
            {
                for (const auto & lu : evalCache->liveUnits)
                {
                    const bool sameTeamAsTransport = (transportOwnerId != NO_OWNER && lu.ownerId != NO_OWNER)
                        ? (lu.ownerId == transportOwnerId || (!forEnemy && !lu.enemy))
                        : (lu.enemy == forEnemy);
                    if (sameTeamAsTransport)
                        continue;
                    appendGuardIfThreatens(
                        self, propTile, guardHorizon, excludingCargoKi,
                        lu.ki, lu.enemy, lu.pos, lu.hp, lu.cost, lu.grid, lu.move, lu.minR, lu.maxR, lu.hasWeapon,
                        guards, hasMeleeOrDirectGuard);
                }
            }
            else
            {
                for (std::size_t e = 0; e < self.m_local.units.size(); ++e)
                {
                    const auto & ep = self.m_local.units[e];
                    // Distinguish distinct hostile players in 3+ player maps so P2 and P3 never treat each other as allies.
                    const bool sameTeamAsTransport = (transportOwnerId != NO_OWNER && e < self.m_knowledge.units().size())
                        ? (self.m_knowledge.units()[e].ownerId == transportOwnerId || (!forEnemy && !ep.enemy))
                        : (ep.enemy == forEnemy);
                    if (!ep.present || sameTeamAsTransport || state.aliveAfterReply[e] == 0)
                        continue;
                    if (!ep.enemy && state.isLoadBundled[e] != 0)
                        continue;
                    const double eHp = state.hpAfterReply[e];
                    const TilePoint ePos = state.posAfterReply[e];
                    if (eHp <= 0.0 || ePos == INVALID_TILE)
                        continue;
                    const bool eHasWeapon = self.unitHasNativeWeapon(static_cast<int>(e));
                    const auto [eMinR, eMaxR] = eHasWeapon ? self.unitAttackRange(static_cast<int>(e)) : std::pair{1, 1};
                    const int eMv = (eHasWeapon && self.unitCanMoveAndFire(static_cast<int>(e))) ? std::max(0, ep.movement) : 0;
                    appendGuardIfThreatens(
                        self, propTile, guardHorizon, excludingCargoKi,
                        static_cast<int>(e), ep.enemy, ePos, eHp, ep.replacementCost,
                        UnifiedTeamEvaluator::pawnTravelGrid(ep), eMv, eMinR, eMaxR, eHasWeapon,
                        guards, hasMeleeOrDirectGuard);
                }
            }
            if (guards.empty())
                return storeResult(false);

            struct CoverEntry
            {
                int ki{NO_UNIT};
                TilePoint pos{INVALID_TILE};
                double hp{0.0};
                MilliFunds cost{0};
                int grid{0};
                int mv{0};
                int minR{1};
                int maxR{1};
                bool isConvoy{false};
            };
            std::vector<CoverEntry> covers;
            bool hasFriendlyMeleeScreen = convoyPoolBonus > 0;
            for (const int cKi : convoyGuardAttackers)
            {
                if (cKi < 0 || static_cast<std::size_t>(cKi) >= self.m_local.units.size())
                    continue;
                const auto & cp = self.m_local.units[static_cast<std::size_t>(cKi)];
                if (!cp.present && cp.carrierKnowledgeIndex == NO_UNIT)
                    continue;
                if (!self.unitHasNativeWeapon(cKi))
                    continue;
                const double cHp = cp.realHp > 0.0 ? cp.realHp : UNIFIED_HP_STEPS_DOUBLE;
                if (cHp <= 0.0)
                    continue;
                const auto [cMinR, cMaxR] = self.unitAttackRange(cKi);
                if (cMinR <= 1)
                    hasFriendlyMeleeScreen = true;
                covers.push_back({cKi, propTile, cHp, cp.replacementCost, UnifiedTeamEvaluator::pawnTravelGrid(cp),
                                  std::max(0, cp.movement), cMinR, cMaxR, true});
            }
            if (evalCache != nullptr && !evalCache->liveUnits.empty())
            {
                for (const auto & lu : evalCache->liveUnits)
                {
                    const bool sameTeamAsTransport = (transportOwnerId != NO_OWNER && lu.ownerId != NO_OWNER)
                        ? (lu.ownerId == transportOwnerId || (!forEnemy && !lu.enemy))
                        : (lu.enemy == forEnemy);
                    if (!sameTeamAsTransport || !lu.hasWeapon || lu.ki == excludingCargoKi)
                        continue;
                    covers.push_back({lu.ki, lu.pos, lu.hp, lu.cost, lu.grid, lu.move, lu.minR, lu.maxR, false});
                }
            }
            else
            {
                for (std::size_t f = 0; f < self.m_local.units.size(); ++f)
                {
                    const auto & fp = self.m_local.units[f];
                    const bool sameTeamAsTransport = (transportOwnerId != NO_OWNER && f < self.m_knowledge.units().size())
                        ? (self.m_knowledge.units()[f].ownerId == transportOwnerId || (!forEnemy && !fp.enemy))
                        : (fp.enemy == forEnemy);
                    if (!fp.present || !sameTeamAsTransport || state.aliveAfterReply[f] == 0)
                        continue;
                    if (!fp.enemy && state.isLoadBundled[f] != 0)
                        continue;
                    if (!self.unitHasNativeWeapon(static_cast<int>(f)) || static_cast<int>(f) == excludingCargoKi)
                        continue;
                    const double fHp = state.hpAfterReply[f];
                    const TilePoint fPos = state.posAfterReply[f];
                    if (fHp <= 0.0 || fPos == INVALID_TILE)
                        continue;
                    const auto [fMinR, fMaxR] = self.unitAttackRange(static_cast<int>(f));
                    const int fMv = self.unitCanMoveAndFire(static_cast<int>(f)) ? std::max(0, fp.movement) : 0;
                    covers.push_back({static_cast<int>(f), fPos, fHp, fp.replacementCost,
                                      UnifiedTeamEvaluator::pawnTravelGrid(fp), fMv, fMinR, fMaxR, false});
                }
            }

            std::vector<std::vector<std::size_t>> adj(covers.size());
            for (std::size_t ci = 0; ci < covers.size(); ++ci)
            {
                const auto & cov = covers[ci];
                const int fireDist = cov.minR;
                for (std::size_t gi = 0; gi < guards.size(); ++gi)
                {
                    const auto & gd = guards[gi];
                    const double baseDmg = self.maxWeaponBaseDamage(cov.ki, gd.ki, fireDist);
                    if (baseDmg <= 0.0)
                        continue;
                    if (!cov.isConvoy &&
                        unitRingWithinTurnsFastReject(self, cov.grid, cov.pos, gd.pos, cov.mv, cov.minR, cov.maxR, guardHorizon))
                        continue;
                    int covArr = 1;
                    if (!cov.isConvoy)
                    {
                        covArr = (cov.mv == 0)
                            ? 0
                            : self.unitAttackRingTurnSteppedTurns(cov.ki, cov.pos, gd.pos, cov.mv, cov.minR, cov.maxR);
                    }
                    if (covArr > guardHorizon)
                        continue;
                    const TerrainDefenseRule gDef = self.m_local.defense ? self.m_local.defense(gd.ki, gd.pos) : TerrainDefenseRule{};
                    const TerrainDefenseRule cDef = self.m_local.defense ? self.m_local.defense(cov.ki, cov.pos) : TerrainDefenseRule{};
                    const bool gCtr = gd.hasWeapon && (fireDist == 1
                        ? self.unitCanCounterAtDistance(gd.ki, 1)
                        : (self.unitCanCounterOnRangeAttacks(gd.ki) && self.unitCanCounterAtDistance(gd.ki, fireDist)));
                    const double cBase = gCtr ? self.maxWeaponBaseDamage(gd.ki, cov.ki, fireDist) : 0.0;
                    const double rawDmg = terrainReducedDamage(gDef, baseDmg, cov.hp, ceilHpSteps(gd.hp));
                    const double hit = engineShotDamage(rawDmg);
                    if (hit <= 0.0)
                        continue;
                    const double gAfter = engineHpAfterReply(gd.hp, hit);
                    bool favorable = (gAfter <= 0.0);
                    if (!favorable && gd.occupiesProp)
                    {
                        // Physically occupying propTile blocks capture until lethally cleared within guardHorizon turns.
                        double simG = gd.hp;
                        double simC = cov.hp;
                        const int maxShots = std::max(1, guardHorizon - std::max(1, covArr) + 1);
                        for (int shot = 0; shot < maxShots && simG > 0.0 && simC > 0.0; ++shot)
                        {
                            const double sRaw = terrainReducedDamage(gDef, baseDmg, simC, ceilHpSteps(simG));
                            const double sHit = engineShotDamage(sRaw);
                            if (sHit <= 0.0)
                                break;
                            const double nextG = engineHpAfterReply(simG, sHit);
                            if (nextG > 0.0 && cBase > 0.0)
                            {
                                const double sCtr = sameActionCounterDamage(cDef, cBase, simG, sRaw, ceilHpSteps(simC));
                                simC = engineHpAfterReply(simC, engineShotDamage(sCtr));
                            }
                            simG = nextG;
                        }
                        favorable = (simG <= 0.0);
                    }
                    else if (!favorable)
                    {
                        const MilliFunds gLoss = combatCapitalLoss(gd.cost, gd.hp, gAfter);
                        MilliFunds cLoss = 0;
                        if (cBase > 0.0)
                        {
                            const double rawC = sameActionCounterDamage(cDef, cBase, gd.hp, rawDmg, ceilHpSteps(cov.hp));
                            cLoss = combatCapitalLoss(cov.cost, cov.hp, engineHpAfterReply(cov.hp, engineShotDamage(rawC)));
                        }
                        favorable = (gLoss >= cLoss);
                    }
                    if (!favorable)
                        continue;
                    adj[ci].push_back(gi);
                    if (cov.minR <= 1)
                        hasFriendlyMeleeScreen = true;
                }
            }

            if (requireMeleeScreenForArtillery && hasMeleeOrDirectGuard && !hasFriendlyMeleeScreen)
                return storeResult(true);

            // 1-to-1 per-guard bipartite matching so one friendly unit cannot cover multiple guards simultaneously.
            std::vector<int> matchGuard(guards.size(), NO_UNIT);
            std::vector<std::uint8_t> seen(guards.size(), 0);
            int matchedGuards = 0;
            for (std::size_t ci = 0; ci < covers.size(); ++ci)
            {
                if (adj[ci].empty())
                    continue;
                std::fill(seen.begin(), seen.end(), std::uint8_t{0});
                if (tryAugmentGuardMatch(ci, adj, matchGuard, seen))
                    ++matchedGuards;
            }
            return storeResult((matchedGuards + convoyPoolBonus) < static_cast<int>(guards.size()));
        }

        struct CapperChainOutcome
        {
            MilliFunds total{0};
            int lastTurn{UNIFIED_UNREACHABLE_COST};
            std::vector<FerryPropertyReservation> reservations;
        };

        struct CapperChainSpec
        {
            int pKi{NO_UNIT};
            int gridId{-1};
            int move{1};
            int capTurns{1};
            double passHp{UNIFIED_HP_STEPS_DOUBLE};
            int actTurn{0};
            int horizon{0};
            bool forEnemy{false};
            bool passengerRemovedFromStock{true};
            bool isVirtual{false};
            int virtualTmplIdx{-1};
            TilePoint virtualSite{INVALID_TILE};
            int spawnOffset{0};
            qint32 passOwnerId{NO_OWNER};
        };

        static std::optional<CapperChainOutcome> evaluateCapperPropertyChain(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            const UnifiedTeamEvaluator::FerryDropOption & drop,
            const CapperChainSpec & spec,
            bool byRate,
            std::vector<int> & claimedProps,
            std::span<const int> convoyGuardAttackers,
            InterceptionEvalCache * evalCache)
        {
            const std::size_t propBegin = spec.forEnemy ? self.m_static->friendlyFerryPropEnd : 0;
            const std::size_t propEnd = spec.forEnemy ? self.m_static->ferryProperties.size() : self.m_static->friendlyFerryPropEnd;
            CapperChainOutcome res;
            int curTurn = spec.actTurn;
            TilePoint curTile = drop.unloadTile;
            while (curTurn < spec.horizon)
            {
                const bool atUnload = (curTile == drop.unloadTile);
                std::size_t bestPi = propEnd;
                int bestOwnTurn = spec.horizon;
                int bestSpan = 1;
                MilliFunds bestGain = 0;
                for (const auto & [piInt, cachedCost] : drop.propWalkCosts)
                {
                    if (!fundFerryChoice(self))
                    {
                        restoreDropPropertyClaims(res.reservations, claimedProps);
                        return std::nullopt;
                    }
                    const std::size_t pi = static_cast<std::size_t>(piInt);
                    if (pi < propBegin || pi >= propEnd)
                        continue;
                    const int previousClaim = claimedProps[pi];
                    const auto & fp = self.m_static->ferryProperties[pi];
                    const int stepCapT = fp.isSilo ? 1 : spec.capTurns;
                    const int finishOffset = fp.isSilo ? 0 : (stepCapT - 1);
                    int withoutFerry = previousClaim;
                    if (!spec.isVirtual)
                    {
                        const bool useSecond = !spec.forEnemy && spec.passengerRemovedFromStock && fp.bestWalkerKi == spec.pKi;
                        const int walkClaim = useSecond ? fp.secondBestWalkTurn : fp.walkClaimTurn;
                        withoutFerry = std::min(previousClaim, walkClaim);
                    }
                    if (static_cast<std::int64_t>(curTurn) + finishOffset >= withoutFerry ||
                        static_cast<std::int64_t>(curTurn) + finishOffset >= spec.horizon)
                        continue;
                    const bool useCachedWalk = atUnload && drop.cachedPassMove == spec.move && drop.passengerGridId == spec.gridId;
                    const int walkExact = useCachedWalk
                        ? cachedCost
                        : self.gridTurnSteppedTurns(spec.gridId, curTile, fp.tile, spec.move, false);
                    if (walkExact >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    const int walkTurns = std::max(0, walkExact - 1);
                    const int capArrT = curTurn + walkTurns;
                    const int finish = capArrT + finishOffset;
                    if (finish >= withoutFerry || finish >= spec.horizon)
                        continue;
                    if (spec.isVirtual)
                    {
                        int footFinish = fp.walkClaimTurn;
                        if (self.m_productionModel != nullptr && self.m_productionModel->valid() &&
                            spec.virtualSite != INVALID_TILE)
                        {
                            const int siteExact = self.gridTurnSteppedTurns(spec.gridId, spec.virtualSite, fp.tile, spec.move, false);
                            if (siteExact < UNIFIED_UNREACHABLE_COST)
                            {
                                const int candFoot = spec.spawnOffset + std::max(1, siteExact) + finishOffset;
                                footFinish = std::min(footFinish, candFoot);
                            }
                        }
                        withoutFerry = std::min(previousClaim, footFinish);
                        if (finish >= withoutFerry)
                            continue;
                    }
                    const int slackTurns = std::min(spec.horizon, withoutFerry) - finish;
                    const int simLimit = std::min(spec.horizon, finish + std::max(1, slackTurns));
                    const int simFinish = queryDropCapperFinishTurn(
                        self, state, fp.tile, capArrT, simLimit,
                        spec.isVirtual ? NO_UNIT : spec.pKi,
                        spec.isVirtual ? UNIFIED_HP_STEPS_DOUBLE : spec.passHp,
                        spec.isVirtual ? spec.virtualTmplIdx : NO_UNIT,
                        stepCapT, fp.isSilo, spec.forEnemy,
                        spec.isVirtual ? NO_OWNER : spec.passOwnerId,
                        spec.isVirtual ? std::span<const int>{} : convoyGuardAttackers,
                        evalCache);
                    if (simFinish >= simLimit)
                        continue;
                    const int ownTurn = finish + std::max(0, simFinish - finish);
                    if (ownTurn >= withoutFerry || ownTurn >= spec.horizon)
                        continue;
                    const MilliFunds gain = propValueAtTurn(self, *self.m_static, pi, ownTurn, spec.horizon, &state) -
                        propValueAtTurn(self, *self.m_static, pi, withoutFerry, spec.horizon, &state);
                    if (gain <= 0)
                        continue;
                    const int span = std::max(1, ownTurn - curTurn + 1);
                    bool better = false;
                    if (bestPi == propEnd)
                    {
                        better = true;
                    }
                    else if (byRate)
                    {
                        const __int128 lhs = static_cast<__int128>(gain) * bestSpan;
                        const __int128 rhs = static_cast<__int128>(bestGain) * span;
                        better = lhs > rhs || (lhs == rhs && (gain > bestGain || (gain == bestGain &&
                            (ownTurn < bestOwnTurn || (ownTurn == bestOwnTurn && pi < bestPi)))));
                    }
                    else
                    {
                        better = gain > bestGain || (gain == bestGain &&
                            (ownTurn < bestOwnTurn || (ownTurn == bestOwnTurn && pi < bestPi)));
                    }
                    if (better)
                    {
                        bestPi = pi;
                        bestOwnTurn = ownTurn;
                        bestSpan = span;
                        bestGain = gain;
                    }
                }
                if (bestPi == propEnd)
                    break;
                checkedAdd(res.total, bestGain);
                res.reservations.push_back({bestPi, claimedProps[bestPi], bestOwnTurn});
                claimedProps[bestPi] = bestOwnTurn;
                curTurn = bestOwnTurn + 1;
                curTile = self.m_static->ferryProperties[bestPi].tile;
                res.lastTurn = bestOwnTurn;
            }
            restoreDropPropertyClaims(res.reservations, claimedProps);
            return res;
        }

        static std::optional<MilliFunds> commitBestCapperPropertyChain(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            const UnifiedTeamEvaluator::FerryDropOption & drop,
            const CapperChainSpec & spec,
            std::vector<int> & claimedProps,
            std::vector<FerryPropertyReservation> * propertyReservations,
            std::span<const int> convoyGuardAttackers,
            InterceptionEvalCache * evalCache)
        {
            auto bestChain = evaluateCapperPropertyChain(
                self, state, drop, spec, false, claimedProps, convoyGuardAttackers, evalCache);
            if (!bestChain)
                return std::nullopt;
            if (drop.propWalkCosts.size() > 1)
            {
                auto rateChain = evaluateCapperPropertyChain(
                    self, state, drop, spec, true, claimedProps, convoyGuardAttackers, evalCache);
                if (!rateChain)
                    return std::nullopt;
                if (rateChain->total > bestChain->total ||
                    (rateChain->total == bestChain->total && rateChain->lastTurn < bestChain->lastTurn))
                    bestChain = std::move(rateChain);
            }
            for (const auto & r : bestChain->reservations)
            {
                if (propertyReservations != nullptr)
                    propertyReservations->push_back(r);
                claimedProps[r.property] = r.after;
            }
            return bestChain->total;
        }

        static std::optional<MilliFunds> dropValueFor(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            int pKi,
            const UnifiedTeamEvaluator::FerryDropOption & drop,
            int actTurn, double passHp, int horizon,
            std::vector<int> & claimedProps,
            std::vector<FerryPropertyReservation> * propertyReservations,
            bool forEnemy,
            std::vector<MilliFunds> & remTargetCap,
            std::vector<std::pair<int, MilliFunds>> * usedTargetsOut,
            std::span<const int> convoyGuardAttackers = {},
            bool passengerRemovedFromStock = true,
            InterceptionEvalCache * evalCache = nullptr,
            std::span<const std::pair<int, double>> interceptedEnemyHp = {})
        {
            if (!self.m_static || pKi < 0 || static_cast<std::size_t>(pKi) >= self.m_local.units.size() ||
                passHp <= 0.0 || actTurn >= horizon)
                return 0;
            const auto & pp = self.m_local.units[static_cast<std::size_t>(pKi)];
            const int pMove = std::max(1, pp.movement);
            const int pGridId = UnifiedTeamEvaluator::pawnTravelGrid(pp);
            const int unloadDelay = self.m_local.transporterRefresh ? UNLOAD_DELAY_SAME_TURN_REFRESH : UNLOAD_DELAY_NEXT_TURN;

            if (pp.transportCapacity && pp.loadingPlace > 0)
            {
                std::vector<std::uint8_t> visited(self.m_unitCount, 0);
                std::vector<int> nested;
                collectNestedCargoRec(self, pKi, visited, nested);
                MilliFunds nestedTotal = 0;
                for (const int nKi : nested)
                {
                    const auto & np = self.m_local.units[static_cast<std::size_t>(nKi)];
                    const double nHp = np.realHp > 0.0 ? np.realHp : UNIFIED_HP_STEPS_DOUBLE;
                    if (nHp <= 0.0)
                        continue;
                    std::optional<MilliFunds> gain{0};
                    if (drop.forCapper && np.capper)
                    {
                        gain = dropValueFor(
                            self, state, nKi, drop, actTurn + unloadDelay, nHp, horizon,
                            claimedProps, propertyReservations, forEnemy, remTargetCap, usedTargetsOut,
                            convoyGuardAttackers, passengerRemovedFromStock, evalCache);
                    }
                    else if (!drop.forCapper && self.unitHasNativeWeapon(nKi))
                    {
                        gain = combatDropValueFor(
                            self, state, nKi, nHp, std::max(1, np.movement), actTurn + unloadDelay, horizon,
                            drop, forEnemy, true, remTargetCap, usedTargetsOut, interceptedEnemyHp);
                    }
                    if (!gain)
                        return std::nullopt;
                    checkedAdd(nestedTotal, *gain);
                }
                return nestedTotal;
            }

            if (drop.forCapper && pp.capper)
            {
                const int capTurns = capTurnsAtHp(self, pKi, passHp);
                if (capTurns >= horizon)
                    return 0;
                const qint32 passOwnerId = (pKi >= 0 && static_cast<std::size_t>(pKi) < self.m_knowledge.units().size())
                    ? self.m_knowledge.units()[static_cast<std::size_t>(pKi)].ownerId : NO_OWNER;
                const CapperChainSpec spec{
                    .pKi = pKi, .gridId = pGridId, .move = pMove, .capTurns = capTurns, .passHp = passHp,
                    .actTurn = actTurn, .horizon = horizon, .forEnemy = forEnemy,
                    .passengerRemovedFromStock = passengerRemovedFromStock, .isVirtual = false,
                    .passOwnerId = passOwnerId};
                return commitBestCapperPropertyChain(
                    self, state, drop, spec, claimedProps, propertyReservations, convoyGuardAttackers, evalCache);
            }
            return combatDropValueFor(
                self, state, pKi, passHp, pMove, actTurn, horizon, drop, forEnemy, false, remTargetCap, usedTargetsOut,
                interceptedEnemyHp);
        }

        static bool spentFerryAttack(
            const UnifiedTeamEvaluator & self, const ReplyPassEvaluation & eval,
            const UnifiedTeamEvaluator::PostReplyBoardState & state, std::size_t ki)
        {
            if (ki < state.usedInF1.size() && state.usedInF1[ki] != 0)
                return true;
            if (self.m_local.units[ki].enemy)
                return (state.firedInE0[ki] != 0 && state.isDeterredShooter[ki] == 0);
            if (state.actorSlotForKi[ki] == NO_UNIT)
                return false;
            const auto & actor = eval.actors[static_cast<std::size_t>(state.actorSlotForKi[ki])];
            const auto & member = self.m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const auto & candidate = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            return std::ranges::any_of(candidate.source.bundle.components, [](const auto & component) {
                return component.kind == ComponentKind::Fire;
            });
        }

        static void appendUnitOvermatchSig(
            std::vector<std::uint64_t> & sigOut,
            const UnifiedTeamEvaluator::FastCache::OvermatchState & ov,
            std::size_t idx,
            bool isEnemy,
            double curHp,
            int horizon)
        {
            constexpr int SIG_HALF_BITS = 32;
            const auto & oTurn = isEnemy ? ov.enemyOvermatchTurn : ov.friendlyOvermatchTurn;
            const auto & oLoss = isEnemy ? ov.enemyOvermatchLoss : ov.friendlyOvermatchLoss;
            const auto & f1Hp = isEnemy ? ov.enemyPostF1Hp : ov.friendlyPostF1Hp;
            const auto & cHp = isEnemy ? ov.enemyCausalPostHp : ov.friendlyCausalPostHp;
            const auto & cTurn = isEnemy ? ov.enemyCausalTurn : ov.friendlyCausalTurn;
            const int ovT = idx < oTurn.size() ? oTurn[idx] : horizon;
            const MilliFunds oL = idx < oLoss.size() ? oLoss[idx] : 0;
            const double f1H = idx < f1Hp.size() ? f1Hp[idx] : curHp;
            const double cH = idx < cHp.size() ? cHp[idx] : curHp;
            const int cT = idx < cTurn.size() ? cTurn[idx] : horizon;
            if (oL > 0 || f1H < curHp || cH < curHp)
            {
                sigOut.push_back((static_cast<std::uint64_t>(1U) << SIG_HALF_BITS) | static_cast<std::uint32_t>(ovT));
                sigOut.push_back(static_cast<std::uint64_t>(oL));
                sigOut.push_back(packHpBits(f1H));
                sigOut.push_back(packHpBits(cH));
                sigOut.push_back(static_cast<std::uint64_t>(static_cast<std::uint32_t>(cT)));
            }
            else
            {
                sigOut.push_back(0);
            }
        }

        static void populateInterceptionEvalCache(
            const UnifiedTeamEvaluator & self,
            const ReplyPassEvaluation & eval,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            std::span<const UnloadDropRecord> unloadDrops,
            bool forEnemy,
            InterceptionEvalCache & cache)
        {
            constexpr int SIG_HALF_BITS = 32;
            const auto pairSig = [](std::int32_t a, std::int32_t b) {
                return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(a)) << SIG_HALF_BITS) |
                    static_cast<std::uint32_t>(b);
            };
            const int ovHorizon = self.m_stockField.horizonTurns() > 0
                ? self.m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
            ++cache.curEvalStamp;
            cache.attackers.clear();
            cache.liveUnits.clear();
            cache.spentScratch.clear();
            const std::size_t nUnits = self.m_local.units.size();
            if (cache.attackers.capacity() < nUnits)
                cache.attackers.reserve(nUnits);
            if (cache.liveUnits.capacity() < nUnits)
                cache.liveUnits.reserve(nUnits);
            if (self.m_cellCount > 0)
            {
                if (cache.oppOccCell.size() != self.m_cellCount)
                    cache.oppOccCell.assign(self.m_cellCount, 0);
                else
                    std::fill(cache.oppOccCell.begin(), cache.oppOccCell.end(), 0);
                if (cache.anyOccCell.size() != self.m_cellCount)
                    cache.anyOccCell.assign(self.m_cellCount, 0);
                else
                    std::fill(cache.anyOccCell.begin(), cache.anyOccCell.end(), 0);
                if (cache.friendlyOccCell.size() != self.m_cellCount)
                    cache.friendlyOccCell.assign(self.m_cellCount, 0);
                else
                    std::fill(cache.friendlyOccCell.begin(), cache.friendlyOccCell.end(), 0);
                if (cache.enemyOccCell.size() != self.m_cellCount)
                    cache.enemyOccCell.assign(self.m_cellCount, 0);
                else
                    std::fill(cache.enemyOccCell.begin(), cache.enemyOccCell.end(), 0);
            }
            else
            {
                cache.oppOccCell.clear();
                cache.anyOccCell.clear();
                cache.friendlyOccCell.clear();
                cache.enemyOccCell.clear();
            }
            auto & liveSig = cache.sigScratch;
            liveSig.clear();
            liveSig.push_back(forEnemy ? 1ULL : 0ULL);
            const auto w = static_cast<std::size_t>(std::max(0, self.m_local.width));
            for (std::size_t a = 0; a < nUnits; ++a)
            {
                const auto & ap = self.m_local.units[a];
                if (!ap.present || state.aliveAfterReply[a] == 0)
                    continue;
                if (!ap.enemy && state.isLoadBundled[a] != 0)
                    continue;
                const TilePoint aPos = state.posAfterReply[a];
                if (aPos != INVALID_TILE && aPos.x >= 0 && aPos.x < self.m_local.width &&
                    aPos.y >= 0 && aPos.y < self.m_local.height)
                {
                    const std::size_t cell = static_cast<std::size_t>(aPos.y) * w + static_cast<std::size_t>(aPos.x);
                    if (cell < cache.anyOccCell.size())
                    {
                        cache.anyOccCell[cell] = 1;
                        if (ap.enemy != forEnemy)
                            cache.oppOccCell[cell] = 1;
                        if (ap.enemy)
                            cache.enemyOccCell[cell] = 1;
                        else
                            cache.friendlyOccCell[cell] = 1;
                    }
                }
                const double aHp = state.hpAfterReply[a];
                if (aHp <= 0.0 || aPos == INVALID_TILE)
                {
                    liveSig.push_back(pairSig(static_cast<std::int32_t>(a), -1));
                    liveSig.push_back(pairSig(aPos.x, aPos.y));
                    continue;
                }
                const bool aHasWeapon = self.unitHasNativeWeapon(static_cast<int>(a));
                const auto [aMinR, aMaxR] = aHasWeapon ? self.unitAttackRange(static_cast<int>(a)) : std::pair{1, 1};
                const int aMove = (aHasWeapon && self.unitCanMoveAndFire(static_cast<int>(a)))
                    ? std::max(0, ap.movement) : 0;
                const int aGrid = UnifiedTeamEvaluator::pawnTravelGrid(ap);
                const qint32 ownerId = a < self.m_knowledge.units().size()
                    ? self.m_knowledge.units()[a].ownerId : NO_OWNER;
                const bool firedE0 = ap.enemy && state.firedInE0[a] != 0 && state.isDeterredShooter[a] == 0;
                cache.liveUnits.push_back(UnifiedTeamEvaluator::DropLiveUnitView{
                    static_cast<int>(a), aPos, aHp, ap.replacementCost, aMove, aMinR, aMaxR,
                    aGrid, ownerId, ap.enemy, aHasWeapon, firedE0});
                liveSig.push_back(pairSig(static_cast<std::int32_t>(a), firedE0 ? 1 : 0));
                liveSig.push_back(pairSig(aPos.x, aPos.y));
                liveSig.push_back(packHpBits(aHp));
                if (self.m_fast != nullptr)
                    appendUnitOvermatchSig(liveSig, self.m_fast->overmatch, a, ap.enemy, aHp, ovHorizon);
                if (ap.enemy != forEnemy && aHasWeapon)
                {
                    cache.attackers.push_back(InterceptAttacker{
                        static_cast<int>(a), aPos, aHp, ap.replacementCost,
                        aGrid, aMove, aMinR, aMaxR,
                        spentFerryAttack(self, eval, state, a), ap.enemy});
                }
            }
            for (const auto & ud : unloadDrops)
            {
                if (ud.forEnemy == forEnemy)
                    liveSig.push_back(pairSig(ud.trKi, ud.cargoKi));
            }
            if (liveSig != cache.lastLiveUnitsSig)
            {
                cache.lastLiveUnitsSig = liveSig;
                cache.capperDropFinishCache.clear();
                cache.guardedPropCache.clear();
            }

            liveSig.clear();
            liveSig.push_back(forEnemy ? 1ULL : 0ULL);
            for (const auto & att : cache.attackers)
            {
                liveSig.push_back(pairSig(att.ki, att.spentTurn0 ? 1 : 0));
                liveSig.push_back(pairSig(att.pos.x, att.pos.y));
                liveSig.push_back(packHpBits(att.hp));
                if (self.m_fast != nullptr)
                    appendUnitOvermatchSig(liveSig, self.m_fast->overmatch, static_cast<std::size_t>(att.ki), att.enemy, att.hp, ovHorizon);
            }
            if (liveSig != cache.lastAttackersSig)
            {
                cache.lastAttackersSig = liveSig;
                cache.hullCache.clear();
                cache.cargoEmptyCache.clear();
                cache.cargoCache.clear();
            }
        }

        static bool chargeInterceptHitWork(
            const UnifiedTeamEvaluator & self, std::uint64_t curEvalStamp,
            std::int64_t chargedWork, std::uint64_t & entryEvalStamp)
        {
            if (entryEvalStamp == curEvalStamp)
                return fundFerryChoice(self);
            if (self.m_work < chargedWork)
            {
                self.m_work = 0;
                return false;
            }
            self.m_work -= chargedWork;
            entryEvalStamp = curEvalStamp;
            return true;
        }

        static bool simulateInterceptionAt(
            const UnifiedTeamEvaluator & self,
            InterceptionEvalCache & interceptCache,
            int interceptionTurns,
            bool applyOvermatch,
            int targetKi,
            double startHp,
            TilePoint targetTile,
            TilePoint blockedAdjTile,
            bool markSpent,
            std::vector<int> & spentOnTransport,
            double & remHpOut,
            MilliFunds & oppCtrOut,
            std::vector<std::pair<int, double>> * attPostHpOut = nullptr)
        {
            remHpOut = startHp;
            oppCtrOut = 0;
            if (attPostHpOut != nullptr)
                attPostHpOut->clear();
            const std::uint64_t hpBits = packHpBits(startHp);
            const bool emptySpent = !markSpent && spentOnTransport.empty();
            if (markSpent)
            {
                const InterceptHullKey hKey{targetKi, hpBits, targetTile, interceptionTurns, applyOvermatch};
                if (const auto hit = interceptCache.hullCache.find(hKey); hit != interceptCache.hullCache.end())
                {
                    if (!chargeInterceptHitWork(self, interceptCache.curEvalStamp, hit->second.chargedWork, hit->second.evalStamp))
                        return false;
                    remHpOut = hit->second.remHp;
                    oppCtrOut = hit->second.oppCtr;
                    spentOnTransport = hit->second.spentAttackers;
                    return true;
                }
            }
            else if (emptySpent)
            {
                const InterceptCargoEmptyKey eKey{targetKi, hpBits, targetTile, blockedAdjTile, interceptionTurns, applyOvermatch};
                if (const auto hit = interceptCache.cargoEmptyCache.find(eKey); hit != interceptCache.cargoEmptyCache.end())
                {
                    if (!chargeInterceptHitWork(self, interceptCache.curEvalStamp, hit->second.chargedWork, hit->second.evalStamp))
                        return false;
                    remHpOut = hit->second.remHp;
                    oppCtrOut = hit->second.oppCtr;
                    if (attPostHpOut != nullptr)
                        *attPostHpOut = hit->second.attPostHp;
                    return true;
                }
            }
            else
            {
                const InterceptCargoKey cKey{targetKi, hpBits, targetTile, blockedAdjTile, interceptionTurns, applyOvermatch, spentOnTransport};
                if (const auto hit = interceptCache.cargoCache.find(cKey); hit != interceptCache.cargoCache.end())
                {
                    if (!chargeInterceptHitWork(self, interceptCache.curEvalStamp, hit->second.chargedWork, hit->second.evalStamp))
                        return false;
                    remHpOut = hit->second.remHp;
                    oppCtrOut = hit->second.oppCtr;
                    if (attPostHpOut != nullptr)
                        *attPostHpOut = hit->second.attPostHp;
                    return true;
                }
            }

            const std::int64_t interceptStartWork = self.m_work;
            std::vector<std::pair<int, double>> localAttPostHp;

            const TerrainDefenseRule tDefRule = self.m_local.defense ? self.m_local.defense(targetKi, targetTile) : TerrainDefenseRule{};
            const bool tCtrMelee = self.unitHasNativeWeapon(targetKi) && self.unitCanCounterAtDistance(targetKi, 1);
            const bool tCtrRange = self.unitHasNativeWeapon(targetKi) && self.unitCanCounterOnRangeAttacks(targetKi);
            std::uint8_t usedAdj = 0;
            for (const auto & att : interceptCache.attackers)
            {
                if (remHpOut <= 0.0)
                    break;
                if (!fundFerryChoice(self))
                    return false;
                if (!markSpent && !spentOnTransport.empty() &&
                    std::ranges::find(spentOnTransport, att.ki) != spentOnTransport.end())
                    continue;
                if (interceptionTurns <= 1 && att.spentTurn0)
                    continue;
                // Future-turn drops occur after F1+ overmatch fires; apply continuous survival HP symmetrically.
                const double attHp = applyOvermatch
                    ? self.postOvermatchSurvivalHpForUnit(att.ki, att.enemy, att.hp, att.cost, interceptionTurns)
                    : att.hp;
                if (attHp <= 0.0)
                    continue;
                const int mDist = manhattanDistance(att.pos, targetTile);
                const bool ranged = att.maxR > 1 && (att.minR > 1 || mDist > 1);
                if (ranged)
                {
                    if (unitRingWithinTurnsFastReject(
                            self, att.grid, att.pos, targetTile, att.move, att.minR, att.maxR, interceptionTurns))
                        continue;
                }
                else
                {
                    if (mDist > 1 && unitRingWithinTurnsFastReject(
                            self, att.grid, att.pos, targetTile, att.move, 1, 1, interceptionTurns))
                        continue;
                }
                const int fireDist = ranged ? std::clamp(mDist, att.minR, att.maxR) : 1;
                const double bDmg = self.maxWeaponBaseDamage(att.ki, targetKi, fireDist);
                if (bDmg <= 0.0)
                    continue;
                TerrainDefenseRule aDef{};
                if (ranged)
                {
                    if (interceptionTurns <= 1)
                    {
                        if (!self.canUnitReachAttack(att.ki, att.pos, targetTile, att.move, att.minR, att.maxR))
                            continue;
                    }
                    else if (self.unitAttackRingTurnSteppedTurns(att.ki, att.pos, targetTile, att.move, att.minR, att.maxR) >
                             interceptionTurns)
                    {
                        continue;
                    }
                    aDef = self.m_local.defense ? self.m_local.defense(att.ki, att.pos) : TerrainDefenseRule{};
                }
                else
                {
                    std::uint8_t freeBit = 0;
                    TilePoint chosenSq = INVALID_TILE;
                    for (std::size_t d = 0; d < ENTRY_DIRECTIONS.size(); ++d)
                    {
                        const std::uint8_t bit = static_cast<std::uint8_t>(1u << d);
                        if ((usedAdj & bit) != 0)
                            continue;
                        const StepVector sv = entryStep(ENTRY_DIRECTIONS[d]);
                        const TilePoint adj{targetTile.x + sv.dx, targetTile.y + sv.dy};
                        if (adj == blockedAdjTile || adj.x < 0 || adj.x >= self.m_local.width ||
                            adj.y < 0 || adj.y >= self.m_local.height)
                            continue;
                        bool canReachAdj = false;
                        if (att.pos == adj)
                        {
                            canReachAdj = true;
                        }
                        else if (att.move > 0)
                        {
                            if (interceptionTurns <= 1)
                                canReachAdj = self.gridTileDistance(att.grid, att.pos, adj, false) <= att.move;
                            else
                                canReachAdj = self.gridTurnSteppedTurns(att.grid, att.pos, adj, att.move, false) <=
                                    interceptionTurns;
                        }
                        if (canReachAdj)
                        {
                            freeBit = bit;
                            chosenSq = adj;
                            break;
                        }
                    }
                    if (freeBit == 0)
                        continue;
                    usedAdj |= freeBit;
                    aDef = self.m_local.defense ? self.m_local.defense(att.ki, chosenSq) : TerrainDefenseRule{};
                }
                const double rawH = terrainReducedDamage(tDefRule, bDmg, attHp, ceilHpSteps(remHpOut));
                const double hit = engineShotDamage(rawH);
                if (hit <= 0.0)
                    continue;
                if (markSpent)
                    spentOnTransport.push_back(att.ki);
                const double nextHp = engineHpAfterReply(remHpOut, hit);
                if (nextHp > 0.0)
                {
                    const bool ctrs = fireDist == 1 ? tCtrMelee : (tCtrRange && self.unitCanCounterAtDistance(targetKi, fireDist));
                    if (ctrs)
                    {
                        const double cBase = self.maxWeaponBaseDamage(targetKi, att.ki, fireDist);
                        if (cBase > 0.0)
                        {
                            const double rawC = sameActionCounterDamage(aDef, cBase, remHpOut, rawH, ceilHpSteps(attHp));
                            const double attAfter = engineHpAfterReply(attHp, engineShotDamage(rawC));
                            checkedAdd(oppCtrOut, combatCapitalLoss(att.cost, attHp, attAfter));
                            if (!markSpent && attAfter < attHp)
                                localAttPostHp.emplace_back(att.ki, attAfter);
                        }
                    }
                }
                remHpOut = nextHp;
            }
            const std::int64_t interceptCharged = interceptStartWork - self.m_work;
            if (attPostHpOut != nullptr)
                *attPostHpOut = localAttPostHp;
            if (markSpent)
            {
                interceptCache.hullCache.emplace(
                    InterceptHullKey{targetKi, hpBits, targetTile, interceptionTurns, applyOvermatch},
                    InterceptHullVal{remHpOut, oppCtrOut, spentOnTransport, interceptCharged, interceptCache.curEvalStamp});
            }
            else if (emptySpent)
            {
                interceptCache.cargoEmptyCache.emplace(
                    InterceptCargoEmptyKey{targetKi, hpBits, targetTile, blockedAdjTile, interceptionTurns, applyOvermatch},
                    InterceptCargoVal{remHpOut, oppCtrOut, std::move(localAttPostHp), interceptCharged, interceptCache.curEvalStamp});
            }
            else
            {
                interceptCache.cargoCache.emplace(
                    InterceptCargoKey{targetKi, hpBits, targetTile, blockedAdjTile, interceptionTurns, applyOvermatch, spentOnTransport},
                    InterceptCargoVal{remHpOut, oppCtrOut, std::move(localAttPostHp), interceptCharged, interceptCache.curEvalStamp});
            }
            return true;
        }

        static std::optional<MilliFunds> evaluateDeliveryWithInterception(
            const UnifiedTeamEvaluator & self,
            InterceptionEvalCache & interceptCache,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            int trKi, TilePoint trDest,
            int cargoKi, double cargoHp, TilePoint uTile, TilePoint transportTile,
            const UnifiedTeamEvaluator::FerryDropOption & drop,
            int unloadTurn, int actTurn, int horizon,
            bool isImmediateUnload,
            bool passengerRemovedFromStock,
            std::vector<int> & claimedProps,
            std::vector<FerryPropertyReservation> * propertyReservations,
            bool forEnemy,
            std::vector<MilliFunds> & remTargetCap,
            std::vector<std::pair<int, MilliFunds>> * usedTargetsOut,
            std::span<const int> convoyGuardAttackers = {},
            double trStartHpOverride = -1.0,
            bool skipHullInterception = false,
            double * trRemHpOut = nullptr,
            bool * zeroInterceptionOut = nullptr)
        {
            if (zeroInterceptionOut != nullptr)
                *zeroInterceptionOut = false;
            if (cargoKi < 0 || static_cast<std::size_t>(cargoKi) >= self.m_local.units.size() || uTile == INVALID_TILE)
                return 0;
            const auto & cp = self.m_local.units[static_cast<std::size_t>(cargoKi)];
            if (cargoHp <= 0.0)
                return 0;

            double trStartHp = 0.0;
            if (trKi >= 0 && static_cast<std::size_t>(trKi) < self.m_local.units.size())
            {
                trStartHp = trStartHpOverride >= 0.0 ? trStartHpOverride : state.hpAfterReply[static_cast<std::size_t>(trKi)];
                if (trRemHpOut != nullptr)
                    *trRemHpOut = trStartHp;
                if (!isImmediateUnload && trStartHp <= 0.0)
                    return 0;
            }

            const int interceptionTurns = isImmediateUnload ? 1 : std::max(1, unloadTurn);
            auto & spentOnTransport = interceptCache.spentScratch;
            spentOnTransport.clear();
            MilliFunds trHullLoss = 0;
            MilliFunds oppTrCtrLoss = 0;

            // Price future-turn hull interception once per (dropTile, unloadTurn); turn-1 stay at trDest is priced in E0.
            if (!isImmediateUnload && !skipHullInterception && trKi >= 0 &&
                static_cast<std::size_t>(trKi) < self.m_local.units.size() &&
                transportTile != INVALID_TILE && (transportTile != trDest || unloadTurn >= 2))
            {
                const auto & trPawn = self.m_local.units[static_cast<std::size_t>(trKi)];
                if (trStartHp > 0.0)
                {
                    double trRemHp = trStartHp;
                    if (!simulateInterceptionAt(self, interceptCache, interceptionTurns, true,
                                                trKi, trStartHp, transportTile, INVALID_TILE, true,
                                                spentOnTransport, trRemHp, oppTrCtrLoss))
                        return std::nullopt;
                    if (trRemHpOut != nullptr)
                        *trRemHpOut = trRemHp;
                    trHullLoss = combatCapitalLoss(trPawn.replacementCost, trStartHp, trRemHp);
                    if (trRemHp <= 0.0)
                        return oppTrCtrLoss - trHullLoss - combatCapitalLoss(cp.replacementCost, cargoHp, 0.0);
                }
            }

            double remHp = cargoHp;
            MilliFunds oppCtrLoss = 0;
            std::vector<std::pair<int, double>> cargoAttPostHp;
            // Price E0 interception on immediate unloads and whenever cargo sits immobile before acting (actTurn > unloadTurn).
            if (isImmediateUnload || actTurn > unloadTurn)
            {
                if (!simulateInterceptionAt(self, interceptCache, interceptionTurns, !isImmediateUnload,
                                            cargoKi, cargoHp, uTile, transportTile, false,
                                            spentOnTransport, remHp, oppCtrLoss, &cargoAttPostHp))
                    return std::nullopt;
            }
            const MilliFunds cargoLoss = combatCapitalLoss(cp.replacementCost, cargoHp, remHp);
            const MilliFunds netIntercept = (oppTrCtrLoss + oppCtrLoss) - (trHullLoss + cargoLoss);
            if (zeroInterceptionOut != nullptr)
                *zeroInterceptionOut = (trHullLoss == 0 && cargoLoss == 0 && oppTrCtrLoss == 0 && oppCtrLoss == 0);
            if (remHp <= 0.0)
                return netIntercept;
            const auto contGain = dropValueFor(self, state, cargoKi, drop, actTurn, remHp, horizon,
                claimedProps, propertyReservations, forEnemy, remTargetCap, usedTargetsOut,
                convoyGuardAttackers, passengerRemovedFromStock, &interceptCache, cargoAttPostHp);
            if (!contGain)
                return std::nullopt;
            return netIntercept + *contGain;
        }

        static void populateVirtualPassengers(
            const UnifiedTeamEvaluator & self,
            int trKi,
            const CombatPawn & trPawn,
            int trGrid,
            const MobilityCostGrid & trCostGrid,
            bool isEnemyTr,
            std::vector<UnifiedTeamEvaluator::VirtualFactoryPassenger> & outVirtual)
        {
            const int capPts = self.m_stockField.capturePointsToCapture() > 0
                ? self.m_stockField.capturePointsToCapture() : DEFAULT_FERRY_CAP_PTS;
            const auto hasOppOnTile = [&](TilePoint t) -> bool {
                for (const auto & up : self.m_local.units)
                {
                    if (up.present && up.enemy != isEnemyTr && up.tile == t)
                        return true;
                }
                return false;
            };
            if (self.m_productionModel != nullptr && self.m_productionModel->valid())
            {
                const auto & prodIn = self.m_productionModel->input();
                const OwnerSign wantOwner = isEnemyTr ? OwnerSign::Enemy : OwnerSign::Ours;
                for (const auto & site : prodIn.sites)
                {
                    if (site.owner != wantOwner || site.tile == INVALID_TILE || hasOppOnTile(site.tile))
                        continue;
                    const bool trCanVisit = trCostGrid.onGrid(site.tile.x, site.tile.y) &&
                        UnifiedTeamEvaluator::tileEnterable(trCostGrid, site.tile);
                    if (!trCanVisit)
                        continue;
                    for (std::size_t bi = 0; bi < site.buildableTemplateIndices.size(); ++bi)
                    {
                        const int tIdx = site.buildableTemplateIndices[bi];
                        if (tIdx < 0 || static_cast<std::size_t>(tIdx) >= prodIn.templates.size())
                            continue;
                        const auto & tmpl = prodIn.templates[static_cast<std::size_t>(tIdx)];
                        if (!tmpl.canCapture || tmpl.gridId < 0)
                            continue;
                        const int localGrid = self.mapProdGridToLocalGrid(tmpl.gridId);
                        if (localGrid < 0 || static_cast<std::size_t>(localGrid) >= self.m_local.grids.size())
                            continue;
                        const auto & vGrid = self.m_local.grids[static_cast<std::size_t>(localGrid)];
                        if (!vGrid.onGrid(site.tile.x, site.tile.y) || !UnifiedTeamEvaluator::tileEnterable(vGrid, site.tile))
                            continue;
                        const MilliFunds tmplCost = bi < site.buildableTemplateCosts.size()
                            ? site.buildableTemplateCosts[bi] : tmpl.cost;
                        const MilliFunds affordCap = site.ownerLiquidFunds + std::max<MilliFunds>(0, site.ownerIncome);
                        if (tmplCost > affordCap)
                            continue;
                        bool dupSpec = false;
                        for (const auto & ex : outVirtual)
                        {
                            if (ex.siteTile == site.tile && ex.gridId == localGrid && ex.isCapper)
                            {
                                dupSpec = true;
                                break;
                            }
                        }
                        if (dupSpec)
                            continue;
                        const int rate = std::max(1, tmpl.captureRate > 0 ? tmpl.captureRate : UNIT_HP_STEPS);
                        outVirtual.push_back(UnifiedTeamEvaluator::VirtualFactoryPassenger{
                            .siteTile = site.tile,
                            .templateIdx = tIdx,
                            .gridId = localGrid,
                            .movement = std::max(1, tmpl.movementPoints),
                            .capTurns = roundUpCapTurnsTr(capPts, rate),
                            .cost = tmplCost,
                            .isCapper = true,
                            .isEnemy = isEnemyTr,
                        });
                    }
                }
                return;
            }
            if (self.unitHasNativeWeapon(trKi) || self.m_local.grids.empty())
                return;
            int vGrid = -1;
            int vMove = 1;
            int vCapTurns = roundUpCapTurnsTr(capPts, UNIT_HP_STEPS);
            MilliFunds vCost = 0;
            for (const int pKi : trPawn.compatiblePassengerKis)
            {
                if (pKi < 0 || static_cast<std::size_t>(pKi) >= self.m_local.units.size())
                    continue;
                const auto & pp = self.m_local.units[static_cast<std::size_t>(pKi)];
                if (pp.present && pp.enemy == isEnemyTr && pp.capper)
                {
                    vGrid = UnifiedTeamEvaluator::pawnTravelGrid(pp);
                    vMove = std::max(1, pp.movement);
                    vCapTurns = capTurnsAtHp(self, pKi, UNIFIED_HP_STEPS_DOUBLE);
                    vCost = std::max<MilliFunds>(1, pp.replacementCost);
                    break;
                }
            }
            if (vGrid < 0 || static_cast<std::size_t>(vGrid) >= self.m_local.grids.size())
                return;
            const auto & vGridObj = self.m_local.grids[static_cast<std::size_t>(vGrid)];
            for (const auto & prop : self.m_properties)
            {
                if (!prop.canProduce || prop.productionList.empty())
                    continue;
                const Relation rel = self.m_knowledge.relation(prop.ownerId);
                const bool matchesSide = isEnemyTr
                    ? (rel == Relation::Enemy)
                    : (rel == Relation::Own || rel == Relation::Allied);
                if (!matchesSide)
                    continue;
                const TilePoint fTile{prop.x, prop.y};
                if (!vGridObj.onGrid(fTile.x, fTile.y) || !UnifiedTeamEvaluator::tileEnterable(vGridObj, fTile) ||
                    !trCostGrid.onGrid(fTile.x, fTile.y) || !UnifiedTeamEvaluator::tileEnterable(trCostGrid, fTile) ||
                    hasOppOnTile(fTile))
                    continue;
                outVirtual.push_back(UnifiedTeamEvaluator::VirtualFactoryPassenger{
                    .siteTile = fTile,
                    .templateIdx = -1,
                    .gridId = vGrid,
                    .movement = vMove,
                    .capTurns = vCapTurns,
                    .cost = vCost,
                    .isCapper = true,
                    .isEnemy = isEnemyTr,
                });
            }
        }

        // Strictly marginal above foot-walk from vp.siteTile and existing walkers so production value is never double-counted.
        static std::optional<MilliFunds> virtualDropValueFor(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            const UnifiedTeamEvaluator::VirtualFactoryPassenger & vp,
            const UnifiedTeamEvaluator::FerryDropOption & drop,
            int actTurn, int spawnOffset, int horizon,
            std::vector<int> & claimedProps,
            std::vector<FerryPropertyReservation> * propertyReservations,
            bool forEnemy,
            InterceptionEvalCache * evalCache = nullptr)
        {
            if (!self.m_static || !drop.forCapper || !vp.isCapper || actTurn >= horizon || vp.gridId < 0 ||
                vp.capTurns >= horizon)
                return 0;
            const CapperChainSpec spec{
                .pKi = NO_UNIT, .gridId = vp.gridId, .move = std::max(1, vp.movement), .capTurns = vp.capTurns,
                .passHp = UNIFIED_HP_STEPS_DOUBLE, .actTurn = actTurn, .horizon = horizon, .forEnemy = forEnemy,
                .passengerRemovedFromStock = false, .isVirtual = true, .virtualTmplIdx = vp.templateIdx,
                .virtualSite = vp.siteTile, .spawnOffset = spawnOffset, .passOwnerId = NO_OWNER};
            return commitBestCapperPropertyChain(
                self, state, drop, spec, claimedProps, propertyReservations, {}, evalCache);
        }

        static const std::vector<std::int32_t> & resolveDropTrDist(
            const UnifiedTeamEvaluator::FriendlyTransportPlanInfo & info,
            const UnifiedTeamEvaluator::FerryDropOption & drop)
        {
            if (drop.trDistToDrop.size() == 1 && drop.trDistToDrop[0] < 0)
            {
                const auto canonIdx = static_cast<std::size_t>(-1 - drop.trDistToDrop[0]);
                if (canonIdx < info.drops.size())
                    return info.drops[canonIdx].trDistToDrop;
            }
            return drop.trDistToDrop;
        }

        static std::optional<std::vector<EmbarkDropCandidate>> reduceEmbarksForPassenger(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            const UnifiedTeamEvaluator::FriendlyTransportPlanInfo & info,
            const CombatPawn & trPawn, TilePoint trPos,
            int passGrid, TilePoint passPos, int passMove,
            int unloadDelay, int horizon, bool forEnemy,
            std::span<const int> claimedProps,
            int virtualSpawnOffset = NO_VIRTUAL_SPAWN,
            const InterceptionEvalCache * evalCache = nullptr,
            int trStartTurn = 0)
        {
            std::vector<EmbarkDropCandidate> out;
            if (trPos == INVALID_TILE || passPos == INVALID_TILE)
                return out;
            const std::size_t propBegin = forEnemy ? self.m_static->friendlyFerryPropEnd : 0;
            const std::size_t propEnd = forEnemy ? self.m_static->ferryProperties.size() : self.m_static->friendlyFerryPropEnd;
            (void)trPawn;
            const EmbarkReduceKey rKey{
                info.trKi, trPos, passGrid, passPos, passMove, unloadDelay, horizon, virtualSpawnOffset, trStartTurn};
            const std::vector<ReducedDropEntry> * reducedPtr = nullptr;
            std::vector<ReducedDropEntry> localReduced;
            const EmbarkReduceCachedValue * embarkHit = nullptr;
            if (self.m_isWorkerClone && self.m_masterOwner != nullptr &&
                self.m_masterOwner->m_fast && self.m_masterOwner->m_fast->transportMemo)
            {
                const auto & mCache = self.m_masterOwner->m_fast->transportMemo->embarkReduceCache;
                if (const auto it = mCache.find(rKey); it != mCache.end())
                    embarkHit = &it->second;
            }
            if (embarkHit == nullptr && self.m_fast && self.m_fast->transportMemo)
            {
                const auto & lCache = self.m_fast->transportMemo->embarkReduceCache;
                if (const auto it = lCache.find(rKey); it != lCache.end())
                    embarkHit = &it->second;
            }
            if (embarkHit != nullptr && self.m_work > embarkHit->chargedWork)
            {
                self.m_work -= embarkHit->chargedWork;
                reducedPtr = &embarkHit->entries;
            }
            if (reducedPtr == nullptr)
            {
                const std::int64_t reduceStartWork = self.m_work;
                const std::size_t trCell = static_cast<std::size_t>(trPos.y) * static_cast<std::size_t>(self.m_local.width) +
                    static_cast<std::size_t>(trPos.x);
                const std::size_t pCell = static_cast<std::size_t>(passPos.y) * static_cast<std::size_t>(self.m_local.width) +
                    static_cast<std::size_t>(passPos.x);
                const bool unitCostPass = self.gridMaxFiniteCost(passGrid) <= 1;
                // Hoist passenger forward field once outside the embark scan instead of per-embark queries.
                const std::vector<std::int32_t> * passField = !unitCostPass
                    ? self.forwardTurnSteppedField(passGrid, passPos, passMove) : nullptr;

                struct ValidEmbark
                {
                    std::size_t ei{0};
                    int trDist{0};
                    int pDist{0};
                    int tLoad{1};
                    std::size_t embCell{0};
                };
                std::vector<ValidEmbark> validEmbs;
                validEmbs.reserve(info.embarks.size());
                for (std::size_t ei = 0; ei < info.embarks.size(); ++ei)
                {
                    if (!fundFerryChoice(self))
                        return std::nullopt;
                    const auto & emb = info.embarks[ei];
                    if (emb.passengerGridId != passGrid)
                        continue;
                    if (trCell >= emb.trDistToEmbark.size() ||
                        emb.trDistToEmbark[trCell] >= std::numeric_limits<std::int32_t>::max())
                        continue;
                    const int trDist = emb.trDistToEmbark[trCell];
                    const int trT = TeamValueDetail::turnSteppedTurns(trDist, info.trMove);
                    const std::size_t embCell = static_cast<std::size_t>(emb.embarkTile.y) * static_cast<std::size_t>(self.m_local.width) +
                        static_cast<std::size_t>(emb.embarkTile.x);
                    int pDist = UNIFIED_UNREACHABLE_COST;
                    int pT = UNIFIED_UNREACHABLE_COST;
                    if (unitCostPass && pCell < emb.pDistToEmbark.size())
                    {
                        pDist = emb.pDistToEmbark[pCell];
                        pT = pDist < std::numeric_limits<std::int32_t>::max()
                            ? TeamValueDetail::turnSteppedTurns(pDist, passMove) : UNIFIED_UNREACHABLE_COST;
                    }
                    else if (emb.embarkTile == passPos)
                    {
                        pDist = 0;
                        pT = 0;
                    }
                    else
                    {
                        if (passField == nullptr)
                            passField = self.forwardTurnSteppedField(passGrid, passPos, passMove);
                        if (passField != nullptr && embCell < passField->size() &&
                            (*passField)[embCell] < UNIFIED_UNREACHABLE_COST)
                        {
                            pDist = (*passField)[embCell];
                            pT = TeamValueDetail::turnSteppedTurns(pDist, passMove);
                        }
                    }
                    if (pT >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    int effPassT = (pT == 0) ? 1 : pT;
                    if (virtualSpawnOffset >= 0)
                        effPassT = virtualSpawnOffset + std::max(1, pT);
                    const int tLoad = std::max(
                        trStartTurn + 1, TeamValueDetail::transportSailStartTurn(trStartTurn + trT, effPassT));
                    if (tLoad + unloadDelay >= horizon)
                        continue;
                    validEmbs.push_back({ei, trDist, pDist, tLoad, embCell});
                }
                std::ranges::sort(validEmbs, [](const ValidEmbark & a, const ValidEmbark & b) {
                    return std::tuple{a.tLoad, a.pDist, a.ei} < std::tuple{b.tLoad, b.pDist, b.ei};
                });
                if (!validEmbs.empty())
                {
                    localReduced.reserve(info.drops.size());
                    for (std::size_t di = 0; di < info.drops.size(); ++di)
                    {
                        if (!fundFerryChoice(self))
                            return std::nullopt;
                        const auto & drop = info.drops[di];
                        if (drop.passengerGridId != passGrid)
                            continue;
                        int bestActTurn = horizon;
                        int bestTLoad = horizon;
                        int bestSailDist = UNIFIED_UNREACHABLE_COST;
                        int bestPDist = UNIFIED_UNREACHABLE_COST;
                        int bestTrDist = UNIFIED_UNREACHABLE_COST;
                        std::size_t bestEi = info.embarks.size();
                        for (const auto & ve : validEmbs)
                        {
                            // Sorted by tLoad ascending: once lower bound cannot beat bestActTurn/bestTLoad, stop early.
                            if (ve.tLoad + unloadDelay > bestActTurn ||
                                (ve.tLoad + unloadDelay == bestActTurn && ve.tLoad > bestTLoad))
                                break;
                            if (!fundFerryChoice(self))
                                return std::nullopt;
                            const auto & trDistVec = resolveDropTrDist(info, drop);
                            if (ve.embCell >= trDistVec.size() ||
                                trDistVec[ve.embCell] >= std::numeric_limits<std::int32_t>::max())
                                continue;
                            const int sailDist = trDistVec[ve.embCell];
                            const int extraSail = TeamValueDetail::turnSteppedExtraTurns(sailDist, info.trMove);
                            const int actTurn = ve.tLoad + extraSail + unloadDelay;
                            if (actTurn >= horizon)
                                continue;
                            if (std::tuple{actTurn, ve.tLoad, sailDist, ve.pDist, ve.ei, ve.trDist} <
                                std::tuple{bestActTurn, bestTLoad, bestSailDist, bestPDist, bestEi, bestTrDist})
                            {
                                bestActTurn = actTurn;
                                bestTLoad = ve.tLoad;
                                bestSailDist = sailDist;
                                bestPDist = ve.pDist;
                                bestTrDist = ve.trDist;
                                bestEi = ve.ei;
                            }
                        }
                        if (bestEi < info.embarks.size())
                            localReduced.push_back({di, bestEi, bestActTurn, bestTLoad, bestSailDist, bestTrDist});
                    }
                }
                if (self.m_fast && self.m_fast->transportMemo && !self.m_workerNeedsMainThread)
                {
                    auto & memo = *self.m_fast->transportMemo;
                    if (self.m_isWorkerClone && memo.embarkReduceCache.size() >= UnifiedTeamEvaluator::TransportMemoState::WORKER_EMBARK_CACHE_MAX_ENTRIES)
                        memo.embarkReduceCache.clear();
                    EmbarkReduceCachedValue cachedVal{std::move(localReduced), reduceStartWork - self.m_work};
                    if (self.m_isWorkerClone)
                        memo.deltaEmbarkEntries.emplace_back(rKey, cachedVal);
                    auto [insIt, _] = memo.embarkReduceCache.emplace(rKey, std::move(cachedVal));
                    reducedPtr = &insIt->second.entries;
                }
                else
                {
                    reducedPtr = &localReduced;
                }
            }
            if (reducedPtr->empty())
                return out;

            out.reserve(reducedPtr->size());
            for (const auto & rd : *reducedPtr)
            {
                const std::size_t di = rd.dropIdx;
                const auto & drop = info.drops[di];
                if (drop.dropTile == INVALID_TILE || drop.unloadTile == INVALID_TILE)
                    continue;
                // Turn-0 opponent occupancy delays future drop/unload by +1 turn instead of erasing E1+ risk.
                const int blockDelay = dropBlockedByOpponent(self, state, drop, forEnemy, evalCache) ? 1 : 0;
                const int bestActTurn = rd.actTurn + blockDelay;
                if (bestActTurn >= horizon)
                    continue;
                const int bestTLoad = rd.tLoad;
                const int bestSailDist = rd.sailDist;
                const int bestTrDist = rd.trDist;
                const std::size_t bestEi = rd.embIdx;
                MilliFunds estVal = 0;
                if (drop.forCapper)
                {
                    const int earliestClaim = bestActTurn;
                    if (earliestClaim >= horizon)
                        continue;
                    std::size_t available = propEnd;
                    for (const auto & property : drop.propWalkCosts)
                    {
                        if (!fundFerryChoice(self))
                            return std::nullopt;
                        const auto pi = static_cast<std::size_t>(property.first);
                        if (pi >= propBegin && pi < propEnd && claimedProps[pi] > earliestClaim)
                        {
                            available = pi;
                            break;
                        }
                    }
                    if (available == propEnd)
                        continue;
                    estVal = propMarginalAtTurn(self, *self.m_static, available, earliestClaim, horizon, false, &state);
                }
                else
                {
                    if (drop.reachableEnemies.empty())
                        continue;
                    estVal = drop.maxEnemyCapAtDrop;
                }
                out.push_back({static_cast<int>(di), static_cast<int>(bestEi), bestActTurn, bestTLoad, bestSailDist, bestTrDist, estVal});
            }
            std::stable_sort(out.begin(), out.end(), [](const EmbarkDropCandidate & a, const EmbarkDropCandidate & b) {
                if (a.actTurn != b.actTurn)
                    return a.actTurn < b.actTurn;
                if (a.estimatedValue != b.estimatedValue)
                    return a.estimatedValue > b.estimatedValue;
                return std::tuple{a.sailCost, a.trCost, a.dropIdx, a.embIdx} <
                    std::tuple{b.sailCost, b.trCost, b.dropIdx, b.embIdx};
            });
            // Keep all distinct (dropTile, unloadTile) pairs so hull interception pricing evaluates safer docks.
            return out;
        }

        struct FerryEvacOvermatch
        {
            MilliFunds bookedLoss{0};
            int ovTurn{0};
        };

        static FerryEvacOvermatch ferryPassengerOvermatch(const UnifiedTeamEvaluator & self, std::size_t ki, int horizon)
        {
            if (self.m_fast == nullptr || ki >= self.m_local.units.size())
                return {0, horizon};
            const auto & overmatch = self.m_fast->overmatch;
            const bool enemy = self.m_local.units[ki].enemy;
            const auto & losses = enemy ? overmatch.enemyOvermatchLoss : overmatch.friendlyOvermatchLoss;
            if (ki >= losses.size() || losses[ki] <= 0)
                return {0, horizon};
            const auto & turns = enemy ? overmatch.enemyOvermatchTurn : overmatch.friendlyOvermatchTurn;
            return {losses[ki], ki < turns.size() ? turns[ki] : horizon};
        }

        // Only credit evacuation when ferrying an overmatched unit across an impassable foot barrier.
        static MilliFunds ferryEvacSaveFor(
            const FerryEvacOvermatch & ov, MilliFunds replacementCost, double pHp, int tLoad, bool crossBarrier)
        {
            if (!crossBarrier || ov.bookedLoss <= 0 || tLoad >= ov.ovTurn || replacementCost <= 0 || pHp <= 0.0)
                return 0;
            const MilliFunds pLiveCap = combatCapitalLoss(replacementCost, pHp, 0.0);
            return std::min(pLiveCap, ov.bookedLoss);
        }

        static bool ferryPassengerAvailable(const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state, std::span<const std::uint8_t> usedPassenger,
            int passenger, bool forEnemy)
        {
            if (passenger < 0 || static_cast<std::size_t>(passenger) >= self.m_unitCount)
                return false;
            const auto ki = static_cast<std::size_t>(passenger);
            const auto & pawn = self.m_local.units[ki];
            return (usedPassenger.empty() || !usedPassenger[ki]) && pawn.present && pawn.enemy == forEnemy && !pawn.carrying &&
                state.aliveAfterReply[ki] && !state.isLoadBundled[ki] && state.posAfterReply[ki] != INVALID_TILE &&
                state.hpAfterReply[ki] > 0.0;
        }

        struct FerryBoardingBid
        {
            MilliFunds gain{0};
            int loadTurn;
            int actTurn;
            int deliveryTurn{0};
            double trRemHp{0.0};
            std::size_t embarkIndex;
            int passenger{NO_UNIT};
            TilePoint virtualSite{INVALID_TILE};
            TilePoint embarkTile{INVALID_TILE};
            TilePoint dropTile{INVALID_TILE};
            TilePoint unloadTile{INVALID_TILE};
            std::vector<std::pair<int, MilliFunds>> targetReservations;
            std::vector<FerryPropertyReservation> propertyReservations;
        };

        static std::optional<MilliFunds> passengerLocalCounterBonus(
            const UnifiedTeamEvaluator & self,
            const InterceptionEvalCache & interceptCache,
            int pKi, double pHp, TilePoint unloadTile, int interceptionTurns)
        {
            if (!self.m_static || interceptCache.attackers.empty() || !self.unitHasNativeWeapon(pKi) || pHp <= 0.0)
                return 0;
            const bool ctrMelee = self.unitCanCounterAtDistance(pKi, 1);
            const bool ctrRange = self.unitCanCounterOnRangeAttacks(pKi);
            if (!ctrMelee && !ctrRange)
                return 0;
            std::array<MilliFunds, ENTRY_DIRECTIONS.size()> topMelee{};
            MilliFunds rangedBonus = 0;
            for (const auto & att : interceptCache.attackers)
            {
                if (interceptionTurns <= 1 && att.spentTurn0)
                    continue;
                const double attHp = self.postOvermatchSurvivalHpForUnit(
                    att.ki, att.enemy, att.hp, att.cost, interceptionTurns);
                if (attHp <= 0.0)
                    continue;
                const int mDist = manhattanDistance(att.pos, unloadTile);
                const bool ranged = att.maxR > 1 && (att.minR > 1 || mDist > 1);
                if (ranged)
                {
                    if (unitRingWithinTurnsFastReject(
                            self, att.grid, att.pos, unloadTile, att.move, att.minR, att.maxR, interceptionTurns))
                        continue;
                }
                else if (mDist > 1 && unitRingWithinTurnsFastReject(
                             self, att.grid, att.pos, unloadTile, att.move, 1, 1, interceptionTurns))
                {
                    continue;
                }
                const MilliFunds attUb = self.singleAttackerCounterUpperBound(
                    *self.m_static, pKi, pHp, att.ki, att.cost, attHp, att.minR, att.maxR, ctrMelee, ctrRange);
                if (attUb <= 0)
                    continue;
                if (att.maxR <= 1)
                {
                    auto minIt = std::ranges::min_element(topMelee);
                    if (attUb > *minIt)
                        *minIt = attUb;
                }
                else if (!checkedAdd(rangedBonus, attUb))
                {
                    return std::nullopt;
                }
            }
            MilliFunds total = rangedBonus;
            for (const MilliFunds v : topMelee)
            {
                if (v > 0 && !checkedAdd(total, v))
                    return std::nullopt;
            }
            return total;
        }

        static MilliFunds capperDropZeroInterceptUpperBound(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            const UnifiedTeamEvaluator::FerryDropOption & drop,
            int pKi, int actTurn, int minCapTurns, int horizon,
            bool forEnemy, bool passengerRemovedFromStock,
            std::span<const int> claimedProps)
        {
            const std::size_t propBegin = forEnemy ? self.m_static->friendlyFerryPropEnd : 0;
            const std::size_t propEnd = forEnemy
                ? self.m_static->ferryProperties.size() : self.m_static->friendlyFerryPropEnd;
            MilliFunds ub = 0;
            for (const auto & [piInt, _] : drop.propWalkCosts)
            {
                const std::size_t pi = static_cast<std::size_t>(piInt);
                if (pi < propBegin || pi >= propEnd)
                    continue;
                const auto & fp = self.m_static->ferryProperties[pi];
                const int finishOffset = fp.isSilo ? 0 : (minCapTurns - 1);
                const int ownTurn = actTurn + finishOffset;
                const bool useSecond = !forEnemy && passengerRemovedFromStock && fp.bestWalkerKi == pKi;
                const int walkClaim = useSecond ? fp.secondBestWalkTurn : fp.walkClaimTurn;
                const int withoutFerry = std::min(claimedProps[pi], walkClaim);
                if (ownTurn >= withoutFerry || ownTurn >= horizon)
                    continue;
                const MilliFunds g = propValueAtTurn(self, *self.m_static, pi, ownTurn, horizon, &state) -
                    propValueAtTurn(self, *self.m_static, pi, withoutFerry, horizon, &state);
                if (g > 0)
                    checkedAdd(ub, g);
            }
            return ub;
        }

        static std::optional<FerryBoardingBid> quoteFreeFerrySeat(
            const UnifiedTeamEvaluator & self,
            InterceptionEvalCache & interceptCache,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            const UnifiedTeamEvaluator::FriendlyTransportPlanInfo & info,
            const CombatPawn & trPawn, TilePoint trDest, bool forEnemy, int horizon, int unloadDelay,
            std::span<const std::uint8_t> usedPassenger, std::span<const int> usedVirtualCount,
            std::span<const int> loadedNowMask, std::span<const int> convoyCombatKis,
            std::vector<int> & claimedProps, std::vector<MilliFunds> & remTargetCap,
            int onlyPassenger = NO_UNIT, int trStartTurn = 0, double trCurHp = -1.0)
        {
            const double effTrHp = trCurHp >= 0.0
                ? trCurHp
                : state.hpAfterReply[static_cast<std::size_t>(info.trKi)];
            FerryBoardingBid bid{.loadTurn = horizon, .actTurn = horizon, .deliveryTurn = horizon,
                .trRemHp = effTrHp, .embarkIndex = info.embarks.size()};
            if (effTrHp <= 0.0)
                return bid;
            const bool unarmedHull = !self.unitHasNativeWeapon(info.trKi);
            const std::span<const int> passengers = onlyPassenger == NO_UNIT
                ? std::span<const int>{trPawn.compatiblePassengerKis} : std::span<const int>{&onlyPassenger, 1};
            for (const int pKi : passengers)
            {
                if (!ferryPassengerAvailable(self, state, usedPassenger, pKi, forEnemy))
                    continue;
                const auto & pp = self.m_local.units[static_cast<std::size_t>(pKi)];
                const TilePoint pPos = state.posAfterReply[static_cast<std::size_t>(pKi)];
                const double pHp = state.hpAfterReply[static_cast<std::size_t>(pKi)];
                const int pTravelGrid = UnifiedTeamEvaluator::pawnTravelGrid(pp);
                const auto cands = reduceEmbarksForPassenger(
                    self, state, info, trPawn, trDest, pTravelGrid,
                    pPos, std::max(1, pp.movement), unloadDelay, horizon, forEnemy, claimedProps,
                    NO_VIRTUAL_SPAWN, &interceptCache, trStartTurn);
                if (!cands)
                    return std::nullopt;
                const FerryEvacOvermatch pEvacOv = ferryPassengerOvermatch(
                    self, static_cast<std::size_t>(pKi), horizon);
                auto * trMemo = self.m_fast ? self.m_fast->transportMemo.get() : nullptr;
                std::vector<FerryPropertyReservation> localTrialProperties;
                std::vector<std::pair<int, MilliFunds>> localTrialReservations;
                std::vector<std::pair<int, int>> localBestSafeUnload;
                auto & trialProperties = trMemo != nullptr ? trMemo->ferryTrialProperties : localTrialProperties;
                auto & trialReservations = trMemo != nullptr ? trMemo->ferryTrialReservations : localTrialReservations;
                // Track zero-interception (actTurn, tLoad) per unloadTile to prune dominated docks losslessly.
                auto & bestSafeUnload = trMemo != nullptr ? trMemo->ferryBestSafeUnload : localBestSafeUnload;
                if (unarmedHull)
                    bestSafeUnload.assign(self.m_cellCount, {UNIFIED_UNREACHABLE_COST, UNIFIED_UNREACHABLE_COST});
                else
                    bestSafeUnload.clear();
                const bool canPruneCapperUb = unarmedHull && !pp.transportCapacity && pp.capper;
                const int minPassCapTurns = canPruneCapperUb ? capTurnsAtHp(self, pKi, pHp) : 1;
                const bool passRemovedFromStock = !loadedNowMask.empty() && loadedNowMask[static_cast<std::size_t>(pKi)] != 0;
                for (const auto & cand : *cands)
                {
                    if (!fundFerryChoice(self))
                        return std::nullopt;
                    const auto & drop = info.drops[static_cast<std::size_t>(cand.dropIdx)];
                    const std::size_t uCell = static_cast<std::size_t>(drop.unloadTile.y) * static_cast<std::size_t>(self.m_local.width) +
                        static_cast<std::size_t>(drop.unloadTile.x);
                    if (unarmedHull && drop.forCapper && uCell < bestSafeUnload.size())
                    {
                        const auto [safeAct, safeLoad] = bestSafeUnload[uCell];
                        if (safeAct < cand.actTurn || (safeAct == cand.actTurn && safeLoad <= cand.tLoad))
                            continue;
                    }
                    const bool crossBarrier = (pEvacOv.bookedLoss > 0 && cand.tLoad < pEvacOv.ovTurn &&
                        drop.unloadTile != INVALID_TILE &&
                        self.gridTileDistance(pTravelGrid, pPos, drop.unloadTile, false) >= UNIFIED_UNREACHABLE_COST);
                    const MilliFunds candEvacSave = ferryEvacSaveFor(
                        pEvacOv, pp.replacementCost, pHp, cand.tLoad, crossBarrier);
                    const int deliveryTurn = std::max(cand.tLoad, cand.actTurn - unloadDelay);
                    if (canPruneCapperUb && drop.forCapper)
                    {
                        MilliFunds ub = capperDropZeroInterceptUpperBound(
                            self, state, drop, pKi, cand.actTurn, minPassCapTurns, horizon,
                            forEnemy, passRemovedFromStock, claimedProps);
                        const auto localCounter = passengerLocalCounterBonus(
                            self, interceptCache, pKi, pHp, drop.unloadTile, std::max(1, deliveryTurn));
                        if (localCounter && checkedAdd(ub, candEvacSave) && checkedAdd(ub, *localCounter) &&
                            ((bid.gain == 0 && ub <= 0) || (bid.gain > 0 && ub < bid.gain)))
                        {
                            continue;
                        }
                    }
                    trialProperties.clear();
                    trialReservations.clear();
                    double trialTrRemHp = effTrHp;
                    bool zeroIntercept = false;
                    const auto quote = evaluateDeliveryWithInterception(
                        self, interceptCache, state, info.trKi, trDest, pKi, pHp, drop.unloadTile, drop.dropTile, drop,
                        deliveryTurn, cand.actTurn, horizon, false,
                        passRemovedFromStock,
                        claimedProps, &trialProperties, forEnemy, remTargetCap, &trialReservations, convoyCombatKis,
                        effTrHp, false, &trialTrRemHp, &zeroIntercept);
                    changeDropTargetReservations(trialReservations, remTargetCap, false);
                    restoreDropPropertyClaims(trialProperties, claimedProps);
                    if (!quote)
                        return std::nullopt;
                    if (zeroIntercept && unarmedHull && drop.forCapper && uCell < bestSafeUnload.size())
                    {
                        if (std::pair{cand.actTurn, cand.tLoad} < bestSafeUnload[uCell])
                            bestSafeUnload[uCell] = {cand.actTurn, cand.tLoad};
                    }
                    MilliFunds dVal = *quote;
                    if (candEvacSave > 0)
                        checkedAdd(dVal, candEvacSave);
                    const std::size_t candEmbIdx = static_cast<std::size_t>(cand.embIdx);
                    const bool betterCand = dVal > bid.gain ||
                        (dVal == bid.gain && bid.gain > 0 &&
                         std::tuple{cand.tLoad, cand.actTurn, candEmbIdx, drop.dropTile.y, drop.dropTile.x, drop.unloadTile.y, drop.unloadTile.x} <
                         std::tuple{bid.loadTurn, bid.actTurn, bid.embarkIndex, bid.dropTile.y, bid.dropTile.x, bid.unloadTile.y, bid.unloadTile.x});
                    if (betterCand)
                    {
                        bid.gain = dVal;
                        bid.loadTurn = cand.tLoad;
                        bid.actTurn = cand.actTurn;
                        bid.deliveryTurn = deliveryTurn;
                        bid.trRemHp = trialTrRemHp;
                        bid.embarkIndex = candEmbIdx;
                        bid.passenger = pKi;
                        bid.virtualSite = INVALID_TILE;
                        bid.embarkTile = info.embarks[candEmbIdx].embarkTile;
                        bid.dropTile = drop.dropTile;
                        bid.unloadTile = drop.unloadTile;
                        bid.targetReservations = trialReservations;
                        bid.propertyReservations = trialProperties;
                    }
                }
            }
            if (onlyPassenger != NO_UNIT)
                return bid;
            for (const auto & vp : info.virtualPassengers)
            {
                if (vp.isEnemy != forEnemy || vp.siteTile == INVALID_TILE)
                    continue;
                const std::size_t sCell = static_cast<std::size_t>(vp.siteTile.y) * static_cast<std::size_t>(self.m_local.width) +
                    static_cast<std::size_t>(vp.siteTile.x);
                if (sCell >= usedVirtualCount.size())
                    continue;
                bool siteBlockedNow = (trStartTurn == 0 && trDest == vp.siteTile);
                if (!siteBlockedNow && trStartTurn == 0 && sCell < interceptCache.anyOccCell.size())
                {
                    siteBlockedNow = interceptCache.anyOccCell[sCell] != 0;
                }
                else if (!siteBlockedNow && trStartTurn == 0)
                {
                    for (std::size_t u = 0; u < self.m_local.units.size() && !siteBlockedNow; ++u)
                    {
                        const auto & up = self.m_local.units[u];
                        if (!up.present || state.aliveAfterReply[u] == 0)
                            continue;
                        if (!up.enemy && state.isLoadBundled[u] != 0)
                            continue;
                        if (state.posAfterReply[u] == vp.siteTile)
                            siteBlockedNow = true;
                    }
                }
                if (siteBlockedNow)
                    continue;
                const int spawnOffset = static_cast<int>(usedVirtualCount[sCell]);
                if (spawnOffset >= horizon)
                    continue;
                const auto vCands = reduceEmbarksForPassenger(
                    self, state, info, trPawn, trDest, vp.gridId,
                    vp.siteTile, vp.movement, unloadDelay, horizon, forEnemy, claimedProps, spawnOffset, &interceptCache, trStartTurn);
                if (!vCands)
                    return std::nullopt;
                auto * trMemo = self.m_fast ? self.m_fast->transportMemo.get() : nullptr;
                std::vector<FerryPropertyReservation> localTrialProperties;
                std::vector<int> localBestVirtUnloadAct;
                auto & trialProperties = trMemo != nullptr ? trMemo->ferryTrialProperties : localTrialProperties;
                auto & bestVirtUnloadAct = trMemo != nullptr ? trMemo->ferryBestVirtUnloadAct : localBestVirtUnloadAct;
                bestVirtUnloadAct.assign(self.m_cellCount, UNIFIED_UNREACHABLE_COST);
                for (const auto & cand : *vCands)
                {
                    if (!fundFerryChoice(self))
                        return std::nullopt;
                    const auto & drop = info.drops[static_cast<std::size_t>(cand.dropIdx)];
                    const std::size_t uCell = static_cast<std::size_t>(drop.unloadTile.y) * static_cast<std::size_t>(self.m_local.width) +
                        static_cast<std::size_t>(drop.unloadTile.x);
                    if (uCell < bestVirtUnloadAct.size() && bestVirtUnloadAct[uCell] <= cand.actTurn)
                        continue;
                    if (uCell < bestVirtUnloadAct.size())
                        bestVirtUnloadAct[uCell] = cand.actTurn;
                    trialProperties.clear();
                    const auto quote = virtualDropValueFor(
                        self, state, vp, drop, cand.actTurn, spawnOffset, horizon,
                        claimedProps, &trialProperties, forEnemy, &interceptCache);
                    restoreDropPropertyClaims(trialProperties, claimedProps);
                    if (!quote)
                        return std::nullopt;
                    const MilliFunds dVal = *quote;
                    const std::size_t candEmbIdx = static_cast<std::size_t>(cand.embIdx);
                    const int deliveryTurn = std::max(cand.tLoad, cand.actTurn - unloadDelay);
                    const bool betterCand = dVal > bid.gain ||
                        (dVal == bid.gain && bid.gain > 0 &&
                         std::tuple{cand.tLoad, cand.actTurn, candEmbIdx, drop.dropTile.y, drop.dropTile.x, drop.unloadTile.y, drop.unloadTile.x} <
                         std::tuple{bid.loadTurn, bid.actTurn, bid.embarkIndex, bid.dropTile.y, bid.dropTile.x, bid.unloadTile.y, bid.unloadTile.x});
                    if (betterCand)
                    {
                        bid.gain = dVal;
                        bid.loadTurn = cand.tLoad;
                        bid.actTurn = cand.actTurn;
                        bid.deliveryTurn = deliveryTurn;
                        bid.trRemHp = effTrHp;
                        bid.embarkIndex = candEmbIdx;
                        bid.passenger = NO_UNIT;
                        bid.virtualSite = vp.siteTile;
                        bid.embarkTile = info.embarks[candEmbIdx].embarkTile;
                        bid.dropTile = drop.dropTile;
                        bid.unloadTile = drop.unloadTile;
                        bid.targetReservations.clear();
                        bid.propertyReservations = trialProperties;
                    }
                }
            }
            return bid;
        }

        // Co-board an additional passenger onto an already-committed voyage without cloning the transport hull.
        static std::optional<FerryBoardingBid> quoteCoBoardSeat(
            const UnifiedTeamEvaluator & self,
            InterceptionEvalCache & interceptCache,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            const UnifiedTeamEvaluator::FriendlyTransportPlanInfo & info,
            const CombatPawn & trPawn, TilePoint trDest, bool forEnemy, int horizon, int unloadDelay,
            TilePoint voyageEmbarkTile, int voyageLoadTurn,
            TilePoint curDropTile, int curDeliveryTurn, double trCurHp,
            std::span<const TilePoint> usedUnloadTilesAtCurDrop,
            std::span<const std::uint8_t> usedPassenger,
            std::span<const int> loadedNowMask, std::span<const int> convoyCombatKis,
            std::vector<int> & claimedProps, std::vector<MilliFunds> & remTargetCap)
        {
            FerryBoardingBid bid{.loadTurn = voyageLoadTurn, .actTurn = horizon, .deliveryTurn = horizon,
                .trRemHp = trCurHp, .embarkIndex = info.embarks.size()};
            if (trCurHp <= 0.0 || voyageEmbarkTile == INVALID_TILE || curDropTile == INVALID_TILE || curDeliveryTurn >= horizon)
                return bid;
            const std::size_t curDropCell = static_cast<std::size_t>(curDropTile.y) * static_cast<std::size_t>(self.m_local.width) +
                static_cast<std::size_t>(curDropTile.x);
            const bool unarmedHull = !self.unitHasNativeWeapon(info.trKi);
            for (const int pKi : trPawn.compatiblePassengerKis)
            {
                if (!ferryPassengerAvailable(self, state, usedPassenger, pKi, forEnemy))
                    continue;
                const auto & pp = self.m_local.units[static_cast<std::size_t>(pKi)];
                const TilePoint pPos = state.posAfterReply[static_cast<std::size_t>(pKi)];
                const double pHp = state.hpAfterReply[static_cast<std::size_t>(pKi)];
                const int pGrid = UnifiedTeamEvaluator::pawnTravelGrid(pp);
                const int pMove = std::max(1, pp.movement);
                const int pT = self.gridTurnSteppedTurns(pGrid, pPos, voyageEmbarkTile, pMove, false);
                if (pT >= UNIFIED_UNREACHABLE_COST || std::max(1, pT) > voyageLoadTurn)
                    continue;
                const bool pIsCapper = transportHasCapperCargo(self, pKi);
                const FerryEvacOvermatch pEvacOv = ferryPassengerOvermatch(
                    self, static_cast<std::size_t>(pKi), horizon);
                const bool canPruneCapperUb = unarmedHull && !pp.transportCapacity && pp.capper;
                const int minPassCapTurns = canPruneCapperUb ? capTurnsAtHp(self, pKi, pHp) : 1;
                const bool passRemovedFromStock = !loadedNowMask.empty() && loadedNowMask[static_cast<std::size_t>(pKi)] != 0;
                auto * trMemo = self.m_fast ? self.m_fast->transportMemo.get() : nullptr;
                std::vector<FerryPropertyReservation> localTrialProperties;
                std::vector<std::pair<int, MilliFunds>> localTrialReservations;
                auto & trialProperties = trMemo != nullptr ? trMemo->ferryTrialProperties : localTrialProperties;
                auto & trialReservations = trMemo != nullptr ? trMemo->ferryTrialReservations : localTrialReservations;
                for (const auto & drop : info.drops)
                {
                    if (!fundFerryChoice(self))
                        return std::nullopt;
                    if (drop.passengerGridId != pGrid || drop.forCapper != pIsCapper ||
                        drop.dropTile == INVALID_TILE || drop.unloadTile == INVALID_TILE)
                        continue;
                    int deliveryTurn = curDeliveryTurn;
                    bool sameDockSameTurn = (drop.dropTile == curDropTile);
                    if (sameDockSameTurn)
                    {
                        if (std::ranges::find(usedUnloadTilesAtCurDrop, drop.unloadTile) != usedUnloadTilesAtCurDrop.end())
                            continue;
                    }
                    else
                    {
                        const auto & trDistVec = resolveDropTrDist(info, drop);
                        if (curDropCell >= trDistVec.size() ||
                            trDistVec[curDropCell] >= std::numeric_limits<std::int32_t>::max())
                            continue;
                        const int sailT = TeamValueDetail::turnSteppedTurns(trDistVec[curDropCell], info.trMove);
                        deliveryTurn = curDeliveryTurn + std::max(1, sailT);
                    }
                    const bool blockedNow = sameDockSameTurn
                        ? tileOccupiedByOpponent(self, state, drop.unloadTile, forEnemy, &interceptCache)
                        : dropBlockedByOpponent(self, state, drop, forEnemy, &interceptCache);
                    if (blockedNow)
                    {
                        ++deliveryTurn;
                        sameDockSameTurn = false;
                    }
                    const int actTurn = deliveryTurn + unloadDelay;
                    if (actTurn >= horizon)
                        continue;
                    const bool crossBarrier = (pEvacOv.bookedLoss > 0 && voyageLoadTurn < pEvacOv.ovTurn &&
                        drop.unloadTile != INVALID_TILE &&
                        self.gridTileDistance(pGrid, pPos, drop.unloadTile, false) >= UNIFIED_UNREACHABLE_COST);
                    const MilliFunds candEvacSave = ferryEvacSaveFor(
                        pEvacOv, pp.replacementCost, pHp, voyageLoadTurn, crossBarrier);
                    if (canPruneCapperUb && drop.forCapper)
                    {
                        MilliFunds ub = capperDropZeroInterceptUpperBound(
                            self, state, drop, pKi, actTurn, minPassCapTurns, horizon,
                            forEnemy, passRemovedFromStock, claimedProps);
                        const auto localCounter = passengerLocalCounterBonus(
                            self, interceptCache, pKi, pHp, drop.unloadTile, std::max(1, deliveryTurn));
                        if (localCounter && checkedAdd(ub, candEvacSave) && checkedAdd(ub, *localCounter) &&
                            ((bid.gain == 0 && ub <= 0) || (bid.gain > 0 && ub < bid.gain)))
                        {
                            continue;
                        }
                    }
                    trialProperties.clear();
                    trialReservations.clear();
                    double trialTrRemHp = trCurHp;
                    const auto quote = evaluateDeliveryWithInterception(
                        self, interceptCache, state, info.trKi, trDest, pKi, pHp, drop.unloadTile, drop.dropTile, drop,
                        deliveryTurn, actTurn, horizon, false,
                        passRemovedFromStock,
                        claimedProps, &trialProperties, forEnemy, remTargetCap, &trialReservations, convoyCombatKis,
                        trCurHp, sameDockSameTurn, &trialTrRemHp);
                    changeDropTargetReservations(trialReservations, remTargetCap, false);
                    restoreDropPropertyClaims(trialProperties, claimedProps);
                    if (!quote)
                        return std::nullopt;
                    MilliFunds dVal = *quote;
                    if (candEvacSave > 0)
                        checkedAdd(dVal, candEvacSave);
                    if (dVal > bid.gain ||
                        (dVal == bid.gain && bid.gain > 0 &&
                         std::tuple{deliveryTurn, actTurn, pKi, drop.dropTile.y, drop.dropTile.x, drop.unloadTile.y, drop.unloadTile.x} <
                         std::tuple{bid.deliveryTurn, bid.actTurn, bid.passenger, bid.dropTile.y, bid.dropTile.x, bid.unloadTile.y, bid.unloadTile.x}))
                    {
                        bid.gain = dVal;
                        bid.loadTurn = voyageLoadTurn;
                        bid.actTurn = actTurn;
                        bid.deliveryTurn = deliveryTurn;
                        bid.trRemHp = trialTrRemHp;
                        bid.passenger = pKi;
                        bid.embarkTile = voyageEmbarkTile;
                        bid.dropTile = drop.dropTile;
                        bid.unloadTile = drop.unloadTile;
                        bid.targetReservations = trialReservations;
                        bid.propertyReservations = trialProperties;
                    }
                }
            }
            return bid;
        }

        struct FerryAssignmentConflict
        {
            std::size_t hullRow;
            std::size_t passengerColumn;
        };

        static std::optional<std::vector<std::size_t>> solveFerryActorAssignment(
            std::vector<MilliFunds> & weights, std::size_t columns, std::span<const FerryAssignmentConflict> conflicts,
            std::int64_t & work)
        {
            const std::size_t rows = weights.size() / columns;
            std::vector<std::size_t> best(rows, columns);
            __int128 bestValue = 0;
            const auto search = [&](auto && recurse) -> bool {
                const auto assignment = TeamValueDetail::solveMaxWeightUnitAssignment(weights, columns, work);
                if (!assignment)
                    return false;
                if (work < 0 || rows > static_cast<std::uint64_t>(work))
                    return false;
                work -= static_cast<std::int64_t>(rows);
                __int128 value = 0;
                for (std::size_t row = 0; row < rows; ++row)
                {
                    if ((*assignment)[row] < columns)
                        value += weights[row * columns + (*assignment)[row]];
                }
                if (value <= bestValue)
                    return true;

                for (const auto & conflict : conflicts)
                {
                    if (work < 0 || rows + 1 > static_cast<std::uint64_t>(work))
                        return false;
                    work -= static_cast<std::int64_t>(rows + 1);
                    const bool boards = std::ranges::find(*assignment, conflict.passengerColumn) != assignment->end();
                    if (!boards || (*assignment)[conflict.hullRow] == columns)
                        continue;

                    // Every feasible result forbids either the hull's voyage or
                    // that same actor being carried. The relaxed result bounds both.
                    const auto branch = [&](std::size_t offset, std::size_t stride, std::size_t count) {
                        if (work < 0 || count > static_cast<std::uint64_t>(work) / 2)
                            return false;
                        work -= 2 * static_cast<std::int64_t>(count);
                        std::vector<MilliFunds> previous;
                        previous.reserve(count);
                        for (std::size_t i = 0; i < count; ++i)
                            previous.push_back(std::exchange(weights[offset + i * stride], MilliFunds{0}));
                        const bool complete = recurse(recurse);
                        for (std::size_t i = 0; i < count; ++i)
                            weights[offset + i * stride] = previous[i];
                        return complete;
                    };
                    return branch(conflict.hullRow * columns, 1, columns) &&
                        branch(conflict.passengerColumn, columns, rows);
                }
                bestValue = value;
                best = *assignment;
                return true;
            };
            if (!search(search))
                return std::nullopt;
            return best;
        }

        struct FerryAssignmentResult
        {
            bool applicable{false};
            MilliFunds gain{0};
        };

        static std::optional<FerryAssignmentResult> tryIndependentFerryAssignment(
            const UnifiedTeamEvaluator & self,
            InterceptionEvalCache & interceptCache,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            std::span<const int> transportIndexOrder,
            std::span<const UnloadDropRecord> unloadDrops, std::span<const LoadActionRecord> loadActions,
            bool forEnemy, int horizon, int unloadDelay,
            std::vector<int> & claimedProps, std::vector<MilliFunds> & remTargetCap,
            std::vector<UnifiedTeamEvaluator::WorkerEvalResult::TransportWinEntry> * winEntriesOut)
        {
            // Loaded deliveries and virtual purchases need dated shared-resource
            // replay before the passenger graph can be treated as independent.
            if (!unloadDrops.empty() || !loadActions.empty())
                return FerryAssignmentResult{};

            struct FerryRow
            {
                const UnifiedTeamEvaluator::FriendlyTransportPlanInfo * transport;
                std::vector<FerryBoardingBid> bids;
            };
            std::vector<FerryRow> rows;
            if (transportIndexOrder.size() < 2)
                return FerryAssignmentResult{};
            for (const int index : transportIndexOrder)
            {
                if (!fundFerryChoice(self))
                    return std::nullopt;
                const auto & info = self.m_static->friendlyTransports[static_cast<std::size_t>(index)];
                if (info.trKi < 0 || static_cast<std::size_t>(info.trKi) >= self.m_unitCount)
                    continue;
                const auto ki = static_cast<std::size_t>(info.trKi);
                const auto & pawn = self.m_local.units[ki];
                if (pawn.enemy != forEnemy || !state.aliveAfterReply[ki] || state.isLoadBundled[ki] ||
                    state.posAfterReply[ki] == INVALID_TILE)
                    continue;
                if (!pawn.loadedCargoKis.empty() || !info.virtualPassengers.empty())
                    return FerryAssignmentResult{};
                if (info.loadingPlace <= 0 || pawn.compatiblePassengerKis.empty())
                    continue;
                if (info.loadingPlace > 1)
                {
                    int candidate = NO_UNIT;
                    for (const int passenger : pawn.compatiblePassengerKis)
                    {
                        if (!fundFerryChoice(self))
                            return std::nullopt;
                        if (!ferryPassengerAvailable(self, state, {}, passenger, forEnemy))
                            continue;
                        if (candidate != NO_UNIT && passenger != candidate)
                            return FerryAssignmentResult{};
                        candidate = passenger;
                    }
                }
                rows.push_back({&info, {}});
            }
            if (rows.size() < 2)
                return FerryAssignmentResult{};

            // Even an unchosen drop can be repriced when another ferry moves a claim.
            auto * memo = self.m_fast ? self.m_fast->transportMemo.get() : nullptr;
            std::vector<std::uint32_t> localTileGen;
            std::vector<int> localTileOwner;
            std::vector<std::uint32_t> localPropGen;
            std::vector<int> localPropOwner;
            std::vector<std::uint32_t> localTgtGen;
            std::vector<int> localTgtOwner;
            auto & tileGen = memo != nullptr ? memo->indepTileGen : localTileGen;
            auto & tileOwner = memo != nullptr ? memo->indepTileOwner : localTileOwner;
            auto & propGen = memo != nullptr ? memo->indepPropGen : localPropGen;
            auto & propOwner = memo != nullptr ? memo->indepPropOwner : localPropOwner;
            auto & tgtGen = memo != nullptr ? memo->indepTargetGen : localTgtGen;
            auto & tgtOwner = memo != nullptr ? memo->indepTargetOwner : localTgtOwner;
            const std::size_t propCap = self.m_static->ferryProperties.size();
            const std::size_t tgtCap = self.m_unitCount;
            std::uint32_t gen = 1;
            if (memo != nullptr)
            {
                if (++memo->indepGen == 0)
                {
                    std::fill(tileGen.begin(), tileGen.end(), 0);
                    std::fill(propGen.begin(), propGen.end(), 0);
                    std::fill(tgtGen.begin(), tgtGen.end(), 0);
                    memo->indepGen = 1;
                }
                gen = memo->indepGen;
            }
            if (tileGen.size() < self.m_cellCount)
            {
                tileGen.assign(self.m_cellCount, 0);
                tileOwner.assign(self.m_cellCount, NO_UNIT);
            }
            if (propGen.size() < propCap)
            {
                propGen.assign(propCap, 0);
                propOwner.assign(propCap, NO_UNIT);
            }
            if (tgtGen.size() < tgtCap)
            {
                tgtGen.assign(tgtCap, 0);
                tgtOwner.assign(tgtCap, NO_UNIT);
            }
            const auto reserveStamped = [gen](std::vector<std::uint32_t> & g, std::vector<int> & o,
                                              std::size_t idx, int carrier) {
                if (idx >= g.size())
                    return false;
                if (g[idx] != gen)
                {
                    g[idx] = gen;
                    o[idx] = carrier;
                    return true;
                }
                return o[idx] == carrier;
            };
            const auto reserveTile = [&](TilePoint tile, int carrier) {
                if (tile.x < 0 || tile.x >= self.m_local.width || tile.y < 0 || tile.y >= self.m_local.height)
                    return false;
                const std::size_t cell = static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(self.m_local.width) +
                    static_cast<std::size_t>(tile.x);
                return reserveStamped(tileGen, tileOwner, cell, carrier);
            };
            for (const auto & row : rows)
            {
                const auto & info = *row.transport;
                if (!reserveTile(state.posAfterReply[static_cast<std::size_t>(info.trKi)], info.trKi))
                    return FerryAssignmentResult{};
                for (const auto & embark : info.embarks)
                {
                    if (!fundFerryChoice(self))
                        return std::nullopt;
                    if (!reserveTile(embark.embarkTile, info.trKi))
                        return FerryAssignmentResult{};
                }
                for (const auto & drop : info.drops)
                {
                    if (!fundFerryChoice(self))
                        return std::nullopt;
                    if (!reserveTile(drop.dropTile, info.trKi) || !reserveTile(drop.unloadTile, info.trKi))
                        return FerryAssignmentResult{};
                    const auto & resources = drop.forCapper ? drop.propWalkCosts : drop.reachableEnemies;
                    auto & rGen = drop.forCapper ? propGen : tgtGen;
                    auto & rOwn = drop.forCapper ? propOwner : tgtOwner;
                    for (const auto & [resource, distance] : resources)
                    {
                        if (!fundFerryChoice(self))
                            return std::nullopt;
                        if (resource < 0 || !reserveStamped(rGen, rOwn, static_cast<std::size_t>(resource), info.trKi))
                            return FerryAssignmentResult{};
                    }
                }
            }

            std::vector<int> passengers;
            for (auto & row : rows)
            {
                const auto & info = *row.transport;
                const auto ki = static_cast<std::size_t>(info.trKi);
                const auto & pawn = self.m_local.units[ki];
                for (const int passenger : pawn.compatiblePassengerKis)
                {
                    if (!fundFerryChoice(self))
                        return std::nullopt;
                    if (passenger < 0 || static_cast<std::size_t>(passenger) >= self.m_unitCount)
                        continue;
                    auto bid = quoteFreeFerrySeat(self, interceptCache, state, info, pawn, state.posAfterReply[ki], forEnemy, horizon,
                        unloadDelay, {}, {}, {}, {}, claimedProps, remTargetCap, passenger);
                    if (!bid)
                        return std::nullopt;
                    if (bid->gain <= 0)
                        continue;
                    passengers.push_back(passenger);
                    row.bids.push_back(std::move(*bid));
                }
            }
            std::ranges::sort(passengers);
            passengers.erase(std::ranges::unique(passengers).begin(), passengers.end());
            if (passengers.empty())
                return FerryAssignmentResult{true, 0};
            const auto cells = static_cast<__int128>(rows.size()) * passengers.size();
            if (cells > self.m_work || cells > std::vector<MilliFunds>{}.max_size())
                return std::nullopt;
            self.m_work -= static_cast<std::int64_t>(cells);
            std::vector<MilliFunds> weights(static_cast<std::size_t>(cells));
            for (std::size_t row = 0; row < rows.size(); ++row)
            {
                for (const auto & bid : rows[row].bids)
                {
                    const auto column = std::ranges::lower_bound(passengers, bid.passenger) - passengers.begin();
                    weights[row * passengers.size() + static_cast<std::size_t>(column)] = bid.gain;
                }
            }
            std::vector<FerryAssignmentConflict> conflicts;
            for (std::size_t row = 0; row < rows.size(); ++row)
            {
                if (!fundFerryChoice(self))
                    return std::nullopt;
                const int hull = rows[row].transport->trKi;
                const auto column = std::ranges::lower_bound(passengers, hull);
                if (column != passengers.end() && *column == hull)
                    conflicts.push_back({row, static_cast<std::size_t>(column - passengers.begin())});
            }
            const auto solution = solveFerryActorAssignment(weights, passengers.size(), conflicts, self.m_work);
            if (!solution)
                return std::nullopt;

            MilliFunds total = 0;
            std::vector<std::uint8_t> usedPassenger(self.m_unitCount, 0);
            std::vector<int> usedVirtualCount(self.m_cellCount, 0);
            for (const auto & row : rows)
            {
                if (row.transport->trKi >= 0 && static_cast<std::size_t>(row.transport->trKi) < usedPassenger.size())
                    usedPassenger[static_cast<std::size_t>(row.transport->trKi)] = 1;
            }
            struct ActiveHullVoyage
            {
                const UnifiedTeamEvaluator::FriendlyTransportPlanInfo * transport;
                TilePoint curTile{INVALID_TILE};
                int curTurn{0};
                double curHp{0.0};
            };
            std::vector<ActiveHullVoyage> activeHulls;
            for (std::size_t row = 0; row < rows.size(); ++row)
            {
                const auto column = (*solution)[row];
                if (column == passengers.size())
                    continue;
                const auto & bids = rows[row].bids;
                const auto bid = std::ranges::find(bids, passengers[column], &FerryBoardingBid::passenger);
                if (!checkedAdd(total, bid->gain))
                    return std::nullopt;
                if (bid->passenger >= 0 && static_cast<std::size_t>(bid->passenger) < usedPassenger.size())
                    usedPassenger[static_cast<std::size_t>(bid->passenger)] = 1;
                acceptDropPropertyClaims(bid->propertyReservations, claimedProps);
                changeDropTargetReservations(bid->targetReservations, remTargetCap, true);
                if (winEntriesOut != nullptr && bid->embarkTile != INVALID_TILE)
                    winEntriesOut->push_back({rows[row].transport->trKi, bid->embarkTile, 0});
                if (bid->dropTile != INVALID_TILE && bid->trRemHp > 0.0)
                    activeHulls.push_back({rows[row].transport, bid->dropTile, bid->deliveryTurn, bid->trRemHp});
            }
            // Dispatch return voyages globally by best gain across surviving hulls for order invariance.
            for (;;)
            {
                std::size_t bestIdx = activeHulls.size();
                FerryBoardingBid bestReturn{.loadTurn = horizon, .actTurn = horizon, .deliveryTurn = horizon};
                for (std::size_t hi = 0; hi < activeHulls.size(); ++hi)
                {
                    const auto & ah = activeHulls[hi];
                    if (ah.curHp <= 0.0 || ah.curTile == INVALID_TILE || ah.curTurn + unloadDelay >= horizon)
                        continue;
                    const auto & trPawn = self.m_local.units[static_cast<std::size_t>(ah.transport->trKi)];
                    const auto nextBid = quoteFreeFerrySeat(
                        self, interceptCache, state, *ah.transport, trPawn, ah.curTile, forEnemy, horizon, unloadDelay,
                        usedPassenger, usedVirtualCount, {}, {}, claimedProps, remTargetCap, NO_UNIT, ah.curTurn, ah.curHp);
                    if (!nextBid)
                        return std::nullopt;
                    if (nextBid->gain <= 0 || (nextBid->passenger == NO_UNIT && nextBid->virtualSite == INVALID_TILE) ||
                        nextBid->dropTile == INVALID_TILE)
                        continue;
                    const bool isBetter = bestIdx == activeHulls.size() || nextBid->gain > bestReturn.gain ||
                        (nextBid->gain == bestReturn.gain &&
                         std::tuple{nextBid->deliveryTurn, nextBid->actTurn, ah.transport->trKi} <
                         std::tuple{bestReturn.deliveryTurn, bestReturn.actTurn, activeHulls[bestIdx].transport->trKi});
                    if (isBetter)
                    {
                        bestIdx = hi;
                        bestReturn = std::move(*nextBid);
                    }
                }
                if (bestIdx >= activeHulls.size())
                    break;
                if (bestReturn.passenger != NO_UNIT)
                {
                    usedPassenger[static_cast<std::size_t>(bestReturn.passenger)] = 1;
                }
                else if (bestReturn.virtualSite != INVALID_TILE)
                {
                    const std::size_t vCell = static_cast<std::size_t>(bestReturn.virtualSite.y) * static_cast<std::size_t>(self.m_local.width) +
                        static_cast<std::size_t>(bestReturn.virtualSite.x);
                    if (vCell < usedVirtualCount.size())
                        ++usedVirtualCount[vCell];
                }
                acceptDropPropertyClaims(bestReturn.propertyReservations, claimedProps);
                changeDropTargetReservations(bestReturn.targetReservations, remTargetCap, true);
                if (!checkedAdd(total, bestReturn.gain))
                    return std::nullopt;
                activeHulls[bestIdx].curTile = bestReturn.dropTile;
                activeHulls[bestIdx].curTurn = bestReturn.deliveryTurn;
                activeHulls[bestIdx].curHp = bestReturn.trRemHp;
            }
            return FerryAssignmentResult{true, total};
        }

        static std::optional<MilliFunds> evaluateTransportForSide(
            const UnifiedTeamEvaluator & self,
            const ReplyPassEvaluation & eval,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            std::span<const UnloadDropRecord> unloadDrops,
            std::span<const LoadActionRecord> loadActions,
            std::span<const int> transportIndexOrder,
            bool forEnemy,
            int horizon,
            std::vector<int> & claimedProps,
            std::vector<MilliFunds> & remTargetCap,
            std::vector<UnifiedTeamEvaluator::WorkerEvalResult::TransportWinEntry> * winEntriesOut)
        {
            if (!self.m_static || self.m_static->friendlyTransports.empty())
                return 0;
            const int unloadDelay = self.m_local.transporterRefresh ? UNLOAD_DELAY_SAME_TURN_REFRESH : UNLOAD_DELAY_NEXT_TURN;
            InterceptionEvalCache localInterceptCache;
            const std::size_t sideSlot = forEnemy ? 1U : 0U;
            InterceptionEvalCache & interceptCache = (self.m_fast && self.m_fast->transportMemo)
                ? self.m_fast->transportMemo->interceptCacheScratch[sideSlot] : localInterceptCache;
            populateInterceptionEvalCache(self, eval, state, unloadDrops, forEnemy, interceptCache);
            const auto independent = tryIndependentFerryAssignment(self, interceptCache, state, transportIndexOrder, unloadDrops, loadActions,
                forEnemy, horizon, unloadDelay, claimedProps, remTargetCap, winEntriesOut);
            if (!independent)
                return std::nullopt;
            if (independent->applicable)
                return independent->gain;
            auto * trMemo = self.m_fast ? self.m_fast->transportMemo.get() : nullptr;
            std::vector<std::uint8_t> localUsedPassenger;
            std::vector<int> localUsedVirtualCount;
            std::vector<int> localLoadedNowMask;
            std::vector<int> localConvoyCombatKis;
            auto & usedPassenger = trMemo != nullptr ? trMemo->evalUsedPassenger : localUsedPassenger;
            auto & usedVirtualCount = trMemo != nullptr ? trMemo->evalUsedVirtualCount : localUsedVirtualCount;
            auto & loadedNowMask = trMemo != nullptr ? trMemo->evalLoadedNowMask : localLoadedNowMask;
            auto & convoyCombatKis = trMemo != nullptr ? trMemo->evalConvoyCombatKis : localConvoyCombatKis;
            usedPassenger.assign(self.m_unitCount, 0);
            usedVirtualCount.assign(self.m_cellCount, 0);
            loadedNowMask.assign(self.m_unitCount, 0);
            for (const auto & lr : loadActions)
            {
                if (lr.passKi >= 0 && static_cast<std::size_t>(lr.passKi) < self.m_unitCount)
                    loadedNowMask[static_cast<std::size_t>(lr.passKi)] = 1;
            }
            // Pool convoy combat cargo so multi-Lander beaches unlock guarded towns/artillery screens (Phase D 14d-3).
            convoyCombatKis.clear();
            for (const int idx : transportIndexOrder)
            {
                const auto & tInfo = self.m_static->friendlyTransports[static_cast<std::size_t>(idx)];
                if (tInfo.trKi < 0 || static_cast<std::size_t>(tInfo.trKi) >= self.m_local.units.size())
                    continue;
                const auto & tp = self.m_local.units[static_cast<std::size_t>(tInfo.trKi)];
                if (tp.enemy != forEnemy || state.aliveAfterReply[static_cast<std::size_t>(tInfo.trKi)] == 0)
                    continue;
                for (const int cKi : tp.loadedCargoKis)
                {
                    if (cKi >= 0 && static_cast<std::size_t>(cKi) < self.m_local.units.size() &&
                        self.unitHasNativeWeapon(cKi) && !self.m_local.units[static_cast<std::size_t>(cKi)].capper)
                        convoyCombatKis.push_back(cKi);
                }
            }
            std::vector<int> unloadedCombatKis;
            for (const auto & ud : unloadDrops)
            {
                if (ud.forEnemy != forEnemy || ud.cargoKi < 0 ||
                    static_cast<std::size_t>(ud.cargoKi) >= self.m_local.units.size())
                    continue;
                if (self.unitHasNativeWeapon(ud.cargoKi) && !self.m_local.units[static_cast<std::size_t>(ud.cargoKi)].capper)
                    unloadedCombatKis.push_back(ud.cargoKi);
            }
            MilliFunds sideTotal = 0;

            for (const int idx : transportIndexOrder)
            {
                const auto & info = self.m_static->friendlyTransports[static_cast<std::size_t>(idx)];
                const int trKi = info.trKi;
                if (trKi < 0 || static_cast<std::size_t>(trKi) >= self.m_local.units.size())
                    continue;
                const auto & trPawn = self.m_local.units[static_cast<std::size_t>(trKi)];
                if (trPawn.enemy != forEnemy || state.aliveAfterReply[static_cast<std::size_t>(trKi)] == 0)
                    continue;
                if (!trPawn.enemy && state.isLoadBundled[static_cast<std::size_t>(trKi)] != 0)
                    continue;
                const TilePoint trDest = state.posAfterReply[static_cast<std::size_t>(trKi)];
                if (trDest == INVALID_TILE)
                    continue;

                // 1. Evaluate active ACTION_UNLOAD cargo delivered this turn.
                std::vector<int> unloadedCargoKis;
                for (const auto & ud : unloadDrops)
                {
                    if (ud.trKi != trKi || ud.forEnemy != forEnemy)
                        continue;
                    unloadedCargoKis.push_back(ud.cargoKi);
                    const int cKi = ud.cargoKi;
                    if (cKi < 0 || static_cast<std::size_t>(cKi) >= self.m_local.units.size())
                        continue;
                    // Same-turn load+unload already cleared isLoadBundled and moved posAfterReply for stock/forward.
                    if (loadedNowMask[static_cast<std::size_t>(cKi)] != 0)
                        continue;
                    const auto & cp = self.m_local.units[static_cast<std::size_t>(cKi)];
                    const int cGrid = UnifiedTeamEvaluator::pawnTravelGrid(cp);
                    const bool asCapper = transportHasCapperCargo(self, cKi);
                    const bool isNested = cp.transportCapacity && cp.loadingPlace > 0;
                    const int actTurn = (self.m_local.transporterRefresh && !cp.cargoHasMoved) ? 0 : 1;
                    const auto [cMinR, cMaxR] = (!asCapper && self.unitHasNativeWeapon(cKi))
                        ? self.unitAttackRange(cKi) : std::pair{1, 1};
                    const int effMinR = std::max(1, cMinR);
                    const int effMaxR = std::max(effMinR, cMaxR);

                    UnloadExactDropKey uKey{cGrid,
                        static_cast<std::size_t>(ud.unloadTile.y) * static_cast<std::size_t>(self.m_local.width) +
                            static_cast<std::size_t>(ud.unloadTile.x),
                        forEnemy, asCapper, isNested, std::max(1, cp.movement), capTurnsAtHp(self, cKi, cargoHpFallback(cp)),
                        effMinR, effMaxR};
                    UnifiedTeamEvaluator::FerryDropOption dropObj;
                    const UnifiedTeamEvaluator::FerryDropOption * dropPtr = nullptr;
                    if (self.m_fast && self.m_fast->transportMemo)
                    {
                        if (const auto uIt = self.m_fast->transportMemo->unloadExactDropCache.find(uKey);
                            uIt != self.m_fast->transportMemo->unloadExactDropCache.end())
                            dropPtr = &uIt->second;
                    }
                    if (dropPtr == nullptr)
                    {
                        const int cMove = std::max(1, cp.movement);
                        dropObj.dropTile = INVALID_TILE;
                        dropObj.unloadTile = ud.unloadTile;
                        dropObj.passengerGridId = cGrid;
                        dropObj.cachedPassMove = asCapper ? cMove : 0;
                        dropObj.forCapper = asCapper;
                        const std::size_t pBeg = forEnemy ? self.m_static->friendlyFerryPropEnd : 0;
                        const std::size_t pEnd = forEnemy ? self.m_static->ferryProperties.size() : self.m_static->friendlyFerryPropEnd;
                        if (asCapper)
                        {
                            for (std::size_t pi = pBeg; pi < pEnd; ++pi)
                            {
                                const int wt = self.gridTurnSteppedTurns(cGrid, ud.unloadTile, self.m_static->ferryProperties[pi].tile, cMove, isNested);
                                if (wt < UNIFIED_UNREACHABLE_COST)
                                    dropObj.propWalkCosts.emplace_back(static_cast<int>(pi), wt);
                            }
                            std::stable_sort(dropObj.propWalkCosts.begin(), dropObj.propWalkCosts.end(),
                                             [](const auto & a, const auto & b) {
                                                 return a.second != b.second ? a.second < b.second : a.first < b.first;
                                             });
                        }
                        else
                        {
                            const auto & foes = forEnemy ? self.m_static->forwardFriendlies : self.m_static->forwardEnemies;
                            for (const auto & fe : foes)
                            {
                                const int wt = self.gridAttackRingTurnSteppedTurns(cGrid, ud.unloadTile, fe.initialTile, cMove, effMinR, effMaxR);
                                if (wt < UNIFIED_UNREACHABLE_COST)
                                {
                                    dropObj.reachableEnemies.emplace_back(fe.ki, wt);
                                    dropObj.minEnemyWalkCost = std::min(dropObj.minEnemyWalkCost, wt);
                                    dropObj.maxEnemyCapAtDrop = std::max(dropObj.maxEnemyCapAtDrop, fe.cost);
                                }
                            }
                            std::stable_sort(dropObj.reachableEnemies.begin(), dropObj.reachableEnemies.end(),
                                             [](const auto & a, const auto & b) {
                                                 return a.second != b.second ? a.second < b.second : a.first < b.first;
                                             });
                        }
                        if (self.m_fast && self.m_fast->transportMemo && !self.m_workerNeedsMainThread)
                        {
                            auto [insIt, _] = self.m_fast->transportMemo->unloadExactDropCache.emplace(uKey, std::move(dropObj));
                            dropPtr = &insIt->second;
                        }
                        else
                        {
                            dropPtr = &dropObj;
                        }
                    }
                    std::vector<FerryPropertyReservation> unloadProps;
                    std::vector<std::pair<int, MilliFunds>> unloadTargets;
                    const auto unloadGain = evaluateDeliveryWithInterception(
                        self, interceptCache, state, trKi, trDest, cKi, cargoHpFallback(cp), ud.unloadTile, trDest, *dropPtr,
                        0, actTurn, horizon, true, true,
                        claimedProps, &unloadProps, forEnemy, remTargetCap, &unloadTargets, convoyCombatKis);
                    if (!unloadGain)
                    {
                        changeDropTargetReservations(unloadTargets, remTargetCap, false);
                        restoreDropPropertyClaims(unloadProps, claimedProps);
                        return std::nullopt;
                    }
                    const qint32 cargoOwnerId = (cKi >= 0 && static_cast<std::size_t>(cKi) < self.m_knowledge.units().size())
                        ? self.m_knowledge.units()[static_cast<std::size_t>(cKi)].ownerId : NO_OWNER;
                    if (!asCapper && !cp.capper && *unloadGain > 0)
                    {
                        const auto [uMinR, uMaxR] = self.unitAttackRange(cKi);
                        if (uMinR > 1)
                        {
                            const int fireTurn = dropPtr->minEnemyWalkCost < UNIFIED_UNREACHABLE_COST
                                ? (actTurn + dropPtr->minEnemyWalkCost) : actTurn;
                            if (isDropPropertyGuardedAndUncovered(
                                    self, state, ud.unloadTile, fireTurn + 1, cKi, unloadedCombatKis, forEnemy, true, 0,
                                    &interceptCache, cargoOwnerId))
                            {
                                changeDropTargetReservations(unloadTargets, remTargetCap, false);
                                restoreDropPropertyClaims(unloadProps, claimedProps);
                                continue;
                            }
                        }
                    }
                    checkedAdd(sideTotal, *unloadGain);
                }

                // 2. Keep all loadedCargoKis not unloaded this turn so partial unloads preserve remaining cargo and freeSlots.
                std::vector<std::pair<int, bool>> aboardList;
                for (const int cKi : trPawn.loadedCargoKis)
                {
                    if (std::ranges::find(unloadedCargoKis, cKi) == unloadedCargoKis.end())
                        aboardList.emplace_back(cKi, false);
                }
                for (const auto & lr : loadActions)
                {
                    if (lr.trKi != trKi)
                        continue;
                    const bool alreadyUnloaded = std::ranges::find(unloadedCargoKis, lr.passKi) != unloadedCargoKis.end();
                    if (lr.passKi >= 0 && static_cast<std::size_t>(lr.passKi) < self.m_unitCount)
                        usedPassenger[static_cast<std::size_t>(lr.passKi)] = 1;
                    if (!alreadyUnloaded && std::ranges::find_if(aboardList, [&](const auto & pr) {
                                                return pr.first == lr.passKi;
                                            }) == aboardList.end())
                    {
                        aboardList.emplace_back(lr.passKi, true);
                    }
                }
                double trCurHp = state.hpAfterReply[static_cast<std::size_t>(trKi)];
                bool hasPrevCargoDrop = false;
                TilePoint prevCargoDropTile = trDest;
                int prevCargoUnloadTurn = 0;
                std::vector<TilePoint> usedUnloadTilesAtCurDrop;
                if (!aboardList.empty() && trCurHp > 0.0)
                {
                    std::vector<std::uint8_t> deliveredAboard(aboardList.size(), 0);
                    for (std::size_t step = 0; step < aboardList.size() && trCurHp > 0.0; ++step)
                    {
                        const TilePoint curStartTile = hasPrevCargoDrop ? prevCargoDropTile : trDest;
                        const std::size_t curStartCell = static_cast<std::size_t>(curStartTile.y) *
                            static_cast<std::size_t>(self.m_local.width) + static_cast<std::size_t>(curStartTile.x);
                        std::size_t bestAi = aboardList.size();
                        MilliFunds bestVal = 0;
                        int bestSailT = horizon;
                        int bestUnloadT = horizon;
                        double bestTrRemHp = trCurHp;
                        TilePoint bestTarget = INVALID_TILE;
                        TilePoint bestUnloadTile = INVALID_TILE;
                        std::vector<std::pair<int, MilliFunds>> bestTargetReservations;
                        std::vector<FerryPropertyReservation> bestPropertyReservations;
                        std::vector<FerryPropertyReservation> localTrialProperties;
                        std::vector<std::pair<int, MilliFunds>> localCombatTargetsOut;
                        auto & trialProperties = trMemo != nullptr ? trMemo->ferryTrialProperties : localTrialProperties;
                        auto & combatTargetsOut = trMemo != nullptr ? trMemo->ferryTrialReservations : localCombatTargetsOut;
                        for (std::size_t ai = 0; ai < aboardList.size(); ++ai)
                        {
                            if (deliveredAboard[ai] != 0)
                                continue;
                            const auto [cKi, isNewlyLoaded] = aboardList[ai];
                            if (cKi < 0 || static_cast<std::size_t>(cKi) >= self.m_local.units.size())
                                continue;
                            const auto & cp = self.m_local.units[static_cast<std::size_t>(cKi)];
                            const double cHp = isNewlyLoaded
                                ? state.hpAfterReply[static_cast<std::size_t>(cKi)]
                                : cargoHpFallback(cp);
                            if (cHp <= 0.0)
                                continue;
                            const int cGrid = UnifiedTeamEvaluator::pawnTravelGrid(cp);
                            const bool cIsCapper = transportHasCapperCargo(self, cKi);
                            for (const auto & drop : info.drops)
                            {
                                if (!fundFerryChoice(self))
                                    return std::nullopt;
                                if (drop.passengerGridId != cGrid || drop.forCapper != cIsCapper ||
                                    drop.dropTile == INVALID_TILE || drop.unloadTile == INVALID_TILE)
                                    continue;
                                int sailT = 0;
                                int unloadTurn = 1;
                                bool sameDockSameTurn = hasPrevCargoDrop && drop.dropTile == prevCargoDropTile;
                                if (sameDockSameTurn)
                                {
                                    if (std::ranges::find(usedUnloadTilesAtCurDrop, drop.unloadTile) != usedUnloadTilesAtCurDrop.end())
                                        continue;
                                    unloadTurn = prevCargoUnloadTurn;
                                }
                                else
                                {
                                    const auto & trDistVec = resolveDropTrDist(info, drop);
                                    if (curStartCell >= trDistVec.size() ||
                                        trDistVec[curStartCell] >= std::numeric_limits<std::int32_t>::max())
                                        continue;
                                    sailT = TeamValueDetail::turnSteppedTurns(trDistVec[curStartCell], info.trMove);
                                    if (hasPrevCargoDrop)
                                    {
                                        unloadTurn = prevCargoUnloadTurn + std::max(1, sailT);
                                    }
                                    else
                                    {
                                        // Cargo still aboard at end of turn 0 can unload no earlier than turn 1.
                                        unloadTurn = std::max(1, sailT);
                                    }
                                }
                                const bool blockedNow = sameDockSameTurn
                                    ? tileOccupiedByOpponent(self, state, drop.unloadTile, forEnemy, &interceptCache)
                                    : dropBlockedByOpponent(self, state, drop, forEnemy, &interceptCache);
                                if (blockedNow)
                                {
                                    ++unloadTurn;
                                    sameDockSameTurn = false;
                                }
                                const int actTurn = unloadTurn + unloadDelay;
                                if (actTurn >= horizon)
                                    continue;
                                trialProperties.clear();
                                combatTargetsOut.clear();
                                double trialTrRemHp = trCurHp;
                                const auto quote = evaluateDeliveryWithInterception(
                                    self, interceptCache, state, trKi, trDest, cKi, cHp, drop.unloadTile, drop.dropTile, drop,
                                    std::max(1, unloadTurn), actTurn, horizon, false, true,
                                    claimedProps, &trialProperties, forEnemy, remTargetCap, &combatTargetsOut, convoyCombatKis,
                                    trCurHp, sameDockSameTurn, &trialTrRemHp);
                                changeDropTargetReservations(combatTargetsOut, remTargetCap, false);
                                restoreDropPropertyClaims(trialProperties, claimedProps);
                                if (!quote)
                                    return std::nullopt;
                                const MilliFunds dVal = *quote;
                                const qint32 cargoOwnerId = (cKi >= 0 && static_cast<std::size_t>(cKi) < self.m_knowledge.units().size())
                                    ? self.m_knowledge.units()[static_cast<std::size_t>(cKi)].ownerId : NO_OWNER;
                                if (!cIsCapper && dVal > 0 && !cp.capper)
                                {
                                    const auto [uMinR, uMaxR] = self.unitAttackRange(cKi);
                                    if (uMinR > 1 && isDropPropertyGuardedAndUncovered(
                                            self, state, drop.unloadTile, actTurn, cKi, convoyCombatKis, forEnemy, true, 0,
                                            &interceptCache, cargoOwnerId))
                                        continue;
                                }
                                if (dVal > bestVal ||
                                    (dVal == bestVal && dVal > 0 &&
                                     std::tuple{sailT, unloadTurn, ai, drop.dropTile.y, drop.dropTile.x, drop.unloadTile.y, drop.unloadTile.x} <
                                     std::tuple{bestSailT, bestUnloadT, bestAi, bestTarget.y, bestTarget.x, bestUnloadTile.y, bestUnloadTile.x}))
                                {
                                    bestAi = ai;
                                    bestVal = dVal;
                                    bestSailT = sailT;
                                    bestUnloadT = unloadTurn;
                                    bestTrRemHp = trialTrRemHp;
                                    bestTarget = drop.dropTile;
                                    bestUnloadTile = drop.unloadTile;
                                    bestTargetReservations = combatTargetsOut;
                                    bestPropertyReservations = trialProperties;
                                }
                            }
                        }
                        if (bestVal <= 0 || bestAi >= aboardList.size())
                            break;
                        deliveredAboard[bestAi] = 1;
                        acceptDropPropertyClaims(bestPropertyReservations, claimedProps);
                        changeDropTargetReservations(bestTargetReservations, remTargetCap, true);
                        checkedAdd(sideTotal, bestVal);
                        trCurHp = bestTrRemHp;
                        if (bestTarget != INVALID_TILE)
                        {
                            if (!hasPrevCargoDrop || bestTarget != prevCargoDropTile || bestUnloadT != prevCargoUnloadTurn)
                                usedUnloadTilesAtCurDrop.clear();
                            usedUnloadTilesAtCurDrop.push_back(bestUnloadTile);
                            hasPrevCargoDrop = true;
                            prevCargoDropTile = bestTarget;
                            prevCargoUnloadTurn = bestUnloadT;
                        }
                        if (!forEnemy && winEntriesOut != nullptr && bestTarget != INVALID_TILE)
                            winEntriesOut->push_back({trKi, bestTarget, 1});
                    }
                }

                // 3. Conserved single-hull boarding, co-boarding, and return-voyage loop (zero hull cloning).
                TilePoint curTrTile = hasPrevCargoDrop ? prevCargoDropTile : trDest;
                int curTrTurn = hasPrevCargoDrop ? prevCargoUnloadTurn : 0;
                const int fullSlots = std::max(0, info.loadingPlace);
                const int initialFreeSlots = std::max(0, fullSlots - static_cast<int>(aboardList.size()));
                if (trCurHp > 0.0 && fullSlots > 0 && (hasPrevCargoDrop || initialFreeSlots > 0))
                {
                    while (trCurHp > 0.0 && curTrTurn + unloadDelay < horizon)
                    {
                        const auto bid = quoteFreeFerrySeat(
                            self, interceptCache, state, info, trPawn, curTrTile, forEnemy, horizon, unloadDelay,
                            usedPassenger, usedVirtualCount, loadedNowMask, convoyCombatKis, claimedProps, remTargetCap,
                            NO_UNIT, curTrTurn, trCurHp);
                        if (!bid)
                            return std::nullopt;
                        if (bid->gain <= 0 || (bid->passenger == NO_UNIT && bid->virtualSite == INVALID_TILE))
                            break;
                        if (bid->passenger != NO_UNIT)
                        {
                            usedPassenger[static_cast<std::size_t>(bid->passenger)] = 1;
                        }
                        else
                        {
                            const std::size_t vCell = static_cast<std::size_t>(bid->virtualSite.y) * static_cast<std::size_t>(self.m_local.width) +
                                static_cast<std::size_t>(bid->virtualSite.x);
                            if (vCell < usedVirtualCount.size())
                                ++usedVirtualCount[vCell];
                        }
                        acceptDropPropertyClaims(bid->propertyReservations, claimedProps);
                        changeDropTargetReservations(bid->targetReservations, remTargetCap, true);
                        checkedAdd(sideTotal, bid->gain);
                        trCurHp = bid->trRemHp;
                        if (!forEnemy && curTrTurn == 0 && winEntriesOut != nullptr && bid->embarkTile != INVALID_TILE)
                            winEntriesOut->push_back({trKi, bid->embarkTile, 0});
                        if (bid->dropTile == INVALID_TILE || trCurHp <= 0.0)
                            break;
                        TilePoint voyageDropTile = bid->dropTile;
                        int voyageDeliveryTurn = bid->deliveryTurn;
                        std::vector<TilePoint> voyageUsedUnloads{bid->unloadTile};
                        const int voyageSlots = (curTrTurn == 0 && !hasPrevCargoDrop) ? initialFreeSlots : fullSlots;
                        if (voyageSlots > 1 && bid->embarkTile != INVALID_TILE)
                        {
                            for (int extraSlot = 1; extraSlot < voyageSlots && trCurHp > 0.0; ++extraSlot)
                            {
                                const auto coBid = quoteCoBoardSeat(
                                    self, interceptCache, state, info, trPawn, curTrTile, forEnemy, horizon, unloadDelay,
                                    bid->embarkTile, bid->loadTurn, voyageDropTile, voyageDeliveryTurn, trCurHp,
                                    voyageUsedUnloads, usedPassenger, loadedNowMask, convoyCombatKis,
                                    claimedProps, remTargetCap);
                                if (!coBid)
                                    return std::nullopt;
                                if (coBid->gain <= 0 || coBid->passenger == NO_UNIT || coBid->dropTile == INVALID_TILE)
                                    break;
                                usedPassenger[static_cast<std::size_t>(coBid->passenger)] = 1;
                                acceptDropPropertyClaims(coBid->propertyReservations, claimedProps);
                                changeDropTargetReservations(coBid->targetReservations, remTargetCap, true);
                                checkedAdd(sideTotal, coBid->gain);
                                trCurHp = coBid->trRemHp;
                                if (coBid->dropTile != voyageDropTile || coBid->deliveryTurn != voyageDeliveryTurn)
                                    voyageUsedUnloads.clear();
                                voyageDropTile = coBid->dropTile;
                                voyageDeliveryTurn = coBid->deliveryTurn;
                                voyageUsedUnloads.push_back(coBid->unloadTile);
                            }
                        }
                        curTrTile = voyageDropTile;
                        curTrTurn = voyageDeliveryTurn;
                    }
                }
            }
            return sideTotal;
        }

        static double cargoHpFallback(const CombatPawn & cp)
        {
            return cp.realHp > 0.0 ? cp.realHp : UNIFIED_HP_STEPS_DOUBLE;
        }

        static void collectFerryPropertiesForSide(
            const UnifiedTeamEvaluator & self,
            UnifiedTeamEvaluator::StaticCache & cache,
            int baseHorizon,
            bool forEnemy)
        {
            for (const auto & prop : self.m_properties)
            {
                const bool isSiloProp = self.m_local.siloRules.launchBuildings.contains(prop.buildingId);
                if (!prop.capturable && !isSiloProp)
                    continue;
                const Relation rel = self.m_knowledge.relation(prop.ownerId);
                const bool alreadyOwned = !isSiloProp && (forEnemy
                    ? (rel == Relation::Enemy)
                    : (rel == Relation::Own || rel == Relation::Allied));
                if (alreadyOwned)
                    continue;
                const bool isOwnProp = (rel == Relation::Own || rel == Relation::Allied);
                const TilePoint pt{prop.x, prop.y};
                const PropertyIncome inc = captureIncome(prop);
                const OwnerSign targetSign = forEnemy ? OwnerSign::Enemy : OwnerSign::Ours;
                OwnerSign beforeSign = OwnerSign::Neutral;
                if (isOwnProp)
                    beforeSign = OwnerSign::Ours;
                else if (rel == Relation::Enemy)
                    beforeSign = OwnerSign::Enemy;
                const MilliFunds rawSwing = prop.capturable ? incomeSwing(inc, 1, beforeSign, targetSign) : 0;
                const MilliFunds swing = std::max<MilliFunds>(0, forEnemy ? -rawSwing : rawSwing);
                MilliFunds strat = 0;
                if (prop.objective == ObjectiveKind::Headquarters)
                {
                    strat = TeamValueDetail::hqEliminationCascadeValue(
                        self.m_local.units, self.m_knowledge, self.m_properties, prop, baseHorizon);
                }
                for (const auto & sp : cache.evalStrategicProps)
                {
                    if (sp.tile == pt && sp.isSilo)
                    {
                        const MilliFunds sVal = forEnemy ? sp.enemySiloBonus : sp.siloBonus;
                        checkedAdd(strat, sVal);
                    }
                }
                if (!prop.capturable && strat <= 0)
                    continue;
                int bestWalk = UNIFIED_UNREACHABLE_COST;
                int secondWalk = UNIFIED_UNREACHABLE_COST;
                int bestKi = NO_UNIT;
                const auto & cappers = forEnemy ? cache.enemyCappers : cache.friendlyCappers;
                for (const int cKi : cappers)
                {
                    const auto & cp = self.m_local.units[static_cast<std::size_t>(cKi)];
                    const int mt = self.unitTurnSteppedTurns(cKi, cp.tile, pt, std::max(1, cp.movement), false);
                    if (mt >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    const int arrTurn = std::max(0, mt - 1);
                    const double capHp = cp.realHp >= 0.0 ? cp.realHp : UNIFIED_HP_STEPS_DOUBLE;
                    const int fin = isSiloProp ? arrTurn : (arrTurn + capTurnsAtHp(self, cKi, capHp) - 1);
                    if (fin < bestWalk)
                    {
                        secondWalk = bestWalk;
                        bestWalk = fin;
                        bestKi = cKi;
                    }
                    else if (fin < secondWalk)
                    {
                        secondWalk = fin;
                    }
                }
                UnifiedTeamEvaluator::FerryPropertyEntry entry;
                entry.tile = pt;
                entry.oneTurnSwing = swing;
                entry.strategicBonus = strat;
                entry.walkClaimTurn = bestWalk;
                entry.bestWalkerKi = bestKi;
                entry.secondBestWalkTurn = secondWalk;
                entry.isNeutral = (rel == Relation::Neutral);
                entry.isSilo = isSiloProp;
                entry.isHq = (prop.objective == ObjectiveKind::Headquarters);
                entry.rawIncomePerTurn = inc.oursPerTurn;
                entry.canProduce = prop.canProduce;
                entry.isOwnProp = isOwnProp;
                cache.ferryProperties.push_back(std::move(entry));
            }
        }

        static auto computeEmbarkRank(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::StaticCache & cache,
            const UnifiedTeamEvaluator::FriendlyTransportPlanInfo & info,
            const CombatPawn & trPawn,
            int trGrid, int trMove, bool isEnemyTr,
            std::size_t propBeg, std::size_t propEnd,
            const UnifiedTeamEvaluator::FerryEmbarkOption & e)
        {
            const std::size_t eCell = static_cast<std::size_t>(e.embarkTile.y) * static_cast<std::size_t>(self.m_local.width) +
                static_cast<std::size_t>(e.embarkTile.x);
            const int trDist = eCell < e.trDistToEmbark.size()
                ? e.trDistToEmbark[eCell] : UNIFIED_UNREACHABLE_COST;
            const int trState = (trGrid >= 0 && static_cast<std::size_t>(trGrid) < self.m_local.grids.size())
                ? self.gridTurnSteppedState(trGrid, trPawn.tile, e.embarkTile, trMove, false)
                : trDist;
            const int trTurns = std::max(1, TeamValueDetail::turnSteppedTurns(trState, trMove));
            int minPassTurns = UNIFIED_UNREACHABLE_COST;
            int minPassCost = UNIFIED_UNREACHABLE_COST;
            for (const int pKi : trPawn.compatiblePassengerKis)
            {
                if (pKi < 0 || static_cast<std::size_t>(pKi) >= self.m_local.units.size())
                    continue;
                const auto & pp = self.m_local.units[static_cast<std::size_t>(pKi)];
                if (!pp.present || pp.carrying || pp.enemy != isEnemyTr ||
                    pp.tile == INVALID_TILE || UnifiedTeamEvaluator::pawnTravelGrid(pp) != e.passengerGridId)
                    continue;
                const int pCost = self.gridTurnSteppedState(
                    e.passengerGridId, pp.tile, e.embarkTile, std::max(1, pp.movement), false);
                const int pTurns = TeamValueDetail::turnSteppedTurns(pCost, std::max(1, pp.movement));
                if (pTurns < minPassTurns || (pTurns == minPassTurns && pCost < minPassCost))
                {
                    minPassTurns = pTurns;
                    minPassCost = pCost;
                }
            }
            if (minPassTurns >= UNIFIED_UNREACHABLE_COST)
            {
                for (const auto & vp : info.virtualPassengers)
                {
                    if (vp.gridId != e.passengerGridId || vp.siteTile == INVALID_TILE)
                        continue;
                    const int pCost = self.gridTurnSteppedState(
                        vp.gridId, vp.siteTile, e.embarkTile, std::max(1, vp.movement), false);
                    const int pTurns = TeamValueDetail::turnSteppedTurns(pCost, std::max(1, vp.movement));
                    if (pTurns < minPassTurns || (pTurns == minPassTurns && pCost < minPassCost))
                    {
                        minPassTurns = pTurns;
                        minPassCost = pCost;
                    }
                }
            }
            int refPassMove = 1;
            for (const int pKi : trPawn.compatiblePassengerKis)
            {
                if (pKi >= 0 && static_cast<std::size_t>(pKi) < self.m_local.units.size())
                {
                    const auto & pp = self.m_local.units[static_cast<std::size_t>(pKi)];
                    if (UnifiedTeamEvaluator::pawnTravelGrid(pp) == e.passengerGridId)
                        refPassMove = std::max(refPassMove, pp.movement);
                }
            }
            for (const auto & vp : info.virtualPassengers)
            {
                if (vp.gridId == e.passengerGridId)
                    refPassMove = std::max(refPassMove, vp.movement);
            }
            int minPropTurns = UNIFIED_UNREACHABLE_COST;
            int minPropState = UNIFIED_UNREACHABLE_COST;
            for (std::size_t pi = propBeg; pi < propEnd; ++pi)
            {
                const int st = self.gridTurnSteppedState(e.passengerGridId, e.embarkTile, cache.ferryProperties[pi].tile, refPassMove, false);
                const int trn = st < UNIFIED_UNREACHABLE_COST ? TeamValueDetail::turnSteppedTurns(st, refPassMove) : UNIFIED_UNREACHABLE_COST;
                if (trn < minPropTurns || (trn == minPropTurns && st < minPropState))
                {
                    minPropTurns = trn;
                    minPropState = st;
                }
            }
            const int effPassTurns = (minPassTurns < UNIFIED_UNREACHABLE_COST) ? minPassTurns : trTurns;
            const int effPassCost = (minPassCost < UNIFIED_UNREACHABLE_COST) ? minPassCost : trDist;
            const int rdvTurns = std::max(trTurns, effPassTurns);
            const int sailExtra = e.bestDropIdx >= 0
                ? TeamValueDetail::turnSteppedExtraTurns(e.sailCostToBestDrop, trMove) : 0;
            return std::tuple{rdvTurns + sailExtra, effPassTurns, effPassCost, e.sailCostToBestDrop, minPropTurns,
                              minPropState, trTurns, trDist, e.embarkTile.y, e.embarkTile.x};
        }

        static void addUniqueTile(std::vector<TilePoint> & vec, TilePoint tile)
        {
            if (tile != INVALID_TILE && std::ranges::find(vec, tile) == vec.end())
                vec.push_back(tile);
        }

        static void addUniqueTileMasked(
            std::vector<TilePoint> & vec, std::vector<std::uint8_t> & seen, int width, TilePoint tile)
        {
            if (tile == INVALID_TILE || tile.x < 0 || tile.y < 0 || width <= 0)
                return;
            const std::size_t cell = static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(width) +
                static_cast<std::size_t>(tile.x);
            if (cell < seen.size())
            {
                if (seen[cell] != 0)
                    return;
                seen[cell] = 1;
                vec.push_back(tile);
                return;
            }
            addUniqueTile(vec, tile);
        }

        static void markRelevantCargoTree(
            const UnifiedTeamEvaluator & self, int rootKi, std::vector<std::uint8_t> & relevant)
        {
            const std::size_t nUnits = self.m_local.units.size();
            std::vector<int> stack{rootKi};
            while (!stack.empty())
            {
                const int cur = stack.back();
                stack.pop_back();
                if (cur < 0 || static_cast<std::size_t>(cur) >= nUnits || relevant[static_cast<std::size_t>(cur)] != 0)
                    continue;
                relevant[static_cast<std::size_t>(cur)] = 1;
                for (const int subKi : self.m_local.units[static_cast<std::size_t>(cur)].loadedCargoKis)
                    stack.push_back(subKi);
            }
        }

        static bool unitCanOccupyAnyTileInOneMove(
            const UnifiedTeamEvaluator & self, std::size_t u,
            std::span<const TilePoint> possibleTiles, std::span<const TilePoint> targets,
            std::vector<TilePoint> * matchedTargetsOut = nullptr)
        {
            const int uMv = std::max(0, self.m_local.units[u].movement);
            const int rawGrid = UnifiedTeamEvaluator::pawnTravelGrid(self.m_local.units[u]);
            const int effGrid = self.effectiveGridId(rawGrid);
            const int minStep = effGrid >= 0 ? self.gridMinStepCost(effGrid) : 0;
            bool matched = false;
            for (const TilePoint zt : targets)
            {
                for (const TilePoint ut : possibleTiles)
                {
                    const bool reaches = (ut == zt) ||
                        (uMv > 0 && effGrid >= 0 &&
                         (minStep < 1 || manhattanDistance(ut, zt) <= uMv / minStep) &&
                         self.gridTurnSteppedTurns(rawGrid, ut, zt, uMv, false) <= 1);
                    if (!reaches)
                        continue;
                    matched = true;
                    if (matchedTargetsOut == nullptr)
                        return true;
                    addUniqueTile(*matchedTargetsOut, zt);
                    break;
                }
            }
            return matched;
        }

        static bool unitReachesAnyZoneTile(
            const UnifiedTeamEvaluator & self, std::size_t u,
            std::span<const TilePoint> possibleTiles, std::span<const TilePoint> targets,
            bool hasWep, int uMv, int uMinR, int uMaxR, int manhattanCap, int baseHorizon)
        {
            for (const TilePoint ut : possibleTiles)
            {
                for (const TilePoint zt : targets)
                {
                    if (ut == zt)
                        return true;
                    if (!hasWep || manhattanDistance(ut, zt) > manhattanCap)
                        continue;
                    if (self.unitAttackRingTurnSteppedTurns(static_cast<int>(u), ut, zt, uMv, uMinR, uMaxR) <= baseHorizon)
                        return true;
                }
            }
            return false;
        }

        static void collectTransportActorRelevanceForSide(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::StaticCache & cache,
            bool forEnemy,
            std::vector<std::uint8_t> & relevant,
            std::vector<TilePoint> & trZoneTiles,
            std::vector<TilePoint> & guardTargetTiles)
        {
            const std::size_t nUnits = self.m_local.units.size();
            const std::size_t pBeg = forEnemy ? cache.friendlyFerryPropEnd : 0;
            const std::size_t pEnd = forEnemy ? cache.ferryProperties.size() : cache.friendlyFerryPropEnd;
            for (const auto & actor : self.m_problem.actors())
            {
                const int ki = actor.knowledgeUnitIndex;
                if (ki < 0 || static_cast<std::size_t>(ki) >= nUnits)
                    continue;
                if (self.m_local.units[static_cast<std::size_t>(ki)].enemy != forEnemy)
                    continue;
                const bool isTr = self.m_local.units[static_cast<std::size_t>(ki)].transportCapacity;
                for (const auto & cand : actor.candidates)
                {
                    for (const auto & comp : cand.source.bundle.components)
                    {
                        if (comp.kind != ComponentKind::Service)
                            continue;
                        if (comp.service.serviceKind == ServiceActionKind::Load)
                        {
                            relevant[static_cast<std::size_t>(ki)] = 1;
                            continue;
                        }
                        if (!isTr || comp.service.serviceKind != ServiceActionKind::Unload ||
                            comp.service.unloadTile == INVALID_TILE)
                            continue;
                        addUniqueTile(trZoneTiles, comp.service.unloadTile);
                        addUniqueTile(guardTargetTiles, comp.service.unloadTile);
                        const int cKi = comp.service.cargoKnowledgeIndex;
                        if (cKi < 0 || static_cast<std::size_t>(cKi) >= nUnits)
                            continue;
                        markRelevantCargoTree(self, cKi, relevant);
                        const auto & cp = self.m_local.units[static_cast<std::size_t>(cKi)];
                        const int cGrid = UnifiedTeamEvaluator::pawnTravelGrid(cp);
                        if (transportHasCapperCargo(self, cKi))
                        {
                            const bool isNested = cp.transportCapacity && cp.loadingPlace > 0;
                            for (std::size_t pi = pBeg; pi < pEnd; ++pi)
                            {
                                if (self.gridTileDistance(cGrid, comp.service.unloadTile, cache.ferryProperties[pi].tile, isNested) < UNIFIED_UNREACHABLE_COST)
                                {
                                    addUniqueTile(trZoneTiles, cache.ferryProperties[pi].tile);
                                    addUniqueTile(guardTargetTiles, cache.ferryProperties[pi].tile);
                                }
                            }
                            continue;
                        }
                        const auto & foes = forEnemy ? cache.forwardFriendlies : cache.forwardEnemies;
                        for (const auto & fe : foes)
                        {
                            if (fe.ki >= 0 && static_cast<std::size_t>(fe.ki) < nUnits &&
                                self.gridTileDistance(cGrid, comp.service.unloadTile, fe.initialTile, true) < UNIFIED_UNREACHABLE_COST)
                                relevant[static_cast<std::size_t>(fe.ki)] = 1;
                        }
                    }
                }
            }
        }

        static bool hasMultipleEnemyOwnersInMap(const UnifiedTeamEvaluator & self)
        {
            qint32 firstEnemyOwner = NO_OWNER;
            const auto & known = self.m_knowledge.units();
            for (std::size_t u = 0; u < self.m_local.units.size() && u < known.size(); ++u)
            {
                if (!self.m_local.units[u].present || !self.m_local.units[u].enemy)
                    continue;
                const qint32 oid = known[u].ownerId;
                if (firstEnemyOwner == NO_OWNER)
                    firstEnemyOwner = oid;
                else if (oid != firstEnemyOwner)
                    return true;
            }
            return false;
        }

        static bool unitCanDamageAnyTarget(
            const UnifiedTeamEvaluator & self, int attackerKi, int minR, int maxR, std::span<const int> targets)
        {
            for (const int tKi : targets)
            {
                if (self.maxWeaponBaseDamage(attackerKi, tKi, minR) > 0.0)
                    return true;
                if (maxR > minR && self.maxWeaponBaseDamage(attackerKi, tKi, maxR) > 0.0)
                    return true;
            }
            return false;
        }

        static void buildSideTransportRelevantUnitKis(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::StaticCache & cache,
            const std::vector<std::vector<TilePoint>> & unitPossibleTiles,
            int baseHorizon,
            bool forEnemy,
            std::vector<int> & outRelevantKis)
        {
            outRelevantKis.clear();
            const std::size_t nUnits = self.m_local.units.size();
            bool hasSideTransport = false;
            for (const auto & info : cache.friendlyTransports)
            {
                if (info.trKi >= 0 && static_cast<std::size_t>(info.trKi) < nUnits &&
                    self.m_local.units[static_cast<std::size_t>(info.trKi)].enemy == forEnemy)
                {
                    hasSideTransport = true;
                    break;
                }
            }
            if (!hasSideTransport)
                return;
            std::vector<std::uint8_t> relevant(nUnits, 0);
            std::vector<std::uint8_t> guardCand(nUnits, 0);
            std::vector<TilePoint> trZoneTiles;
            std::vector<TilePoint> guardTargetTiles;
            std::vector<TilePoint> virtualSiteTiles;
            for (std::size_t u = 0; u < nUnits; ++u)
            {
                const auto & up = self.m_local.units[u];
                if (!up.present || up.enemy != forEnemy || !up.transportCapacity || up.loadingPlace <= 0)
                    continue;
                markRelevantCargoTree(self, static_cast<int>(u), relevant);
                for (const int pKi : up.compatiblePassengerKis)
                    markRelevantCargoTree(self, pKi, relevant);
            }
            collectTransportActorRelevanceForSide(self, cache, forEnemy, relevant, trZoneTiles, guardTargetTiles);
            std::vector<int> sideTargetKis;
            sideTargetKis.reserve(nUnits);
            for (std::size_t u = 0; u < nUnits; ++u)
            {
                if (relevant[u] != 0 && self.m_local.units[u].enemy == forEnemy)
                    sideTargetKis.push_back(static_cast<int>(u));
            }
            std::vector<std::uint8_t> trZoneSeen(self.m_cellCount, 0);
            std::vector<std::uint8_t> guardTargetSeen(self.m_cellCount, 0);
            for (const TilePoint zt : trZoneTiles)
            {
                if (zt.x >= 0 && zt.y >= 0 && self.m_local.width > 0)
                {
                    const std::size_t c = static_cast<std::size_t>(zt.y) * static_cast<std::size_t>(self.m_local.width) +
                        static_cast<std::size_t>(zt.x);
                    if (c < trZoneSeen.size())
                        trZoneSeen[c] = 1;
                }
            }
            for (const TilePoint gt : guardTargetTiles)
            {
                if (gt.x >= 0 && gt.y >= 0 && self.m_local.width > 0)
                {
                    const std::size_t c = static_cast<std::size_t>(gt.y) * static_cast<std::size_t>(self.m_local.width) +
                        static_cast<std::size_t>(gt.x);
                    if (c < guardTargetSeen.size())
                        guardTargetSeen[c] = 1;
                }
            }
            for (const auto & info : cache.friendlyTransports)
            {
                if (info.trKi < 0 || static_cast<std::size_t>(info.trKi) >= nUnits ||
                    self.m_local.units[static_cast<std::size_t>(info.trKi)].enemy != forEnemy)
                    continue;
                for (const auto & drop : info.drops)
                {
                    addUniqueTileMasked(trZoneTiles, trZoneSeen, self.m_local.width, drop.dropTile);
                    addUniqueTileMasked(trZoneTiles, trZoneSeen, self.m_local.width, drop.unloadTile);
                    addUniqueTileMasked(guardTargetTiles, guardTargetSeen, self.m_local.width, drop.unloadTile);
                    for (const auto & [pi, _] : drop.propWalkCosts)
                    {
                        if (pi >= 0 && static_cast<std::size_t>(pi) < cache.ferryProperties.size())
                        {
                            const TilePoint pTile = cache.ferryProperties[static_cast<std::size_t>(pi)].tile;
                            addUniqueTileMasked(trZoneTiles, trZoneSeen, self.m_local.width, pTile);
                            addUniqueTileMasked(guardTargetTiles, guardTargetSeen, self.m_local.width, pTile);
                        }
                    }
                    for (const auto & [eKi, _] : drop.reachableEnemies)
                    {
                        if (eKi >= 0 && static_cast<std::size_t>(eKi) < nUnits)
                            relevant[static_cast<std::size_t>(eKi)] = 1;
                    }
                }
                for (const auto & vp : info.virtualPassengers)
                {
                    addUniqueTileMasked(trZoneTiles, trZoneSeen, self.m_local.width, vp.siteTile);
                    addUniqueTile(virtualSiteTiles, vp.siteTile);
                }
            }
            const bool multiEnemyOwners = forEnemy && hasMultipleEnemyOwnersInMap(self);
            const bool hasVirtualPassengers = !virtualSiteTiles.empty();
            std::vector<TilePoint> defFactorySiteTiles;
            if (self.m_productionModel != nullptr && self.m_productionModel->valid())
            {
                for (const auto & site : self.m_productionModel->input().sites)
                {
                    if (site.tile == INVALID_TILE || site.owner == OwnerSign::Neutral)
                        continue;
                    const bool isDefSite = forEnemy
                        ? (site.owner == OwnerSign::Ours || multiEnemyOwners)
                        : (site.owner == OwnerSign::Enemy);
                    if (isDefSite)
                        addUniqueTile(defFactorySiteTiles, site.tile);
                }
            }
            std::vector<TilePoint> guardTiles;
            for (std::size_t u = 0; u < nUnits; ++u)
            {
                pumpUiEventsIfDue();
                if (!self.m_local.units[u].present || unitPossibleTiles[u].empty())
                    continue;
                if (!defFactorySiteTiles.empty() &&
                    unitCanOccupyAnyTileInOneMove(self, u, unitPossibleTiles[u], defFactorySiteTiles))
                {
                    relevant[u] = 1;
                }
                // Side interceptors/guards are opposing units plus FFA rival enemies when 2+ hostile owners exist.
                const bool canOpposeSide = (self.m_local.units[u].enemy != forEnemy) || multiEnemyOwners;
                const bool hasWep = self.unitHasNativeWeapon(static_cast<int>(u));
                const bool mobileArmed = hasWep && self.unitCanMoveAndFire(static_cast<int>(u));
                if (!canOpposeSide)
                {
                    // Same-side non-passengers occupying a virtual-passenger spawn site flip siteBlockedNow in quoteFreeFerrySeat.
                    if (!virtualSiteTiles.empty())
                    {
                        if (self.m_local.units[u].movement > 0)
                        {
                            if (unitCanOccupyAnyTileInOneMove(self, u, unitPossibleTiles[u], virtualSiteTiles))
                                relevant[u] = 1;
                        }
                        else if (unitReachesAnyZoneTile(self, u, unitPossibleTiles[u], virtualSiteTiles, false, 0, 0, 0, 0, baseHorizon))
                        {
                            relevant[u] = 1;
                        }
                    }
                    continue;
                }
                const auto [uMinR, uMaxR] = hasWep ? self.unitAttackRange(static_cast<int>(u)) : std::pair{0, 0};
                const bool effHasWep = hasWep && (hasVirtualPassengers ||
                    unitCanDamageAnyTarget(self, static_cast<int>(u), uMinR, uMaxR, sideTargetKis));
                if ((!effHasWep || !mobileArmed) && self.m_local.units[u].movement > 0)
                {
                    // Non-move-and-fire or unarmed mobile units can shift via E0/F1 movement or flee onto drop or guard tiles.
                    if (unitCanOccupyAnyTileInOneMove(self, u, unitPossibleTiles[u], trZoneTiles))
                        relevant[u] = 1;
                    if (unitCanOccupyAnyTileInOneMove(self, u, unitPossibleTiles[u], guardTargetTiles, &guardTiles))
                        guardCand[u] = 1;
                    if (!effHasWep)
                        continue;
                }
                const int unloadDelaySide = self.m_local.transporterRefresh ? UNLOAD_DELAY_SAME_TURN_REFRESH : UNLOAD_DELAY_NEXT_TURN;
                const int maxInterceptTurns = std::max(1, baseHorizon - 1 - unloadDelaySide);
                const int maxGuardTurns = std::max(1, baseHorizon - 1);
                const int rawMv = std::max(0, self.m_local.units[u].movement);
                const int uMv = (effHasWep && mobileArmed) ? rawMv : 0;
                const int attackReach = effHasWep ? (maxInterceptTurns * uMv + uMaxR) : 0;
                if (unitReachesAnyZoneTile(self, u, unitPossibleTiles[u], trZoneTiles, effHasWep, uMv, uMinR, uMaxR, attackReach, maxInterceptTurns))
                    relevant[u] = 1;
                // Mobile indirects can move-then-fire to defend guarded drop targets within maxGuardTurns.
                const int guardMv = effHasWep ? rawMv : 0;
                const int guardReach = effHasWep ? (maxGuardTurns * guardMv + uMaxR) : 0;
                if (unitReachesAnyZoneTile(self, u, unitPossibleTiles[u], guardTargetTiles, effHasWep, guardMv, uMinR, uMaxR, guardReach, maxGuardTurns))
                {
                    relevant[u] = 1;
                    guardCand[u] = 1;
                }
            }
            // Include same-side armed covers able to counter any potential property guard (isDropPropertyGuarded).
            std::vector<int> guardCandKis;
            for (std::size_t u = 0; u < nUnits; ++u)
            {
                if (guardCand[u] != 0)
                {
                    guardCandKis.push_back(static_cast<int>(u));
                    for (const TilePoint gt : unitPossibleTiles[u])
                        addUniqueTile(guardTiles, gt);
                    // Include 1-move reachable guardTargetTiles so covers clearing E0-moved mobile guards stay in sideValCache.
                    if (self.m_local.units[u].movement > 0)
                        unitCanOccupyAnyTileInOneMove(self, u, unitPossibleTiles[u], guardTargetTiles, &guardTiles);
                }
            }
            if (!guardTiles.empty())
            {
                const int maxCoverTurns = std::max(1, baseHorizon - 1);
                for (std::size_t u = 0; u < nUnits; ++u)
                {
                    if (relevant[u] != 0 || !self.m_local.units[u].present ||
                        self.m_local.units[u].enemy != forEnemy || unitPossibleTiles[u].empty() ||
                        !self.unitHasNativeWeapon(static_cast<int>(u)))
                        continue;
                    const auto [uMinR, uMaxR] = self.unitAttackRange(static_cast<int>(u));
                    if (!unitCanDamageAnyTarget(self, static_cast<int>(u), uMinR, uMaxR, guardCandKis))
                        continue;
                    const int uMv = std::max(0, self.m_local.units[u].movement);
                    const int coverReach = maxCoverTurns * uMv + uMaxR;
                    if (unitReachesAnyZoneTile(self, u, unitPossibleTiles[u], guardTiles, true, uMv, uMinR, uMaxR, coverReach, maxCoverTurns))
                        relevant[u] = 1;
                }
            }
            for (std::size_t u = 0; u < nUnits; ++u)
            {
                if (relevant[u] != 0)
                    outRelevantKis.push_back(static_cast<int>(u));
            }
        }

        // Build conservative side-scoped and combined relevant-unit closures so unrelated moves preserve hits.
        static void buildTransportRelevantUnitKis(
            const UnifiedTeamEvaluator & self,
            UnifiedTeamEvaluator::StaticCache & cache,
            int baseHorizon)
        {
            cache.transportRelevantUnitKis.clear();
            cache.transportRelevantUnitKisBySide[0].clear();
            cache.transportRelevantUnitKisBySide[1].clear();
            if (cache.friendlyTransports.empty())
                return;
            const std::size_t nUnits = self.m_local.units.size();
            std::vector<std::vector<TilePoint>> unitPossibleTiles(nUnits);
            for (std::size_t u = 0; u < nUnits; ++u)
            {
                if (self.m_local.units[u].present && self.m_local.units[u].tile != INVALID_TILE)
                    unitPossibleTiles[u].push_back(self.m_local.units[u].tile);
            }
            for (const auto & actor : self.m_problem.actors())
            {
                const int ki = actor.knowledgeUnitIndex;
                if (ki < 0 || static_cast<std::size_t>(ki) >= nUnits)
                    continue;
                auto & tiles = unitPossibleTiles[static_cast<std::size_t>(ki)];
                for (const auto & cand : actor.candidates)
                    addUniqueTile(tiles, cand.destination);
            }
            buildSideTransportRelevantUnitKis(self, cache, unitPossibleTiles, baseHorizon, false, cache.transportRelevantUnitKisBySide[0]);
            buildSideTransportRelevantUnitKis(self, cache, unitPossibleTiles, baseHorizon, true, cache.transportRelevantUnitKisBySide[1]);
            std::vector<std::uint8_t> combined(nUnits, 0);
            for (const int u : cache.transportRelevantUnitKisBySide[0])
                combined[static_cast<std::size_t>(u)] = 1;
            for (const int u : cache.transportRelevantUnitKisBySide[1])
                combined[static_cast<std::size_t>(u)] = 1;
            for (std::size_t u = 0; u < nUnits; ++u)
            {
                if (combined[u] != 0)
                    cache.transportRelevantUnitKis.push_back(static_cast<int>(u));
            }
        }

        static TransportContinueKey buildTransportCacheKey(
            const UnifiedTeamEvaluator & self,
            const ReplyPassEvaluation & eval,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            std::span<const int> relUnits,
            std::span<const UnloadDropRecord> unloadDrops,
            std::span<const LoadActionRecord> loadActions,
            int horizon,
            std::optional<bool> sideFilter = std::nullopt)
        {
            constexpr int PACKED_HALF_BITS = 32;
            const auto pairWord = [](std::int32_t first, std::int32_t second) {
                return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(first)) << PACKED_HALF_BITS) |
                    static_cast<std::uint32_t>(second);
            };
            constexpr std::size_t TR_KEY_WORDS_PER_UNIT = 4;
            constexpr int TR_FLAG_CONCEDED_BIT = 3;
            constexpr int TR_FLAG_FIRED_E0_BIT = 4;
            constexpr int TR_FLAG_OV_ACTIVE_BIT = 5;
            TransportContinueKey key;
            key.words.reserve(relUnits.size() * TR_KEY_WORDS_PER_UNIT + unloadDrops.size() * 2 + loadActions.size() * 2 + 2);
            std::int32_t dropCnt = 0;
            for (const auto & drop : unloadDrops)
            {
                if (!sideFilter || drop.forEnemy == *sideFilter)
                    ++dropCnt;
            }
            key.words.push_back(pairWord(horizon, dropCnt));
            for (const int kiInt : relUnits)
            {
                const auto ki = static_cast<std::size_t>(kiInt);
                const bool alive = state.aliveAfterReply[ki] != 0;
                const double curHp = alive ? state.hpAfterReply[ki] : 0.0;
                const FerryEvacOvermatch evacOv = ferryPassengerOvermatch(self, ki, horizon);
                const bool conceded = evacOv.bookedLoss > 0;
                int overmatchTurn = evacOv.ovTurn;
                MilliFunds overmatchLoss = 0;
                double ovF1Hp = curHp;
                double ovCausalHp = curHp;
                int ovCausalTurn = horizon;
                if (self.m_fast != nullptr)
                {
                    const auto & ov = self.m_fast->overmatch;
                    const bool isEnemy = self.m_local.units[ki].enemy;
                    const auto & oTurn = isEnemy ? ov.enemyOvermatchTurn : ov.friendlyOvermatchTurn;
                    const auto & oLoss = isEnemy ? ov.enemyOvermatchLoss : ov.friendlyOvermatchLoss;
                    const auto & f1Hp = isEnemy ? ov.enemyPostF1Hp : ov.friendlyPostF1Hp;
                    const auto & cHp = isEnemy ? ov.enemyCausalPostHp : ov.friendlyCausalPostHp;
                    const auto & cTurn = isEnemy ? ov.enemyCausalTurn : ov.friendlyCausalTurn;
                    if (ki < oTurn.size())
                        overmatchTurn = oTurn[ki];
                    if (ki < oLoss.size())
                        overmatchLoss = oLoss[ki];
                    if (ki < f1Hp.size())
                        ovF1Hp = f1Hp[ki];
                    if (ki < cHp.size())
                        ovCausalHp = cHp[ki];
                    if (ki < cTurn.size())
                        ovCausalTurn = cTurn[ki];
                }
                const bool ovActive = (conceded || overmatchLoss > 0 || ovF1Hp < curHp || ovCausalHp < curHp);
                key.words.push_back(packHpBits(curHp));
                const auto pos = state.posAfterReply[ki];
                key.words.push_back(pairWord(pos.x, pos.y));
                const bool firedE0 = self.m_local.units[ki].enemy &&
                    state.firedInE0[ki] != 0 && state.isDeterredShooter[ki] == 0;
                const int flags = static_cast<int>(alive) |
                    (static_cast<int>(state.isLoadBundled[ki] != 0) << 1) |
                    (static_cast<int>(spentFerryAttack(self, eval, state, ki)) << 2) |
                    (static_cast<int>(conceded) << TR_FLAG_CONCEDED_BIT) |
                    (static_cast<int>(firedE0) << TR_FLAG_FIRED_E0_BIT) |
                    (static_cast<int>(ovActive) << TR_FLAG_OV_ACTIVE_BIT);
                key.words.push_back(pairWord(flags, ovActive ? overmatchTurn : horizon));
                key.words.push_back(static_cast<std::uint64_t>(ovActive ? overmatchLoss : 0));
                if (ovActive)
                {
                    key.words.push_back(packHpBits(ovF1Hp));
                    key.words.push_back(packHpBits(ovCausalHp));
                    key.words.push_back(static_cast<std::uint64_t>(static_cast<std::uint32_t>(ovCausalTurn)));
                }
            }
            if (self.m_static != nullptr)
            {
                const std::size_t propBeg = (sideFilter && *sideFilter) ? self.m_static->friendlyFerryPropEnd : 0;
                const std::size_t propEnd = (sideFilter && !*sideFilter)
                    ? self.m_static->friendlyFerryPropEnd : self.m_static->ferryProperties.size();
                // Hash surviving HQ cascade per turn so transportMemo stays cold==warm across unit losses/overmatch.
                for (std::size_t pi = propBeg; pi < propEnd; ++pi)
                {
                    const auto & fp = self.m_static->ferryProperties[pi];
                    if (!fp.isHq)
                        continue;
                    for (int t = 0; t < horizon; ++t)
                        key.words.push_back(static_cast<std::uint64_t>(self.survivingHqCascadeValue(fp.tile, t, horizon, state)));
                }
            }
            for (const auto & drop : unloadDrops)
            {
                if (sideFilter && drop.forEnemy != *sideFilter)
                    continue;
                key.words.push_back(pairWord(drop.trKi, drop.cargoKi));
                key.words.push_back(pairWord(drop.unloadTile.x, drop.unloadTile.y));
            }
            for (const auto & load : loadActions)
            {
                if (sideFilter && load.trKi >= 0 && static_cast<std::size_t>(load.trKi) < self.m_local.units.size() &&
                    self.m_local.units[static_cast<std::size_t>(load.trKi)].enemy != *sideFilter)
                    continue;
                key.words.push_back(pairWord(load.trKi, load.passKi));
                key.words.push_back(pairWord(load.originTile.x, load.originTile.y));
            }
            return key;
        }

        static std::optional<MilliFunds> evaluateTransportSideCached(
            const UnifiedTeamEvaluator & self,
            const ReplyPassEvaluation & eval,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            std::span<const UnloadDropRecord> unloadDrops,
            std::span<const LoadActionRecord> loadActions,
            std::span<const int> transportIndexOrder,
            bool forEnemy,
            int horizon,
            std::vector<int> & claimedProps,
            std::vector<MilliFunds> & remTargetCap,
            std::vector<UnifiedTeamEvaluator::WorkerEvalResult::TransportWinEntry> * winEntriesOut)
        {
            const std::size_t sideIdx = forEnemy ? 1U : 0U;
            const auto & sideRel = self.m_static->transportRelevantUnitKisBySide[sideIdx];
            if (sideRel.empty())
                return 0;
            TransportContinueKey sideKey = buildTransportCacheKey(
                self, eval, state, sideRel, unloadDrops, loadActions, horizon, forEnemy);
            const TransportCachedValue * sideHit = nullptr;
            if (self.m_isWorkerClone && self.m_masterOwner != nullptr &&
                self.m_masterOwner->m_fast && self.m_masterOwner->m_fast->transportMemo)
            {
                const auto & mCache = self.m_masterOwner->m_fast->transportMemo->sideValCache[sideIdx];
                if (const auto hitIt = mCache.find(sideKey); hitIt != mCache.end())
                    sideHit = &hitIt->second;
            }
            if (sideHit == nullptr && self.m_fast && self.m_fast->transportMemo)
            {
                const auto & lCache = self.m_fast->transportMemo->sideValCache[sideIdx];
                if (const auto hitIt = lCache.find(sideKey); hitIt != lCache.end())
                    sideHit = &hitIt->second;
            }
            // Charge exact recorded side work on side-cache hit so m_work stays bit-identical across 1T/4T/8T.
            if (sideHit != nullptr && self.m_work > sideHit->chargedWork)
            {
                self.m_work -= sideHit->chargedWork;
                if (winEntriesOut != nullptr)
                    *winEntriesOut = sideHit->winEntries;
                return sideHit->total;
            }
            const auto sideStartWork = self.m_work;
            const auto sideVal = evaluateTransportForSide(
                self, eval, state, unloadDrops, loadActions, transportIndexOrder,
                forEnemy, horizon, claimedProps, remTargetCap, winEntriesOut);
            if (!sideVal)
                return std::nullopt;
            if (self.m_fast && self.m_fast->transportMemo && !self.m_workerNeedsMainThread)
            {
                std::vector<UnifiedTeamEvaluator::WorkerEvalResult::TransportWinEntry> savedWins;
                if (winEntriesOut != nullptr)
                    savedWins = *winEntriesOut;
                auto & memo = *self.m_fast->transportMemo;
                auto & sideMap = memo.sideValCache[sideIdx];
                if (self.m_isWorkerClone && sideMap.size() >= WORKER_SIDE_CACHE_MAX_ENTRIES)
                    sideMap.clear();
                TransportCachedValue entryVal{*sideVal, sideStartWork - self.m_work, std::move(savedWins)};
                if (self.m_isWorkerClone)
                    memo.deltaSideEntries[sideIdx].emplace_back(sideKey, entryVal);
                sideMap.emplace(std::move(sideKey), std::move(entryVal));
            }
            return sideVal;
        }
    };

    std::shared_ptr<UnifiedTeamEvaluator::TransportMemoState> UnifiedTeamEvaluator::createTransportMemoState()
    {
        auto st = std::make_shared<TransportMemoState>();
        st->init();
        return st;
    }

    void UnifiedTeamEvaluator::clearTransportMemoState(TransportMemoState * state)
    {
        if (state != nullptr)
            state->clear();
    }

    void UnifiedTeamEvaluator::beginWorkerTransportEval(TransportMemoState * state)
    {
        if (state == nullptr)
            return;
        // Keep exact-work sideValCache and embarkReduceCache persistent across worker batch candidates; only clear 1-work caches and deltas.
        state->trValCache.clear();
        state->deltaEmbarkEntries.clear();
        state->deltaSideEntries[0].clear();
        state->deltaSideEntries[1].clear();
    }

    std::shared_ptr<UnifiedTeamEvaluator::TransportMemoState> UnifiedTeamEvaluator::extractWorkerTransportDelta(
        TransportMemoState * state)
    {
        if (state == nullptr || (state->trValCache.empty() && state->deltaSideEntries[0].empty() &&
                                 state->deltaSideEntries[1].empty() && state->deltaEmbarkEntries.empty()))
            return nullptr;
        auto delta = std::make_shared<TransportMemoState>();
        delta->trValCache = std::move(state->trValCache);
        for (auto & [k, v] : state->deltaEmbarkEntries)
            delta->embarkReduceCache.emplace(std::move(k), std::move(v));
        state->deltaEmbarkEntries.clear();
        for (std::size_t s = 0; s < 2; ++s)
        {
            for (auto & [k, v] : state->deltaSideEntries[s])
                delta->sideValCache[s].emplace(std::move(k), std::move(v));
            state->deltaSideEntries[s].clear();
        }
        return delta;
    }

    void UnifiedTeamEvaluator::mergeTransportMemoDelta(TransportMemoState * dst, const TransportMemoState * delta)
    {
        if (dst == nullptr || delta == nullptr)
            return;
        for (const auto & [k, v] : delta->trValCache)
            dst->trValCache.try_emplace(k, v);
        for (std::size_t s = 0; s < 2; ++s)
        {
            for (const auto & [k, v] : delta->sideValCache[s])
                dst->sideValCache[s].try_emplace(k, v);
        }
        for (const auto & [k, v] : delta->embarkReduceCache)
            dst->embarkReduceCache.try_emplace(k, v);
    }

    MilliFunds UnifiedTeamEvaluator::propertyIncomeOneTurnSwingAt(TilePoint tile) const
    {
        if (tile == INVALID_TILE)
            return 0;
        for (const auto & p : m_properties)
        {
            if (p.x == tile.x && p.y == tile.y)
            {
                const PropertyIncome inc = captureIncome(p);
                const Relation rel = m_knowledge.relation(p.ownerId);
                OwnerSign before = OwnerSign::Neutral;
                if (rel == Relation::Own || rel == Relation::Allied)
                    before = OwnerSign::Ours;
                else if (rel == Relation::Enemy)
                    before = OwnerSign::Enemy;
                return std::max<MilliFunds>(0, incomeSwing(inc, 1, before, OwnerSign::Ours));
            }
        }
        return 0;
    }

    MilliFunds UnifiedTeamEvaluator::propertyOneTurnSwingAt(TilePoint tile) const
    {
        if (tile == INVALID_TILE)
            return 0;
        const int horizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        MilliFunds swing = scalePaybackToRelevanceHorizon(propertyIncomeOneTurnSwingAt(tile), horizon);
        if (m_productionModel != nullptr && m_productionModel->valid())
            checkedAdd(swing, m_productionModel->enemyCaptureInterruptStrategicValue(tile, 0, 1, horizon));
        return swing;
    }

    MilliFunds UnifiedTeamEvaluator::ferryStrategicBonusAtTurn(
        TilePoint tile, bool canProduce, MilliFunds linearStratBonus,
        int ownTurn, int horizon, bool isOwnProp, bool forEnemy) const
    {
        (void)canProduce;
        return TransportHelper::ferryStrategicBonusForProp(
            *this, tile, false, false, linearStratBonus, linearStratBonus, ownTurn, horizon, isOwnProp, forEnemy);
    }

    void UnifiedTeamEvaluator::precomputeTransportFerry(StaticCache & cache, const ContinuationKey & initCapKey)
    {
        (void)initCapKey;
        const int capPts = m_stockField.capturePointsToCapture() > 0
            ? m_stockField.capturePointsToCapture() : DEFAULT_FERRY_CAP_PTS;
        const int stockHorizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        // Single-horizon conservation: never clamp stockHorizon upward past TurnLimit.
        const int baseHorizon = (m_local.maxFerryHorizon > 0)
            ? m_local.maxFerryHorizon
            : stockHorizon;
        cache.ferryHorizon = baseHorizon;
        cache.ferryProperties.clear();
        cache.guardedFerryProperties.clear();
        cache.friendlyTransports.clear();
        cache.transportRelevantUnitKis.clear();
        cache.hasOwnFriendlyTransport = false;

        std::vector<int> transportKis;
        for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
        {
            const auto & up = m_local.units[static_cast<std::size_t>(ki)];
            if (up.present && up.transportCapacity && up.loadingPlace > 0 && up.tile != INVALID_TILE)
                transportKis.push_back(ki);
        }
        if (transportKis.empty() || m_local.width <= 0 || m_local.height <= 0)
            return;

        TransportHelper::collectFerryPropertiesForSide(*this, cache, baseHorizon, false);
        cache.friendlyFerryPropEnd = cache.ferryProperties.size();
        TransportHelper::collectFerryPropertiesForSide(*this, cache, baseHorizon, true);
        cache.ferryPropValueTable.clear();
        if (baseHorizon > 0 && !cache.ferryProperties.empty())
        {
            const std::size_t hCols = static_cast<std::size_t>(baseHorizon);
            cache.ferryPropValueTable.resize(cache.ferryProperties.size() * hCols, 0);
            for (std::size_t pi = 0; pi < cache.ferryProperties.size(); ++pi)
            {
                const auto & fp = cache.ferryProperties[pi];
                const bool isEnemySide = pi >= cache.friendlyFerryPropEnd;
                for (int ownTurn = 0; ownTurn < baseHorizon; ++ownTurn)
                {
                    const MilliFunds rawStream = fp.oneTurnSwing * static_cast<MilliFunds>(baseHorizon - ownTurn);
                    const MilliFunds scaledStream = scalePaybackToRelevanceHorizon(rawStream, baseHorizon);
                    const MilliFunds scaledStrat = TransportHelper::ferryStrategicBonusForProp(
                        *this, fp.tile, fp.isHq, fp.isSilo, fp.strategicBonus, fp.strategicBonus,
                        ownTurn, baseHorizon, fp.isOwnProp, isEnemySide);
                    cache.ferryPropValueTable[pi * hCols + static_cast<std::size_t>(ownTurn)] = scaledStream + scaledStrat;
                }
            }
        }

        const int unloadDelay = m_local.transporterRefresh ? UNLOAD_DELAY_SAME_TURN_REFRESH : UNLOAD_DELAY_NEXT_TURN;
        const auto maskAllowsCell = [&](const std::map<int, std::vector<std::uint8_t>> & maskMap, int ki, TilePoint t) -> bool {
            if (t.x < 0 || t.x >= m_local.width || t.y < 0 || t.y >= m_local.height)
                return false;
            const auto it = maskMap.find(ki);
            if (it == maskMap.end())
                return true;
            const std::size_t idx = static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(t.x);
            return idx >= it->second.size() || it->second[idx] != 0;
        };
        for (const int trKi : transportKis)
        {
            const auto & trPawn = m_local.units[static_cast<std::size_t>(trKi)];
            const int trGrid = pawnTravelGrid(trPawn);
            if (trGrid < 0 || static_cast<std::size_t>(trGrid) >= m_local.grids.size())
                continue;
            const auto & trCostGrid = m_local.grids[static_cast<std::size_t>(trGrid)];
            const int trMove = std::max(1, trPawn.movement);
            const bool isEnemyTr = trPawn.enemy;

            FriendlyTransportPlanInfo info;
            info.trKi = trKi;
            info.trGridId = trGrid;
            info.trMove = trMove;
            info.loadingPlace = trPawn.loadingPlace;
            TransportHelper::populateVirtualPassengers(*this, trKi, trPawn, trGrid, trCostGrid, isEnemyTr, info.virtualPassengers);

            std::vector<std::pair<int, bool>> passSpecs;
            const auto addSpec = [&](int uKi) {
                if (uKi < 0 || static_cast<std::size_t>(uKi) >= m_local.units.size())
                    return;
                const auto & up = m_local.units[static_cast<std::size_t>(uKi)];
                const std::pair<int, bool> s{pawnTravelGrid(up), TransportHelper::transportHasCapperCargo(*this, uKi)};
                if (s.first >= 0 && std::ranges::find(passSpecs, s) == passSpecs.end())
                    passSpecs.push_back(s);
            };
            for (const int cKi : trPawn.loadedCargoKis)
                addSpec(cKi);
            for (const int pKi : trPawn.compatiblePassengerKis)
                addSpec(pKi);
            for (const auto & vp : info.virtualPassengers)
            {
                const std::pair<int, bool> s{vp.gridId, vp.isCapper};
                if (s.first >= 0 && std::ranges::find(passSpecs, s) == passSpecs.end())
                    passSpecs.push_back(s);
            }
            if (passSpecs.empty())
                continue;

            const std::vector<std::int32_t> trOriginFwd = buildForwardTurnSteppedTurns(trGrid, trPawn.tile, trMove);
            const std::size_t propBeg = isEnemyTr ? cache.friendlyFerryPropEnd : 0;
            const std::size_t propEnd = isEnemyTr ? cache.ferryProperties.size() : cache.friendlyFerryPropEnd;
            std::vector<int> dropOwnerByCell(m_cellCount, NO_UNIT);

            for (const auto & [pGridId, isCapper] : passSpecs)
            {
                const auto & pGrid = m_local.grids[static_cast<std::size_t>(pGridId)];
                int maxPassMove = 1;
                for (const int pKi : trPawn.compatiblePassengerKis)
                {
                    if (pKi >= 0 && static_cast<std::size_t>(pKi) < m_local.units.size())
                        maxPassMove = std::max(maxPassMove, m_local.units[static_cast<std::size_t>(pKi)].movement);
                }
                for (const int cKi : trPawn.loadedCargoKis)
                {
                    if (cKi >= 0 && static_cast<std::size_t>(cKi) < m_local.units.size())
                        maxPassMove = std::max(maxPassMove, m_local.units[static_cast<std::size_t>(cKi)].movement);
                }
                for (const auto & vp : info.virtualPassengers)
                {
                    if (vp.gridId == pGridId && vp.isCapper == isCapper)
                        maxPassMove = std::max(maxPassMove, vp.movement);
                }

                int combatMinR = UNIFIED_UNREACHABLE_COST;
                int combatMaxR = 1;
                if (!isCapper)
                {
                    const auto accRange = [&](int uKi) {
                        if (uKi < 0 || static_cast<std::size_t>(uKi) >= m_local.units.size())
                            return;
                        if (pawnTravelGrid(m_local.units[static_cast<std::size_t>(uKi)]) != pGridId || !unitHasNativeWeapon(uKi))
                            return;
                        const auto [mn, mx] = unitAttackRange(uKi);
                        combatMinR = std::min(combatMinR, std::max(1, mn));
                        combatMaxR = std::max(combatMaxR, std::max(1, mx));
                    };
                    for (const int pKi : trPawn.compatiblePassengerKis)
                        accRange(pKi);
                    for (const int cKi : trPawn.loadedCargoKis)
                        accRange(cKi);
                    if (combatMinR >= UNIFIED_UNREACHABLE_COST)
                        combatMinR = 1;
                }

                struct RawDrop
                {
                    TilePoint dropTile{INVALID_TILE};
                    TilePoint unloadTile{INVALID_TILE};
                    MilliFunds score{0};
                    int bestPropTurnState{UNIFIED_UNREACHABLE_COST};
                    std::vector<std::pair<int, int>> propWalks;
                    std::vector<std::pair<int, int>> foeWalks;
                    int minFoeCost{UNIFIED_UNREACHABLE_COST};
                    MilliFunds maxFoeCap{0};
                };
                std::vector<RawDrop> rawDrops;
                for (int y = 0; y < m_local.height; ++y)
                {
                    pumpUiEventsIfDue();
                    for (int x = 0; x < m_local.width; ++x)
                    {
                        const TilePoint dTile{x, y};
                        const std::size_t dIdx = static_cast<std::size_t>(y) * static_cast<std::size_t>(m_local.width) +
                            static_cast<std::size_t>(x);
                        if (dIdx >= trOriginFwd.size() || trOriginFwd[dIdx] >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        if (!maskAllowsCell(m_local.transportUnloadTerrainMask, trKi, dTile))
                            continue;
                        // ACTION_UNLOAD.js requires both transport and passenger grids to enter dock dTile (e.g. Shoal/Beach).
                        if (!trCostGrid.onGrid(dTile.x, dTile.y) || !tileEnterable(trCostGrid, dTile) ||
                            !pGrid.onGrid(dTile.x, dTile.y) || !tileEnterable(pGrid, dTile))
                            continue;
                        const int trSailT = TeamValueDetail::turnSteppedTurns(trOriginFwd[dIdx], trMove) + unloadDelay;
                        if (trSailT >= baseHorizon)
                            continue;

                        for (const EntryDirection dir : ENTRY_DIRECTIONS)
                        {
                            const StepVector sv = entryStep(dir);
                            const TilePoint uTile{dTile.x + sv.dx, dTile.y + sv.dy};
                            if (!pGrid.onGrid(uTile.x, uTile.y) || !tileEnterable(pGrid, uTile))
                                continue;
                            RawDrop rd;
                            rd.dropTile = dTile;
                            rd.unloadTile = uTile;
                            if (isCapper)
                            {
                                for (std::size_t pi = propBeg; pi < propEnd; ++pi)
                                {
                                    const auto & fp = cache.ferryProperties[pi];
                                    const int wt = gridTurnSteppedTurns(pGridId, uTile, fp.tile, maxPassMove, false);
                                    if (wt >= UNIFIED_UNREACHABLE_COST)
                                        continue;
                                    const int capOffset = fp.isSilo ? 0 : (roundUpCapTurnsTr(capPts, UNIT_HP_STEPS) - 1);
                                    const int ownT = trSailT + std::max(0, wt - 1) + capOffset;
                                    if ((fp.secondBestWalkTurn >= UNIFIED_UNREACHABLE_COST || ownT < fp.secondBestWalkTurn) &&
                                        ownT < baseHorizon)
                                    {
                                        rd.propWalks.emplace_back(static_cast<int>(pi), wt);
                                        const bool bestWalkerCanBoard = fp.bestWalkerKi != NO_UNIT &&
                                            (std::ranges::find(trPawn.compatiblePassengerKis, fp.bestWalkerKi) != trPawn.compatiblePassengerKis.end() ||
                                             std::ranges::find(trPawn.loadedCargoKis, fp.bestWalkerKi) != trPawn.loadedCargoKis.end());
                                        const MilliFunds candScore = TransportHelper::propMarginalAtTurn(
                                            *this, cache, pi, ownT, baseHorizon, bestWalkerCanBoard);
                                        const int propTurnState = gridTurnSteppedState(pGridId, uTile, fp.tile, maxPassMove, false);
                                        if (candScore > rd.score)
                                        {
                                            rd.score = candScore;
                                            rd.bestPropTurnState = propTurnState;
                                        }
                                        else if (candScore == rd.score && propTurnState < rd.bestPropTurnState)
                                        {
                                            rd.bestPropTurnState = propTurnState;
                                        }
                                    }
                                }
                            }
                            else
                            {
                                const auto & foes = isEnemyTr ? cache.forwardFriendlies : cache.forwardEnemies;
                                for (const auto & fe : foes)
                                {
                                    const int wt = gridAttackRingTurnSteppedTurns(
                                        pGridId, uTile, fe.initialTile, maxPassMove, combatMinR, combatMaxR);
                                    if (wt < UNIFIED_UNREACHABLE_COST && trSailT + std::max(0, wt - 1) < baseHorizon)
                                    {
                                        rd.foeWalks.emplace_back(fe.ki, wt);
                                        rd.minFoeCost = std::min(rd.minFoeCost, wt);
                                        rd.maxFoeCap = std::max(rd.maxFoeCap, fe.cost);
                                        const int effArr = trSailT + std::max(0, wt - 1);
                                        const MilliFunds est = (fe.cost * static_cast<MilliFunds>(baseHorizon - effArr)) / baseHorizon;
                                        rd.score = std::max(rd.score, est);
                                    }
                                }
                            }
                            if (rd.score > 0)
                                rawDrops.push_back(std::move(rd));
                        }
                    }
                }
                std::stable_sort(rawDrops.begin(), rawDrops.end(), [](const RawDrop & a, const RawDrop & b) {
                    if (a.score != b.score)
                        return a.score > b.score;
                    if (a.bestPropTurnState != b.bestPropTurnState)
                        return a.bestPropTurnState < b.bestPropTurnState;
                    return std::tuple{a.dropTile.y, a.dropTile.x, a.unloadTile.y, a.unloadTile.x} <
                        std::tuple{b.dropTile.y, b.dropTile.x, b.unloadTile.y, b.unloadTile.x};
                });

                const bool trUnitCost = gridMaxFiniteCost(trGrid) <= 1;
                const bool pUnitCost = gridMaxFiniteCost(pGridId) <= 1;
                for (const auto & rd : rawDrops)
                {
                    pumpUiEventsIfDue();
                    FerryDropOption opt;
                    opt.dropTile = rd.dropTile;
                    opt.unloadTile = rd.unloadTile;
                    opt.passengerGridId = pGridId;
                    opt.cachedPassMove = isCapper ? maxPassMove : 0;
                    opt.forCapper = isCapper;
                    opt.propWalkCosts = rd.propWalks;
                    opt.reachableEnemies = rd.foeWalks;
                    opt.minEnemyWalkCost = rd.minFoeCost;
                    opt.maxEnemyCapAtDrop = rd.maxFoeCap;
                    const std::size_t dCell = static_cast<std::size_t>(rd.dropTile.y) * static_cast<std::size_t>(m_local.width) +
                        static_cast<std::size_t>(rd.dropTile.x);
                    const int existingOwner = dCell < dropOwnerByCell.size() ? dropOwnerByCell[dCell] : NO_UNIT;
                    if (existingOwner != NO_UNIT)
                    {
                        // Store negative redirect index to the canonical drop at this dock tile to avoid W*H copies.
                        opt.trDistToDrop = {-1 - existingOwner};
                    }
                    else
                    {
                        if (trUnitCost)
                        {
                            if (const auto * dField = reverseTileDistField(trGrid, rd.dropTile, false))
                                opt.trDistToDrop = *dField;
                        }
                        if (opt.trDistToDrop.empty())
                        {
                            const std::array<TilePoint, 1> dArr{rd.dropTile};
                            opt.trDistToDrop = buildReverseTurnSteppedState(trGrid, dArr, trMove);
                        }
                        if (dCell < dropOwnerByCell.size())
                            dropOwnerByCell[dCell] = static_cast<int>(info.drops.size());
                    }
                    info.drops.push_back(std::move(opt));
                }

                // Collect legal embark tiles on pGrid reachable by live or virtual passengers + trGrid.
                if (!info.drops.empty())
                {
                    for (int y = 0; y < m_local.height; ++y)
                    {
                        pumpUiEventsIfDue();
                        for (int x = 0; x < m_local.width; ++x)
                        {
                            const TilePoint eTile{x, y};
                            if (!maskAllowsCell(m_local.transportLoadTerrainMask, trKi, eTile))
                                continue;
                            if (!trCostGrid.onGrid(eTile.x, eTile.y) || !tileEnterable(trCostGrid, eTile))
                                continue;
                            bool anyPassReaches = false;
                            for (const int pKi : trPawn.compatiblePassengerKis)
                            {
                                const auto & pp = m_local.units[static_cast<std::size_t>(pKi)];
                                if (pawnTravelGrid(pp) != pGridId)
                                    continue;
                                if (gridTurnSteppedTurns(pGridId, pp.tile, eTile, std::max(1, pp.movement), false) < baseHorizon)
                                {
                                    anyPassReaches = true;
                                    break;
                                }
                            }
                            if (!anyPassReaches)
                            {
                                for (const auto & vp : info.virtualPassengers)
                                {
                                    if (vp.gridId == pGridId && vp.isCapper == isCapper && vp.siteTile != INVALID_TILE &&
                                        gridTurnSteppedTurns(pGridId, vp.siteTile, eTile, std::max(1, vp.movement), false) < baseHorizon)
                                    {
                                        anyPassReaches = true;
                                        break;
                                    }
                                }
                            }
                            if (!anyPassReaches)
                                continue;
                            FerryEmbarkOption emb;
                            emb.embarkTile = eTile;
                            emb.passengerGridId = pGridId;
                            if (trUnitCost)
                            {
                                if (const auto * trD = reverseTileDistField(trGrid, eTile, false))
                                    emb.trDistToEmbark = *trD;
                            }
                            if (emb.trDistToEmbark.empty())
                            {
                                const std::array<TilePoint, 1> eArr{eTile};
                                emb.trDistToEmbark = buildReverseTurnSteppedState(trGrid, eArr, trMove);
                            }
                            // pDistToEmbark is only read when pUnitCost is true; skip dead reverse builds otherwise.
                            if (pUnitCost)
                            {
                                if (const auto * pD = reverseTileDistField(pGridId, eTile, false))
                                    emb.pDistToEmbark = *pD;
                            }
                            const int eTrT = gridTurnSteppedTurns(trGrid, trPawn.tile, eTile, trMove, false);
                            int eMinPassT = UNIFIED_UNREACHABLE_COST;
                            for (const int pKi : trPawn.compatiblePassengerKis)
                            {
                                if (pKi < 0 || static_cast<std::size_t>(pKi) >= m_local.units.size())
                                    continue;
                                const auto & pp = m_local.units[static_cast<std::size_t>(pKi)];
                                if (!pp.present || pp.enemy != isEnemyTr || pp.carrying || pp.tile == INVALID_TILE ||
                                    pawnTravelGrid(pp) != pGridId)
                                    continue;
                                const int pt = gridTurnSteppedTurns(pGridId, pp.tile, eTile, std::max(1, pp.movement), false);
                                if (pt < eMinPassT)
                                    eMinPassT = std::max(1, pt);
                            }
                            for (const auto & vp : info.virtualPassengers)
                            {
                                if (vp.gridId == pGridId && vp.isCapper == isCapper && vp.siteTile != INVALID_TILE)
                                {
                                    const int pt = gridTurnSteppedTurns(pGridId, vp.siteTile, eTile, std::max(1, vp.movement), false);
                                    if (pt < UNIFIED_UNREACHABLE_COST && std::max(1, pt) < eMinPassT)
                                        eMinPassT = std::max(1, pt);
                                }
                            }
                            const int eBaseLoadT = eMinPassT < UNIFIED_UNREACHABLE_COST
                                ? std::max(1, TeamValueDetail::transportSailStartTurn(eTrT, eMinPassT)) : 1;
                            const int stepCapT = roundUpCapTurnsTr(capPts, UNIT_HP_STEPS);
                            MilliFunds bestDropVal = -1;
                            for (std::size_t di = 0; di < info.drops.size(); ++di)
                            {
                                const auto & dr = info.drops[di];
                                if (dr.passengerGridId != pGridId || dr.forCapper != isCapper)
                                    continue;
                                const std::size_t eCell = static_cast<std::size_t>(y) * static_cast<std::size_t>(m_local.width) +
                                    static_cast<std::size_t>(x);
                                const auto & trDistVec = TransportHelper::resolveDropTrDist(info, dr);
                                if (eCell >= trDistVec.size() ||
                                    trDistVec[eCell] >= std::numeric_limits<std::int32_t>::max())
                                    continue;
                                const int sCost = trDistVec[eCell];
                                const int actT = eBaseLoadT + TeamValueDetail::turnSteppedExtraTurns(sCost, trMove) + unloadDelay;
                                MilliFunds drVal = 0;
                                if (isCapper)
                                {
                                    for (const auto & [piInt, wt] : dr.propWalkCosts)
                                    {
                                        const int ownT = actT + std::max(0, wt - 1) + stepCapT - 1;
                                        drVal = std::max(drVal, TransportHelper::propMarginalAtTurn(
                                            *this, cache, static_cast<std::size_t>(piInt), ownT, baseHorizon, false));
                                    }
                                }
                                else if (dr.minEnemyWalkCost < UNIFIED_UNREACHABLE_COST && actT + dr.minEnemyWalkCost < baseHorizon)
                                {
                                    drVal = (dr.maxEnemyCapAtDrop *
                                             static_cast<MilliFunds>(baseHorizon - (actT + dr.minEnemyWalkCost))) / baseHorizon;
                                }
                                if (drVal > bestDropVal || (drVal == bestDropVal && sCost < emb.sailCostToBestDrop))
                                {
                                    bestDropVal = drVal;
                                    emb.sailCostToBestDrop = sCost;
                                    emb.bestDropIdx = static_cast<int>(di);
                                }
                            }
                            if (emb.bestDropIdx >= 0)
                                info.embarks.push_back(std::move(emb));
                        }
                    }
                }
            }

            if (info.drops.empty() && !trPawn.compatiblePassengerKis.empty())
            {
                for (const int pKi : trPawn.compatiblePassengerKis)
                {
                    if (pKi < 0 || static_cast<std::size_t>(pKi) >= m_local.units.size())
                        continue;
                    const auto & pp = m_local.units[static_cast<std::size_t>(pKi)];
                    if (!pp.present || pp.enemy != isEnemyTr || pp.carrying || pp.tile == INVALID_TILE)
                        continue;
                    const int pGridId = pawnTravelGrid(pp);
                    for (int y = 0; y < m_local.height; ++y)
                    {
                        for (int x = 0; x < m_local.width; ++x)
                        {
                            const TilePoint eTile{x, y};
                            if (!maskAllowsCell(m_local.transportLoadTerrainMask, trKi, eTile) ||
                                !trCostGrid.onGrid(eTile.x, eTile.y) || !tileEnterable(trCostGrid, eTile))
                                continue;
                            const int pT = gridTurnSteppedTurns(pGridId, pp.tile, eTile, std::max(1, pp.movement), false);
                            const int trT = gridTurnSteppedTurns(trGrid, trPawn.tile, eTile, trMove, false);
                            if (pT > 1 || trT >= baseHorizon)
                                continue;
                            FerryEmbarkOption emb;
                            emb.embarkTile = eTile;
                            emb.passengerGridId = pGridId;
                            const std::array<TilePoint, 1> eArr{eTile};
                            emb.trDistToEmbark = buildReverseTurnSteppedState(trGrid, eArr, trMove);
                            if (gridMaxFiniteCost(pGridId) <= 1)
                            {
                                if (const auto * pD = reverseTileDistField(pGridId, eTile, false))
                                    emb.pDistToEmbark = *pD;
                            }
                            emb.sailCostToBestDrop = UNIFIED_UNREACHABLE_COST;
                            emb.bestDropIdx = -1;
                            info.embarks.push_back(std::move(emb));
                        }
                    }
                }
            }
            if (info.embarks.size() > 1)
            {
                // Schwartzian transform: compute embark rank once per entry instead of O(E log E) times.
                using EmbRank = decltype(TransportHelper::computeEmbarkRank(
                    *this, cache, info, trPawn, trGrid, trMove, isEnemyTr, propBeg, propEnd, info.embarks.front()));
                std::vector<std::pair<EmbRank, std::size_t>> ranked;
                ranked.reserve(info.embarks.size());
                for (std::size_t ei = 0; ei < info.embarks.size(); ++ei)
                {
                    ranked.emplace_back(
                        TransportHelper::computeEmbarkRank(
                            *this, cache, info, trPawn, trGrid, trMove, isEnemyTr, propBeg, propEnd, info.embarks[ei]),
                        ei);
                }
                std::stable_sort(ranked.begin(), ranked.end(), [](const auto & a, const auto & b) {
                    return a.first < b.first;
                });
                std::vector<FerryEmbarkOption> sortedEmbarks;
                sortedEmbarks.reserve(info.embarks.size());
                for (const auto & [_, ei] : ranked)
                    sortedEmbarks.push_back(std::move(info.embarks[ei]));
                info.embarks = std::move(sortedEmbarks);
            }
            if (!info.drops.empty() || !info.embarks.empty())
            {
                if (!trPawn.enemy)
                    cache.hasOwnFriendlyTransport = true;
                cache.friendlyTransports.push_back(std::move(info));
            }
        }
        TransportHelper::buildTransportRelevantUnitKis(*this, cache, baseHorizon);
        (void)initCapKey;
    }

    void UnifiedTeamEvaluator::precomputeContestedNeutrals(StaticCache & cache)
    {
        cache.contestedNeutrals.clear();
        if (cache.ferryProperties.empty() || !m_stockContext.valid())
            return;
        const int baseHorizon = cache.ferryHorizon > 0 ? cache.ferryHorizon : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        for (std::size_t pi = 0; pi < cache.friendlyFerryPropEnd; ++pi)
        {
            const auto & fp = cache.ferryProperties[pi];
            if (!fp.isNeutral)
                continue;
            const std::size_t cell = static_cast<std::size_t>(fp.tile.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(fp.tile.x);
            const std::int32_t nIdx = cell < cache.nodeIndexByCell.size() ? cache.nodeIndexByCell[cell] : -1;
            if (nIdx < 0)
                continue;
            ContestedNeutralEntry cn;
            cn.tile = fp.tile;
            cn.stockNodeIdx = nIdx;
            cn.rawIncomePerTurn = fp.rawIncomePerTurn;
            cn.canProduce = fp.canProduce;
            for (const int eKi : cache.enemyCappers)
            {
                const auto & ep = m_local.units[static_cast<std::size_t>(eKi)];
                const int mt = unitTurnSteppedTurns(eKi, ep.tile, fp.tile, std::max(1, ep.movement), false);
                if (mt < UNIFIED_UNREACHABLE_COST)
                {
                    const int fin = std::max(1, mt) + TransportHelper::capTurnsAtHp(*this, eKi, ep.realHp >= 0.0 ? ep.realHp : UNIFIED_HP_STEPS_DOUBLE) - 1;
                    if (fin < baseHorizon)
                        cn.enemyCapFinish.emplace_back(eKi, fin);
                }
            }
            if (!cn.enemyCapFinish.empty() || !cn.enemyTrCapFinish.empty())
                cache.contestedNeutrals.push_back(std::move(cn));
        }
    }

    TilePoint UnifiedTeamEvaluator::transportWinningTarget(int ki, bool assumeLoaded) const
    {
        if (!m_static || m_static->friendlyTransports.empty() || ki < 0 || static_cast<std::size_t>(ki) >= m_local.units.size())
            return INVALID_TILE;
        const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
        if (!pawn.transportCapacity || pawn.loadingPlace <= 0)
            return INVALID_TILE;
        const bool wantLoaded = assumeLoaded || pawn.loadedUnitCount > 0;
        const auto & activeTargets = m_activeGeoTrWinOverride != nullptr
            ? *m_activeGeoTrWinOverride : m_committedTrWinTargets;
        for (const auto & entry : activeTargets)
        {
            if (entry.trKi == ki && (entry.loaded != 0) == wantLoaded && entry.target != INVALID_TILE)
                return entry.target;
        }
        for (const auto & info : m_static->friendlyTransports)
        {
            if (info.trKi != ki)
                continue;
            if (wantLoaded)
            {
                for (const auto & drop : info.drops)
                {
                    if (TransportHelper::canAnyCargoUseDrop(*this, pawn, drop) && drop.dropTile != INVALID_TILE)
                        return drop.dropTile;
                }
                if (!info.drops.empty())
                    return info.drops.front().dropTile;
            }
            else if (!info.embarks.empty())
            {
                return info.embarks.front().embarkTile;
            }
            return INVALID_TILE;
        }
        return INVALID_TILE;
    }

    std::vector<TilePoint> UnifiedTeamEvaluator::transportTopTargets(
        int ki, bool assumeLoaded, std::size_t maxCount) const
    {
        std::vector<TilePoint> out;
        if (maxCount == 0 || !m_static || m_static->friendlyTransports.empty() ||
            ki < 0 || static_cast<std::size_t>(ki) >= m_local.units.size())
            return out;
        const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
        if (!pawn.transportCapacity || pawn.loadingPlace <= 0)
            return out;
        const auto addUnique = [&](TilePoint t) {
            if (t == INVALID_TILE || out.size() >= maxCount)
                return;
            if (std::ranges::find(out, t) == out.end())
                out.push_back(t);
        };
        addUnique(transportWinningTarget(ki, assumeLoaded));
        const bool wantLoaded = assumeLoaded || pawn.loadedUnitCount > 0;
        for (const auto & info : m_static->friendlyTransports)
        {
            if (info.trKi != ki)
                continue;
            if (wantLoaded)
            {
                for (const auto & drop : info.drops)
                {
                    if (!pawn.loadedCargoKis.empty() && !TransportHelper::canAnyCargoUseDrop(*this, pawn, drop))
                        continue;
                    addUnique(drop.dropTile);
                    if (out.size() >= maxCount)
                        break;
                }
            }
            else
            {
                for (const auto & emb : info.embarks)
                {
                    addUnique(emb.embarkTile);
                    if (out.size() >= maxCount)
                        break;
                }
            }
            break;
        }
        return out;
    }

    int UnifiedTeamEvaluator::transportPathDistanceToTarget(int ki, TilePoint dest, TilePoint targetTile) const
    {
        if (ki < 0 || static_cast<std::size_t>(ki) >= m_local.units.size() || targetTile == INVALID_TILE ||
            dest.x < 0 || dest.x >= m_local.width || dest.y < 0 || dest.y >= m_local.height)
            return UNIFIED_UNREACHABLE_COST;
        if (dest == targetTile)
            return 0;
        const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
        const int mv = std::max(1, pawn.movement);
        return unitTurnSteppedState(ki, dest, targetTile, mv, false);
    }

    int UnifiedTeamEvaluator::transportObjectivePathDistance(
        int ki, TilePoint dest, bool assumeLoaded, std::optional<bool> loadedOverride) const
    {
        if (!m_static || m_static->friendlyTransports.empty() || ki < 0 ||
            static_cast<std::size_t>(ki) >= m_local.units.size() ||
            dest.x < 0 || dest.x >= m_local.width || dest.y < 0 || dest.y >= m_local.height)
            return UNIFIED_UNREACHABLE_COST;
        const auto & pawn = m_local.units[static_cast<std::size_t>(ki)];
        if (pawn.transportCapacity && pawn.loadingPlace > 0)
        {
            const bool wantLoaded = loadedOverride.has_value()
                ? *loadedOverride : (assumeLoaded || pawn.loadedUnitCount > 0);
            const auto & activeTargets = m_activeGeoTrWinOverride != nullptr
                ? *m_activeGeoTrWinOverride
                : m_committedTrWinTargets;
            for (const auto & entry : activeTargets)
            {
                if (entry.trKi == ki && (entry.loaded != 0) == wantLoaded && entry.target != INVALID_TILE)
                {
                    const int d = transportPathDistanceToTarget(ki, dest, entry.target);
                    if (d >= UNIFIED_UNREACHABLE_COST || wantLoaded)
                        return d;
                    const int mv = std::max(1, pawn.movement);
                    for (const auto & info : m_static->friendlyTransports)
                    {
                        if (info.trKi != ki)
                            continue;
                        int bestSail = UNIFIED_UNREACHABLE_COST;
                        for (const auto & emb : info.embarks)
                        {
                            if (emb.embarkTile == entry.target && emb.bestDropIdx >= 0 &&
                                emb.sailCostToBestDrop < bestSail)
                                bestSail = emb.sailCostToBestDrop;
                        }
                        if (bestSail < UNIFIED_UNREACHABLE_COST)
                        {
                            const int dTurns = TeamValueDetail::turnSteppedTurns(d, mv);
                            const int sailTurns = TeamValueDetail::turnSteppedTurns(bestSail, mv);
                            const int subMp = (d > 0) ? (((d - 1) % mv) + 1) : 0;
                            return (dTurns + sailTurns) * (mv + 1) + subMp;
                        }
                        break;
                    }
                    return d;
                }
            }
            if (!wantLoaded)
            {
                const int mv = std::max(1, pawn.movement);
                for (const auto & info : m_static->friendlyTransports)
                {
                    if (info.trKi != ki || info.embarks.empty())
                        continue;
                    int bestScore = UNIFIED_UNREACHABLE_COST;
                    for (const auto & emb : info.embarks)
                    {
                        const int trState = transportPathDistanceToTarget(ki, dest, emb.embarkTile);
                        if (trState >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        const int trT = TeamValueDetail::turnSteppedTurns(trState, mv);
                        int bestPT = UNIFIED_UNREACHABLE_COST;
                        for (const int pKi : pawn.compatiblePassengerKis)
                        {
                            if (pKi < 0 || pKi == ki || static_cast<std::size_t>(pKi) >= m_local.units.size())
                                continue;
                            const auto & pp = m_local.units[static_cast<std::size_t>(pKi)];
                            if (!pp.present || pp.enemy != pawn.enemy || pp.carrying || pp.tile == INVALID_TILE ||
                                pawnTravelGrid(pp) != emb.passengerGridId)
                                continue;
                            const int pT = gridTurnSteppedTurns(
                                emb.passengerGridId, pp.tile, emb.embarkTile, std::max(1, pp.movement), false);
                            if (pT < bestPT)
                                bestPT = pT;
                        }
                        if (bestPT >= UNIFIED_UNREACHABLE_COST)
                        {
                            for (const auto & vp : info.virtualPassengers)
                            {
                                if (vp.isEnemy != pawn.enemy || vp.gridId != emb.passengerGridId || vp.siteTile == INVALID_TILE)
                                    continue;
                                const int pT = gridTurnSteppedTurns(
                                    vp.gridId, vp.siteTile, emb.embarkTile, std::max(1, vp.movement), false);
                                if (pT < bestPT)
                                    bestPT = std::max(1, pT);
                            }
                        }
                        if (bestPT >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        const int effPT = (bestPT == 0) ? 1 : bestPT;
                        const int sailStartT = TeamValueDetail::transportSailStartTurn(trT, effPT);
                        const int sailExtra = (emb.bestDropIdx >= 0 && emb.sailCostToBestDrop < UNIFIED_UNREACHABLE_COST)
                            ? TeamValueDetail::turnSteppedExtraTurns(emb.sailCostToBestDrop, mv) : 0;
                        const int totalT = sailStartT + sailExtra;
                        int subMp = 0;
                        if (trState > 0)
                        {
                            const bool arrivesEarly = sailStartT > trT + 1;
                            subMp = arrivesEarly ? 1 : (((trState - 1) % mv) + 1);
                        }
                        const int candScore = std::max(0, totalT - 1) * (mv + 1) + subMp;
                        if (candScore < bestScore)
                            bestScore = candScore;
                    }
                    if (bestScore < UNIFIED_UNREACHABLE_COST)
                        return bestScore;
                    break;
                }
            }
            const TilePoint target = transportWinningTarget(ki, wantLoaded);
            if (target == INVALID_TILE)
                return UNIFIED_UNREACHABLE_COST;
            return transportPathDistanceToTarget(ki, dest, target);
        }
        const int pGrid = pawnTravelGrid(pawn);
        int best = UNIFIED_UNREACHABLE_COST;
        for (const auto & info : m_static->friendlyTransports)
        {
            const auto & trP = m_local.units[static_cast<std::size_t>(info.trKi)];
            if (trP.enemy != pawn.enemy)
                continue;
            if (!trP.compatiblePassengerKis.empty() &&
                std::ranges::find(trP.compatiblePassengerKis, ki) == trP.compatiblePassengerKis.end())
                continue;
            const TilePoint winEmb = transportWinningTarget(info.trKi, false);
            for (const auto & emb : info.embarks)
            {
                if (emb.passengerGridId != pGrid)
                    continue;
                if (winEmb != INVALID_TILE && emb.embarkTile != winEmb)
                    continue;
                const int st = unitTurnSteppedState(ki, dest, emb.embarkTile, std::max(1, pawn.movement), false);
                if (st < best)
                    best = st;
            }
        }
        return best;
    }

    std::optional<MilliFunds> UnifiedTeamEvaluator::computeTransportContinuationValue(
        const ReplyPassEvaluation & eval,
        std::span<const int> vacateKills,
        std::span<const int> deterredShooters,
        const PostReplyBoardState * stateOverride,
        const MilliFunds * minNetForPrune,
        bool * prunedBeforeEnemyOut,
        MilliFunds * ownValOut) const
    {
        if (prunedBeforeEnemyOut != nullptr)
            *prunedBeforeEnemyOut = false;
        if (ownValOut != nullptr)
            *ownValOut = std::numeric_limits<MilliFunds>::max();
        if (!m_static || m_static->friendlyTransports.empty())
            return 0;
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

        const int horizon = m_static->ferryHorizon > 0 ? m_static->ferryHorizon : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        std::vector<UnloadDropRecord> unloadDrops;
        std::vector<LoadActionRecord> loadActions;
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki < 0 || static_cast<std::size_t>(ki) >= m_local.units.size())
                continue;
            if (state.aliveAfterReply[static_cast<std::size_t>(ki)] == 0)
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            for (const auto & comp : cand.source.bundle.components)
            {
                if (comp.kind != ComponentKind::Service)
                    continue;
                if (comp.service.serviceKind == ServiceActionKind::Unload &&
                    comp.service.cargoKnowledgeIndex >= 0 &&
                    comp.service.unloadTile != INVALID_TILE)
                {
                    unloadDrops.push_back({ki, comp.service.cargoKnowledgeIndex, comp.service.unloadTile, false});
                }
                else if (comp.service.serviceKind == ServiceActionKind::Load)
                {
                    int targetTr = comp.service.partnerKnowledgeIndex;
                    if (targetTr < 0 || static_cast<std::size_t>(targetTr) >= m_local.units.size())
                    {
                        for (std::size_t u = 0; u < m_local.units.size(); ++u)
                        {
                            const auto & tp = m_local.units[u];
                            if (u != static_cast<std::size_t>(ki) && tp.present && tp.enemy == m_local.units[static_cast<std::size_t>(ki)].enemy &&
                                tp.transportCapacity && tp.loadingPlace > 0 &&
                                (comp.service.partnerUnitId == static_cast<std::int32_t>(u) ||
                                 tp.engineUnitId == comp.service.partnerUnitId ||
                                 state.posAfterReply[u] == cand.destination))
                            {
                                targetTr = static_cast<int>(u);
                                break;
                            }
                        }
                    }
                    if (targetTr >= 0 && static_cast<std::size_t>(targetTr) < m_local.units.size())
                        loadActions.push_back({targetTr, ki, cand.origin});
                }
            }
        }

        TransportContinueKey cKey = TransportHelper::buildTransportCacheKey(
            *this, eval, state, m_static->transportRelevantUnitKis, unloadDrops, loadActions, horizon);

        const TransportCachedValue * trHit = nullptr;
        // Workers read the barrier-frozen master snapshot first so 1-work hits match 1T/4T/8T bit-identically.
        if (m_isWorkerClone && m_masterOwner != nullptr &&
            m_masterOwner->m_fast && m_masterOwner->m_fast->transportMemo)
        {
            const auto & mCache = m_masterOwner->m_fast->transportMemo->trValCache;
            if (const auto hitIt = mCache.find(cKey); hitIt != mCache.end())
                trHit = &hitIt->second;
        }
        if (trHit == nullptr && m_fast && m_fast->transportMemo)
        {
            const auto & lCache = m_fast->transportMemo->trValCache;
            if (const auto hitIt = lCache.find(cKey); hitIt != lCache.end())
                trHit = &hitIt->second;
        }
        if (trHit != nullptr)
        {
            if (m_work < TRANSPORT_CACHE_HIT_WORK)
            {
                m_work = 0;
                return std::nullopt;
            }
            if (m_fast)
                ++m_fast->trValHits;
            m_work -= TRANSPORT_CACHE_HIT_WORK;
            const_cast<UnifiedTeamEvaluator *>(this)->m_lastEconTrWinEntries = trHit->winEntries;
            return trHit->total;
        }
        if (m_fast)
            ++m_fast->trValMisses;

        std::vector<int> trOrder(m_static->friendlyTransports.size());
        std::iota(trOrder.begin(), trOrder.end(), 0);
        std::vector<int> claimedProps(m_static->ferryProperties.size(), horizon);
        std::vector<MilliFunds> remTargetCap(m_unitCount, 0);
        for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
        {
            if (state.aliveAfterReply[ki] != 0 && m_local.units[ki].replacementCost > 0)
                remTargetCap[ki] = combatCapitalLoss(m_local.units[ki].replacementCost, state.hpAfterReply[ki], 0.0);
        }

        std::vector<WorkerEvalResult::TransportWinEntry> winEntries;
        const auto startWork = m_work;
        const auto ownVal = TransportHelper::evaluateTransportSideCached(
            *this, eval, state, unloadDrops, loadActions, trOrder, false, horizon, claimedProps, remTargetCap, &winEntries);
        if (!ownVal)
        {
            m_work = 0;
            return std::nullopt;
        }
        if (ownValOut != nullptr)
            *ownValOut = *ownVal;
        // Gate 3b: enemy side never has ACTION_UNLOAD drops, so enemyVal >= 0 strictly and ownVal is an exact upper bound.
        if (minNetForPrune != nullptr && *ownVal < *minNetForPrune)
        {
            if (prunedBeforeEnemyOut != nullptr)
                *prunedBeforeEnemyOut = true;
            return *ownVal;
        }
        const auto enemyVal = TransportHelper::evaluateTransportSideCached(
            *this, eval, state, unloadDrops, loadActions, trOrder, true, horizon, claimedProps, remTargetCap, nullptr);
        if (!enemyVal)
        {
            m_work = 0;
            return std::nullopt;
        }
        const MilliFunds netVal = *ownVal - *enemyVal;

        const_cast<UnifiedTeamEvaluator *>(this)->m_lastEconTrWinEntries = winEntries;
        // P0-1: never poison transport memo caches when evaluation aborted for main-thread callback.
        if (m_fast && m_fast->transportMemo && !m_workerNeedsMainThread)
        {
            m_fast->transportMemo->trValCache.emplace(
                std::move(cKey), TransportCachedValue{netVal, startWork - m_work, std::move(winEntries)});
        }
        return netVal;
    }
} // namespace Coordinator
