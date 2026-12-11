#pragma once

#include <queue>
#include <map>
#include <set>
#include <unordered_map>
#include <functional>
#include <memory>
#include <optional>
#include <tuple>

#include "ai/coordinator/mobilityfield.h"
#include "ai/coordinator/screenfireprofile.h"
#include "ai/coordinator/combatencirclement.h"
#include "ai/coordinator/combatrecruitreply.h"
#include "ai/coordinator/orderedopeningreplay.h"
#include <array>
#include <QString>
#include "ai/coordinator/replyprediction.h"
#include "ai/coordinator/unifiedspecialactions.h"

namespace Coordinator
{
    enum class TacticalReply
    {
        Economic,
        InterruptCapture,
        ArmorAndInfantry,
        ClearGuard,
        PreserveCapture,
        InfantryCapture,
        TargetUnit,
        BypassUnit,
        ContainUnit,
        WaitOnProperty
    };

    struct ForbiddenFiringTile
    {
        int shooter{NO_UNIT};
        TilePoint tile{INVALID_TILE};
        bool operator==(const ForbiddenFiringTile &) const = default;
    };

    struct ReplyWaveExclusions
    {
        std::span<const int> withdrawn;
        int reassignedShooter{NO_UNIT};
        int reopenedTarget{NO_UNIT};
        std::span<const ForbiddenFiringTile> forbiddenFiringTiles;
    };

    struct CombatPawn
    {
        TilePoint tile{INVALID_TILE};
        bool present{false};
        bool enemy{false};
        bool ignoresCollision{false};
        std::int32_t grid{-1};
        std::int32_t movement{0};
        std::int32_t engineUnitId{NO_UNIT};
        bool capper{false};
        bool carrying{false};
        int availableShots{0};
        MilliFunds replacementCost{0};
        double repairCostModifier{1.0};
        double realHp{-1};
        std::array<int,2> ammoByWeapon{-1,-1};
        std::array<int,2> maxAmmoByWeapon{-1,-1};
        // A parked indirect can travel on a prior turn without moving and firing on this one.
        int travelGrid{-1};
        // Same native movement rules as this opening, before any fuel trim.
        int movementBeforeFuel{-1};
        bool transportCapacity{},supportsUnits{};
        bool autoRation{false};
        bool hasNativeWeapon{};
        std::int32_t unitType{0};
        std::int32_t fuel{-1};
        std::int32_t maxFuel{-1};
        std::optional<std::int32_t> dailyFuelCost{0};
        bool isStealthed{false};
        bool canStealth{false};
        std::optional<std::int32_t> stealthFuelExtra{0};
        std::int32_t loadingPlace{0};
        std::int32_t loadedUnitCount{0};
        MilliFunds loadedCargoCost{0};
        std::int32_t carrierKnowledgeIndex{NO_UNIT};
        std::int32_t cargoSlotIndex{-1};
        bool cargoHasMoved{false};
        std::vector<std::int32_t> loadedCargoKis;
        std::vector<std::int32_t> compatiblePassengerKis;
    };

    struct CombatPosPawn
    {
        TilePoint tile{INVALID_TILE};
        bool present{false};
        bool enemy{false};
        bool ignoresCollision{false};
        std::int32_t grid{-1};
        std::int32_t movement{0};
        std::int32_t engineUnitId{NO_UNIT};
        bool capper{false};
        bool carrying{false};
    };

    struct CombatReplyPair
    {
        const ReplyShooterFacts *facts{};
        const ReplyShotBase *base{};
        TilePoint firing{INVALID_TILE};
        ResolvedReplyShot shot;
        double firstHitRemaining{-1};
        double rawPrimary{};
        std::optional<OpeningLaneExchange> native;
        std::vector<CombatFiringOption> firingOptions;
        std::vector<CombatBlockOrder> vacates;

        void reset()
        {
            facts = nullptr;
            base = nullptr;
            firing = INVALID_TILE;
            shot = ResolvedReplyShot{};
            firstHitRemaining = -1;
            rawPrimary = 0.0;
            native.reset();
            firingOptions.clear();
            vacates.clear();
        }
    };

    struct ProductionForecastBoard;
    struct CombatMovementCache
    {
        using Key = std::tuple<int,int,int,bool,std::vector<int>>;
        using UnblockedKey = std::tuple<int,int,int>;
        using Costs = std::shared_ptr<const std::vector<std::int32_t>>;
        struct ReplyScratch
        {
            std::vector<CombatPosPawn> posUnits;
            std::vector<std::int32_t> posCells;
            std::vector<Costs> posReach;
            std::vector<std::int32_t> posReachDirty;
            Key posLookupKey{};
            std::vector<int> targetUnits;
            std::vector<std::array<int, 2>> counterLoad;
            std::vector<std::size_t> poolPosByUnit;
            std::vector<std::size_t> shooterCounts;
            std::vector<std::size_t> lastTarget;
            std::vector<std::size_t> shooterOffsets;
            std::vector<std::size_t> edgeTargets;
            std::vector<CombatReplyPair> activePairs;
            std::vector<std::size_t> writeCursor;
            std::vector<OneActionTarget> targets;
            std::vector<bool> spent;
            std::vector<TilePoint> reserved;
            std::vector<double> realHp;
            std::vector<TilePoint> firedFrom;
            std::vector<std::uint8_t> shooterAllowed;
        };
        struct KeyHash
        {
            std::size_t operator()(const Key & k) const noexcept
            {
                std::size_t h = Coordinator::hashCombine(0, static_cast<std::size_t>(std::get<0>(k)));
                h = Coordinator::hashCombine(h, static_cast<std::size_t>(std::get<1>(k)));
                h = Coordinator::hashCombine(h, static_cast<std::size_t>(std::get<2>(k)));
                h = Coordinator::hashCombine(h, static_cast<std::size_t>(std::get<3>(k)));
                for (const int b : std::get<4>(k))
                    h = Coordinator::hashCombine(h, static_cast<std::size_t>(b));
                return h;
            }
        };
        struct UnblockedKeyHash
        {
            std::size_t operator()(const UnblockedKey & k) const noexcept
            {
                std::size_t h = Coordinator::hashCombine(0, static_cast<std::size_t>(std::get<0>(k)));
                h = Coordinator::hashCombine(h, static_cast<std::size_t>(std::get<1>(k)));
                return Coordinator::hashCombine(h, static_cast<std::size_t>(std::get<2>(k)));
            }
        };
        struct UnblockedField
        {
            Costs costs;
            std::vector<int> reachableCells;
        };
        static constexpr std::size_t maxEntries = 8192;
        std::unordered_map<Key,Costs,KeyHash> fields;
        std::unordered_map<UnblockedKey,UnblockedField,UnblockedKeyHash> unblockedFields;
        std::map<const MobilityCostGrid*,int> minimumEntryCost;
        ReplyScratch replyScratch;
        int hits{}, misses{};
    };
    struct BreakableTerrainTile
    {
        TilePoint tile{INVALID_TILE};
        std::int32_t hpSteps{UNIT_HP_STEPS};
        bool opensPlasma{false};
        std::vector<TilePoint> openedTiles;
        MilliFunds directWeaponStake{0};
        std::vector<TilePoint> hazardTiles;
        std::int32_t hazardDamageSteps{0};
        bool hazardSingleTarget{true};
        bool hazardActiveE0{false};
        std::optional<std::int32_t> rawHp;
    };

    struct RememberedStealthEnemy
    {
        std::int32_t engineUnitId{NO_UNIT};
        QString unitId;
        std::int32_t ownerId{NO_OWNER};
        std::int32_t unitType{0};
        MilliFunds replacementCost{0};
        double lastSeenHp{static_cast<double>(UNIT_HP_STEPS)};
        std::int32_t movement{0};
        bool ignoresCollision{false};
        TilePoint lastSeenTile{INVALID_TILE};
        std::vector<TilePoint> beliefTiles;
        // Indexed by knowledgeUnitIndex: max base damage friendly ki deals to / receives in counter from this stealth enemy.
        std::vector<double> friendlyBaseDamage;
        std::vector<double> counterBaseDamage;
    };

    struct CombatTerrain
    {
        std::int32_t width{0};
        std::int32_t height{0};
        std::int64_t *workLeft{};
        TilePoint guardedHQ{INVALID_TILE};
        bool hqVictoryRuleActive{false};
        bool firstHqVictoryRule{false};
        bool fogOfWarActive{false};
        std::vector<TilePoint> winningEnemyHqs;
        std::vector<TilePoint> losingOwnHqs;
        // A proposed F0 purchase is present before the opponent chooses its E0 movement.
        std::set<std::pair<int,int>> friendlyBirthSites;
        std::function<double(int, int, int)> weapon;
        OwnFireAt ownFire;
        std::function<double(int, TilePoint)> envWeapon;
        std::function<std::array<double,2>(int,int,int)> weaponSlots;
        std::function<TerrainDefenseRule(int, TilePoint)> defense;
        TacticalReply policy{TacticalReply::Economic};
        int replyTarget{NO_UNIT};
        const OpeningRecruitTarget *openingRecruitTarget{};
        const OrderedOpeningPolicy *orderedOpening{};
        int containShooter{NO_UNIT};
        TilePoint containFrom{INVALID_TILE};
        bool pay(std::int64_t work) const
        {
            if (!workLeft || work < 0 || *workLeft < work)
                return false;
            *workLeft -= work;
            return true;
        }
        std::vector<CombatPawn> units;
        std::vector<RememberedStealthEnemy> rememberedStealthEnemies;
        std::vector<BreakableTerrainTile> breakableTerrains;
        std::vector<MobilityCostGrid> grids;
        std::shared_ptr<const ProductionForecastBoard> production;
        std::shared_ptr<CombatMovementCache> movementCache;
        std::int64_t comparisonWork{-1};
        bool completeProductionMenu{};
        bool ordinaryCaptureInstallments{};
        bool terrainAwareFiringTile{false};
        bool transporterRefresh{true};
        bool specialDestruction{false};
        SiloRuleParameters siloRules;
        std::vector<MilliFunds> siloCargoCapital;
        int maxFerryHorizon{0};
        // Non-bridge / valid load-unload terrain mask per unit (optional, empty means all enterable tiles allowed).
        std::map<int, std::vector<std::uint8_t>> transportLoadTerrainMask;
        std::map<int, std::vector<std::uint8_t>> transportUnloadTerrainMask;
        std::function<bool(int,int,std::int64_t&)> certifyRetainedWalkProfile;
        std::shared_ptr<const ScreenFireProfile> screenFire;
        std::shared_ptr<ScreenRuleDemand> screenDemand;
        std::function<bool(int,TilePoint)> canRepairOnTerrain;
        std::function<std::int32_t(int,TilePoint)> repairStepsOnTerrain;
        MilliFunds observerFunds{-1};
        MilliFunds enemyFunds{-1};
        std::vector<ObservedReplyDefender> observedDefenders;
        std::int64_t quoteWorkOffer(std::int64_t remaining,int divisor,std::int64_t cap) const
        {
            const auto initial=comparisonWork<0 ? remaining : comparisonWork;
            return std::min(cap,initial/divisor);
        }
        std::optional<std::int64_t> quoteWorkQuota(std::int64_t remaining,int divisor,std::int64_t cap) const
        {
            const auto quota=quoteWorkOffer(remaining,divisor,cap);
            if (remaining<quota) return {};
            return quota;
        }
    };

    struct LoadedCombatWeapon
    {
        double base{-1};
        int slot{-1};
    };

    LoadedCombatWeapon supportWeapon(const CombatTerrain &terrain, int actor, int target, int distance,
                                     const std::array<int,2> &load);

    inline void spendCombatRound(std::array<int,2> &load, int slot)
    {
        if (slot >= 0 && slot < static_cast<int>(load.size()) && load[slot] > 0)
            --load[slot];
    }

    int minimumTerrainEntryCost(const MobilityCostGrid &grid);

    // Every team and opponent reply sees the same native directional terrain.
    // Price its lower movement bound once in board setup, before per-job work
    // is divided. A dated path is still required for any actual moving shot.
    std::int64_t prepareCaptureMovementBounds(const CombatTerrain &terrain,std::int64_t &budget);

    class CombatReplyPosition
    {
      public:
        using PosPawn = CombatPosPawn;

        CombatReplyPosition(const CombatTerrain &terrain, std::span<const PlanReplyAction> actions,
                            const ResolvedPlanReply &resolved,
                            CombatMovementCache::ReplyScratch *scratch = nullptr);

        CombatReplyPosition(const CombatTerrain &terrain, std::span<const CombatPosPawn> position,
                            std::int64_t &work);

        ~CombatReplyPosition();

        bool sameLivingRoster(const OpeningLaneState &state) const;

        // Cost of one enemy order on the current board. A friend can be crossed, but cannot share an endpoint.
        int movementCost(int unit, TilePoint tile);
        const std::vector<CombatBlockOrder> & vacateForShot(int shooter, TilePoint tile, const std::vector<bool> &unavailable);
        void applyVacates(std::span<const CombatBlockOrder> orders);

        bool hasReachField(int id) const
        {
            return id >= 0 && id < static_cast<int>(m_reach.size()) && m_reach[static_cast<std::size_t>(id)] != nullptr;
        }

        TilePoint firingTile(const ReplyShooterFacts &shooter)
        {
            return firingTile(shooter, INVALID_TILE, [](TilePoint) { return std::pair{0., 0}; });
        }

        template<class Rank>
        TilePoint firingTile(const ReplyShooterFacts &shooter, TilePoint fixed, Rank &&rank,
                            const std::vector<bool> *unavailable = nullptr,
                            std::vector<CombatBlockOrder> *vacates = nullptr,
                            std::span<const ForbiddenFiringTile> forbidden = {})
        {
            const auto &pawn = m_units.at(shooter.shooterIndex);
            if (!pawn.present)
                return INVALID_TILE;
            if (!shooter.direct)
                return pawn.tile == shooter.tile && (fixed == INVALID_TILE || fixed == pawn.tile) ? pawn.tile : INVALID_TILE;
            TilePoint best = INVALID_TILE;
            std::optional<std::tuple<double, int, int, int, int>> bestRank;
            for (auto tile : shooter.firingTiles)
            {
                if (fixed != INVALID_TILE && fixed != tile)
                    continue;
                if (!forbidden.empty() &&
                    std::ranges::any_of(forbidden, [&](const ForbiddenFiringTile & f) {
                        return f.shooter == shooter.shooterIndex && f.tile == tile;
                    }))
                    continue;
                int cost = movementCost(shooter.shooterIndex, tile);
                const std::vector<CombatBlockOrder> *chain = nullptr;
                if (cost < 0 && unavailable != nullptr && vacates != nullptr)
                {
                    chain = &vacateForShot(shooter.shooterIndex, tile, *unavailable);
                    if (!chain->empty())
                        cost = travelCost(shooter.shooterIndex, tile);
                }
                if (cost < 0)
                    continue;
                const auto [counter, defense] = rank(tile);
                const auto key = std::tuple{counter, -defense, cost, tile.y, tile.x};
                if (!bestRank || key < *bestRank)
                {
                    bestRank = key;
                    best = tile;
                    if (vacates != nullptr)
                    {
                        if (chain != nullptr)
                            *vacates = *chain;
                        else
                            vacates->clear();
                    }
                }
            }
            return best;
        }


        // The four neighboring cells are a bounded assignment problem; one pawn can occupy at most one exit.
        void reserveExits(int target, const std::vector<bool> &spent, std::vector<TilePoint> &reserved,
                          CombatEncirclement &trap);

        void refreshExits(CombatEncirclement &trap) const;

        void apply(std::int32_t shooter, TilePoint firing, bool shooterSurvives, std::int32_t target,
                   bool targetSurvives);

        void applyOpeningFight(const OpeningRecruitFight &shot);

        std::vector<TilePoint> locations() const;

        bool exhausted() const
        {
            return m_exhausted;
        }

      private:
        void clearReach();
        bool pay(std::int64_t work);
        int travelCost(int unit, TilePoint tile);
        std::vector<CombatBlockOrder> buildVacateChain(int blocker, int follower,
                                                      const std::vector<bool> &unavailable);

        std::size_t cell(TilePoint tile) const
        {
            return static_cast<std::size_t>(tile.y) * m_terrain.width + tile.x;
        }

        CombatMovementCache::Costs reachable(const PosPawn &pawn);

        static constexpr std::int32_t MAX_SETTLED_PER_REPLAY = 100000;
        const CombatTerrain &m_terrain;
        std::vector<PosPawn> m_ownedUnits;
        std::vector<std::int32_t> m_ownedCells;
        std::vector<CombatMovementCache::Costs> m_ownedReach;
        std::vector<std::int32_t> m_ownedReachDirty;
        CombatMovementCache::Key m_ownedLookupKey{};
        std::vector<PosPawn> &m_units;
        std::vector<std::int32_t> &m_cells;
        std::vector<CombatMovementCache::Costs> &m_reach;
        std::vector<std::int32_t> &m_reachDirty;
        CombatMovementCache::Key &m_lookupKey;
        std::map<std::pair<int, int>, std::vector<CombatBlockOrder>> m_vacateChains;
        std::int64_t *m_vacateWork{};
        std::int32_t m_settled{0};
        bool m_exhausted{false};
    };

    struct CaptureChip
    {
        int shooter{NO_UNIT};
        TilePoint from{INVALID_TILE};
        double targetBefore{}, targetAfter{};
        MilliFunds damage{}, counter{}, foregoneCapture{};
        MilliFunds exchange() const { return damage-counter-foregoneCapture; }
    };

    // One economically best physical witness per victim and remaining displayed HP.
    // Different hits in the same HP bucket have the same capture rate.
    using CaptureChips = std::map<std::pair<int,int>,CaptureChip>;

    struct LethalFiringThreat
    {
        int victim{NO_UNIT}, shooter{NO_UNIT};
        std::vector<TilePoint> origins;
    };

    std::optional<PlanReplyRun> combatPlanReply(const ResolvedPlanReply &resolved,
                                                std::span<const PlanReplyAction> actions,
                                                const CombatTerrain &terrain, std::vector<TilePoint> &locations,
                                                FlatIntMap<int> &enemyReplyHp,
                                                CombatEncirclement *containment = nullptr,
                                                FlatIntMap<double> *realAfter = nullptr,
                                                std::vector<LethalFiringThreat> *lethalThreats = nullptr,
                                                CaptureChips *captureChips = nullptr,
                                                std::optional<OpeningRecruitFight> *recruitFight = nullptr,
                                                std::vector<TilePoint> *alternativeFiringSquares = nullptr,
                                                std::vector<OpeningRecruitWindow> *openingWindows = nullptr,
                                                std::vector<OpeningLaneAction> *servicedShots = nullptr,
                                                std::vector<int> *counterWeapons = nullptr,
                                                std::optional<std::span<const OpeningLaneShot>> fixedShots = std::nullopt,
                                                const ReplyWaveExclusions & exclusions = {});

    std::optional<PlanReplyRun> combatPlanReply(const ResolvedPlanReply &resolved,
                                                std::span<const PlanReplyAction> actions,
                                                const CombatTerrain &terrain, std::vector<TilePoint> &locations,
                                                std::map<int, int> &enemyReplyHp,
                                                CombatEncirclement *containment = nullptr,
                                                std::map<int,double> *realAfter = nullptr,
                                                std::vector<LethalFiringThreat> *lethalThreats = nullptr,
                                                CaptureChips *captureChips = nullptr,
                                                std::optional<OpeningRecruitFight> *recruitFight = nullptr,
                                                std::vector<TilePoint> *alternativeFiringSquares = nullptr,
                                                std::vector<OpeningRecruitWindow> *openingWindows = nullptr,
                                                std::vector<OpeningLaneAction> *servicedShots = nullptr,
                                                std::vector<int> *counterWeapons = nullptr);
}
