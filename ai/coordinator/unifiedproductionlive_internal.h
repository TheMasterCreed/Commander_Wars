#pragma once

#include "ai/coordinator/battlefieldknowledge.h"
#include "ai/coordinator/bundlebuilder.h"
#include "ai/coordinator/combatforecast.h"
#include "ai/coordinator/coordinatorcommon.h"
#include "ai/coordinator/damageoracle.h"
#include "ai/coordinator/mobilityfieldcache.h"
#include "ai/coordinator/propertyeconomics.h"
#include "ai/coordinator/propertystockfield.h"
#include "ai/coordinator/unifiedproduction.h"
#include "ai/coordinator/unifiedspecialactions.h"
#include "ai/coreai.h"
#include <QPoint>
#include <QString>
#include <QStringList>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <tuple>
#include <unordered_map>
#include <vector>

class Building;
class CO;
class GameMap;
class GameRules;
class Player;
class Terrain;
class Unit;

namespace Coordinator::ProdLiveInternal
{
    enum class TeamSide : std::uint8_t
    {
        Ours = 0,
        Enemy = 1
    };

    inline constexpr std::size_t LIVE_FWD_CACHE_INITIAL_BUCKETS = 128;
    inline constexpr std::int32_t LIVE_E0_DIAL_MAX_MP = 32;
    inline constexpr std::int32_t COUNTER_RANGE_PROBE_DIST = 2;
    inline constexpr std::int32_t WAVE0_PROJECTED_SPAWN_MOVE_TURN = 2;
    inline constexpr std::int32_t MAX_CO_ZONE_STATES = 4;
    inline constexpr std::int32_t UNIT_COST_MOD_SHIFT = 2;
    inline constexpr double MIN_THREAT_HP_NORM = 1e-9;

    inline constexpr const char * VICTORYRULE_TURNLIMIT_MAX = "VICTORYRULE_TURNLIMIT";
    inline constexpr const char * VICTORYRULE_TURNLIMIT_CAPTURE_RACE = "VICTORYRULE_TURNLIMIT_CAPTURE_RACE";
    inline constexpr const char * VICTORYRULE_TURNLIMIT_SCORE_RACE = "VICTORYRULE_TURNLIMIT_SCORE_RACE";
    inline constexpr const char * VICTORYRULE_NOHQ = "VICTORYRULE_NOHQ";
    inline constexpr const char * VICTORYRULE_FIRSTHQ = "VICTORYRULE_FIRSTHQ";
    inline constexpr const char * VICTORYRULE_1NOHQ_TOWN_REPLACE = "VICTORYRULE_1NOHQ_TOWN_REPLACE";
    inline constexpr const char * VICTORYRULE_BUILDINGLIMIT = "VICTORYRULE_BUILDINGLIMIT";
    inline constexpr const char * VICTORYRULE_COUNITLOST = "VICTORYRULE_COUNITLOST";
    inline constexpr const char * VICTORYRULE_ELIMINATION = "VICTORYRULE_ELIMINATION";
    inline constexpr const char * VICTORYRULE_NOUNITS = "VICTORYRULE_NOUNITS";
    inline constexpr const char * VICTORYRULE_UNITSDOMINATION = "VICTORYRULE_UNITSDOMINATION";

    struct LiveFwdKey
    {
        int canonGridId{0};
        std::int32_t x{0};
        std::int32_t y{0};
        friend bool operator==(const LiveFwdKey &, const LiveFwdKey &) = default;
    };

    struct LiveFwdKeyHash
    {
        std::size_t operator()(const LiveFwdKey & k) const noexcept;
    };

    struct LiveTurnSteppedKey
    {
        int canonGridId{0};
        std::int32_t x{0};
        std::int32_t y{0};
        std::int32_t mp{0};
        friend bool operator==(const LiveTurnSteppedKey &, const LiveTurnSteppedKey &) = default;
    };

    struct LiveTurnSteppedKeyHash
    {
        std::size_t operator()(const LiveTurnSteppedKey & k) const noexcept;
    };

    struct ResupplyCapability
    {
        bool areaRation{false};
        bool ammo2Supply{false};
        bool singleRepair{false};
        bool any() const noexcept { return areaRation || ammo2Supply || singleRepair; }
    };

    struct UnitActionFlags
    {
        bool isStealthCapable{false};
        ResupplyCapability resupply;
    };

    struct TransportTerrainMasks
    {
        bool anyLoadRestricted{false};
        bool anyUnloadRestricted{false};
        std::vector<std::uint8_t> loadOkByTid;
        std::vector<std::uint8_t> unloadOkByTid;
    };

    struct LiveCapperAnchor
    {
        TilePoint tile{INVALID_TILE};
        std::int32_t delayTurns{0};
        std::int32_t movePts{1};
        int canonGridId{-1};
        std::int32_t capTurns{2};
    };

    struct ActiveLiveCapper
    {
        TilePoint curTile{INVALID_TILE};
        std::int32_t curTurn{0};
        std::int32_t move{1};
        std::int32_t capTurns{2};
        int canonGridId{-1};
        const std::vector<std::int32_t> * fwd{nullptr};
        bool busyInitial{false};
        int passengerIdx{-1};
    };

    struct SideUnitRoster
    {
        Player & viewer;
        ProductionModelInput & input;
        std::vector<int> canonToLocal;
        std::vector<int> localToCanon;
        std::map<QString, int> templateById;
        std::vector<Unit *> templateProbes;
        std::vector<Unit *> ownLiveUnits;
        std::vector<int> ownLiveUnitKis;
        std::vector<Unit *> friendlyCombatLiveUnits;
        std::vector<Unit *> hostileLiveUnits;
        std::vector<int> hostileLiveUnitKis;
        std::vector<int> siteEnemyOwnerId;
        std::vector<TilePoint> ownSiteTiles;
        std::vector<TilePoint> openWave0Tiles;
        std::vector<TilePoint> homeTargets;
        MilliFunds repairWave0{0};
        MilliFunds repairWave1{0};
        MilliFunds repairWave2{0};
        double totalMobileCapperHp{0.0};
        std::int32_t extraGroundScreenBodies{0};
        std::vector<std::size_t> deferredCapperCovOrder;
        std::vector<int> capperAnchorKis;
        std::vector<ActiveLiveCapper> liveCappers;
        std::vector<int> liveCapperKis;
        std::vector<int> kiToPassengerIdx;
    };

    struct LiveBoardFactCache
    {
        GameMap & map;
        Player & mainPlayer;
        const BattlefieldKnowledge & knowledge;
        MobilityFieldCache & mobilityFields;
        DamageOracle & oracle;
        std::span<const PropertyFacts> properties;
        qint32 width{0};
        qint32 height{0};
        std::size_t liveMapCells{0};
        std::int32_t defaultCapPoints{UNIFIED_PROD_DEFAULT_CAP_POINTS};
        bool useAdvanceWars4{false};
        double terrainDefensePerStarPct{UNIFIED_PROD_DEFENSE_PER_STAR_PCT};
        bool hpDefenseReduction{false};
        bool rivalEconomyHidden{false};
        bool hasHqVictoryRule{true};
        GameRules * pRules{nullptr};

        std::vector<MilliFunds> ownerIncomeCache;
        std::vector<MilliFunds> ownerFundsCache;
        std::vector<qint32> ownerUnitCountCache;
        std::vector<std::uint8_t> ownerBuildListLoaded;
        std::vector<QStringList> ownerBuildListCache;
        std::vector<std::uint8_t> ownerHasPowerCache;

        std::vector<std::int32_t> unitCostCache;
        std::vector<MilliFunds> liveUnitCostByKi;
        std::vector<double> liveUnitDefNoTerrainByKi;
        std::vector<qint32> liveUnitDefStarsByKi;
        std::vector<double> liveUnitRepairStepsByKi;
        std::vector<std::int32_t> propTileToIdx;
        std::vector<Building *> allBuildings;
        std::vector<TilePoint> allBuildingTiles;
        std::vector<TilePoint> unfiredSiloTiles;
        SiloRuleParameters siloRules;
        std::vector<std::vector<const PropertyFacts *>> prodSitesByOwner;

        std::vector<Terrain *> uniqueTerrainSamples;
        std::vector<std::size_t> cellTerrainIdx;
        bool uniqueTerrainsReady{false};

        std::unordered_map<const Building *, qint32> buildingRepairBaseCache;
        std::map<std::tuple<int, QString, bool>, std::optional<qint32>> dailyFuelCache;
        std::map<std::tuple<int, std::uint8_t, QString>, bool> counterOnRangeCache;
        std::map<std::pair<int, QString>, UnitActionFlags> actionFlagsCache;
        std::map<std::tuple<int, QString, int, QString>, bool> stealthCanHitCache;
        std::map<std::pair<int, QString>, std::unique_ptr<Unit>> detachedProbePool;
        std::map<std::tuple<int, QString, qint32, qint32, bool>, MilliFunds> playerCostCache;
        std::map<std::tuple<int, std::uint8_t, bool, QString, int, std::uint8_t, QString, bool>, double> offenseScaleCache;
        std::map<QString, TransportTerrainMasks> transportTerrainCache;

        std::unordered_map<const MobilityCostGrid *, int> gridPtrToCanon;
        std::vector<const MobilityCostGrid *> canonGrids;
        std::map<std::pair<int, QString>, int> playerUnitToCanon;
        std::unordered_map<LiveFwdKey, std::vector<std::int32_t>, LiveFwdKeyHash> liveFwdCache;
        std::unordered_map<const std::vector<std::int32_t> *, int> liveFwdPtrToCanon;
        std::unordered_map<LiveTurnSteppedKey, std::vector<std::int32_t>, LiveTurnSteppedKeyHash> liveTurnSteppedCache;

        LiveBoardFactCache(
            GameMap & inMap, Player & inPlayer, const BattlefieldKnowledge & inKnowledge,
            MobilityFieldCache & inMobility, DamageOracle & inOracle,
            std::span<const PropertyFacts> inProps, const PropertyStockField & stockField);

        std::size_t maskIdxOf(TilePoint t) const noexcept;
        void ensureUniqueTerrains();
        Unit & getDetachedProbe(Player & ownerPlayer, const QString & unitId);
        MilliFunds ownerIncome(Player & p);
        MilliFunds ownerFunds(Player & p);
        qint32 ownerUnitCount(Player & p);
        const QStringList & ownerBuildList(Player & p);
        bool playerHasActivePower(Player & p);
        qint32 queryBuildingRepairBaseSteps(Building & building);
        std::optional<qint32> queryUnitDailyFuel(Player & ownerPlayer, const QString & unitId, bool isStealthed);
        bool queryCanCounterOnRangeAttacks(Player & ownerPlayer, Unit & probe);
        UnitActionFlags queryActionFlags(Player & ownerPlayer, const QString & unitId, Unit * optLiveUnit = nullptr);
        bool queryStealthCanHit(Player & atkOwner, const QString & atkUnitId, Player & defOwner, const QString & defUnitId);
        MilliFunds queryPlayerUnitCost(Player & ownerPlayer, const QString & unitId, QPoint pos, Unit & fallbackProbe, bool isUnpowered = false);
        const TransportTerrainMasks * queryTransportTerrainMasks(Unit & transProbe, const QString & unitId);
        double queryAttackOffenseScale(
            Player & atkOwner, Unit & attacker, QPoint atkPos,
            Player * pDefOwner, Unit * pDefender, QPoint defPos,
            bool isDefender, bool atkIsDetached, bool defIsDetached);
        double effectiveUnitDefenseBonusNoTerrain(Unit & defender, QPoint defPos, double terrainDefPerStarPct, bool hpDefRed);
        MilliFunds computeRepairStepFromHp(Building & bldg, Unit & unit, TilePoint tile, qint32 hpRounded,
                                           MilliFunds availFunds, qint32 baseRepairSteps, qint32 & healedStepsOut);
        MilliFunds computeBuildingIncomeForOwner(Building & bldg, Player & newOwner);

        int getCanonGridId(const MobilityCostGrid & grid);
        int ensurePlayerUnitCanonGrid(Player & ownerPlayer, const QString & unitId);
        int ensureInputGrid(Player & ownerPlayer, const QString & unitId, ProductionModelInput & targetInp,
                            std::vector<int> & canonToLocal, std::vector<int> & localToCanon);
        const std::vector<std::int32_t> & getLiveFwd(int canonId, TilePoint origin);
        const std::vector<std::int32_t> & getLiveTurnStepped(int canonId, TilePoint origin, std::int32_t mp);
        std::vector<UnifiedProductionModel::PrecomputedForwardGrid> collectPrecomputedForward(
            std::span<const int> canonToLocal, bool moveEntries);
        std::int32_t lookupGridCost(const std::vector<std::int32_t> & d, TilePoint t) const noexcept;
        std::int32_t liveMoveTurnsBetween(int canonId, TilePoint origin, std::int32_t mp, TilePoint target,
                                          const std::vector<std::int32_t> * linearFwd = nullptr);
        std::int32_t minTurnsToStrikeTile(const std::vector<std::int32_t> * fwdPtr, TilePoint origin,
                                          std::int32_t movePts, bool canMoveFire,
                                          std::int32_t minR, std::int32_t maxR, TilePoint target);
    };

    struct PositiveEnemyTrade
    {
        std::size_t ei{0};
        double trade{0.0};
        double liveCap{0.0};
        double atkScaled{0.0};
        double retDmg{0.0};
    };

    struct LiveFriendlyPlan
    {
        std::size_t orderIdx{0};
        std::size_t targetCount{0};
    };

    struct ScopedUnpoweredCos
    {
        CO * co0{nullptr};
        CO * co1{nullptr};
        GameEnums::PowerMode prev0{GameEnums::PowerMode_Off};
        GameEnums::PowerMode prev1{GameEnums::PowerMode_Off};

        explicit ScopedUnpoweredCos(Player & player);
        ~ScopedUnpoweredCos();
        ScopedUnpoweredCos(const ScopedUnpoweredCos &) = delete;
        ScopedUnpoweredCos & operator=(const ScopedUnpoweredCos &) = delete;
    };

    bool canCounterAtDist(std::int32_t fireDist, std::int32_t defMinR,
                          std::int32_t defMaxR, bool defCanCounterRanged) noexcept;
    bool isUnitHpHiddenFor(Unit & unit, Player & viewer);
    bool isAllowedForPlayer(const QString & unitId, const QStringList & buildList);
    std::int32_t gridAdjacentOpenSlots(const MobilityCostGrid & grid, TilePoint tile);

    int ensureTemplateForSide(
        LiveBoardFactCache & ctx, SideUnitRoster & roster,
        const QString & unitId, TilePoint sampleTile);

    void populateTransportAndSpatialTemplates(
        LiveBoardFactCache & ctx, Player & ownerPlayer,
        std::vector<ProductionUnitTemplate> & templates,
        std::span<Unit * const> probes,
        const std::map<QString, int> & tmplById);

    void populateFuelEndangeredUnits(
        LiveBoardFactCache & ctx, Player & ownerPlayer,
        std::span<Unit * const> ownerUnits,
        std::int32_t horizon,
        std::vector<ProductionFuelEndangeredUnit> & outUnits);

    void projectVisibleTransportCargo(
        LiveBoardFactCache & ctx, Unit * pTrans, TilePoint transTile, std::int32_t transMovePoints,
        Player & viewer, const std::vector<TilePoint> & viewerTargets,
        ProductionModelInput & dstInput, std::vector<Unit *> & dstUnits,
        std::vector<int> & canonToLocal, std::vector<int> & localToCanon);

    void collectSitesForSide(
        LiveBoardFactCache & ctx, SideUnitRoster & roster,
        const ProductionModelInput * optMirrorOwnInput = nullptr);

    void collectHostileUnitsForSide(
        LiveBoardFactCache & ctx, SideUnitRoster & roster,
        std::span<const RememberedStealthEnemy> rememberedStealthEnemies = {});

    void collectOwnUnitsForSide(
        LiveBoardFactCache & ctx, SideUnitRoster & roster);

    void batchUnpoweredFutureTemplateCosts(
        LiveBoardFactCache & ctx, SideUnitRoster & roster);

    void adjustOperationalCostsForSide(
        LiveBoardFactCache & ctx, ProductionModelInput & dstInput,
        std::span<Unit * const> dstUnits, Player & viewer,
        std::span<Unit * const> viewerLiveUnits,
        std::span<Unit * const> templateProbes);

    void measureDomainCorridorWidths(
        const LiveBoardFactCache & ctx, ProductionModelInput & dstInp,
        const std::vector<int> * pSiteOwners,
        const std::vector<Unit *> * pEnemyUnits,
        std::size_t liveCnt);

    void applyLiveSideCoverage(
        LiveBoardFactCache & ctx, SideUnitRoster & roster,
        std::vector<LiveFriendlyPlan> & outOrder,
        std::vector<std::vector<PositiveEnemyTrade>> & outTrades,
        std::vector<std::size_t> & outDeferredCapperPlans);

    void applyLiveSideCoveragePlan(
        LiveBoardFactCache & ctx, ProductionModelInput & dstInput,
        Player & mainViewer, std::span<Unit * const> liveUnits,
        std::span<const int> liveKis, const LiveFriendlyPlan & fpPlan,
        const std::vector<PositiveEnemyTrade> & trades);

    void applyFfaRivalCoverage(
        LiveBoardFactCache & ctx, ProductionModelInput & dstInput,
        std::span<Unit * const> enemyUnits, std::size_t liveEnemyCount,
        std::span<const TilePoint> ownSiteTiles);

    void fillTemplateDamageMatrix(
        LiveBoardFactCache & ctx, ProductionModelInput & dstInput,
        Player & ownerPlayer, std::span<Unit * const> templateProbes,
        std::span<Unit * const> enemyUnits, QPoint samplePos);

    void collectVictoryAndPropertiesForSide(
        LiveBoardFactCache & ctx, SideUnitRoster & roster,
        std::span<const MilliFunds> ownFutureCombatCap,
        std::span<const MilliFunds> totalEnemyFutureCombatCap);

    std::vector<MilliFunds> projectSideCaptureIncomeCurve(
        LiveBoardFactCache & ctx, const SideUnitRoster & roster,
        MilliFunds baseIncome, std::int32_t horizon);

    std::vector<MilliFunds> buildProjectedCombatCapCurve(
        MilliFunds liveCap, MilliFunds curFunds, MilliFunds perTurnIncome,
        MilliFunds siteMaxCapSum, std::int32_t horizon,
        std::span<const MilliFunds> projectedWaveIncome = {});

    MilliFunds computeSiteMaxCapSum(
        const std::vector<UnifiedProductionSite> & sites,
        const std::vector<ProductionUnitTemplate> & tmpls,
        OwnerSign wantOwner, std::size_t & outCount);

    MilliFunds computeLiveSiloSwing(
        LiveBoardFactCache & ctx, bool forEnemyView,
        std::span<Unit * const> ownUnits, std::span<const int> ownKis,
        const ProductionModelInput & mainInput);

    void reserveEnemyConnectedGroundSites(
        LiveBoardFactCache & ctx, SideUnitRoster & roster);

    void computeEnemyPerTurnThreats(
        LiveBoardFactCache & ctx, SideUnitRoster & roster,
        std::span<Unit * const> liveEnemyUnits);

    void computeImmediateThreatMaskForSide(
        LiveBoardFactCache & ctx, ProductionModelInput & dstInput,
        Player & actingPlayer, std::span<Unit * const> hostileUnits,
        std::span<Unit * const> ownUnits, std::span<const int> ownKis,
        std::vector<std::uint8_t> & outThreatMask);

    std::int32_t claimLiveCappersSimultaneously(
        LiveBoardFactCache & ctx, std::int32_t horizon,
        const ProductionModelInput & modelInp,
        std::vector<ActiveLiveCapper> & cappers,
        std::vector<ProductionCapturableProperty> & props,
        const std::vector<std::uint8_t> * threatMask,
        const std::vector<std::int32_t> * propEnemyStrikeTurn,
        const std::vector<std::int32_t> * propEnemyCapperTurn,
        std::vector<std::uint8_t> * claimedAnyOut,
        std::span<const int> canonToLocal = {},
        bool allowSiteSurplusModel = true,
        bool forEnemy = false,
        MilliFunds selfIncome = -1,
        MilliFunds oppIncome = -1,
        std::optional<UnifiedProductionModel> * reusableStaticModelOut = nullptr);

    void runThreatAndTerritoryPassForSide(
        LiveBoardFactCache & ctx, SideUnitRoster & roster,
        std::span<const std::uint8_t> threatMask,
        std::size_t ownProdSiteCnt, std::size_t totalEnemyProdSiteCnt,
        const std::vector<MilliFunds> & ownFutureCombatCap,
        const std::vector<MilliFunds> & totalEnemyFutureCombatCap,
        MilliFunds liveSiloSwingOwn, MilliFunds liveSiloSwingEnemy,
        std::span<const LiveFriendlyPlan> friendlyOrder,
        std::span<const std::vector<PositiveEnemyTrade>> friendlyPositiveTrades,
        std::optional<UnifiedProductionModel> * reusableStaticModelOut = nullptr);

    std::vector<ProjectedProductionSpawn> buildProjectedSpawnsForOrders(
        LiveBoardFactCache & ctx, Player & ownerPlayer,
        const ProductionModelInput & ownerInput,
        const ProductionPlan & plan,
        std::span<Unit * const> templateProbes,
        std::span<Unit * const> hostileUnits,
        std::span<const int> hostileKis,
        bool scaleWithOffense);
}
