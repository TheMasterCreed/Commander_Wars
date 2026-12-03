#include "ai/coordinator/unifiedproductionlive.h"
#include "ai/coordinator/bundlebuilder.h"

#include "ai/coordinator/battlefieldknowledge.h"
#include "ai/coordinator/coordinatorcommon.h"
#include "ai/coordinator/damageoracle.h"
#include "ai/coordinator/mobilityfieldcache.h"
#include "ai/coordinator/propertyeconomics.h"
#include "ai/coordinator/propertystockfield.h"
#include "ai/coordinator/unifiedproduction.h"
#include "ai/coordinator/unifiedthreadpool.h"
#include "coreengine/interpreter.h"
#include "coreengine/jsthis.h"
#include "coreengine/settings.h"
#include "game/building.h"
#include "game/co.h"
#include "game/gamemap.h"
#include "game/gamerules.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"
#include "game/victoryrule.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace Coordinator
{
    namespace
    {
        struct LiveFwdKey
        {
            int canonGridId{0};
            std::int32_t x{0};
            std::int32_t y{0};
            friend bool operator==(const LiveFwdKey &, const LiveFwdKey &) = default;
        };

        struct LiveFwdKeyHash
        {
            std::size_t operator()(const LiveFwdKey & k) const noexcept
            {
                static constexpr std::size_t HASH_MIX = 0x9e3779b97f4a7c15ULL;
                static constexpr std::size_t HASH_SHIFT = 6;
                std::size_t h = static_cast<std::size_t>(k.canonGridId) * HASH_MIX;
                h ^= static_cast<std::size_t>(k.x) + HASH_MIX + (h << HASH_SHIFT) + (h >> 2);
                h ^= static_cast<std::size_t>(k.y) + HASH_MIX + (h << HASH_SHIFT) + (h >> 2);
                return h;
            }
        };

        struct EnemySpawnSigEntry
        {
            QString unitId;
            int gridId{-1};
            MilliFunds cost{0};
            std::int32_t move{0};
            std::int32_t minR{1};
            std::int32_t maxR{1};
            bool canMoveAndFire{true};
            friend bool operator==(const EnemySpawnSigEntry &, const EnemySpawnSigEntry &) = default;
            auto operator<=>(const EnemySpawnSigEntry &) const = default;
        };

        constexpr std::size_t LIVE_FWD_CACHE_INITIAL_BUCKETS = 128;
        constexpr std::int32_t LIVE_E0_DIAL_MAX_MP = 32;
        constexpr qint32 LIVE_OFF_MAP_PROBE_COORD = -10;

        // Matches Unit::canCounterAttack: melee distance 1 counters whenever defMinR<=1; ranged counters only if defCanCounterRanged.
        inline bool canCounterAtDist(std::int32_t fireDist, std::int32_t defMinR,
                                     std::int32_t defMaxR, bool defCanCounterRanged) noexcept
        {
            const std::int32_t effMin = std::max<std::int32_t>(1, defMinR);
            const std::int32_t effMax = std::max(effMin, defMaxR);
            if (fireDist < effMin || fireDist > effMax)
                return false;
            return fireDist == 1 || defCanCounterRanged;
        }

        bool unitCanHitStealthedTarget(Unit & attacker, Unit & defender)
        {
            const bool prevHidden = defender.getHidden();
            if (!prevHidden)
                defender.setHidden(true);
            const bool canHit = attacker.canAttackStealthedUnit(&defender);
            if (!prevHidden)
                defender.setHidden(false);
            return canHit;
        }

        struct ResupplyCapability
        {
            bool areaRation{false};
            bool ammo2Supply{false};
            bool singleRepair{false};
            bool any() const noexcept { return areaRation || ammo2Supply || singleRepair; }
        };

        ResupplyCapability classifyResupplyActions(const QStringList & actions)
        {
            ResupplyCapability cap;
            for (const QString & act : actions)
            {
                if (act == QStringLiteral("ACTION_SUPPORTALL_RATION") ||
                    act == QStringLiteral("ACTION_SUPPORTALL_RATION_MONEY"))
                {
                    cap.areaRation = true;
                }
                else if (act == QStringLiteral("ACTION_SUPPORTSINGLE_SUPPLY"))
                {
                    cap.ammo2Supply = true;
                }
                else if (act == QStringLiteral("ACTION_SUPPORTSINGLE_REPAIR") ||
                         act == QStringLiteral("ACTION_SUPPORTSINGLE_FREEREPAIR"))
                {
                    cap.singleRepair = true;
                }
            }
            return cap;
        }

        bool actionListHasResupply(const QStringList & actions)
        {
            return classifyResupplyActions(actions).any();
        }

        // Mirrors Building::getIncome() * coveredTiles for a prospective new owner without mutating board state.
        MilliFunds computeBuildingIncomeForOwner(GameMap & map, Building & bldg, Player & newOwner)
        {
            qint32 income = static_cast<qint32>(bldg.getBaseIncome());
            income = static_cast<qint32>(income * newOwner.getFundsModifier());
            qint32 modifier = 0;
            if (CO * pCo0 = newOwner.getCO(0); pCo0 != nullptr)
                modifier += pCo0->getBonusIncome(&bldg, income);
            if (CO * pCo1 = newOwner.getCO(1); pCo1 != nullptr)
                modifier += pCo1->getBonusIncome(&bldg, income);
            income += modifier;
            qint32 reduction = 0;
            for (qint32 i = 0; i < map.getPlayerCount(); ++i)
            {
                Player * pOther = map.getPlayer(i);
                if (pOther != nullptr && newOwner.isEnemy(pOther) && !pOther->getIsDefeated())
                    reduction += pOther->getIncomeReduction(&bldg, income);
            }
            income = std::max<qint32>(0, income - reduction);
            const qint32 tiles = std::max<qint32>(1, bldg.getBuildingWidth() * bldg.getBuildingHeigth());
            return toMilliFunds(income * tiles);
        }

        bool playerHasActivePower(Player & player)
        {
            const CO * pCo0 = player.getCO(0);
            const CO * pCo1 = player.getCO(1);
            return (pCo0 != nullptr && pCo0->getPowerMode() != GameEnums::PowerMode_Off) ||
                   (pCo1 != nullptr && pCo1->getPowerMode() != GameEnums::PowerMode_Off);
        }

        // Temporarily switches active CO powers off for read-only Wave-1+ (post-power) stat/price queries.
        struct ScopedUnpoweredCos
        {
            CO * co0{nullptr};
            CO * co1{nullptr};
            GameEnums::PowerMode prev0{GameEnums::PowerMode_Off};
            GameEnums::PowerMode prev1{GameEnums::PowerMode_Off};

            explicit ScopedUnpoweredCos(Player & player)
            {
                if (CO * c0 = player.getCO(0); c0 != nullptr && c0->getPowerMode() != GameEnums::PowerMode_Off)
                {
                    co0 = c0;
                    prev0 = c0->getPowerMode();
                    c0->setPowerMode(GameEnums::PowerMode_Off);
                }
                if (CO * c1 = player.getCO(1); c1 != nullptr && c1->getPowerMode() != GameEnums::PowerMode_Off)
                {
                    co1 = c1;
                    prev1 = c1->getPowerMode();
                    c1->setPowerMode(GameEnums::PowerMode_Off);
                }
            }

            ~ScopedUnpoweredCos()
            {
                if (co0 != nullptr)
                    co0->setPowerMode(prev0);
                if (co1 != nullptr)
                    co1->setPowerMode(prev1);
            }
        };

        bool isUnitHpHiddenFor(Unit & unit, Player & viewer)
        {
            if (!unit.getHpHidden(&viewer))
                return false;
            const QPoint pt(unit.Unit::getX(), unit.Unit::getY());
            if (CO * pCo0 = viewer.getCO(0); pCo0 != nullptr && pCo0->getPerfectHpView(&unit, pt))
                return false;
            if (CO * pCo1 = viewer.getCO(1); pCo1 != nullptr && pCo1->getPerfectHpView(&unit, pt))
                return false;
            return true;
        }

        // Probes Global[buildingId].startOfTurn once per building type to read its exact BUILDING.replenishUnit health argument (e.g. 0 on Depot, 2 on City).
        qint32 queryBuildingRepairBaseSteps(GameMap & map, Building & bldg, std::map<QString, qint32> & cache)
        {
            const QString bId = bldg.getBuildingID();
            if (const auto it = cache.find(bId); it != cache.end())
                return it->second;
            qint32 baseSteps = UNIFIED_PROD_REPAIR_STEPS;
            if (Interpreter * pInterp = Interpreter::getInstance(); pInterp != nullptr && !bId.isEmpty())
            {
                static const QString PROBE_CODE = QStringLiteral(
                    "(function(bId, mapObj) {"
                    "  var bObj = Global[bId];"
                    "  if (!bObj || typeof bObj.startOfTurn !== 'function' || typeof BUILDING === 'undefined' || typeof BUILDING.replenishUnit !== 'function') return -1;"
                    "  var orig = BUILDING.replenishUnit;"
                    "  var called = false;"
                    "  var captured = 2;"
                    "  BUILDING.replenishUnit = function(b, m, health) {"
                    "    called = true;"
                    "    captured = (typeof health === 'number') ? health : 2;"
                    "  };"
                    "  try {"
                    "    var stub = {"
                    "      getOwner: function() { return { getIsDefeated: function() { return false; } }; },"
                    "      getBuildingID: function() { return bId; },"
                    "      getTerrain: function() { return { getUnit: function() { return null; } }; },"
                    "      setFireCount: function() {},"
                    "      getFireCount: function() { return 0; },"
                    "      unloadSprites: function() {},"
                    "      getVariables: function() { return { createVariable: function() { return { readDataInt32: function() { return 0; }, readDataBool: function() { return false; }, writeDataInt32: function() {}, writeDataBool: function() {} }; } }; }"
                    "    };"
                    "    bObj.startOfTurn(stub, mapObj);"
                    "  } catch (e) {"
                    "    captured = -1;"
                    "  } finally {"
                    "    BUILDING.replenishUnit = orig;"
                    "  }"
                    "  return called ? captured : (captured < 0 ? -1 : 0);"
                    "})");
                const QJSValue fn = pInterp->evaluate(PROBE_CODE);
                if (fn.isCallable())
                {
                    const QJSValue res = fn.call(QJSValueList({QJSValue(bId), GameMap::getMapJsThis(&map)}));
                    if (res.isNumber())
                    {
                        const qint32 probed = res.toInt();
                        if (probed >= 0)
                            baseSteps = probed;
                    }
                }
            }
            cache.emplace(bId, baseSteps);
            return baseSteps;
        }

        double effectiveAttackOffenseScale(Unit & attacker, QPoint atkPos, Unit * pDefender, QPoint defPos,
                                           bool isDefender)
        {
            const qint32 bonus = attacker.getBonusOffensive(
                nullptr, atkPos, pDefender, defPos, isDefender, GameEnums::LuckDamageMode_Average);
            return std::max(0.0, (UNIFIED_PROD_PERCENT_SCALE + static_cast<double>(bonus)) / UNIFIED_PROD_PERCENT_SCALE);
        }

        double effectiveUnitDefenseBonusNoTerrain(Unit & defender, QPoint defPos, Unit * pAttacker, QPoint atkPos,
                                                  bool isAttacker, double terrainDefPerStarPct, bool hpDefRed)
        {
            double bonus = static_cast<double>(defender.getBonusDefensive(
                nullptr, defPos, pAttacker, atkPos, isAttacker, GameEnums::LuckDamageMode_Average));
            if (defender.useTerrainDefense() && defender.getTerrain() != nullptr)
            {
                const double hpMalus = hpDefRed
                    ? (static_cast<double>(defender.getHpRounded()) / UNIFIED_PROD_FULL_HP)
                    : 1.0;
                const double terrPts = static_cast<double>(defender.getTerrainDefense(defPos.x(), defPos.y())) *
                    terrainDefPerStarPct * hpMalus;
                bonus -= terrPts;
            }
            return bonus;
        }

        // Mirrors building.js:245-268 + unit.js:171-198 (building health, CO repair veto/bonus, rounded-HP steps, whole affordable steps).
        MilliFunds computeRepairStepFromHp(Building & bldg, Unit & unit, TilePoint tile, qint32 hpRounded,
                                           MilliFunds availFunds, qint32 baseRepairSteps, qint32 & healedStepsOut)
        {
            healedStepsOut = 0;
            if (baseRepairSteps == 0)
                return 0;
            const QPoint pt(tile.x, tile.y);
            if (!bldg.canRepair(&unit) || !unit.canBeRepaired(pt))
                return 0;
            const qint32 missingSteps = std::max<qint32>(0, UNIT_HP_STEPS - hpRounded);
            if (missingSteps <= 0)
                return 0;
            const qint32 repairAmount = std::max<qint32>(0, baseRepairSteps + unit.getRepairBonus(pt));
            const qint32 maxSteps = std::min(repairAmount, missingSteps);
            if (maxSteps <= 0)
                return 0;
            const qint32 rawCost = unit.getUnitCosts();
            const qreal mod = unit.getRepairCostModifier();
            for (qint32 steps = maxSteps; steps >= 1; --steps)
            {
                const MilliFunds stepCost = static_cast<MilliFunds>(std::llround(
                    (static_cast<double>(toMilliFunds(std::max<qint32>(0, rawCost))) *
                     static_cast<double>(steps) / UNIFIED_PROD_FULL_HP) *
                    static_cast<double>(mod)));
                if (stepCost <= availFunds)
                {
                    healedStepsOut = steps;
                    return std::max<MilliFunds>(0, stepCost);
                }
            }
            return 0;
        }
    } // namespace

    // Builds a live UnifiedProductionModel from the current board for any player count (2p, 3p, 4p, FFA, teams).
    UnifiedProductionModel buildLiveUnifiedProductionModel(
        GameMap & map, Player & player, const BattlefieldKnowledge & knowledge,
        MobilityFieldCache & mobilityFields, DamageOracle & oracle,
        std::span<const PropertyFacts> properties, const PropertyStockField & stockField,
        bool computeEnemyBlockDenial,
        std::span<const RememberedStealthEnemy> rememberedStealthEnemies)
    {
        const MobilityFieldCache::ScopedFreeze freezeMobility(mobilityFields, map);
        static constexpr double PROD_LIVE_NS_TO_MS = 1'000'000.0;
        const char * profilePath = std::getenv("COW_UNIFIED_PROFILE");
        const bool profileEnabled = profilePath != nullptr && profilePath[0] != '\0';
        using ProfClock = std::chrono::steady_clock;
        const auto profNow = [&]() -> ProfClock::time_point {
            return profileEnabled ? ProfClock::now() : ProfClock::time_point{};
        };
        const auto profElapsedMs = [&](ProfClock::time_point t0) -> double {
            if (!profileEnabled)
                return 0.0;
            return static_cast<double>(
                       std::chrono::duration_cast<std::chrono::nanoseconds>(ProfClock::now() - t0).count()) /
                PROD_LIVE_NS_TO_MS;
        };
        double plS1 = 0.0;
        double plS2 = 0.0;
        double plS3Prep = 0.0;
        double plS3Em0 = 0.0;
        double plS3Em1 = 0.0;
        double plS3Blk = 0.0;
        double plS45 = 0.0;
        double plS6 = 0.0;
        double plS7 = 0.0;
        double plS8 = 0.0;
        double plPre = 0.0;
        ProfClock::time_point profStepT = profNow();
        ProductionModelInput input;
        input.width = knowledge.width();
        input.height = knowledge.height();
        std::int32_t turnLimitMaxHorizon = UNIFIED_PROD_MAX_MAP_HORIZON;
        bool hasActiveTurnLimit = false;
        if (GameRules * pTlRules = map.getGameRules(); pTlRules != nullptr)
        {
            for (const QString & rId : {QStringLiteral("VICTORYRULE_TURNLIMIT"),
                                        QStringLiteral("VICTORYRULE_TURNLIMIT_CAPTURE_RACE"),
                                        QStringLiteral("VICTORYRULE_TURNLIMIT_SCORE_RACE")})
            {
                if (VictoryRule * pTl = pTlRules->getVictoryRule(rId))
                {
                    const qint32 lim = pTl->getRuleValue(0);
                    if (lim > 0)
                    {
                        hasActiveTurnLimit = true;
                        turnLimitMaxHorizon = std::min<std::int32_t>(
                            turnLimitMaxHorizon, std::max<std::int32_t>(1, lim - map.getCurrentDay() + 1));
                    }
                }
            }
        }
        if (stockField.horizonTurns() > 0)
            input.horizonTurns = std::min(stockField.horizonTurns(), turnLimitMaxHorizon);
        else if (hasActiveTurnLimit)
            input.horizonTurns = turnLimitMaxHorizon;
        else
            input.horizonTurns = UNIFIED_PROD_DEFAULT_HORIZON;
        input.capturePointsToCapture =
            stockField.capturePointsToCapture() > 0 ? stockField.capturePointsToCapture() : UNIFIED_PROD_DEFAULT_CAP_POINTS;
        if (GameRules * pDmgRules = map.getGameRules(); pDmgRules != nullptr)
        {
            input.useAdvanceWars4DamageFormula =
                (pDmgRules->getDamageFormula() == GameEnums::DamageFormula_AdvanceWars4);
            input.terrainDefensePerStarPct = static_cast<double>(pDmgRules->getTerrainDefense());
            input.hpDefenseReduction = pDmgRules->getHpDefenseReduction();
        }
        std::map<QString, qint32> buildingRepairBaseCache;
        input.currentFunds = toMilliFunds(std::max<qint32>(0, player.getFunds()));
        input.nextTurnIncome = toMilliFunds(std::max<qint32>(0, player.calcIncome()));

        // Match gamemenue.cpp:2246 fog visibility gate so rival wallet/income never leak under fog.
        const GameRules * pLiveRules = map.getGameRules();
        const bool rivalEconomyHidden = pLiveRules != nullptr &&
            pLiveRules->getFogMode() != GameEnums::Fog_Off &&
            pLiveRules->getFogMode() != GameEnums::Fog_OfMist;
        std::map<std::int32_t, MilliFunds> visibleEnemyIncomeByOwner;
        for (const auto & prop : properties)
        {
            if (knowledge.relation(prop.ownerId) != Relation::Enemy)
                continue;
            const MilliFunds inc = toMilliFunds(std::max<qint32>(0, prop.incomePerTurn));
            visibleEnemyIncomeByOwner[prop.ownerId] += inc;
        }
        std::map<std::int32_t, qint32> visibleEnemyUnitCountByOwner;
        for (const auto & known : knowledge.units())
        {
            if (known.carrier == KnownUnit::NO_CARRIER && known.hpRounded > 0 &&
                knowledge.relation(known.ownerId) == Relation::Enemy)
            {
                ++visibleEnemyUnitCountByOwner[known.ownerId];
            }
        }
        const auto estimateEnemyIncome = [&](Player * pEnemy) -> MilliFunds {
            if (pEnemy == nullptr)
                return 0;
            if (!rivalEconomyHidden)
                return toMilliFunds(std::max<qint32>(0, pEnemy->calcIncome()));
            const auto it = visibleEnemyIncomeByOwner.find(pEnemy->getPlayerID());
            return it != visibleEnemyIncomeByOwner.end() ? it->second : 0;
        };
        const auto estimateEnemyFunds = [&](Player * pEnemy) -> MilliFunds {
            if (pEnemy == nullptr)
                return 0;
            if (!rivalEconomyHidden)
                return toMilliFunds(std::max<qint32>(0, pEnemy->getFunds()));
            const auto it = visibleEnemyIncomeByOwner.find(pEnemy->getPlayerID());
            return it != visibleEnemyIncomeByOwner.end() ? it->second : 0;
        };
        const auto estimateEnemyUnitCount = [&](Player * pEnemy) -> qint32 {
            if (pEnemy == nullptr)
                return 0;
            if (!rivalEconomyHidden)
                return pEnemy->getUnitCount();
            const auto it = visibleEnemyUnitCountByOwner.find(pEnemy->getPlayerID());
            return it != visibleEnemyUnitCountByOwner.end() ? it->second : 0;
        };

        // Deduplicate MobilityCostGrids across units/players by pointer and content equality.
        std::unordered_map<const MobilityCostGrid *, int> gridPtrToCanon;
        std::vector<const MobilityCostGrid *> canonGrids;
        std::map<std::pair<int, QString>, int> playerUnitToCanon;
        const auto getCanonGridId = [&](const MobilityCostGrid & grid) -> int {
            if (const auto it = gridPtrToCanon.find(&grid); it != gridPtrToCanon.end())
                return it->second;
            for (std::size_t i = 0; i < canonGrids.size(); ++i)
            {
                if (*canonGrids[i] == grid)
                {
                    gridPtrToCanon.emplace(&grid, static_cast<int>(i));
                    return static_cast<int>(i);
                }
            }
            const int id = static_cast<int>(canonGrids.size());
            canonGrids.push_back(&grid);
            gridPtrToCanon.emplace(&grid, id);
            return id;
        };
        const auto ensurePlayerUnitCanonGrid = [&](Player & ownerPlayer, const QString & unitId) -> int {
            const std::pair<int, QString> key{ownerPlayer.getPlayerID(), unitId};
            if (const auto it = playerUnitToCanon.find(key); it != playerUnitToCanon.end())
                return it->second;
            const int cid = getCanonGridId(mobilityFields.grid(map, ownerPlayer, unitId));
            playerUnitToCanon.emplace(key, cid);
            return cid;
        };
        const auto ensureCanonGridIn = [&](int canonId, ProductionModelInput & targetInp,
                                           std::vector<int> & canonToLocal) -> int {
            if (canonId < 0 || static_cast<std::size_t>(canonId) >= canonGrids.size())
                return -1;
            if (static_cast<std::size_t>(canonId) >= canonToLocal.size())
                canonToLocal.resize(static_cast<std::size_t>(canonId) + 1, -1);
            if (canonToLocal[static_cast<std::size_t>(canonId)] >= 0)
                return canonToLocal[static_cast<std::size_t>(canonId)];
            const int localId = static_cast<int>(targetInp.grids.size());
            targetInp.grids.push_back(*canonGrids[static_cast<std::size_t>(canonId)]);
            canonToLocal[static_cast<std::size_t>(canonId)] = localId;
            return localId;
        };
        std::vector<int> inputCanonToLocal;
        std::vector<int> inputLocalToCanon;
        const auto ensureInputGrid = [&](Player & ownerPlayer, const QString & unitId) -> int {
            const int cid = ensurePlayerUnitCanonGrid(ownerPlayer, unitId);
            const int localId = ensureCanonGridIn(cid, input, inputCanonToLocal);
            if (localId >= static_cast<int>(inputLocalToCanon.size()))
                inputLocalToCanon.resize(static_cast<std::size_t>(localId) + 1, -1);
            if (localId >= 0)
                inputLocalToCanon[static_cast<std::size_t>(localId)] = cid;
            return localId;
        };

        std::unordered_map<LiveFwdKey, std::vector<std::int32_t>, LiveFwdKeyHash> liveFwdCache;
        liveFwdCache.reserve(LIVE_FWD_CACHE_INITIAL_BUCKETS);
        std::unordered_map<const std::vector<std::int32_t> *, int> liveFwdPtrToCanon;
        const auto getLiveFwd = [&](int canonId, TilePoint origin) -> const std::vector<std::int32_t> & {
            const LiveFwdKey key{canonId, origin.x, origin.y};
            if (const auto it = liveFwdCache.find(key); it != liveFwdCache.end())
                return it->second;
            auto & inserted = liveFwdCache.emplace(
                key, computeForwardDistances(*canonGrids[static_cast<std::size_t>(canonId)], origin)).first->second;
            liveFwdPtrToCanon.emplace(&inserted, canonId);
            return inserted;
        };
        struct LiveTurnSteppedKey
        {
            int canonGridId{0};
            std::int32_t x{0};
            std::int32_t y{0};
            std::int32_t mp{0};
            bool operator==(const LiveTurnSteppedKey &) const = default;
        };
        struct LiveTurnSteppedKeyHash
        {
            std::size_t operator()(const LiveTurnSteppedKey & k) const noexcept
            {
                static constexpr std::size_t HASH_MIX = 0x9e3779b97f4a7c15ULL;
                static constexpr std::size_t HASH_SHIFT = 6;
                std::size_t h = static_cast<std::size_t>(k.canonGridId) * HASH_MIX;
                h ^= static_cast<std::size_t>(k.x) + HASH_MIX + (h << HASH_SHIFT) + (h >> 2);
                h ^= static_cast<std::size_t>(k.y) + HASH_MIX + (h << HASH_SHIFT) + (h >> 2);
                h ^= static_cast<std::size_t>(k.mp) + HASH_MIX + (h << HASH_SHIFT) + (h >> 2);
                return h;
            }
        };
        std::unordered_map<LiveTurnSteppedKey, std::vector<std::int32_t>, LiveTurnSteppedKeyHash> liveTurnSteppedCache;
        const auto getLiveTurnStepped = [&](int canonId, TilePoint origin, std::int32_t mp)
            -> const std::vector<std::int32_t> & {
            const LiveTurnSteppedKey key{canonId, origin.x, origin.y, mp};
            if (const auto it = liveTurnSteppedCache.find(key); it != liveTurnSteppedCache.end())
                return it->second;
            return liveTurnSteppedCache.emplace(
                key, buildTurnSteppedTurns(*canonGrids[static_cast<std::size_t>(canonId)], origin, mp)).first->second;
        };
        const auto collectPrecomputedForward = [&](const std::vector<int> & canonToLocal,
                                                   bool moveEntries) -> std::vector<UnifiedProductionModel::PrecomputedForwardGrid> {
            std::vector<UnifiedProductionModel::PrecomputedForwardGrid> out;
            out.reserve(liveFwdCache.size());
            for (auto & [k, dist] : liveFwdCache)
            {
                if (k.canonGridId < 0 || static_cast<std::size_t>(k.canonGridId) >= canonToLocal.size())
                    continue;
                const int localId = canonToLocal[static_cast<std::size_t>(k.canonGridId)];
                if (localId < 0)
                    continue;
                if (moveEntries)
                    out.push_back({localId, {k.x, k.y}, std::move(dist)});
                else
                    out.push_back({localId, {k.x, k.y}, dist});
            }
            return out;
        };
        const auto lookupGridCost = [&](const std::vector<std::int32_t> & d, TilePoint t) -> std::int32_t {
            if (t.x < 0 || t.y < 0 || t.x >= input.width || t.y >= input.height)
                return std::numeric_limits<std::int32_t>::max();
            const std::size_t idx =
                static_cast<std::size_t>(t.y) * static_cast<std::size_t>(input.width) +
                static_cast<std::size_t>(t.x);
            return idx < d.size() ? d[idx] : std::numeric_limits<std::int32_t>::max();
        };
        const auto liveMoveTurnsBetween = [&](int canonId, TilePoint origin, std::int32_t mp, TilePoint target,
                                              const std::vector<std::int32_t> * linearFwd = nullptr) -> std::int32_t {
            if (mp <= 0 || canonId < 0 || static_cast<std::size_t>(canonId) >= canonGrids.size() ||
                target.x < 0 || target.y < 0 || target.x >= input.width || target.y >= input.height)
            {
                return UNIFIED_PROD_UNREACHABLE_TURNS;
            }
            const std::size_t idx =
                static_cast<std::size_t>(target.y) * static_cast<std::size_t>(input.width) +
                static_cast<std::size_t>(target.x);
            if (canonGrids[static_cast<std::size_t>(canonId)]->maxEdgeCost() > 1)
            {
                const auto & ts = getLiveTurnStepped(canonId, origin, mp);
                return idx < ts.size() ? ts[idx] : UNIFIED_PROD_UNREACHABLE_TURNS;
            }
            const auto & fwd = linearFwd != nullptr ? *linearFwd : getLiveFwd(canonId, origin);
            const std::int32_t c = idx < fwd.size() ? fwd[idx] : std::numeric_limits<std::int32_t>::max();
            if (c >= std::numeric_limits<std::int32_t>::max())
                return UNIFIED_PROD_UNREACHABLE_TURNS;
            return c == 0 ? 0 : (c + mp - 1) / mp;
        };
        const auto minTurnsToStrikeTile = [&](const std::vector<std::int32_t> * fwdPtr, TilePoint origin,
                                              std::int32_t movePts, bool canMoveFire,
                                              std::int32_t minR, std::int32_t maxR,
                                              TilePoint target) -> std::int32_t {
            const std::int32_t effMin = std::max<std::int32_t>(1, minR);
            const std::int32_t effMax = std::max(effMin, maxR);
            const int md = manhattanDistance(origin, target);
            if (md >= effMin && md <= effMax)
                return 1;
            if (movePts <= 0 || fwdPtr == nullptr || fwdPtr->empty())
                return UNIFIED_PROD_UNREACHABLE_TURNS;
            int canonId = -1;
            if (const auto cit = liveFwdPtrToCanon.find(fwdPtr); cit != liveFwdPtrToCanon.end())
                canonId = cit->second;
            const bool useStepped = canonId >= 0 && static_cast<std::size_t>(canonId) < canonGrids.size() &&
                canonGrids[static_cast<std::size_t>(canonId)]->maxEdgeCost() > 1;
            const std::vector<std::int32_t> & srcGrid =
                useStepped ? getLiveTurnStepped(canonId, origin, movePts) : *fwdPtr;
            const std::int32_t unreachVal = useStepped
                ? UNIFIED_PROD_UNREACHABLE_TURNS : std::numeric_limits<std::int32_t>::max();
            std::int32_t bestVal = unreachVal;
            const auto lookupSrc = [&](TilePoint t) -> std::int32_t {
                if (t.x < 0 || t.y < 0 || t.x >= input.width || t.y >= input.height)
                    return unreachVal;
                const std::size_t idx =
                    static_cast<std::size_t>(t.y) * static_cast<std::size_t>(input.width) +
                    static_cast<std::size_t>(t.x);
                return idx < srcGrid.size() ? srcGrid[idx] : unreachVal;
            };
            if (effMin == 1 && effMax == 1)
            {
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector step = entryStep(dir);
                    bestVal = std::min(bestVal, lookupSrc({target.x + step.dx, target.y + step.dy}));
                }
            }
            else
            {
                const int x0 = std::max(0, target.x - effMax);
                const int x1 = std::min(input.width - 1, target.x + effMax);
                const int y0 = std::max(0, target.y - effMax);
                const int y1 = std::min(input.height - 1, target.y + effMax);
                for (int y = y0; y <= y1; ++y)
                {
                    for (int x = x0; x <= x1; ++x)
                    {
                        const TilePoint p{x, y};
                        const int d = manhattanDistance(p, target);
                        if (d < effMin || d > effMax)
                            continue;
                        bestVal = std::min(bestVal, lookupSrc(p));
                    }
                }
            }
            if (bestVal >= unreachVal)
                return UNIFIED_PROD_UNREACHABLE_TURNS;
            const std::int32_t mt = useStepped
                ? std::max<std::int32_t>(1, bestVal)
                : std::max<std::int32_t>(1, (bestVal + movePts - 1) / movePts);
            return canMoveFire ? mt : (mt + 1);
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
        const auto claimLiveCappersSimultaneously =
            [&](std::int32_t horizon, const ProductionModelInput & modelInp,
                std::vector<ActiveLiveCapper> & cappers,
                std::vector<ProductionCapturableProperty> & props,
                const std::vector<std::uint8_t> * threatMask, bool hasCombat,
                const std::vector<std::int32_t> * propEnemyStrikeTurn = nullptr,
                const std::vector<std::int32_t> * propEnemyCapperTurn = nullptr,
                std::vector<std::uint8_t> * claimedAnyOut = nullptr) -> std::int32_t {
                // Precompute conserved 1-wave site value per property so live cappers prioritize H-horizon sites over nearest towns.
                std::size_t ownSiteCnt = 0;
                for (const auto & s : modelInp.sites)
                {
                    if (s.owner == OwnerSign::Ours)
                        ++ownSiteCnt;
                }
                MilliFunds typicalPropInc = 0;
                for (const auto & pr : props)
                {
                    if (!pr.blocked && pr.income > 0 && (typicalPropInc == 0 || pr.income < typicalPropInc))
                        typicalPropInc = pr.income;
                }
                const MilliFunds slotShare = std::max(modelInp.currentFunds, modelInp.nextTurnIncome) /
                    static_cast<MilliFunds>(ownSiteCnt + 1);
                const MilliFunds armyScale = std::max(
                    modelInp.totalFriendlyCombatCapital,
                    modelInp.nextTurnIncome * static_cast<MilliFunds>(std::max<std::int32_t>(1, horizon / 2)));
                const std::int32_t capPtsLocal = std::max<std::int32_t>(1, modelInp.capturePointsToCapture);
                std::vector<MilliFunds> propOneWaveSiteVal(props.size(), 0);
                for (std::size_t pi = 0; pi < props.size(); ++pi)
                {
                    for (const auto & s : modelInp.sites)
                    {
                        if (s.owner == OwnerSign::Ours || s.tile != props[pi].tile || s.buildableTemplateIndices.empty())
                            continue;
                        MilliFunds minCost = 0;
                        MilliFunds capperWave = 0;
                        for (const int ti : s.buildableTemplateIndices)
                        {
                            if (ti < 0 || static_cast<std::size_t>(ti) >= modelInp.templates.size())
                                continue;
                            const auto & t = modelInp.templates[static_cast<std::size_t>(ti)];
                            if (t.cost > 0 && (minCost == 0 || t.cost < minCost))
                                minCost = t.cost;
                            if (t.canCapture && t.captureRate > 0 && t.movementPoints > 0 && typicalPropInc > 0)
                            {
                                const std::int32_t ct = (capPtsLocal + t.captureRate - 1) / t.captureRate;
                                const std::int32_t activeCapTurns = std::max<std::int32_t>(1, horizon - 2 - ct);
                                const MilliFunds scaledCap = scalePaybackToRelevanceHorizon(
                                    typicalPropInc * static_cast<MilliFunds>(activeCapTurns), horizon);
                                capperWave = std::max(capperWave, scaledCap);
                            }
                        }
                        propOneWaveSiteVal[pi] = std::max({propOneWaveSiteVal[pi], slotShare, minCost, capperWave});
                    }
                }
                const auto propAuraSide = [&](MilliFunds liveCap, const std::vector<MilliFunds> & futureCurve,
                                              double bonusFrac, std::int32_t ownTurn) -> MilliFunds {
                    const std::int32_t denomH = std::max<std::int32_t>(1, horizon);
                    if (!futureCurve.empty())
                    {
                        __int128 armySum = 0;
                        for (std::int32_t tau = ownTurn; tau < horizon; ++tau)
                        {
                            const MilliFunds proj = static_cast<std::size_t>(tau) < futureCurve.size()
                                ? futureCurve[static_cast<std::size_t>(tau)]
                                : futureCurve.back();
                            armySum += std::max(liveCap, proj);
                        }
                        return static_cast<MilliFunds>(std::llround(
                            (static_cast<double>(armySum) * bonusFrac) / static_cast<double>(denomH)));
                    }
                    const std::int32_t remTurns = std::max<std::int32_t>(0, horizon - ownTurn);
                    const MilliFunds sideArmy = std::max(liveCap, armyScale);
                    return static_cast<MilliFunds>(std::llround(
                        (static_cast<double>(sideArmy) * bonusFrac * static_cast<double>(remTurns)) /
                        static_cast<double>(denomH)));
                };
                const auto propHorizonValue = [&](std::size_t pi, std::int32_t ownTurn) -> MilliFunds {
                    if (ownTurn >= horizon)
                        return 0;
                    const auto & cp = props[pi];
                    const std::int32_t remTurns = std::max<std::int32_t>(0, horizon - ownTurn);
                    const MilliFunds swing = cp.owner == OwnerSign::Enemy ? (2 * cp.income) : cp.income;
                    MilliFunds total = swing > 0
                        ? scalePaybackToRelevanceHorizon(swing * static_cast<MilliFunds>(remTurns), horizon)
                        : 0;
                    if (cp.hqEliminationValue > 0)
                        total += (cp.hqEliminationValue * static_cast<MilliFunds>(remTurns)) / std::max<std::int32_t>(1, horizon);
                    if (cp.oneShotStrategicSwing > 0)
                        total += (cp.oneShotStrategicSwing * static_cast<MilliFunds>(remTurns)) / std::max<std::int32_t>(1, horizon);
                    const std::int32_t bonusPctInt =
                        std::max<std::int32_t>(0, cp.offensiveBonus) +
                        std::max<std::int32_t>(0, cp.defensiveBonus) +
                        std::max<std::int32_t>(0, cp.powerChargeBonus) / 2;
                    if (bonusPctInt > 0)
                    {
                        const double bonusFrac = static_cast<double>(bonusPctInt) / UNIFIED_PROD_PERCENT_SCALE;
                        total += propAuraSide(
                            modelInp.totalFriendlyCombatCapital, modelInp.futureCombatCapByTurn, bonusFrac, ownTurn);
                        if (cp.owner == OwnerSign::Enemy)
                        {
                            total += propAuraSide(
                                modelInp.totalEnemyCombatCapital, modelInp.enemyFutureCombatCapByTurn, bonusFrac, ownTurn);
                        }
                    }
                    if (propOneWaveSiteVal[pi] > 0 && ownTurn < horizon - 1)
                    {
                        const std::int32_t active = std::max<std::int32_t>(0, horizon - ownTurn - 1);
                        const std::int32_t waveDenom = std::max<std::int32_t>(1, horizon - 1);
                        const MilliFunds multiWave = static_cast<MilliFunds>(
                            (static_cast<__int128>(propOneWaveSiteVal[pi]) * active * (active + 1)) /
                            (static_cast<__int128>(2) * waveDenom));
                        total += scalePaybackToRelevanceHorizon(multiWave, horizon);
                    }
                    return total;
                };
                const std::vector<ActiveLiveCapper> initCappers = cappers;
                std::vector<std::int32_t> preClaimedTurns(props.size(), horizon);
                for (std::size_t pi = 0; pi < props.size(); ++pi)
                    preClaimedTurns[pi] = props[pi].claimedTurn;

                const auto runMatching = [&](std::vector<ActiveLiveCapper> & simCappers,
                                             std::vector<std::int32_t> & simClaimed,
                                             const std::vector<std::uint8_t> * skipMask,
                                             std::vector<std::uint8_t> * outClaimedByCap,
                                             std::vector<std::uint8_t> * outBusyScreen,
                                             std::vector<int> * outAssignedProps,
                                             bool * outAnyChained) -> MilliFunds {
                    std::vector<std::uint8_t> localClaimed(simCappers.size(), 0);
                    std::vector<std::uint8_t> localBusy(simCappers.size(), 0);
                    std::vector<std::int32_t> capStepCnt(simCappers.size(), 0);
                    for (std::size_t ci = 0; ci < simCappers.size(); ++ci)
                    {
                        if (simCappers[ci].busyInitial)
                        {
                            localClaimed[ci] = 1;
                            localBusy[ci] = 1;
                            capStepCnt[ci] = 1;
                        }
                    }
                    MilliFunds totalWelfare = 0;
                    for (;;)
                    {
                        int bestCap = -1;
                        int bestProp = -1;
                        MilliFunds bestVal = -1;
                        std::int32_t bestOwnTurn = horizon;
                        std::int32_t bestArrivalTurn = horizon;
                        TilePoint bestTile{std::numeric_limits<std::int32_t>::max(), std::numeric_limits<std::int32_t>::max()};
                        for (int ci = 0; ci < static_cast<int>(simCappers.size()); ++ci)
                        {
                            auto & c = simCappers[static_cast<std::size_t>(ci)];
                            if (c.canonGridId < 0 || c.curTurn >= horizon - 1)
                                continue;
                            if (c.fwd == nullptr)
                                c.fwd = &getLiveFwd(c.canonGridId, c.curTile);
                            for (int p = 0; p < static_cast<int>(props.size()); ++p)
                            {
                                if (skipMask != nullptr && (*skipMask)[static_cast<std::size_t>(p)] != 0)
                                    continue;
                                const auto & cp = props[static_cast<std::size_t>(p)];
                                if (cp.blocked || simClaimed[static_cast<std::size_t>(p)] < horizon || cp.tile == c.curTile ||
                                    !(cp.owner == OwnerSign::Neutral || (hasCombat && cp.owner == OwnerSign::Enemy)))
                                    continue;
                                if (lookupGridCost(*c.fwd, cp.tile) == std::numeric_limits<std::int32_t>::max())
                                    continue;
                                const std::size_t cell =
                                    static_cast<std::size_t>(cp.tile.y) * static_cast<std::size_t>(modelInp.width) +
                                    static_cast<std::size_t>(cp.tile.x);
                                const bool contested = threatMask != nullptr && cell < threatMask->size() &&
                                    (*threatMask)[cell] != 0;
                                const std::int32_t clearTurns = cp.owner == OwnerSign::Enemy ? 1 : (contested ? 1 : 0);
                                const std::int32_t moveTurns = liveMoveTurnsBetween(
                                    c.canonGridId, c.curTile, c.move, cp.tile, c.fwd);
                                if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                const std::int32_t arrivalTurn =
                                    c.curTurn + std::max<std::int32_t>(1, moveTurns) - 1 + clearTurns;
                                if (cp.owner == OwnerSign::Neutral && propEnemyCapperTurn != nullptr &&
                                    static_cast<std::size_t>(p) < propEnemyCapperTurn->size())
                                {
                                    const std::int32_t eTurn = (*propEnemyCapperTurn)[static_cast<std::size_t>(p)];
                                    if (cp.singleTurnStepActivate ? (eTurn <= arrivalTurn)
                                                                  : (localClaimed[static_cast<std::size_t>(ci)] != 0 && eTurn < arrivalTurn))
                                    {
                                        continue;
                                    }
                                }
                                const std::int32_t ownTurn = cp.singleTurnStepActivate ? arrivalTurn : (arrivalTurn + c.capTurns);
                                if (ownTurn >= horizon)
                                    continue;
                                const MilliFunds val = propHorizonValue(static_cast<std::size_t>(p), ownTurn);
                                if (val > bestVal ||
                                    (val == bestVal &&
                                     (ownTurn < bestOwnTurn ||
                                      (ownTurn == bestOwnTurn &&
                                       std::tie(cp.tile.y, cp.tile.x) < std::tie(bestTile.y, bestTile.x)))))
                                {
                                    bestVal = val;
                                    bestOwnTurn = ownTurn;
                                    bestArrivalTurn = arrivalTurn;
                                    bestTile = cp.tile;
                                    bestCap = ci;
                                    bestProp = p;
                                }
                            }
                        }
                        if (bestCap < 0 || bestProp < 0)
                            break;
                        const auto & chosenProp = props[static_cast<std::size_t>(bestProp)];
                        auto & chosenCap = simCappers[static_cast<std::size_t>(bestCap)];
                        const std::size_t chosenCell =
                            static_cast<std::size_t>(chosenProp.tile.y) * static_cast<std::size_t>(modelInp.width) +
                            static_cast<std::size_t>(chosenProp.tile.x);
                        const bool chosenContested =
                            (threatMask != nullptr && chosenCell < threatMask->size() && (*threatMask)[chosenCell] != 0) ||
                            (propEnemyStrikeTurn != nullptr && static_cast<std::size_t>(bestProp) < propEnemyStrikeTurn->size() &&
                             (*propEnemyStrikeTurn)[static_cast<std::size_t>(bestProp)] <= bestOwnTurn);
                        simClaimed[static_cast<std::size_t>(bestProp)] = bestOwnTurn;
                        totalWelfare += std::max<MilliFunds>(0, bestVal);
                        if (outAssignedProps != nullptr)
                            outAssignedProps->push_back(bestProp);
                        chosenCap.curTile = chosenProp.tile;
                        const std::int32_t nextFreeTurn = chosenProp.singleTurnStepActivate ? (bestArrivalTurn + 1) : bestOwnTurn;
                        chosenCap.curTurn = (chosenProp.owner == OwnerSign::Enemy || chosenContested)
                            ? horizon
                            : nextFreeTurn;
                        chosenCap.fwd = nullptr;
                        if (localClaimed[static_cast<std::size_t>(bestCap)] == 0 && bestArrivalTurn <= 2)
                            localBusy[static_cast<std::size_t>(bestCap)] = 1;
                        localClaimed[static_cast<std::size_t>(bestCap)] = 1;
                        ++capStepCnt[static_cast<std::size_t>(bestCap)];
                        if (outAnyChained != nullptr && capStepCnt[static_cast<std::size_t>(bestCap)] >= 2)
                            *outAnyChained = true;
                    }
                    if (outClaimedByCap != nullptr)
                        *outClaimedByCap = std::move(localClaimed);
                    if (outBusyScreen != nullptr)
                        *outBusyScreen = std::move(localBusy);
                    return totalWelfare;
                };

                std::vector<std::int32_t> baseClaimed = preClaimedTurns;
                std::vector<std::uint8_t> claimedByCapper;
                std::vector<std::uint8_t> busyForScreen;
                std::vector<int> assignedProps;
                bool anyChained = false;
                const MilliFunds baseWelfare = runMatching(
                    cappers, baseClaimed, nullptr, &claimedByCapper, &busyForScreen, &assignedProps, &anyChained);
                for (std::size_t pi = 0; pi < props.size(); ++pi)
                    props[pi].claimedTurn = baseClaimed[pi];

                bool anyUnclaimed = false;
                for (std::size_t pi = 0; pi < props.size(); ++pi)
                {
                    const auto & cp = props[pi];
                    if (!cp.blocked && baseClaimed[pi] >= horizon &&
                        (cp.owner == OwnerSign::Neutral || (hasCombat && cp.owner == OwnerSign::Enemy)))
                    {
                        anyUnclaimed = true;
                        break;
                    }
                }
                if (claimedAnyOut != nullptr)
                    *claimedAnyOut = claimedByCapper;
                return static_cast<std::int32_t>(std::count(busyForScreen.begin(), busyForScreen.end(), std::uint8_t{1}));
            };

        const QStringList allowedBuildList = player.getBuildList();
        const auto isAllowedForPlayer = [&](const QString & unitId, const QStringList & buildList) {
            return buildList.isEmpty() || buildList.contains(unitId);
        };

        // 1. Collect all visible production sites (Factories, Airports, Ports) and unique buildable unit IDs.
        std::map<QString, int> templateById;
        std::vector<QString> uniqueUnitIds;
        std::vector<std::unique_ptr<Unit>> templateProbes;
        // Track legacy grid numbering so EnemySiteCounterThreat::gridId matches pre-dedup indices.
        int nextLegacyGridId = 0;
        std::map<QString, int> legacyGridByUnitId;
        std::map<std::pair<int, QString>, int> legacyEnemyGridCache;
        const auto trackLegacyEnemyGrid = [&](int ownerId, const QString & unitId) {
            const std::pair<int, QString> key{ownerId, unitId};
            if (!legacyEnemyGridCache.contains(key))
                legacyEnemyGridCache.emplace(key, nextLegacyGridId++);
        };

        std::map<QString, bool> counterOnRangeCache;
        const auto queryCanCounterOnRangeAttacks = [&](Unit & probe) -> bool {
            const QString uId = probe.getUnitID();
            if (const auto it = counterOnRangeCache.find(uId); it != counterOnRangeCache.end())
                return it->second;
            bool res = false;
            if (Interpreter * pInterp = Interpreter::getInstance(); pInterp != nullptr)
            {
                QJSValueList args({JsThis::getJsThis(&probe), 0, 0,
                                   JsThis::getJsThis(&probe), 0, 2,
                                   JsThis::getJsThis(nullptr),
                                   GameEnums::LuckDamageMode_Average,
                                   GameMap::getMapJsThis(&map)});
                const QJSValue erg = pInterp->doFunction(uId, QStringLiteral("canCounterOnRangeAttacks"), args);
                if (erg.isBool())
                    res = erg.toBool();
            }
            counterOnRangeCache.emplace(uId, res);
            return res;
        };

        const bool ownHasActivePower = playerHasActivePower(player);
        const auto ensureTemplateIndex = [&](const QString & unitId, TilePoint sampleTile) -> int {
            if (const auto it = templateById.find(unitId); it != templateById.end())
                return it->second;
            const int idx = static_cast<int>(uniqueUnitIds.size());
            templateById.emplace(unitId, idx);
            uniqueUnitIds.push_back(unitId);

            auto probe = std::make_unique<Unit>(unitId, &player, false, &map);
            ProductionUnitTemplate tmpl;
            tmpl.unitId = unitId;
            const QPoint pos(sampleTile.x, sampleTile.y);
            const qint32 costFunds = player.getCosts(unitId, pos);
            tmpl.cost = toMilliFunds(std::max<qint32>(0, costFunds > 0 ? costFunds : probe->getUnitCosts()));
            tmpl.movementPoints = std::max<qint32>(0, probe->getMovementpoints(pos));
            if (ownHasActivePower)
            {
                ScopedUnpoweredCos unpowered(player);
                const qint32 futCostFunds = player.getCosts(unitId, pos);
                tmpl.futureCost = toMilliFunds(std::max<qint32>(0, futCostFunds > 0 ? futCostFunds : probe->getUnitCosts()));
                tmpl.futureMovementPoints = std::max<qint32>(0, probe->getMovementpoints(pos));
            }
            tmpl.minRange = std::max<qint32>(1, probe->getMinRange(pos));
            tmpl.maxRange = std::max<qint32>(1, probe->getMaxRange(pos));
            tmpl.maxAmmo = std::max<qint32>(0, probe->getMaxAmmo1());
            tmpl.maxAmmo1 = probe->getWeapon1ID().isEmpty() ? -1 : std::max<qint32>(0, probe->getMaxAmmo1());
            tmpl.maxAmmo2 = probe->getWeapon2ID().isEmpty() ? -1 : std::max<qint32>(0, probe->getMaxAmmo2());
            tmpl.defenseBonusPct = effectiveUnitDefenseBonusNoTerrain(
                *probe, pos, nullptr, pos, false, input.terrainDefensePerStarPct, input.hpDefenseReduction);
            tmpl.canMoveAndFire = probe->canMoveAndFire(pos);
            tmpl.canCounterOnRangeAttacks = queryCanCounterOnRangeAttacks(*probe);
            tmpl.canCapture = probe->canCapture();
            tmpl.captureRate = tmpl.canCapture ? std::max<qint32>(0, probe->getCaptureRate(pos)) : 0;
            tmpl.hasWeapons = probe->hasWeapons();
            tmpl.loadingPlace = probe->getLoadingPlace();
            tmpl.isTransporter = tmpl.loadingPlace > 0;
            const QStringList probeActions = probe->getActionList();
            tmpl.isStealthCapable = probeActions.contains(QStringLiteral("ACTION_STEALTH"));
            tmpl.canResupplyUnits = actionListHasResupply(probeActions);
            tmpl.unitType = probe->getUnitType();
            tmpl.bypassesGroundDefense = !probe->useTerrainDefense();
            tmpl.ignoresCollision = probe->getIgnoreUnitCollision();
            if (tmpl.movementPoints > 0 &&
                (tmpl.canCapture || tmpl.hasWeapons || tmpl.isTransporter || tmpl.canResupplyUnits))
            {
                tmpl.gridId = ensureInputGrid(player, unitId);
                legacyGridByUnitId.emplace(unitId, nextLegacyGridId++);
            }
            input.templates.push_back(std::move(tmpl));
            templateProbes.push_back(std::move(probe));
            return idx;
        };

        std::vector<int> siteEnemyOwnerId;
        for (const auto & prop : properties)
        {
            pumpUiEventsIfDue();
            if (!prop.canProduce || !map.onMap(prop.x, prop.y))
                continue;
            const Relation rel = knowledge.relation(prop.ownerId);
            if (rel == Relation::Allied)
                continue;
            Building * pBuilding = map.getTerrain(prop.x, prop.y)->getBuilding();
            if (pBuilding == nullptr)
                continue;

            UnifiedProductionSite site;
            site.tile = {prop.x, prop.y};
            site.owner = rel == Relation::Own ? OwnerSign::Ours
                : (rel == Relation::Enemy ? OwnerSign::Enemy : OwnerSign::Neutral);
            site.buildingId = prop.buildingId;
            site.defenseStars = std::max<qint32>(0, map.getTerrain(prop.x, prop.y)->getBaseDefense());
            QStringList enemyAllowedBuildList;
            if (rel == Relation::Enemy && prop.ownerId >= 0 && prop.ownerId < map.getPlayerCount())
            {
                if (Player * pEnemy = map.getPlayer(prop.ownerId))
                {
                    const MilliFunds eFunds = estimateEnemyFunds(pEnemy);
                    const MilliFunds eInc = estimateEnemyIncome(pEnemy);
                    site.ownerAvailableFunds = eFunds + eInc;
                    site.ownerLiquidFunds = eFunds + eInc;
                    site.ownerIncome = eInc;
                    site.ownerNetPerTurnIncome = eInc;
                    enemyAllowedBuildList = pEnemy->getBuildList();
                }
            }
            const QStringList constructionList = pBuilding->getConstructionList();
            Terrain * pSiteTerrain = map.getTerrain(prop.x, prop.y);
            const QPoint sitePt(prop.x, prop.y);
            bool anyCustomSiteCost = false;
            bool anyCustomSiteFutureCost = false;
            bool anyCustomSiteDef = false;
            std::vector<MilliFunds> siteCosts;
            std::vector<MilliFunds> siteFutureCosts;
            std::vector<std::int32_t> siteDefs;
            for (const QString & unitId : constructionList)
            {
                if (site.owner == OwnerSign::Enemy)
                {
                    if (!isAllowedForPlayer(unitId, enemyAllowedBuildList))
                        continue;
                }
                else if (!isAllowedForPlayer(unitId, allowedBuildList))
                {
                    continue;
                }
                const int ti = ensureTemplateIndex(unitId, site.tile);
                site.buildableTemplateIndices.push_back(ti);
                if (site.owner == OwnerSign::Ours)
                {
                    const auto & tmplRef = input.templates[static_cast<std::size_t>(ti)];
                    Unit & probeRef = *templateProbes[static_cast<std::size_t>(ti)];
                    const qint32 sCostRaw = player.getCosts(unitId, sitePt);
                    const MilliFunds sCost = toMilliFunds(
                        std::max<qint32>(0, sCostRaw > 0 ? sCostRaw : probeRef.getUnitCosts()));
                    siteCosts.push_back(sCost);
                    if (sCost != tmplRef.cost)
                        anyCustomSiteCost = true;
                    MilliFunds sFutCost = tmplRef.futureCost > 0 ? tmplRef.futureCost : sCost;
                    if (ownHasActivePower)
                    {
                        ScopedUnpoweredCos unpowered(player);
                        const qint32 sFutRaw = player.getCosts(unitId, sitePt);
                        sFutCost = toMilliFunds(
                            std::max<qint32>(0, sFutRaw > 0 ? sFutRaw : probeRef.getUnitCosts()));
                    }
                    siteFutureCosts.push_back(sFutCost);
                    const MilliFunds tmplFut = tmplRef.futureCost > 0 ? tmplRef.futureCost : tmplRef.cost;
                    if (sFutCost != tmplFut)
                        anyCustomSiteFutureCost = true;
                    const std::int32_t sDef = (pSiteTerrain != nullptr && !tmplRef.bypassesGroundDefense)
                        ? std::max<qint32>(0, pSiteTerrain->getDefense(&probeRef))
                        : 0;
                    siteDefs.push_back(sDef);
                    const std::int32_t defaultDef = tmplRef.bypassesGroundDefense ? 0 : site.defenseStars;
                    if (sDef != defaultDef)
                        anyCustomSiteDef = true;
                }
            }
            if (anyCustomSiteCost)
                site.buildableTemplateCosts = std::move(siteCosts);
            if (anyCustomSiteFutureCost)
                site.buildableTemplateFutureCosts = std::move(siteFutureCosts);
            if (anyCustomSiteDef)
                site.buildableTemplateDefenseStars = std::move(siteDefs);
            siteEnemyOwnerId.push_back(site.owner == OwnerSign::Enemy ? prop.ownerId : NO_OWNER);
            input.sites.push_back(std::move(site));
        }

        // Populate exact transportable template lists and engine JS load/unload terrain masks for all transport templates.
        const std::size_t liveMapCells = static_cast<std::size_t>(std::max<qint32>(0, input.width)) *
                                         static_cast<std::size_t>(std::max<qint32>(0, input.height));
        std::vector<Terrain *> uniqueTerrainSamples;
        std::vector<std::size_t> cellTerrainIdx;
        bool uniqueTerrainsReady = false;
        const auto ensureUniqueTerrains = [&]() {
            if (uniqueTerrainsReady || liveMapCells == 0)
                return;
            uniqueTerrainsReady = true;
            std::map<QString, std::size_t> tidToIdx;
            cellTerrainIdx.resize(liveMapCells, 0);
            for (qint32 y = 0; y < input.height; ++y)
            {
                for (qint32 x = 0; x < input.width; ++x)
                {
                    Terrain * pT = map.getTerrain(x, y);
                    const QString tid = pT != nullptr ? pT->getID() : QString();
                    auto [it, inserted] = tidToIdx.emplace(tid, uniqueTerrainSamples.size());
                    if (inserted)
                        uniqueTerrainSamples.push_back(pT);
                    const std::size_t cIdx = static_cast<std::size_t>(y) * static_cast<std::size_t>(input.width) +
                                             static_cast<std::size_t>(x);
                    cellTerrainIdx[cIdx] = it->second;
                }
            }
        };
        const auto populateSpatialTemplateRanges = [&](Player & ownerPlayer,
                                                       std::vector<ProductionUnitTemplate> & templates,
                                                       const auto & getProbe) {
            if (liveMapCells == 0)
                return;
            ensureUniqueTerrains();
            CO * pCo0 = ownerPlayer.getCO(0);
            CO * pCo1 = ownerPlayer.getCO(1);
            const Unit * pCoUnit0 = pCo0 != nullptr ? pCo0->getCOUnit() : nullptr;
            const Unit * pCoUnit1 = pCo1 != nullptr ? pCo1->getCOUnit() : nullptr;
            const qint32 coRange0 = pCo0 != nullptr ? pCo0->getCORange() : -1;
            const qint32 coRange1 = pCo1 != nullptr ? pCo1->getCORange() : -1;
            const TilePoint coPos0 = pCoUnit0 != nullptr
                ? TilePoint{pCoUnit0->Unit::getX(), pCoUnit0->Unit::getY()} : INVALID_TILE;
            const TilePoint coPos1 = pCoUnit1 != nullptr
                ? TilePoint{pCoUnit1->Unit::getX(), pCoUnit1->Unit::getY()} : INVALID_TILE;
            const auto zoneBitsAt = [&](int x, int y) -> std::uint8_t {
                std::uint8_t bits = 0;
                if (pCoUnit0 != nullptr && coRange0 >= 0 && manhattanDistance({x, y}, coPos0) <= coRange0)
                    bits |= 1;
                if (pCoUnit1 != nullptr && coRange1 >= 0 && manhattanDistance({x, y}, coPos1) <= coRange1)
                    bits |= 2;
                return bits;
            };
            // Collect one representative tile per distinct (terrainIdx, coZoneBits) class on the map.
            std::map<std::pair<std::size_t, std::uint8_t>, TilePoint> sampleByClass;
            for (qint32 y = 0; y < input.height; ++y)
            {
                for (qint32 x = 0; x < input.width; ++x)
                {
                    const std::size_t cIdx =
                        static_cast<std::size_t>(y) * static_cast<std::size_t>(input.width) +
                        static_cast<std::size_t>(x);
                    sampleByClass.try_emplace({cellTerrainIdx[cIdx], zoneBitsAt(x, y)}, TilePoint{x, y});
                }
            }
            for (std::size_t ti = 0; ti < templates.size(); ++ti)
            {
                auto & tmpl = templates[ti];
                if (!tmpl.hasWeapons)
                    continue;
                Unit * pProbe = getProbe(ti);
                if (pProbe == nullptr)
                    continue;
                std::map<std::pair<std::size_t, std::uint8_t>, std::pair<std::int16_t, std::int16_t>> rangeByClass;
                bool varies = false;
                std::int32_t maxR = tmpl.maxRange;
                for (const auto & [cls, samplePt] : sampleByClass)
                {
                    const QPoint qPt(samplePt.x, samplePt.y);
                    const std::int32_t rMin = std::max<qint32>(1, pProbe->getMinRange(qPt));
                    const std::int32_t rMax = std::max(rMin, static_cast<std::int32_t>(pProbe->getMaxRange(qPt)));
                    rangeByClass.emplace(cls, std::pair{static_cast<std::int16_t>(rMin), static_cast<std::int16_t>(rMax)});
                    if (rMin != tmpl.minRange || rMax != tmpl.maxRange)
                    {
                        varies = true;
                        if (rMax > maxR)
                            maxR = rMax;
                    }
                }
                if (!varies)
                    continue;
                tmpl.tileMinRange.resize(liveMapCells);
                tmpl.tileMaxRange.resize(liveMapCells);
                tmpl.maxPossibleRange = maxR;
                for (qint32 y = 0; y < input.height; ++y)
                {
                    for (qint32 x = 0; x < input.width; ++x)
                    {
                        const std::size_t cIdx =
                            static_cast<std::size_t>(y) * static_cast<std::size_t>(input.width) +
                            static_cast<std::size_t>(x);
                        const auto [rMin, rMax] = rangeByClass[{cellTerrainIdx[cIdx], zoneBitsAt(x, y)}];
                        tmpl.tileMinRange[cIdx] = rMin;
                        tmpl.tileMaxRange[cIdx] = rMax;
                    }
                }
            }
        };
        const auto populateTransportTemplates = [&](std::vector<ProductionUnitTemplate> & templates,
                                                    const auto & getProbe,
                                                    const std::map<QString, int> & tmplById) {
            Interpreter * pInterp = Interpreter::getInstance();
            for (std::size_t ti = 0; ti < templates.size(); ++ti)
            {
                auto & tmpl = templates[ti];
                if (!tmpl.isTransporter || tmpl.loadingPlace <= 0)
                    continue;
                Unit * pTrans = getProbe(ti);
                tmpl.hasExplicitTransportList = true;
                const QStringList cargoIds = pTrans->getTransportUnits();
                for (const QString & cid : cargoIds)
                {
                    if (const auto it = tmplById.find(cid); it != tmplById.end())
                        tmpl.transportableTemplateIndices.push_back(it->second);
                }
                if (pInterp == nullptr || liveMapCells == 0)
                    continue;
                ensureUniqueTerrains();
                if (uniqueTerrainSamples.empty())
                    continue;
                std::vector<std::uint8_t> loadOkByTid(uniqueTerrainSamples.size(), 1);
                std::vector<std::uint8_t> unloadOkByTid(uniqueTerrainSamples.size(), 1);
                bool anyLoadRestricted = false;
                bool anyUnloadRestricted = false;
                for (std::size_t ui = 0; ui < uniqueTerrainSamples.size(); ++ui)
                {
                    Terrain * pT = uniqueTerrainSamples[ui];
                    if (pT == nullptr)
                    {
                        loadOkByTid[ui] = 0;
                        unloadOkByTid[ui] = 0;
                        anyLoadRestricted = true;
                        anyUnloadRestricted = true;
                        continue;
                    }
                    const QJSValue loadRet = pInterp->doFunction(
                        QStringLiteral("ACTION_LOAD"), QStringLiteral("isLoadingTerrain"),
                        QJSValueList({JsThis::getJsThis(pTrans), JsThis::getJsThis(pT)}));
                    if (loadRet.isBool() && !loadRet.toBool())
                    {
                        loadOkByTid[ui] = 0;
                        anyLoadRestricted = true;
                    }
                    const QJSValue unloadRet = pInterp->doFunction(
                        QStringLiteral("ACTION_UNLOAD"), QStringLiteral("isUnloadTerrain"),
                        QJSValueList({JsThis::getJsThis(pTrans), JsThis::getJsThis(pT), GameMap::getMapJsThis(&map)}));
                    if (unloadRet.isBool() && !unloadRet.toBool())
                    {
                        unloadOkByTid[ui] = 0;
                        anyUnloadRestricted = true;
                    }
                }
                if (anyLoadRestricted)
                {
                    tmpl.canLoadAtCell.resize(liveMapCells, 1);
                    for (std::size_t cIdx = 0; cIdx < liveMapCells; ++cIdx)
                        tmpl.canLoadAtCell[cIdx] = loadOkByTid[cellTerrainIdx[cIdx]];
                }
                if (anyUnloadRestricted)
                {
                    tmpl.canUnloadAtCell.resize(liveMapCells, 1);
                    for (std::size_t cIdx = 0; cIdx < liveMapCells; ++cIdx)
                        tmpl.canUnloadAtCell[cIdx] = unloadOkByTid[cellTerrainIdx[cIdx]];
                }
            }
        };
        populateTransportTemplates(input.templates, [&](std::size_t ti) { return templateProbes[ti].get(); }, templateById);
        populateSpatialTemplateRanges(player, input.templates, [&](std::size_t ti) { return templateProbes[ti].get(); });

        // Scale open-ended production horizon to actual MobilityCostGrid factory-to-property capper travel on large maps (Auto mode only).
        const bool autoHorizonMode = Settings::getInstance() == nullptr ||
            Settings::getInstance()->getCoordinatedHorizon() == Settings::COORDINATED_HORIZON_AUTO;
        if (autoHorizonMode && stockField.horizonTurns() <= UNIFIED_PROD_DEFAULT_HORIZON)
        {
            std::int32_t minCapperPaybackHorizon = std::numeric_limits<std::int32_t>::max();
            for (const auto & site : input.sites)
            {
                if (site.owner != OwnerSign::Ours)
                    continue;
                int capTi = -1;
                for (const int ti : site.buildableTemplateIndices)
                {
                    if (ti >= 0 && ti < static_cast<int>(input.templates.size()) &&
                        input.templates[static_cast<std::size_t>(ti)].canCapture &&
                        input.templates[static_cast<std::size_t>(ti)].movementPoints > 0 &&
                        input.templates[static_cast<std::size_t>(ti)].gridId >= 0)
                    {
                        if (capTi < 0 ||
                            input.templates[static_cast<std::size_t>(ti)].movementPoints >
                                input.templates[static_cast<std::size_t>(capTi)].movementPoints)
                        {
                            capTi = ti;
                        }
                    }
                }
                if (capTi < 0)
                    continue;
                const auto & capTmpl = input.templates[static_cast<std::size_t>(capTi)];
                const int capCanon = inputLocalToCanon[static_cast<std::size_t>(capTmpl.gridId)];
                const auto & fwd = getLiveFwd(capCanon, site.tile);
                const std::int32_t capRate = std::max<std::int32_t>(
                    1, capTmpl.captureRate > 0 ? capTmpl.captureRate : static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP));
                const std::int32_t capTurns = std::max<std::int32_t>(
                    1, (input.capturePointsToCapture + capRate - 1) / capRate);
                for (const auto & prop : properties)
                {
                    if (!prop.capturable || knowledge.relation(prop.ownerId) == Relation::Own ||
                        knowledge.relation(prop.ownerId) == Relation::Allied)
                        continue;
                    const std::int32_t t = liveMoveTurnsBetween(
                        capCanon, site.tile, capTmpl.movementPoints, {prop.x, prop.y}, &fwd);
                    if (t < UNIFIED_PROD_UNREACHABLE_TURNS)
                    {
                        const MilliFunds propInc = toMilliFunds(std::max<qint32>(0, prop.incomePerTurn));
                        const std::int32_t paybackTurns = (propInc > 0 && capTmpl.cost > 0)
                            ? static_cast<std::int32_t>((capTmpl.cost + propInc - 1) / propInc)
                            : 1;
                        // Wave-0 capper moves on turn 1, finishes after t + capTurns, owns next turn, then earns paybackTurns.
                        const std::int32_t neededH = 1 + t + capTurns + std::max<std::int32_t>(1, paybackTurns);
                        minCapperPaybackHorizon = std::min(minCapperPaybackHorizon, neededH);
                    }
                }
            }
            // Keep production aligned with the tactical horizon unless even the nearest unowned property cannot pay back in time.
            if (minCapperPaybackHorizon < std::numeric_limits<std::int32_t>::max() &&
                minCapperPaybackHorizon > input.horizonTurns)
            {
                input.horizonTurns = std::clamp(
                    minCapperPaybackHorizon,
                    std::min(input.horizonTurns, turnLimitMaxHorizon),
                    turnLimitMaxHorizon);
            }
            if (hasActiveTurnLimit)
                input.horizonTurns = std::min(input.horizonTurns, turnLimitMaxHorizon);
        }

        // 2. Collect live enemy units, friendly combat capital, and expected next-turn auto-repair drain.
        plS1 += profElapsedMs(profStepT);
        profStepT = profNow();
        std::vector<TilePoint> ourHomeTargets;
        for (const auto & prop : properties)
        {
            if (knowledge.relation(prop.ownerId) == Relation::Own &&
                (prop.objective == ObjectiveKind::Headquarters || prop.canProduce))
            {
                ourHomeTargets.push_back({prop.x, prop.y});
            }
        }
        std::map<QString, std::vector<std::uint8_t>> cargoUnloadOkByUnitId;
        const auto getCargoUnloadOk = [&](Unit * pTrans) -> const std::vector<std::uint8_t> * {
            if (pTrans == nullptr || liveMapCells == 0)
                return nullptr;
            const QString uId = pTrans->getUnitID();
            if (const auto it = cargoUnloadOkByUnitId.find(uId); it != cargoUnloadOkByUnitId.end())
                return &it->second;
            ensureUniqueTerrains();
            if (uniqueTerrainSamples.empty())
                return nullptr;
            std::vector<std::uint8_t> okByTid(uniqueTerrainSamples.size(), 1);
            if (Interpreter * pInterp = Interpreter::getInstance(); pInterp != nullptr)
            {
                for (std::size_t ui = 0; ui < uniqueTerrainSamples.size(); ++ui)
                {
                    Terrain * pT = uniqueTerrainSamples[ui];
                    if (pT == nullptr)
                    {
                        okByTid[ui] = 0;
                        continue;
                    }
                    const QJSValue ret = pInterp->doFunction(
                        QStringLiteral("ACTION_UNLOAD"), QStringLiteral("isUnloadTerrain"),
                        QJSValueList({JsThis::getJsThis(pTrans), JsThis::getJsThis(pT), GameMap::getMapJsThis(&map)}));
                    if (ret.isBool() && !ret.toBool())
                        okByTid[ui] = 0;
                }
            }
            return &cargoUnloadOkByUnitId.emplace(uId, std::move(okByTid)).first->second;
        };
        std::vector<Unit *> liveEnemyUnits;
        std::map<std::pair<int, QString>, std::unique_ptr<Unit>> enemyUnitProbes;
        const auto getEnemyProbe = [&](Player & enemyPlayer, const QString & unitId) -> Unit & {
            const std::pair<int, QString> key{enemyPlayer.getPlayerID(), unitId};
            auto it = enemyUnitProbes.find(key);
            if (it == enemyUnitProbes.end())
                it = enemyUnitProbes.emplace(key, std::make_unique<Unit>(unitId, &enemyPlayer, false, &map)).first;
            return *it->second;
        };
        spTerrain scratchFuelTerrain;
        std::map<std::pair<int, QString>, std::pair<qint32, qint32>> dailyFuelUpkeepCache;
        const auto queryUnitDailyFuel = [&](Player & ownerPlayer, const QString & unitId, bool isStealthed) -> qint32 {
            const std::pair<int, QString> key{ownerPlayer.getPlayerID(), unitId};
            auto it = dailyFuelUpkeepCache.find(key);
            if (it == dailyFuelUpkeepCache.end())
            {
                qint32 baseDaily = 0;
                qint32 stealthDaily = 0;
                if (Interpreter * pInterp = Interpreter::getInstance(); pInterp != nullptr)
                {
                    // Off-map detached terrain lets startOfTurn run fuel upkeep without touching live tiles or probes.
                    if (!scratchFuelTerrain)
                    {
                        scratchFuelTerrain = Terrain::createTerrain(
                            QString(), LIVE_OFF_MAP_PROBE_COORD, LIVE_OFF_MAP_PROBE_COORD, QString(), &map);
                    }
                    Unit fuelProbe(unitId, &ownerPlayer, false, &map);
                    const qint32 maxFuel = fuelProbe.getMaxFuel();
                    if (maxFuel > 0 && scratchFuelTerrain)
                    {
                        fuelProbe.setTerrain(scratchFuelTerrain.get());
                        const QJSValueList args({JsThis::getJsThis(&fuelProbe), GameMap::getMapJsThis(&map)});
                        fuelProbe.setHidden(false);
                        fuelProbe.setFuel(maxFuel);
                        pInterp->doFunction(unitId, QStringLiteral("startOfTurn"), args);
                        baseDaily = std::max<qint32>(0, maxFuel - fuelProbe.getFuel());
                        if (fuelProbe.getActionList().contains(QStringLiteral("ACTION_STEALTH")))
                        {
                            fuelProbe.setHidden(true);
                            fuelProbe.setFuel(maxFuel);
                            pInterp->doFunction(unitId, QStringLiteral("startOfTurn"), args);
                            stealthDaily = std::max<qint32>(0, maxFuel - fuelProbe.getFuel());
                        }
                        else
                        {
                            stealthDaily = baseDaily;
                        }
                        fuelProbe.setTerrain(nullptr);
                    }
                }
                it = dailyFuelUpkeepCache.emplace(key, std::pair{baseDaily, stealthDaily}).first;
            }
            return isStealthed ? it->second.second : it->second.first;
        };
        for (std::size_t ti = 0; ti < input.templates.size() && ti < templateProbes.size(); ++ti)
        {
            auto & tmpl = input.templates[ti];
            if (templateProbes[ti] != nullptr)
                tmpl.maxFuel = std::max<qint32>(0, templateProbes[ti]->getMaxFuel());
            if (tmpl.maxFuel > 0)
            {
                tmpl.dailyFuelBurn = queryUnitDailyFuel(player, tmpl.unitId, false);
                tmpl.hiddenDailyFuelBurn = tmpl.isStealthCapable
                    ? queryUnitDailyFuel(player, tmpl.unitId, true)
                    : tmpl.dailyFuelBurn;
            }
        }
        const auto populateFuelEndangeredUnits = [&](Player & ownerPlayer,
                                                     const std::vector<Unit *> & ownerUnits,
                                                     std::int32_t horizon,
                                                     std::vector<ProductionFuelEndangeredUnit> & outUnits) {
            outUnits.clear();
            if (ownerUnits.empty() || horizon <= 1)
                return;
            struct FuelCand
            {
                Unit * unit{nullptr};
                TilePoint tile{INVALID_TILE};
                QString unitId;
                qint32 fuel{0};
                qint32 baseDaily{0};
                std::int32_t crashDay{UNIFIED_PROD_UNREACHABLE_TURNS};
                MilliFunds liveCap{0};
            };
            struct LiveResupplierSlot
            {
                Unit * unit{nullptr};
                ResupplyCapability cap;
                qint32 remAmmo2{0};
                std::int32_t nextFreeDay{0};
                std::vector<std::pair<TilePoint, std::int32_t>> rationStops;
            };
            struct LiveCarrierSlot
            {
                Unit * unit{nullptr};
                qint32 remFreeSlots{0};
            };
            std::vector<FuelCand> cands;
            std::vector<LiveResupplierSlot> liveResuppliers;
            std::vector<LiveCarrierSlot> liveCarriers;
            for (Unit * pU : ownerUnits)
            {
                if (pU == nullptr || pU->getOwner() != &ownerPlayer || pU->getHp() <= 0.0)
                    continue;
                const QString uId = pU->getUnitID();
                const ResupplyCapability rCap = classifyResupplyActions(pU->getActionList());
                if (rCap.any())
                {
                    const qint32 ammo2 = pU->getAmmo2();
                    if (rCap.areaRation || rCap.singleRepair || ammo2 > 0)
                        liveResuppliers.push_back({pU, rCap, std::max<qint32>(0, ammo2), pU->getHasMoved() ? 1 : 0, {}});
                }
                if (pU->getLoadingPlace() > 0)
                {
                    const qint32 freeSlots = std::max<qint32>(0, pU->getLoadingPlace() - pU->getLoadedUnitCount());
                    if (freeSlots > 0)
                        liveCarriers.push_back({pU, freeSlots});
                }
                if (pU->getMaxFuel() <= 0)
                    continue;
                const qint32 baseDaily = queryUnitDailyFuel(ownerPlayer, uId, pU->getHidden());
                if (baseDaily <= 0)
                    continue;
                const qint32 curFuel = std::max<qint32>(0, pU->getFuel());
                const std::int32_t crashDay = curFuel / baseDaily + 1;
                if (crashDay > horizon)
                    continue;
                const TilePoint uTile{pU->Unit::getX(), pU->Unit::getY()};
                if (!map.onMap(uTile.x, uTile.y))
                    continue;
                const qint32 uCostRaw = ownerPlayer.getCosts(uId, QPoint(uTile.x, uTile.y));
                const MilliFunds uCost = toMilliFunds(std::max<qint32>(0, uCostRaw > 0 ? uCostRaw : pU->getUnitCosts()));
                const MilliFunds liveCap = static_cast<MilliFunds>(std::llround(
                    static_cast<double>(uCost) * (std::max(0.0, static_cast<double>(pU->getHp())) / UNIFIED_PROD_FULL_HP)));
                cands.push_back({pU, uTile, uId, curFuel, baseDaily, crashDay, liveCap});
            }
            if (cands.empty())
                return;
            std::ranges::stable_sort(cands, [](const FuelCand & a, const FuelCand & b) {
                return std::tuple{a.liveCap, -a.crashDay} > std::tuple{b.liveCap, -b.crashDay};
            });
            std::vector<std::pair<TilePoint, Building *>> ownBuildings;
            for (const auto & prop : properties)
            {
                if (prop.ownerId != ownerPlayer.getPlayerID() || !map.onMap(prop.x, prop.y))
                    continue;
                if (Building * pB = map.getTerrain(prop.x, prop.y)->getBuilding();
                    pB != nullptr && pB->getOwner() == &ownerPlayer)
                {
                    ownBuildings.emplace_back(TilePoint{prop.x, prop.y}, pB);
                }
            }
            for (const auto & c : cands)
            {
                const int uCanon = ensurePlayerUnitCanonGrid(ownerPlayer, c.unitId);
                const auto & uFwd = getLiveFwd(uCanon, c.tile);
                const qint32 mp = std::max<qint32>(1, c.unit->getMovementpoints(QPoint(c.tile.x, c.tile.y)));
                bool canSelfRefill = false;
                for (const auto & [bTile, pB] : ownBuildings)
                {
                    if (!pB->canRepair(c.unit, true) || !c.unit->canBeRepaired(QPoint(bTile.x, bTile.y)))
                        continue;
                    const std::int32_t dist = lookupGridCost(uFwd, bTile);
                    if (dist == 0)
                    {
                        canSelfRefill = true;
                        break;
                    }
                    if (dist == std::numeric_limits<std::int32_t>::max())
                        continue;
                    const std::int32_t moveTurns = liveMoveTurnsBetween(uCanon, c.tile, mp, bTile, &uFwd);
                    if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    const qint32 moveFuel = std::max<qint32>(0, dist + c.unit->getMovementFuelCostModifier(dist));
                    const std::int32_t upkeepTurns = c.unit->getHasMoved()
                        ? moveTurns : std::max<std::int32_t>(0, moveTurns - 1);
                    if (c.fuel >= moveFuel + upkeepTurns * c.baseDaily)
                    {
                        canSelfRefill = true;
                        break;
                    }
                }
                if (canSelfRefill)
                    continue;
                bool coveredByLiveCarrier = false;
                for (auto & carSlot : liveCarriers)
                {
                    Unit * pCar = carSlot.unit;
                    if (pCar == c.unit || carSlot.remFreeSlots <= 0)
                        continue;
                    if (!pCar->getTransportUnits().contains(c.unitId))
                        continue;
                    const TilePoint carTile{pCar->Unit::getX(), pCar->Unit::getY()};
                    const std::int32_t dist = lookupGridCost(uFwd, carTile);
                    if (dist == std::numeric_limits<std::int32_t>::max())
                        continue;
                    const std::int32_t moveTurns = liveMoveTurnsBetween(uCanon, c.tile, mp, carTile, &uFwd);
                    if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    const qint32 moveFuel = std::max<qint32>(0, dist + c.unit->getMovementFuelCostModifier(dist));
                    const std::int32_t upkeepTurns = c.unit->getHasMoved()
                        ? moveTurns : std::max<std::int32_t>(0, moveTurns - 1);
                    if (c.fuel >= moveFuel + upkeepTurns * c.baseDaily)
                    {
                        --carSlot.remFreeSlots;
                        coveredByLiveCarrier = true;
                        break;
                    }
                }
                if (coveredByLiveCarrier)
                    continue;
                bool coveredByLiveSupport = false;
                for (auto & supSlot : liveResuppliers)
                {
                    Unit * pSup = supSlot.unit;
                    if (pSup == c.unit)
                        continue;
                    if (supSlot.cap.areaRation)
                    {
                        bool sharedRation = false;
                        for (const auto & [stopTile, stopDay] : supSlot.rationStops)
                        {
                            if (manhattanDistance(stopTile, c.tile) == 1 && stopDay < c.crashDay)
                            {
                                sharedRation = true;
                                break;
                            }
                        }
                        if (sharedRation)
                        {
                            coveredByLiveSupport = true;
                            break;
                        }
                    }
                    const bool needsAmmo2 = !supSlot.cap.areaRation && !supSlot.cap.singleRepair && supSlot.cap.ammo2Supply;
                    if (needsAmmo2 && supSlot.remAmmo2 <= 0)
                        continue;
                    const TilePoint supTile{pSup->Unit::getX(), pSup->Unit::getY()};
                    if (!map.onMap(supTile.x, supTile.y))
                        continue;
                    const qint32 supMp = pSup->getMovementpoints(QPoint(supTile.x, supTile.y));
                    if (supMp <= 0)
                        continue;
                    const int supCanon = ensurePlayerUnitCanonGrid(ownerPlayer, pSup->getUnitID());
                    const auto & supFwd = getLiveFwd(supCanon, supTile);
                    std::int32_t supMoveTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                    TilePoint bestAdj = INVALID_TILE;
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const StepVector step = entryStep(dir);
                        const TilePoint adj{c.tile.x + step.dx, c.tile.y + step.dy};
                        const std::int32_t t = liveMoveTurnsBetween(supCanon, supTile, supMp, adj, &supFwd);
                        if (t < supMoveTurns)
                        {
                            supMoveTurns = t;
                            bestAdj = adj;
                        }
                    }
                    if (supMoveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    const std::int32_t supArriveDay = std::max(supSlot.nextFreeDay, supMoveTurns);
                    if (supArriveDay < c.crashDay)
                    {
                        supSlot.nextFreeDay = supArriveDay + 1;
                        if (needsAmmo2)
                            --supSlot.remAmmo2;
                        if (supSlot.cap.areaRation && bestAdj != INVALID_TILE)
                            supSlot.rationStops.emplace_back(bestAdj, supArriveDay);
                        coveredByLiveSupport = true;
                        break;
                    }
                }
                if (coveredByLiveSupport)
                    continue;
                if (c.liveCap > 0)
                {
                    outUnits.push_back(ProductionFuelEndangeredUnit{
                        .tile = c.tile,
                        .liveCapital = c.liveCap,
                        .crashDay = c.crashDay,
                    });
                }
            }
        };
        std::map<std::int32_t, int> liveEnemyByUnitType;
        std::vector<std::pair<int, Unit *>> liveFriendlyUnits;
        std::map<int, int> kiToFriendlyPassengerIdx;
        MilliFunds expectedRepairDrain = 0;
        MilliFunds expectedWave2RepairDrain = 0;
        double totalMobileCapperHp = 0.0;
        std::int32_t extraGroundScreenBodies = 0;

        for (int ki = 0; ki < static_cast<int>(knowledge.units().size()); ++ki)
        {
            const auto & known = knowledge.units()[static_cast<std::size_t>(ki)];
            if (known.carrier != KnownUnit::NO_CARRIER || known.hpRounded <= 0 || !map.onMap(known.x, known.y))
                continue;
            Unit * pUnit = map.getTerrain(known.x, known.y)->getUnit();
            if (pUnit == nullptr)
                continue;
            const Relation rel = knowledge.relation(known.ownerId);
            if (rel == Relation::Own || rel == Relation::Allied)
            {
                liveFriendlyUnits.emplace_back(ki, pUnit);
                if (rel == Relation::Own)
                {
                    if (pUnit->getHpRounded() < UNIT_HP_STEPS)
                    {
                        if (Building * pRepairBldg = map.getTerrain(known.x, known.y)->getBuilding();
                            pRepairBldg != nullptr && pRepairBldg->getOwner() == &player)
                        {
                            const MilliFunds remRepairWallet = std::max<MilliFunds>(
                                0, input.currentFunds + input.nextTurnIncome - expectedRepairDrain);
                            const qint32 baseRep =
                                queryBuildingRepairBaseSteps(map, *pRepairBldg, buildingRepairBaseCache);
                            qint32 healed1 = 0;
                            expectedRepairDrain += computeRepairStepFromHp(
                                *pRepairBldg, *pUnit, {known.x, known.y}, pUnit->getHpRounded(),
                                remRepairWallet, baseRep, healed1);
                            const qint32 hpAfter1 = pUnit->getHpRounded() + healed1;
                            if (hpAfter1 < UNIT_HP_STEPS)
                            {
                                const MilliFunds remWave2Wallet = std::max<MilliFunds>(
                                    0, input.nextTurnIncome - expectedWave2RepairDrain);
                                qint32 healed2 = 0;
                                expectedWave2RepairDrain += computeRepairStepFromHp(
                                    *pRepairBldg, *pUnit, {known.x, known.y}, hpAfter1,
                                    remWave2Wallet, baseRep, healed2);
                            }
                        }
                    }
                    if (known.canCapture)
                    {
                        ++input.friendlyCapperCount;
                        if (known.canMoveAndFire && known.movementPoints > 0 && !pUnit->getIgnoreUnitCollision())
                            totalMobileCapperHp += std::max(0.0, static_cast<double>(pUnit->getHp()));
                    }
                    else if (!pUnit->getIgnoreUnitCollision() && known.movementPoints > 0 && pUnit->getHp() >= 1.0 &&
                             (known.canMoveAndFire || pUnit->getLoadingPlace() > 0))
                    {
                        const bool isNaval = (pUnit->getUnitType() & GameEnums::UnitType_Naval) != 0;
                        if (isNaval)
                        {
                            if (!known.hasWeapons)
                                ++input.friendlyNavalScreenBodies;
                        }
                        else if (!pUnit->useTerrainDefense() || !known.hasWeapons)
                        {
                            // Mobile non-ignoring blockers (e.g. Air or unarmed transports) exert real unit collision.
                            ++extraGroundScreenBodies;
                            if (!pUnit->useTerrainDefense())
                                ++input.friendlyNavalScreenBodies;
                        }
                    }
                    const qint32 liveLoadPlace = pUnit->getLoadingPlace();
                    const int unitTmplIdx = templateById.contains(known.unitId) ? templateById[known.unitId] : -1;
                    if (liveLoadPlace > 0)
                    {
                        const qint32 loadedCnt = pUnit->getLoadedUnitCount();
                        std::int32_t loadedCapCnt = 0;
                        int loadedCapGrid = -1;
                        std::int32_t loadedCapMove = 0;
                        std::int32_t loadedCapRate = 0;
                        for (qint32 ci = 0; ci < loadedCnt; ++ci)
                        {
                            Unit * pCargo = pUnit->getLoadedUnit(ci);
                            if (pCargo == nullptr || pCargo->getHp() <= 0.0 || !pCargo->canCapture())
                                continue;
                            ++loadedCapCnt;
                            const QPoint cPos(known.x, known.y);
                            const std::int32_t cMv = std::max<std::int32_t>(0, pCargo->getMovementpoints(cPos));
                            const std::int32_t cRate = std::max<std::int32_t>(1, pCargo->getCaptureRate(cPos));
                            if (loadedCapGrid < 0 || cMv > loadedCapMove)
                            {
                                const QString cId = pCargo->getUnitID();
                                const int cTmpl = templateById.contains(cId) ? templateById[cId] : -1;
                                loadedCapGrid = cTmpl >= 0
                                    ? input.templates[static_cast<std::size_t>(cTmpl)].gridId
                                    : ensureInputGrid(player, cId);
                                loadedCapMove = cMv;
                                loadedCapRate = cRate;
                            }
                        }
                        input.friendlyTransports.push_back(ProductionFriendlyTransport{
                            .tile = {known.x, known.y},
                            .templateIndex = unitTmplIdx,
                            .loadingPlace = liveLoadPlace,
                            .loadedCount = loadedCnt,
                            .loadedCapperCount = loadedCapCnt,
                            .loadedCapperGridId = loadedCapGrid,
                            .loadedCapperMove = loadedCapMove,
                            .loadedCapperRate = loadedCapRate,
                        });
                    }
                    else if (known.movementPoints > 0 && (known.canCapture || known.hasWeapons))
                    {
                        int pGridId = unitTmplIdx >= 0 ? input.templates[static_cast<std::size_t>(unitTmplIdx)].gridId : -1;
                        if (pGridId < 0)
                        {
                            pGridId = ensureInputGrid(player, known.unitId);
                            if (!legacyGridByUnitId.contains(known.unitId))
                                legacyGridByUnitId.emplace(known.unitId, nextLegacyGridId++);
                        }
                        const MilliFunds pLiveCap = static_cast<MilliFunds>(std::llround(
                            static_cast<double>(toMilliFunds(std::max<qint32>(0, pUnit->getUnitCosts()))) *
                            (std::max(0.0, static_cast<double>(pUnit->getHp())) / UNIFIED_PROD_FULL_HP)));
                        kiToFriendlyPassengerIdx.emplace(ki, static_cast<int>(input.friendlyPassengers.size()));
                        input.friendlyPassengers.push_back(ProductionFriendlyPassenger{
                            .tile = {known.x, known.y},
                            .gridId = pGridId,
                            .movementPoints = known.movementPoints,
                            .canCapture = known.canCapture,
                            .captureRate = known.canCapture ? std::max<qint32>(1, known.captureRate) : 0,
                            .hasWeapons = known.hasWeapons,
                            .liveCapital = pLiveCap,
                            .templateIndex = unitTmplIdx,
                        });
                    }
                }
                if (known.hasWeapons)
                {
                    const MilliFunds fullUnitCost = toMilliFunds(std::max<qint32>(0, pUnit->getUnitCosts()));
                    const MilliFunds liveCap = static_cast<MilliFunds>(std::llround(
                        static_cast<double>(fullUnitCost) *
                        (std::max(0.0, static_cast<double>(pUnit->getHp())) / UNIFIED_PROD_FULL_HP)));
                    input.totalFriendlyCombatCapital += liveCap;
                    ++input.friendlyCombatUnitCount;
                    if (liveCap > 0)
                    {
                        int fcGridId = -1;
                        if (known.movementPoints > 0)
                        {
                            Player & fOwner = pUnit->getOwner() != nullptr ? *pUnit->getOwner() : player;
                            fcGridId = ensureInputGrid(fOwner, known.unitId);
                        }
                        input.friendlyCombatUnits.push_back(ProductionFriendlyCombatUnit{
                            .tile = {known.x, known.y},
                            .gridId = fcGridId,
                            .movementPoints = known.movementPoints,
                            .minRange = std::max<std::int32_t>(1, known.minRange),
                            .maxRange = std::max<std::int32_t>(1, known.maxRange),
                            .canMoveAndFire = known.canMoveAndFire,
                            .canCapture = known.canCapture,
                            .bypassesGroundDefense = !pUnit->useTerrainDefense(),
                            .ignoresCollision = pUnit->getIgnoreUnitCollision(),
                            .unitType = static_cast<GameEnums::UnitType>(pUnit->getUnitType()),
                            .liveCapital = liveCap,
                            .replacementCost = fullUnitCost,
                            .templateIndex = templateById.contains(known.unitId) ? templateById[known.unitId] : -1,
                        });
                    }
                    // Track ground and naval screen anchors separately so air and naval units never inflate ground screen/choke counts.
                    if (rel == Relation::Own)
                    {
                        if (pUnit->getActionList().contains(QStringLiteral("ACTION_STEALTH")))
                            input.friendlyStealthCapital += liveCap;
                        if ((pUnit->getUnitType() & GameEnums::UnitType_Naval) != 0)
                        {
                            if (known.canMoveAndFire && !known.canCapture)
                            {
                                input.friendlyNavalDirectCapital += liveCap;
                                ++input.friendlyNavalDirectCount;
                            }
                            else if (!known.canMoveAndFire && known.maxRange > 1)
                            {
                                ++input.friendlyNavalIndirectCount;
                            }
                        }
                        else if (known.canMoveAndFire && !known.canCapture && pUnit->useTerrainDefense())
                        {
                            input.friendlyDirectCapital += liveCap;
                            ++input.friendlyDirectVehicleCount;
                        }
                        else if (!known.canMoveAndFire && known.maxRange > 1)
                        {
                            ++input.friendlyIndirectCount;
                            input.friendlyIndirectCapital += liveCap;
                        }
                    }
                }
                continue;
            }
            if (rel != Relation::Enemy)
                continue;
            ProductionEnemyUnit eu;
            eu.knowledgeUnitIndex = ki;
            eu.tile = {known.x, known.y};
            eu.replacementCost = toMilliFunds(std::max<qint32>(0, pUnit->getUnitCosts()));
            eu.hp = isUnitHpHiddenFor(*pUnit, player)
                ? UNIFIED_PROD_FULL_HP
                : std::max(0.0, static_cast<double>(pUnit->getHp()));
            eu.movementPoints = known.movementPoints;
            eu.minRange = std::max<qint32>(1, known.minRange);
            eu.maxRange = std::max<qint32>(1, known.maxRange);
            eu.canMoveAndFire = known.canMoveAndFire;
            eu.canCounterOnRangeAttacks = queryCanCounterOnRangeAttacks(*pUnit);
            eu.canCapture = known.canCapture;
            eu.captureRate = known.canCapture ? std::max<std::int32_t>(0, known.captureRate) : 0;
            eu.unitType = pUnit->getUnitType();
            eu.bypassesGroundScreen = !pUnit->useTerrainDefense();
            eu.ignoresCollision = pUnit->getIgnoreUnitCollision();
            eu.isStealthCapable = pUnit->getActionList().contains(QStringLiteral("ACTION_STEALTH"));
            const QPoint enemyPt(known.x, known.y);
            eu.defenseBonusPct = effectiveUnitDefenseBonusNoTerrain(
                *pUnit, enemyPt, nullptr, enemyPt, false,
                input.terrainDefensePerStarPct, input.hpDefenseReduction);
            if (Terrain * pEnemyTerrain = map.getTerrain(known.x, known.y))
            {
                eu.defenseStars = eu.bypassesGroundScreen
                    ? 0
                    : std::max<qint32>(0, pEnemyTerrain->getDefense(pUnit));
                Building * pEnemyBldg = pEnemyTerrain->getBuilding();
                qint32 effRepairSteps = 0;
                if (pEnemyBldg != nullptr && pEnemyBldg->getOwner() == pUnit->getOwner() &&
                    pEnemyBldg->canRepair(pUnit) && pUnit->canBeRepaired(enemyPt))
                {
                    const qint32 baseRep =
                        queryBuildingRepairBaseSteps(map, *pEnemyBldg, buildingRepairBaseCache);
                    if (baseRep > 0)
                        effRepairSteps = std::max<qint32>(0, baseRep + pUnit->getRepairBonus(enemyPt));
                }
                eu.repairStepsOnTile = static_cast<double>(effRepairSteps);
                eu.repairsOnTile = (effRepairSteps > 0);
            }
            if (pUnit->getOwner() != nullptr && known.movementPoints > 0)
            {
                eu.gridId = ensureInputGrid(*pUnit->getOwner(), known.unitId);
                trackLegacyEnemyGrid(pUnit->getOwner()->getPlayerID(), known.unitId);
            }
            if (!eu.ignoresCollision)
            {
                const MobilityCostGrid & eGrid = (eu.gridId >= 0 && eu.gridId < static_cast<int>(input.grids.size()))
                    ? input.grids[static_cast<std::size_t>(eu.gridId)]
                    : mobilityFields.grid(map, *pUnit->getOwner(), known.unitId);
                std::int32_t adjOpen = 0;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector step = entryStep(dir);
                    const int ax = eu.tile.x + step.dx;
                    const int ay = eu.tile.y + step.dy;
                    if (!eGrid.onGrid(ax, ay))
                        continue;
                    const bool enterable = std::ranges::any_of(ENTRY_DIRECTIONS, [&](EntryDirection d2) {
                        return eGrid.cost(ax, ay, d2) != IMPASSABLE_COST;
                    });
                    if (enterable)
                        ++adjOpen;
                }
                eu.directAttackSlots = std::max<std::int32_t>(1, adjOpen);
            }
            if (known.hasWeapons)
            {
                const MilliFunds liveCap = static_cast<MilliFunds>(std::llround(
                    static_cast<double>(eu.replacementCost) * (eu.hp / UNIFIED_PROD_FULL_HP)));
                input.totalEnemyCombatCapital += liveCap;
                if (eu.bypassesGroundScreen)
                    input.enemyAirCapital += liveCap;
                if (eu.isStealthCapable)
                    input.enemySubCapital += liveCap;
                if (known.canMoveAndFire && !eu.canCapture && !eu.bypassesGroundScreen)
                {
                    if ((eu.unitType & GameEnums::UnitType_Naval) != 0)
                    {
                        input.enemyNavalDirectCapital += liveCap;
                        ++input.enemyNavalDirectCount;
                    }
                    else
                    {
                        input.enemyDirectCapital += liveCap;
                        ++input.enemyDirectCount;
                    }
                }
                ++liveEnemyByUnitType[eu.unitType];
            }
            input.enemies.push_back(eu);
            liveEnemyUnits.push_back(pUnit);
        }
        // Project legally visible enemy transport cargo onto nearest legal shore unload tiles (zero fog cheating).
        const auto projectVisibleTransportCargo = [&](Unit * pTrans, TilePoint transTile, std::int32_t transMovePoints,
                                                      Player & viewer, const std::vector<TilePoint> & viewerTargets,
                                                      ProductionModelInput & dstInput, std::vector<Unit *> & dstUnits,
                                                      const auto & ensureDstGrid, bool trackLegacy,
                                                      bool updateFriendlyTotals) {
            if (pTrans == nullptr || pTrans->getOwner() == nullptr || pTrans->getLoadingPlace() <= 0 ||
                pTrans->getLoadedUnitCount() <= 0 || pTrans->getTransportHidden(&viewer) || liveMapCells == 0)
            {
                return;
            }
            const auto * okByTid = getCargoUnloadOk(pTrans);
            if (okByTid == nullptr)
                return;
            const int trCanon = ensurePlayerUnitCanonGrid(*pTrans->getOwner(), pTrans->getUnitID());
            const auto & trFwd = getLiveFwd(trCanon, transTile);
            if (trFwd.size() < liveMapCells)
                return;
            const std::int32_t stepCost = std::max<std::int32_t>(1, transMovePoints);
            const std::int32_t maxSailTurns = std::max<std::int32_t>(1, dstInput.horizonTurns - 1);
            std::vector<std::tuple<TilePoint, std::int32_t, std::int32_t>> unloadStops;
            for (qint32 y = 0; y < input.height; ++y)
            {
                for (qint32 x = 0; x < input.width; ++x)
                {
                    const std::size_t cIdx = static_cast<std::size_t>(y) * static_cast<std::size_t>(input.width) +
                                             static_cast<std::size_t>(x);
                    if ((*okByTid)[cellTerrainIdx[cIdx]] == 0 || trFwd[cIdx] >= std::numeric_limits<std::int32_t>::max())
                        continue;
                    const std::int32_t rawTurns = liveMoveTurnsBetween(
                        trCanon, transTile, stepCost, TilePoint{x, y}, &trFwd);
                    if (rawTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    const std::int32_t sailTurns = std::max<std::int32_t>(1, rawTurns);
                    if (sailTurns > maxSailTurns)
                        continue;
                    unloadStops.emplace_back(TilePoint{x, y}, sailTurns, trFwd[cIdx]);
                }
            }
            if (unloadStops.empty())
                return;
            std::vector<TilePoint> usedShoreTiles;
            const qint32 loadedCount = pTrans->getLoadedUnitCount();
            for (qint32 ci = 0; ci < loadedCount; ++ci)
            {
                Unit * pCargo = pTrans->getLoadedUnit(ci);
                if (pCargo == nullptr || pCargo->getOwner() == nullptr || pCargo->getHp() <= 0.0)
                    continue;
                Player & cOwner = *pCargo->getOwner();
                const QString cId = pCargo->getUnitID();
                const int cCanon = ensurePlayerUnitCanonGrid(cOwner, cId);
                const MobilityCostGrid & cGrid = *canonGrids[static_cast<std::size_t>(cCanon)];
                const std::int32_t cargoMp = std::max<std::int32_t>(
                    1, pCargo->getMovementpoints(QPoint(transTile.x, transTile.y)));
                std::vector<std::int32_t> revToTargets;
                if (!viewerTargets.empty())
                    revToTargets = buildReverseTurnSteppedTurns(cGrid, viewerTargets, 0, 0, cargoMp);
                TilePoint bestTile = INVALID_TILE;
                std::int32_t bestTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                std::int32_t bestTargetTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                std::int32_t bestSailCost = std::numeric_limits<std::int32_t>::max();
                for (const auto & [stopTile, turns, sailCost] : unloadStops)
                {
                    // Mirror ACTION_UNLOAD.js:58: passenger must be able to stand on the carrier's unload tile.
                    if (pCargo->getBaseMovementCosts(stopTile.x, stopTile.y, stopTile.x, stopTile.y, false) <= 0)
                        continue;
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const StepVector st = entryStep(dir);
                        const int ux = stopTile.x + st.dx;
                        const int uy = stopTile.y + st.dy;
                        if (!cGrid.onGrid(ux, uy) || !map.onMap(ux, uy))
                            continue;
                        Terrain * pUt = map.getTerrain(ux, uy);
                        if (pUt == nullptr)
                            continue;
                        if (Unit * pOcc = pUt->getUnit(); pOcc != nullptr && pOcc != pTrans)
                            continue;
                        // Mirror ACTION_UNLOAD.js:68: passenger must legally step from carrier's tile into landing tile.
                        if (pCargo->getBaseMovementCosts(ux, uy, stopTile.x, stopTile.y, false) <= 0)
                            continue;
                        const TilePoint cand{ux, uy};
                        if (std::ranges::find(usedShoreTiles, cand) != usedShoreTiles.end())
                            continue;
                        std::int32_t targetTurns = 0;
                        if (!revToTargets.empty())
                        {
                            const std::size_t candIdx =
                                static_cast<std::size_t>(uy) * static_cast<std::size_t>(input.width) +
                                static_cast<std::size_t>(ux);
                            targetTurns = candIdx < revToTargets.size()
                                ? revToTargets[candIdx] : UNIFIED_PROD_UNREACHABLE_TURNS;
                        }
                        const auto candKey = std::tuple{turns, targetTurns, sailCost, uy, ux};
                        const auto bestKey = std::tuple{bestTurns, bestTargetTurns, bestSailCost, bestTile.y, bestTile.x};
                        if (bestTile == INVALID_TILE || candKey < bestKey)
                        {
                            bestTile = cand;
                            bestTurns = turns;
                            bestTargetTurns = targetTurns;
                            bestSailCost = sailCost;
                        }
                    }
                }
                if (bestTile == INVALID_TILE)
                    continue;
                usedShoreTiles.push_back(bestTile);
                const QPoint uPt(bestTile.x, bestTile.y);
                ProductionEnemyUnit ceu;
                ceu.knowledgeUnitIndex = NO_UNIT;
                ceu.tile = bestTile;
                const qint32 cCost = cOwner.getCosts(cId, uPt);
                ceu.replacementCost = toMilliFunds(std::max<qint32>(0, cCost > 0 ? cCost : pCargo->getUnitCosts()));
                ceu.hp = isUnitHpHiddenFor(*pCargo, viewer)
                    ? UNIFIED_PROD_FULL_HP
                    : std::max(0.0, static_cast<double>(pCargo->getHp()));
                ceu.movementPoints = std::max<qint32>(0, pCargo->getMovementpoints(uPt));
                ceu.minRange = std::max<qint32>(1, pCargo->getMinRange(uPt));
                ceu.maxRange = std::max<qint32>(1, pCargo->getMaxRange(uPt));
                ceu.canMoveAndFire = pCargo->canMoveAndFire(uPt);
                ceu.canCounterOnRangeAttacks = queryCanCounterOnRangeAttacks(*pCargo);
                ceu.canCapture = pCargo->canCapture();
                ceu.captureRate = ceu.canCapture ? std::max<std::int32_t>(0, pCargo->getCaptureRate(uPt)) : 0;
                ceu.unitType = pCargo->getUnitType();
                ceu.spawnDelayTurns = bestTurns;
                ceu.bypassesGroundScreen = !pCargo->useTerrainDefense();
                ceu.ignoresCollision = pCargo->getIgnoreUnitCollision();
                ceu.isStealthCapable = pCargo->getActionList().contains(QStringLiteral("ACTION_STEALTH"));
                ceu.isProjected = false;
                ceu.repairsOnTile = false;
                ceu.defenseBonusPct = effectiveUnitDefenseBonusNoTerrain(
                    *pCargo, uPt, nullptr, uPt, false,
                    dstInput.terrainDefensePerStarPct, dstInput.hpDefenseReduction);
                if (Terrain * pCt = map.getTerrain(bestTile.x, bestTile.y))
                    ceu.defenseStars = ceu.bypassesGroundScreen ? 0 : std::max<qint32>(0, pCt->getDefense(pCargo));
                if (ceu.movementPoints > 0)
                {
                    ceu.gridId = ensureDstGrid(cOwner, cId);
                    if (trackLegacy)
                        trackLegacyEnemyGrid(cOwner.getPlayerID(), cId);
                }
                if (!ceu.ignoresCollision)
                {
                    std::int32_t adjOpen = 0;
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const StepVector st = entryStep(dir);
                        const int ax = bestTile.x + st.dx;
                        const int ay = bestTile.y + st.dy;
                        if (!cGrid.onGrid(ax, ay))
                            continue;
                        const bool enterable = std::ranges::any_of(ENTRY_DIRECTIONS, [&](EntryDirection d2) {
                            return cGrid.cost(ax, ay, d2) != IMPASSABLE_COST;
                        });
                        if (enterable)
                            ++adjOpen;
                    }
                    ceu.directAttackSlots = std::max<std::int32_t>(1, adjOpen);
                }
                if (pCargo->hasWeapons())
                {
                    const MilliFunds liveCap = static_cast<MilliFunds>(std::llround(
                        static_cast<double>(ceu.replacementCost) * (ceu.hp / UNIFIED_PROD_FULL_HP)));
                    dstInput.totalEnemyCombatCapital += liveCap;
                    if (ceu.bypassesGroundScreen)
                        dstInput.enemyAirCapital += liveCap;
                    if (ceu.isStealthCapable)
                        dstInput.enemySubCapital += liveCap;
                    if (ceu.canMoveAndFire && !ceu.canCapture && !ceu.bypassesGroundScreen)
                    {
                        if (updateFriendlyTotals && (ceu.unitType & GameEnums::UnitType_Naval) != 0)
                        {
                            dstInput.enemyNavalDirectCapital += liveCap;
                            ++dstInput.enemyNavalDirectCount;
                        }
                        else
                        {
                            dstInput.enemyDirectCapital += liveCap;
                            ++dstInput.enemyDirectCount;
                        }
                    }
                    if (updateFriendlyTotals)
                        ++liveEnemyByUnitType[ceu.unitType];
                }
                dstInput.enemies.push_back(ceu);
                dstUnits.push_back(pCargo);
            }
        };
        const std::size_t baseLiveEnemyCount = input.enemies.size();
        for (std::size_t ei = 0; ei < baseLiveEnemyCount; ++ei)
        {
            projectVisibleTransportCargo(
                liveEnemyUnits[ei], input.enemies[ei].tile, input.enemies[ei].movementPoints,
                player, ourHomeTargets, input, liveEnemyUnits, ensureInputGrid, true, true);
        }
        input.nextTurnRepairBill = std::min<MilliFunds>(input.currentFunds + input.nextTurnIncome, expectedRepairDrain);
        input.wave2RepairBill = std::min<MilliFunds>(input.nextTurnIncome, expectedWave2RepairDrain);
        {
            std::vector<Unit *> ownLiveUnits;
            ownLiveUnits.reserve(liveFriendlyUnits.size());
            for (const auto & [ki, pU] : liveFriendlyUnits)
            {
                (void)ki;
                if (pU != nullptr && pU->getOwner() == &player)
                    ownLiveUnits.push_back(pU);
            }
            populateFuelEndangeredUnits(player, ownLiveUnits, input.horizonTurns, input.fuelEndangeredUnits);
        }

        // Proven horizon mission accomplishment: bound each opposing unit's operational cost by what it can physically accomplish within H.
        const auto adjustOperationalCostsForSide = [&](ProductionModelInput & dstInput,
                                                       std::span<Unit * const> dstUnits,
                                                       Player & viewer,
                                                       std::span<Unit * const> viewerLiveUnits,
                                                       const auto & getViewerTemplateProbe) {
            const std::int32_t H = std::max<std::int32_t>(1, dstInput.horizonTurns);
            if (dstInput.enemies.empty() || liveMapCells == 0)
                return;
            std::vector<TilePoint> siloRocketTiles;
            std::vector<std::pair<TilePoint, Building *>> allBuildings;
            for (qint32 y = 0; y < input.height; ++y)
            {
                for (qint32 x = 0; x < input.width; ++x)
                {
                    Terrain * pT = map.getTerrain(x, y);
                    Building * pB = pT != nullptr ? pT->getBuilding() : nullptr;
                    if (pB == nullptr)
                        continue;
                    allBuildings.emplace_back(TilePoint{x, y}, pB);
                    if (pB->getBuildingID() == QLatin1String(SILO_ROCKET_BUILDING_ID))
                        siloRocketTiles.push_back(TilePoint{x, y});
                }
            }
            std::vector<TilePoint> viewerSiteTiles;
            for (const auto & s : dstInput.sites)
            {
                if (s.owner == OwnerSign::Ours && s.tile != INVALID_TILE)
                    viewerSiteTiles.push_back(s.tile);
            }
            std::vector<Unit *> viewerBuildableProbes;
            for (std::size_t ti = 0; ti < dstInput.templates.size(); ++ti)
            {
                Unit * pProbe = getViewerTemplateProbe(ti);
                if (pProbe == nullptr)
                    continue;
                const bool builtByViewer = std::ranges::any_of(dstInput.sites, [&](const auto & s) {
                    return s.owner == OwnerSign::Ours &&
                           std::ranges::find(s.buildableTemplateIndices, static_cast<int>(ti)) !=
                               s.buildableTemplateIndices.end();
                });
                if (builtByViewer)
                    viewerBuildableProbes.push_back(pProbe);
            }
            const auto canBoardFriendlyTransportWithin = [&](Unit * pPass, TilePoint passTile, std::int32_t passMp,
                                                             int passCanon, Player & uOwner) -> bool {
                if (passMp <= 0)
                    return false;
                const QString pId = pPass->getUnitID();
                const auto & pFwd = getLiveFwd(passCanon, passTile);
                for (std::size_t ti = 0; ti < dstInput.enemies.size() && ti < dstUnits.size(); ++ti)
                {
                    Unit * pTr = dstUnits[ti];
                    const auto & trEu = dstInput.enemies[ti];
                    if (pTr == nullptr || pTr == pPass || trEu.isProjected || trEu.hp <= 0.0 ||
                        pTr->getOwner() != &uOwner || pTr->getLoadingPlace() <= pTr->getLoadedUnitCount() ||
                        trEu.movementPoints <= 0 || !pTr->getTransportUnits().contains(pId))
                    {
                        continue;
                    }
                    const int trCanon = ensurePlayerUnitCanonGrid(uOwner, pTr->getUnitID());
                    const auto & trFwd = getLiveFwd(trCanon, trEu.tile);
                    for (std::size_t cell = 0; cell < liveMapCells; ++cell)
                    {
                        if (cell >= pFwd.size() || cell >= trFwd.size() ||
                            pFwd[cell] >= std::numeric_limits<std::int32_t>::max() ||
                            trFwd[cell] >= std::numeric_limits<std::int32_t>::max())
                        {
                            continue;
                        }
                        const TilePoint meet{static_cast<qint32>(cell % static_cast<std::size_t>(input.width)),
                                             static_cast<qint32>(cell / static_cast<std::size_t>(input.width))};
                        const std::int32_t pT = liveMoveTurnsBetween(passCanon, passTile, passMp, meet, &pFwd);
                        const std::int32_t trT = liveMoveTurnsBetween(trCanon, trEu.tile, trEu.movementPoints, meet, &trFwd);
                        if (pT < H && trT < H && std::max(pT, trT) < H)
                            return true;
                    }
                }
                return false;
            };

            for (std::size_t ei = 0; ei < dstInput.enemies.size() && ei < dstUnits.size(); ++ei)
            {
                auto & eu = dstInput.enemies[ei];
                Unit * pU = dstUnits[ei];
                if (pU == nullptr || eu.isProjected || eu.hp <= 0.0 || eu.replacementCost <= 0 ||
                    eu.tile == INVALID_TILE || pU->getOwner() == nullptr)
                {
                    continue;
                }
                Player & uOwner = *pU->getOwner();
                const MilliFunds rawCost = eu.replacementCost;
                if (pU->getLoadingPlace() > 0 && pU->getLoadedUnitCount() > 0 && !pU->getTransportHidden(&viewer))
                    continue;

                MilliFunds effCost = rawCost;
                if (!pU->hasWeapons() && !eu.canCapture)
                {
                    MilliFunds missionGoal = 0;
                    const int trCanon = eu.movementPoints > 0
                        ? ensurePlayerUnitCanonGrid(uOwner, pU->getUnitID()) : -1;
                    const auto * trFwdPtr = trCanon >= 0 ? &getLiveFwd(trCanon, eu.tile) : nullptr;
                    const ResupplyCapability rCap = classifyResupplyActions(pU->getActionList());
                    if (rCap.any() && trCanon >= 0)
                    {
                        for (std::size_t ai = 0; ai < dstInput.enemies.size() && ai < dstUnits.size(); ++ai)
                        {
                            Unit * pAlly = dstUnits[ai];
                            const auto & aEu = dstInput.enemies[ai];
                            if (pAlly == nullptr || pAlly == pU || aEu.isProjected || aEu.hp <= 0.0 ||
                                pAlly->getOwner() != &uOwner)
                            {
                                continue;
                            }
                            const bool damaged = rCap.singleRepair && pAlly->getHpRounded() < UNIT_HP_STEPS;
                            const bool lowFuel = pAlly->getMaxFuel() > 0 && pAlly->getFuel() * 2 <= pAlly->getMaxFuel();
                            const bool lowAmmo = (pAlly->getMaxAmmo1() > 0 && pAlly->getAmmo1() <= 1) ||
                                                 (pAlly->getMaxAmmo2() > 0 && pAlly->getAmmo2() <= 1);
                            if (!damaged && !lowFuel && !lowAmmo)
                                continue;
                            for (const EntryDirection dir : ENTRY_DIRECTIONS)
                            {
                                const StepVector sv = entryStep(dir);
                                const TilePoint adj{aEu.tile.x + sv.dx, aEu.tile.y + sv.dy};
                                if (liveMoveTurnsBetween(trCanon, eu.tile, eu.movementPoints, adj, trFwdPtr) < H)
                                {
                                    missionGoal = rawCost;
                                    break;
                                }
                            }
                            if (missionGoal >= rawCost)
                                break;
                        }
                    }
                    if (missionGoal < rawCost && pU->getLoadingPlace() > 0 && trCanon >= 0 && trFwdPtr != nullptr)
                    {
                        const QStringList allowed = pU->getTransportUnits();
                        bool hasCapperSource = false;
                        bool hasCombatSource = false;
                        MilliFunds combatPassengerCap = 0;
                        // Check live compatible passengers of uOwner that can reach a mutually reachable load tile.
                        for (std::size_t pi = 0; pi < dstInput.enemies.size() && pi < dstUnits.size(); ++pi)
                        {
                            Unit * pPass = dstUnits[pi];
                            const auto & pEu = dstInput.enemies[pi];
                            if (pPass == nullptr || pPass == pU || pEu.isProjected || pEu.hp <= 0.0 ||
                                pPass->getOwner() != &uOwner || pEu.movementPoints <= 0 ||
                                (!pEu.canCapture && !pPass->hasWeapons()) || !allowed.contains(pPass->getUnitID()))
                            {
                                continue;
                            }
                            const int pCanon = ensurePlayerUnitCanonGrid(uOwner, pPass->getUnitID());
                            const auto & pFwd = getLiveFwd(pCanon, pEu.tile);
                            bool canMeet = false;
                            for (std::size_t cell = 0; cell < liveMapCells; ++cell)
                            {
                                if (cell >= trFwdPtr->size() || cell >= pFwd.size() ||
                                    (*trFwdPtr)[cell] >= std::numeric_limits<std::int32_t>::max() ||
                                    pFwd[cell] >= std::numeric_limits<std::int32_t>::max())
                                {
                                    continue;
                                }
                                const TilePoint meet{static_cast<qint32>(cell % static_cast<std::size_t>(input.width)),
                                                     static_cast<qint32>(cell / static_cast<std::size_t>(input.width))};
                                const std::int32_t trT = liveMoveTurnsBetween(
                                    trCanon, eu.tile, eu.movementPoints, meet, trFwdPtr);
                                const std::int32_t pT = liveMoveTurnsBetween(
                                    pCanon, pEu.tile, pEu.movementPoints, meet, &pFwd);
                                if (trT < H && pT < H && std::max(trT, pT) < H - 1)
                                {
                                    canMeet = true;
                                    break;
                                }
                            }
                            if (canMeet)
                            {
                                if (pEu.canCapture)
                                    hasCapperSource = true;
                                if (pPass->hasWeapons())
                                {
                                    hasCombatSource = true;
                                    combatPassengerCap += static_cast<MilliFunds>(std::llround(
                                        static_cast<double>(pEu.replacementCost) * (pEu.hp / UNIFIED_PROD_FULL_HP)));
                                }
                            }
                        }
                        // Check owned production buildings of uOwner that can spawn a compatible passenger near tr's reach.
                        if (!hasCapperSource || !hasCombatSource)
                        {
                            for (const auto & [bTile, pB] : allBuildings)
                            {
                                if (pB->getOwner() != &uOwner || !pB->isProductionBuilding())
                                    continue;
                                const QStringList bList = pB->getConstructionList();
                                for (const QString & uId : bList)
                                {
                                    if (!allowed.contains(uId))
                                        continue;
                                    Unit & probe = getEnemyProbe(uOwner, uId);
                                    if (!probe.canCapture() && !probe.hasWeapons())
                                        continue;
                                    const int pCanon = ensurePlayerUnitCanonGrid(uOwner, uId);
                                    const qint32 pMp = std::max<qint32>(1, probe.getMovementpoints(QPoint(bTile.x, bTile.y)));
                                    const auto & pFwd = getLiveFwd(pCanon, bTile);
                                    bool canMeet = false;
                                    for (std::size_t cell = 0; cell < liveMapCells; ++cell)
                                    {
                                        if (cell >= trFwdPtr->size() || cell >= pFwd.size() ||
                                            (*trFwdPtr)[cell] >= std::numeric_limits<std::int32_t>::max() ||
                                            pFwd[cell] >= std::numeric_limits<std::int32_t>::max())
                                        {
                                            continue;
                                        }
                                        const TilePoint meet{static_cast<qint32>(cell % static_cast<std::size_t>(input.width)),
                                                             static_cast<qint32>(cell / static_cast<std::size_t>(input.width))};
                                        const std::int32_t trT = liveMoveTurnsBetween(
                                            trCanon, eu.tile, eu.movementPoints, meet, trFwdPtr);
                                        const std::int32_t pT = liveMoveTurnsBetween(pCanon, bTile, pMp, meet, &pFwd);
                                        if (trT < H && pT + 1 < H && std::max(trT, pT + 1) < H - 1)
                                        {
                                            canMeet = true;
                                            break;
                                        }
                                    }
                                    if (canMeet)
                                    {
                                        if (probe.canCapture())
                                            hasCapperSource = true;
                                        if (probe.hasWeapons())
                                        {
                                            hasCombatSource = true;
                                            combatPassengerCap = std::max(
                                                combatPassengerCap, toMilliFunds(std::max<qint32>(0, probe.getUnitCosts())));
                                        }
                                    }
                                }
                            }
                        }
                        if (hasCapperSource || hasCombatSource)
                        {
                            // Check if any hostile/neutral capturable property, silo, or opposing unit exists.
                            bool hasUnownedPropOrSilo = !siloRocketTiles.empty();
                            if (!hasUnownedPropOrSilo)
                            {
                                for (const auto & prop : properties)
                                {
                                    if (!prop.capturable)
                                        continue;
                                    if (prop.ownerId != uOwner.getPlayerID() &&
                                        (prop.ownerId < 0 || uOwner.isEnemy(map.getPlayer(prop.ownerId))))
                                    {
                                        hasUnownedPropOrSilo = true;
                                        break;
                                    }
                                }
                            }
                            if (hasCapperSource && hasUnownedPropOrSilo)
                                missionGoal = rawCost;
                            else if (hasCombatSource && (!viewerLiveUnits.empty() || !viewerSiteTiles.empty()))
                                missionGoal = std::max(missionGoal, std::min(rawCost, combatPassengerCap));
                        }
                    }
                    effCost = std::min(rawCost, missionGoal);
                }
                else
                {
                    bool hasValidMission = false;
                    double combatScale = 1.0;
                    const int uCanon = eu.movementPoints > 0
                        ? ensurePlayerUnitCanonGrid(uOwner, pU->getUnitID()) : -1;
                    const auto * uFwdPtr = uCanon >= 0 ? &getLiveFwd(uCanon, eu.tile) : nullptr;
                    if (eu.canCapture)
                    {
                        if (pU->getCapturePoints() > 0)
                        {
                            hasValidMission = true;
                        }
                        else if (uCanon >= 0)
                        {
                            for (const auto & prop : properties)
                            {
                                if (!prop.capturable)
                                    continue;
                                if (prop.ownerId == uOwner.getPlayerID())
                                    continue;
                                if (prop.ownerId >= 0 && !uOwner.isEnemy(map.getPlayer(prop.ownerId)))
                                    continue;
                                if (liveMoveTurnsBetween(
                                        uCanon, eu.tile, eu.movementPoints, {prop.x, prop.y}, uFwdPtr) < H)
                                {
                                    hasValidMission = true;
                                    break;
                                }
                            }
                            if (!hasValidMission)
                            {
                                for (const TilePoint sTile : siloRocketTiles)
                                {
                                    if (liveMoveTurnsBetween(uCanon, eu.tile, eu.movementPoints, sTile, uFwdPtr) < H)
                                    {
                                        hasValidMission = true;
                                        break;
                                    }
                                }
                            }
                            if (!hasValidMission &&
                                canBoardFriendlyTransportWithin(pU, eu.tile, eu.movementPoints, uCanon, uOwner))
                            {
                                hasValidMission = true;
                            }
                        }
                    }
                    if (!hasValidMission && pU->hasWeapons())
                    {
                        bool anyDomainTarget = false;
                        for (Unit * pV : viewerLiveUnits)
                        {
                            if (pV == nullptr || pV->getHp() <= 0.0)
                                continue;
                            if (oracle.baseDamageAgainst(*pU, *pV, eu.minRange, eu.minRange, eu.maxRange) > 0.0)
                            {
                                anyDomainTarget = true;
                                break;
                            }
                        }
                        if (!anyDomainTarget)
                        {
                            for (Unit * pProbe : viewerBuildableProbes)
                            {
                                if (oracle.baseDamageAgainst(*pU, *pProbe, eu.minRange, eu.minRange, eu.maxRange) > 0.0)
                                {
                                    anyDomainTarget = true;
                                    break;
                                }
                            }
                        }
                        if (anyDomainTarget)
                        {
                            for (Unit * pV : viewerLiveUnits)
                            {
                                if (pV == nullptr || pV->getHp() <= 0.0)
                                    continue;
                                if (oracle.baseDamageAgainst(*pU, *pV, eu.minRange, eu.minRange, eu.maxRange) <= 0.0)
                                    continue;
                                const TilePoint vTile{pV->Unit::getX(), pV->Unit::getY()};
                                if (minTurnsToStrikeTile(
                                        uFwdPtr, eu.tile, eu.movementPoints, eu.canMoveAndFire,
                                        eu.minRange, eu.maxRange, vTile) <= H)
                                {
                                    hasValidMission = true;
                                    break;
                                }
                            }
                            if (!hasValidMission)
                            {
                                for (const TilePoint sTile : viewerSiteTiles)
                                {
                                    if (minTurnsToStrikeTile(
                                            uFwdPtr, eu.tile, eu.movementPoints, eu.canMoveAndFire,
                                            eu.minRange, eu.maxRange, sTile) <= H)
                                    {
                                        hasValidMission = true;
                                        break;
                                    }
                                }
                            }
                            if (!hasValidMission && uCanon >= 0 &&
                                canBoardFriendlyTransportWithin(pU, eu.tile, eu.movementPoints, uCanon, uOwner))
                            {
                                hasValidMission = true;
                            }
                        }
                        if (hasValidMission && !eu.canCapture)
                        {
                            const bool hasW1 = !pU->getWeapon1ID().isEmpty();
                            const bool hasW2 = !pU->getWeapon2ID().isEmpty();
                            const bool w1Usable = hasW1 && (pU->getMaxAmmo1() <= 0 || pU->getAmmo1() > 0);
                            const bool w2Usable = hasW2 && (pU->getMaxAmmo2() <= 0 || pU->getAmmo2() > 0);
                            if (!w1Usable && !w2Usable)
                            {
                                std::int32_t resupplyTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                                if (uCanon >= 0)
                                {
                                    for (const auto & [bTile, pB] : allBuildings)
                                    {
                                        if (pB->getOwner() != &uOwner || !pB->canRepair(pU, true))
                                            continue;
                                        resupplyTurns = std::min(
                                            resupplyTurns,
                                            liveMoveTurnsBetween(uCanon, eu.tile, eu.movementPoints, bTile, uFwdPtr));
                                    }
                                }
                                for (std::size_t ai = 0; ai < dstInput.enemies.size() && ai < dstUnits.size(); ++ai)
                                {
                                    Unit * pAlly = dstUnits[ai];
                                    const auto & aEu = dstInput.enemies[ai];
                                    if (pAlly == nullptr || pAlly == pU || aEu.isProjected || aEu.hp <= 0.0 ||
                                        pAlly->getOwner() != &uOwner || aEu.movementPoints <= 0)
                                    {
                                        continue;
                                    }
                                    const ResupplyCapability aCap = classifyResupplyActions(pAlly->getActionList());
                                    if (!aCap.any())
                                        continue;
                                    const int aCanon = ensurePlayerUnitCanonGrid(uOwner, pAlly->getUnitID());
                                    const auto & aFwd = getLiveFwd(aCanon, aEu.tile);
                                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                                    {
                                        const StepVector sv = entryStep(dir);
                                        const TilePoint adj{eu.tile.x + sv.dx, eu.tile.y + sv.dy};
                                        resupplyTurns = std::min(
                                            resupplyTurns,
                                            liveMoveTurnsBetween(aCanon, aEu.tile, aEu.movementPoints, adj, &aFwd));
                                    }
                                }
                                combatScale = resupplyTurns >= H
                                    ? 0.0
                                    : (static_cast<double>(H - resupplyTurns) / static_cast<double>(H));
                            }
                        }
                    }
                    effCost = hasValidMission
                        ? static_cast<MilliFunds>(std::llround(static_cast<double>(rawCost) * combatScale))
                        : 0;
                }
                if (effCost < rawCost)
                {
                    const MilliFunds oldLiveCap = static_cast<MilliFunds>(std::llround(
                        static_cast<double>(rawCost) * (eu.hp / UNIFIED_PROD_FULL_HP)));
                    const MilliFunds newLiveCap = static_cast<MilliFunds>(std::llround(
                        static_cast<double>(effCost) * (eu.hp / UNIFIED_PROD_FULL_HP)));
                    const MilliFunds deltaCap = std::max<MilliFunds>(0, oldLiveCap - newLiveCap);
                    eu.replacementCost = effCost;
                    if (pU->hasWeapons() && deltaCap > 0)
                    {
                        dstInput.totalEnemyCombatCapital = std::max<MilliFunds>(0, dstInput.totalEnemyCombatCapital - deltaCap);
                        if (eu.bypassesGroundScreen)
                            dstInput.enemyAirCapital = std::max<MilliFunds>(0, dstInput.enemyAirCapital - deltaCap);
                        if (eu.isStealthCapable)
                            dstInput.enemySubCapital = std::max<MilliFunds>(0, dstInput.enemySubCapital - deltaCap);
                        if (eu.canMoveAndFire && !eu.canCapture && !eu.bypassesGroundScreen)
                        {
                            if ((eu.unitType & GameEnums::UnitType_Naval) != 0)
                                dstInput.enemyNavalDirectCapital = std::max<MilliFunds>(0, dstInput.enemyNavalDirectCapital - deltaCap);
                            else
                                dstInput.enemyDirectCapital = std::max<MilliFunds>(0, dstInput.enemyDirectCapital - deltaCap);
                        }
                    }
                }
            }
        };

        // Measure exact per-domain Dinic vertex-cut corridor width symmetrically for land and naval fronts.
        const auto measureDomainCorridorWidths = [&](ProductionModelInput & dstInp,
                                                     const std::vector<int> * pSiteOwners,
                                                     const std::vector<Unit *> * pEnemyUnits,
                                                     std::size_t liveCnt) {
            if (dstInp.width <= 0 || dstInp.height <= 0 || (dstInp.width == 1 && dstInp.height == 1))
                return;
            const auto measureOneDomain = [&](bool navalDomain) -> std::int32_t {
                const auto tmplInDomain = [&](const ProductionUnitTemplate & t) {
                    const bool isNaval = (t.unitType & GameEnums::UnitType_Naval) != 0;
                    return navalDomain ? isNaval : (!t.bypassesGroundDefense && !isNaval);
                };
                const MobilityCostGrid * pChokeGrid = nullptr;
                for (const auto & tmpl : dstInp.templates)
                {
                    if (tmpl.hasWeapons && tmpl.canMoveAndFire && !tmpl.canCapture && tmplInDomain(tmpl) &&
                        tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(dstInp.grids.size()))
                    {
                        pChokeGrid = &dstInp.grids[static_cast<std::size_t>(tmpl.gridId)];
                        break;
                    }
                }
                if (pChokeGrid == nullptr)
                {
                    for (const auto & tmpl : dstInp.templates)
                    {
                        if (tmplInDomain(tmpl) && tmpl.gridId >= 0 &&
                            tmpl.gridId < static_cast<int>(dstInp.grids.size()))
                        {
                            pChokeGrid = &dstInp.grids[static_cast<std::size_t>(tmpl.gridId)];
                            break;
                        }
                    }
                }
                if (pChokeGrid == nullptr)
                {
                    for (const auto & eu : dstInp.enemies)
                    {
                        const bool isNaval = (eu.unitType & GameEnums::UnitType_Naval) != 0;
                        if (eu.hp > 0.0 && !eu.ignoresCollision &&
                            (navalDomain ? isNaval : (!eu.bypassesGroundScreen && !isNaval)) &&
                            eu.gridId >= 0 && eu.gridId < static_cast<int>(dstInp.grids.size()))
                        {
                            pChokeGrid = &dstInp.grids[static_cast<std::size_t>(eu.gridId)];
                            break;
                        }
                    }
                }
                if (pChokeGrid == nullptr)
                    return 0;
                const auto isDomainSite = [&](const UnifiedProductionSite & s) {
                    return std::ranges::any_of(s.buildableTemplateIndices, [&](int ti) {
                        return ti >= 0 && ti < static_cast<int>(dstInp.templates.size()) &&
                            tmplInDomain(dstInp.templates[static_cast<std::size_t>(ti)]);
                    });
                };
                std::vector<TilePoint> sourceTiles;
                for (const auto & s : dstInp.sites)
                {
                    if (s.owner == OwnerSign::Ours && isDomainSite(s) && s.tile != INVALID_TILE)
                        sourceTiles.push_back(s.tile);
                }
                if (sourceTiles.empty())
                {
                    for (const auto & fu : dstInp.friendlyCombatUnits)
                    {
                        const bool isNaval = (fu.unitType & GameEnums::UnitType_Naval) != 0;
                        if (fu.liveCapital > 0 && fu.tile != INVALID_TILE &&
                            (navalDomain ? isNaval : (!fu.bypassesGroundDefense && !isNaval)))
                        {
                            sourceTiles.push_back(fu.tile);
                        }
                    }
                }
                if (sourceTiles.empty())
                    return 0;
                std::vector<int> hostileOwners;
                const auto addOwner = [&](int oid) {
                    if (oid != NO_OWNER && std::ranges::find(hostileOwners, oid) == hostileOwners.end())
                        hostileOwners.push_back(oid);
                };
                if (pSiteOwners != nullptr)
                {
                    for (std::size_t si = 0; si < dstInp.sites.size() && si < pSiteOwners->size(); ++si)
                    {
                        if (dstInp.sites[si].owner == OwnerSign::Enemy && isDomainSite(dstInp.sites[si]))
                            addOwner((*pSiteOwners)[si]);
                    }
                }
                else
                {
                    for (const auto & site : dstInp.sites)
                    {
                        if (site.owner == OwnerSign::Enemy && isDomainSite(site) && site.tile != INVALID_TILE)
                        {
                            addOwner(0);
                            break;
                        }
                    }
                }
                if (pEnemyUnits != nullptr)
                {
                    for (std::size_t ei = 0; ei < liveCnt && ei < dstInp.enemies.size() && ei < pEnemyUnits->size(); ++ei)
                    {
                        const auto & eu = dstInp.enemies[ei];
                        const bool isNaval = (eu.unitType & GameEnums::UnitType_Naval) != 0;
                        Unit * pU = (*pEnemyUnits)[ei];
                        if (eu.hp > 0.0 && !eu.ignoresCollision &&
                            (navalDomain ? isNaval : (!eu.bypassesGroundScreen && !isNaval)) &&
                            eu.tile != INVALID_TILE && pU != nullptr && pU->getOwner() != nullptr)
                        {
                            addOwner(pU->getOwner()->getPlayerID());
                        }
                    }
                }
                std::int32_t bestWidth = 0;
                for (const int targetOwner : hostileOwners)
                {
                    std::vector<TilePoint> sinkTiles;
                    if (pSiteOwners != nullptr)
                    {
                        for (std::size_t si = 0; si < dstInp.sites.size() && si < pSiteOwners->size(); ++si)
                        {
                            if (dstInp.sites[si].owner == OwnerSign::Enemy && (*pSiteOwners)[si] == targetOwner &&
                                isDomainSite(dstInp.sites[si]) && dstInp.sites[si].tile != INVALID_TILE)
                            {
                                sinkTiles.push_back(dstInp.sites[si].tile);
                            }
                        }
                    }
                    else
                    {
                        for (const auto & site : dstInp.sites)
                        {
                            if (site.owner == OwnerSign::Enemy && isDomainSite(site) && site.tile != INVALID_TILE)
                                sinkTiles.push_back(site.tile);
                        }
                    }
                    if (sinkTiles.empty() && pEnemyUnits != nullptr)
                    {
                        for (std::size_t ei = 0; ei < liveCnt && ei < dstInp.enemies.size() && ei < pEnemyUnits->size(); ++ei)
                        {
                            const auto & eu = dstInp.enemies[ei];
                            const bool isNaval = (eu.unitType & GameEnums::UnitType_Naval) != 0;
                            Unit * pU = (*pEnemyUnits)[ei];
                            if (eu.hp > 0.0 && !eu.ignoresCollision &&
                                (navalDomain ? isNaval : (!eu.bypassesGroundScreen && !isNaval)) &&
                                eu.tile != INVALID_TILE && pU != nullptr && pU->getOwner() != nullptr &&
                                pU->getOwner()->getPlayerID() == targetOwner)
                            {
                                sinkTiles.push_back(eu.tile);
                            }
                        }
                    }
                    if (sinkTiles.empty())
                        continue;
                    const std::int32_t cut =
                        UnifiedProductionModel::computeGridCorridorMinCut(*pChokeGrid, sourceTiles, sinkTiles);
                    if (cut > 0 && (bestWidth == 0 || cut < bestWidth))
                        bestWidth = cut;
                }
                return bestWidth;
            };
            dstInp.totalFrontDirectSlots = measureOneDomain(false);
            dstInp.navalFrontDirectSlots = measureOneDomain(true);
            dstInp.frontDirectSlotsMeasured = true;
        };

        // 3. Project optimal enemy builds using mirrored Section 13 UnifiedProductionModel (Waves 0 and 1).
        plS2 += profElapsedMs(profStepT);
        profStepT = profNow();
        GameRules * pProdRules = map.getGameRules();
        const bool hasHqVictoryRule = pProdRules == nullptr ||
            pProdRules->hasVictoryRule(QStringLiteral("VICTORYRULE_NOHQ")) ||
            pProdRules->hasVictoryRule(QStringLiteral("VICTORYRULE_FIRSTHQ")) ||
            pProdRules->hasVictoryRule(QStringLiteral("VICTORYRULE_1NOHQ_TOWN_REPLACE"));
        int homeLandCanonGridId = -1;
        for (const auto & tmpl : input.templates)
        {
            if (tmpl.gridId < 0 || static_cast<std::size_t>(tmpl.gridId) >= inputLocalToCanon.size() ||
                tmpl.bypassesGroundDefense || (tmpl.unitType & GameEnums::UnitType_Naval) != 0)
            {
                continue;
            }
            if (tmpl.canCapture)
            {
                homeLandCanonGridId = inputLocalToCanon[static_cast<std::size_t>(tmpl.gridId)];
                break;
            }
            if (homeLandCanonGridId < 0)
                homeLandCanonGridId = inputLocalToCanon[static_cast<std::size_t>(tmpl.gridId)];
        }
        const auto isOnHomeLandmass = [&](TilePoint t) -> bool {
            if (homeLandCanonGridId < 0 || ourHomeTargets.empty() || !map.onMap(t.x, t.y))
                return false;
            const std::size_t cIdx = static_cast<std::size_t>(t.y) * static_cast<std::size_t>(input.width) +
                                     static_cast<std::size_t>(t.x);
            for (const TilePoint ht : ourHomeTargets)
            {
                const auto & fwd = getLiveFwd(homeLandCanonGridId, ht);
                if (cIdx < fwd.size() && fwd[cIdx] < std::numeric_limits<std::int32_t>::max())
                    return true;
            }
            return false;
        };
        const std::size_t liveEnemyCount = input.enemies.size();
        std::map<QString, int> enemySiteCountByBuilding;
        std::map<std::int32_t, std::vector<const PropertyFacts *>> enemySitesByOwner;
        std::map<std::int32_t, MilliFunds> enemyBaseIncome;
        std::map<std::pair<std::int32_t, std::int32_t>, MilliFunds> enemyBlockDenialByTile;
        for (const auto & prop : properties)
        {
            if (prop.canProduce && knowledge.relation(prop.ownerId) == Relation::Enemy)
            {
                ++enemySiteCountByBuilding[prop.buildingId];
                enemySitesByOwner[prop.ownerId].push_back(&prop);
                if (!enemyBaseIncome.contains(prop.ownerId) &&
                    prop.ownerId >= 0 && prop.ownerId < map.getPlayerCount())
                {
                    if (Player * pEnemy = map.getPlayer(prop.ownerId))
                    {
                        enemyBaseIncome.emplace(prop.ownerId, estimateEnemyIncome(pEnemy));
                    }
                }
            }
        }
        const auto applyTemplateCov = [&](const ProductionUnitTemplate & tmpl,
                                          std::vector<ProductionEnemyUnit> & targets) {
            if (!tmpl.hasWeapons || targets.empty())
                return;
            struct CovCand
            {
                std::size_t ei{0};
                double share{0.0};
                int isAir{0};
                MilliFunds cost{0};
            };
            std::vector<CovCand> cands;
            for (std::size_t ei = 0; ei < targets.size(); ++ei)
            {
                const auto & target = targets[ei];
                if (target.hp <= 0.0 || target.replacementCost <= 0)
                    continue;
                const double baseDmg = ei < tmpl.baseDamageVsEnemy.size() ? tmpl.baseDamageVsEnemy[ei] : -1.0;
                const double retDmg = ei < tmpl.returnDamageFromEnemy.size() ? tmpl.returnDamageFromEnemy[ei] : 0.0;
                const double netTrade = UnifiedProductionModel::firstStrikeNetTrade(
                    tmpl, target, baseDmg, retDmg, tmpl.minRange,
                    input.useAdvanceWars4DamageFormula, input.terrainDefensePerStarPct,
                    input.hpDefenseReduction);
                const double liveCap =
                    (static_cast<double>(target.replacementCost) * target.hp) / UNIFIED_PROD_FULL_HP;
                if (netTrade > 0.0 && liveCap > 0.0)
                {
                    const double share = std::min(1.0, netTrade / liveCap);
                    if (share > 0.0)
                        cands.push_back({ei, share, target.bypassesGroundScreen ? 1 : 0, target.replacementCost});
                }
            }
            if (cands.empty())
                return;
            std::stable_sort(cands.begin(), cands.end(), [](const CovCand & a, const CovCand & b) {
                return std::tuple{a.isAir, a.cost, a.share} > std::tuple{b.isAir, b.cost, b.share};
            });
            double budgetLeft = 1.0;
            for (const auto & c : cands)
            {
                if (budgetLeft <= 0.0)
                    break;
                const double alloc = std::min(budgetLeft, c.share);
                targets[c.ei].initialFriendlyCoverage += alloc;
                budgetLeft -= alloc;
            }
        };
        std::vector<TilePoint> unfiredSiloTiles;
        for (const auto & b : knowledge.buildings())
        {
            if (b.buildingId.compare(QLatin1String(SILO_ROCKET_BUILDING_ID), Qt::CaseInsensitive) == 0)
                unfiredSiloTiles.push_back({b.x, b.y});
        }
        const auto buildProjectedCombatCapCurve = [](MilliFunds liveCap, MilliFunds curFunds, MilliFunds perTurnIncome,
                                                     MilliFunds siteMaxCapSum, std::int32_t H) {
            const std::size_t hSz = static_cast<std::size_t>(std::max<std::int32_t>(1, H));
            std::vector<MilliFunds> curve(hSz, liveCap);
            const MilliFunds capPerTurn = siteMaxCapSum > 0 ? siteMaxCapSum : std::max(curFunds, perTurnIncome);
            MilliFunds acc = liveCap + std::min(std::max<MilliFunds>(0, curFunds), capPerTurn);
            curve[0] = acc;
            const MilliFunds stepInc = std::min(std::max<MilliFunds>(0, perTurnIncome), capPerTurn);
            for (std::size_t tau = 1; tau < hSz; ++tau)
            {
                acc += stepInc;
                curve[tau] = acc;
            }
            return curve;
        };
        const auto computeSiteMaxCapSum = [](const std::vector<UnifiedProductionSite> & sites,
                                             const std::vector<ProductionUnitTemplate> & tmpls,
                                             OwnerSign wantOwner, std::size_t & outCount) -> MilliFunds {
            MilliFunds sum = 0;
            outCount = 0;
            for (const auto & s : sites)
            {
                if (s.owner != wantOwner)
                    continue;
                ++outCount;
                MilliFunds siteMax = 0;
                for (const int ti : s.buildableTemplateIndices)
                {
                    if (ti >= 0 && static_cast<std::size_t>(ti) < tmpls.size())
                        siteMax = std::max(siteMax, tmpls[static_cast<std::size_t>(ti)].cost);
                }
                sum += siteMax;
            }
            return sum;
        };
        const auto computeLiveSiloSwing = [&](bool forEnemyView) -> MilliFunds {
            if (unfiredSiloTiles.empty())
                return 0;
            struct LiveSiloUnit
            {
                TilePoint tile{INVALID_TILE};
                MilliFunds cost{0};
                double hp{UNIFIED_PROD_FULL_HP};
                bool isEnemyToViewer{false};
            };
            std::vector<LiveSiloUnit> units;
            units.reserve(liveFriendlyUnits.size() + liveEnemyCount);
            for (const auto & [ki, pFu] : liveFriendlyUnits)
            {
                if (pFu == nullptr || pFu->getHp() <= 0.0)
                    continue;
                const auto & fk = knowledge.units()[static_cast<std::size_t>(ki)];
                units.push_back({{fk.x, fk.y}, toMilliFunds(std::max<qint32>(0, pFu->getUnitCosts())),
                                 std::max(0.0, static_cast<double>(pFu->getHp())), forEnemyView});
            }
            for (std::size_t ei = 0; ei < liveEnemyCount; ++ei)
            {
                const auto & eu = input.enemies[ei];
                if (eu.hp <= 0.0 || eu.tile == INVALID_TILE || eu.replacementCost <= 0)
                    continue;
                units.push_back({eu.tile, eu.replacementCost, eu.hp, !forEnemyView});
            }
            MilliFunds bestSwing = 0;
            for (const auto & cu : units)
            {
                if (!cu.isEnemyToViewer)
                    continue;
                MilliFunds swing = 0;
                for (const auto & up : units)
                {
                    if (manhattanDistance(up.tile, cu.tile) > UNIFIED_PROD_SILO_RADIUS)
                        continue;
                    const double hpAfter = std::max(
                        UNIFIED_PROD_SILO_MIN_SURVIVE_HP,
                        up.hp - static_cast<double>(UNIFIED_PROD_SILO_DAMAGE_STEPS));
                    const double lostFrac = std::max(0.0, up.hp - hpAfter) / UNIFIED_PROD_FULL_HP;
                    const MilliFunds loss = static_cast<MilliFunds>(std::llround(static_cast<double>(up.cost) * lostFrac));
                    if (up.isEnemyToViewer)
                        swing += loss;
                    else
                        swing -= loss;
                }
                if (swing > bestSwing)
                    bestSwing = swing;
            }
            return bestSwing;
        };
        const MilliFunds liveSiloSwingOwn = computeLiveSiloSwing(false);
        const MilliFunds liveSiloSwingEnemy = computeLiveSiloSwing(true);
        const auto computeProjectedSiloSwing = [](const std::vector<MilliFunds> & ownCurve,
                                                  const std::vector<MilliFunds> & enemyCurve,
                                                  std::size_t ownLiveCnt, std::size_t enemyLiveCnt,
                                                  std::size_t ownSiteCnt, std::size_t enemySiteCnt,
                                                  std::int32_t ownReach, std::int32_t enemyReach,
                                                  std::int32_t horizon,
                                                  MilliFunds liveOffSwing, MilliFunds liveDefSwing) -> MilliFunds {
            const std::int32_t blastTiles =
                1 + 2 * UNIFIED_PROD_SILO_RADIUS * (UNIFIED_PROD_SILO_RADIUS + 1);
            const double dmgFrac = static_cast<double>(UNIFIED_PROD_SILO_DAMAGE_STEPS) / UNIFIED_PROD_FULL_HP;
            const auto sideProjected = [&](const std::vector<MilliFunds> & curve,
                                           std::size_t liveCnt, std::size_t siteCnt,
                                           std::int32_t reachTurn) -> MilliFunds {
                if (curve.empty() || reachTurn >= horizon)
                    return 0;
                const std::size_t tIdx = static_cast<std::size_t>(
                    std::clamp<std::int32_t>(reachTurn, 0, static_cast<std::int32_t>(curve.size()) - 1));
                const MilliFunds capAtT = curve[tIdx];
                if (capAtT <= 0)
                    return 0;
                const double projUnits = std::max(
                    1.0,
                    static_cast<double>(liveCnt) +
                        static_cast<double>(tIdx) * static_cast<double>(std::max<std::size_t>(1, siteCnt)));
                const double clusterShare = std::min(1.0, static_cast<double>(blastTiles) / projUnits);
                return static_cast<MilliFunds>(std::llround(static_cast<double>(capAtT) * dmgFrac * clusterShare));
            };
            const MilliFunds offSwing = ownReach < horizon
                ? std::max(liveOffSwing, sideProjected(enemyCurve, enemyLiveCnt, enemySiteCnt, ownReach))
                : 0;
            const MilliFunds defSwing = enemyReach < horizon
                ? std::max(liveDefSwing, sideProjected(ownCurve, ownLiveCnt, ownSiteCnt, enemyReach))
                : 0;
            return offSwing + defSwing;
        };
        std::size_t ownProdSiteCnt = 0;
        const MilliFunds ownSiteMaxCapSum =
            computeSiteMaxCapSum(input.sites, input.templates, OwnerSign::Ours, ownProdSiteCnt);
        const std::vector<MilliFunds> ownFutureCombatCap = buildProjectedCombatCapCurve(
            input.totalFriendlyCombatCapital, input.currentFunds, input.nextTurnIncome,
            ownSiteMaxCapSum, input.horizonTurns);
        std::vector<MilliFunds> totalEnemyFutureCombatCap(
            static_cast<std::size_t>(std::max<std::int32_t>(1, input.horizonTurns)),
            input.totalEnemyCombatCapital);
        std::size_t totalEnemyProdSiteCnt = 0;
        for (const auto & [enemyOwnerId, ownerSites] : enemySitesByOwner)
        {
            Player * pEnemy = (enemyOwnerId >= 0 && enemyOwnerId < map.getPlayerCount())
                ? map.getPlayer(enemyOwnerId) : nullptr;
            if (pEnemy == nullptr || ownerSites.empty())
                continue;
            const qint32 unitLimit = pProdRules != nullptr ? pProdRules->getUnitLimit() : 0;
            if (unitLimit > 0 && estimateEnemyUnitCount(pEnemy) >= unitLimit)
                continue;
            const MilliFunds eIncome = enemyBaseIncome[enemyOwnerId];
            const MilliFunds eRawWave0Budget = estimateEnemyFunds(pEnemy) + eIncome;
            MilliFunds eRepairDrain = 0;
            MilliFunds eWave1RepairDrain = 0;
            MilliFunds eWave2RepairDrain = 0;
            for (std::size_t ei = 0; ei < liveEnemyCount; ++ei)
            {
                Unit * pUnit = liveEnemyUnits[ei];
                const auto & eu = input.enemies[ei];
                if (pUnit == nullptr || pUnit->getOwner() != pEnemy || pUnit->getHpRounded() >= UNIT_HP_STEPS ||
                    eu.knowledgeUnitIndex == NO_UNIT)
                {
                    continue;
                }
                if (!map.onMap(eu.tile.x, eu.tile.y))
                    continue;
                if (Building * pRb = map.getTerrain(eu.tile.x, eu.tile.y)->getBuilding();
                    pRb != nullptr && pRb->getOwner() == pEnemy)
                {
                    const MilliFunds remEnemyWallet = std::max<MilliFunds>(0, eRawWave0Budget - eRepairDrain);
                    const qint32 baseRep = queryBuildingRepairBaseSteps(map, *pRb, buildingRepairBaseCache);
                    qint32 healed0 = 0;
                    eRepairDrain += computeRepairStepFromHp(
                        *pRb, *pUnit, eu.tile, pUnit->getHpRounded(), remEnemyWallet, baseRep, healed0);
                    const qint32 hpAfter0 = pUnit->getHpRounded() + healed0;
                    if (hpAfter0 < UNIT_HP_STEPS)
                    {
                        const MilliFunds remW1Wallet = std::max<MilliFunds>(0, eIncome - eWave1RepairDrain);
                        qint32 healed1 = 0;
                        eWave1RepairDrain += computeRepairStepFromHp(
                            *pRb, *pUnit, eu.tile, hpAfter0, remW1Wallet, baseRep, healed1);
                        const qint32 hpAfter1 = hpAfter0 + healed1;
                        if (hpAfter1 < UNIT_HP_STEPS)
                        {
                            const MilliFunds remW2Wallet = std::max<MilliFunds>(0, eIncome - eWave2RepairDrain);
                            qint32 healed2 = 0;
                            eWave2RepairDrain += computeRepairStepFromHp(
                                *pRb, *pUnit, eu.tile, hpAfter1, remW2Wallet, baseRep, healed2);
                        }
                    }
                }
            }
            // Match gamemap.cpp:2725-2726: start-of-turn repairs debit before wave-0 shopping.
            const MilliFunds eWave0Budget = std::max<MilliFunds>(0, eRawWave0Budget - eRepairDrain);
            if (eWave0Budget <= 0 && eIncome <= 0)
                continue;

            ProductionModelInput eInp;
            eInp.width = input.width;
            eInp.height = input.height;
            eInp.horizonTurns = input.horizonTurns;
            eInp.capturePointsToCapture = input.capturePointsToCapture;
            eInp.useAdvanceWars4DamageFormula = input.useAdvanceWars4DamageFormula;
            eInp.terrainDefensePerStarPct = input.terrainDefensePerStarPct;
            eInp.hpDefenseReduction = input.hpDefenseReduction;
            eInp.currentFunds = eWave0Budget;
            eInp.nextTurnIncome = eIncome;
            eInp.nextTurnRepairBill = std::min(eWave0Budget + eIncome, eWave1RepairDrain);
            eInp.wave2RepairBill = std::min(eIncome, eWave2RepairDrain);

            const QStringList enemyAllowed = pEnemy->getBuildList();
            const bool enemyHasActivePower = playerHasActivePower(*pEnemy);
            std::map<QString, int> eTemplateById;
            std::vector<Unit *> eTemplateProbes;
            std::vector<int> eCanonToLocal;
            std::vector<int> eLocalToCanon;
            const auto ensureEnemyInputGrid = [&](Player & ownerPlayer, const QString & unitId) -> int {
                const int cid = ensurePlayerUnitCanonGrid(ownerPlayer, unitId);
                const int localId = ensureCanonGridIn(cid, eInp, eCanonToLocal);
                if (localId >= static_cast<int>(eLocalToCanon.size()))
                    eLocalToCanon.resize(static_cast<std::size_t>(localId) + 1, -1);
                if (localId >= 0)
                    eLocalToCanon[static_cast<std::size_t>(localId)] = cid;
                return localId;
            };
            const auto ensureEnemyTemplate = [&](const QString & unitId, TilePoint sampleTile) -> int {
                if (const auto it = eTemplateById.find(unitId); it != eTemplateById.end())
                    return it->second;
                const int idx = static_cast<int>(eInp.templates.size());
                eTemplateById.emplace(unitId, idx);
                Unit & probe = getEnemyProbe(*pEnemy, unitId);
                ProductionUnitTemplate tmpl;
                tmpl.unitId = unitId;
                const QPoint pos(sampleTile.x, sampleTile.y);
                const qint32 costFunds = pEnemy->getCosts(unitId, pos);
                tmpl.cost = toMilliFunds(std::max<qint32>(0, costFunds > 0 ? costFunds : probe.getUnitCosts()));
                tmpl.movementPoints = std::max<qint32>(0, probe.getMovementpoints(pos));
                if (enemyHasActivePower)
                {
                    ScopedUnpoweredCos unpowered(*pEnemy);
                    const qint32 futCostFunds = pEnemy->getCosts(unitId, pos);
                    tmpl.futureCost = toMilliFunds(
                        std::max<qint32>(0, futCostFunds > 0 ? futCostFunds : probe.getUnitCosts()));
                    tmpl.futureMovementPoints = std::max<qint32>(0, probe.getMovementpoints(pos));
                }
                tmpl.minRange = std::max<qint32>(1, probe.getMinRange(pos));
                tmpl.maxRange = std::max<qint32>(1, probe.getMaxRange(pos));
                tmpl.maxAmmo = std::max<qint32>(0, probe.getMaxAmmo1());
                tmpl.maxAmmo1 = probe.getWeapon1ID().isEmpty() ? -1 : std::max<qint32>(0, probe.getMaxAmmo1());
                tmpl.maxAmmo2 = probe.getWeapon2ID().isEmpty() ? -1 : std::max<qint32>(0, probe.getMaxAmmo2());
                tmpl.defenseBonusPct = effectiveUnitDefenseBonusNoTerrain(
                    probe, pos, nullptr, pos, false, eInp.terrainDefensePerStarPct, eInp.hpDefenseReduction);
                tmpl.canMoveAndFire = probe.canMoveAndFire(pos);
                tmpl.canCounterOnRangeAttacks = queryCanCounterOnRangeAttacks(probe);
                tmpl.canCapture = probe.canCapture();
                tmpl.captureRate = tmpl.canCapture ? std::max<qint32>(0, probe.getCaptureRate(pos)) : 0;
                tmpl.hasWeapons = probe.hasWeapons();
                tmpl.loadingPlace = probe.getLoadingPlace();
                tmpl.isTransporter = tmpl.loadingPlace > 0;
                const QStringList eProbeActions = probe.getActionList();
                tmpl.isStealthCapable = eProbeActions.contains(QStringLiteral("ACTION_STEALTH"));
                tmpl.maxFuel = std::max<qint32>(0, probe.getMaxFuel());
                if (tmpl.maxFuel > 0)
                {
                    tmpl.dailyFuelBurn = queryUnitDailyFuel(*pEnemy, unitId, false);
                    tmpl.hiddenDailyFuelBurn = tmpl.isStealthCapable
                        ? queryUnitDailyFuel(*pEnemy, unitId, true)
                        : tmpl.dailyFuelBurn;
                }
                tmpl.canResupplyUnits = actionListHasResupply(eProbeActions);
                tmpl.unitType = probe.getUnitType();
                tmpl.bypassesGroundDefense = !probe.useTerrainDefense();
                tmpl.ignoresCollision = probe.getIgnoreUnitCollision();
                if (tmpl.movementPoints > 0 &&
                    (tmpl.canCapture || tmpl.hasWeapons || tmpl.isTransporter || tmpl.canResupplyUnits))
                {
                    tmpl.gridId = ensureEnemyInputGrid(*pEnemy, unitId);
                }
                eInp.templates.push_back(std::move(tmpl));
                eTemplateProbes.push_back(&probe);
                return idx;
            };

            std::vector<TilePoint> openWave0Tiles;
            std::vector<TilePoint> allEnemyTiles;
            for (const PropertyFacts * pProp : ownerSites)
            {
                const PropertyFacts & prop = *pProp;
                if (!map.onMap(prop.x, prop.y))
                    continue;
                Building * pBuilding = map.getTerrain(prop.x, prop.y)->getBuilding();
                if (pBuilding == nullptr)
                    continue;
                UnifiedProductionSite site;
                site.tile = {prop.x, prop.y};
                site.owner = OwnerSign::Ours;
                site.buildingId = prop.buildingId;
                site.defenseStars = std::max<qint32>(0, map.getTerrain(prop.x, prop.y)->getBaseDefense());
                for (const QString & unitId : pBuilding->getConstructionList())
                {
                    if (!isAllowedForPlayer(unitId, enemyAllowed))
                        continue;
                    site.buildableTemplateIndices.push_back(ensureEnemyTemplate(unitId, site.tile));
                }
                allEnemyTiles.push_back(site.tile);
                Unit * pOcc = map.getTerrain(prop.x, prop.y)->getUnit();
                if (pOcc != nullptr && pOcc->isStealthed(&player))
                    pOcc = nullptr;
                // Enemy moves its own mobile unit off its factory before building on its upcoming turn.
                if (pOcc == nullptr || (pOcc->getOwner() == pEnemy && pOcc->getMovementpoints(QPoint(prop.x, prop.y)) > 0))
                    openWave0Tiles.push_back(site.tile);
                eInp.sites.push_back(std::move(site));
            }
            if (allEnemyTiles.empty())
                continue;
            for (const auto & ourSite : input.sites)
            {
                if (ourSite.owner != OwnerSign::Ours)
                    continue;
                UnifiedProductionSite mirrorSite;
                mirrorSite.tile = ourSite.tile;
                mirrorSite.owner = OwnerSign::Enemy;
                mirrorSite.buildingId = ourSite.buildingId;
                mirrorSite.ownerAvailableFunds = input.currentFunds;
                mirrorSite.ownerLiquidFunds = input.currentFunds + input.nextTurnIncome;
                mirrorSite.ownerIncome = input.nextTurnIncome;
                mirrorSite.ownerNetPerTurnIncome = input.nextTurnIncome;
                for (const int ti : ourSite.buildableTemplateIndices)
                {
                    if (ti < 0 || ti >= static_cast<int>(input.templates.size()))
                        continue;
                    mirrorSite.buildableTemplateIndices.push_back(
                        ensureEnemyTemplate(input.templates[static_cast<std::size_t>(ti)].unitId, ourSite.tile));
                }
                eInp.sites.push_back(std::move(mirrorSite));
            }

            // From pEnemy's view, our live units (and legally visible transport cargo) are their targets (eInp.enemies).
            std::vector<TilePoint> enemyHomeTargets;
            for (const auto & prop : properties)
            {
                if (prop.ownerId == enemyOwnerId &&
                    (prop.objective == ObjectiveKind::Headquarters || prop.canProduce))
                {
                    enemyHomeTargets.push_back({prop.x, prop.y});
                }
            }
            std::vector<Unit *> eTargetUnits;
            for (const auto & [ki, pFriendly] : liveFriendlyUnits)
            {
                const auto & fKnown = knowledge.units()[static_cast<std::size_t>(ki)];
                Player & fOwner = pFriendly->getOwner() != nullptr ? *pFriendly->getOwner() : player;
                ProductionEnemyUnit targetEu;
                targetEu.knowledgeUnitIndex = ki;
                targetEu.tile = {fKnown.x, fKnown.y};
                const qint32 fCost = fOwner.getCosts(fKnown.unitId, QPoint(fKnown.x, fKnown.y));
                targetEu.replacementCost =
                    toMilliFunds(std::max<qint32>(0, fCost > 0 ? fCost : pFriendly->getUnitCosts()));
                targetEu.hp = std::max(0.0, static_cast<double>(pFriendly->getHp()));
                targetEu.movementPoints = fKnown.movementPoints;
                targetEu.minRange = std::max<qint32>(1, fKnown.minRange);
                targetEu.maxRange = std::max<qint32>(1, fKnown.maxRange);
                targetEu.canMoveAndFire = fKnown.canMoveAndFire;
                targetEu.canCounterOnRangeAttacks = queryCanCounterOnRangeAttacks(*pFriendly);
                targetEu.canCapture = fKnown.canCapture;
                targetEu.captureRate = fKnown.canCapture ? std::max<std::int32_t>(0, fKnown.captureRate) : 0;
                targetEu.unitType = pFriendly->getUnitType();
                targetEu.bypassesGroundScreen = !pFriendly->useTerrainDefense();
                targetEu.ignoresCollision = pFriendly->getIgnoreUnitCollision();
                targetEu.isStealthCapable = pFriendly->getActionList().contains(QStringLiteral("ACTION_STEALTH"));
                if (Terrain * pFTerrain = map.getTerrain(fKnown.x, fKnown.y))
                {
                    const QPoint fPt(fKnown.x, fKnown.y);
                    targetEu.defenseBonusPct = effectiveUnitDefenseBonusNoTerrain(
                        *pFriendly, fPt, nullptr, fPt, false,
                        eInp.terrainDefensePerStarPct, eInp.hpDefenseReduction);
                    targetEu.defenseStars =
                        targetEu.bypassesGroundScreen ? 0 : std::max<qint32>(0, pFTerrain->getDefense(pFriendly));
                    Building * pFBldg = pFTerrain->getBuilding();
                    qint32 fEffRepair = 0;
                    if (pFBldg != nullptr && pFBldg->getOwner() == &fOwner &&
                        pFBldg->canRepair(pFriendly) && pFriendly->canBeRepaired(fPt))
                    {
                        const qint32 baseRep =
                            queryBuildingRepairBaseSteps(map, *pFBldg, buildingRepairBaseCache);
                        if (baseRep > 0)
                            fEffRepair = std::max<qint32>(0, baseRep + pFriendly->getRepairBonus(fPt));
                    }
                    targetEu.repairStepsOnTile = static_cast<double>(fEffRepair);
                    targetEu.repairsOnTile = (fEffRepair > 0);
                }
                if (fKnown.movementPoints > 0)
                    targetEu.gridId = ensureEnemyInputGrid(fOwner, fKnown.unitId);
                if (!targetEu.ignoresCollision)
                {
                    const MobilityCostGrid & fGrid =
                        (targetEu.gridId >= 0 && targetEu.gridId < static_cast<int>(eInp.grids.size()))
                        ? eInp.grids[static_cast<std::size_t>(targetEu.gridId)]
                        : mobilityFields.grid(map, fOwner, fKnown.unitId);
                    std::int32_t adjOpen = 0;
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const StepVector step = entryStep(dir);
                        const int ax = targetEu.tile.x + step.dx;
                        const int ay = targetEu.tile.y + step.dy;
                        if (!fGrid.onGrid(ax, ay))
                            continue;
                        const bool enterable = std::ranges::any_of(ENTRY_DIRECTIONS, [&](EntryDirection d2) {
                            return fGrid.cost(ax, ay, d2) != IMPASSABLE_COST;
                        });
                        if (enterable)
                            ++adjOpen;
                    }
                    targetEu.directAttackSlots = std::max<std::int32_t>(1, adjOpen);
                }
                if (fKnown.hasWeapons)
                {
                    const MilliFunds liveCap = static_cast<MilliFunds>(std::llround(
                        static_cast<double>(targetEu.replacementCost) * (targetEu.hp / UNIFIED_PROD_FULL_HP)));
                    eInp.totalEnemyCombatCapital += liveCap;
                    if (targetEu.bypassesGroundScreen)
                        eInp.enemyAirCapital += liveCap;
                    if (targetEu.isStealthCapable)
                        eInp.enemySubCapital += liveCap;
                    if (fKnown.canMoveAndFire && !fKnown.canCapture && !targetEu.bypassesGroundScreen)
                    {
                        eInp.enemyDirectCapital += liveCap;
                        ++eInp.enemyDirectCount;
                    }
                }
                eInp.enemies.push_back(targetEu);
                eTargetUnits.push_back(pFriendly);
                projectVisibleTransportCargo(
                    pFriendly, {fKnown.x, fKnown.y}, fKnown.movementPoints,
                    *pEnemy, enemyHomeTargets, eInp, eTargetUnits, ensureEnemyInputGrid, false, false);
            }
            // In FFA matches, include other hostile factions' live units so pEnemy accounts for fighting other opponents.
            for (std::size_t ei = 0; ei < liveEnemyCount; ++ei)
            {
                Unit * pOther = liveEnemyUnits[ei];
                if (pOther == nullptr || pOther->getOwner() == nullptr || !pEnemy->isEnemy(pOther->getOwner()))
                    continue;
                ProductionEnemyUnit otherEu = input.enemies[ei];
                if (otherEu.hp <= 0.0)
                    continue;
                Player & oOwner = *pOther->getOwner();
                if (otherEu.movementPoints > 0)
                    otherEu.gridId = ensureEnemyInputGrid(oOwner, pOther->getUnitID());
                if (pOther->hasWeapons())
                {
                    const MilliFunds liveCap = static_cast<MilliFunds>(std::llround(
                        static_cast<double>(otherEu.replacementCost) * (otherEu.hp / UNIFIED_PROD_FULL_HP)));
                    eInp.totalEnemyCombatCapital += liveCap;
                    if (otherEu.bypassesGroundScreen)
                        eInp.enemyAirCapital += liveCap;
                    if (otherEu.isStealthCapable)
                        eInp.enemySubCapital += liveCap;
                    if (otherEu.canMoveAndFire && !otherEu.canCapture && !otherEu.bypassesGroundScreen)
                    {
                        eInp.enemyDirectCapital += liveCap;
                        ++eInp.enemyDirectCount;
                    }
                }
                eInp.enemies.push_back(otherEu);
                eTargetUnits.push_back(pOther);
            }

            // From pEnemy's view, pEnemy's live units provide friendly counts and initial coverage.
            std::vector<ActiveLiveCapper> eLiveCappers;
            std::vector<Unit *> eOwnLiveUnits;
            std::vector<Unit *> eStealthTargets;
            for (std::size_t eti = 0; eti < eInp.enemies.size() && eti < eTargetUnits.size(); ++eti)
            {
                if (eInp.enemies[eti].isStealthCapable && eTargetUnits[eti] != nullptr)
                    eStealthTargets.push_back(eTargetUnits[eti]);
            }
            double eTotalMobileCapperHp = 0.0;
            std::int32_t eExtraGroundScreenBodies = 0;
            for (std::size_t ei = 0; ei < liveEnemyCount; ++ei)
            {
                Unit * pEUnit = liveEnemyUnits[ei];
                const auto & eu = input.enemies[ei];
                if (pEUnit == nullptr || pEUnit->getOwner() != pEnemy || eu.hp <= 0.0)
                    continue;
                if (eu.knowledgeUnitIndex != NO_UNIT)
                    eOwnLiveUnits.push_back(pEUnit);
                if (pEUnit->hasWeapons())
                {
                    const MilliFunds eCap = static_cast<MilliFunds>(std::llround(
                        static_cast<double>(eu.replacementCost) * (eu.hp / UNIFIED_PROD_FULL_HP)));
                    if (eu.isStealthCapable)
                        eInp.friendlyStealthCapital += eCap;
                    if (!eStealthTargets.empty())
                    {
                        const bool eCountersStealth = std::ranges::any_of(eStealthTargets, [&](Unit * pSt) {
                            if (!unitCanHitStealthedTarget(*pEUnit, *pSt))
                                return false;
                            const double d = oracle.baseDamageWithAmmo(*pEUnit, *pSt, eu.minRange, eu.minRange, eu.maxRange);
                            return (d / UNIFIED_PROD_HP_PERCENT_PER_STEP) * 2.0 >= UNIFIED_PROD_FULL_HP;
                        });
                        if (eCountersStealth)
                            eInp.friendlyAntiSubCapital += eCap;
                    }
                }
                if (eu.canCapture)
                {
                    ++eInp.friendlyCapperCount;
                    if (eu.canMoveAndFire && eu.movementPoints > 0 && !eu.ignoresCollision)
                        eTotalMobileCapperHp += std::max(0.0, eu.hp);
                }
                else if (!eu.ignoresCollision && eu.movementPoints > 0 && eu.hp >= 1.0 &&
                         (eu.canMoveAndFire || pEUnit->getLoadingPlace() > 0))
                {
                    const bool isNaval = (eu.unitType & GameEnums::UnitType_Naval) != 0;
                    if (isNaval)
                    {
                        if (!pEUnit->hasWeapons())
                            ++eInp.friendlyNavalScreenBodies;
                    }
                    else if (eu.bypassesGroundScreen || !pEUnit->hasWeapons())
                    {
                        ++eExtraGroundScreenBodies;
                        if (eu.bypassesGroundScreen)
                            ++eInp.friendlyNavalScreenBodies;
                    }
                }
                const qint32 eLiveLoadPlace = pEUnit->getLoadingPlace();
                const QString eUnitId = pEUnit->getUnitID();
                const int eUnitTmplIdx = eTemplateById.contains(eUnitId) ? eTemplateById[eUnitId] : -1;
                int ePassIdx = -1;
                if (eLiveLoadPlace > 0)
                {
                    const bool eTrHidden = pEUnit->getTransportHidden(&player);
                    const qint32 eLoadedCnt = eTrHidden ? 0 : pEUnit->getLoadedUnitCount();
                    std::int32_t eLoadedCapCnt = 0;
                    int eLoadedCapGrid = -1;
                    std::int32_t eLoadedCapMove = 0;
                    std::int32_t eLoadedCapRate = 0;
                    for (qint32 ci = 0; ci < eLoadedCnt; ++ci)
                    {
                        Unit * pCargo = pEUnit->getLoadedUnit(ci);
                        if (pCargo == nullptr || pCargo->getHp() <= 0.0 || !pCargo->canCapture())
                            continue;
                        ++eLoadedCapCnt;
                        const QPoint cPos(eu.tile.x, eu.tile.y);
                        const std::int32_t cMv = std::max<std::int32_t>(0, pCargo->getMovementpoints(cPos));
                        const std::int32_t cRate = std::max<std::int32_t>(1, pCargo->getCaptureRate(cPos));
                        if (eLoadedCapGrid < 0 || cMv > eLoadedCapMove)
                        {
                            const QString cId = pCargo->getUnitID();
                            const int cTmpl = eTemplateById.contains(cId) ? eTemplateById[cId] : -1;
                            eLoadedCapGrid = cTmpl >= 0
                                ? eInp.templates[static_cast<std::size_t>(cTmpl)].gridId
                                : ensureEnemyInputGrid(*pEnemy, cId);
                            eLoadedCapMove = cMv;
                            eLoadedCapRate = cRate;
                        }
                    }
                    eInp.friendlyTransports.push_back(ProductionFriendlyTransport{
                        .tile = eu.tile,
                        .templateIndex = eUnitTmplIdx,
                        .loadingPlace = eLiveLoadPlace,
                        .loadedCount = eLoadedCnt,
                        .loadedCapperCount = eLoadedCapCnt,
                        .loadedCapperGridId = eLoadedCapGrid,
                        .loadedCapperMove = eLoadedCapMove,
                        .loadedCapperRate = eLoadedCapRate,
                    });
                }
                else if (eu.knowledgeUnitIndex != NO_UNIT && eu.movementPoints > 0 &&
                         (eu.canCapture || pEUnit->hasWeapons()))
                {
                    int pGridId = eUnitTmplIdx >= 0 ? eInp.templates[static_cast<std::size_t>(eUnitTmplIdx)].gridId : -1;
                    if (pGridId < 0)
                        pGridId = ensureEnemyInputGrid(*pEnemy, eUnitId);
                    const MilliFunds pLiveCap = static_cast<MilliFunds>(std::llround(
                        static_cast<double>(eu.replacementCost) * (eu.hp / UNIFIED_PROD_FULL_HP)));
                    ePassIdx = static_cast<int>(eInp.friendlyPassengers.size());
                    eInp.friendlyPassengers.push_back(ProductionFriendlyPassenger{
                        .tile = eu.tile,
                        .gridId = pGridId,
                        .movementPoints = eu.movementPoints,
                        .canCapture = eu.canCapture,
                        .captureRate = eu.canCapture ? std::max<std::int32_t>(1, eu.captureRate) : 0,
                        .hasWeapons = pEUnit->hasWeapons(),
                        .liveCapital = pLiveCap,
                        .templateIndex = eUnitTmplIdx,
                    });
                }
                if (pEUnit->hasWeapons())
                {
                    const MilliFunds liveCap = static_cast<MilliFunds>(std::llround(
                        static_cast<double>(eu.replacementCost) * (eu.hp / UNIFIED_PROD_FULL_HP)));
                    eInp.totalFriendlyCombatCapital += liveCap;
                    ++eInp.friendlyCombatUnitCount;
                    if (eu.knowledgeUnitIndex != NO_UNIT && liveCap > 0)
                    {
                        int efcGridId = -1;
                        if (eu.movementPoints > 0)
                            efcGridId = ensureEnemyInputGrid(*pEnemy, eUnitId);
                        eInp.friendlyCombatUnits.push_back(ProductionFriendlyCombatUnit{
                            .tile = eu.tile,
                            .gridId = efcGridId,
                            .movementPoints = eu.movementPoints,
                            .minRange = eu.minRange,
                            .maxRange = eu.maxRange,
                            .canMoveAndFire = eu.canMoveAndFire,
                            .canCapture = eu.canCapture,
                            .bypassesGroundDefense = eu.bypassesGroundScreen,
                            .ignoresCollision = eu.ignoresCollision,
                            .unitType = static_cast<GameEnums::UnitType>(eu.unitType),
                            .liveCapital = liveCap,
                            .replacementCost = eu.replacementCost,
                            .templateIndex = eUnitTmplIdx,
                        });
                    }
                    if ((eu.unitType & GameEnums::UnitType_Naval) == 0)
                    {
                        if (eu.canMoveAndFire && !eu.canCapture && !eu.bypassesGroundScreen)
                        {
                            eInp.friendlyDirectCapital += liveCap;
                            ++eInp.friendlyDirectVehicleCount;
                        }
                        else if (!eu.canMoveAndFire && eu.maxRange > 1)
                        {
                            ++eInp.friendlyIndirectCount;
                            eInp.friendlyIndirectCapital += liveCap;
                        }
                    }
                }
                if (pEUnit->hasWeapons() && !eInp.enemies.empty())
                {
                    ProductionUnitTemplate eOwnTmpl;
                    eOwnTmpl.cost = eu.replacementCost;
                    eOwnTmpl.canMoveAndFire = eu.canMoveAndFire;
                    eOwnTmpl.canCounterOnRangeAttacks = eu.canCounterOnRangeAttacks;
                    eOwnTmpl.minRange = eu.minRange;
                    eOwnTmpl.maxRange = eu.maxRange;
                    eOwnTmpl.hasWeapons = true;
                    eOwnTmpl.baseDamageVsEnemy.assign(eInp.enemies.size(), -1.0);
                    eOwnTmpl.returnDamageFromEnemy.assign(eInp.enemies.size(), 0.0);
                    for (std::size_t ti = 0; ti < eInp.enemies.size(); ++ti)
                    {
                        const auto & et = eInp.enemies[ti];
                        Unit * pTarget = eTargetUnits[ti];
                        if (pTarget == nullptr)
                            continue;
                        const bool targetRequiresAntiStealth =
                            et.isStealthCapable && (pTarget->getHidden() || et.knowledgeUnitIndex == NO_UNIT);
                        if (targetRequiresAntiStealth && !unitCanHitStealthedTarget(*pEUnit, *pTarget))
                            continue;
                        const double rawDmg = oracle.baseDamageWithAmmo(
                            *pEUnit, *pTarget, eu.minRange, eu.minRange, eu.maxRange);
                        if (rawDmg <= 0.0)
                            continue;
                        eOwnTmpl.baseDamageVsEnemy[ti] = rawDmg * (eu.hp / UNIFIED_PROD_FULL_HP);
                        if (canCounterAtDist(eu.minRange, et.minRange, et.maxRange, et.canCounterOnRangeAttacks))
                        {
                            eOwnTmpl.returnDamageFromEnemy[ti] = std::max(
                                0.0, oracle.baseDamageWithAmmo(*pTarget, *pEUnit, eu.minRange, et.minRange, et.maxRange));
                        }
                    }
                    applyTemplateCov(eOwnTmpl, eInp.enemies);
                }
                if (eu.canCapture && eu.captureRate > 0 && eu.movementPoints > 0)
                {
                    const int gid = ensureEnemyTemplate(pEUnit->getUnitID(), eu.tile);
                    const int gIdx = gid >= 0 && gid < static_cast<int>(eInp.templates.size())
                        ? eInp.templates[static_cast<std::size_t>(gid)].gridId : -1;
                    const int capCanonId = (gIdx >= 0 && gIdx < static_cast<int>(eLocalToCanon.size()))
                        ? eLocalToCanon[static_cast<std::size_t>(gIdx)] : -1;
                    std::int32_t curTurn = 0;
                    const std::int32_t capTurns = (eInp.capturePointsToCapture + eu.captureRate - 1) / eu.captureRate;
                    if (eu.knowledgeUnitIndex >= 0 && eu.knowledgeUnitIndex < static_cast<int>(knowledge.units().size()) &&
                        knowledge.units()[static_cast<std::size_t>(eu.knowledgeUnitIndex)].capturePoints > 0)
                    {
                        const std::int32_t cPts =
                            knowledge.units()[static_cast<std::size_t>(eu.knowledgeUnitIndex)].capturePoints;
                        curTurn = std::max<std::int32_t>(
                            1, (eInp.capturePointsToCapture - cPts + eu.captureRate - 1) / eu.captureRate);
                    }
                    if (eu.hp > 0.0 && curTurn < eInp.horizonTurns - 1 && capCanonId >= 0)
                    {
                        eLiveCappers.push_back({eu.tile, curTurn, std::max<int>(1, eu.movementPoints), capTurns, capCanonId, nullptr, false, ePassIdx});
                    }
                }
            }

            populateFuelEndangeredUnits(*pEnemy, eOwnLiveUnits, eInp.horizonTurns, eInp.fuelEndangeredUnits);
            populateTransportTemplates(eInp.templates, [&](std::size_t ti) { return eTemplateProbes[ti]; }, eTemplateById);
            populateSpatialTemplateRanges(*pEnemy, eInp.templates, [&](std::size_t ti) { return eTemplateProbes[ti]; });

            const std::size_t eTmplCount = eInp.templates.size();
            const std::size_t eTargetCount = eInp.enemies.size();
            const bool eAnyStealthTmpl = std::ranges::any_of(eInp.templates, [](const ProductionUnitTemplate & t) {
                return t.isStealthCapable;
            });
            const bool eAnyStealthTarget = std::ranges::any_of(eInp.enemies, [](const ProductionEnemyUnit & e) {
                return e.isStealthCapable;
            });
            const QPoint eSamplePos = !allEnemyTiles.empty()
                ? QPoint(allEnemyTiles.front().x, allEnemyTiles.front().y)
                : QPoint(0, 0);
            for (std::size_t ti = 0; ti < eTmplCount; ++ti)
            {
                auto & tmpl = eInp.templates[ti];
                tmpl.baseDamageVsEnemy.assign(eTargetCount, -1.0);
                tmpl.returnDamageFromEnemy.assign(eTargetCount, 0.0);
                tmpl.enemyFirstStrikeVsMe.assign(eTargetCount, 0.0);
                tmpl.counterDamageWhenStruck.assign(eTargetCount, 0.0);
                tmpl.weaponSlotVsEnemy.assign(eTargetCount, 0);
                tmpl.baseDamageVsTemplate.assign(eTmplCount, -1.0);
                if (eAnyStealthTmpl)
                    tmpl.canAttackStealthedTemplate.assign(eTmplCount, 0);
                if (eAnyStealthTarget)
                    tmpl.canAttackStealthedEnemy.assign(eTargetCount, 0);
                if (tmpl.isStealthCapable)
                    tmpl.enemyCanAttackStealthedMe.assign(eTargetCount, 0);
                Unit & probe = *eTemplateProbes[ti];
                if (tmpl.hasWeapons)
                {
                    for (std::size_t tj = 0; tj < eTmplCount; ++tj)
                    {
                        const double rawTt = oracle.baseDamageWithAmmo(
                            probe, *eTemplateProbes[tj], tmpl.minRange, tmpl.minRange, tmpl.maxRange);
                        tmpl.baseDamageVsTemplate[tj] = rawTt > 0.0
                            ? rawTt * effectiveAttackOffenseScale(probe, eSamplePos, eTemplateProbes[tj], eSamplePos, false)
                            : rawTt;
                        if (eAnyStealthTmpl && eInp.templates[tj].isStealthCapable)
                        {
                            const bool prevH = eTemplateProbes[tj]->getHidden();
                            eTemplateProbes[tj]->setHidden(true);
                            if (probe.canAttackStealthedUnit(eTemplateProbes[tj]))
                                tmpl.canAttackStealthedTemplate[tj] = 1;
                            eTemplateProbes[tj]->setHidden(prevH);
                        }
                    }
                }
                for (std::size_t ei = 0; ei < eTargetCount; ++ei)
                {
                    Unit * pTarget = eTargetUnits[ei];
                    const auto & target = eInp.enemies[ei];
                    const QPoint targetPos(target.tile.x, target.tile.y);
                    const bool targetLiveEmpty = !target.isProjected && target.spawnDelayTurns == 0 && !target.repairsOnTile;
                    if (tmpl.isStealthCapable)
                    {
                        const bool prevH = probe.getHidden();
                        probe.setHidden(true);
                        if (pTarget->canAttackStealthedUnit(&probe))
                            tmpl.enemyCanAttackStealthedMe[ei] = 1;
                        probe.setHidden(prevH);
                    }
                    if (tmpl.hasWeapons)
                    {
                        const bool canHitStealth = !target.isStealthCapable || unitCanHitStealthedTarget(probe, *pTarget);
                        if (eAnyStealthTarget && target.isStealthCapable && canHitStealth)
                            tmpl.canAttackStealthedEnemy[ei] = 1;
                        const bool targetRequiresAntiStealth =
                            target.isStealthCapable && (pTarget->getHidden() || target.knowledgeUnitIndex == NO_UNIT);
                        if (!targetRequiresAntiStealth || canHitStealth)
                        {
                            const auto [rawDmg, slotIdx] = oracle.bestSlotDamageWithSlot(
                                probe, *pTarget, tmpl.minRange, tmpl.minRange, tmpl.maxRange, true, true);
                            tmpl.baseDamageVsEnemy[ei] = rawDmg > 0.0
                                ? rawDmg * effectiveAttackOffenseScale(probe, eSamplePos, pTarget, targetPos, false)
                                : rawDmg;
                            tmpl.weaponSlotVsEnemy[ei] = static_cast<std::uint8_t>(std::max<std::int8_t>(0, slotIdx));
                            const bool targetCanCounterStealth =
                                !tmpl.isStealthCapable ||
                                (ei < tmpl.enemyCanAttackStealthedMe.size() && tmpl.enemyCanAttackStealthedMe[ei] != 0);
                            if (targetCanCounterStealth &&
                                canCounterAtDist(tmpl.minRange, target.minRange, target.maxRange, target.canCounterOnRangeAttacks))
                            {
                                const double rawRet = targetLiveEmpty
                                    ? oracle.baseDamageAgainst(*pTarget, probe, tmpl.minRange, target.minRange, target.maxRange)
                                    : oracle.baseDamageWithAmmo(*pTarget, probe, tmpl.minRange, target.minRange, target.maxRange);
                                tmpl.returnDamageFromEnemy[ei] = rawRet > 0.0
                                    ? rawRet * effectiveAttackOffenseScale(*pTarget, targetPos, &probe, eSamplePos, true)
                                    : 0.0;
                            }
                        }
                    }
                    const double rawStrike = targetLiveEmpty
                        ? oracle.baseDamageAgainst(*pTarget, probe, target.minRange, target.minRange, target.maxRange)
                        : oracle.baseDamageWithAmmo(*pTarget, probe, target.minRange, target.minRange, target.maxRange);
                    if (rawStrike > 0.0)
                    {
                        tmpl.enemyFirstStrikeVsMe[ei] =
                            rawStrike * effectiveAttackOffenseScale(*pTarget, targetPos, &probe, eSamplePos, false);
                        if (tmpl.hasWeapons &&
                            canCounterAtDist(target.minRange, tmpl.minRange, tmpl.maxRange, tmpl.canCounterOnRangeAttacks))
                        {
                            const double rawCtr = oracle.baseDamageWithAmmo(
                                probe, *pTarget, target.minRange, tmpl.minRange, tmpl.maxRange);
                            tmpl.counterDamageWhenStruck[ei] = rawCtr > 0.0
                                ? rawCtr * effectiveAttackOffenseScale(probe, eSamplePos, pTarget, targetPos, true)
                                : 0.0;
                        }
                    }
                }
            }

            const bool eHasCo = pEnemy->getCO(0) != nullptr || pEnemy->getCO(1) != nullptr;
            const MilliFunds eOwnElimStake =
                eInp.totalFriendlyCombatCapital + eIncome * std::max<std::int32_t>(1, eInp.horizonTurns);
            const MilliFunds eHostileElimStake =
                eInp.totalEnemyCombatCapital + eIncome * std::max<std::int32_t>(1, eInp.horizonTurns);
            MilliFunds eBldLimitWinPerProp = 0;
            MilliFunds eBldLimitLossPerProp = 0;
            if (pProdRules != nullptr)
            {
                if (VictoryRule * pBld = pProdRules->getVictoryRule(QStringLiteral("VICTORYRULE_BUILDINGLIMIT")))
                {
                    const qint32 lim = pBld->getRuleValue(0);
                    if (lim > 0)
                    {
                        const qint32 eRem = lim - pBld->getRuleProgress(0, pEnemy);
                        if (eRem > 0 && eRem <= eInp.horizonTurns)
                            eBldLimitWinPerProp = std::max(eBldLimitWinPerProp, eHostileElimStake / eRem);
                        for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
                        {
                            Player * pOpp = map.getPlayer(pi);
                            if (pOpp != nullptr && !pOpp->getIsDefeated() && pEnemy->isEnemy(pOpp))
                            {
                                const qint32 oRem = lim - pBld->getRuleProgress(0, pOpp);
                                if (oRem > 0 && oRem <= eInp.horizonTurns)
                                    eBldLimitLossPerProp = std::max(eBldLimitLossPerProp, eOwnElimStake / oRem);
                            }
                        }
                    }
                }
                if (VictoryRule * pCapRace = pProdRules->getVictoryRule(QStringLiteral("VICTORYRULE_TURNLIMIT_CAPTURE_RACE")))
                {
                    const qint32 lim = pCapRace->getRuleValue(0);
                    if (lim > 0 && (lim - map.getCurrentDay() + 1) <= eInp.horizonTurns)
                    {
                        const qint32 eBld = pCapRace->getRuleProgress(0, pEnemy);
                        qint32 maxOppBld = 0;
                        for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
                        {
                            Player * pOpp = map.getPlayer(pi);
                            if (pOpp != nullptr && !pOpp->getIsDefeated() && pEnemy->isEnemy(pOpp))
                                maxOppBld = std::max(maxOppBld, pCapRace->getRuleProgress(0, pOpp));
                        }
                        const qint32 gap = std::max<qint32>(1, std::abs(maxOppBld - eBld) + 1);
                        eBldLimitWinPerProp = std::max(eBldLimitWinPerProp, eHostileElimStake / gap);
                        eBldLimitLossPerProp = std::max(eBldLimitLossPerProp, eOwnElimStake / gap);
                    }
                }
                if (VictoryRule * pCo = pProdRules->getVictoryRule(QStringLiteral("VICTORYRULE_COUNITLOST")))
                {
                    const qint32 coLim = pCo->getRuleValue(0);
                    if (coLim > 0)
                    {
                        for (std::size_t ti = 0; ti < eInp.enemies.size() && ti < eTargetUnits.size(); ++ti)
                        {
                            Unit * pTu = eTargetUnits[ti];
                            if (pTu == nullptr || pTu->getOwner() == nullptr)
                                continue;
                            if (pTu->getUnitRank() == GameEnums::UnitRank_CO0 ||
                                pTu->getUnitRank() == GameEnums::UnitRank_CO1)
                            {
                                const qint32 remCo = std::max<qint32>(1, coLim - pCo->getRuleProgress(0, pTu->getOwner()));
                                eInp.enemies[ti].replacementCost += eHostileElimStake / remCo;
                            }
                        }
                    }
                }
            }
            for (const auto & prop : properties)
            {
                if (!prop.capturable)
                    continue;
                Player * pPropOwner = (prop.ownerId >= 0 && prop.ownerId < map.getPlayerCount())
                    ? map.getPlayer(prop.ownerId) : nullptr;
                const bool ownedByThisEnemy = prop.ownerId == enemyOwnerId;
                const bool alliedToThisEnemy = !ownedByThisEnemy && pPropOwner != nullptr && !pEnemy->isEnemy(pPropOwner);
                if (ownedByThisEnemy)
                {
                    if (map.onMap(prop.x, prop.y))
                    {
                        MilliFunds ownLoss = eBldLimitLossPerProp;
                        std::int32_t bonusPct = 0;
                        if (Building * pB = map.getTerrain(prop.x, prop.y)->getBuilding())
                        {
                            bonusPct = std::max<qint32>(0, pB->getOffensiveBonus()) +
                                std::max<qint32>(0, pB->getDefensiveBonus()) +
                                (eHasCo ? std::max<qint32>(0, pB->getPowerChargeBonus()) / 2 : 0);
                            if (bonusPct > 0)
                                eInp.ownStrategicAuraBonusPct.emplace(std::pair{prop.x, prop.y}, bonusPct);
                            if (hasHqVictoryRule && prop.objective == ObjectiveKind::Headquarters)
                                ownLoss += eOwnElimStake;
                            if (ownLoss > 0)
                                eInp.ownStrategicLoss.emplace(std::pair{prop.x, prop.y}, ownLoss);
                        }
                        const MilliFunds propInc = toMilliFunds(
                            std::max<qint32>(0, prop.incomePerTurn > 0 ? prop.incomePerTurn : prop.baseIncome));
                        if (ownLoss > 0 || propInc > 0 || prop.canProduce || bonusPct > 0)
                        {
                            eInp.ownProperties.push_back(ProductionOwnProperty{
                                .tile = {prop.x, prop.y},
                                .captureLoss = ownLoss,
                                .isHq = prop.objective == ObjectiveKind::Headquarters,
                                .income = propInc,
                            });
                        }
                    }
                    continue;
                }
                if (alliedToThisEnemy)
                    continue;
                ProductionCapturableProperty cp;
                cp.tile = {prop.x, prop.y};
                const bool hostileToThisEnemy = pPropOwner != nullptr && pEnemy->isEnemy(pPropOwner);
                const MilliFunds fallbackInc = toMilliFunds(
                    std::max<qint32>(0, prop.incomePerTurn > 0 ? prop.incomePerTurn : prop.baseIncome));
                cp.income = fallbackInc;
                cp.enemyLostIncome = hostileToThisEnemy ? toMilliFunds(std::max<qint32>(0, prop.incomePerTurn)) : -1;
                cp.owner = hostileToThisEnemy ? OwnerSign::Enemy : OwnerSign::Neutral;
                cp.claimedTurn = eInp.horizonTurns;
                cp.blocked = false;
                cp.hqEliminationValue = eBldLimitWinPerProp;
                if (hasHqVictoryRule && prop.objective == ObjectiveKind::Headquarters && hostileToThisEnemy)
                {
                    MilliFunds targetCombatCap = 0;
                    for (std::size_t ti = 0; ti < eInp.enemies.size() && ti < eTargetUnits.size(); ++ti)
                    {
                        if (eTargetUnits[ti] != nullptr && eTargetUnits[ti]->getOwner() != nullptr &&
                            eTargetUnits[ti]->getOwner()->getPlayerID() == prop.ownerId)
                        {
                            targetCombatCap += static_cast<MilliFunds>(std::llround(
                                static_cast<double>(eInp.enemies[ti].replacementCost) *
                                (eInp.enemies[ti].hp / UNIFIED_PROD_FULL_HP)));
                        }
                    }
                    const MilliFunds targetInc = prop.ownerId == player.getPlayerID()
                        ? input.nextTurnIncome
                        : (pPropOwner != nullptr ? estimateEnemyIncome(pPropOwner) : 0);
                    const MilliFunds hqOwnInc = (map.onMap(prop.x, prop.y) && pPropOwner != nullptr &&
                                                 map.getTerrain(prop.x, prop.y)->getBuilding() != nullptr)
                        ? computeBuildingIncomeForOwner(map, *map.getTerrain(prop.x, prop.y)->getBuilding(), *pPropOwner)
                        : 0;
                    const MilliFunds cascadeInc = std::max<MilliFunds>(0, targetInc - hqOwnInc);
                    cp.hqEliminationValue = std::max(
                        cp.hqEliminationValue,
                        targetCombatCap + cascadeInc * std::max<std::int32_t>(1, eInp.horizonTurns));
                }
                if (map.onMap(prop.x, prop.y))
                {
                    if (Building * pB = map.getTerrain(prop.x, prop.y)->getBuilding())
                    {
                        cp.income = computeBuildingIncomeForOwner(map, *pB, *pEnemy);
                        cp.offensiveBonus = std::max<qint32>(0, pB->getOffensiveBonus());
                        cp.defensiveBonus = std::max<qint32>(0, pB->getDefensiveBonus());
                        if (eHasCo)
                            cp.powerChargeBonus = std::max<qint32>(0, pB->getPowerChargeBonus());
                    }
                }
                eInp.properties.push_back(cp);
            }
            std::size_t eOwnProdSiteCnt = 0;
            const MilliFunds eSiteMaxCapSum =
                computeSiteMaxCapSum(eInp.sites, eInp.templates, OwnerSign::Ours, eOwnProdSiteCnt);
            totalEnemyProdSiteCnt += eOwnProdSiteCnt;
            eInp.futureCombatCapByTurn = buildProjectedCombatCapCurve(
                eInp.totalFriendlyCombatCapital, eWave0Budget, eIncome, eSiteMaxCapSum, eInp.horizonTurns);
            eInp.enemyFutureCombatCapByTurn = ownFutureCombatCap;
            if (!unfiredSiloTiles.empty())
            {
                struct SideCapAnchor
                {
                    TilePoint tile{INVALID_TILE};
                    std::int32_t delayTurns{1};
                    std::int32_t movePts{1};
                    int canonGridId{-1};
                };
                std::vector<SideCapAnchor> eSiloOwnAnchors;
                std::vector<SideCapAnchor> eSiloHostileAnchors;
                for (const auto & s : eInp.sites)
                {
                    std::vector<std::pair<int, std::int32_t>> seenGm;
                    for (const int ti : s.buildableTemplateIndices)
                    {
                        if (ti < 0 || static_cast<std::size_t>(ti) >= eInp.templates.size())
                            continue;
                        const auto & t = eInp.templates[static_cast<std::size_t>(ti)];
                        if (!t.canCapture || t.movementPoints <= 0 || t.gridId < 0 ||
                            static_cast<std::size_t>(t.gridId) >= eLocalToCanon.size())
                        {
                            continue;
                        }
                        const int cid = eLocalToCanon[static_cast<std::size_t>(t.gridId)];
                        if (cid < 0)
                            continue;
                        const std::pair<int, std::int32_t> gm{cid, t.movementPoints};
                        if (std::ranges::find(seenGm, gm) != seenGm.end())
                            continue;
                        seenGm.push_back(gm);
                        if (s.owner == OwnerSign::Ours)
                            eSiloOwnAnchors.push_back({s.tile, 1, t.movementPoints, cid});
                        else if (s.owner == OwnerSign::Enemy)
                            eSiloHostileAnchors.push_back({s.tile, 1, t.movementPoints, cid});
                    }
                }
                for (Unit * pEu : eOwnLiveUnits)
                {
                    if (pEu == nullptr || pEu->getHp() <= 0.0 || !pEu->getActionList().contains(QStringLiteral("ACTION_CAPTURE")))
                        continue;
                    const std::int32_t mp = std::max<std::int32_t>(0, pEu->getMovementpoints(pEu->getPosition()));
                    if (mp <= 0)
                        continue;
                    const int cid = ensurePlayerUnitCanonGrid(*pEnemy, pEu->getUnitID());
                    if (cid >= 0)
                        eSiloOwnAnchors.push_back({{pEu->getX(), pEu->getY()}, 0, mp, cid});
                }
                for (const auto & [ki, pFu] : liveFriendlyUnits)
                {
                    const auto & fk = knowledge.units()[static_cast<std::size_t>(ki)];
                    if (pFu == nullptr || !fk.canCapture || fk.movementPoints <= 0)
                        continue;
                    Player & fOwn = pFu->getOwner() != nullptr ? *pFu->getOwner() : player;
                    const int cid = ensurePlayerUnitCanonGrid(fOwn, pFu->getUnitID());
                    if (cid >= 0)
                        eSiloHostileAnchors.push_back({{fk.x, fk.y}, 1, fk.movementPoints, cid});
                }
                const auto minSideSiloTurns = [&](std::span<const SideCapAnchor> anchors, TilePoint tgt) -> std::int32_t {
                    std::int32_t best = UNIFIED_PROD_UNREACHABLE_TURNS;
                    for (const auto & a : anchors)
                    {
                        if (a.canonGridId < 0)
                            continue;
                        const std::int32_t mt = liveMoveTurnsBetween(a.canonGridId, a.tile, a.movePts, tgt);
                        if (mt < UNIFIED_PROD_UNREACHABLE_TURNS)
                            best = std::min(best, a.delayTurns + mt);
                    }
                    return best;
                };
                for (const TilePoint sTile : unfiredSiloTiles)
                {
                    const std::int32_t eReach = minSideSiloTurns(eSiloOwnAnchors, sTile);
                    const std::int32_t hReach = minSideSiloTurns(eSiloHostileAnchors, sTile);
                    ProductionCapturableProperty scp;
                    scp.tile = sTile;
                    scp.income = 0;
                    scp.enemyLostIncome = 0;
                    scp.owner = OwnerSign::Neutral;
                    scp.claimedTurn = eInp.horizonTurns;
                    scp.singleTurnStepActivate = true;
                    scp.enemyCapperTurn = hReach;
                    scp.blocked = (eReach >= eInp.horizonTurns) ||
                        (hReach < UNIFIED_PROD_UNREACHABLE_TURNS && hReach < eReach);
                    scp.oneShotStrategicSwing = computeProjectedSiloSwing(
                        eInp.futureCombatCapByTurn, eInp.enemyFutureCombatCapByTurn,
                        eOwnLiveUnits.size(), liveFriendlyUnits.size(),
                        eOwnProdSiteCnt, ownProdSiteCnt, eReach, hReach, eInp.horizonTurns,
                        liveSiloSwingEnemy, liveSiloSwingOwn);
                    eInp.properties.push_back(scp);
                }
            }
            // Keep only own properties genuinely threatened by an enemy capper with no live defender able to strike in time.
            if (!eInp.ownProperties.empty())
            {
                const std::int32_t eH = std::max<std::int32_t>(1, eInp.horizonTurns);
                std::vector<ProductionOwnProperty> keptOwn;
                keptOwn.reserve(eInp.ownProperties.size());
                for (const auto & op : eInp.ownProperties)
                {
                    int bestTi = -1;
                    std::int32_t bestDist = UNIFIED_PROD_UNREACHABLE_TURNS;
                    std::int32_t bestInterrupt = eH;
                    for (std::size_t ti = 0; ti < eInp.enemies.size() && ti < eTargetUnits.size(); ++ti)
                    {
                        const auto & te = eInp.enemies[ti];
                        Unit * pCap = eTargetUnits[ti];
                        if (pCap == nullptr || !te.canCapture || te.captureRate <= 0 || te.hp <= 0.0 ||
                            te.isProjected || te.tile == INVALID_TILE)
                        {
                            continue;
                        }
                        std::int32_t distT = UNIFIED_PROD_UNREACHABLE_TURNS;
                        if (te.tile == op.tile)
                        {
                            distT = 0;
                        }
                        else if (te.movementPoints > 0 && pCap->getOwner() != nullptr)
                        {
                            const int cid = ensurePlayerUnitCanonGrid(*pCap->getOwner(), pCap->getUnitID());
                            distT = liveMoveTurnsBetween(cid, te.tile, te.movementPoints, op.tile);
                        }
                        if (distT >= UNIFIED_PROD_UNREACHABLE_TURNS)
                            continue;
                        const std::int32_t capT = std::max<std::int32_t>(
                            1, (eInp.capturePointsToCapture + te.captureRate - 1) / te.captureRate);
                        const std::int32_t lastInt = te.spawnDelayTurns + std::max<std::int32_t>(1, distT) + capT - 2;
                        if (lastInt < 1 || lastInt >= eH)
                            continue;
                        if (distT < bestDist || (distT == bestDist && lastInt < bestInterrupt))
                        {
                            bestTi = static_cast<int>(ti);
                            bestDist = distT;
                            bestInterrupt = lastInt;
                        }
                    }
                    if (bestTi < 0)
                        continue;
                    Unit * pCap = eTargetUnits[static_cast<std::size_t>(bestTi)];
                    const TilePoint capTile = eInp.enemies[static_cast<std::size_t>(bestTi)].tile;
                    bool defended = false;
                    for (std::size_t ei = 0; ei < liveEnemyCount; ++ei)
                    {
                        Unit * pDef = liveEnemyUnits[ei];
                        const auto & du = input.enemies[ei];
                        if (pDef == nullptr || pDef->getOwner() != pEnemy || du.hp <= 0.0 || !pDef->hasWeapons() ||
                            du.knowledgeUnitIndex == NO_UNIT)
                        {
                            continue;
                        }
                        if (oracle.baseDamageWithAmmo(*pDef, *pCap, du.minRange, du.minRange, du.maxRange) <= 0.0)
                            continue;
                        const std::vector<std::int32_t> * dFwd = du.movementPoints > 0
                            ? &getLiveFwd(ensurePlayerUnitCanonGrid(*pEnemy, pDef->getUnitID()), du.tile)
                            : nullptr;
                        if (minTurnsToStrikeTile(dFwd, du.tile, du.movementPoints, du.canMoveAndFire, du.minRange, du.maxRange, op.tile) <= bestInterrupt ||
                            minTurnsToStrikeTile(dFwd, du.tile, du.movementPoints, du.canMoveAndFire, du.minRange, du.maxRange, capTile) <= bestInterrupt)
                        {
                            defended = true;
                            break;
                        }
                    }
                    if (!defended)
                        keptOwn.push_back(op);
                }
                eInp.ownProperties = std::move(keptOwn);
            }
            const bool eHasCombat = eInp.totalFriendlyCombatCapital > 0 || eInp.friendlyDirectCapital > 0;
            std::vector<std::uint8_t> eClaimedOnFoot;
            const std::int32_t eBusy0 = claimLiveCappersSimultaneously(
                eInp.horizonTurns, eInp, eLiveCappers, eInp.properties, nullptr, eHasCombat, nullptr, nullptr, &eClaimedOnFoot);
            for (std::size_t ci = 0; ci < eLiveCappers.size() && ci < eClaimedOnFoot.size(); ++ci)
            {
                const int pIdx = eLiveCappers[ci].passengerIdx;
                if (eClaimedOnFoot[ci] != 0 && pIdx >= 0 && static_cast<std::size_t>(pIdx) < eInp.friendlyPassengers.size())
                    eInp.friendlyPassengers[static_cast<std::size_t>(pIdx)].claimedOnFoot = true;
            }
            const std::int32_t eTotalMobileCappers = static_cast<std::int32_t>(
                std::floor(eTotalMobileCapperHp / UNIFIED_PROD_FULL_HP));
            eInp.friendlyScreenBodies = std::max<std::int32_t>(0, eTotalMobileCappers - eBusy0) + eExtraGroundScreenBodies;

            const auto appendProjectedEnemy = [&](const QString & unitId, TilePoint spawnTile,
                                                  MilliFunds cost, MilliFunds survivingCapital, std::int32_t delayWave,
                                                  int tmplIdx = -1) {
                if (survivingCapital <= 0 || cost <= 0) return;
                Unit & probe = getEnemyProbe(*pEnemy, unitId);
                const QPoint pos(spawnTile.x, spawnTile.y);
                ProductionEnemyUnit eu;
                eu.knowledgeUnitIndex = NO_UNIT;
                eu.tile = spawnTile;
                eu.replacementCost = cost;
                eu.hp = UNIFIED_PROD_FULL_HP * static_cast<double>(survivingCapital) / static_cast<double>(cost);
                if (delayWave > 0 && enemyHasActivePower)
                {
                    ScopedUnpoweredCos unpowered(*pEnemy);
                    eu.movementPoints = std::max<qint32>(0, probe.getMovementpoints(pos));
                }
                else
                {
                    eu.movementPoints = std::max<qint32>(0, probe.getMovementpoints(pos));
                }
                eu.defenseBonusPct = effectiveUnitDefenseBonusNoTerrain(
                    probe, pos, nullptr, pos, false, input.terrainDefensePerStarPct, input.hpDefenseReduction);
                eu.minRange = std::max<qint32>(1, probe.getMinRange(pos));
                eu.maxRange = std::max<qint32>(1, probe.getMaxRange(pos));
                eu.canMoveAndFire = probe.canMoveAndFire(pos);
                eu.canCounterOnRangeAttacks = queryCanCounterOnRangeAttacks(probe);
                eu.canCapture = probe.canCapture();
                eu.captureRate = eu.canCapture ? std::max<std::int32_t>(0, probe.getCaptureRate(pos)) : 0;
                eu.unitType = probe.getUnitType();
                eu.spawnDelayTurns = delayWave;
                eu.bypassesGroundScreen = !probe.useTerrainDefense();
                eu.ignoresCollision = probe.getIgnoreUnitCollision();
                eu.isStealthCapable = probe.getActionList().contains(QStringLiteral("ACTION_STEALTH"));
                eu.isProjected = true;
                eu.repairsOnTile = false;
                if (eu.movementPoints > 0)
                {
                    eu.gridId = ensureInputGrid(*pEnemy, unitId);
                    trackLegacyEnemyGrid(pEnemy->getPlayerID(), unitId);
                }
                if (!eu.bypassesGroundScreen)
                {
                    TilePoint stepTile = spawnTile;
                    if (eu.movementPoints > 0 && eu.gridId >= 0 && eu.gridId < static_cast<int>(input.grids.size()))
                    {
                        const MobilityCostGrid & eGrid = input.grids[static_cast<std::size_t>(eu.gridId)];
                        const int eCanon = inputLocalToCanon[static_cast<std::size_t>(eu.gridId)];
                        const auto & spawnFwd = getLiveFwd(eCanon, spawnTile);
                        TilePoint frontTarget = INVALID_TILE;
                        std::int32_t bestFrontTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                        std::int32_t bestFrontCost = std::numeric_limits<std::int32_t>::max();
                        const auto considerFront = [&](TilePoint ft) {
                            if (!eGrid.onGrid(ft.x, ft.y))
                                return;
                            const std::int32_t turns = liveMoveTurnsBetween(
                                eCanon, spawnTile, eu.movementPoints, ft, &spawnFwd);
                            if (turns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                return;
                            const std::size_t fIdx =
                                static_cast<std::size_t>(ft.y) * static_cast<std::size_t>(input.width) +
                                static_cast<std::size_t>(ft.x);
                            const std::int32_t c = fIdx < spawnFwd.size()
                                ? spawnFwd[fIdx] : std::numeric_limits<std::int32_t>::max();
                            if (turns < bestFrontTurns || (turns == bestFrontTurns && c < bestFrontCost))
                            {
                                bestFrontTurns = turns;
                                bestFrontCost = c;
                                frontTarget = ft;
                            }
                        };
                        for (const auto & s : input.sites)
                        {
                            if (s.owner == OwnerSign::Ours)
                                considerFront(s.tile);
                        }
                        for (const auto & [fKi, pFriendly] : liveFriendlyUnits)
                        {
                            (void)pFriendly;
                            const auto & fk = knowledge.units()[static_cast<std::size_t>(fKi)];
                            considerFront({fk.x, fk.y});
                        }
                        std::vector<std::int32_t> revFromFront;
                        if (frontTarget != INVALID_TILE)
                        {
                            const std::array<TilePoint, 1> ftArr{frontTarget};
                            revFromFront = buildReverseTurnSteppedTurns(eGrid, ftArr, 0, 0, eu.movementPoints);
                        }
                        std::int32_t bestStepTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                        int bestStepDef = -1;
                        for (const EntryDirection dir : ENTRY_DIRECTIONS)
                        {
                            const StepVector step = entryStep(dir);
                            const int ax = spawnTile.x + step.dx;
                            const int ay = spawnTile.y + step.dy;
                            if (!eGrid.onGrid(ax, ay) || !map.onMap(ax, ay))
                                continue;
                            if (eGrid.cost(ax, ay, dir) == IMPASSABLE_COST)
                                continue;
                            const TilePoint cand{ax, ay};
                            const std::size_t cIdx =
                                static_cast<std::size_t>(ay) * static_cast<std::size_t>(input.width) +
                                static_cast<std::size_t>(ax);
                            const std::int32_t stepTurns = (!revFromFront.empty() && cIdx < revFromFront.size())
                                ? revFromFront[cIdx] : 0;
                            const int def = map.getTerrain(ax, ay) != nullptr
                                ? std::max<qint32>(0, map.getTerrain(ax, ay)->getDefense(&probe)) : 0;
                            if (stepTurns < bestStepTurns || (stepTurns == bestStepTurns && def > bestStepDef))
                            {
                                bestStepTurns = stepTurns;
                                bestStepDef = def;
                                stepTile = cand;
                            }
                        }
                    }
                    if (Terrain * pStepTerrain = map.getTerrain(stepTile.x, stepTile.y))
                        eu.defenseStars = std::max<qint32>(0, pStepTerrain->getDefense(&probe));
                }
                if (delayWave == 0 && eu.canMoveAndFire && !eu.canCapture && !eu.bypassesGroundScreen)
                {
                    input.enemyDirectCapital += survivingCapital;
                    ++input.enemyDirectCount;
                }
                if (delayWave == 0 && eu.bypassesGroundScreen && probe.hasWeapons())
                    input.enemyAirCapital += survivingCapital;
                if (probe.hasWeapons())
                    ++liveEnemyByUnitType[eu.unitType];
                input.enemies.push_back(eu);
                liveEnemyUnits.push_back(&probe);
                if (computeEnemyBlockDenial && delayWave == 0)
                {
                    ProjectedProductionSpawn ps;
                    for (std::size_t si = 0; si < input.sites.size(); ++si)
                    {
                        if (input.sites[si].tile == spawnTile)
                        {
                            ps.siteIdx = static_cast<int>(si);
                            break;
                        }
                    }
                    ps.tile = spawnTile;
                    ps.ownerPlayerId = pEnemy->getPlayerID();
                    ps.templateIdx = tmplIdx;
                    ps.unitId = unitId;
                    ps.cost = cost;
                    ps.hp = eu.hp;
                    ps.gridId = eu.gridId;
                    ps.movementPoints = eu.movementPoints;
                    ps.minRange = eu.minRange;
                    ps.maxRange = eu.maxRange;
                    ps.canMoveAndFire = eu.canMoveAndFire;
                    ps.canCounterOnRangeAttacks = eu.canCounterOnRangeAttacks;
                    ps.isStealthCapable = eu.isStealthCapable;
                    ps.canCapture = eu.canCapture;
                    ps.captureRate = eu.captureRate;
                    ps.hasWeapons = probe.hasWeapons();
                    ps.bypassesGroundScreen = eu.bypassesGroundScreen;
                    ps.ignoresCollision = eu.ignoresCollision;
                    ps.useTerrainDefense = probe.useTerrainDefense();
                    ps.unitType = static_cast<GameEnums::UnitType>(eu.unitType);
                    Unit * pPadOcc = (map.onMap(spawnTile.x, spawnTile.y) &&
                                      map.getTerrain(spawnTile.x, spawnTile.y) != nullptr)
                        ? map.getTerrain(spawnTile.x, spawnTile.y)->getUnit()
                        : nullptr;
                    ps.padOccupiedNow = pPadOcc != nullptr &&
                        (pPadOcc->getOwner() == &player ||
                         (!pPadOcc->isStealthed(&player) && player.getFieldVisible(spawnTile.x, spawnTile.y)));
                    ps.spawnMoveTurn = 2;
                    const std::size_t kCount = knowledge.units().size();
                    ps.baseDamageVsUnitKi.assign(kCount, 0.0);
                    ps.counterFromUnitKi.assign(kCount, 0.0);
                    ps.attackDamageFromUnitKi.assign(kCount, 0.0);
                    ps.canAttackStealthedUnitKi.assign(kCount, 1);
                    ps.unitCanAttackStealthedMeKi.assign(kCount, 1);
                    for (const auto & [fKi, pFriendly] : liveFriendlyUnits)
                    {
                        if (pFriendly == nullptr || fKi < 0 || static_cast<std::size_t>(fKi) >= kCount)
                            continue;
                        const std::size_t uKi = static_cast<std::size_t>(fKi);
                        const auto & fk = knowledge.units()[uKi];
                        const std::int32_t fMinR = std::max<std::int32_t>(1, fk.minRange);
                        const std::int32_t fMaxR = std::max(fMinR, fk.maxRange);
                        const bool fCanCounterRange = queryCanCounterOnRangeAttacks(*pFriendly);
                        if (pFriendly->hasWeapons())
                        {
                            ps.attackDamageFromUnitKi[uKi] = std::max(
                                0.0, oracle.baseDamageWithAmmo(*pFriendly, probe, fMinR, fMinR, fMaxR));
                        }
                        if (probe.hasWeapons())
                        {
                            ps.baseDamageVsUnitKi[uKi] = std::max(
                                0.0, oracle.baseDamageWithAmmo(probe, *pFriendly, eu.minRange, eu.minRange, eu.maxRange));
                            if (pFriendly->hasWeapons() && canCounterAtDist(eu.minRange, fMinR, fMaxR, fCanCounterRange))
                            {
                                ps.counterFromUnitKi[uKi] = std::max(
                                    0.0, oracle.baseDamageWithAmmo(*pFriendly, probe, eu.minRange, fMinR, fMaxR));
                            }
                            if (pFriendly->getActionList().contains(QStringLiteral("ACTION_STEALTH")))
                            {
                                const bool fWasHidden = pFriendly->getHidden();
                                if (!fWasHidden)
                                    pFriendly->setHidden(true);
                                ps.canAttackStealthedUnitKi[uKi] = probe.canAttackStealthedUnit(pFriendly) ? 1 : 0;
                                if (!fWasHidden)
                                    pFriendly->setHidden(false);
                            }
                        }
                        if (eu.isStealthCapable)
                        {
                            const bool pWasHidden = probe.getHidden();
                            probe.setHidden(true);
                            ps.unitCanAttackStealthedMeKi[uKi] =
                                (pFriendly->hasWeapons() && pFriendly->canAttackStealthedUnit(&probe)) ? 1 : 0;
                            probe.setHidden(pWasHidden);
                        }
                    }
                    input.projectedEnemySpawns.push_back(std::move(ps));
                }
            };

            adjustOperationalCostsForSide(
                eInp, eTargetUnits, *pEnemy, eOwnLiveUnits,
                [&](std::size_t ti) -> Unit * { return ti < eTemplateProbes.size() ? eTemplateProbes[ti] : nullptr; });
            measureDomainCorridorWidths(eInp, nullptr, &eTargetUnits, eTargetUnits.size());
            plS3Prep += profElapsedMs(profStepT);
            profStepT = profNow();
            UnifiedProductionModel eModel0(eInp, collectPrecomputedForward(eCanonToLocal, false));
            const ProductionPlan ePlan0 = openWave0Tiles.empty()
                ? ProductionPlan{.remainingFunds = eWave0Budget}
                : eModel0.planBuilds(openWave0Tiles, eWave0Budget);
            for (const auto & ord : ePlan0.orders)
                appendProjectedEnemy(ord.unitId, ord.tile, ord.cost, ord.survivingCapital, 0, ord.templateIndex);
            plS3Em0 += profElapsedMs(profStepT);
            profStepT = profNow();

            std::optional<UnifiedProductionModel> eModel1;
            ProductionPlan ePlan1;
            const MilliFunds eWave1Budget = std::max<MilliFunds>(0, ePlan0.remainingFunds + eIncome - eInp.nextTurnRepairBill);
            const std::int32_t eRollH = std::max<std::int32_t>(1, eInp.horizonTurns);
            const MilliFunds eLiveCombatBase = eInp.totalFriendlyCombatCapital;
            std::vector<MilliFunds> eRolledCap(static_cast<std::size_t>(eRollH), eLiveCombatBase);
            MilliFunds eAccCap = eLiveCombatBase;
            for (const auto & ord : ePlan0.orders)
            {
                if (ord.templateIndex >= 0 &&
                    static_cast<std::size_t>(ord.templateIndex) < eInp.templates.size() &&
                    eInp.templates[static_cast<std::size_t>(ord.templateIndex)].hasWeapons)
                {
                    eAccCap += std::max<MilliFunds>(0, ord.survivingCapital);
                }
            }
            eRolledCap[0] = eAccCap;
            MilliFunds eMaxBuildableCost = 0;
            for (const auto & es : eInp.sites)
            {
                if (es.owner != OwnerSign::Ours)
                    continue;
                for (const int ti : es.buildableTemplateIndices)
                {
                    if (ti >= 0 && static_cast<std::size_t>(ti) < eInp.templates.size())
                        eMaxBuildableCost = std::max(eMaxBuildableCost, eInp.templates[static_cast<std::size_t>(ti)].cost);
                }
            }
            const auto enemyCrossesHigherTier = [&](MilliFunds prevB, MilliFunds nextB) -> bool {
                for (const auto & es : eInp.sites)
                {
                    if (es.owner != OwnerSign::Ours)
                        continue;
                    for (const int ti : es.buildableTemplateIndices)
                    {
                        if (ti < 0 || static_cast<std::size_t>(ti) >= eInp.templates.size())
                            continue;
                        const MilliFunds c = eInp.templates[static_cast<std::size_t>(ti)].cost;
                        if (c > prevB && c <= nextB)
                            return true;
                    }
                }
                return false;
            };
            // Roll enemy model across tau = 1..H-1 while banking unlocks higher-tier threats (or Wave 1 block-denial needs eModel1).
            {
                ProductionModelInput curEInp = eInp;
                const UnifiedProductionModel * curModelPtr = &eModel0;
                std::optional<UnifiedProductionModel> rollingModel;
                ProductionPlan prevPlan = ePlan0;
                MilliFunds prevBudget = eWave0Budget;
                std::int32_t rolledUpTo = 0;
                for (std::int32_t tau = 1; tau < eRollH; ++tau)
                {
                    const MilliFunds repairTau = (tau == 1) ? eInp.nextTurnRepairBill
                        : ((tau == 2) ? eWave2RepairDrain : 0);
                    const MilliFunds waveBudget = std::max<MilliFunds>(0, prevPlan.remainingFunds + eIncome - repairTau);
                    const bool needWave1Blk = tau == 1 && computeEnemyBlockDenial && waveBudget > 0 &&
                        openWave0Tiles.size() < allEnemyTiles.size();
                    const bool bankedUnlock = waveBudget > 0 && prevPlan.remainingFunds > 0 &&
                        prevBudget < eMaxBuildableCost && waveBudget > prevBudget &&
                        (prevPlan.choseSave || enemyCrossesHigherTier(prevBudget, waveBudget));
                    if (!needWave1Blk && !bankedUnlock)
                        break;
                    curEInp.currentFunds = waveBudget;
                    curEInp.nextTurnRepairBill = (tau == 1) ? std::min(waveBudget + eIncome, eWave2RepairDrain) : 0;
                    curEInp.wave2RepairBill = 0;
                    curModelPtr->carryPurchasesForward(curEInp, prevPlan);
                    UnifiedProductionModel nextMdl = curModelPtr->cloneForNextWave(curEInp);
                    const ProductionPlan tauPlan = nextMdl.planBuilds(allEnemyTiles, waveBudget);
                    if (tau == 1)
                    {
                        ePlan1 = tauPlan;
                        eModel1.emplace(nextMdl);
                    }
                    for (const auto & ord : tauPlan.orders)
                    {
                        if (ord.templateIndex < 0 ||
                            static_cast<std::size_t>(ord.templateIndex) >= eInp.templates.size())
                        {
                            continue;
                        }
                        const auto & et = eInp.templates[static_cast<std::size_t>(ord.templateIndex)];
                        if (et.hasWeapons)
                            eAccCap += std::max<MilliFunds>(0, ord.survivingCapital);
                        // Feed multi-turn banked threats into counter thresholds (time-weighted, never as free Wave-0 kill pinatas).
                        if (ord.cost > eWave0Budget && et.hasWeapons)
                        {
                            const MilliFunds weightedThreat =
                                (ord.cost * static_cast<MilliFunds>(eRollH - tau)) / eRollH;
                            if (et.bypassesGroundDefense)
                                input.enemyAirCapital += weightedThreat;
                            else if (et.isStealthCapable)
                                input.enemySubCapital += weightedThreat;
                            else if ((et.unitType & GameEnums::UnitType_Naval) != 0 && et.canMoveAndFire)
                                input.enemyNavalDirectCapital += weightedThreat;
                            else if (et.canMoveAndFire && !et.canCapture)
                                input.enemyDirectCapital += weightedThreat;
                        }
                    }
                    eRolledCap[static_cast<std::size_t>(tau)] = eAccCap;
                    rolledUpTo = tau;
                    prevPlan = tauPlan;
                    prevBudget = waveBudget;
                    rollingModel.emplace(std::move(nextMdl));
                    curModelPtr = &(*rollingModel);
                }
                const MilliFunds steadyStep = eSiteMaxCapSum > 0
                    ? std::min(std::max<MilliFunds>(0, eIncome), eSiteMaxCapSum)
                    : std::max<MilliFunds>(0, eIncome);
                for (std::int32_t tau = rolledUpTo + 1; tau < eRollH; ++tau)
                {
                    eAccCap += steadyStep;
                    eRolledCap[static_cast<std::size_t>(tau)] = eAccCap;
                }
            }
            for (std::size_t tau = 0; tau < totalEnemyFutureCombatCap.size() && tau < eRolledCap.size(); ++tau)
                totalEnemyFutureCombatCap[tau] += std::max<MilliFunds>(0, eRolledCap[tau] - eLiveCombatBase);
            plS3Em1 += profElapsedMs(profStepT);
            profStepT = profNow();
            if (computeEnemyBlockDenial)
            {
                const auto tileBuiltIn = [](const ProductionPlan & plan, TilePoint t) {
                    return std::ranges::any_of(plan.orders, [&](const ProductionBuildOrder & ord) {
                        return ord.tile == t;
                    });
                };
                const auto anyFriendlyNearSite = [&](TilePoint sTile) -> bool {
                    for (const auto & [ki, pFriendly] : liveFriendlyUnits)
                    {
                        if (pFriendly == nullptr || pFriendly->getHp() <= 0.0)
                            continue;
                        const auto & fk = knowledge.units()[static_cast<std::size_t>(ki)];
                        const TilePoint fTile{fk.x, fk.y};
                        if (fTile == sTile)
                            return true;
                        const std::int32_t fMp = std::max<std::int32_t>(1, fk.movementPoints);
                        // Conservative lower-bound prune (MobilityCostGrid step costs >= 1, +1 for transport unload).
                        if (manhattanDistance(fTile, sTile) > fMp + 1)
                            continue;
                        const int fCanon = ensurePlayerUnitCanonGrid(player, pFriendly->getUnitID());
                        if (liveMoveTurnsBetween(fCanon, fTile, fMp, sTile) <= 1)
                            return true;
                        if (pFriendly->getLoadingPlace() > 0 && pFriendly->getLoadedUnitCount() > 0)
                        {
                            for (const EntryDirection dir : ENTRY_DIRECTIONS)
                            {
                                const StepVector step = entryStep(dir);
                                const TilePoint adj{sTile.x + step.dx, sTile.y + step.dy};
                                if (liveMoveTurnsBetween(fCanon, fTile, fMp, adj) <= 1)
                                    return true;
                            }
                        }
                    }
                    return false;
                };
                enum class BlkJobKind { OpenWave0Without, HomeOccupiedWith, Wave1Without };
                struct BlkJob
                {
                    TilePoint sTile{INVALID_TILE};
                    BlkJobKind kind{BlkJobKind::OpenWave0Without};
                    bool onHomeLand{false};
                    std::vector<TilePoint> siteList;
                };
                std::vector<BlkJob> blkJobs;
                blkJobs.reserve(allEnemyTiles.size() * 2);
                bool anyWave1Blk = false;
                for (const TilePoint sTile : allEnemyTiles)
                {
                    // enemySiteBlockDenial is only read when a live friendly unit steps onto sTile on F0.
                    if (!anyFriendlyNearSite(sTile))
                        continue;
                    const bool onHomeLand = isOnHomeLandmass(sTile);
                    const bool isOpenWave0 = std::ranges::find(openWave0Tiles, sTile) != openWave0Tiles.end();
                    if (isOpenWave0)
                    {
                        if (!tileBuiltIn(ePlan0, sTile))
                            continue;
                        BlkJob job;
                        job.sTile = sTile;
                        job.kind = BlkJobKind::OpenWave0Without;
                        job.onHomeLand = onHomeLand;
                        job.siteList.reserve(openWave0Tiles.size());
                        for (const TilePoint t : openWave0Tiles)
                        {
                            if (t != sTile)
                                job.siteList.push_back(t);
                        }
                        blkJobs.push_back(std::move(job));
                    }
                    else
                    {
                        Unit * pOcc = (map.onMap(sTile.x, sTile.y) && map.getTerrain(sTile.x, sTile.y) != nullptr)
                            ? map.getTerrain(sTile.x, sTile.y)->getUnit() : nullptr;
                        const bool occupiedCanVacateWave0 = pOcc != nullptr && pOcc->getOwner() != nullptr &&
                            (knowledge.relation(pOcc->getOwner()->getPlayerID()) == Relation::Own ||
                             (pOcc->getOwner() == pEnemy && pOcc->getMovementpoints(QPoint(sTile.x, sTile.y)) > 0));
                        // Any site occupied by our blocker or a mobile enemy unit threatens an immediate E0 spawn if left open.
                        if (onHomeLand || occupiedCanVacateWave0)
                        {
                            BlkJob job;
                            job.sTile = sTile;
                            job.kind = BlkJobKind::HomeOccupiedWith;
                            job.onHomeLand = onHomeLand;
                            job.siteList = openWave0Tiles;
                            job.siteList.push_back(sTile);
                            blkJobs.push_back(std::move(job));
                        }
                        if (!onHomeLand && eModel1.has_value() && tileBuiltIn(ePlan1, sTile))
                        {
                            BlkJob job;
                            job.sTile = sTile;
                            job.kind = BlkJobKind::Wave1Without;
                            job.onHomeLand = false;
                            job.siteList.reserve(allEnemyTiles.size());
                            for (const TilePoint t : allEnemyTiles)
                            {
                                if (t != sTile)
                                    job.siteList.push_back(t);
                            }
                            anyWave1Blk = true;
                            blkJobs.push_back(std::move(job));
                        }
                    }
                }
                const auto evalBlkJob = [&](const BlkJob & job,
                                            const UnifiedProductionModel & mdl0,
                                            const UnifiedProductionModel * mdl1) -> MilliFunds {
                    MilliFunds marginal = 0;
                    if (job.kind == BlkJobKind::OpenWave0Without)
                    {
                        const MilliFunds withoutVal = job.siteList.empty()
                            ? ePlan0.saveOnlyValue : mdl0.planBuilds(job.siteList, eWave0Budget).totalValue;
                        marginal = std::max<MilliFunds>(0, ePlan0.totalValue - withoutVal);
                    }
                    else if (job.kind == BlkJobKind::HomeOccupiedWith)
                    {
                        const ProductionPlan planWith = mdl0.planBuilds(job.siteList, eWave0Budget);
                        if (tileBuiltIn(planWith, job.sTile))
                        {
                            const MilliFunds baseVal = openWave0Tiles.empty()
                                ? planWith.saveOnlyValue : ePlan0.totalValue;
                            marginal = std::max<MilliFunds>(0, planWith.totalValue - baseVal);
                        }
                    }
                    else if (mdl1 != nullptr)
                    {
                        const MilliFunds withoutVal = job.siteList.empty()
                            ? ePlan1.saveOnlyValue : mdl1->planBuilds(job.siteList, eWave1Budget).totalValue;
                        marginal = std::max<MilliFunds>(0, ePlan1.totalValue - withoutVal);
                    }
                    return marginal;
                };
                std::vector<MilliFunds> blkVals(blkJobs.size(), 0);
                const int blkThreads = resolvedUnifiedThreadCount();
                if (blkJobs.size() >= 2 && blkThreads > 1 && !detail::threadLocalInUnifiedPool())
                {
                    const int numWorkers = std::min(blkThreads, static_cast<int>(blkJobs.size()));
                    std::vector<UnifiedProductionModel> wModels0;
                    std::vector<UnifiedProductionModel> wModels1;
                    wModels0.reserve(static_cast<std::size_t>(numWorkers));
                    for (int w = 0; w < numWorkers; ++w)
                        wModels0.push_back(eModel0.cloneForParallelWorker());
                    if (anyWave1Blk && eModel1.has_value())
                    {
                        wModels1.reserve(static_cast<std::size_t>(numWorkers));
                        for (int w = 0; w < numWorkers; ++w)
                            wModels1.push_back(eModel1->cloneForParallelWorker());
                    }
                    UnifiedThreadPool::instance().parallelFor(
                        static_cast<int>(blkJobs.size()), numWorkers,
                        [&](int workerIdx, int jIdx) {
                            const UnifiedProductionModel * m1Ptr =
                                (static_cast<std::size_t>(workerIdx) < wModels1.size())
                                    ? &wModels1[static_cast<std::size_t>(workerIdx)]
                                    : nullptr;
                            blkVals[static_cast<std::size_t>(jIdx)] = evalBlkJob(
                                blkJobs[static_cast<std::size_t>(jIdx)],
                                wModels0[static_cast<std::size_t>(workerIdx)],
                                m1Ptr);
                        });
                }
                else
                {
                    const UnifiedProductionModel * m1Ptr = eModel1.has_value() ? &(*eModel1) : nullptr;
                    for (std::size_t jIdx = 0; jIdx < blkJobs.size(); ++jIdx)
                        blkVals[jIdx] = evalBlkJob(blkJobs[jIdx], eModel0, m1Ptr);
                }
                for (std::size_t jIdx = 0; jIdx < blkJobs.size(); ++jIdx)
                {
                    if (blkVals[jIdx] > 0)
                    {
                        auto & dst = enemyBlockDenialByTile[std::pair{blkJobs[jIdx].sTile.x, blkJobs[jIdx].sTile.y}];
                        dst = std::max(dst, blkVals[jIdx]);
                    }
                }
            }
            plS3Blk += profElapsedMs(profStepT);
            profStepT = profNow();
        }

        // 3b. Inject legitimately remembered hidden stealth enemies (any unit type) for generic DamageOracle counter demand.
        if (!rememberedStealthEnemies.empty())
        {
            for (const auto & rs : rememberedStealthEnemies)
            {
                if (rs.unitId.isEmpty() || rs.lastSeenHp <= 0.0 || rs.replacementCost <= 0 ||
                    rs.lastSeenTile == INVALID_TILE || rs.ownerId < 0 || rs.ownerId >= map.getPlayerCount())
                {
                    continue;
                }
                Player * pRsOwner = map.getPlayer(rs.ownerId);
                if (pRsOwner == nullptr || !player.isEnemy(pRsOwner))
                    continue;
                bool alreadyVisible = false;
                if (rs.engineUnitId != NO_UNIT)
                {
                    for (std::size_t ei = 0; ei < liveEnemyCount && ei < liveEnemyUnits.size(); ++ei)
                    {
                        if (liveEnemyUnits[ei] != nullptr && liveEnemyUnits[ei]->getUniqueID() == rs.engineUnitId)
                        {
                            alreadyVisible = true;
                            break;
                        }
                    }
                }
                if (alreadyVisible)
                    continue;
                Unit & probe = getEnemyProbe(*pRsOwner, rs.unitId);
                const QPoint pos(rs.lastSeenTile.x, rs.lastSeenTile.y);
                ProductionEnemyUnit eu;
                eu.knowledgeUnitIndex = NO_UNIT;
                eu.tile = rs.lastSeenTile;
                eu.replacementCost = rs.replacementCost;
                eu.hp = std::clamp(rs.lastSeenHp, 0.0, UNIFIED_PROD_FULL_HP);
                eu.movementPoints = rs.movement > 0 ? rs.movement : std::max<qint32>(0, probe.getMovementpoints(pos));
                eu.minRange = std::max<qint32>(1, probe.getMinRange(pos));
                eu.maxRange = std::max<qint32>(1, probe.getMaxRange(pos));
                eu.canMoveAndFire = probe.canMoveAndFire(pos);
                eu.canCounterOnRangeAttacks = queryCanCounterOnRangeAttacks(probe);
                eu.canCapture = probe.canCapture();
                eu.captureRate = eu.canCapture ? std::max<std::int32_t>(0, probe.getCaptureRate(pos)) : 0;
                eu.unitType = rs.unitType != 0 ? rs.unitType : probe.getUnitType();
                eu.bypassesGroundScreen = !probe.useTerrainDefense();
                eu.ignoresCollision = probe.getIgnoreUnitCollision();
                eu.isStealthCapable = true;
                eu.isProjected = false;
                eu.repairsOnTile = false;
                if (eu.movementPoints > 0)
                {
                    eu.gridId = ensureInputGrid(*pRsOwner, rs.unitId);
                    trackLegacyEnemyGrid(pRsOwner->getPlayerID(), rs.unitId);
                }
                if (probe.hasWeapons())
                {
                    const MilliFunds liveCap = static_cast<MilliFunds>(std::llround(
                        static_cast<double>(eu.replacementCost) * (eu.hp / UNIFIED_PROD_FULL_HP)));
                    input.totalEnemyCombatCapital += liveCap;
                    if (eu.bypassesGroundScreen)
                        input.enemyAirCapital += liveCap;
                    input.enemySubCapital += liveCap;
                    ++liveEnemyByUnitType[eu.unitType];
                }
                input.enemies.push_back(eu);
                liveEnemyUnits.push_back(&probe);
            }
        }

        {
            std::vector<Unit *> ownLiveUnitsForAdj;
            ownLiveUnitsForAdj.reserve(liveFriendlyUnits.size());
            for (const auto & [ki, pU] : liveFriendlyUnits)
            {
                (void)ki;
                if (pU != nullptr && pU->getOwner() == &player)
                    ownLiveUnitsForAdj.push_back(pU);
            }
            adjustOperationalCostsForSide(
                input, liveEnemyUnits, player, ownLiveUnitsForAdj,
                [&](std::size_t ti) -> Unit * { return ti < templateProbes.size() ? templateProbes[ti].get() : nullptr; });
        }

        // 4. Compute exact existing friendly coverage on each enemy unit, allocating specialized responders first.
        plS3Prep += profElapsedMs(profStepT);
        profStepT = profNow();
        std::vector<Unit *> airProbeCheck;
        std::vector<Unit *> stealthProbeCheck;
        for (std::size_t ei = 0; ei < input.enemies.size() && ei < liveEnemyUnits.size(); ++ei)
        {
            if (input.enemies[ei].isStealthCapable && input.enemies[ei].hp > 0.0 && liveEnemyUnits[ei] != nullptr)
                stealthProbeCheck.push_back(liveEnemyUnits[ei]);
        }
        const bool hadLiveStealthProbe = !stealthProbeCheck.empty();
        for (std::size_t ti = 0; ti < input.templates.size(); ++ti)
        {
            const auto & tmpl = input.templates[ti];
            if (tmpl.bypassesGroundDefense && tmpl.hasWeapons)
                airProbeCheck.push_back(templateProbes[ti].get());
            if (!hadLiveStealthProbe && tmpl.isStealthCapable && tmpl.hasWeapons)
                stealthProbeCheck.push_back(templateProbes[ti].get());
        }
        struct LiveFriendlyPlan
        {
            std::size_t orderIdx{0};
            std::size_t targetCount{0};
        };
        struct PositiveEnemyTrade
        {
            std::size_t ei{0};
            double trade{0.0};
            double liveCap{0.0};
        };
        std::vector<LiveFriendlyPlan> friendlyOrder;
        friendlyOrder.reserve(liveFriendlyUnits.size());
        std::vector<std::vector<PositiveEnemyTrade>> friendlyPositiveTrades(liveFriendlyUnits.size());
        for (std::size_t fi = 0; fi < liveFriendlyUnits.size(); ++fi)
        {
            const auto & [ki, pFriendly] = liveFriendlyUnits[fi];
            const auto & known = knowledge.units()[static_cast<std::size_t>(ki)];
            const double fHp = std::max(0.0, static_cast<double>(pFriendly->getHp()));
            if (known.hasWeapons && fHp > 0.0)
            {
                const qint32 minR = std::max<qint32>(1, known.minRange);
                const qint32 maxR = std::max<qint32>(1, known.maxRange);
                const MilliFunds fCost = toMilliFunds(std::max<qint32>(0, pFriendly->getUnitCosts()));
                const MilliFunds fLiveCap = static_cast<MilliFunds>(
                    std::llround(static_cast<double>(fCost) * (fHp / UNIFIED_PROD_FULL_HP)));
                const bool countersAir = std::ranges::any_of(airProbeCheck, [&](Unit * pAir) {
                    const double d = oracle.baseDamageWithAmmo(*pFriendly, *pAir, minR, minR, maxR);
                    return (d / UNIFIED_PROD_HP_PERCENT_PER_STEP) * 2.0 >= UNIFIED_PROD_FULL_HP;
                });
                if (countersAir)
                    input.friendlyAntiAirCapital += fLiveCap;
                if (!stealthProbeCheck.empty())
                {
                    const bool countersStealth = std::ranges::any_of(stealthProbeCheck, [&](Unit * pStealth) {
                        if (!unitCanHitStealthedTarget(*pFriendly, *pStealth))
                            return false;
                        const double d = oracle.baseDamageWithAmmo(*pFriendly, *pStealth, minR, minR, maxR);
                        return (d / UNIFIED_PROD_HP_PERCENT_PER_STEP) * 2.0 >= UNIFIED_PROD_FULL_HP;
                    });
                    if (countersStealth)
                        input.friendlyAntiSubCapital += fLiveCap;
                }
                ProductionUnitTemplate fTmpl;
                fTmpl.cost = fCost;
                fTmpl.canMoveAndFire = known.canMoveAndFire;
                fTmpl.canCounterOnRangeAttacks = queryCanCounterOnRangeAttacks(*pFriendly);
                fTmpl.minRange = minR;
                fTmpl.maxRange = maxR;
                auto & trades = friendlyPositiveTrades[fi];
                for (std::size_t ei = 0; ei < input.enemies.size(); ++ei)
                {
                    Unit * pEnemy = liveEnemyUnits[ei];
                    const auto & enemy = input.enemies[ei];
                    if (pEnemy == nullptr || enemy.hp <= 0.0 || enemy.replacementCost <= 0)
                        continue;
                    const bool enemyRequiresAntiStealth =
                        enemy.isStealthCapable && (pEnemy->getHidden() || enemy.knowledgeUnitIndex == NO_UNIT);
                    if (enemyRequiresAntiStealth && !unitCanHitStealthedTarget(*pFriendly, *pEnemy))
                        continue;
                    const double rawDmg = oracle.baseDamageWithAmmo(
                        *pFriendly, *pEnemy, fTmpl.minRange, fTmpl.minRange, fTmpl.maxRange);
                    if (rawDmg <= 0.0)
                        continue;
                    const bool enemyCanCounterUs =
                        (!pFriendly->isStatusStealthed() || pEnemy->canAttackStealthedUnit(pFriendly)) &&
                        canCounterAtDist(fTmpl.minRange, enemy.minRange, enemy.maxRange, enemy.canCounterOnRangeAttacks);
                    const double retDmg = enemyCanCounterUs
                        ? std::max(0.0, oracle.baseDamageWithAmmo(
                              *pEnemy, *pFriendly, fTmpl.minRange, enemy.minRange, enemy.maxRange))
                        : 0.0;
                    const double trade = UnifiedProductionModel::firstStrikeNetTrade(
                        fTmpl, enemy, rawDmg * (fHp / UNIFIED_PROD_FULL_HP), retDmg, fTmpl.minRange,
                        input.useAdvanceWars4DamageFormula, input.terrainDefensePerStarPct,
                        input.hpDefenseReduction);
                    if (trade > 0.0)
                    {
                        const double liveCap =
                            (static_cast<double>(enemy.replacementCost) * enemy.hp) / UNIFIED_PROD_FULL_HP;
                        trades.push_back({ei, trade, liveCap});
                    }
                }
            }
            friendlyOrder.push_back({fi, friendlyPositiveTrades[fi].size()});
        }
        std::stable_sort(friendlyOrder.begin(), friendlyOrder.end(), [](const LiveFriendlyPlan & a, const LiveFriendlyPlan & b) {
            return std::tuple{a.targetCount, a.orderIdx} < std::tuple{b.targetCount, b.orderIdx};
        });
        const auto applyLiveFriendlyCoverageFor = [&](const LiveFriendlyPlan & fpPlan) {
            const auto & [ki, pFriendly] = liveFriendlyUnits[fpPlan.orderIdx];
            pumpUiEventsIfDue();
            const auto & trades = friendlyPositiveTrades[fpPlan.orderIdx];
            if (trades.empty())
                return;
            const auto & fKnown = knowledge.units()[static_cast<std::size_t>(ki)];
            const double fHp = std::max(0.0, static_cast<double>(pFriendly->getHp()));
            const MilliFunds fCost = toMilliFunds(std::max<qint32>(0, pFriendly->getUnitCosts()));
            const int fMinR = std::max<int>(1, fKnown.minRange);
            const int fMaxR = std::max<int>(fMinR, fKnown.maxRange);
            Player & fOwner = pFriendly->getOwner() != nullptr ? *pFriendly->getOwner() : player;
            const std::vector<std::int32_t> * fFwd = nullptr;
            if (fKnown.movementPoints > 0)
                fFwd = &getLiveFwd(ensurePlayerUnitCanonGrid(fOwner, fKnown.unitId), {fKnown.x, fKnown.y});
            struct LiveCovCand
            {
                std::size_t ei{0};
                double share{0.0};
                double liveCap{0.0};
                int isAir{0};
                MilliFunds cost{0};
                std::int32_t arriveTurn{UNIFIED_PROD_UNREACHABLE_TURNS};
            };
            std::vector<LiveCovCand> contribs;
            contribs.reserve(trades.size());
            for (const auto & tr : trades)
            {
                const auto & enemy = input.enemies[tr.ei];
                if (tr.liveCap <= 0.0)
                    continue;
                const std::int32_t strikeT = minTurnsToStrikeTile(
                    fFwd, {fKnown.x, fKnown.y}, fKnown.movementPoints, fKnown.canMoveAndFire,
                    fMinR, fMaxR, enemy.tile);
                if (strikeT >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    continue;
                const std::int32_t arrT = std::max<std::int32_t>(1, strikeT + (fKnown.hasMoved ? 1 : 0));
                if (arrT >= input.horizonTurns)
                    continue;
                const double share = std::min(1.0, tr.trade / tr.liveCap);
                if (share > 0.0)
                    contribs.push_back({tr.ei, share, tr.liveCap, enemy.bypassesGroundScreen ? 1 : 0, enemy.replacementCost, arrT});
            }
            if (!contribs.empty())
            {
                std::stable_sort(contribs.begin(), contribs.end(), [](const LiveCovCand & a, const LiveCovCand & b) {
                    return std::tuple{a.isAir, a.cost, a.share} > std::tuple{b.isAir, b.cost, b.share};
                });
                // Conserve each live friendly's capital budget across enemies without capping cumulative army coverage at 1.0.
                const double capBudget = (static_cast<double>(fCost) * fHp) / UNIFIED_PROD_FULL_HP;
                double claimedCap = 0.0;
                for (std::size_t idx = 0; idx < contribs.size(); ++idx)
                {
                    const auto & c = contribs[idx];
                    double effShare = c.share;
                    if (idx > 0)
                    {
                        const double remCapBudget = std::max(0.0, capBudget - claimedCap);
                        if (remCapBudget <= 0.0)
                            break;
                        effShare = std::min(effShare, remCapBudget / c.liveCap);
                    }
                    if (effShare <= 0.0)
                        continue;
                    input.enemies[c.ei].initialFriendlyCoverage += effShare;
                    if (c.arriveTurn < input.enemies[c.ei].initialThreatStopTurn)
                        input.enemies[c.ei].initialThreatStopTurn = c.arriveTurn;
                    claimedCap += effShare * c.liveCap;
                }
            }
        };
        // Defer live cappers until after claimLiveCappersSimultaneously so committed cappers do not double-act as combat coverers.
        std::vector<LiveFriendlyPlan> deferredCapperCovPlans;
        for (const auto & fpPlan : friendlyOrder)
        {
            const int ki = liveFriendlyUnits[fpPlan.orderIdx].first;
            const auto & fKnown = knowledge.units()[static_cast<std::size_t>(ki)];
            if (fKnown.canCapture && fKnown.captureRate > 0)
            {
                deferredCapperCovPlans.push_back(fpPlan);
                continue;
            }
            applyLiveFriendlyCoverageFor(fpPlan);
        }
        // In multi-faction FFA matches, model mutual engagement between mutually hostile opponents on their own front.
        if (enemySitesByOwner.size() > 1 && liveEnemyCount > 1)
        {
            std::vector<TilePoint> ourSiteTiles;
            for (const auto & s : input.sites)
            {
                if (s.owner == OwnerSign::Ours)
                    ourSiteTiles.push_back(s.tile);
            }
            std::vector<int> liveEnemyCanon(liveEnemyCount, -1);
            std::vector<std::int32_t> minTurnsToOurs(liveEnemyCount, UNIFIED_PROD_UNREACHABLE_TURNS);
            for (std::size_t ei = 0; ei < liveEnemyCount; ++ei)
            {
                Unit * pE = liveEnemyUnits[ei];
                const auto & euE = input.enemies[ei];
                if (pE == nullptr || pE->getOwner() == nullptr || euE.hp <= 0.0 || euE.tile == INVALID_TILE)
                    continue;
                const int eCanon = ensurePlayerUnitCanonGrid(*pE->getOwner(), pE->getUnitID());
                liveEnemyCanon[ei] = eCanon;
                const auto & eFwd = getLiveFwd(eCanon, euE.tile);
                std::int32_t bestT = UNIFIED_PROD_UNREACHABLE_TURNS;
                for (const TilePoint os : ourSiteTiles)
                {
                    const std::int32_t t = pE->hasWeapons()
                        ? minTurnsToStrikeTile(&eFwd, euE.tile, euE.movementPoints, euE.canMoveAndFire,
                                               euE.minRange, euE.maxRange, os)
                        : liveMoveTurnsBetween(eCanon, euE.tile, std::max<std::int32_t>(1, euE.movementPoints), os, &eFwd);
                    bestT = std::min(bestT, t);
                }
                minTurnsToOurs[ei] = bestT;
            }
            for (std::size_t ea = 0; ea < liveEnemyCount; ++ea)
            {
                Unit * pA = liveEnemyUnits[ea];
                const auto & euA = input.enemies[ea];
                if (pA == nullptr || pA->getOwner() == nullptr || !pA->hasWeapons() || euA.hp <= 0.0 ||
                    liveEnemyCanon[ea] < 0)
                {
                    continue;
                }
                const auto & aFwd = getLiveFwd(liveEnemyCanon[ea], euA.tile);
                ProductionUnitTemplate aTmpl;
                aTmpl.cost = euA.replacementCost;
                aTmpl.canMoveAndFire = euA.canMoveAndFire;
                aTmpl.canCounterOnRangeAttacks = euA.canCounterOnRangeAttacks;
                aTmpl.minRange = euA.minRange;
                aTmpl.maxRange = euA.maxRange;
                struct RivalCovCand
                {
                    std::size_t eb{0};
                    double share{0.0};
                    std::int32_t dist{0};
                    MilliFunds cost{0};
                };
                std::vector<RivalCovCand> rivalCands;
                for (std::size_t eb = 0; eb < liveEnemyCount; ++eb)
                {
                    if (eb == ea) continue;
                    Unit * pB = liveEnemyUnits[eb];
                    const auto & euB = input.enemies[eb];
                    if (pB == nullptr || pB->getOwner() == nullptr || !pA->getOwner()->isEnemy(pB->getOwner()))
                        continue;
                    const double rem = std::max(0.0, 1.0 - std::max(0.0, euB.initialFriendlyCoverage));
                    if (rem <= 0.0 || euB.hp <= 0.0 || euB.replacementCost <= 0 || euB.tile == INVALID_TILE)
                        continue;
                    const std::int32_t abTurns = minTurnsToStrikeTile(
                        &aFwd, euA.tile, euA.movementPoints, euA.canMoveAndFire, euA.minRange, euA.maxRange, euB.tile);
                    if (abTurns >= UNIFIED_PROD_UNREACHABLE_TURNS || abTurns >= minTurnsToOurs[eb])
                        continue;
                    const double rawDmg = oracle.baseDamageWithAmmo(*pA, *pB, aTmpl.minRange, aTmpl.minRange, aTmpl.maxRange);
                    if (rawDmg <= 0.0)
                        continue;
                    const double scaledDmg = rawDmg * (euA.hp / UNIFIED_PROD_FULL_HP);
                    const double retDmg = canCounterAtDist(
                        aTmpl.minRange, euB.minRange, euB.maxRange, euB.canCounterOnRangeAttacks)
                        ? std::max(0.0, oracle.baseDamageWithAmmo(*pB, *pA, aTmpl.minRange, euB.minRange, euB.maxRange))
                        : 0.0;
                    const double trade = UnifiedProductionModel::firstStrikeNetTrade(
                        aTmpl, euB, scaledDmg, retDmg, aTmpl.minRange,
                        input.useAdvanceWars4DamageFormula, input.terrainDefensePerStarPct,
                        input.hpDefenseReduction);
                    const double liveCap = (static_cast<double>(euB.replacementCost) * euB.hp) / UNIFIED_PROD_FULL_HP;
                    if (trade > 0.0 && liveCap > 0.0)
                    {
                        const double share = std::min(rem, trade / liveCap);
                        if (share > 0.0)
                            rivalCands.push_back({eb, share, abTurns, euB.replacementCost});
                    }
                }
                if (!rivalCands.empty())
                {
                    std::stable_sort(rivalCands.begin(), rivalCands.end(), [](const RivalCovCand & x, const RivalCovCand & y) {
                        if (x.dist != y.dist) return x.dist < y.dist;
                        return std::tuple{x.cost, x.share} > std::tuple{y.cost, y.share};
                    });
                    double budgetLeft = 1.0;
                    for (const auto & c : rivalCands)
                    {
                        if (budgetLeft <= 0.0) break;
                        const double alloc = std::min(budgetLeft, c.share);
                        input.enemies[c.eb].initialFriendlyCoverage =
                            std::min(1.0, input.enemies[c.eb].initialFriendlyCoverage + alloc);
                        budgetLeft -= alloc;
                    }
                }
            }
        }

        // 5. Fill exact pairwise damage tables for every buildable template against every enemy unit and template.
        const std::size_t enemyCount = input.enemies.size();
        const std::size_t tmplCount = input.templates.size();
        const bool anyStealthTmpl = std::ranges::any_of(input.templates, [](const ProductionUnitTemplate & t) {
            return t.isStealthCapable;
        });
        const bool anyStealthEnemy = std::ranges::any_of(input.enemies, [](const ProductionEnemyUnit & e) {
            return e.isStealthCapable;
        });
        QPoint ownSamplePos(0, 0);
        for (const auto & s : input.sites)
        {
            if (s.owner == OwnerSign::Ours)
            {
                ownSamplePos = QPoint(s.tile.x, s.tile.y);
                break;
            }
        }
        for (std::size_t ti = 0; ti < tmplCount; ++ti)
        {
            pumpUiEventsIfDue();
            auto & tmpl = input.templates[ti];
            tmpl.baseDamageVsEnemy.assign(enemyCount, -1.0);
            tmpl.returnDamageFromEnemy.assign(enemyCount, 0.0);
            tmpl.enemyFirstStrikeVsMe.assign(enemyCount, 0.0);
            tmpl.counterDamageWhenStruck.assign(enemyCount, 0.0);
            tmpl.weaponSlotVsEnemy.assign(enemyCount, 0);
            tmpl.baseDamageVsTemplate.assign(tmplCount, -1.0);
            if (anyStealthTmpl)
                tmpl.canAttackStealthedTemplate.assign(tmplCount, 0);
            if (anyStealthEnemy)
                tmpl.canAttackStealthedEnemy.assign(enemyCount, 0);
            if (tmpl.isStealthCapable)
                tmpl.enemyCanAttackStealthedMe.assign(enemyCount, 0);
            Unit & probe = *templateProbes[ti];
            if (tmpl.hasWeapons)
            {
                for (std::size_t tj = 0; tj < tmplCount; ++tj)
                {
                    const double rawTt = oracle.baseDamageWithAmmo(
                        probe, *templateProbes[tj], tmpl.minRange, tmpl.minRange, tmpl.maxRange);
                    tmpl.baseDamageVsTemplate[tj] = rawTt > 0.0
                        ? rawTt * effectiveAttackOffenseScale(probe, ownSamplePos, templateProbes[tj].get(), ownSamplePos, false)
                        : rawTt;
                    if (anyStealthTmpl && input.templates[tj].isStealthCapable)
                    {
                        const bool prevH = templateProbes[tj]->getHidden();
                        templateProbes[tj]->setHidden(true);
                        if (probe.canAttackStealthedUnit(templateProbes[tj].get()))
                            tmpl.canAttackStealthedTemplate[tj] = 1;
                        templateProbes[tj]->setHidden(prevH);
                    }
                }
            }
            if (!tmpl.hasWeapons && enemyCount == 0)
                continue;
            for (std::size_t ei = 0; ei < enemyCount; ++ei)
            {
                Unit * pEnemy = liveEnemyUnits[ei];
                const auto & enemy = input.enemies[ei];
                if (pEnemy == nullptr)
                    continue;
                const QPoint enemyPos(enemy.tile.x, enemy.tile.y);
                const bool enemyUsesLiveAmmo = !enemy.isProjected && enemy.spawnDelayTurns == 0 && !enemy.repairsOnTile;
                if (tmpl.isStealthCapable)
                {
                    const bool prevH = probe.getHidden();
                    probe.setHidden(true);
                    if (pEnemy->canAttackStealthedUnit(&probe))
                        tmpl.enemyCanAttackStealthedMe[ei] = 1;
                    probe.setHidden(prevH);
                }
                if (tmpl.hasWeapons)
                {
                    const bool canHitStealth = !enemy.isStealthCapable || unitCanHitStealthedTarget(probe, *pEnemy);
                    if (anyStealthEnemy && enemy.isStealthCapable && canHitStealth)
                        tmpl.canAttackStealthedEnemy[ei] = 1;
                    const bool enemyRequiresAntiStealth =
                        enemy.isStealthCapable && (pEnemy->getHidden() || enemy.knowledgeUnitIndex == NO_UNIT);
                    if (!enemyRequiresAntiStealth || canHitStealth)
                    {
                        const auto [rawDmg, slotIdx] = oracle.bestSlotDamageWithSlot(
                            probe, *pEnemy, tmpl.minRange, tmpl.minRange, tmpl.maxRange, true, true);
                        tmpl.baseDamageVsEnemy[ei] = rawDmg > 0.0
                            ? rawDmg * effectiveAttackOffenseScale(probe, ownSamplePos, pEnemy, enemyPos, false)
                            : rawDmg;
                        tmpl.weaponSlotVsEnemy[ei] = static_cast<std::uint8_t>(std::max<std::int8_t>(0, slotIdx));
                        const bool enemyCanCounterStealth =
                            !tmpl.isStealthCapable ||
                            (ei < tmpl.enemyCanAttackStealthedMe.size() && tmpl.enemyCanAttackStealthedMe[ei] != 0);
                        if (enemyCanCounterStealth &&
                            canCounterAtDist(tmpl.minRange, enemy.minRange, enemy.maxRange, enemy.canCounterOnRangeAttacks))
                        {
                            const double rawRet = enemyUsesLiveAmmo
                                ? oracle.baseDamageAgainst(*pEnemy, probe, tmpl.minRange, enemy.minRange, enemy.maxRange)
                                : oracle.baseDamageWithAmmo(*pEnemy, probe, tmpl.minRange, enemy.minRange, enemy.maxRange);
                            tmpl.returnDamageFromEnemy[ei] = rawRet > 0.0
                                ? rawRet * effectiveAttackOffenseScale(*pEnemy, enemyPos, &probe, ownSamplePos, true)
                                : 0.0;
                        }
                    }
                }
                const double rawStrike = enemyUsesLiveAmmo
                    ? oracle.baseDamageAgainst(*pEnemy, probe, enemy.minRange, enemy.minRange, enemy.maxRange)
                    : oracle.baseDamageWithAmmo(*pEnemy, probe, enemy.minRange, enemy.minRange, enemy.maxRange);
                if (rawStrike > 0.0)
                {
                    tmpl.enemyFirstStrikeVsMe[ei] =
                        rawStrike * effectiveAttackOffenseScale(*pEnemy, enemyPos, &probe, ownSamplePos, false);
                    if (tmpl.hasWeapons &&
                        canCounterAtDist(enemy.minRange, tmpl.minRange, tmpl.maxRange, tmpl.canCounterOnRangeAttacks))
                    {
                        const double rawCtr = oracle.baseDamageWithAmmo(
                            probe, *pEnemy, enemy.minRange, tmpl.minRange, tmpl.maxRange);
                        tmpl.counterDamageWhenStruck[ei] = rawCtr > 0.0
                            ? rawCtr * effectiveAttackOffenseScale(probe, ownSamplePos, pEnemy, enemyPos, true)
                            : 0.0;
                    }
                }
            }
        }

        // 6. Populate exact enemy-site counter threats (only read by UnifiedTeamEvaluator when computeEnemyBlockDenial is true).
        plS45 += profElapsedMs(profStepT);
        profStepT = profNow();
        if (computeEnemyBlockDenial)
        {
            std::map<std::pair<std::int32_t, QString>, int> legacyStep6GridByKey;
            const auto ensureLegacyStep6GridId = [&](Player & enemyPlayer, const QString & unitId) -> int {
                const auto key = std::pair{enemyPlayer.getPlayerID(), unitId};
                if (const auto it = legacyStep6GridByKey.find(key); it != legacyStep6GridByKey.end())
                    return it->second;
                const int gid = nextLegacyGridId++;
                legacyStep6GridByKey.emplace(key, gid);
                return gid;
            };
            std::map<std::pair<int, std::vector<EnemySpawnSigEntry>>, std::vector<std::pair<int, EnemySiteCounterThreat>>>
                enemySiteCountersBySig;
            for (const auto & prop : properties)
            {
                pumpUiEventsIfDue();
                if (!prop.canProduce || knowledge.relation(prop.ownerId) != Relation::Enemy ||
                    !map.onMap(prop.x, prop.y))
                    continue;
                Building * pBuilding = map.getTerrain(prop.x, prop.y)->getBuilding();
                Player * pEnemy = (prop.ownerId >= 0 && prop.ownerId < map.getPlayerCount()) ? map.getPlayer(prop.ownerId) : nullptr;
                if (pBuilding == nullptr || pEnemy == nullptr)
                    continue;
                const MilliFunds enemyBudget = estimateEnemyFunds(pEnemy) + estimateEnemyIncome(pEnemy);
                const QStringList enemyAllowed = pEnemy->getBuildList();

                struct EnemySpawnProbe
                {
                    Unit * unit{nullptr};
                    int gridId{-1};
                    MilliFunds cost{0};
                    std::int32_t move{0};
                    std::int32_t minR{1};
                    std::int32_t maxR{1};
                    bool canMoveAndFire{true};
                };
                std::vector<EnemySpawnProbe> spawns;
                std::vector<EnemySpawnSigEntry> spawnSig;
                const QPoint pos(prop.x, prop.y);
                for (const QString & unitId : pBuilding->getConstructionList())
                {
                    if (!isAllowedForPlayer(unitId, enemyAllowed))
                        continue;
                    Unit & probe = getEnemyProbe(*pEnemy, unitId);
                    const qint32 costFunds = pEnemy->getCosts(unitId, pos);
                    const MilliFunds cost = toMilliFunds(std::max<qint32>(0, costFunds > 0 ? costFunds : probe.getUnitCosts()));
                    if (cost <= 0 || cost > enemyBudget)
                        continue;
                    if (!probe.hasWeapons())
                        continue;
                    const std::int32_t move = std::max<qint32>(0, probe.getMovementpoints(pos));
                    const std::int32_t minR = std::max<qint32>(1, probe.getMinRange(pos));
                    const std::int32_t maxR = std::max<qint32>(1, probe.getMaxRange(pos));
                    const bool canMoveAndFire = probe.canMoveAndFire(pos);
                    const int spGridId = move > 0 ? ensureLegacyStep6GridId(*pEnemy, unitId) : -1;
                    if (!canMoveAndFire)
                        continue;
                    spawns.push_back(EnemySpawnProbe{
                        .unit = &probe,
                        .gridId = spGridId,
                        .cost = cost,
                        .move = move,
                        .minR = minR,
                        .maxR = maxR,
                        .canMoveAndFire = canMoveAndFire,
                    });
                    spawnSig.push_back(EnemySpawnSigEntry{unitId, spGridId, cost, move, minR, maxR, canMoveAndFire});
                }
                const TilePoint siteTile{prop.x, prop.y};
                if (const auto bIt = enemyBlockDenialByTile.find(std::pair{siteTile.x, siteTile.y});
                    bIt != enemyBlockDenialByTile.end() && bIt->second > 0)
                {
                    input.enemySiteBlockValue.emplace(std::pair{siteTile.x, siteTile.y}, bIt->second);
                }
                if (spawns.empty())
                    continue;
                const auto sigKey = std::pair{prop.ownerId, std::move(spawnSig)};
                auto sigIt = enemySiteCountersBySig.find(sigKey);
                if (sigIt == enemySiteCountersBySig.end())
                {
                    std::vector<std::pair<int, EnemySiteCounterThreat>> computed;
                    computed.reserve(liveFriendlyUnits.size());
                    for (const auto & [ki, pFriendly] : liveFriendlyUnits)
                    {
                        const auto & known = knowledge.units()[static_cast<std::size_t>(ki)];
                        const qint32 fCostRaw = player.getCosts(known.unitId, QPoint(known.x, known.y));
                        const MilliFunds fCost =
                            toMilliFunds(std::max<qint32>(0, fCostRaw > 0 ? fCostRaw : pFriendly->getUnitCosts()));
                        const double fHp = std::max(0.0, static_cast<double>(pFriendly->getHp()));
                        EnemySiteCounterThreat bestThreat;
                        double bestTrade = -1.0;
                        double bestRawDmg = 0.0;
                        for (const auto & sp : spawns)
                        {
                            const double dmg = oracle.baseDamageWithAmmo(*sp.unit, *pFriendly, sp.minR, sp.minR, sp.maxR);
                            if (dmg <= 0.0)
                                continue;
                            const std::int32_t fMinR = std::max<std::int32_t>(1, known.minRange);
                            const std::int32_t fMaxR = std::max(fMinR, known.maxRange);
                            const bool fCanCounter = known.hasWeapons &&
                                canCounterAtDist(sp.minR, fMinR, fMaxR, queryCanCounterOnRangeAttacks(*pFriendly));
                            const double ret = fCanCounter
                                ? std::max(0.0, oracle.baseDamageWithAmmo(*pFriendly, *sp.unit, sp.minR, fMinR, fMaxR))
                                : 0.0;
                            const double dealtHp = std::min(fHp, dmg / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                            const double fAfterHp = std::max(0.0, fHp - dealtHp);
                            const double fLoss = (static_cast<double>(fCost) * dealtHp) / UNIFIED_PROD_FULL_HP;
                            const double retHp = fAfterHp > 0.0
                                ? std::min(UNIFIED_PROD_FULL_HP,
                                           (ret * (fAfterHp / UNIFIED_PROD_FULL_HP)) / UNIFIED_PROD_HP_PERCENT_PER_STEP)
                                : 0.0;
                            const double netTrade = fLoss - (static_cast<double>(sp.cost) * retHp) / UNIFIED_PROD_FULL_HP;
                            if (netTrade > bestTrade || (netTrade == bestTrade && dmg > bestRawDmg))
                            {
                                bestTrade = netTrade;
                                bestRawDmg = dmg;
                                bestThreat = EnemySiteCounterThreat{
                                    .gridId = sp.gridId,
                                    .movementPoints = sp.move,
                                    .minRange = sp.minR,
                                    .maxRange = sp.maxR,
                                    .canMoveAndFire = sp.canMoveAndFire,
                                    .cost = sp.cost,
                                    .baseDamageVsFriendly = dmg,
                                    .friendlyReturnDamage = ret,
                                };
                            }
                        }
                        if (bestRawDmg > 0.0 && bestTrade > 0.0)
                            computed.emplace_back(ki, bestThreat);
                    }
                    sigIt = enemySiteCountersBySig.emplace(sigKey, std::move(computed)).first;
                }
                for (const auto & [ki, threat] : sigIt->second)
                    input.enemySiteCounters.emplace(std::tuple{siteTile.x, siteTile.y, ki}, threat);
            }
        }

        // 7. Populate unowned capturable properties and own strategic defense values (Com Towers, Power Plants, production sites).
        plS6 += profElapsedMs(profStepT);
        profStepT = profNow();
        const bool hasCo = player.getCO(0) != nullptr || player.getCO(1) != nullptr;
        const MilliFunds ownEliminationStake =
            input.totalFriendlyCombatCapital + input.nextTurnIncome * std::max<std::int32_t>(1, input.horizonTurns);
        const MilliFunds enemyEliminationStake =
            input.totalEnemyCombatCapital + input.nextTurnIncome * std::max<std::int32_t>(1, input.horizonTurns);
        // Mirror Building Limit, Capture Race, and CO-Unit-Lost victory stakes symmetrically into production valuation.
        MilliFunds bldLimitWinPerProp = 0;
        MilliFunds bldLimitLossPerProp = 0;
        if (pProdRules != nullptr)
        {
            if (VictoryRule * pBld = pProdRules->getVictoryRule(QStringLiteral("VICTORYRULE_BUILDINGLIMIT")))
            {
                const qint32 lim = pBld->getRuleValue(0);
                if (lim > 0)
                {
                    const qint32 ownRem = lim - pBld->getRuleProgress(0, &player);
                    if (ownRem > 0 && ownRem <= input.horizonTurns)
                        bldLimitWinPerProp = std::max(bldLimitWinPerProp, enemyEliminationStake / ownRem);
                    for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
                    {
                        Player * pEn = map.getPlayer(pi);
                        if (pEn != nullptr && !pEn->getIsDefeated() && knowledge.relation(pi) == Relation::Enemy)
                        {
                            const qint32 enRem = lim - pBld->getRuleProgress(0, pEn);
                            if (enRem > 0 && enRem <= input.horizonTurns)
                                bldLimitLossPerProp = std::max(bldLimitLossPerProp, ownEliminationStake / enRem);
                        }
                    }
                }
            }
            if (VictoryRule * pCapRace = pProdRules->getVictoryRule(QStringLiteral("VICTORYRULE_TURNLIMIT_CAPTURE_RACE")))
            {
                const qint32 lim = pCapRace->getRuleValue(0);
                if (lim > 0 && (lim - map.getCurrentDay() + 1) <= input.horizonTurns)
                {
                    const qint32 ownBld = pCapRace->getRuleProgress(0, &player);
                    qint32 maxEnBld = 0;
                    for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
                    {
                        Player * pEn = map.getPlayer(pi);
                        if (pEn != nullptr && !pEn->getIsDefeated() && knowledge.relation(pi) == Relation::Enemy)
                            maxEnBld = std::max(maxEnBld, pCapRace->getRuleProgress(0, pEn));
                    }
                    const qint32 gap = std::max<qint32>(1, std::abs(maxEnBld - ownBld) + 1);
                    bldLimitWinPerProp = std::max(bldLimitWinPerProp, enemyEliminationStake / gap);
                    bldLimitLossPerProp = std::max(bldLimitLossPerProp, ownEliminationStake / gap);
                }
            }
            if (VictoryRule * pCo = pProdRules->getVictoryRule(QStringLiteral("VICTORYRULE_COUNITLOST")))
            {
                const qint32 coLim = pCo->getRuleValue(0);
                if (coLim > 0)
                {
                    for (std::size_t ei = 0; ei < liveEnemyCount; ++ei)
                    {
                        Unit * pEu = liveEnemyUnits[ei];
                        if (pEu == nullptr || pEu->getOwner() == nullptr) continue;
                        if (pEu->getUnitRank() == GameEnums::UnitRank_CO0 ||
                            pEu->getUnitRank() == GameEnums::UnitRank_CO1)
                        {
                            const qint32 remCo = std::max<qint32>(1, coLim - pCo->getRuleProgress(0, pEu->getOwner()));
                            input.enemies[ei].replacementCost += enemyEliminationStake / remCo;
                        }
                    }
                }
            }
        }
        for (const auto & prop : properties)
        {
            if (!prop.capturable)
                continue;
            const Relation rel = knowledge.relation(prop.ownerId);
            if (rel == Relation::Own || rel == Relation::Allied)
            {
                MilliFunds ownLoss = bldLimitLossPerProp;
                std::int32_t bonusPct = 0;
                if (map.onMap(prop.x, prop.y))
                {
                    if (Building * pBuilding = map.getTerrain(prop.x, prop.y)->getBuilding())
                    {
                        bonusPct =
                            std::max<qint32>(0, pBuilding->getOffensiveBonus()) +
                            std::max<qint32>(0, pBuilding->getDefensiveBonus()) +
                            (hasCo ? std::max<qint32>(0, pBuilding->getPowerChargeBonus()) / 2 : 0);
                        if (bonusPct > 0)
                            input.ownStrategicAuraBonusPct.emplace(std::pair{prop.x, prop.y}, bonusPct);
                        if (prop.canProduce && rel == Relation::Allied && prop.ownerId >= 0 && prop.ownerId < map.getPlayerCount())
                        {
                            if (Player * pAlly = map.getPlayer(prop.ownerId))
                            {
                                const MilliFunds allyInc = toMilliFunds(std::max<qint32>(0, pAlly->calcIncome()));
                                int allySame = 0;
                                for (const auto & p2 : properties)
                                {
                                    if (p2.canProduce && p2.ownerId == prop.ownerId && p2.buildingId == prop.buildingId)
                                        ++allySame;
                                }
                                if (allyInc > 0)
                                    ownLoss += allyInc / std::max(1, allySame);
                            }
                        }
                        if (hasHqVictoryRule && prop.objective == ObjectiveKind::Headquarters)
                            ownLoss += ownEliminationStake;
                    }
                }
                if (ownLoss > 0)
                    input.ownStrategicLoss.emplace(std::pair{prop.x, prop.y}, ownLoss);
                const MilliFunds propInc = toMilliFunds(
                    std::max<qint32>(0, prop.incomePerTurn > 0 ? prop.incomePerTurn : prop.baseIncome));
                if (ownLoss > 0 || propInc > 0 || prop.canProduce || bonusPct > 0)
                {
                    input.ownProperties.push_back(ProductionOwnProperty{
                        .tile = {prop.x, prop.y},
                        .captureLoss = ownLoss,
                        .isHq = prop.objective == ObjectiveKind::Headquarters,
                        .income = propInc,
                    });
                }
                continue;
            }
            if (rel == Relation::Allied)
                continue;
            ProductionCapturableProperty cp;
            cp.tile = {prop.x, prop.y};
            const MilliFunds fallbackPropInc = toMilliFunds(
                std::max<qint32>(0, prop.incomePerTurn > 0 ? prop.incomePerTurn : prop.baseIncome));
            cp.income = fallbackPropInc;
            cp.enemyLostIncome = rel == Relation::Enemy
                ? toMilliFunds(std::max<qint32>(0, prop.incomePerTurn)) : -1;
            cp.owner = rel == Relation::Enemy ? OwnerSign::Enemy : OwnerSign::Neutral;
            cp.claimedTurn = input.horizonTurns;
            cp.blocked = false;
            cp.hqEliminationValue = bldLimitWinPerProp;
            if (hasHqVictoryRule && prop.objective == ObjectiveKind::Headquarters && rel == Relation::Enemy)
            {
                MilliFunds ownerCombatCap = 0;
                for (std::size_t ei = 0; ei < liveEnemyCount; ++ei)
                {
                    if (liveEnemyUnits[ei] != nullptr &&
                        liveEnemyUnits[ei]->getOwner() != nullptr &&
                        liveEnemyUnits[ei]->getOwner()->getPlayerID() == prop.ownerId)
                    {
                        ownerCombatCap += static_cast<MilliFunds>(std::llround(
                            static_cast<double>(input.enemies[ei].replacementCost) *
                            (input.enemies[ei].hp / UNIFIED_PROD_FULL_HP)));
                    }
                }
                MilliFunds ownerInc = 0;
                MilliFunds hqOwnInc = 0;
                if (prop.ownerId >= 0 && prop.ownerId < map.getPlayerCount())
                {
                    if (Player * pEnemy = map.getPlayer(prop.ownerId))
                    {
                        ownerInc = estimateEnemyIncome(pEnemy);
                        if (map.onMap(prop.x, prop.y))
                        {
                            if (Building * pB = map.getTerrain(prop.x, prop.y)->getBuilding())
                                hqOwnInc = computeBuildingIncomeForOwner(map, *pB, *pEnemy);
                        }
                    }
                }
                const MilliFunds cascadeInc = std::max<MilliFunds>(0, ownerInc - hqOwnInc);
                cp.hqEliminationValue = std::max(
                    cp.hqEliminationValue,
                    ownerCombatCap + cascadeInc * std::max<std::int32_t>(1, input.horizonTurns));
            }
            if (map.onMap(prop.x, prop.y))
            {
                if (Building * pBuilding = map.getTerrain(prop.x, prop.y)->getBuilding())
                {
                    cp.income = computeBuildingIncomeForOwner(map, *pBuilding, player);
                    cp.offensiveBonus = std::max<qint32>(0, pBuilding->getOffensiveBonus());
                    cp.defensiveBonus = std::max<qint32>(0, pBuilding->getDefensiveBonus());
                    if (hasCo)
                        cp.powerChargeBonus = std::max<qint32>(0, pBuilding->getPowerChargeBonus());
                }
            }
            input.properties.push_back(cp);
        }
        input.futureCombatCapByTurn = ownFutureCombatCap;
        input.enemyFutureCombatCapByTurn = totalEnemyFutureCombatCap;
        if (!unfiredSiloTiles.empty())
        {
            for (const TilePoint sTile : unfiredSiloTiles)
            {
                ProductionCapturableProperty scp;
                scp.tile = sTile;
                scp.income = 0;
                scp.enemyLostIncome = 0;
                scp.owner = OwnerSign::Neutral;
                scp.claimedTurn = input.horizonTurns;
                scp.singleTurnStepActivate = true;
                scp.oneShotStrategicSwing = 0;
                input.properties.push_back(scp);
            }
        }

        // Reserve each other connected enemy ground factory's cheapest ground unit from enemy single-site counter budget.
        {
            std::vector<TilePoint> connectedObjectives;
            for (const auto & s : input.sites)
            {
                if (s.owner == OwnerSign::Ours)
                    connectedObjectives.push_back(s.tile);
            }
            for (const auto & [ki, pFriendly] : liveFriendlyUnits)
            {
                (void)pFriendly;
                const auto & fKnown = knowledge.units()[static_cast<std::size_t>(ki)];
                connectedObjectives.push_back({fKnown.x, fKnown.y});
            }
            for (const auto & cp : input.properties)
            {
                if (cp.owner == OwnerSign::Neutral)
                    connectedObjectives.push_back(cp.tile);
            }
            std::vector<MilliFunds> siteMinBuildableCost(input.sites.size(), 0);
            std::vector<MilliFunds> siteConnectedGroundFloor(input.sites.size(), 0);
            std::map<int, MilliFunds> ownerConnectedGroundSum;
            const std::int32_t maxReachTurns = std::max<std::int32_t>(1, input.horizonTurns - 1);
            for (std::size_t si = 0; si < input.sites.size(); ++si)
            {
                const auto & s = input.sites[si];
                if (s.owner != OwnerSign::Enemy || si >= siteEnemyOwnerId.size() || siteEnemyOwnerId[si] == NO_OWNER)
                    continue;
                MilliFunds minAny = 0;
                MilliFunds minConnectedGround = 0;
                for (const int ti : s.buildableTemplateIndices)
                {
                    if (ti < 0 || ti >= static_cast<int>(input.templates.size()))
                        continue;
                    const auto & tmpl = input.templates[static_cast<std::size_t>(ti)];
                    if (tmpl.cost <= 0)
                        continue;
                    if (minAny == 0 || tmpl.cost < minAny)
                        minAny = tmpl.cost;
                    if (tmpl.movementPoints <= 0 ||
                        tmpl.bypassesGroundDefense || (tmpl.unitType & GameEnums::UnitType_Naval) != 0 ||
                        tmpl.gridId < 0 || tmpl.gridId >= static_cast<int>(input.grids.size()) ||
                        connectedObjectives.empty())
                        continue;
                    if (minConnectedGround > 0 && tmpl.cost >= minConnectedGround)
                        continue;
                    const auto & fwd = getLiveFwd(inputLocalToCanon[static_cast<std::size_t>(tmpl.gridId)], s.tile);
                    const std::int32_t maxCost = maxReachTurns * tmpl.movementPoints;
                    const bool reaches = std::ranges::any_of(connectedObjectives, [&](TilePoint obj) {
                        return lookupGridCost(fwd, obj) <= maxCost;
                    });
                    if (reaches)
                        minConnectedGround = tmpl.cost;
                }
                siteMinBuildableCost[si] = minAny;
                siteConnectedGroundFloor[si] = minConnectedGround;
                if (minConnectedGround > 0)
                    ownerConnectedGroundSum[siteEnemyOwnerId[si]] += minConnectedGround;
            }
            for (std::size_t si = 0; si < input.sites.size(); ++si)
            {
                auto & s = input.sites[si];
                if (s.owner != OwnerSign::Enemy || s.ownerAvailableFunds <= 0 ||
                    si >= siteEnemyOwnerId.size() || siteEnemyOwnerId[si] == NO_OWNER)
                    continue;
                const MilliFunds otherFloor = std::max<MilliFunds>(
                    0, ownerConnectedGroundSum[siteEnemyOwnerId[si]] - siteConnectedGroundFloor[si]);
                s.ownerAvailableFunds = std::max(siteMinBuildableCost[si], s.ownerAvailableFunds - otherFloor);
                s.ownerNetPerTurnIncome = std::max<MilliFunds>(0, s.ownerIncome - otherFloor);
            }
        }

        // Compute each enemy's 1-turn threat using actual live friendly units and capture income rate.
        MilliFunds minPropIncome = 0;
        for (const auto & prop : input.properties)
        {
            if (prop.income > 0 && (minPropIncome == 0 || prop.income < minPropIncome))
                minPropIncome = prop.income;
        }
        for (std::size_t ei = 0; ei < input.enemies.size(); ++ei)
        {
            auto & eu = input.enemies[ei];
            Unit * pEnemy = liveEnemyUnits[ei];
            if (pEnemy == nullptr || eu.hp <= 0.0)
                continue;
            ProductionEnemyUnit fullEnemy = eu;
            fullEnemy.hp = UNIFIED_PROD_FULL_HP;
            MilliFunds threatSum = 0;
            std::int32_t threatCount = 0;
            for (const auto & [ki, pFriendly] : liveFriendlyUnits)
            {
                const auto & fKnown = knowledge.units()[static_cast<std::size_t>(ki)];
                ProductionUnitTemplate fTmpl;
                fTmpl.cost = toMilliFunds(std::max<qint32>(0, pFriendly->getUnitCosts()));
                if (fTmpl.cost <= 0)
                    continue;
                fTmpl.canMoveAndFire = fKnown.canMoveAndFire;
                fTmpl.minRange = std::max<std::int32_t>(1, fKnown.minRange);
                fTmpl.maxRange = std::max(fTmpl.minRange, fKnown.maxRange);
                fTmpl.canCounterOnRangeAttacks = queryCanCounterOnRangeAttacks(*pFriendly);
                const double eStrike = std::max(0.0, oracle.baseDamageWithAmmo(
                    *pEnemy, *pFriendly, eu.minRange, eu.minRange, eu.maxRange));
                if (eStrike <= 0.0)
                    continue;
                const double ourCounter = (fKnown.hasWeapons &&
                    canCounterAtDist(eu.minRange, fTmpl.minRange, fTmpl.maxRange, fTmpl.canCounterOnRangeAttacks))
                    ? std::max(0.0, oracle.baseDamageWithAmmo(
                          *pFriendly, *pEnemy, eu.minRange, fTmpl.minRange, fTmpl.maxRange))
                    : 0.0;
                const MilliFunds strikeThreat = static_cast<MilliFunds>(std::llround(
                    UnifiedProductionModel::enemyFirstStrikeNetThreat(
                        fTmpl, fullEnemy, eStrike, ourCounter, eu.minRange,
                        input.useAdvanceWars4DamageFormula, input.terrainDefensePerStarPct,
                        input.hpDefenseReduction)));
                if (strikeThreat > 0)
                {
                    threatSum += strikeThreat;
                    ++threatCount;
                }
            }
            MilliFunds bestThreat = threatCount > 0 ? (threatSum / threatCount) : 0;
            if (eu.canCapture && eu.captureRate > 0 && minPropIncome > 0)
            {
                const std::int32_t capTurns = std::max<std::int32_t>(
                    1, (input.capturePointsToCapture + eu.captureRate - 1) / eu.captureRate);
                bestThreat = std::max(bestThreat, minPropIncome / capTurns);
            }
            eu.perTurnThreat = bestThreat;
        }

        // 7b. Compute exact live-map E0 strike, capper reach onto own sites, and full 1-turn reachable threat mask.
        const std::size_t mapCells =
            static_cast<std::size_t>(std::max<std::int32_t>(0, input.width)) *
            static_cast<std::size_t>(std::max<std::int32_t>(0, input.height));
        std::vector<std::uint8_t> enemyOneTurnThreatMask(mapCells, 0);
        const auto maskIdxOf = [&](TilePoint t) {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(input.width) +
                static_cast<std::size_t>(t.x);
        };
        if (input.width > 0 && input.height > 0)
        {
            std::vector<std::uint8_t> friendlyOcc(mapCells, 0);
            std::vector<std::uint8_t> enemyOcc(mapCells, 0);
            std::vector<int> friendlyKiAtCell(mapCells, -1);
            std::vector<Unit *> friendlyPtrByKi(knowledge.units().size(), nullptr);
            for (const auto & [fKi, pFu] : liveFriendlyUnits)
            {
                if (fKi >= 0 && static_cast<std::size_t>(fKi) < friendlyPtrByKi.size())
                    friendlyPtrByKi[static_cast<std::size_t>(fKi)] = pFu;
            }
            for (int ki = 0; ki < static_cast<int>(knowledge.units().size()); ++ki)
            {
                const auto & known = knowledge.units()[static_cast<std::size_t>(ki)];
                if (known.carrier != KnownUnit::NO_CARRIER || known.hpRounded <= 0 || !map.onMap(known.x, known.y))
                    continue;
                const Relation rel = knowledge.relation(known.ownerId);
                if (rel == Relation::Own || rel == Relation::Allied)
                {
                    const std::size_t cIdx = maskIdxOf({known.x, known.y});
                    friendlyOcc[cIdx] = 1;
                    if (rel == Relation::Own && friendlyPtrByKi[static_cast<std::size_t>(ki)] != nullptr)
                        friendlyKiAtCell[cIdx] = ki;
                }
                else if (rel == Relation::Enemy)
                {
                    enemyOcc[maskIdxOf({known.x, known.y})] = 1;
                }
            }
            std::vector<int> ownSiteAtCell(mapCells, -1);
            std::vector<int> ownSiteIndices;
            for (int si = 0; si < static_cast<int>(input.sites.size()); ++si)
            {
                auto & site = input.sites[static_cast<std::size_t>(si)];
                if (site.owner != OwnerSign::Ours)
                    continue;
                site.enemyCanStrikeInE0.assign(input.enemies.size(), 0);
                site.enemyCapperCanStepInE0.assign(input.enemies.size(), 0);
                site.enemyCapperCanStepInE1.assign(input.enemies.size(), 0);
                ownSiteIndices.push_back(si);
                if (site.tile.x >= 0 && site.tile.x < input.width &&
                    site.tile.y >= 0 && site.tile.y < input.height)
                {
                    ownSiteAtCell[maskIdxOf(site.tile)] = si;
                }
            }
            std::vector<std::uint32_t> friendlyStrikeSeenGen(knowledge.units().size(), 0);
            std::uint32_t friendlyStrikeGen = 0;
            const auto markWeaponRing = [&](TilePoint firingTile, std::int32_t minR, std::int32_t maxR,
                                            std::size_t ei, bool markMask) {
                const auto & eu = input.enemies[ei];
                Unit * pEnemy = liveEnemyUnits[ei];
                const int x0 = std::max(0, firingTile.x - maxR);
                const int x1 = std::min(input.width - 1, firingTile.x + maxR);
                const int y0 = std::max(0, firingTile.y - maxR);
                const int y1 = std::min(input.height - 1, firingTile.y + maxR);
                for (int y = y0; y <= y1; ++y)
                {
                    for (int x = x0; x <= x1; ++x)
                    {
                        const TilePoint target{x, y};
                        const int md = manhattanDistance(firingTile, target);
                        if (md < minR || md > maxR)
                            continue;
                        const std::size_t cell = maskIdxOf(target);
                        if (markMask)
                            enemyOneTurnThreatMask[cell] = 1;
                        if (target != firingTile)
                        {
                            const int ownSi = ownSiteAtCell[cell];
                            if (ownSi >= 0)
                                input.sites[static_cast<std::size_t>(ownSi)].enemyCanStrikeInE0[ei] = 1;
                            const int fKi = friendlyKiAtCell[cell];
                            if (fKi >= 0 && pEnemy != nullptr &&
                                friendlyStrikeSeenGen[static_cast<std::size_t>(fKi)] != friendlyStrikeGen)
                            {
                                friendlyStrikeSeenGen[static_cast<std::size_t>(fKi)] = friendlyStrikeGen;
                                Unit * pFriend = friendlyPtrByKi[static_cast<std::size_t>(fKi)];
                                if (pFriend != nullptr && pFriend->getHp() > 0.0 &&
                                    (!pFriend->getHidden() || pEnemy->canAttackStealthedUnit(pFriend)))
                                {
                                    const double rawBaseDmg = eu.repairsOnTile
                                        ? oracle.baseDamageWithAmmo(*pEnemy, *pFriend, md, minR, maxR)
                                        : oracle.baseDamageAgainst(*pEnemy, *pFriend, md, minR, maxR);
                                    const QPoint atkQPt(firingTile.x, firingTile.y);
                                    const QPoint defQPt(x, y);
                                    const double baseDmg = rawBaseDmg > 0.0
                                        ? rawBaseDmg * effectiveAttackOffenseScale(*pEnemy, atkQPt, pFriend, defQPt, false)
                                        : rawBaseDmg;
                                    if (baseDmg > 0.0)
                                    {
                                        const double fHp = std::max(0.0, static_cast<double>(pFriend->getHp()));
                                        const qint32 fStars = pFriend->useTerrainDefense()
                                            ? std::max<qint32>(0, map.getTerrain(x, y)->getDefense(pFriend)) : 0;
                                        const double fDefBonus = effectiveUnitDefenseBonusNoTerrain(
                                            *pFriend, defQPt, pEnemy, atkQPt, false,
                                            input.terrainDefensePerStarPct, input.hpDefenseReduction);
                                        const double defFactor = UnifiedProductionModel::combatDefenseFactor(
                                            fDefBonus, fStars, fHp, !pFriend->useTerrainDefense(),
                                            input.useAdvanceWars4DamageFormula,
                                            input.terrainDefensePerStarPct, input.hpDefenseReduction);
                                        const double dealtHp = std::min(
                                            fHp, (baseDmg * (eu.hp / UNIFIED_PROD_FULL_HP) * defFactor) /
                                                     UNIFIED_PROD_HP_PERCENT_PER_STEP);
                                        const qint32 fCostRaw = player.getCosts(pFriend->getUnitID(), defQPt);
                                        const MilliFunds fCost = toMilliFunds(
                                            std::max<qint32>(0, fCostRaw > 0 ? fCostRaw : pFriend->getUnitCosts()));
                                        const double fLoss = (static_cast<double>(fCost) * dealtHp) / UNIFIED_PROD_FULL_HP;
                                        const double fAfterHp = std::max(0.0, fHp - dealtHp);
                                        double eCtrLoss = 0.0;
                                        const auto & fk = knowledge.units()[static_cast<std::size_t>(fKi)];
                                        const std::int32_t fMinR = std::max<std::int32_t>(1, fk.minRange);
                                        const std::int32_t fMaxR = std::max(fMinR, fk.maxRange);
                                        if (fAfterHp > 0.0 && pFriend->hasWeapons() &&
                                            canCounterAtDist(md, fMinR, fMaxR, queryCanCounterOnRangeAttacks(*pFriend)))
                                        {
                                            const double rawCDmg = oracle.baseDamageAgainst(*pFriend, *pEnemy, md, fMinR, fMaxR);
                                            const double cDmg = rawCDmg > 0.0
                                                ? rawCDmg * effectiveAttackOffenseScale(*pFriend, defQPt, pEnemy, atkQPt, true)
                                                : 0.0;
                                            if (cDmg > 0.0)
                                            {
                                                const double eCtrDef = UnifiedProductionModel::combatDefenseFactor(
                                                    eu.defenseBonusPct, eu.defenseStars, eu.hp, eu.bypassesGroundScreen,
                                                    input.useAdvanceWars4DamageFormula,
                                                    input.terrainDefensePerStarPct, input.hpDefenseReduction);
                                                const double cHp = std::min(
                                                    eu.hp, (cDmg * (fAfterHp / UNIFIED_PROD_FULL_HP) * eCtrDef) /
                                                               UNIFIED_PROD_HP_PERCENT_PER_STEP);
                                                eCtrLoss = (static_cast<double>(eu.replacementCost) * cHp) / UNIFIED_PROD_FULL_HP;
                                            }
                                        }
                                        const MilliFunds netThreat = static_cast<MilliFunds>(
                                            std::llround(std::max(0.0, fLoss - eCtrLoss)));
                                        if (netThreat > input.enemies[ei].bestE0FriendlyStrikeNet)
                                            input.enemies[ei].bestE0FriendlyStrikeNet = netThreat;
                                    }
                                }
                            }
                        }
                    }
                }
            };
            std::vector<std::int32_t> e0Dist(mapCells, std::numeric_limits<std::int32_t>::max());
            std::vector<std::uint32_t> e0SeenGen(mapCells, 0);
            std::uint32_t e0Gen = 0;
            std::vector<std::vector<std::int32_t>> e0Buckets(static_cast<std::size_t>(LIVE_E0_DIAL_MAX_MP) + 1);
            using E0Node = std::pair<std::int32_t, std::int32_t>;
            constexpr auto e0HeapCmp = [](const E0Node & a, const E0Node & b) { return a.first > b.first; };
            std::vector<E0Node> e0Heap;
            for (std::size_t ei = 0; ei < input.enemies.size(); ++ei)
            {
                const auto & eu = input.enemies[ei];
                Unit * pEnemy = liveEnemyUnits[ei];
                if (eu.isProjected || eu.spawnDelayTurns > 0 || eu.hp <= 0.0 ||
                    pEnemy == nullptr || pEnemy->getOwner() == nullptr)
                    continue;
                if (++friendlyStrikeGen == 0)
                {
                    std::ranges::fill(friendlyStrikeSeenGen, 0);
                    friendlyStrikeGen = 1;
                }
                // Empty live enemy gun with no start-of-turn resupply cannot fire on E0.
                const bool hasWep = pEnemy->hasWeapons() &&
                    (eu.repairsOnTile || pEnemy->hasAmmo1() || pEnemy->hasAmmo2());
                if (!eu.canMoveAndFire || eu.movementPoints <= 0)
                {
                    if (hasWep)
                        markWeaponRing(eu.tile, eu.minRange, eu.maxRange, ei, true);
                    if (eu.canCapture && eu.captureRate > 0 &&
                        eu.tile.x >= 0 && eu.tile.x < input.width &&
                        eu.tile.y >= 0 && eu.tile.y < input.height)
                    {
                        const int ownSi = ownSiteAtCell[maskIdxOf(eu.tile)];
                        if (ownSi >= 0)
                            input.sites[static_cast<std::size_t>(ownSi)].enemyCapperCanStepInE0[ei] = 1;
                    }
                    continue;
                }
                const MobilityCostGrid & eGrid = (eu.gridId >= 0 && eu.gridId < static_cast<int>(input.grids.size()))
                    ? input.grids[static_cast<std::size_t>(eu.gridId)]
                    : mobilityFields.grid(map, *pEnemy->getOwner(), pEnemy->getUnitID());
                if (!eGrid.onGrid(eu.tile.x, eu.tile.y))
                    continue;
                if (++e0Gen == 0)
                {
                    std::ranges::fill(e0SeenGen, 0);
                    e0Gen = 1;
                }
                const auto visitReachedCell = [&](std::int32_t curIdx, std::int32_t d, auto && pushNext) {
                    const TilePoint cur{curIdx % input.width, curIdx / input.width};
                    if (eu.canCapture && eu.captureRate > 0)
                    {
                        const int ownSi = ownSiteAtCell[static_cast<std::size_t>(curIdx)];
                        if (ownSi >= 0)
                            input.sites[static_cast<std::size_t>(ownSi)].enemyCapperCanStepInE0[ei] = 1;
                    }
                    const bool occupiedByPeer = cur != eu.tile && enemyOcc[static_cast<std::size_t>(curIdx)] != 0;
                    const bool occupiedByFriend = friendlyOcc[static_cast<std::size_t>(curIdx)] != 0;
                    if (hasWep && !occupiedByPeer && !occupiedByFriend)
                        markWeaponRing(cur, eu.minRange, eu.maxRange, ei, true);
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const StepVector step = entryStep(dir);
                        const int nx = cur.x + step.dx;
                        const int ny = cur.y + step.dy;
                        if (nx < 0 || ny < 0 || nx >= input.width || ny >= input.height)
                            continue;
                        const std::size_t nextIdx =
                            static_cast<std::size_t>(ny) * static_cast<std::size_t>(input.width) +
                            static_cast<std::size_t>(nx);
                        if (friendlyOcc[nextIdx] != 0)
                            continue;
                        const std::int32_t c = eGrid.uncheckedCost(nextIdx, dir);
                        if (c == IMPASSABLE_COST)
                            continue;
                        const std::int32_t nd = d + c;
                        if (nd <= eu.movementPoints && (e0SeenGen[nextIdx] != e0Gen || nd < e0Dist[nextIdx]))
                        {
                            e0SeenGen[nextIdx] = e0Gen;
                            e0Dist[nextIdx] = nd;
                            pushNext(nd, static_cast<std::int32_t>(nextIdx));
                        }
                    }
                };
                const std::int32_t startIdx = static_cast<std::int32_t>(maskIdxOf(eu.tile));
                e0SeenGen[static_cast<std::size_t>(startIdx)] = e0Gen;
                e0Dist[static_cast<std::size_t>(startIdx)] = 0;
                if (eu.movementPoints <= LIVE_E0_DIAL_MAX_MP && eGrid.maxEdgeCost() <= DIAL_MAX_EDGE_COST)
                {
                    const std::size_t maxB = static_cast<std::size_t>(eu.movementPoints);
                    for (std::size_t b = 0; b <= maxB; ++b)
                        e0Buckets[b].clear();
                    e0Buckets[0].push_back(startIdx);
                    for (std::size_t b = 0; b <= maxB; ++b)
                    {
                        auto & bucket = e0Buckets[b];
                        for (std::size_t head = 0; head < bucket.size(); ++head)
                        {
                            const std::int32_t curIdx = bucket[head];
                            const std::int32_t d = static_cast<std::int32_t>(b);
                            if (d > e0Dist[static_cast<std::size_t>(curIdx)])
                                continue;
                            visitReachedCell(curIdx, d, [&](std::int32_t nd, std::int32_t nextIdx) {
                                e0Buckets[static_cast<std::size_t>(nd)].push_back(nextIdx);
                            });
                        }
                    }
                }
                else
                {
                    e0Heap.clear();
                    e0Heap.push_back({0, startIdx});
                    while (!e0Heap.empty())
                    {
                        std::pop_heap(e0Heap.begin(), e0Heap.end(), e0HeapCmp);
                        const auto [d, curIdx] = e0Heap.back();
                        e0Heap.pop_back();
                        if (d > e0Dist[static_cast<std::size_t>(curIdx)])
                            continue;
                        visitReachedCell(curIdx, d, [&](std::int32_t nd, std::int32_t nextIdx) {
                            e0Heap.push_back({nd, nextIdx});
                            std::push_heap(e0Heap.begin(), e0Heap.end(), e0HeapCmp);
                        });
                    }
                }
                if (eu.canCapture && eu.captureRate > 0 && eu.movementPoints > 0 && !ownSiteIndices.empty())
                {
                    const int eCanon = (eu.gridId >= 0 && eu.gridId < static_cast<int>(inputLocalToCanon.size()))
                        ? inputLocalToCanon[static_cast<std::size_t>(eu.gridId)]
                        : ensurePlayerUnitCanonGrid(*pEnemy->getOwner(), pEnemy->getUnitID());
                    const auto & eFwd = getLiveFwd(eCanon, eu.tile);
                    for (const int ownSi : ownSiteIndices)
                    {
                        auto & oSite = input.sites[static_cast<std::size_t>(ownSi)];
                        if (oSite.enemyCapperCanStepInE0[ei] != 0)
                            continue;
                        if (liveMoveTurnsBetween(eCanon, eu.tile, eu.movementPoints, oSite.tile, &eFwd) <= 2)
                            oSite.enemyCapperCanStepInE1[ei] = 1;
                    }
                }
            }
        }

        // 8. Grid-routed territory masking and simultaneous earliest-ownTurn live-capper claims.
        plS7 += profElapsedMs(profStepT);
        profStepT = profNow();
        if (!input.properties.empty())
        {
            const std::int32_t horizon = input.horizonTurns;
            const std::int32_t capPts = input.capturePointsToCapture;

            int capperCanonGridId = -1;
            for (const auto & tmpl : input.templates)
            {
                if (tmpl.canCapture && tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(inputLocalToCanon.size()))
                {
                    capperCanonGridId = inputLocalToCanon[static_cast<std::size_t>(tmpl.gridId)];
                    break;
                }
            }
            if (capperCanonGridId < 0 && !liveFriendlyUnits.empty())
            {
                for (const auto & [ki, pFriendly] : liveFriendlyUnits)
                {
                    const auto & known = knowledge.units()[static_cast<std::size_t>(ki)];
                    if (known.canCapture)
                    {
                        capperCanonGridId = ensurePlayerUnitCanonGrid(player, known.unitId);
                        break;
                    }
                }
            }

            std::vector<std::int32_t> propEnemyStrikeTurn(input.properties.size(), UNIFIED_PROD_UNREACHABLE_TURNS);
            std::vector<std::int32_t> propEnemyCapperTurn(input.properties.size(), UNIFIED_PROD_UNREACHABLE_TURNS);

            if (capperCanonGridId >= 0)
            {
                struct AnchorInfo
                {
                    TilePoint tile{INVALID_TILE};
                    std::int32_t delayTurns{0};
                    std::int32_t movePts{1};
                    int canonGridId{-1};
                };
                std::vector<AnchorInfo> ownAnchors;
                std::vector<AnchorInfo> alliedAnchors;
                std::vector<AnchorInfo> enemyAnchors;
                std::int32_t defaultCapperMove = 0;
                for (const auto & tmpl : input.templates)
                {
                    if (tmpl.canCapture && tmpl.movementPoints > 0)
                        defaultCapperMove = std::max(defaultCapperMove, tmpl.movementPoints);
                }
                if (defaultCapperMove > 0)
                {
                    for (const auto & s : input.sites)
                    {
                        std::vector<std::pair<int, std::int32_t>> seenGm;
                        for (const int ti : s.buildableTemplateIndices)
                        {
                            if (ti < 0 || static_cast<std::size_t>(ti) >= input.templates.size())
                                continue;
                            const auto & ct = input.templates[static_cast<std::size_t>(ti)];
                            if (!ct.canCapture || ct.movementPoints <= 0)
                                continue;
                            const int cid = (ct.gridId >= 0 && static_cast<std::size_t>(ct.gridId) < inputLocalToCanon.size() &&
                                             inputLocalToCanon[static_cast<std::size_t>(ct.gridId)] >= 0)
                                ? inputLocalToCanon[static_cast<std::size_t>(ct.gridId)]
                                : capperCanonGridId;
                            const std::pair<int, std::int32_t> gm{cid, ct.movementPoints};
                            if (std::ranges::find(seenGm, gm) != seenGm.end())
                                continue;
                            seenGm.push_back(gm);
                            if (s.owner == OwnerSign::Ours)
                                ownAnchors.push_back({s.tile, 1, ct.movementPoints, cid});
                            else if (s.owner == OwnerSign::Enemy)
                                enemyAnchors.push_back({s.tile, 1, ct.movementPoints, cid});
                        }
                    }
                    for (const auto & prop : properties)
                    {
                        if (prop.canProduce && prop.canProduceCapper &&
                            knowledge.relation(prop.ownerId) == Relation::Allied)
                        {
                            alliedAnchors.push_back({{prop.x, prop.y}, 1, defaultCapperMove, capperCanonGridId});
                        }
                    }
                }
                for (const auto & [ki, pFriendly] : liveFriendlyUnits)
                {
                    const auto & known = knowledge.units()[static_cast<std::size_t>(ki)];
                    if (!known.canCapture || known.movementPoints <= 0)
                        continue;
                    int cid = capperCanonGridId;
                    if (pFriendly != nullptr)
                    {
                        Player & fOwn = pFriendly->getOwner() != nullptr ? *pFriendly->getOwner() : player;
                        const int uCid = ensurePlayerUnitCanonGrid(fOwn, pFriendly->getUnitID());
                        if (uCid >= 0)
                            cid = uCid;
                    }
                    if (knowledge.relation(known.ownerId) == Relation::Own)
                    {
                        std::int32_t delay = known.hasMoved ? 1 : 0;
                        if (known.capturePoints > 0 && known.captureRate > 0)
                        {
                            delay += std::max<std::int32_t>(
                                1, (capPts - known.capturePoints + known.captureRate - 1) / known.captureRate);
                        }
                        ownAnchors.push_back({{known.x, known.y}, delay, known.movementPoints, cid});
                    }
                    else
                        alliedAnchors.push_back({{known.x, known.y}, 1, known.movementPoints, cid});
                }
                for (int ki = 0; ki < static_cast<int>(knowledge.units().size()); ++ki)
                {
                    const auto & known = knowledge.units()[static_cast<std::size_t>(ki)];
                    if (known.carrier == KnownUnit::NO_CARRIER && known.hpRounded > 0 &&
                        knowledge.relation(known.ownerId) == Relation::Enemy && known.canCapture &&
                        known.movementPoints > 0)
                    {
                        int cid = capperCanonGridId;
                        if (map.onMap(known.x, known.y))
                        {
                            if (Unit * pEu = map.getTerrain(known.x, known.y)->getUnit();
                                pEu != nullptr && pEu->getOwner() != nullptr)
                            {
                                const int uCid = ensurePlayerUnitCanonGrid(*pEu->getOwner(), pEu->getUnitID());
                                if (uCid >= 0)
                                    cid = uCid;
                            }
                        }
                        enemyAnchors.push_back({{known.x, known.y}, 1, known.movementPoints, cid});
                    }
                }
                const auto minAnchorTurns = [&](std::span<const AnchorInfo> anchors, TilePoint target) {
                    std::int32_t best = UNIFIED_PROD_UNREACHABLE_TURNS;
                    for (const auto & a : anchors)
                    {
                        const int gridCid = a.canonGridId >= 0 ? a.canonGridId : capperCanonGridId;
                        const std::int32_t mt = liveMoveTurnsBetween(
                            gridCid, a.tile, std::max<std::int32_t>(1, a.movePts), target);
                        if (mt >= UNIFIED_PROD_UNREACHABLE_TURNS)
                            continue;
                        best = std::min(best, a.delayTurns + mt);
                    }
                    return best;
                };
                // Lazily compute multi-domain live-transport ferry arrival for contested neutral properties.
                struct LiveFerrySource
                {
                    int trCanonGrid{-1};
                    std::int32_t trMove{1};
                    int capCanonGrid{-1};
                    std::int32_t capMove{1};
                    const std::vector<std::uint8_t> * canUnload{nullptr};
                    std::vector<std::tuple<TilePoint, const std::vector<std::int32_t> *, std::int32_t>> departFwds;
                };
                bool ferrySourcesBuilt = false;
                std::vector<LiveFerrySource> liveFerrySources;
                const auto ensureLiveFerrySources = [&]() {
                    if (ferrySourcesBuilt)
                        return;
                    ferrySourcesBuilt = true;
                    if (input.friendlyTransports.empty() || liveMapCells == 0)
                        return;
                    const auto gridEnterable = [&](const MobilityCostGrid & g, TilePoint t) -> bool {
                        if (!g.onGrid(t.x, t.y))
                            return false;
                        return std::ranges::any_of(ENTRY_DIRECTIONS, [&](EntryDirection d) {
                            return g.cost(t.x, t.y, d) != IMPASSABLE_COST;
                        });
                    };
                    for (const auto & liveTr : input.friendlyTransports)
                    {
                        if (liveTr.loadingPlace <= 0 || liveTr.templateIndex < 0 ||
                            liveTr.templateIndex >= static_cast<int>(input.templates.size()) ||
                            liveTr.tile == INVALID_TILE)
                        {
                            continue;
                        }
                        const auto & trTmpl = input.templates[static_cast<std::size_t>(liveTr.templateIndex)];
                        if (!trTmpl.isTransporter || trTmpl.movementPoints <= 0 || trTmpl.gridId < 0 ||
                            static_cast<std::size_t>(trTmpl.gridId) >= inputLocalToCanon.size())
                        {
                            continue;
                        }
                        const int trCanon = inputLocalToCanon[static_cast<std::size_t>(trTmpl.gridId)];
                        if (trCanon < 0)
                            continue;
                        const auto & trFwd = getLiveFwd(trCanon, liveTr.tile);
                        const auto & trGrid = *canonGrids[static_cast<std::size_t>(trCanon)];
                        const std::int32_t trMove = std::max<std::int32_t>(1, trTmpl.movementPoints);
                        if (liveTr.loadedCapperCount > 0 && liveTr.loadedCapperGridId >= 0 &&
                            static_cast<std::size_t>(liveTr.loadedCapperGridId) < inputLocalToCanon.size() &&
                            liveTr.loadedCapperMove > 0)
                        {
                            const int capCanon = inputLocalToCanon[static_cast<std::size_t>(liveTr.loadedCapperGridId)];
                            if (capCanon >= 0)
                            {
                                LiveFerrySource src;
                                src.trCanonGrid = trCanon;
                                src.trMove = trMove;
                                src.capCanonGrid = capCanon;
                                src.capMove = std::max<std::int32_t>(1, liveTr.loadedCapperMove);
                                src.canUnload = trTmpl.canUnloadAtCell.empty() ? nullptr : &trTmpl.canUnloadAtCell;
                                src.departFwds.emplace_back(liveTr.tile, &trFwd, 1);
                                liveFerrySources.push_back(std::move(src));
                            }
                        }
                        const std::int32_t freeSlots = std::max<std::int32_t>(0, liveTr.loadingPlace - liveTr.loadedCount);
                        if (freeSlots <= 0 || ownAnchors.empty())
                            continue;
                        int bestCapTi = -1;
                        for (std::size_t ti = 0; ti < input.templates.size(); ++ti)
                        {
                            const auto & ct = input.templates[ti];
                            if (!ct.canCapture || ct.gridId < 0 || ct.movementPoints <= 0)
                                continue;
                            const bool compat = (!trTmpl.hasExplicitTransportList && trTmpl.transportableTemplateIndices.empty()) ||
                                std::ranges::find(trTmpl.transportableTemplateIndices, static_cast<int>(ti)) !=
                                    trTmpl.transportableTemplateIndices.end();
                            if (!compat)
                                continue;
                            if (bestCapTi < 0 || ct.movementPoints > input.templates[static_cast<std::size_t>(bestCapTi)].movementPoints)
                                bestCapTi = static_cast<int>(ti);
                        }
                        if (bestCapTi < 0)
                            continue;
                        const auto & capTmpl = input.templates[static_cast<std::size_t>(bestCapTi)];
                        if (static_cast<std::size_t>(capTmpl.gridId) >= inputLocalToCanon.size())
                            continue;
                        const int capCanon = inputLocalToCanon[static_cast<std::size_t>(capTmpl.gridId)];
                        if (capCanon < 0)
                            continue;
                        const auto & capGrid = *canonGrids[static_cast<std::size_t>(capCanon)];
                        const std::int32_t capMove = std::max<std::int32_t>(1, capTmpl.movementPoints);
                        struct EmbarkCand
                        {
                            TilePoint tile{INVALID_TILE};
                            std::int32_t sailBase{UNIFIED_PROD_UNREACHABLE_TURNS};
                        };
                        std::vector<EmbarkCand> embarks;
                        for (qint32 y = 0; y < input.height; ++y)
                        {
                            for (qint32 x = 0; x < input.width; ++x)
                            {
                                const TilePoint e{x, y};
                                if (!gridEnterable(trGrid, e) || !gridEnterable(capGrid, e))
                                    continue;
                                const std::size_t eIdx =
                                    static_cast<std::size_t>(y) * static_cast<std::size_t>(input.width) +
                                    static_cast<std::size_t>(x);
                                if (!trTmpl.canLoadAtCell.empty() &&
                                    (eIdx >= trTmpl.canLoadAtCell.size() || trTmpl.canLoadAtCell[eIdx] == 0))
                                {
                                    continue;
                                }
                                const std::int32_t trMoveToE = liveMoveTurnsBetween(trCanon, liveTr.tile, trMove, e, &trFwd);
                                if (trMoveToE >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                std::int32_t bestCapToE = UNIFIED_PROD_UNREACHABLE_TURNS;
                                for (const auto & a : ownAnchors)
                                {
                                    const std::int32_t aMv = std::max<std::int32_t>(1, a.movePts);
                                    const std::int32_t rawWt = liveMoveTurnsBetween(capCanon, a.tile, aMv, e);
                                    if (rawWt >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                        continue;
                                    const std::int32_t wt = std::max<std::int32_t>(1, rawWt);
                                    const std::int32_t capT = std::max<std::int32_t>(1, (a.delayTurns > 0 ? a.delayTurns - 1 : 0) + wt);
                                    bestCapToE = std::min(bestCapToE, capT);
                                }
                                if (bestCapToE >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                const std::int32_t boardDay = std::max(trMoveToE, bestCapToE);
                                const bool trMovedOnBoard = (trMoveToE > 0 && trMoveToE == boardDay);
                                const std::int32_t sailBase = boardDay + (trMovedOnBoard ? 1 : 0);
                                embarks.push_back({e, sailBase});
                            }
                        }
                        if (embarks.empty())
                            continue;
                        std::ranges::sort(embarks, [](const EmbarkCand & a, const EmbarkCand & b) {
                            return std::tuple{a.sailBase, a.tile.x, a.tile.y} <
                                   std::tuple{b.sailBase, b.tile.x, b.tile.y};
                        });
                        LiveFerrySource src;
                        src.trCanonGrid = trCanon;
                        src.trMove = trMove;
                        src.capCanonGrid = capCanon;
                        src.capMove = capMove;
                        src.canUnload = trTmpl.canUnloadAtCell.empty() ? nullptr : &trTmpl.canUnloadAtCell;
                        std::vector<std::uint8_t> dom(embarks.size(), 0);
                        for (std::size_t i = 0; i < embarks.size(); ++i)
                        {
                            if (dom[i] != 0)
                                continue;
                            const auto & ef = getLiveFwd(trCanon, embarks[i].tile);
                            src.departFwds.emplace_back(embarks[i].tile, &ef, embarks[i].sailBase);
                            for (std::size_t j = i + 1; j < embarks.size(); ++j)
                            {
                                if (dom[j] != 0 || embarks[j].sailBase <= embarks[i].sailBase)
                                    continue;
                                const std::int32_t sailDelta = liveMoveTurnsBetween(
                                    trCanon, embarks[i].tile, trMove, embarks[j].tile, &ef);
                                if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                if (embarks[i].sailBase + sailDelta <= embarks[j].sailBase)
                                    dom[j] = 1;
                            }
                        }
                        if (!src.departFwds.empty())
                            liveFerrySources.push_back(std::move(src));
                    }
                };
                const auto minOwnFerryTurns = [&](TilePoint target) -> std::int32_t {
                    ensureLiveFerrySources();
                    if (liveFerrySources.empty())
                        return UNIFIED_PROD_UNREACHABLE_TURNS;
                    std::map<std::pair<int, std::int32_t>, std::vector<std::int32_t>> revTurnsByCapCanonMp;
                    std::int32_t best = UNIFIED_PROD_UNREACHABLE_TURNS;
                    for (const auto & src : liveFerrySources)
                    {
                        const std::pair<int, std::int32_t> rKey{src.capCanonGrid, src.capMove};
                        auto revIt = revTurnsByCapCanonMp.find(rKey);
                        if (revIt == revTurnsByCapCanonMp.end())
                        {
                            const std::array<TilePoint, 1> pt{target};
                            revIt = revTurnsByCapCanonMp.emplace(
                                rKey,
                                buildReverseTurnSteppedTurns(
                                    *canonGrids[static_cast<std::size_t>(src.capCanonGrid)], pt, 0, 0, src.capMove)).first;
                        }
                        const auto & capRev = revIt->second;
                        const auto & capGrid = *canonGrids[static_cast<std::size_t>(src.capCanonGrid)];
                        for (qint32 y = 0; y < input.height; ++y)
                        {
                            for (qint32 x = 0; x < input.width; ++x)
                            {
                                const std::size_t dIdx =
                                    static_cast<std::size_t>(y) * static_cast<std::size_t>(input.width) +
                                    static_cast<std::size_t>(x);
                                if (src.canUnload != nullptr &&
                                    (dIdx >= src.canUnload->size() || (*src.canUnload)[dIdx] == 0))
                                {
                                    continue;
                                }
                                const bool capStands = std::ranges::any_of(ENTRY_DIRECTIONS, [&](EntryDirection d) {
                                    return capGrid.cost(x, y, d) != IMPASSABLE_COST;
                                });
                                if (!capStands)
                                    continue;
                                std::int32_t minWalkTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                                {
                                    const StepVector sv = entryStep(dir);
                                    const int ux = x + sv.dx;
                                    const int uy = y + sv.dy;
                                    if (!capGrid.onGrid(ux, uy))
                                        continue;
                                    const std::size_t uIdx =
                                        static_cast<std::size_t>(uy) * static_cast<std::size_t>(input.width) +
                                        static_cast<std::size_t>(ux);
                                    if (uIdx < capRev.size() && capRev[uIdx] < minWalkTurns)
                                        minWalkTurns = capRev[uIdx];
                                }
                                if (minWalkTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                const std::int32_t walkT = std::max<std::int32_t>(0, minWalkTurns - 1);
                                for (const auto & [emTile, df, sailBase] : src.departFwds)
                                {
                                    const std::int32_t rawSail = liveMoveTurnsBetween(
                                        src.trCanonGrid, emTile, src.trMove, TilePoint{x, y}, df);
                                    if (rawSail >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                        continue;
                                    const std::int32_t sailT = std::max<std::int32_t>(1, rawSail);
                                    best = std::min(best, sailBase + sailT + walkT);
                                }
                            }
                        }
                    }
                    return best;
                };
                std::vector<std::int32_t> propOwnFerryArrive(input.properties.size(), UNIFIED_PROD_UNREACHABLE_TURNS);
                for (std::size_t pi = 0; pi < input.properties.size(); ++pi)
                {
                    auto & cp = input.properties[pi];
                    if (cp.owner != OwnerSign::Neutral || ownAnchors.empty())
                        continue;
                    const std::int32_t minOwn = minAnchorTurns(ownAnchors, cp.tile);
                    std::int32_t minOwnEff = minOwn;
                    const auto losesRace = [&](std::int32_t otherT, std::int32_t ownT) -> bool {
                        return cp.singleTurnStepActivate ? (otherT <= ownT) : (otherT + 1 < ownT);
                    };
                    if (!enemyAnchors.empty())
                    {
                        const std::int32_t minEnemy = minAnchorTurns(enemyAnchors, cp.tile);
                        cp.enemyCapperTurn = minEnemy;
                        if (minEnemy < UNIFIED_PROD_UNREACHABLE_TURNS && losesRace(minEnemy, minOwnEff))
                        {
                            if (!input.friendlyTransports.empty())
                            {
                                propOwnFerryArrive[pi] = minOwnFerryTurns(cp.tile);
                                minOwnEff = std::min(minOwnEff, propOwnFerryArrive[pi]);
                            }
                            if (losesRace(minEnemy, minOwnEff))
                                cp.blocked = true;
                        }
                    }
                    if (!cp.blocked && !alliedAnchors.empty())
                    {
                        const std::int32_t minAlly = minAnchorTurns(alliedAnchors, cp.tile);
                        if (minAlly < UNIFIED_PROD_UNREACHABLE_TURNS && losesRace(minAlly, minOwnEff))
                        {
                            if (!input.friendlyTransports.empty() && propOwnFerryArrive[pi] >= UNIFIED_PROD_UNREACHABLE_TURNS)
                            {
                                propOwnFerryArrive[pi] = minOwnFerryTurns(cp.tile);
                                minOwnEff = std::min(minOwnEff, propOwnFerryArrive[pi]);
                            }
                            if (losesRace(minAlly, minOwnEff))
                                cp.blocked = true;
                        }
                    }
                    if (cp.singleTurnStepActivate)
                    {
                        if (!input.friendlyTransports.empty() && minOwnEff >= horizon &&
                            propOwnFerryArrive[pi] >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        {
                            propOwnFerryArrive[pi] = minOwnFerryTurns(cp.tile);
                            minOwnEff = std::min(minOwnEff, propOwnFerryArrive[pi]);
                        }
                        cp.oneShotStrategicSwing = computeProjectedSiloSwing(
                            input.futureCombatCapByTurn, input.enemyFutureCombatCapByTurn,
                            liveFriendlyUnits.size(), liveEnemyCount,
                            ownProdSiteCnt, totalEnemyProdSiteCnt, minOwnEff, cp.enemyCapperTurn, horizon,
                            liveSiloSwingOwn, liveSiloSwingEnemy);
                        if (minOwnEff >= horizon)
                            cp.blocked = true;
                    }
                }

                // Block contested properties via 1:1 conserved physical guard-and-escort timelines (zero arbitrary turn caps).
                struct LiveGuardState
                {
                    std::size_t ei{0};
                    MilliFunds liveCap{0};
                    int canonGridId{-1};
                    const std::vector<std::int32_t> * fwd{nullptr};
                };
                std::vector<LiveGuardState> liveGuards;
                for (std::size_t ei = 0; ei < input.enemies.size(); ++ei)
                {
                    const auto & eu = input.enemies[ei];
                    Unit * pEnemy = ei < liveEnemyUnits.size() ? liveEnemyUnits[ei] : nullptr;
                    if (eu.isProjected || eu.spawnDelayTurns > 0 || eu.hp <= 0.0 ||
                        pEnemy == nullptr || pEnemy->getOwner() == nullptr)
                        continue;
                    const MilliFunds liveCap = static_cast<MilliFunds>(std::llround(
                        (static_cast<double>(eu.replacementCost) * eu.hp) / UNIFIED_PROD_FULL_HP));
                    if (liveCap <= 0)
                        continue;
                    int cid = -1;
                    const std::vector<std::int32_t> * fwd = nullptr;
                    if (eu.movementPoints > 0 && pEnemy->hasWeapons())
                    {
                        cid = (eu.gridId >= 0 && eu.gridId < static_cast<int>(inputLocalToCanon.size()))
                            ? inputLocalToCanon[static_cast<std::size_t>(eu.gridId)]
                            : ensurePlayerUnitCanonGrid(*pEnemy->getOwner(), pEnemy->getUnitID());
                        fwd = &getLiveFwd(cid, eu.tile);
                    }
                    liveGuards.push_back({ei, liveCap, cid, fwd});
                }

                struct LiveEscortState
                {
                    Unit * unit{nullptr};
                    KnownUnit known;
                    MilliFunds cost{0};
                    MilliFunds liveCap{0};
                    int canonGridId{-1};
                    const std::vector<std::int32_t> * fwd{nullptr};
                };
                std::vector<LiveEscortState> liveEscorts;
                for (const auto & [ki, pFriendly] : liveFriendlyUnits)
                {
                    const auto & fKnown = knowledge.units()[static_cast<std::size_t>(ki)];
                    if (!fKnown.hasWeapons || pFriendly->getHp() <= 0.0 || fKnown.capturePoints > 0)
                        continue;
                    if (fKnown.canCapture && fKnown.captureRate > 0)
                        continue;
                    Player & fOwner = pFriendly->getOwner() != nullptr ? *pFriendly->getOwner() : player;
                    const qint32 rawCost = fOwner.getCosts(fKnown.unitId, QPoint(fKnown.x, fKnown.y));
                    const MilliFunds fullCost = toMilliFunds(std::max<qint32>(0, rawCost > 0 ? rawCost : pFriendly->getUnitCosts()));
                    const MilliFunds liveCap = static_cast<MilliFunds>(std::llround(
                        (static_cast<double>(fullCost) * static_cast<double>(pFriendly->getHp())) / UNIFIED_PROD_FULL_HP));
                    if (liveCap <= 0)
                        continue;
                    int cid = -1;
                    const std::vector<std::int32_t> * fwd = nullptr;
                    if (fKnown.movementPoints > 0)
                    {
                        cid = ensurePlayerUnitCanonGrid(fOwner, fKnown.unitId);
                        fwd = &getLiveFwd(cid, {fKnown.x, fKnown.y});
                    }
                    liveEscorts.push_back({pFriendly, fKnown, fullCost, liveCap, cid, fwd});
                }

                // Filter input.ownProperties against all live friendly defenders (ground, air, naval) before handing to UnifiedProductionModel.
                if (!input.ownProperties.empty())
                {
                    std::vector<ProductionOwnProperty> keptOwn;
                    keptOwn.reserve(input.ownProperties.size());
                    for (const auto & op : input.ownProperties)
                    {
                        int bestEi = -1;
                        std::int32_t bestDist = UNIFIED_PROD_UNREACHABLE_TURNS;
                        std::int32_t bestInterrupt = horizon;
                        for (std::size_t ei = 0; ei < input.enemies.size() && ei < liveEnemyUnits.size(); ++ei)
                        {
                            const auto & eu = input.enemies[ei];
                            Unit * pCap = liveEnemyUnits[ei];
                            if (pCap == nullptr || !eu.canCapture || eu.captureRate <= 0 || eu.hp <= 0.0 ||
                                eu.isProjected || eu.tile == INVALID_TILE || eu.initialFriendlyCoverage >= 1.0)
                            {
                                continue;
                            }
                            std::int32_t distT = UNIFIED_PROD_UNREACHABLE_TURNS;
                            if (eu.tile == op.tile)
                            {
                                distT = 0;
                            }
                            else if (eu.movementPoints > 0 && pCap->getOwner() != nullptr)
                            {
                                const int cid = (eu.gridId >= 0 && eu.gridId < static_cast<int>(inputLocalToCanon.size()))
                                    ? inputLocalToCanon[static_cast<std::size_t>(eu.gridId)]
                                    : ensurePlayerUnitCanonGrid(*pCap->getOwner(), pCap->getUnitID());
                                distT = liveMoveTurnsBetween(cid, eu.tile, eu.movementPoints, op.tile);
                            }
                            if (distT >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                continue;
                            const std::int32_t capT = std::max<std::int32_t>(
                                1, (capPts + eu.captureRate - 1) / eu.captureRate);
                            const std::int32_t lastInt =
                                eu.spawnDelayTurns + std::max<std::int32_t>(1, distT) + capT - 2;
                            if (lastInt < 1 || lastInt >= horizon)
                                continue;
                            if (distT < bestDist || (distT == bestDist && lastInt < bestInterrupt))
                            {
                                bestEi = static_cast<int>(ei);
                                bestDist = distT;
                                bestInterrupt = lastInt;
                            }
                        }
                        if (bestEi < 0)
                            continue;
                        Unit * pCap = liveEnemyUnits[static_cast<std::size_t>(bestEi)];
                        const TilePoint capTile = input.enemies[static_cast<std::size_t>(bestEi)].tile;
                        bool defended = false;
                        for (const auto & esc : liveEscorts)
                        {
                            const std::int32_t fMinR = std::max<std::int32_t>(1, esc.known.minRange);
                            const std::int32_t fMaxR = std::max(fMinR, esc.known.maxRange);
                            if (oracle.baseDamageWithAmmo(*esc.unit, *pCap, fMinR, fMinR, fMaxR) <= 0.0)
                                continue;
                            const std::int32_t movedDelay = esc.known.hasMoved ? 1 : 0;
                            const std::int32_t strikeOp = minTurnsToStrikeTile(
                                esc.fwd, {esc.known.x, esc.known.y}, esc.known.movementPoints,
                                esc.known.canMoveAndFire, fMinR, fMaxR, op.tile);
                            const std::int32_t strikeCap = minTurnsToStrikeTile(
                                esc.fwd, {esc.known.x, esc.known.y}, esc.known.movementPoints,
                                esc.known.canMoveAndFire, fMinR, fMaxR, capTile);
                            if ((strikeOp < UNIFIED_PROD_UNREACHABLE_TURNS && strikeOp + movedDelay <= bestInterrupt) ||
                                (strikeCap < UNIFIED_PROD_UNREACHABLE_TURNS && strikeCap + movedDelay <= bestInterrupt))
                            {
                                defended = true;
                                break;
                            }
                        }
                        if (!defended)
                            keptOwn.push_back(op);
                    }
                    input.ownProperties = std::move(keptOwn);
                }

                const std::size_t propCount = input.properties.size();
                std::vector<std::int32_t> guardStrikeCache(liveGuards.size() * propCount, -1);
                const auto getGuardStrikeTurn = [&](std::size_t gi, std::size_t pi) -> std::int32_t {
                    std::int32_t & cached = guardStrikeCache[gi * propCount + pi];
                    if (cached >= 0)
                        return cached;
                    const auto & g = liveGuards[gi];
                    const auto & eu = input.enemies[g.ei];
                    cached = minTurnsToStrikeTile(
                        g.fwd, eu.tile, eu.movementPoints, eu.canMoveAndFire,
                        eu.minRange, eu.maxRange, input.properties[pi].tile);
                    return cached;
                };

                if (!liveGuards.empty() && !ownAnchors.empty())
                {
                    struct GuardTimeline
                    {
                        TilePoint curTile{INVALID_TILE};
                        std::int32_t curTurn{0};
                        const std::vector<std::int32_t> * curFwd{nullptr};
                    };
                    std::vector<GuardTimeline> guardState(liveGuards.size());
                    for (std::size_t gi = 0; gi < liveGuards.size(); ++gi)
                    {
                        guardState[gi] = {input.enemies[liveGuards[gi].ei].tile, 0, liveGuards[gi].fwd};
                    }
                    std::vector<GuardTimeline> escortState(liveEscorts.size());
                    for (std::size_t esi = 0; esi < liveEscorts.size(); ++esi)
                    {
                        const auto & esc = liveEscorts[esi];
                        escortState[esi] = {{esc.known.x, esc.known.y}, esc.known.hasMoved ? 1 : 0, esc.fwd};
                    }
                    struct ContestedPropCand
                    {
                        std::size_t pi{0};
                        std::int32_t capArrive{UNIFIED_PROD_UNREACHABLE_TURNS};
                        std::int32_t capFinish{0};
                        bool hasDirectGarrison{false};
                        bool isHq{false};
                        bool isProdSite{false};
                        MilliFunds stake{0};
                    };
                    std::vector<ContestedPropCand> propOrder;
                    propOrder.reserve(propCount);
                    for (std::size_t pi = 0; pi < propCount; ++pi)
                    {
                        auto & cp = input.properties[pi];
                        if (cp.blocked || (cp.owner != OwnerSign::Enemy && cp.owner != OwnerSign::Neutral))
                            continue;
                        const bool isNeutralProp = cp.owner == OwnerSign::Neutral;
                        const bool midCaptureByOurs = std::ranges::any_of(liveFriendlyUnits, [&](const auto & pair) {
                            const auto & fk = knowledge.units()[static_cast<std::size_t>(pair.first)];
                            return fk.capturePoints > 0 && fk.x == cp.tile.x && fk.y == cp.tile.y;
                        });
                        if (midCaptureByOurs)
                            continue;
                        const std::int32_t capArrive = std::min(minAnchorTurns(ownAnchors, cp.tile), propOwnFerryArrive[pi]);
                        if (capArrive >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        {
                            // Island neutrals are captured via amphibious ferries; only mark unreachable enemy land props blocked.
                            if (!isNeutralProp)
                                cp.blocked = true;
                            continue;
                        }
                        const std::int32_t capFinish = std::min<std::int32_t>(horizon, std::max<std::int32_t>(1, capArrive) + 1);
                        const bool hasGarrison = std::ranges::any_of(liveGuards, [&](const LiveGuardState & g) {
                            return input.enemies[g.ei].tile == cp.tile;
                        });
                        const MilliFunds lostEnemy = cp.enemyLostIncome >= 0 ? cp.enemyLostIncome : cp.income;
                        const MilliFunds swing = cp.owner == OwnerSign::Enemy ? (cp.income + lostEnemy) : cp.income;
                        const std::int32_t remTurns = std::max<std::int32_t>(0, horizon - capFinish);
                        const MilliFunds stake = scalePaybackToRelevanceHorizon(swing * remTurns, horizon) +
                            cp.hqEliminationValue + cp.oneShotStrategicSwing;
                        const bool isProdSite = std::ranges::any_of(input.sites, [&](const UnifiedProductionSite & s) {
                            return s.tile == cp.tile && !s.buildableTemplateIndices.empty();
                        });
                        propOrder.push_back({pi, capArrive, capFinish, hasGarrison, cp.hqEliminationValue > 0, isProdSite, stake});
                    }
                    std::stable_sort(propOrder.begin(), propOrder.end(), [](const ContestedPropCand & a, const ContestedPropCand & b) {
                        if (a.hasDirectGarrison != b.hasDirectGarrison)
                            return a.hasDirectGarrison > b.hasDirectGarrison;
                        if (a.isHq != b.isHq)
                            return a.isHq > b.isHq;
                        if (a.isProdSite != b.isProdSite)
                            return a.isProdSite > b.isProdSite;
                        if (a.stake != b.stake)
                            return a.stake > b.stake;
                        if (a.capFinish != b.capFinish)
                            return a.capFinish < b.capFinish;
                        return a.pi < b.pi;
                    });
                    const auto advanceUnitTimeline = [&](GuardTimeline & tl, int canonGridId, std::int32_t movePts,
                                                         TilePoint targetTile, std::int32_t minRange,
                                                         std::int32_t maxRange, std::int32_t arriveTurn,
                                                         std::int32_t capArrive) {
                        const std::int32_t effMin = std::max<std::int32_t>(1, minRange);
                        const std::int32_t effMax = std::max(effMin, maxRange);
                        const std::int32_t dCur = manhattanDistance(tl.curTile, targetTile);
                        const bool firesFromCurrent = dCur >= effMin && dCur <= effMax;
                        tl.curTurn = std::max(arriveTurn, capArrive) + 1;
                        if (firesFromCurrent || tl.curTile == targetTile || tl.curFwd == nullptr || movePts <= 0)
                            return;
                        const bool useStepped = canonGridId >= 0 &&
                            static_cast<std::size_t>(canonGridId) < canonGrids.size() &&
                            canonGrids[static_cast<std::size_t>(canonGridId)]->maxEdgeCost() > 1;
                        const std::vector<std::int32_t> & srcGrid =
                            useStepped ? getLiveTurnStepped(canonGridId, tl.curTile, movePts) : *tl.curFwd;
                        const std::int32_t unreachVal = useStepped
                            ? UNIFIED_PROD_UNREACHABLE_TURNS : std::numeric_limits<std::int32_t>::max();
                        TilePoint bestFireTile = INVALID_TILE;
                        std::int32_t bestVal = unreachVal;
                        for (std::int32_t dy = -effMax; dy <= effMax; ++dy)
                        {
                            const std::int32_t ny = targetTile.y + dy;
                            if (ny < 0 || ny >= input.height)
                                continue;
                            const std::int32_t remX = effMax - std::abs(dy);
                            for (std::int32_t dx = -remX; dx <= remX; ++dx)
                            {
                                const std::int32_t d = std::abs(dx) + std::abs(dy);
                                if (d < effMin || d > effMax)
                                    continue;
                                const std::int32_t nx = targetTile.x + dx;
                                if (nx < 0 || nx >= input.width)
                                    continue;
                                const std::size_t idx =
                                    static_cast<std::size_t>(ny) * static_cast<std::size_t>(input.width) +
                                    static_cast<std::size_t>(nx);
                                if (idx < srcGrid.size() && srcGrid[idx] < bestVal)
                                {
                                    bestVal = srcGrid[idx];
                                    bestFireTile = {nx, ny};
                                }
                            }
                        }
                        if (bestFireTile != INVALID_TILE && bestFireTile != tl.curTile)
                        {
                            tl.curTile = bestFireTile;
                            tl.curFwd = (canonGridId >= 0) ? &getLiveFwd(canonGridId, tl.curTile) : nullptr;
                        }
                    };
                    for (const auto & pc : propOrder)
                    {
                        const std::size_t pi = pc.pi;
                        auto & cp = input.properties[pi];
                        const bool isNeutralProp = cp.owner == OwnerSign::Neutral;
                        struct ReachableGuard
                        {
                            std::size_t gi{0};
                            std::size_t ei{0};
                            MilliFunds liveCap{0};
                            std::int32_t arriveTurn{0};
                        };
                        std::vector<ReachableGuard> candGuards;
                        MilliFunds enemyGuardCap = 0;
                        for (std::size_t gi = 0; gi < liveGuards.size(); ++gi)
                        {
                            const auto & g = liveGuards[gi];
                            const auto & eu = input.enemies[g.ei];
                            const auto & gtl = guardState[gi];
                            if (gtl.curTurn > pc.capFinish)
                                continue;
                            Unit * pEnemy = liveEnemyUnits[g.ei];
                            if (gtl.curTile == cp.tile)
                            {
                                const std::int32_t arrT = gtl.curTurn;
                                candGuards.push_back({gi, g.ei, g.liveCap, arrT});
                                enemyGuardCap += g.liveCap;
                                continue;
                            }
                            if (!pEnemy->hasWeapons())
                                continue;
                            // For neutral properties, only non-capturing combat guards block cappers so equal Inf races stay contested.
                            if (isNeutralProp && eu.canCapture)
                                continue;
                            const std::int32_t tStrike = (gtl.curTile == eu.tile)
                                ? getGuardStrikeTurn(gi, pi)
                                : minTurnsToStrikeTile(
                                      gtl.curFwd, gtl.curTile, eu.movementPoints, eu.canMoveAndFire,
                                      eu.minRange, eu.maxRange, cp.tile);
                            if (tStrike < UNIFIED_PROD_UNREACHABLE_TURNS && gtl.curTurn + tStrike <= pc.capFinish)
                            {
                                candGuards.push_back({gi, g.ei, g.liveCap, gtl.curTurn + tStrike});
                                enemyGuardCap += g.liveCap;
                            }
                        }
                        if (enemyGuardCap <= 0)
                            continue;
                        struct ReachableEscort
                        {
                            std::size_t esi{0};
                            MilliFunds liveCap{0};
                            std::int32_t arriveTurn{0};
                        };
                        std::vector<ReachableEscort> candEscorts;
                        MilliFunds friendlyEscortCap = 0;
                        for (std::size_t esi = 0; esi < liveEscorts.size(); ++esi)
                        {
                            const auto & esc = liveEscorts[esi];
                            const auto & etl = escortState[esi];
                            if (etl.curTurn > pc.capFinish)
                                continue;
                            const std::int32_t fMinR = std::max<std::int32_t>(1, esc.known.minRange);
                            const std::int32_t fMaxR = std::max(fMinR, esc.known.maxRange);
                            const std::int32_t tEscort = minTurnsToStrikeTile(
                                etl.curFwd, etl.curTile, esc.known.movementPoints,
                                esc.known.canMoveAndFire, fMinR, fMaxR, cp.tile);
                            if (tEscort >= UNIFIED_PROD_UNREACHABLE_TURNS || etl.curTurn + tEscort > pc.capFinish)
                                continue;
                            bool effectiveEscort = !esc.known.canCapture;
                            if (!effectiveEscort)
                            {
                                ProductionUnitTemplate fTmpl;
                                fTmpl.cost = esc.cost;
                                fTmpl.minRange = fMinR;
                                fTmpl.maxRange = fMaxR;
                                fTmpl.canMoveAndFire = esc.known.canMoveAndFire;
                                fTmpl.canCounterOnRangeAttacks = queryCanCounterOnRangeAttacks(*esc.unit);
                                fTmpl.hasWeapons = true;
                                for (const auto & rg : candGuards)
                                {
                                    Unit * pGuard = liveEnemyUnits[rg.ei];
                                    const auto & geu = input.enemies[rg.ei];
                                    const double bDmg = oracle.baseDamageWithAmmo(
                                        *esc.unit, *pGuard, fMinR, fMinR, fMaxR) *
                                        (static_cast<double>(esc.unit->getHp()) / UNIFIED_PROD_FULL_HP);
                                    const double rDmg = canCounterAtDist(
                                        fMinR, geu.minRange, geu.maxRange, geu.canCounterOnRangeAttacks)
                                        ? std::max(0.0, oracle.baseDamageWithAmmo(
                                              *pGuard, *esc.unit, fMinR, geu.minRange, geu.maxRange))
                                        : 0.0;
                                    if (UnifiedProductionModel::firstStrikeNetTrade(
                                            fTmpl, geu, bDmg, rDmg, fMinR,
                                            input.useAdvanceWars4DamageFormula,
                                            input.terrainDefensePerStarPct,
                                            input.hpDefenseReduction) > 0.0)
                                    {
                                        effectiveEscort = true;
                                        break;
                                    }
                                }
                            }
                            if (effectiveEscort)
                            {
                                candEscorts.push_back({esi, esc.liveCap, etl.curTurn + tEscort});
                                friendlyEscortCap += esc.liveCap;
                            }
                        }
                        std::stable_sort(candGuards.begin(), candGuards.end(), [](const ReachableGuard & a, const ReachableGuard & b) {
                            if (a.arriveTurn != b.arriveTurn)
                                return a.arriveTurn < b.arriveTurn;
                            return a.liveCap > b.liveCap;
                        });
                        if (enemyGuardCap > friendlyEscortCap)
                        {
                            cp.blocked = true;
                            // Commit only the minimal enemy guards needed to overmatch local escorts so no guard clones across the map.
                            MilliFunds committedGuardCap = 0;
                            for (const auto & rg : candGuards)
                            {
                                const auto & g = liveGuards[rg.gi];
                                const auto & eu = input.enemies[rg.ei];
                                advanceUnitTimeline(
                                    guardState[rg.gi], g.canonGridId, eu.movementPoints, cp.tile,
                                    eu.minRange, eu.maxRange, rg.arriveTurn, pc.capArrive);
                                committedGuardCap += rg.liveCap;
                                if (committedGuardCap > friendlyEscortCap)
                                    break;
                            }
                        }
                        else
                        {
                            // Friendly escorts neutralize the contesting enemy guards; commit both sides' minimal forces to this tile.
                            std::stable_sort(candEscorts.begin(), candEscorts.end(), [](const ReachableEscort & a, const ReachableEscort & b) {
                                if (a.arriveTurn != b.arriveTurn)
                                    return a.arriveTurn < b.arriveTurn;
                                return a.liveCap > b.liveCap;
                            });
                            MilliFunds committedEscortCap = 0;
                            for (const auto & re : candEscorts)
                            {
                                const auto & esc = liveEscorts[re.esi];
                                advanceUnitTimeline(
                                    escortState[re.esi], esc.canonGridId, esc.known.movementPoints, cp.tile,
                                    std::max<std::int32_t>(1, esc.known.minRange),
                                    std::max<std::int32_t>(1, esc.known.maxRange),
                                    re.arriveTurn, pc.capArrive);
                                committedEscortCap += re.liveCap;
                                if (committedEscortCap >= enemyGuardCap)
                                    break;
                            }
                            for (const auto & rg : candGuards)
                            {
                                const auto & g = liveGuards[rg.gi];
                                const auto & eu = input.enemies[rg.ei];
                                advanceUnitTimeline(
                                    guardState[rg.gi], g.canonGridId, eu.movementPoints, cp.tile,
                                    eu.minRange, eu.maxRange, rg.arriveTurn, pc.capArrive);
                            }
                        }
                    }
                }

                // Record earliest enemy capper arrival and earliest enemy combat strike turn per property for live-capper chain bounds.
                std::vector<std::pair<std::size_t, const std::vector<std::int32_t> *>> wave0ProjectedStrikers;
                for (std::size_t ei = 0; ei < input.enemies.size(); ++ei)
                {
                    const auto & eu = input.enemies[ei];
                    Unit * pEnemy = ei < liveEnemyUnits.size() ? liveEnemyUnits[ei] : nullptr;
                    if (!eu.isProjected || eu.spawnDelayTurns > 0 || eu.hp <= 0.0 ||
                        pEnemy == nullptr || pEnemy->getOwner() == nullptr || !pEnemy->hasWeapons())
                        continue;
                    const std::vector<std::int32_t> * fwd = nullptr;
                    if (eu.movementPoints > 0)
                    {
                        const int cid = (eu.gridId >= 0 && eu.gridId < static_cast<int>(inputLocalToCanon.size()))
                            ? inputLocalToCanon[static_cast<std::size_t>(eu.gridId)]
                            : ensurePlayerUnitCanonGrid(*pEnemy->getOwner(), pEnemy->getUnitID());
                        fwd = &getLiveFwd(cid, eu.tile);
                    }
                    wave0ProjectedStrikers.emplace_back(ei, fwd);
                }
                for (std::size_t pi = 0; pi < propCount; ++pi)
                {
                    const auto & cp = input.properties[pi];
                    if (!enemyAnchors.empty())
                        propEnemyCapperTurn[pi] = minAnchorTurns(enemyAnchors, cp.tile);
                    std::int32_t bestStrike = UNIFIED_PROD_UNREACHABLE_TURNS;
                    for (std::size_t gi = 0; gi < liveGuards.size(); ++gi)
                    {
                        const auto & g = liveGuards[gi];
                        const auto & eu = input.enemies[g.ei];
                        Unit * pEnemy = liveEnemyUnits[g.ei];
                        if (pEnemy == nullptr || !pEnemy->hasWeapons())
                            continue;
                        if (eu.tile == cp.tile)
                        {
                            bestStrike = 0;
                            break;
                        }
                        bestStrike = std::min(bestStrike, getGuardStrikeTurn(gi, pi));
                    }
                    for (const auto & [ei, fwd] : wave0ProjectedStrikers)
                    {
                        const auto & eu = input.enemies[ei];
                        const std::int32_t st = minTurnsToStrikeTile(
                            fwd, eu.tile, eu.movementPoints, eu.canMoveAndFire, eu.minRange, eu.maxRange, cp.tile);
                        if (st < UNIFIED_PROD_UNREACHABLE_TURNS)
                            bestStrike = std::min(bestStrike, 1 + st);
                    }
                    propEnemyStrikeTurn[pi] = bestStrike;
                }
            }

            const bool hasNonCapperCombat = std::ranges::any_of(liveFriendlyUnits, [&](const auto & pair) {
                const auto & fk = knowledge.units()[static_cast<std::size_t>(pair.first)];
                return !fk.canCapture && fk.hasWeapons && pair.second != nullptr && pair.second->getHp() > 0.0;
            });
            const bool hasCombatPresence = hasNonCapperCombat || input.friendlyDirectCapital > 0;
            if (!hasCombatPresence)
            {
                for (auto & cp : input.properties)
                {
                    if (cp.blocked || cp.tile.x < 0 || cp.tile.y < 0 ||
                        cp.tile.x >= input.width || cp.tile.y >= input.height)
                        continue;
                    if (enemyOneTurnThreatMask[maskIdxOf(cp.tile)] != 0)
                        cp.blocked = true;
                }
            }
            std::vector<ActiveLiveCapper> ownLiveCappers;
            std::vector<int> ownLiveCapperKis;
            for (const auto & [ki, pFriendly] : liveFriendlyUnits)
            {
                const auto & known = knowledge.units()[static_cast<std::size_t>(ki)];
                if (!known.canCapture || known.captureRate <= 0 || known.movementPoints <= 0)
                    continue;
                const int move = std::max<int>(1, known.movementPoints);
                const int capTurns = (capPts + known.captureRate - 1) / known.captureRate;
                TilePoint curTile{known.x, known.y};
                std::int32_t curTurn = known.hasMoved ? 1 : 0;
                if (known.capturePoints > 0)
                {
                    for (auto & cp : input.properties)
                    {
                        if (cp.tile == curTile)
                        {
                            const int remCap = std::max<int>(
                                1, (capPts - known.capturePoints + known.captureRate - 1) / known.captureRate);
                            const std::int32_t finishTurn = curTurn + remCap - 1;
                            cp.claimedTurn = std::min<std::int32_t>(cp.claimedTurn, finishTurn);
                            curTurn = finishTurn + 1;
                            break;
                        }
                    }
                }
                if (known.hpRounded >= 1 && curTurn < horizon - 1)
                {
                    const auto passIt = kiToFriendlyPassengerIdx.find(ki);
                    ownLiveCapperKis.push_back(ki);
                    ownLiveCappers.push_back(ActiveLiveCapper{
                        .curTile = curTile,
                        .curTurn = curTurn,
                        .move = move,
                        .capTurns = capTurns,
                        .canonGridId = ensurePlayerUnitCanonGrid(player, known.unitId),
                        .fwd = nullptr,
                        .busyInitial = (known.capturePoints > 0),
                        .passengerIdx = passIt != kiToFriendlyPassengerIdx.end() ? passIt->second : -1,
                    });
                }
            }
            std::vector<std::uint8_t> ownClaimedOnFoot;
            const std::int32_t busyOwnCappers = claimLiveCappersSimultaneously(
                horizon, input, ownLiveCappers, input.properties, &enemyOneTurnThreatMask, hasCombatPresence,
                &propEnemyStrikeTurn, &propEnemyCapperTurn, &ownClaimedOnFoot);
            std::vector<std::uint8_t> committedCapperMask(knowledge.units().size(), 0);
            for (std::size_t ci = 0; ci < ownLiveCappers.size() && ci < ownClaimedOnFoot.size(); ++ci)
            {
                if ((ownClaimedOnFoot[ci] != 0 || ownLiveCappers[ci].busyInitial) &&
                    ownLiveCapperKis[ci] >= 0 &&
                    static_cast<std::size_t>(ownLiveCapperKis[ci]) < committedCapperMask.size())
                {
                    committedCapperMask[static_cast<std::size_t>(ownLiveCapperKis[ci])] = 1;
                }
                const int pIdx = ownLiveCappers[ci].passengerIdx;
                if (ownClaimedOnFoot[ci] != 0 && pIdx >= 0 && static_cast<std::size_t>(pIdx) < input.friendlyPassengers.size())
                    input.friendlyPassengers[static_cast<std::size_t>(pIdx)].claimedOnFoot = true;
            }
            for (const auto & fpPlan : deferredCapperCovPlans)
            {
                const int ki = liveFriendlyUnits[fpPlan.orderIdx].first;
                if (ki < 0 || static_cast<std::size_t>(ki) >= committedCapperMask.size() ||
                    committedCapperMask[static_cast<std::size_t>(ki)] == 0)
                {
                    applyLiveFriendlyCoverageFor(fpPlan);
                }
            }
            const std::int32_t totalMobileCappers = static_cast<std::int32_t>(
                std::floor(totalMobileCapperHp / UNIFIED_PROD_FULL_HP));
            input.friendlyScreenBodies = std::max<std::int32_t>(0, totalMobileCappers - busyOwnCappers) + extraGroundScreenBodies;
        }

        measureDomainCorridorWidths(input, &siteEnemyOwnerId, &liveEnemyUnits, liveEnemyCount);

        plS8 += profElapsedMs(profStepT);
        profStepT = profNow();
        UnifiedProductionModel builtModel(std::move(input), collectPrecomputedForward(inputCanonToLocal, true));
        if (computeEnemyBlockDenial && builtModel.currentFunds() > 0)
        {
            const auto & builtIn = builtModel.input();
            std::vector<TilePoint> allOwnWave0Tiles;
            for (const auto & s : builtIn.sites)
            {
                if (s.owner == OwnerSign::Ours && s.tile != INVALID_TILE)
                    allOwnWave0Tiles.push_back(s.tile);
            }
            const qint32 ownUnitLimit = pProdRules != nullptr ? pProdRules->getUnitLimit() : 0;
            if (!allOwnWave0Tiles.empty() && (ownUnitLimit <= 0 || player.getUnitCount() < ownUnitLimit))
            {
                const ProductionPlan ownPlan0 = builtModel.planBuilds(allOwnWave0Tiles, builtModel.currentFunds());
                const std::size_t kCount = knowledge.units().size();
                std::vector<ProjectedProductionSpawn> ownSpawns;
                ownSpawns.reserve(ownPlan0.orders.size());
                for (const auto & ord : ownPlan0.orders)
                {
                    if (ord.survivingCapital <= 0 || ord.cost <= 0 || ord.templateIndex < 0 ||
                        static_cast<std::size_t>(ord.templateIndex) >= builtIn.templates.size())
                    {
                        continue;
                    }
                    const auto & tmpl = builtIn.templates[static_cast<std::size_t>(ord.templateIndex)];
                    ProjectedProductionSpawn ps;
                    for (std::size_t si = 0; si < builtIn.sites.size(); ++si)
                    {
                        if (builtIn.sites[si].owner == OwnerSign::Ours && builtIn.sites[si].tile == ord.tile)
                        {
                            ps.siteIdx = static_cast<int>(si);
                            break;
                        }
                    }
                    ps.tile = ord.tile;
                    ps.ownerPlayerId = player.getPlayerID();
                    ps.templateIdx = ord.templateIndex;
                    ps.unitId = ord.unitId;
                    ps.cost = ord.cost;
                    ps.hp = UNIFIED_PROD_FULL_HP * static_cast<double>(ord.survivingCapital) / static_cast<double>(ord.cost);
                    ps.gridId = tmpl.gridId;
                    ps.movementPoints = tmpl.movementPoints;
                    ps.minRange = tmpl.minRange;
                    ps.maxRange = tmpl.maxRange;
                    ps.canMoveAndFire = tmpl.canMoveAndFire;
                    ps.canCounterOnRangeAttacks = tmpl.canCounterOnRangeAttacks;
                    ps.isStealthCapable = tmpl.isStealthCapable;
                    ps.canCapture = tmpl.canCapture;
                    ps.captureRate = tmpl.captureRate;
                    ps.hasWeapons = tmpl.hasWeapons;
                    ps.bypassesGroundScreen = tmpl.bypassesGroundDefense;
                    ps.ignoresCollision = tmpl.ignoresCollision;
                    Unit * ownProbePtr = &getEnemyProbe(player, ord.unitId);
                    ps.useTerrainDefense = ownProbePtr->useTerrainDefense();
                    ps.unitType = static_cast<GameEnums::UnitType>(tmpl.unitType);
                    ps.padOccupiedNow = map.onMap(ord.tile.x, ord.tile.y) &&
                        map.getTerrain(ord.tile.x, ord.tile.y) != nullptr &&
                        map.getTerrain(ord.tile.x, ord.tile.y)->getUnit() != nullptr;
                    ps.spawnMoveTurn = 2;
                    ps.baseDamageVsUnitKi.assign(kCount, 0.0);
                    ps.counterFromUnitKi.assign(kCount, 0.0);
                    ps.attackDamageFromUnitKi.assign(kCount, 0.0);
                    ps.canAttackStealthedUnitKi.assign(kCount, 1);
                    ps.unitCanAttackStealthedMeKi.assign(kCount, 1);
                    for (std::size_t ei = 0; ei < builtIn.enemies.size(); ++ei)
                    {
                        const auto & eu = builtIn.enemies[ei];
                        if (eu.knowledgeUnitIndex < 0 || static_cast<std::size_t>(eu.knowledgeUnitIndex) >= kCount)
                            continue;
                        const std::size_t uKi = static_cast<std::size_t>(eu.knowledgeUnitIndex);
                        if (ei < tmpl.baseDamageVsEnemy.size())
                            ps.baseDamageVsUnitKi[uKi] = std::max(0.0, tmpl.baseDamageVsEnemy[ei]);
                        if (ei < tmpl.returnDamageFromEnemy.size())
                            ps.counterFromUnitKi[uKi] = std::max(0.0, tmpl.returnDamageFromEnemy[ei]);
                        if (ei < tmpl.enemyFirstStrikeVsMe.size())
                            ps.attackDamageFromUnitKi[uKi] = std::max(0.0, tmpl.enemyFirstStrikeVsMe[ei]);
                        if (tmpl.isStealthCapable && ei < tmpl.enemyCanAttackStealthedMe.size())
                            ps.unitCanAttackStealthedMeKi[uKi] = tmpl.enemyCanAttackStealthedMe[ei] != 0 ? 1 : 0;
                        if (eu.isStealthCapable && ei < liveEnemyUnits.size() && liveEnemyUnits[ei] != nullptr)
                        {
                            Unit * pEnemyUnit = liveEnemyUnits[ei];
                            const bool eWasHidden = pEnemyUnit->getHidden();
                            if (!eWasHidden)
                                pEnemyUnit->setHidden(true);
                            ps.canAttackStealthedUnitKi[uKi] = ownProbePtr->canAttackStealthedUnit(pEnemyUnit) ? 1 : 0;
                            if (!eWasHidden)
                                pEnemyUnit->setHidden(false);
                        }
                    }
                    ownSpawns.push_back(std::move(ps));
                }
                builtModel.setProjectedOwnSpawns(std::move(ownSpawns));
            }
        }
        plPre += profElapsedMs(profStepT);
        if (profileEnabled)
        {
            if (std::FILE * f = std::fopen(profilePath, "a"))
            {
                std::fprintf(f,
                             "pl_s1=%.1f pl_s2=%.1f pl_s3_prep=%.1f pl_s3_em0=%.1f pl_s3_em1=%.1f pl_s3_blk=%.1f "
                             "pl_s45=%.1f pl_s6=%.1f pl_s7=%.1f pl_s8=%.1f pl_pre=%.1f\n",
                             plS1, plS2, plS3Prep, plS3Em0, plS3Em1, plS3Blk, plS45, plS6, plS7, plS8, plPre);
                std::fclose(f);
            }
        }
        return builtModel;
    }
}
