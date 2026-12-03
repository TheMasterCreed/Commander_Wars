#pragma once

#include "ai/coordinator/coordinatorcommon.h"
#include "ai/coordinator/mobilityfield.h"
#include "ai/coordinator/propertyeconomics.h"
#include "ai/coordinator/propertystockfield.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <shared_mutex>
#include <span>
#include <tuple>
#include <vector>

namespace Coordinator
{
    inline constexpr double UNIFIED_PROD_FULL_HP = 10.0;
    inline constexpr double UNIFIED_PROD_HP_PERCENT_PER_STEP = 10.0;
    inline constexpr double UNIFIED_PROD_PERCENT_SCALE = 100.0;
    inline constexpr std::int32_t UNIFIED_PROD_DEFAULT_HORIZON = 10;
    inline constexpr std::int32_t UNIFIED_PROD_MAX_MAP_HORIZON = 18;
    inline constexpr std::int32_t UNIFIED_PROD_DEFAULT_CAP_POINTS = 20;
    inline constexpr std::size_t UNIFIED_PROD_EXACT_SITE_LIMIT = 4;
    inline constexpr std::size_t UNIFIED_PROD_EXHAUSTIVE_SITE_LIMIT = 3;
    inline constexpr std::size_t UNIFIED_PROD_EXHAUSTIVE_PLAN_LIMIT = 128;
    inline constexpr double UNIFIED_PROD_COVERAGE_CACHE_SCALE = 1000.0;
    inline constexpr std::int32_t UNIFIED_PROD_UNREACHABLE_TURNS = 1000000;
    inline constexpr std::int32_t UNIFIED_PROD_DEFAULT_SITE_DEFENSE_STARS = 3;
    inline constexpr double UNIFIED_PROD_DEFENSE_PER_STAR_PCT = 10.0;
    inline constexpr double UNIFIED_PROD_MIN_DEFENSE_FACTOR = 0.1;
    inline constexpr std::int32_t UNIFIED_PROD_FUTURE_WAVES = 1;
    inline constexpr std::int32_t UNIFIED_PROD_OPEN_ADJACENT_SLOTS = 4;
    inline constexpr std::int32_t UNIFIED_PROD_REPAIR_STEPS = 2;
    inline constexpr std::int32_t UNIFIED_PROD_SILO_RADIUS = 2;
    inline constexpr std::int32_t UNIFIED_PROD_SILO_DAMAGE_STEPS = 3;
    inline constexpr double UNIFIED_PROD_SILO_MIN_SURVIVE_HP = 0.1;

    struct ProductionUnitTemplate
    {
        QString unitId;
        MilliFunds cost{0};
        // Post-power unpowered effective cost for Wave 1+ (0 falls back to cost).
        MilliFunds futureCost{0};
        std::int32_t movementPoints{0};
        // Post-power unpowered effective MP for Wave 1+ (0 falls back to movementPoints).
        std::int32_t futureMovementPoints{0};
        std::int32_t minRange{1};
        std::int32_t maxRange{1};
        std::int32_t maxAmmo{0};
        // Independent weapon-slot magazines (-1 falls back to legacy maxAmmo; 0 means unlimited).
        std::int32_t maxAmmo1{-1};
        std::int32_t maxAmmo2{-1};
        // Live fuel endurance & upkeep (0 means unlimited / fuel not modeled).
        std::int32_t maxFuel{0};
        std::int32_t dailyFuelBurn{0};
        std::int32_t hiddenDailyFuelBurn{0};
        double defenseBonusPct{0.0};
        bool canMoveAndFire{true};
        bool canCounterOnRangeAttacks{false};
        bool canCapture{false};
        std::int32_t captureRate{0};
        bool hasWeapons{false};
        bool isTransporter{false};
        bool isStealthCapable{false};
        bool canResupplyUnits{false};
        std::int32_t loadingPlace{0};
        // When true, empty transportableTemplateIndices means carries no buildable templates (never falls back to all ground units).
        bool hasExplicitTransportList{false};
        std::vector<int> transportableTemplateIndices;
        // Optional per-cell engine load/unload masks (empty means all enterable tiles allowed).
        std::vector<std::uint8_t> canLoadAtCell;
        std::vector<std::uint8_t> canUnloadAtCell;
        // Optional per-cell firing range overrides when CO/terrain varies range spatially.
        std::vector<std::int16_t> tileMinRange;
        std::vector<std::int16_t> tileMaxRange;
        std::int32_t maxPossibleRange{0};
        bool bypassesGroundDefense{false};
        bool ignoresCollision{false};
        std::int32_t unitType{0};
        int gridId{-1};
        // Indexed by enemyIndex in ProductionModelInput::enemies; negative means cannot hurt.
        std::vector<double> baseDamageVsEnemy;
        std::vector<double> returnDamageFromEnemy;
        std::vector<double> enemyFirstStrikeVsMe;
        std::vector<double> counterDamageWhenStruck;
        // Weapon slot used vs enemyIndex: 0=legacy/shared, 1=weapon1, 2=weapon2.
        std::vector<std::uint8_t> weaponSlotVsEnemy;
        // Optional engine Unit::canAttackStealthedUnit masks (empty falls back to canMoveAndFire).
        std::vector<std::uint8_t> canAttackStealthedEnemy;
        // Indexed by templateIndex in ProductionModelInput::templates; negative means cannot hurt.
        std::vector<double> baseDamageVsTemplate;
        std::vector<std::uint8_t> canAttackStealthedTemplate;
        // Indexed by enemyIndex; populated when isStealthCapable (1 if enemy can attack this unit while stealthed).
        std::vector<std::uint8_t> enemyCanAttackStealthedMe;
    };

    struct ProductionEnemyUnit
    {
        int knowledgeUnitIndex{NO_UNIT};
        TilePoint tile{INVALID_TILE};
        int gridId{-1};
        MilliFunds replacementCost{0};
        double hp{UNIFIED_PROD_FULL_HP};
        std::int32_t movementPoints{0};
        std::int32_t minRange{1};
        std::int32_t maxRange{1};
        bool canMoveAndFire{true};
        bool canCounterOnRangeAttacks{false};
        bool canCapture{false};
        std::int32_t captureRate{0};
        MilliFunds perTurnThreat{0};
        std::int32_t unitType{0};
        std::int32_t spawnDelayTurns{0};
        bool bypassesGroundScreen{false};
        bool ignoresCollision{false};
        bool isStealthCapable{false};
        bool isProjected{false};
        std::int32_t defenseStars{0};
        double defenseBonusPct{0.0};
        bool repairsOnTile{false};
        // Negative sentinel falls back to repairsOnTile ? UNIFIED_PROD_REPAIR_STEPS : 0.
        double repairStepsOnTile{-1.0};
        double initialFriendlyCoverage{0.0};
        std::int32_t initialThreatStopTurn{UNIFIED_PROD_UNREACHABLE_TURNS};
        std::int32_t directAttackSlots{UNIFIED_PROD_OPEN_ADJACENT_SLOTS};
        MilliFunds bestE0FriendlyStrikeNet{0};
    };

    struct UnifiedProductionSite
    {
        TilePoint tile{INVALID_TILE};
        OwnerSign owner{OwnerSign::Neutral};
        QString buildingId;
        std::vector<int> buildableTemplateIndices;
        // Optional per-site cost and defense overrides parallel to buildableTemplateIndices.
        std::vector<MilliFunds> buildableTemplateCosts;
        std::vector<MilliFunds> buildableTemplateFutureCosts;
        std::vector<std::int32_t> buildableTemplateDefenseStars;
        MilliFunds ownerAvailableFunds{0};
        MilliFunds ownerLiquidFunds{0};
        MilliFunds ownerIncome{0};
        MilliFunds ownerNetPerTurnIncome{0};
        std::int32_t defenseStars{UNIFIED_PROD_DEFAULT_SITE_DEFENSE_STARS};
        // Indexed by friendly knowledgeUnitIndex when populated for enemy sites.
        std::vector<int> enemyCounterTemplateIndices;
        // Indexed by enemyIndex when populated on own production sites for spawn-pad E0 survival.
        std::vector<std::uint8_t> enemyCanStrikeInE0;
        std::vector<std::uint8_t> enemyCapperCanStepInE0;
        std::vector<std::uint8_t> enemyCapperCanStepInE1;
        // Earliest turn in [1, H-1] where uncovered local enemy combat surplus can occupy/overrun this site pad.
        std::int32_t overrunTurn{UNIFIED_PROD_UNREACHABLE_TURNS};
        MilliFunds overrunHoldValue{0};
    };

    struct ProductionCapturableProperty
    {
        TilePoint tile{INVALID_TILE};
        MilliFunds income{0};
        // Negative sentinel falls back to income for backward-compatible symmetric capture swing.
        MilliFunds enemyLostIncome{-1};
        OwnerSign owner{OwnerSign::Neutral};
        std::int32_t claimedTurn{UNIFIED_PROD_DEFAULT_HORIZON};
        bool blocked{false};
        std::int32_t offensiveBonus{0};
        std::int32_t defensiveBonus{0};
        std::int32_t powerChargeBonus{0};
        MilliFunds hqEliminationValue{0};
        MilliFunds oneShotStrategicSwing{0};
        bool singleTurnStepActivate{false};
        std::int32_t enemyCapperTurn{UNIFIED_PROD_UNREACHABLE_TURNS};
    };

    struct EnemySiteCounterThreat
    {
        int gridId{-1};
        std::int32_t movementPoints{0};
        std::int32_t minRange{1};
        std::int32_t maxRange{1};
        bool canMoveAndFire{true};
        MilliFunds cost{0};
        double baseDamageVsFriendly{0.0};
        double friendlyReturnDamage{0.0};
    };

    struct ProductionFriendlyPassenger
    {
        TilePoint tile{INVALID_TILE};
        int gridId{-1};
        std::int32_t movementPoints{0};
        bool canCapture{false};
        std::int32_t captureRate{0};
        bool hasWeapons{false};
        MilliFunds liveCapital{0};
        int templateIndex{-1};
        bool claimedOnFoot{false};
    };

    struct ProductionFriendlyTransport
    {
        TilePoint tile{INVALID_TILE};
        int templateIndex{-1};
        std::int32_t loadingPlace{0};
        std::int32_t loadedCount{0};
        std::int32_t loadedCapperCount{-1};
        int loadedCapperGridId{-1};
        std::int32_t loadedCapperMove{0};
        std::int32_t loadedCapperRate{0};
    };

    struct ProductionFuelEndangeredUnit
    {
        TilePoint tile{INVALID_TILE};
        MilliFunds liveCapital{0};
        std::int32_t crashDay{UNIFIED_PROD_UNREACHABLE_TURNS};
    };

    struct ProductionOwnProperty
    {
        TilePoint tile{INVALID_TILE};
        MilliFunds captureLoss{0};
        bool isHq{false};
        MilliFunds income{0};
    };

    struct ProductionFriendlyCombatUnit
    {
        TilePoint tile{INVALID_TILE};
        int gridId{-1};
        std::int32_t movementPoints{0};
        std::int32_t minRange{1};
        std::int32_t maxRange{1};
        bool canMoveAndFire{true};
        bool canCapture{false};
        bool bypassesGroundDefense{false};
        bool ignoresCollision{false};
        std::int32_t unitType{0};
        MilliFunds liveCapital{0};
        MilliFunds replacementCost{0};
        int templateIndex{-1};
    };

    struct ProjectedProductionSpawn
    {
        int siteIdx{-1};
        TilePoint tile{INVALID_TILE};
        int ownerPlayerId{-1};
        int templateIdx{-1};
        QString unitId;
        MilliFunds cost{0};
        double hp{UNIFIED_PROD_FULL_HP};
        int gridId{-1};
        std::int32_t movementPoints{0};
        std::int32_t minRange{1};
        std::int32_t maxRange{1};
        bool canMoveAndFire{true};
        bool canCounterOnRangeAttacks{false};
        bool isStealthCapable{false};
        bool canCapture{false};
        std::int32_t captureRate{0};
        bool hasWeapons{false};
        bool bypassesGroundScreen{false};
        bool ignoresCollision{false};
        bool useTerrainDefense{true};
        std::int32_t unitType{0};
        bool padOccupiedNow{false};
        // First active move/attack turn (2: newly spawned unit cannot move on its spawn turn).
        std::int32_t spawnMoveTurn{2};
        // Indexed by knowledgeUnitIndex for zero-JS O(1) queries inside UnifiedTeamEvaluator.
        std::vector<double> baseDamageVsUnitKi;
        std::vector<double> counterFromUnitKi;
        std::vector<double> attackDamageFromUnitKi;
        std::vector<std::uint8_t> canAttackStealthedUnitKi;
        std::vector<std::uint8_t> unitCanAttackStealthedMeKi;
    };

    struct ProductionModelInput
    {
        std::int32_t width{0};
        std::int32_t height{0};
        std::int32_t horizonTurns{UNIFIED_PROD_DEFAULT_HORIZON};
        std::int32_t capturePointsToCapture{UNIFIED_PROD_DEFAULT_CAP_POINTS};
        bool useAdvanceWars4DamageFormula{false};
        double terrainDefensePerStarPct{UNIFIED_PROD_DEFENSE_PER_STAR_PCT};
        bool hpDefenseReduction{true};
        MilliFunds currentFunds{0};
        MilliFunds nextTurnIncome{0};
        MilliFunds nextTurnRepairBill{0};
        MilliFunds wave2RepairBill{0};
        MilliFunds friendlyDirectCapital{0};
        MilliFunds enemyDirectCapital{0};
        MilliFunds friendlyAntiAirCapital{0};
        MilliFunds enemyAirCapital{0};
        MilliFunds friendlyNavalDirectCapital{0};
        MilliFunds enemyNavalDirectCapital{0};
        std::int32_t friendlyNavalDirectCount{0};
        std::int32_t friendlyNavalIndirectCount{0};
        std::int32_t enemyNavalDirectCount{0};
        MilliFunds friendlyAntiSubCapital{0};
        MilliFunds friendlyStealthCapital{0};
        MilliFunds enemySubCapital{0};
        MilliFunds totalFriendlyCombatCapital{0};
        MilliFunds totalEnemyCombatCapital{0};
        std::int32_t friendlyScreenBodies{0};
        std::int32_t friendlyVehicleScreens{0};
        std::int32_t friendlyNavalScreenBodies{0};
        std::int32_t enemyDirectCount{0};
        std::int32_t friendlyCombatUnitCount{0};
        std::int32_t friendlyDirectVehicleCount{0};
        std::int32_t friendlyIndirectCount{0};
        MilliFunds friendlyIndirectCapital{0};
        std::int32_t friendlyCapperCount{0};
        std::int32_t totalFrontDirectSlots{0};
        std::int32_t navalFrontDirectSlots{0};
        bool frontDirectSlotsMeasured{false};
        std::vector<MobilityCostGrid> grids;
        std::vector<ProductionUnitTemplate> templates;
        std::vector<ProductionEnemyUnit> enemies;
        std::vector<UnifiedProductionSite> sites;
        std::vector<ProductionCapturableProperty> properties;
        std::vector<ProductionFriendlyPassenger> friendlyPassengers;
        std::vector<ProductionFriendlyTransport> friendlyTransports;
        std::vector<ProductionFuelEndangeredUnit> fuelEndangeredUnits;
        std::vector<ProductionOwnProperty> ownProperties;
        std::vector<ProductionFriendlyCombatUnit> friendlyCombatUnits;
        std::vector<ProjectedProductionSpawn> projectedEnemySpawns;
        std::vector<ProjectedProductionSpawn> projectedOwnSpawns;
        // Keyed by (enemySite.x, enemySite.y, friendlyKnowledgeUnitIndex) for exact enemy-spawn box-in checks.
        std::map<std::tuple<std::int32_t, std::int32_t, int>, EnemySiteCounterThreat> enemySiteCounters;
        // Exact per-turn denial value (MilliFunds) when a surviving friendly unit blocks an enemy production site.
        std::map<std::pair<std::int32_t, std::int32_t>, MilliFunds> enemySiteBlockValue;
        // Exact per-horizon loss (MilliFunds) when an enemy captures our own HQ, allied site, or victory-rule property.
        std::map<std::pair<std::int32_t, std::int32_t>, MilliFunds> ownStrategicLoss;
        // Total offensive + defensive + powerCharge/2 aura bonus (%) on owned buildings for FutureArmy(tau) mirror valuation.
        std::map<std::pair<std::int32_t, std::int32_t>, std::int32_t> ownStrategicAuraBonusPct;
        // Projected deployed combat capital by turn tau = 0..H-1 (1:1 symmetric for aura/strike valuation).
        std::vector<MilliFunds> futureCombatCapByTurn;
        std::vector<MilliFunds> enemyFutureCombatCapByTurn;
    };

    struct ProductionBuildOrder
    {
        TilePoint tile{INVALID_TILE};
        QString unitId;
        int templateIndex{-1};
        MilliFunds cost{0};
        MilliFunds survivingCapital{0};
        MilliFunds utility{0};
        MilliFunds capperGain{0};
        MilliFunds combatGain{0};
        MilliFunds transportGain{0};
        MilliFunds resupplyGain{0};
        std::uint64_t rescuedFuelMask{0};
        std::int32_t arrivalTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
    };

    struct ProductionPlan
    {
        std::vector<ProductionBuildOrder> orders;
        MilliFunds todayUtility{0};
        MilliFunds tomorrowUtility{0};
        MilliFunds totalValue{0};
        MilliFunds saveOnlyValue{0};
        MilliFunds spentFunds{0};
        MilliFunds remainingFunds{0};
        bool choseSave{false};
    };

    struct DynamicBitMaskView
    {
        std::uint64_t lo{0};
        std::span<const std::uint64_t> hi;
    };

    struct DynamicBitMask
    {
        static constexpr std::size_t WORD_BITS = 64;
        static constexpr std::size_t BITMASK_HASH_MIX = 0x9e3779b97f4a7c15ULL;
        static constexpr std::size_t BITMASK_HASH_SHIFT = 6;
        std::uint64_t lo{0};
        std::vector<std::uint64_t> hi;

        bool empty() const noexcept
        {
            if (lo != 0ULL)
                return false;
            for (const std::uint64_t w : hi)
            {
                if (w != 0ULL)
                    return false;
            }
            return true;
        }

        bool any() const noexcept { return !empty(); }

        void clear() noexcept
        {
            lo = 0;
            hi.clear();
        }

        bool test(std::size_t bit) const noexcept
        {
            if (bit < WORD_BITS)
                return (lo & (std::uint64_t{1} << bit)) != 0ULL;
            const std::size_t idx = (bit / WORD_BITS) - 1;
            return idx < hi.size() && (hi[idx] & (std::uint64_t{1} << (bit % WORD_BITS))) != 0ULL;
        }

        void set(std::size_t bit)
        {
            if (bit < WORD_BITS)
            {
                lo |= (std::uint64_t{1} << bit);
                return;
            }
            const std::size_t idx = (bit / WORD_BITS) - 1;
            if (idx >= hi.size())
                hi.resize(idx + 1, 0ULL);
            hi[idx] |= (std::uint64_t{1} << (bit % WORD_BITS));
        }

        void orWith(const DynamicBitMask & other)
        {
            lo |= other.lo;
            if (other.hi.size() > hi.size())
                hi.resize(other.hi.size(), 0ULL);
            for (std::size_t i = 0; i < other.hi.size(); ++i)
                hi[i] |= other.hi[i];
        }

        bool intersects(const DynamicBitMask & other) const noexcept
        {
            if ((lo & other.lo) != 0ULL)
                return true;
            const std::size_t n = std::min(hi.size(), other.hi.size());
            for (std::size_t i = 0; i < n; ++i)
            {
                if ((hi[i] & other.hi[i]) != 0ULL)
                    return true;
            }
            return false;
        }

        void normalize() noexcept
        {
            while (!hi.empty() && hi.back() == 0ULL)
                hi.pop_back();
        }

        DynamicBitMaskView view() const noexcept
        {
            return DynamicBitMaskView{lo, hi};
        }

        static DynamicBitMask fromView(const DynamicBitMaskView & v)
        {
            DynamicBitMask out;
            out.lo = v.lo;
            if (!v.hi.empty())
            {
                out.hi.assign(v.hi.begin(), v.hi.end());
                out.normalize();
            }
            return out;
        }

        static bool equalMasks(std::uint64_t aLo, std::span<const std::uint64_t> aHi,
                               std::uint64_t bLo, std::span<const std::uint64_t> bHi) noexcept
        {
            if (aLo != bLo)
                return false;
            const std::size_t n = std::min(aHi.size(), bHi.size());
            for (std::size_t i = 0; i < n; ++i)
            {
                if (aHi[i] != bHi[i])
                    return false;
            }
            for (std::size_t i = n; i < aHi.size(); ++i)
            {
                if (aHi[i] != 0ULL)
                    return false;
            }
            for (std::size_t i = n; i < bHi.size(); ++i)
            {
                if (bHi[i] != 0ULL)
                    return false;
            }
            return true;
        }

        static std::size_t hashMask(std::uint64_t mLo, std::span<const std::uint64_t> mHi) noexcept
        {
            std::size_t h = static_cast<std::size_t>(mLo);
            std::size_t top = mHi.size();
            while (top > 0 && mHi[top - 1] == 0ULL)
                --top;
            for (std::size_t i = 0; i < top; ++i)
                h ^= static_cast<std::size_t>(mHi[i]) + BITMASK_HASH_MIX + (h << BITMASK_HASH_SHIFT) + (h >> 2);
            return h;
        }

        bool operator==(const DynamicBitMask & other) const noexcept
        {
            return equalMasks(lo, hi, other.lo, other.hi);
        }
    };

    class UnifiedProductionModel
    {
    public:
        struct PrecomputedForwardGrid
        {
            int gridId{-1};
            TilePoint origin{INVALID_TILE};
            std::vector<std::int32_t> dist;
        };

        UnifiedProductionModel() = default;

        explicit UnifiedProductionModel(ProductionModelInput input);

        UnifiedProductionModel(ProductionModelInput input,
                               std::vector<PrecomputedForwardGrid> precomputedForward);

        UnifiedProductionModel cloneForNextWave(ProductionModelInput next) const;

        UnifiedProductionModel cloneForParallelWorker() const;

        bool valid() const;

        const ProductionModelInput & input() const { return m_input; }

        const std::vector<ProjectedProductionSpawn> & projectedEnemySpawns() const { return m_input.projectedEnemySpawns; }
        const std::vector<ProjectedProductionSpawn> & projectedOwnSpawns() const { return m_input.projectedOwnSpawns; }
        void setProjectedOwnSpawns(std::vector<ProjectedProductionSpawn> spawns) { m_input.projectedOwnSpawns = std::move(spawns); }

        MilliFunds currentFunds() const { return m_input.currentFunds; }
        MilliFunds nextTurnIncome() const { return m_input.nextTurnIncome; }
        std::int32_t totalFrontDirectSlots() const { return m_totalFrontDirectSlots; }
        std::int32_t navalFrontDirectSlots() const { return m_navalFrontDirectSlots; }

        static std::int32_t computeGridCorridorMinCut(const MobilityCostGrid & grid,
                                                      std::span<const TilePoint> sources,
                                                      std::span<const TilePoint> sinks);

        std::optional<EnemySiteCounterThreat> bestEnemyCounterFromSite(TilePoint enemySite, int friendlyKi) const;

        MilliFunds enemySiteBlockDenial(TilePoint enemySite) const;

        // Exact strategic loss if an enemy captures our own Com Tower, Power Plant, Factory, Airport, or Port.
        MilliFunds ownStrategicCaptureLoss(TilePoint ownTile, std::int32_t captureTurn, std::int32_t horizon) const;
        MilliFunds ownStrategicCaptureLoss(TilePoint ownTile, std::int32_t horizon) const;

        // Exact multi-wave marginal production loss from losing an owned Factory, Airport, or Port at captureTurn.
        MilliFunds ownSiteProductionLoss(TilePoint ownTile, std::int32_t captureTurn, std::int32_t horizon) const;

        // Exact strategic denial credit when interrupting an enemy capper on a Com Tower, Power Plant, or production site.
        MilliFunds enemyCaptureInterruptStrategicValue(TilePoint tile, std::int32_t baseTurn,
                                                       std::int32_t delayTurns, std::int32_t horizon) const;
        MilliFunds enemyCaptureInterruptStrategicValue(TilePoint tile, std::int32_t delayTurns,
                                                       std::int32_t horizon) const;

        ProductionPlan planBuilds(std::span<const TilePoint> openFriendlySites,
                                  MilliFunds spendableFunds,
                                  std::span<const std::int32_t> claimedTurnOverride = {}) const;

        // Start the mirrored second wave with exactly the claims and surviving roster of the first.
        void carryPurchasesForward(ProductionModelInput & next, const ProductionPlan & plan) const;

        MilliFunds marginalOpenSitesValue(std::span<const TilePoint> openFriendlySites,
                                          MilliFunds spendableFunds,
                                          std::span<const std::int32_t> claimedTurnOverride = {}) const;

        // Exact horizon utility of placing a free unit of templateIndex at siteTile (evaluated at its true replacementCost).
        MilliFunds zeroCostSpawnHorizonValue(TilePoint siteTile, int templateIndex) const;

        // Exact marginal production surplus from capturing a neutral or enemy Factory, Airport, or Port.
        MilliFunds siteCaptureProductionSurplus(TilePoint siteTile, std::int32_t captureTurn,
                                                std::int32_t horizon) const;

        // Exact combat-bonus capture value for Com Towers and any modded attack/defense buff buildings.
        MilliFunds combatBonusCaptureValue(TilePoint tile, std::int32_t ownTurn, std::int32_t horizon,
                                           bool forEnemy = false, bool includeOneShotAndHq = true) const;

        // Lists all unowned strategic bonus sites (HQ, Factories, Airports, Ports, Com Towers) for capture valuation.
        std::vector<std::pair<TilePoint, OwnerSign>> strategicCaptureTiles() const;

        static double combatDefenseFactor(double defNoTerrainPct, std::int32_t defStars, double defenderHp,
                                          bool bypassesTerrain, bool useAw4 = false,
                                          double defensePerStarPct = UNIFIED_PROD_DEFENSE_PER_STAR_PCT,
                                          bool hpDefenseReduction = true);

        static double defenderTerrainFactor(const ProductionEnemyUnit & enemy, double defenderHp,
                                            bool useAw4 = false,
                                            double defensePerStarPct = UNIFIED_PROD_DEFENSE_PER_STAR_PCT,
                                            bool hpDefenseReduction = true);

        static double firstStrikeNetTrade(const ProductionUnitTemplate & unit, const ProductionEnemyUnit & enemy,
                                          double baseDmg, double returnDmg, std::int32_t fireDist = 1,
                                          bool useAw4 = false,
                                          double defensePerStarPct = UNIFIED_PROD_DEFENSE_PER_STAR_PCT,
                                          bool hpDefenseReduction = true);

        static double enemyFirstStrikeNetThreat(const ProductionUnitTemplate & unit, const ProductionEnemyUnit & enemy,
                                                double enemyStrikeDmg, double ourCounterDmg,
                                                std::int32_t fireDist = 1,
                                                bool useAw4 = false,
                                                double defensePerStarPct = UNIFIED_PROD_DEFENSE_PER_STAR_PCT,
                                                bool hpDefenseReduction = true);

    private:
        struct ScreenInventory
        {
            // Vehicles already contribute a physical body through directVehicles.
            std::int32_t additionalBodies{0};
            std::int32_t assignedVehicles{0};
        };

        enum class ProductionRole { None, Capture, Combat, Screen, Transport, Resupply };

        struct ClaimedEnemyCoverage
        {
            std::size_t enemyIdx{0};
            double frac{0.0};
            std::int32_t stopTurn{UNIFIED_PROD_UNREACHABLE_TURNS};
        };

        static constexpr std::size_t UNIFIED_PROD_INLINE_CLAIMED_CAP = 6;

        struct SmallClaimedCoverage
        {
            std::array<ClaimedEnemyCoverage, UNIFIED_PROD_INLINE_CLAIMED_CAP> inlineItems{};
            std::uint8_t inlineCount{0};
            std::vector<ClaimedEnemyCoverage> overflow;

            void clear() noexcept
            {
                inlineCount = 0;
                overflow.clear();
            }
            void push_back(const ClaimedEnemyCoverage & item)
            {
                if (overflow.empty() && inlineCount < UNIFIED_PROD_INLINE_CLAIMED_CAP)
                {
                    inlineItems[inlineCount++] = item;
                    return;
                }
                if (overflow.empty())
                {
                    overflow.reserve(UNIFIED_PROD_INLINE_CLAIMED_CAP + 2);
                    overflow.insert(overflow.end(), inlineItems.begin(), inlineItems.begin() + inlineCount);
                }
                overflow.push_back(item);
            }
            std::span<const ClaimedEnemyCoverage> span() const noexcept
            {
                return overflow.empty()
                    ? std::span<const ClaimedEnemyCoverage>(inlineItems.data(), inlineCount)
                    : std::span<const ClaimedEnemyCoverage>(overflow);
            }
        };

        struct CandidateScore
        {
            int templateIndex{-1};
            ProductionRole role{ProductionRole::None};
            MilliFunds survivingCapital{0};
            MilliFunds cost{0};
            MilliFunds utility{0};
            MilliFunds capperGain{0};
            MilliFunds combatGain{0};
            MilliFunds screenGain{0};
            MilliFunds transportGain{0};
            MilliFunds resupplyGain{0};
            std::int32_t arrivalTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
            bool usedCombatTransport{false};
            bool usedBoughtCombatTransport{false};
            int usedLiveCapperTrSlot{-1};
            bool usedBoughtCapperTransport{false};
            bool usedResidualScreen{false};
            DynamicBitMask rescuedFuelMask;
            DynamicBitMask absorbedE0StrikerMask;
            SmallClaimedCoverage claimedCoverage;
            std::span<const ClaimedEnemyCoverage> effectiveClaimedCoverage() const noexcept
            {
                return claimedCoverage.span();
            }
        };

        struct CombatEvalResult
        {
            MilliFunds gain{0};
            std::int32_t firstFireTurn{UNIFIED_PROD_UNREACHABLE_TURNS};
            bool usedCombatTransport{false};
            bool usedBoughtCombatTransport{false};
            SmallClaimedCoverage claimedCoverage;
        };

        static bool tileEnterable(const MobilityCostGrid & grid, TilePoint t);

        std::vector<std::int32_t> buildReverseDistances(int gridId, std::span<const TilePoint> targets,
                                                        std::int32_t minRange, std::int32_t maxRange) const;

        std::vector<std::int32_t> buildReverseTurnSteppedTurns(int gridId, std::span<const TilePoint> targets,
                                                               std::int32_t minRange, std::int32_t maxRange,
                                                               std::int32_t movementPoints) const;

        std::vector<std::int32_t> buildForwardDistances(int gridId, TilePoint origin) const;

        void precompute(std::vector<PrecomputedForwardGrid> precomputedForward = {});

        void recomputeDynamicTables();

        const std::vector<std::int32_t> * getSiteForward(int gridId, int siteIdx) const;

        const std::vector<std::int32_t> * getTurnSteppedTurns(int gridId, TilePoint origin, std::int32_t movementPoints) const;

        const std::vector<std::int32_t> * getTileForward(int gridId, TilePoint origin) const;

        std::int32_t exactMoveTurns(int gridId, TilePoint origin, std::size_t destCell, std::int32_t movementPoints,
                                    const std::vector<std::int32_t> * linearFwd = nullptr) const;

        std::int32_t exactMoveTurnsToRing(int gridId, TilePoint origin, TilePoint target,
                                          std::int32_t minRange, std::int32_t maxRange, std::int32_t movementPoints,
                                          const ProductionUnitTemplate * optSpatialTmpl = nullptr,
                                          const std::vector<std::int32_t> * linearFwd = nullptr) const;

        void ensureSiteTmplPrecomputed(int siteIdx, int tmplIdx) const;
        void ensureDynSiteTmplCombat(int siteIdx, int tmplIdx) const;

        std::pair<std::int32_t, TilePoint> tileToEnemyMoveAndSquare(
            TilePoint origin,
            const ProductionUnitTemplate & tmpl,
            std::size_t enemyIdx,
            const std::vector<std::int32_t> * preloadedFwd = nullptr) const;

        int findSiteIndex(TilePoint tile, OwnerSign owner) const;

        MilliFunds templateCostFor(int siteIdx, int tmplIdx, std::int32_t spawnTurn) const;

        std::int32_t templateMovePointsFor(int tmplIdx, std::int32_t spawnTurn) const;

        std::int32_t siteDefenseStarsFor(int siteIdx, int tmplIdx) const;

        std::pair<std::int32_t, std::int32_t> templateRangeAt(const ProductionUnitTemplate & tmpl,
                                                               TilePoint sq) const;

        double modelDefenderFactor(const ProductionEnemyUnit & enemy, double defenderHp) const;

        double modelUnitDefenseFactor(const ProductionUnitTemplate & tmpl, std::int32_t defStars,
                                      double defenderHp) const;

        double modelFirstStrikeNetTrade(const ProductionUnitTemplate & unit, const ProductionEnemyUnit & enemy,
                                        double baseDmg, double returnDmg, std::int32_t attackDist = 1) const;

        double modelEnemyFirstStrikeNetThreat(const ProductionUnitTemplate & unit, const ProductionEnemyUnit & enemy,
                                              double enemyStrikeDmg, double ourCounterDmg,
                                              std::int32_t attackDist = 1) const;

        bool siteBuildsOnlyAir(int siteIdx) const;

        std::int32_t siteMinArrival(int siteIdx) const;

        std::int32_t siteMinCaptureArrival(int siteIdx) const;

        std::vector<std::int32_t> buildClaimedTurns(std::span<const std::int32_t> overrideTurns) const;

        std::vector<double> buildInitialCoverage() const;

        std::int32_t travelTurnsSiteToProp(int siteIdx, int propIdx, const ProductionUnitTemplate & tmpl) const;

        std::int32_t travelTurnsPropToProp(int pA, int pB, const ProductionUnitTemplate & tmpl) const;

        MilliFunds propertyStreamValue(const ProductionCapturableProperty & prop, std::int32_t ownTurn) const;

        std::int32_t effectiveDirectVehicles() const;

        ScreenInventory initialScreens() const;

        std::int32_t effectiveScreenBodies() const;

        std::int32_t enemyAttackTurnsToTile(std::size_t ei, TilePoint target) const;

        TilePoint bestFiringSquareToEnemy(int siteIdx, bool fromSite, TilePoint fromTile,
                                          const ProductionUnitTemplate & tmpl, std::size_t enemyIdx) const;

        std::int32_t siteToSiteAttackTurns(int fromSiteIdx, int toSiteIdx,
                                            const ProductionUnitTemplate & unitTmpl) const;

        std::int32_t effectiveEnemyDirectCount() const;

        std::int32_t moveTurnsSiteToEnemy(int siteIdx, const ProductionUnitTemplate & tmpl,
                                          std::size_t enemyIdx) const;

        std::int32_t moveTurnsTileToEnemy(TilePoint origin, const ProductionUnitTemplate & tmpl,
                                          std::size_t enemyIdx) const;

        bool isPropGuardedUncovered(std::size_t pi, std::span<const double> coverage) const;

        bool isPropHqBlocked(std::size_t pi, std::span<const double> coverage) const;

        bool isSiteOverrunAt(int siteIdx, std::int32_t turn, std::span<const double> coverage,
                             MilliFunds frontBoughtCap = 0) const;

        MilliFunds evaluateGuardedIslandUnlockGain(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                                                   std::int32_t firstFireTurn,
                                                   std::span<const ClaimedEnemyCoverage> claimed,
                                                   std::span<const double> coverage,
                                                   std::span<const std::int32_t> baseClaims,
                                                   std::vector<std::int32_t> * commitClaimsOut) const;

        // Traces one newly built capper sequentially over remaining horizon and optionally updates claimedTurns.
        MilliFunds evaluateCapperGain(int siteIdx, int tmplIdx, std::int32_t spawnTurn, bool hasCombatPresence,
                                      std::int32_t friendlyCapperCount,
                                      std::vector<std::int32_t> & claims,
                                      bool hasDirectArmor = true,
                                      std::span<const double> coverage = {},
                                      std::int32_t boughtCapperTransportSlots = 0,
                                      const DynamicBitMask & usedLiveCapperTrSlotMask = {},
                                      int * usedLiveTrSlotOut = nullptr,
                                      bool * usedBoughtTrOut = nullptr,
                                      TilePoint * lastCapTileOut = nullptr,
                                      std::int32_t * lastCapDoneTurnOut = nullptr) const;

        // Exact first-strike body absorption when screening uncovered friendly direct or indirect combat units.
        MilliFunds evaluateScreenGainFrom(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                                          TilePoint originTile, std::int32_t startActiveTurn, bool isResidual,
                                          MilliFunds friendlyDirectCapital, std::int32_t friendlyDirectVehicles,
                                          std::int32_t friendlyIndirectCount,
                                          std::int32_t friendlyScreenBodies,
                                          std::span<const double> coverage = {}) const;

        MilliFunds evaluateScreenGain(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                                      MilliFunds friendlyDirectCapital, std::int32_t friendlyDirectVehicles,
                                      std::int32_t friendlyIndirectCount,
                                      std::int32_t friendlyScreenBodies,
                                      std::span<const double> coverage = {}) const;

        std::int32_t enemyCorridorWidth(std::size_t ei) const;

        bool enemyBlockedByScreenWall(std::size_t ei, std::int32_t availBodies,
                                      bool hasDirectParity, std::int32_t domainFrontSlots) const;

        // Exact Section 13 multi-modal ferry valuation for transports (island unlock, land acceleration, combat ferry).
        MilliFunds evaluateTransportGain(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                                         std::int32_t friendlyCapperCount,
                                         std::vector<std::int32_t> & claims,
                                         std::span<const double> coverage = {},
                                         std::int32_t combatTransportSlots = 0,
                                         SmallClaimedCoverage * claimedOut = nullptr,
                                         std::int32_t boughtTotalCapperTransportSlots = 0) const;

        // Exact Section 13 conserved rescue credit for fuel-endangered friendly units reachable before crashDay.
        MilliFunds evaluateResupplyGain(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                                        const DynamicBitMask & rescuedFuelMask,
                                        DynamicBitMask * newlyRescuedOut = nullptr) const;

        static double enemyRemainingShare(const ProductionEnemyUnit & enemy, double cov);

        MilliFunds scheduledIncomeForWave(std::int32_t wave, std::span<const std::int32_t> claims) const;

        bool templateAntiAirCapable(int tmplIdx) const;

        bool templateAntiSubCapable(int tmplIdx) const;

        struct NavalState
        {
            MilliFunds directCapital{0};
            std::int32_t directCount{0};
            std::int32_t indirectCount{0};
            MilliFunds antiSubCapital{0};
            MilliFunds stealthCapital{0};
            friend bool operator==(const NavalState &, const NavalState &) = default;
            auto operator<=>(const NavalState &) const = default;
        };

        NavalState initialNavalState() const
        {
            return NavalState{
                m_input.friendlyNavalDirectCapital,
                m_input.friendlyNavalDirectCount,
                m_input.friendlyNavalIndirectCount,
                m_input.friendlyAntiSubCapital,
                m_input.friendlyStealthCapital};
        }

        static DynamicBitMask makeCombatBoardMask(std::int32_t totalSlots, std::int32_t boughtSlots,
                                                  const DynamicBitMask & boughtSiteMask)
        {
            DynamicBitMask mask;
            if (totalSlots > boughtSlots)
                mask.lo |= std::uint64_t{1};
            if (boughtSlots > 0 && boughtSiteMask.any())
            {
                mask.lo |= (boughtSiteMask.lo << 1);
                std::uint64_t carry = boughtSiteMask.lo >> (DynamicBitMask::WORD_BITS - 1);
                if (carry != 0ULL || !boughtSiteMask.hi.empty())
                {
                    mask.hi.reserve(boughtSiteMask.hi.size() + 1);
                    for (const std::uint64_t w : boughtSiteMask.hi)
                    {
                        mask.hi.push_back((w << 1) | carry);
                        carry = w >> (DynamicBitMask::WORD_BITS - 1);
                    }
                    if (carry != 0ULL)
                        mask.hi.push_back(carry);
                    mask.normalize();
                }
            }
            return mask;
        }

        // Sequential horizon combat trace (exact mirror of evaluateCapperGain): pure conservation, zero weights.
        [[gnu::noinline]] bool evaluateCombatGainCached(
            int siteIdx, int tmplIdx, std::int32_t spawnTurn, std::span<const double> coverage,
            MilliFunds friendlyDirectCapital, std::int32_t friendlyDirectVehicles,
            std::int32_t friendlyCombatCount, std::int32_t friendlyScreenBodies,
            std::int32_t friendlyIndirectCount, MilliFunds friendlyAntiAirCapital,
            CombatEvalResult & out,
            std::span<const std::int32_t> threatStopTurns = {},
            const NavalState * navalState = nullptr,
            const DynamicBitMask & combatBoardMask = {},
            MilliFunds frontBoughtCap = 0) const;

        CombatEvalResult evaluateCombatGain(
            int siteIdx, int tmplIdx, std::int32_t spawnTurn, std::span<const double> coverage,
            MilliFunds friendlyDirectCapital, std::int32_t friendlyDirectVehicles,
            std::int32_t friendlyCombatCount, std::int32_t friendlyScreenBodies,
            std::int32_t friendlyIndirectCount, MilliFunds friendlyAntiAirCapital,
            std::span<const std::int32_t> threatStopTurns = {},
            const NavalState * navalState = nullptr,
            const DynamicBitMask & combatBoardMask = {},
            MilliFunds frontBoughtCap = 0) const;

        void applyClaimedCoverage(int tmplIdx, std::span<const ClaimedEnemyCoverage> claimed,
                                  std::vector<double> & coverage,
                                  std::vector<std::int32_t> & threatStopTurns) const;

        CandidateScore scoreSiteTemplate(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                                         std::span<const double> coverage,
                                         std::span<const std::int32_t> claimedTurns,
                                         MilliFunds friendlyDirectCapital,
                                         std::int32_t friendlyDirectVehicles,
                                         std::int32_t friendlyCombatCount,
                                         ScreenInventory screens,
                                         std::int32_t friendlyIndirectCount,
                                         std::int32_t friendlyCapperCount,
                                         std::vector<std::int32_t> * commitClaimsOut,
                                         MilliFunds friendlyAntiAirCapital = -1,
                                         std::span<const std::int32_t> threatStopTurns = {},
                                         const NavalState * navalState = nullptr,
                                         std::int32_t combatTransportSlots = 0,
                                         const DynamicBitMask & rescuedFuelMask = {},
                                         MilliFunds frontBoughtCap = 0,
                                         std::int32_t boughtCapperTransportSlots = 0,
                                         const DynamicBitMask & absorbedE0StrikerMask = {},
                                         std::int32_t boughtTotalCapperTransportSlots = 0,
                                         std::int32_t boughtCombatTransportSlots = 0,
                                         const DynamicBitMask & boughtCombatTrSiteMask = {},
                                         const DynamicBitMask & usedLiveCapperTrSlotMask = {}) const;

        std::vector<CandidateScore> paretoScoresForSite(int siteIdx, MilliFunds budget, std::int32_t spawnTurn,
                                                        std::span<const double> coverage,
                                                        const std::vector<std::int32_t> & claimedTurns,
                                                        MilliFunds friendlyDirectCapital,
                                                        std::int32_t friendlyDirectVehicles,
                                                        std::int32_t friendlyCombatCount,
                                                        ScreenInventory screens,
                                                        std::int32_t friendlyIndirectCount,
                                                        std::int32_t friendlyCapperCount,
                                                        MilliFunds friendlyAntiAirCapital,
                                                        std::span<const std::int32_t> threatStopTurns = {},
                                                        const NavalState * navalState = nullptr,
                                                        std::int32_t combatTransportSlots = 0,
                                                        const DynamicBitMask & rescuedFuelMask = {},
                                                        MilliFunds frontBoughtCap = 0,
                                                        std::int32_t boughtCapperTransportSlots = 0,
                                                        const DynamicBitMask & absorbedE0StrikerMask = {},
                                                        std::int32_t boughtTotalCapperTransportSlots = 0,
                                                        std::int32_t boughtCombatTransportSlots = 0,
                                                        const DynamicBitMask & boughtCombatTrSiteMask = {},
                                                        const DynamicBitMask & usedLiveCapperTrSlotMask = {}) const;

        std::vector<int> paretoTemplatesForSite(int siteIdx, MilliFunds budget, std::int32_t spawnTurn,
                                                std::span<const double> coverage,
                                                const std::vector<std::int32_t> & claimedTurns,
                                                MilliFunds friendlyDirectCapital,
                                                std::int32_t friendlyDirectVehicles,
                                                std::int32_t friendlyCombatCount,
                                                ScreenInventory screens,
                                                std::int32_t friendlyIndirectCount,
                                                std::int32_t friendlyCapperCount,
                                                MilliFunds friendlyAntiAirCapital,
                                                std::span<const std::int32_t> threatStopTurns = {},
                                                const NavalState * navalState = nullptr,
                                                std::int32_t combatTransportSlots = 0,
                                                const DynamicBitMask & rescuedFuelMask = {},
                                                MilliFunds frontBoughtCap = 0,
                                                std::int32_t boughtCapperTransportSlots = 0,
                                                const DynamicBitMask & absorbedE0StrikerMask = {},
                                                std::int32_t boughtTotalCapperTransportSlots = 0,
                                                std::int32_t boughtCombatTransportSlots = 0,
                                                const DynamicBitMask & boughtCombatTrSiteMask = {},
                                                const DynamicBitMask & usedLiveCapperTrSlotMask = {}) const;

        struct GreedyTurnOutcome
        {
            MilliFunds utility{0};
            MilliFunds remainingFunds{0};
            std::vector<double> coverage;
            std::vector<std::int32_t> claims;
            MilliFunds directCapital{0};
            std::int32_t directVehicles{0};
            std::int32_t combatCount{0};
            ScreenInventory screens;
            std::int32_t indirectCount{0};
            std::int32_t capperCount{0};
            MilliFunds antiAirCapital{0};
            std::vector<std::int32_t> threatStopTurns;
            NavalState naval;
            std::int32_t combatTransportSlots{0};
            DynamicBitMask rescuedFuelMask;
            std::vector<MilliFunds> frontBoughtCap;
            std::int32_t boughtCapperTransportSlots{0};
            DynamicBitMask absorbedE0StrikerMask;
            std::int32_t boughtTotalCapperTransportSlots{0};
            std::int32_t boughtCombatTransportSlots{0};
            DynamicBitMask boughtCombatTrSiteMask;
            DynamicBitMask usedLiveCapperTrSlotMask;
        };

        struct GreedyScalarSnapshot
        {
            MilliFunds directCapital{0};
            std::int32_t directVehicles{0};
            std::int32_t combatCount{0};
            ScreenInventory screens;
            std::int32_t indirectCount{0};
            std::int32_t capperCount{0};
            MilliFunds antiAirCapital{0};
            NavalState naval;
            std::int32_t combatTransportSlots{0};
            DynamicBitMask rescuedFuelMask;
            std::vector<MilliFunds> frontBoughtCap;
            std::int32_t boughtCapperTransportSlots{0};
            DynamicBitMask absorbedE0StrikerMask;
            std::int32_t boughtTotalCapperTransportSlots{0};
            std::int32_t boughtCombatTransportSlots{0};
            DynamicBitMask boughtCombatTrSiteMask;
            DynamicBitMask usedLiveCapperTrSlotMask;
        };

        static GreedyScalarSnapshot snapshotScalars(const GreedyTurnOutcome & s)
        {
            return GreedyScalarSnapshot{
                s.directCapital, s.directVehicles, s.combatCount, s.screens, s.indirectCount, s.capperCount,
                s.antiAirCapital, s.naval, s.combatTransportSlots, s.rescuedFuelMask, s.frontBoughtCap,
                s.boughtCapperTransportSlots, s.absorbedE0StrikerMask, s.boughtTotalCapperTransportSlots,
                s.boughtCombatTransportSlots, s.boughtCombatTrSiteMask, s.usedLiveCapperTrSlotMask};
        }

        void advancePurchase(GreedyTurnOutcome & state, const CandidateScore & sc, int siteIdx = -1) const;

        CandidateScore quotePurchase(int site, int ti, int wave, GreedyTurnOutcome & state, bool commit) const;

        CandidateScore quotePurchaseReadOnly(int site, int ti, int wave, const GreedyTurnOutcome & state) const;

        struct IncrementalDirtyFlags
        {
            DynamicBitMask covOrStopChangedMask;
            DynamicBitMask frontCapChangedMask;
            bool claimsChanged{false};
            bool directCapChanged{false};
            bool directVehChanged{false};
            bool directChokeChanged{false};
            bool hasDirectArmorChanged{false};
            bool combatPresenceChanged{false};
            bool screensChanged{false};
            bool indirectChanged{false};
            bool capperCountChanged{false};
            bool aaChanged{false};
            bool navalChanged{false};
            bool combatTransportSlotsChanged{false};
            bool rescuedFuelChanged{false};
            bool capperTransportSlotsChanged{false};
            bool liveCapperTrSlotsChanged{false};
            bool absorbedE0Changed{false};
        };

        struct CachedE0Outcome
        {
            double remHp{UNIFIED_PROD_FULL_HP};
            MilliFunds ourSpawnLoss{0};
            MilliFunds enemyCounterLoss{0};
            MilliFunds absorbedAltThreat{0};
            DynamicBitMask absorbedKillerMask;
            bool anyPadEvent{false};
            bool anyCapperReaches{false};
            bool unspentCapperFree{false};
            bool anyE1CapperReaches{false};
        };

        struct CachedTemplateScore
        {
            static constexpr std::uint8_t VALID_CAP = 1;
            static constexpr std::uint8_t VALID_CBT = 2;
            static constexpr std::uint8_t VALID_SCR = 4;
            static constexpr std::uint8_t VALID_TR = 8;
            static constexpr std::uint8_t VALID_E0 = 16;
            static constexpr std::uint8_t VALID_RESUP = 32;
            static constexpr std::uint8_t VALID_ALL =
                VALID_CAP | VALID_CBT | VALID_SCR | VALID_TR | VALID_E0 | VALID_RESUP;
            MilliFunds rawCapper{0};
            MilliFunds rawCombat{0};
            MilliFunds rawScreen{0};
            MilliFunds rawTransport{0};
            MilliFunds rawResupply{0};
            std::int32_t combatArrival{UNIFIED_PROD_UNREACHABLE_TURNS};
            bool combatUsedTransport{false};
            bool combatUsedBoughtTransport{false};
            int capperUsedLiveTrSlot{-1};
            bool capperUsedBoughtTransport{false};
            TilePoint capperLastTile{INVALID_TILE};
            std::int32_t capperLastDoneTurn{UNIFIED_PROD_UNREACHABLE_TURNS};
            MilliFunds rawResidualScreen{0};
            DynamicBitMask resupplyMask;
            SmallClaimedCoverage combatClaimed;
            SmallClaimedCoverage transportClaimed;
            CachedE0Outcome e0;
            CandidateScore finalized;
            std::uint8_t validMask{0};
        };

        MilliFunds auraCaptureSideValue(MilliFunds liveCap, const std::vector<MilliFunds> & futureByTurn,
                                        double bonusFrac, std::int32_t startTurn, std::int32_t horizon) const;

        void rebuildFerryPropStreamTable(std::int32_t ferryH) const;

        std::pair<std::int32_t, TilePoint> findBestEnemyApproachSquare(
            TilePoint origin, TilePoint enemyTile, const ProductionUnitTemplate & tmpl,
            const std::vector<std::int32_t> & fwd, const std::vector<std::int32_t> * tsPtr,
            bool originEnterable, std::int32_t minR, std::int32_t maxR,
            bool hasSpatialRange, std::int32_t scanMaxR) const;

        void populateScalarDirtyFlags(const GreedyScalarSnapshot & before, const GreedyTurnOutcome & after,
                                      IncrementalDirtyFlags & d) const;

        bool canStageCapperFerryBase(int siteIdx, int tmplIdx, const GreedyTurnOutcome & st,
                                     const CandidateScore & sc, std::int32_t additionalCappers) const;

        IncrementalDirtyFlags computeDirtyFlags(const GreedyScalarSnapshot & before,
                                                const GreedyTurnOutcome & after,
                                                const CandidateScore & sc) const;

        IncrementalDirtyFlags computeDirtyFlags(const GreedyTurnOutcome & before,
                                                const GreedyTurnOutcome & after,
                                                const CandidateScore & sc) const;

        IncrementalDirtyFlags computeStateDiff(const GreedyTurnOutcome & before,
                                               const GreedyTurnOutcome & after) const;

        std::uint8_t dirtyComponentMask(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                                        const IncrementalDirtyFlags & dirty,
                                        const DynamicBitMask & combatBoardMask = {}) const;

        CachedE0Outcome computeE0PadOutcome(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                                            std::span<const double> coverage,
                                            const DynamicBitMask & absorbedE0StrikerMask = {}) const;

        void finalizeCachedTemplateScore(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                                         CachedTemplateScore & slot) const;

        CandidateScore scoreSiteTemplateIncremental(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                                                    const GreedyTurnOutcome & state,
                                                    CachedTemplateScore & slot) const;

        [[gnu::noinline]] GreedyTurnOutcome evaluateSingleTurnGreedy(std::span<const int> siteIndices, MilliFunds budget,
                                                   std::int32_t spawnTurn, std::vector<double> coverage,
                                                   std::vector<std::int32_t> claimedTurns,
                                                   MilliFunds friendlyDirectCapital,
                                                   std::int32_t friendlyDirectVehicles,
                                                   std::int32_t friendlyCombatCount,
                                                   ScreenInventory screens,
                                                   std::int32_t friendlyIndirectCount,
                                                   std::int32_t friendlyCapperCount,
                                                   MilliFunds friendlyAntiAirCapital = -1,
                                                   bool trySeeds = true,
                                                   std::vector<std::int32_t> threatStopTurns = {},
                                                   std::optional<NavalState> navalState = std::nullopt,
                                                   bool projectActiveClaims = true,
                                                   std::int32_t combatTransportSlots = 0,
                                                   const DynamicBitMask & rescuedFuelMask = {},
                                                   std::int32_t boughtCombatTransportSlots = 0,
                                                   const DynamicBitMask & boughtCombatTrSiteMask = {},
                                                   const DynamicBitMask & usedLiveCapperTrSlotMask = {},
                                                   bool exactIfSmall = false,
                                                   std::int32_t boughtTotalCapperTransportSlots = 0) const;

        MilliFunds evaluateWaveCarryoverLp(std::span<const int> allOwnSites,
                                           const GreedyTurnOutcome & postWave,
                                           std::int32_t nextWave,
                                           bool projectActiveClaims = true) const;

        MilliFunds evaluateTomorrowBest(std::span<const int> allOwnSites, MilliFunds tomorrowFunds,
                                        const std::vector<double> & coverage,
                                        const std::vector<std::int32_t> & claimedTurns,
                                        MilliFunds friendlyDirectCapital,
                                        std::int32_t friendlyDirectVehicles,
                                        std::int32_t friendlyCombatCount,
                                        ScreenInventory screens,
                                        std::int32_t friendlyIndirectCount,
                                        std::int32_t friendlyCapperCount,
                                        MilliFunds friendlyAntiAirCapital = -1,
                                        std::int32_t startWave = 1,
                                        const std::vector<std::int32_t> & threatStopTurns = {},
                                        std::optional<NavalState> navalState = std::nullopt,
                                        bool projectActiveClaims = true,
                                        std::int32_t combatTransportSlots = 0,
                                        const DynamicBitMask & rescuedFuelMask = {},
                                        std::int32_t boughtCombatTransportSlots = 0,
                                        const DynamicBitMask & boughtCombatTrSiteMask = {},
                                        const DynamicBitMask & usedLiveCapperTrSlotMask = {},
                                        std::int32_t boughtTotalCapperTransportSlots = 0) const;

        GreedyTurnOutcome initialProductionState(MilliFunds funds, const std::vector<double> & coverage,
                                                const std::vector<std::int32_t> & claims) const;

        MilliFunds tomorrowAfter(std::span<const int> sites, const GreedyTurnOutcome & state,
                                 bool projectActiveClaims = true) const;

        ProductionBuildOrder purchaseOrder(int site, const CandidateScore & sc) const;

        // Bound search work by affordable portfolios, including the choice to defer each site.
        bool affordableSearchFits(std::span<const int> sites, MilliFunds funds) const;

        void searchExactToday(std::span<const int> sites, std::span<const int> futureSites,
                              MilliFunds funds, const std::vector<double> & coverage,
                              const std::vector<std::int32_t> & claims, ProductionPlan & best, bool exhaustive,
                              bool cacheSubsets = false) const;

        [[gnu::noinline]] void searchGreedyWithBigAlternatives(std::span<const int> sites, std::span<const int> futureSites,
                                             MilliFunds funds, const std::vector<double> & coverage,
                                             const std::vector<std::int32_t> & claims, ProductionPlan & best,
                                             bool projectActiveClaims = true) const;

        ProductionModelInput m_input;
        std::vector<MilliFunds> m_enemyPerTurnThreat;
        std::vector<std::vector<MilliFunds>> m_enemyThreatFromTurn;
        std::vector<std::vector<std::int32_t>> m_combatMoveTurns;
        std::vector<std::vector<std::int32_t>> m_enemyForwardCost;
        std::int32_t m_totalFrontDirectSlots{0};
        std::int32_t m_navalFrontDirectSlots{0};
        std::int32_t m_liveGroundEnemyCount{0};
        std::int32_t m_liveNavalEnemyCount{0};
        std::int32_t m_ferryHorizon{UNIFIED_PROD_DEFAULT_HORIZON};
        struct FastCache;
        mutable std::shared_ptr<FastCache> m_fast;
        // Shared mutex preserves copy/move semantics and enables concurrent shared-read cache hits across worker threads.
        mutable std::shared_ptr<std::shared_mutex> m_marginalCacheMutex{std::make_shared<std::shared_mutex>()};
    };

    std::vector<std::int32_t> buildTurnSteppedTurns(const MobilityCostGrid & grid, TilePoint origin, std::int32_t mp);
    std::vector<std::int32_t> buildReverseTurnSteppedTurns(const MobilityCostGrid & grid,
                                                           std::span<const TilePoint> targets,
                                                           std::int32_t minRange, std::int32_t maxRange,
                                                           std::int32_t mp);
}
