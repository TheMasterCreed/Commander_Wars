#include "ai/coordinator/unifiedproductionlive_internal.h"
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
#include <QScopeGuard>
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <ranges>

namespace Coordinator::ProdLiveInternal
{
    namespace
    {
        constexpr std::size_t HASH_MIX = 0x9e3779b97f4a7c15ULL;
        constexpr std::size_t HASH_SHIFT = 6;
        constexpr std::size_t HASH_RSHIFT = 2;

        std::size_t liveHashCombine(std::size_t h, std::int32_t v) noexcept
        {
            return h ^ (static_cast<std::size_t>(v) + HASH_MIX + (h << HASH_SHIFT) + (h >> HASH_RSHIFT));
        }

        std::uint8_t powerModeBits(Player & owner) noexcept
        {
            const CO * c0 = owner.getCO(0);
            const CO * c1 = owner.getCO(1);
            const std::uint8_t b0 = c0 != nullptr ? static_cast<std::uint8_t>(c0->getPowerMode()) : 0;
            const std::uint8_t b1 = c1 != nullptr ? static_cast<std::uint8_t>(c1->getPowerMode()) : 0;
            return static_cast<std::uint8_t>(b0 | (b1 << UNIT_COST_MOD_SHIFT));
        }

        std::uint8_t coZoneBitsAt(Player & owner, QPoint pt)
        {
            std::uint8_t bits = 0;
            CO * pCo0 = owner.getCO(0);
            CO * pCo1 = owner.getCO(1);
            Unit * pCu0 = pCo0 != nullptr ? pCo0->getCOUnit() : nullptr;
            Unit * pCu1 = pCo1 != nullptr ? pCo1->getCOUnit() : nullptr;
            if (pCu0 != nullptr && pCo0->getCORange() >= 0 &&
                manhattanDistance({pt.x(), pt.y()}, {pCu0->Unit::getX(), pCu0->Unit::getY()}) <= pCo0->getCORange())
            {
                bits |= 1;
            }
            if (pCu1 != nullptr && pCo1->getCORange() >= 0 &&
                manhattanDistance({pt.x(), pt.y()}, {pCu1->Unit::getX(), pCu1->Unit::getY()}) <= pCo1->getCORange())
            {
                bits |= UNIT_COST_MOD_SHIFT;
            }
            return bits;
        }

        bool gridEnterable(const MobilityCostGrid & g, TilePoint t) noexcept
        {
            if (!g.onGrid(t.x, t.y))
                return false;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                if (g.cost(t.x, t.y, dir) != IMPASSABLE_COST)
                    return true;
            }
            return false;
        }

        bool canVacateSiteWave0(const LiveBoardFactCache & ctx, const ProductionUnitTemplate * optSiteUnitTmpl,
                                const MobilityCostGrid * optGrid, TilePoint siteTile, Unit * pOcc, Player & owner)
        {
            if (pOcc == nullptr)
                return true;
            if (pOcc->getOwner() != &owner)
                return false;
            const qint32 mp = pOcc->getMovementpoints(QPoint(siteTile.x, siteTile.y));
            if (mp <= 0)
                return false;
            if (optGrid == nullptr)
                return true;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const int ax = siteTile.x + step.dx;
                const int ay = siteTile.y + step.dy;
                if (!optGrid->onGrid(ax, ay) || !ctx.map.onMap(ax, ay))
                    continue;
                if (optGrid->cost(ax, ay, dir) != IMPASSABLE_COST)
                    return true;
            }
            (void)optSiteUnitTmpl;
            return false;
        }
    } // namespace

    std::size_t LiveFwdKeyHash::operator()(const LiveFwdKey & k) const noexcept
    {
        std::size_t h = static_cast<std::size_t>(k.canonGridId) * HASH_MIX;
        h = liveHashCombine(h, k.x);
        h = liveHashCombine(h, k.y);
        return h;
    }

    std::size_t LiveTurnSteppedKeyHash::operator()(const LiveTurnSteppedKey & k) const noexcept
    {
        std::size_t h = static_cast<std::size_t>(k.canonGridId) * HASH_MIX;
        h = liveHashCombine(h, k.x);
        h = liveHashCombine(h, k.y);
        h = liveHashCombine(h, k.mp);
        return h;
    }

    ScopedUnpoweredCos::ScopedUnpoweredCos(Player & player)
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

    ScopedUnpoweredCos::~ScopedUnpoweredCos()
    {
        if (co0 != nullptr)
            co0->setPowerMode(prev0);
        if (co1 != nullptr)
            co1->setPowerMode(prev1);
    }

    bool canCounterAtDist(std::int32_t fireDist, std::int32_t defMinR,
                          std::int32_t defMaxR, bool defCanCounterRanged) noexcept
    {
        const std::int32_t effMin = std::max<std::int32_t>(1, defMinR);
        const std::int32_t effMax = std::max(effMin, defMaxR);
        if (fireDist < effMin || fireDist > effMax)
            return false;
        return fireDist == 1 || defCanCounterRanged;
    }

    ResupplyCapability classifyResupplyActions(const QStringList & actions)
    {
        ResupplyCapability cap;
        for (const QString & act : actions)
        {
            if (act == QLatin1String(CoreAI::ACTION_SUPPORTALL_RATION) ||
                act == QLatin1String(CoreAI::ACTION_SUPPORTALL_RATION_MONEY))
            {
                cap.areaRation = true;
            }
            else if (act == QLatin1String(CoreAI::ACTION_SUPPORTSINGLE_SUPPLY))
            {
                cap.ammo2Supply = true;
            }
            else if (act == QLatin1String(CoreAI::ACTION_SUPPORTSINGLE_REPAIR) ||
                     act == QLatin1String(CoreAI::ACTION_SUPPORTSINGLE_FREEREPAIR))
            {
                cap.singleRepair = true;
            }
        }
        return cap;
    }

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

    bool isAllowedForPlayer(const QString & unitId, const QStringList & buildList)
    {
        return buildList.isEmpty() || buildList.contains(unitId);
    }

    std::int32_t gridAdjacentOpenSlots(const MobilityCostGrid & grid, TilePoint tile)
    {
        std::int32_t adjOpen = 0;
        for (const EntryDirection dir : ENTRY_DIRECTIONS)
        {
            const StepVector step = entryStep(dir);
            const TilePoint adj{tile.x + step.dx, tile.y + step.dy};
            if (gridEnterable(grid, adj))
                ++adjOpen;
        }
        return std::max<std::int32_t>(1, adjOpen);
    }

    LiveBoardFactCache::LiveBoardFactCache(
        GameMap & inMap, Player & inPlayer, const BattlefieldKnowledge & inKnowledge,
        MobilityFieldCache & inMobility, DamageOracle & inOracle,
        std::span<const PropertyFacts> inProps, const PropertyStockField & stockField)
        : map(inMap)
        , mainPlayer(inPlayer)
        , knowledge(inKnowledge)
        , mobilityFields(inMobility)
        , oracle(inOracle)
        , properties(inProps)
        , width(inKnowledge.width())
        , height(inKnowledge.height())
        , liveMapCells(static_cast<std::size_t>(std::max<qint32>(0, inKnowledge.width())) *
                       static_cast<std::size_t>(std::max<qint32>(0, inKnowledge.height())))
        , defaultCapPoints(stockField.capturePointsToCapture() > 0
                               ? stockField.capturePointsToCapture()
                               : UNIFIED_PROD_DEFAULT_CAP_POINTS)
        , pRules(inMap.getGameRules())
    {
        if (pRules != nullptr)
        {
            useAdvanceWars4 = (pRules->getDamageFormula() == GameEnums::DamageFormula_AdvanceWars4);
            terrainDefensePerStarPct = static_cast<double>(pRules->getTerrainDefense());
            hpDefenseReduction = pRules->getHpDefenseReduction();
            rivalEconomyHidden = pRules->getFogMode() != GameEnums::Fog_Off &&
                pRules->getFogMode() != GameEnums::Fog_OfMist;
            hasHqVictoryRule =
                pRules->hasVictoryRule(QString::fromLatin1(VICTORYRULE_NOHQ)) ||
                pRules->hasVictoryRule(QString::fromLatin1(VICTORYRULE_FIRSTHQ)) ||
                pRules->hasVictoryRule(QString::fromLatin1(VICTORYRULE_1NOHQ_TOWN_REPLACE));
        }

        const qint32 pCount = std::max<qint32>(1, map.getPlayerCount());
        const std::size_t uPlayers = static_cast<std::size_t>(pCount);
        ownerIncomeCache.assign(uPlayers, -1);
        ownerFundsCache.assign(uPlayers, -1);
        ownerUnitCountCache.assign(uPlayers, -1);
        ownerBuildListLoaded.assign(uPlayers, 0);
        ownerBuildListCache.resize(uPlayers);
        ownerHasPowerCache.assign(uPlayers, 0);
        prodSitesByOwner.resize(uPlayers);

        for (qint32 pi = 0; pi < pCount; ++pi)
        {
            if (Player * pP = map.getPlayer(pi))
            {
                const CO * c0 = pP->getCO(0);
                const CO * c1 = pP->getCO(1);
                if ((c0 != nullptr && c0->getPowerMode() != GameEnums::PowerMode_Off) ||
                    (c1 != nullptr && c1->getPowerMode() != GameEnums::PowerMode_Off))
                {
                    ownerHasPowerCache[static_cast<std::size_t>(pi)] = 1;
                }
            }
        }

        if (rivalEconomyHidden)
        {
            std::vector<MilliFunds> visIncome(uPlayers, 0);
            std::vector<qint32> visUnits(uPlayers, 0);
            for (const auto & prop : properties)
            {
                if (prop.ownerId >= 0 && prop.ownerId < pCount && knowledge.relation(prop.ownerId) == Relation::Enemy)
                    visIncome[static_cast<std::size_t>(prop.ownerId)] += toMilliFunds(std::max<qint32>(0, prop.incomePerTurn));
            }
            for (const auto & known : knowledge.units())
            {
                if (known.carrier == KnownUnit::NO_CARRIER && known.hpRounded > 0 &&
                    known.ownerId >= 0 && known.ownerId < pCount &&
                    knowledge.relation(known.ownerId) == Relation::Enemy)
                {
                    ++visUnits[static_cast<std::size_t>(known.ownerId)];
                }
            }
            for (qint32 pi = 0; pi < pCount; ++pi)
            {
                if (knowledge.relation(pi) == Relation::Enemy)
                {
                    ownerIncomeCache[static_cast<std::size_t>(pi)] = visIncome[static_cast<std::size_t>(pi)];
                    ownerFundsCache[static_cast<std::size_t>(pi)] = visIncome[static_cast<std::size_t>(pi)];
                    ownerUnitCountCache[static_cast<std::size_t>(pi)] = visUnits[static_cast<std::size_t>(pi)];
                }
            }
        }

        if (liveMapCells > 0)
            propTileToIdx.assign(liveMapCells, -1);
        for (std::size_t pi = 0; pi < properties.size(); ++pi)
        {
            const auto & prop = properties[pi];
            if (prop.x >= 0 && prop.y >= 0 && prop.x < width && prop.y < height)
                propTileToIdx[maskIdxOf({prop.x, prop.y})] = static_cast<std::int32_t>(pi);
            if (prop.canProduce && prop.ownerId >= 0 && prop.ownerId < pCount)
                prodSitesByOwner[static_cast<std::size_t>(prop.ownerId)].push_back(&prop);
        }
        siloRules = probeSiloParameters(map);
        for (const auto & b : knowledge.buildings())
        {
            if (map.onMap(b.x, b.y))
            {
                if (Building * pB = map.getTerrain(b.x, b.y)->getBuilding())
                {
                    allBuildings.push_back(pB);
                    allBuildingTiles.push_back({b.x, b.y});
                }
            }
            if (siloRules.launchBuildings.contains(b.buildingId))
                unfiredSiloTiles.push_back({b.x, b.y});
        }
        liveUnitCostByKi.assign(knowledge.units().size(), -1);
        liveUnitDefNoTerrainByKi.assign(knowledge.units().size(), std::numeric_limits<double>::quiet_NaN());
        liveUnitDefStarsByKi.assign(knowledge.units().size(), -1);
        liveFwdCache.reserve(LIVE_FWD_CACHE_INITIAL_BUCKETS);
    }

    std::size_t LiveBoardFactCache::maskIdxOf(TilePoint t) const noexcept
    {
        return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(t.x);
    }

    void LiveBoardFactCache::ensureUniqueTerrains()
    {
        if (uniqueTerrainsReady || liveMapCells == 0)
            return;
        uniqueTerrainsReady = true;
        std::map<QString, std::size_t> tidToIdx;
        cellTerrainIdx.resize(liveMapCells, 0);
        for (qint32 y = 0; y < height; ++y)
        {
            for (qint32 x = 0; x < width; ++x)
            {
                Terrain * pT = map.getTerrain(x, y);
                const QString tid = pT != nullptr ? pT->getID() : QString();
                auto [it, inserted] = tidToIdx.emplace(tid, uniqueTerrainSamples.size());
                if (inserted)
                    uniqueTerrainSamples.push_back(pT);
                cellTerrainIdx[maskIdxOf({x, y})] = it->second;
            }
        }
    }

    Unit & LiveBoardFactCache::getDetachedProbe(Player & ownerPlayer, const QString & unitId)
    {
        const std::pair<int, QString> key{ownerPlayer.getPlayerID(), unitId};
        auto it = detachedProbePool.find(key);
        if (it == detachedProbePool.end())
            it = detachedProbePool.emplace(key, std::make_unique<Unit>(unitId, &ownerPlayer, false, &map)).first;
        return *it->second;
    }

    MilliFunds LiveBoardFactCache::ownerIncome(Player & p)
    {
        const int pid = p.getPlayerID();
        if (pid < 0 || static_cast<std::size_t>(pid) >= ownerIncomeCache.size())
            return toMilliFunds(std::max<qint32>(0, p.calcIncome()));
        MilliFunds & slot = ownerIncomeCache[static_cast<std::size_t>(pid)];
        if (slot < 0)
            slot = toMilliFunds(std::max<qint32>(0, p.calcIncome()));
        return slot;
    }

    MilliFunds LiveBoardFactCache::ownerFunds(Player & p)
    {
        const int pid = p.getPlayerID();
        if (pid < 0 || static_cast<std::size_t>(pid) >= ownerFundsCache.size())
            return toMilliFunds(std::max<qint32>(0, p.getFunds()));
        MilliFunds & slot = ownerFundsCache[static_cast<std::size_t>(pid)];
        if (slot < 0)
            slot = toMilliFunds(std::max<qint32>(0, p.getFunds()));
        return slot;
    }

    qint32 LiveBoardFactCache::ownerUnitCount(Player & p)
    {
        const int pid = p.getPlayerID();
        if (pid < 0 || static_cast<std::size_t>(pid) >= ownerUnitCountCache.size())
            return p.getUnitCount();
        qint32 & slot = ownerUnitCountCache[static_cast<std::size_t>(pid)];
        if (slot < 0)
            slot = p.getUnitCount();
        return slot;
    }

    const QStringList & LiveBoardFactCache::ownerBuildList(Player & p)
    {
        const int pid = p.getPlayerID();
        if (pid < 0 || static_cast<std::size_t>(pid) >= ownerBuildListCache.size())
        {
            static const QStringList empty;
            return empty;
        }
        const std::size_t uPid = static_cast<std::size_t>(pid);
        if (ownerBuildListLoaded[uPid] == 0)
        {
            ownerBuildListLoaded[uPid] = 1;
            ownerBuildListCache[uPid] = p.getBuildList();
        }
        return ownerBuildListCache[uPid];
    }

    bool LiveBoardFactCache::playerHasActivePower(Player & p)
    {
        const int pid = p.getPlayerID();
        if (pid < 0 || static_cast<std::size_t>(pid) >= ownerHasPowerCache.size())
            return false;
        return ownerHasPowerCache[static_cast<std::size_t>(pid)] != 0;
    }

    qint32 LiveBoardFactCache::queryBuildingRepairBaseSteps(Building & building)
    {
        const auto [it, inserted] = buildingRepairBaseCache.try_emplace(&building);
        if (inserted)
            it->second = building.quoteDawnBaseRepairSteps().value_or(0);
        return it->second;
    }

    std::optional<qint32> LiveBoardFactCache::queryUnitDailyFuel(Player & ownerPlayer, const QString & unitId, bool isStealthed)
    {
        const auto key = std::tuple{ownerPlayer.getPlayerID(), unitId, isStealthed};
        const auto [it, inserted] = dailyFuelCache.try_emplace(key);
        if (inserted)
        {
            Unit & probe = getDetachedProbe(ownerPlayer, unitId);
            it->second = probe.getMaxFuel() > 0
                ? probe.quoteDawnFuelUpkeep(QPoint(INVALID_TILE.x, INVALID_TILE.y), isStealthed) : std::optional<qint32>{0};
        }
        return it->second;
    }

    bool LiveBoardFactCache::queryCanCounterOnRangeAttacks(Player & ownerPlayer, Unit & probe)
    {
        const QString uId = probe.getUnitID();
        const std::tuple<int, std::uint8_t, QString> key{ownerPlayer.getPlayerID(), powerModeBits(ownerPlayer), uId};
        if (const auto it = counterOnRangeCache.find(key); it != counterOnRangeCache.end())
            return it->second;
        bool res = false;
        if (Interpreter * pInterp = Interpreter::getInstance(); pInterp != nullptr)
        {
            QJSValueList args({JsThis::getJsThis(&probe), 0, 0,
                               JsThis::getJsThis(&probe), 0, COUNTER_RANGE_PROBE_DIST,
                               JsThis::getJsThis(nullptr),
                               GameEnums::LuckDamageMode_Average,
                               GameMap::getMapJsThis(&map)});
            const QJSValue erg = pInterp->doFunction(uId, QStringLiteral("canCounterOnRangeAttacks"), args);
            if (erg.isBool())
                res = erg.toBool();
        }
        counterOnRangeCache.emplace(key, res);
        return res;
    }

    UnitActionFlags LiveBoardFactCache::queryActionFlags(Player & ownerPlayer, const QString & unitId, Unit * optLiveUnit)
    {
        const std::pair<int, QString> key{ownerPlayer.getPlayerID(), unitId};
        if (const auto it = actionFlagsCache.find(key); it != actionFlagsCache.end())
            return it->second;
        Unit & probe = optLiveUnit != nullptr ? *optLiveUnit : getDetachedProbe(ownerPlayer, unitId);
        const QStringList actions = probe.getActionList();
        UnitActionFlags flags;
        flags.isStealthCapable = actions.contains(QLatin1String(CoreAI::ACTION_STEALTH));
        flags.resupply = classifyResupplyActions(actions);
        actionFlagsCache.emplace(key, flags);
        return flags;
    }

    bool LiveBoardFactCache::queryStealthCanHit(Player & atkOwner, const QString & atkUnitId,
                                                Player & defOwner, const QString & defUnitId)
    {
        const std::tuple<int, QString, int, QString> key{
            atkOwner.getPlayerID(), atkUnitId, defOwner.getPlayerID(), defUnitId};
        if (const auto it = stealthCanHitCache.find(key); it != stealthCanHitCache.end())
            return it->second;
        Unit & atkProbe = getDetachedProbe(atkOwner, atkUnitId);
        Unit & defProbe = getDetachedProbe(defOwner, defUnitId);
        const bool prevHidden = defProbe.getHidden();
        if (!prevHidden)
            defProbe.setHidden(true);
        const auto restoreHidden = qScopeGuard([&]() {
            if (!prevHidden)
                defProbe.setHidden(false);
        });
        const bool canHit = atkProbe.canAttackStealthedUnit(&defProbe);
        stealthCanHitCache.emplace(key, canHit);
        return canHit;
    }

    MilliFunds LiveBoardFactCache::queryPlayerUnitCost(Player & ownerPlayer, const QString & unitId, QPoint pos,
                                                       Unit & fallbackProbe, bool isUnpowered)
    {
        const std::tuple<int, QString, qint32, qint32, bool> key{
            ownerPlayer.getPlayerID(), unitId, pos.x(), pos.y(), isUnpowered};
        if (const auto it = playerCostCache.find(key); it != playerCostCache.end())
            return it->second;
        const qint32 costRaw = ownerPlayer.getCosts(unitId, pos);
        const MilliFunds mf = toMilliFunds(std::max<qint32>(0, costRaw > 0 ? costRaw : fallbackProbe.getUnitCosts()));
        playerCostCache.emplace(key, mf);
        return mf;
    }

    const TransportTerrainMasks * LiveBoardFactCache::queryTransportTerrainMasks(Unit & transProbe, const QString & unitId)
    {
        if (liveMapCells == 0)
            return nullptr;
        if (const auto it = transportTerrainCache.find(unitId); it != transportTerrainCache.end())
            return &it->second;
        ensureUniqueTerrains();
        if (uniqueTerrainSamples.empty())
            return nullptr;
        TransportTerrainMasks masks;
        masks.loadOkByTid.assign(uniqueTerrainSamples.size(), 1);
        masks.unloadOkByTid.assign(uniqueTerrainSamples.size(), 1);
        Interpreter * pInterp = Interpreter::getInstance();
        for (std::size_t ui = 0; ui < uniqueTerrainSamples.size(); ++ui)
        {
            Terrain * pT = uniqueTerrainSamples[ui];
            if (pT == nullptr)
            {
                masks.loadOkByTid[ui] = 0;
                masks.unloadOkByTid[ui] = 0;
                masks.anyLoadRestricted = true;
                masks.anyUnloadRestricted = true;
                continue;
            }
            if (pInterp == nullptr)
                continue;
            const QJSValue loadRet = pInterp->doFunction(
                QLatin1String(CoreAI::ACTION_LOAD), QStringLiteral("isLoadingTerrain"),
                QJSValueList({JsThis::getJsThis(&transProbe), JsThis::getJsThis(pT)}));
            if (loadRet.isBool() && !loadRet.toBool())
            {
                masks.loadOkByTid[ui] = 0;
                masks.anyLoadRestricted = true;
            }
            const QJSValue unloadRet = pInterp->doFunction(
                QLatin1String(CoreAI::ACTION_UNLOAD), QStringLiteral("isUnloadTerrain"),
                QJSValueList({JsThis::getJsThis(&transProbe), JsThis::getJsThis(pT), GameMap::getMapJsThis(&map)}));
            if (unloadRet.isBool() && !unloadRet.toBool())
            {
                masks.unloadOkByTid[ui] = 0;
                masks.anyUnloadRestricted = true;
            }
        }
        return &transportTerrainCache.emplace(unitId, std::move(masks)).first->second;
    }

    double LiveBoardFactCache::queryAttackOffenseScale(
        Player & atkOwner, Unit & attacker, QPoint atkPos,
        Player * pDefOwner, Unit * pDefender, QPoint defPos,
        bool isDefender, bool atkIsDetached, bool defIsDetached)
    {
        if (atkIsDetached && (pDefender == nullptr || defIsDetached))
        {
            const std::uint8_t atkZone = coZoneBitsAt(atkOwner, atkPos);
            const std::uint8_t defZone = (pDefOwner != nullptr && pDefender != nullptr)
                ? coZoneBitsAt(*pDefOwner, defPos) : 0;
            Terrain * pAtkT = map.onMap(atkPos.x(), atkPos.y()) ? map.getTerrain(atkPos.x(), atkPos.y()) : nullptr;
            const bool atkOnBldg = pAtkT != nullptr && pAtkT->getBuilding() != nullptr;
            const std::tuple<int, std::uint8_t, bool, QString, int, std::uint8_t, QString, bool> key{
                atkOwner.getPlayerID(), atkZone, atkOnBldg, attacker.getUnitID(),
                pDefOwner != nullptr ? pDefOwner->getPlayerID() : -1, defZone,
                pDefender != nullptr ? pDefender->getUnitID() : QString(), isDefender};
            if (const auto it = offenseScaleCache.find(key); it != offenseScaleCache.end())
                return it->second;
            const qint32 bonus = attacker.getBonusOffensive(
                nullptr, atkPos, pDefender, defPos, isDefender, GameEnums::LuckDamageMode_Average);
            const double scale = std::max(
                0.0, (UNIFIED_PROD_PERCENT_SCALE + static_cast<double>(bonus)) / UNIFIED_PROD_PERCENT_SCALE);
            offenseScaleCache.emplace(key, scale);
            return scale;
        }
        const qint32 bonus = attacker.getBonusOffensive(
            nullptr, atkPos, pDefender, defPos, isDefender, GameEnums::LuckDamageMode_Average);
        return std::max(0.0, (UNIFIED_PROD_PERCENT_SCALE + static_cast<double>(bonus)) / UNIFIED_PROD_PERCENT_SCALE);
    }

    double LiveBoardFactCache::effectiveUnitDefenseBonusNoTerrain(
        Unit & defender, QPoint defPos, double terrainDefPerStar, bool hpDefRed)
    {
        double bonus = static_cast<double>(defender.getBonusDefensive(
            nullptr, defPos, nullptr, defPos, false, GameEnums::LuckDamageMode_Average));
        if (defender.useTerrainDefense() && defender.getTerrain() != nullptr)
        {
            const double hpMalus = hpDefRed
                ? (static_cast<double>(defender.getHpRounded()) / UNIFIED_PROD_FULL_HP)
                : 1.0;
            const double terrPts = static_cast<double>(defender.getTerrainDefense(defPos.x(), defPos.y())) *
                terrainDefPerStar * hpMalus;
            bonus -= terrPts;
        }
        return bonus;
    }

    MilliFunds LiveBoardFactCache::computeRepairStepFromHp(
        Building & bldg, Unit & unit, TilePoint tile, qint32 hpRounded,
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
        const auto repairAmount = static_cast<std::int64_t>(baseRepairSteps) + unit.getRepairBonus(pt);
        const auto maxSteps = static_cast<qint32>(std::clamp<std::int64_t>(repairAmount, 0, missingSteps));
        if (maxSteps <= 0)
            return 0;
        Player * pOwner = unit.getOwner();
        const MilliFunds unitCost = pOwner != nullptr
            ? queryPlayerUnitCost(*pOwner, unit.getUnitID(), pt, unit)
            : toMilliFunds(std::max<qint32>(0, unit.getUnitCosts()));
        const qreal mod = unit.getRepairCostModifier();
        for (qint32 steps = maxSteps; steps >= 1; --steps)
        {
            const MilliFunds stepCost = static_cast<MilliFunds>(std::llround(
                (static_cast<double>(unitCost) * static_cast<double>(steps) / UNIFIED_PROD_FULL_HP) *
                static_cast<double>(mod)));
            if (stepCost <= availFunds)
            {
                healedStepsOut = steps;
                return std::max<MilliFunds>(0, stepCost);
            }
        }
        return 0;
    }

    MilliFunds LiveBoardFactCache::computeBuildingIncomeForOwner(Building & bldg, Player & newOwner)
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

    int LiveBoardFactCache::getCanonGridId(const MobilityCostGrid & grid)
    {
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
    }

    int LiveBoardFactCache::ensurePlayerUnitCanonGrid(Player & ownerPlayer, const QString & unitId)
    {
        const std::pair<int, QString> key{ownerPlayer.getPlayerID(), unitId};
        if (const auto it = playerUnitToCanon.find(key); it != playerUnitToCanon.end())
            return it->second;
        const int cid = getCanonGridId(mobilityFields.grid(map, ownerPlayer, unitId));
        playerUnitToCanon.emplace(key, cid);
        return cid;
    }

    int LiveBoardFactCache::ensureInputGrid(Player & ownerPlayer, const QString & unitId, ProductionModelInput & targetInp,
                                            std::vector<int> & canonToLocal, std::vector<int> & localToCanon)
    {
        const int cid = ensurePlayerUnitCanonGrid(ownerPlayer, unitId);
        if (cid < 0 || static_cast<std::size_t>(cid) >= canonGrids.size())
            return -1;
        if (static_cast<std::size_t>(cid) >= canonToLocal.size())
            canonToLocal.resize(static_cast<std::size_t>(cid) + 1, -1);
        int localId = canonToLocal[static_cast<std::size_t>(cid)];
        if (localId < 0)
        {
            localId = static_cast<int>(targetInp.grids.size());
            targetInp.grids.push_back(*canonGrids[static_cast<std::size_t>(cid)]);
            canonToLocal[static_cast<std::size_t>(cid)] = localId;
        }
        if (localId >= static_cast<int>(localToCanon.size()))
            localToCanon.resize(static_cast<std::size_t>(localId) + 1, -1);
        localToCanon[static_cast<std::size_t>(localId)] = cid;
        return localId;
    }

    const std::vector<std::int32_t> & LiveBoardFactCache::getLiveFwd(int canonId, TilePoint origin)
    {
        const LiveFwdKey key{canonId, origin.x, origin.y};
        if (const auto it = liveFwdCache.find(key); it != liveFwdCache.end())
            return it->second;
        auto & inserted = liveFwdCache.emplace(
            key, computeForwardDistances(*canonGrids[static_cast<std::size_t>(canonId)], origin)).first->second;
        liveFwdPtrToCanon.emplace(&inserted, canonId);
        return inserted;
    }

    const std::vector<std::int32_t> & LiveBoardFactCache::getLiveTurnStepped(int canonId, TilePoint origin, std::int32_t mp)
    {
        const LiveTurnSteppedKey key{canonId, origin.x, origin.y, mp};
        if (const auto it = liveTurnSteppedCache.find(key); it != liveTurnSteppedCache.end())
            return it->second;
        return liveTurnSteppedCache.emplace(
            key, buildTurnSteppedTurns(*canonGrids[static_cast<std::size_t>(canonId)], origin, mp)).first->second;
    }

    std::vector<UnifiedProductionModel::PrecomputedForwardGrid> LiveBoardFactCache::collectPrecomputedForward(
        std::span<const int> canonToLocal, bool moveEntries)
    {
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
        std::ranges::sort(out, [](const auto & a, const auto & b) {
            return std::tie(a.gridId, a.origin.y, a.origin.x) < std::tie(b.gridId, b.origin.y, b.origin.x);
        });
        return out;
    }

    std::int32_t LiveBoardFactCache::lookupGridCost(const std::vector<std::int32_t> & d, TilePoint t) const noexcept
    {
        if (t.x < 0 || t.y < 0 || t.x >= width || t.y >= height)
            return std::numeric_limits<std::int32_t>::max();
        const std::size_t idx = maskIdxOf(t);
        return idx < d.size() ? d[idx] : std::numeric_limits<std::int32_t>::max();
    }

    std::int32_t LiveBoardFactCache::liveMoveTurnsBetween(int canonId, TilePoint origin, std::int32_t mp, TilePoint target,
                                                          const std::vector<std::int32_t> * linearFwd)
    {
        if (mp <= 0 || canonId < 0 || static_cast<std::size_t>(canonId) >= canonGrids.size() ||
            target.x < 0 || target.y < 0 || target.x >= width || target.y >= height)
        {
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        }
        const std::size_t idx = maskIdxOf(target);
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
    }

    std::int32_t LiveBoardFactCache::minTurnsToStrikeTile(const std::vector<std::int32_t> * fwdPtr, TilePoint origin,
                                                          std::int32_t movePts, bool canMoveFire,
                                                          std::int32_t minR, std::int32_t maxR, TilePoint target)
    {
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
        const std::vector<std::int32_t> & srcGrid = useStepped ? getLiveTurnStepped(canonId, origin, movePts) : *fwdPtr;
        const std::int32_t unreachVal = useStepped
            ? UNIFIED_PROD_UNREACHABLE_TURNS : std::numeric_limits<std::int32_t>::max();
        std::int32_t bestVal = unreachVal;
        const auto lookupSrc = [&](TilePoint t) -> std::int32_t {
            if (t.x < 0 || t.y < 0 || t.x >= width || t.y >= height)
                return unreachVal;
            const std::size_t idx = maskIdxOf(t);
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
            const int x1 = std::min(width - 1, target.x + effMax);
            const int y0 = std::max(0, target.y - effMax);
            const int y1 = std::min(height - 1, target.y + effMax);
            for (int y = y0; y <= y1; ++y)
            {
                for (int x = x0; x <= x1; ++x)
                {
                    const int d = manhattanDistance({x, y}, target);
                    if (d >= effMin && d <= effMax)
                        bestVal = std::min(bestVal, lookupSrc({x, y}));
                }
            }
        }
        if (bestVal >= unreachVal)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const std::int32_t mt = useStepped
            ? std::max<std::int32_t>(1, bestVal)
            : std::max<std::int32_t>(1, (bestVal + movePts - 1) / movePts);
        return canMoveFire ? mt : (mt + 1);
    }

    int ensureTemplateForSide(LiveBoardFactCache & ctx, SideUnitRoster & roster,
                              const QString & unitId, TilePoint sampleTile)
    {
        if (const auto it = roster.templateById.find(unitId); it != roster.templateById.end())
            return it->second;
        const int idx = static_cast<int>(roster.input.templates.size());
        roster.templateById.emplace(unitId, idx);

        Unit & probe = ctx.getDetachedProbe(roster.viewer, unitId);
        ProductionUnitTemplate tmpl;
        tmpl.unitId = unitId;
        const QPoint pos(sampleTile.x, sampleTile.y);
        tmpl.cost = ctx.queryPlayerUnitCost(roster.viewer, unitId, pos, probe);
        tmpl.movementPoints = std::max<qint32>(0, probe.getMovementpoints(pos));
        tmpl.minRange = std::max<qint32>(1, probe.getMinRange(pos));
        tmpl.maxRange = std::max<qint32>(1, probe.getMaxRange(pos));
        tmpl.maxAmmo = std::max<qint32>(0, probe.getMaxAmmo1());
        tmpl.maxAmmo1 = probe.getWeapon1ID().isEmpty() ? -1 : std::max<qint32>(0, probe.getMaxAmmo1());
        tmpl.maxAmmo2 = probe.getWeapon2ID().isEmpty() ? -1 : std::max<qint32>(0, probe.getMaxAmmo2());
        tmpl.defenseBonusPct = ctx.effectiveUnitDefenseBonusNoTerrain(
            probe, pos, roster.input.terrainDefensePerStarPct, roster.input.hpDefenseReduction);
        tmpl.canMoveAndFire = probe.canMoveAndFire(pos);
        tmpl.canCounterOnRangeAttacks = ctx.queryCanCounterOnRangeAttacks(roster.viewer, probe);
        tmpl.canCapture = probe.canCapture();
        tmpl.captureRate = tmpl.canCapture ? std::max<qint32>(0, probe.getCaptureRate(pos)) : 0;
        tmpl.hasWeapons = probe.hasWeapons();
        tmpl.loadingPlace = probe.getLoadingPlace();
        tmpl.isTransporter = tmpl.loadingPlace > 0;
        const UnitActionFlags aFlags = ctx.queryActionFlags(roster.viewer, unitId, &probe);
        tmpl.isStealthCapable = aFlags.isStealthCapable;
        tmpl.canResupplyUnits = aFlags.resupply.any();
        tmpl.maxFuel = std::max<qint32>(0, probe.getMaxFuel());
        if (tmpl.maxFuel > 0)
        {
            tmpl.dailyFuelBurn = ctx.queryUnitDailyFuel(roster.viewer, unitId, false);
            tmpl.hiddenDailyFuelBurn = tmpl.isStealthCapable
                ? ctx.queryUnitDailyFuel(roster.viewer, unitId, true)
                : tmpl.dailyFuelBurn;
        }
        tmpl.preservesPassengerActivationAtDawn = tmpl.canCapture && probe.preservesPassengerActivationAtDawn();
        tmpl.unitType = probe.getUnitType();
        tmpl.bypassesGroundDefense = !probe.useTerrainDefense();
        tmpl.ignoresCollision = probe.getIgnoreUnitCollision();
        if (tmpl.movementPoints > 0 &&
            (tmpl.canCapture || tmpl.hasWeapons || tmpl.isTransporter || tmpl.canResupplyUnits))
        {
            tmpl.gridId = ctx.ensureInputGrid(
                roster.viewer, unitId, roster.input, roster.canonToLocal, roster.localToCanon);
        }
        roster.input.templates.push_back(std::move(tmpl));
        roster.templateProbes.push_back(&probe);
        return idx;
    }

    void batchUnpoweredFutureTemplateCosts(LiveBoardFactCache & ctx, SideUnitRoster & roster)
    {
        if (!ctx.playerHasActivePower(roster.viewer))
            return;
        ScopedUnpoweredCos unpowered(roster.viewer);
        for (std::size_t ti = 0; ti < roster.input.templates.size() && ti < roster.templateProbes.size(); ++ti)
        {
            auto & tmpl = roster.input.templates[ti];
            Unit * pProbe = roster.templateProbes[ti];
            if (pProbe == nullptr)
                continue;
            const TilePoint sTile = !roster.ownSiteTiles.empty() ? roster.ownSiteTiles.front() : TilePoint{0, 0};
            const QPoint pos(sTile.x, sTile.y);
            tmpl.futureCost = ctx.queryPlayerUnitCost(roster.viewer, tmpl.unitId, pos, *pProbe, true);
            tmpl.futureMovementPoints = std::max<qint32>(0, pProbe->getMovementpoints(pos));
        }
        for (auto & site : roster.input.sites)
        {
            if (site.owner != OwnerSign::Ours)
                continue;
            const QPoint sitePt(site.tile.x, site.tile.y);
            bool anyCustom = false;
            std::vector<MilliFunds> siteFutCosts;
            siteFutCosts.reserve(site.buildableTemplateIndices.size());
            for (const int ti : site.buildableTemplateIndices)
            {
                if (ti < 0 || static_cast<std::size_t>(ti) >= roster.input.templates.size() ||
                    static_cast<std::size_t>(ti) >= roster.templateProbes.size())
                {
                    siteFutCosts.push_back(0);
                    continue;
                }
                const auto & tmplRef = roster.input.templates[static_cast<std::size_t>(ti)];
                Unit * pProbe = roster.templateProbes[static_cast<std::size_t>(ti)];
                const MilliFunds futCost = ctx.queryPlayerUnitCost(
                    roster.viewer, tmplRef.unitId, sitePt, *pProbe, true);
                siteFutCosts.push_back(futCost);
                const MilliFunds tmplFut = tmplRef.futureCost > 0 ? tmplRef.futureCost : tmplRef.cost;
                if (futCost != tmplFut)
                    anyCustom = true;
            }
            if (anyCustom)
                site.buildableTemplateFutureCosts = std::move(siteFutCosts);
        }
    }

    void populateTransportAndSpatialTemplates(
        LiveBoardFactCache & ctx, Player & ownerPlayer,
        std::vector<ProductionUnitTemplate> & templates,
        std::span<Unit * const> probes,
        const std::map<QString, int> & tmplById)
    {
        struct DawnFuelBuilding
        {
            TilePoint tile;
            Building * building;
            double tankShare;
        };
        std::vector<DawnFuelBuilding> dawnFuelBuildings;
        bool collectedFuelBuildings = false;
        std::vector<QStringList> passengersByHull(templates.size());
        std::vector<std::uint8_t> eligibleCapper(templates.size(), 0);
        for (std::size_t ti = 0; ti < templates.size() && ti < probes.size(); ++ti)
        {
            if (!templates[ti].isTransporter || templates[ti].loadingPlace <= 0 || probes[ti] == nullptr)
                continue;
            passengersByHull[ti] = probes[ti]->getTransportUnits();
            for (const auto & id : passengersByHull[ti])
            {
                if (const auto entry = tmplById.find(id); entry != tmplById.end() && templates[entry->second].canCapture)
                    eligibleCapper[entry->second] = 1;
            }
        }
        for (std::size_t ti = 0; ti < templates.size() && ti < probes.size(); ++ti)
        {
            auto & tmpl = templates[ti];
            if (probes[ti] == nullptr || (!eligibleCapper[ti] && (!tmpl.isTransporter || tmpl.loadingPlace <= 0)))
                continue;
            Unit & trans = *probes[ti];
            if (tmpl.maxFuel > 0)
            {
                tmpl.moveFuelByPathCost.resize(static_cast<std::size_t>(tmpl.movementPoints) + 1);
                for (std::int32_t mp = 0; mp <= tmpl.movementPoints; ++mp)
                {
                    const auto cost = static_cast<std::int64_t>(mp) + trans.getMovementFuelCostModifier(mp);
                    tmpl.moveFuelByPathCost[mp] = static_cast<std::int32_t>(
                        std::clamp<std::int64_t>(cost, 0, std::numeric_limits<std::int32_t>::max()));
                }
                if (!collectedFuelBuildings)
                {
                    for (const auto tile : ctx.allBuildingTiles)
                    {
                        auto * building = ctx.map.getTerrain(tile.x, tile.y)->getBuilding();
                        if (building == nullptr || (building->getOwner() != nullptr && building->getOwner()->getIsDefeated()))
                            continue;
                        if (const auto share = building->quoteOwnDawnFuelShare(); share && *share > 0.0)
                            dawnFuelBuildings.push_back({tile, building, *share});
                    }
                    collectedFuelBuildings = true;
                }
                for (const auto & [tile, building, tankShare] : dawnFuelBuildings)
                {
                    auto * owner = building->getOwner();
                    const bool ownsService = owner == &ownerPlayer;
                    if ((owner != nullptr && !ownsService && !ownerPlayer.isEnemy(owner)) ||
                        !building->canRepair(&trans, !ownsService) ||
                        !trans.canBeRepaired(QPoint(tile.x, tile.y)))
                        continue;
                    if (tmpl.dawnFuelServiceByCell.empty())
                        tmpl.dawnFuelServiceByCell.resize(ctx.liveMapCells);
                    tmpl.dawnFuelServiceByCell[ctx.maskIdxOf(tile)] = {
                        ownsService ? OwnerSign::Ours : (owner == nullptr ? OwnerSign::Neutral : OwnerSign::Enemy), tankShare};
                }
            }
            if (tmpl.canCapture)
                tmpl.loadedDawnFuelBurn = trans.quoteLoadedDawnFuelBurn();
            if (!tmpl.isTransporter || tmpl.loadingPlace <= 0)
                continue;
            tmpl.refreshesTransportPassengersAtDawn = trans.refreshesTransportPassengersAtDawn();
            tmpl.refillsTransportPassengersAtDawn = trans.refillsTransportPassengersAtDawn();
            tmpl.hasExplicitTransportList = true;
            for (const auto & cid : passengersByHull[ti])
            {
                if (const auto it = tmplById.find(cid); it != tmplById.end())
                    tmpl.transportableTemplateIndices.push_back(it->second);
            }
            const TransportTerrainMasks * masks = ctx.queryTransportTerrainMasks(trans, tmpl.unitId);
            if (masks == nullptr || ctx.liveMapCells == 0)
                continue;
            if (masks->anyLoadRestricted)
            {
                tmpl.canLoadAtCell.resize(ctx.liveMapCells, 1);
                for (std::size_t cIdx = 0; cIdx < ctx.liveMapCells; ++cIdx)
                    tmpl.canLoadAtCell[cIdx] = masks->loadOkByTid[ctx.cellTerrainIdx[cIdx]];
            }
            if (masks->anyUnloadRestricted)
            {
                tmpl.canUnloadAtCell.resize(ctx.liveMapCells, 1);
                for (std::size_t cIdx = 0; cIdx < ctx.liveMapCells; ++cIdx)
                    tmpl.canUnloadAtCell[cIdx] = masks->unloadOkByTid[ctx.cellTerrainIdx[cIdx]];
            }
        }

        if (ctx.liveMapCells == 0)
            return;
        ctx.ensureUniqueTerrains();
        const std::size_t tCount = ctx.uniqueTerrainSamples.size();
        if (tCount == 0)
            return;
        std::vector<TilePoint> sampleByClass(tCount * MAX_CO_ZONE_STATES, INVALID_TILE);
        for (qint32 y = 0; y < ctx.height; ++y)
        {
            for (qint32 x = 0; x < ctx.width; ++x)
            {
                const std::size_t cIdx = ctx.maskIdxOf({x, y});
                const std::size_t clsIdx =
                    ctx.cellTerrainIdx[cIdx] * MAX_CO_ZONE_STATES + coZoneBitsAt(ownerPlayer, QPoint(x, y));
                if (sampleByClass[clsIdx] == INVALID_TILE)
                    sampleByClass[clsIdx] = {x, y};
            }
        }
        std::vector<std::int16_t> rangeMinByClass(tCount * MAX_CO_ZONE_STATES, 1);
        std::vector<std::int16_t> rangeMaxByClass(tCount * MAX_CO_ZONE_STATES, 1);
        for (std::size_t ti = 0; ti < templates.size() && ti < probes.size(); ++ti)
        {
            auto & tmpl = templates[ti];
            Unit * pProbe = probes[ti];
            if (!tmpl.hasWeapons || pProbe == nullptr)
                continue;
            bool varies = false;
            std::int32_t maxR = tmpl.maxRange;
            for (std::size_t cls = 0; cls < sampleByClass.size(); ++cls)
            {
                const TilePoint sPt = sampleByClass[cls];
                if (sPt == INVALID_TILE)
                    continue;
                const QPoint qPt(sPt.x, sPt.y);
                const std::int32_t rMin = std::max<qint32>(1, pProbe->getMinRange(qPt));
                const std::int32_t rMax = std::max(rMin, static_cast<std::int32_t>(pProbe->getMaxRange(qPt)));
                rangeMinByClass[cls] = static_cast<std::int16_t>(rMin);
                rangeMaxByClass[cls] = static_cast<std::int16_t>(rMax);
                if (rMin != tmpl.minRange || rMax != tmpl.maxRange)
                {
                    varies = true;
                    maxR = std::max(maxR, rMax);
                }
            }
            if (!varies)
                continue;
            tmpl.tileMinRange.resize(ctx.liveMapCells);
            tmpl.tileMaxRange.resize(ctx.liveMapCells);
            tmpl.maxPossibleRange = maxR;
            for (qint32 y = 0; y < ctx.height; ++y)
            {
                for (qint32 x = 0; x < ctx.width; ++x)
                {
                    const std::size_t cIdx = ctx.maskIdxOf({x, y});
                    const std::size_t clsIdx =
                        ctx.cellTerrainIdx[cIdx] * MAX_CO_ZONE_STATES + coZoneBitsAt(ownerPlayer, QPoint(x, y));
                    tmpl.tileMinRange[cIdx] = rangeMinByClass[clsIdx];
                    tmpl.tileMaxRange[cIdx] = rangeMaxByClass[clsIdx];
                }
            }
        }
    }

    void populateFuelEndangeredUnits(
        LiveBoardFactCache & ctx, Player & ownerPlayer,
        std::span<Unit * const> ownerUnits,
        std::int32_t horizon,
        std::vector<ProductionFuelEndangeredUnit> & outUnits)
    {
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
            TilePoint curTile{INVALID_TILE};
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
            const TilePoint uTile{pU->Unit::getX(), pU->Unit::getY()};
            const UnitActionFlags flags = ctx.queryActionFlags(ownerPlayer, uId, pU);
            if (flags.resupply.any())
            {
                const qint32 ammo2 = pU->getAmmo2();
                if (flags.resupply.areaRation || flags.resupply.singleRepair || ammo2 > 0)
                {
                    liveResuppliers.push_back({
                        pU, uTile, flags.resupply, std::max<qint32>(0, ammo2), pU->getHasMoved() ? 1 : 0, {}});
                }
            }
            if (pU->getLoadingPlace() > 0)
            {
                const qint32 freeSlots = std::max<qint32>(0, pU->getLoadingPlace() - pU->getLoadedUnitCount());
                if (freeSlots > 0)
                    liveCarriers.push_back({pU, freeSlots});
            }
            if (pU->getMaxFuel() <= 0 || !ctx.map.onMap(uTile.x, uTile.y))
                continue;
            const auto baseDaily = pU->quoteDawnFuelUpkeep(QPoint(uTile.x, uTile.y), pU->getHidden());
            if (!baseDaily || *baseDaily <= 0)
                continue;
            const qint32 curFuel = std::max<qint32>(0, pU->getFuel());
            const auto crashDay = static_cast<std::int64_t>(curFuel) / *baseDaily + 1;
            if (crashDay > horizon)
                continue;
            const MilliFunds uCost = ctx.queryPlayerUnitCost(ownerPlayer, uId, QPoint(uTile.x, uTile.y), *pU);
            const MilliFunds liveCap = static_cast<MilliFunds>(std::llround(
                static_cast<double>(uCost) * (std::max(0.0, static_cast<double>(pU->getHp())) / UNIFIED_PROD_FULL_HP)));
            cands.push_back({pU, uTile, uId, curFuel, *baseDaily, static_cast<std::int32_t>(crashDay), liveCap});
        }
        if (cands.empty())
            return;
        std::ranges::stable_sort(cands, [](const FuelCand & a, const FuelCand & b) {
            return std::tuple{a.liveCap, -a.crashDay, -a.tile.y, -a.tile.x} >
                   std::tuple{b.liveCap, -b.crashDay, -b.tile.y, -b.tile.x};
        });
        std::vector<std::pair<TilePoint, Building *>> ownBuildings;
        for (std::size_t bi = 0; bi < ctx.allBuildings.size(); ++bi)
        {
            Building * pB = ctx.allBuildings[bi];
            if (pB != nullptr && pB->getOwner() == &ownerPlayer)
                ownBuildings.emplace_back(ctx.allBuildingTiles[bi], pB);
        }
        for (const auto & c : cands)
        {
            const int uCanon = ctx.ensurePlayerUnitCanonGrid(ownerPlayer, c.unitId);
            const auto & uFwd = ctx.getLiveFwd(uCanon, c.tile);
            const qint32 mp = std::max<qint32>(1, c.unit->getMovementpoints(QPoint(c.tile.x, c.tile.y)));
            bool rescued = false;
            for (const auto & [bTile, pB] : ownBuildings)
            {
                const std::int32_t dist = ctx.lookupGridCost(uFwd, bTile);
                if (dist == 0)
                {
                    rescued = true;
                    break;
                }
                if (dist == std::numeric_limits<std::int32_t>::max())
                    continue;
                const std::int32_t moveTurns = ctx.liveMoveTurnsBetween(uCanon, c.tile, mp, bTile, &uFwd);
                if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    continue;
                if (!pB->canRepair(c.unit, true) || !c.unit->canBeRepaired(QPoint(bTile.x, bTile.y)))
                    continue;
                const auto moveFuel = std::max<std::int64_t>(0, static_cast<std::int64_t>(dist) + c.unit->getMovementFuelCostModifier(dist));
                const std::int32_t upkeepTurns = c.unit->getHasMoved()
                    ? moveTurns : std::max<std::int32_t>(0, moveTurns - 1);
                if (c.fuel >= moveFuel + static_cast<std::int64_t>(upkeepTurns) * c.baseDaily)
                {
                    rescued = true;
                    break;
                }
            }
            if (rescued)
                continue;
            for (auto & carSlot : liveCarriers)
            {
                Unit * pCar = carSlot.unit;
                if (pCar == c.unit || carSlot.remFreeSlots <= 0)
                    continue;
                if (!pCar->getTransportUnits().contains(c.unitId))
                    continue;
                const TilePoint carTile{pCar->Unit::getX(), pCar->Unit::getY()};
                const std::int32_t dist = ctx.lookupGridCost(uFwd, carTile);
                if (dist == std::numeric_limits<std::int32_t>::max())
                    continue;
                const std::int32_t moveTurns = ctx.liveMoveTurnsBetween(uCanon, c.tile, mp, carTile, &uFwd);
                if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    continue;
                const auto moveFuel = std::max<std::int64_t>(0, static_cast<std::int64_t>(dist) + c.unit->getMovementFuelCostModifier(dist));
                const std::int32_t upkeepTurns = c.unit->getHasMoved()
                    ? moveTurns : std::max<std::int32_t>(0, moveTurns - 1);
                if (c.fuel >= moveFuel + static_cast<std::int64_t>(upkeepTurns) * c.baseDaily)
                {
                    --carSlot.remFreeSlots;
                    rescued = true;
                    break;
                }
            }
            if (rescued)
                continue;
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
                        rescued = true;
                        break;
                    }
                }
                const bool needsAmmo2 = !supSlot.cap.areaRation && !supSlot.cap.singleRepair && supSlot.cap.ammo2Supply;
                if (needsAmmo2 && supSlot.remAmmo2 <= 0)
                    continue;
                const TilePoint supTile = supSlot.curTile;
                if (!ctx.map.onMap(supTile.x, supTile.y))
                    continue;
                const qint32 supMp = pSup->getMovementpoints(QPoint(supTile.x, supTile.y));
                if (supMp <= 0)
                    continue;
                const int supCanon = ctx.ensurePlayerUnitCanonGrid(ownerPlayer, pSup->getUnitID());
                const auto & supFwd = ctx.getLiveFwd(supCanon, supTile);
                std::int32_t supMoveTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                TilePoint bestAdj = INVALID_TILE;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector step = entryStep(dir);
                    const TilePoint adj{c.tile.x + step.dx, c.tile.y + step.dy};
                    const std::int32_t t = ctx.liveMoveTurnsBetween(supCanon, supTile, supMp, adj, &supFwd);
                    if (t < supMoveTurns)
                    {
                        supMoveTurns = t;
                        bestAdj = adj;
                    }
                }
                if (supMoveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    continue;
                const std::int32_t supArriveDay = supSlot.nextFreeDay + supMoveTurns;
                if (supArriveDay < c.crashDay && bestAdj != INVALID_TILE)
                {
                    supSlot.curTile = bestAdj;
                    supSlot.nextFreeDay = supArriveDay + 1;
                    if (needsAmmo2)
                        --supSlot.remAmmo2;
                    if (supSlot.cap.areaRation)
                        supSlot.rationStops.emplace_back(bestAdj, supArriveDay);
                    rescued = true;
                    break;
                }
            }
            if (!rescued && c.liveCap > 0)
            {
                outUnits.push_back(ProductionFuelEndangeredUnit{
                    .tile = c.tile,
                    .liveCapital = c.liveCap,
                    .crashDay = c.crashDay,
                });
            }
        }
    }

    void projectVisibleTransportCargo(
        LiveBoardFactCache & ctx, Unit * pTrans, TilePoint transTile, std::int32_t transMovePoints,
        Player & viewer, const std::vector<TilePoint> & viewerTargets,
        ProductionModelInput & dstInput, std::vector<Unit *> & dstUnits,
        std::vector<int> & canonToLocal, std::vector<int> & localToCanon)
    {
        if (pTrans == nullptr || pTrans->getOwner() == nullptr || pTrans->getLoadingPlace() <= 0 ||
            pTrans->getLoadedUnitCount() <= 0 || pTrans->getTransportHidden(&viewer) || ctx.liveMapCells == 0)
        {
            return;
        }
        const TransportTerrainMasks * trMasks = ctx.queryTransportTerrainMasks(*pTrans, pTrans->getUnitID());
        if (trMasks == nullptr)
            return;
        const int trCanon = ctx.ensurePlayerUnitCanonGrid(*pTrans->getOwner(), pTrans->getUnitID());
        const auto & trFwd = ctx.getLiveFwd(trCanon, transTile);
        if (trFwd.size() < ctx.liveMapCells)
            return;
        const std::int32_t stepCost = std::max<std::int32_t>(1, transMovePoints);
        const std::int32_t maxSailTurns = std::max<std::int32_t>(1, dstInput.horizonTurns - 1);
        const bool trStepped = ctx.canonGrids[static_cast<std::size_t>(trCanon)]->maxEdgeCost() > 1;
        const std::vector<std::int32_t> & trTs = trStepped
            ? ctx.getLiveTurnStepped(trCanon, transTile, stepCost) : trFwd;

        std::vector<std::pair<TilePoint, std::int32_t>> unloadStops;
        for (qint32 y = 0; y < ctx.height; ++y)
        {
            for (qint32 x = 0; x < ctx.width; ++x)
            {
                const std::size_t cIdx = ctx.maskIdxOf({x, y});
                if (trMasks->anyUnloadRestricted && trMasks->unloadOkByTid[ctx.cellTerrainIdx[cIdx]] == 0)
                    continue;
                if (trFwd[cIdx] >= std::numeric_limits<std::int32_t>::max())
                    continue;
                const std::int32_t linTurns = trFwd[cIdx] == 0 ? 0 : (trFwd[cIdx] + stepCost - 1) / stepCost;
                const std::int32_t rawTurns = trStepped ? trTs[cIdx] : linTurns;
                if (rawTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    continue;
                const std::int32_t sailTurns = std::max<std::int32_t>(1, rawTurns);
                if (sailTurns <= maxSailTurns)
                    unloadStops.emplace_back(TilePoint{x, y}, sailTurns);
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
            const int cCanon = ctx.ensurePlayerUnitCanonGrid(cOwner, cId);
            const MobilityCostGrid & cGrid = *ctx.canonGrids[static_cast<std::size_t>(cCanon)];
            const std::int32_t cargoMp = std::max<std::int32_t>(
                1, pCargo->getMovementpoints(QPoint(transTile.x, transTile.y)));
            std::vector<std::int32_t> revToTargets;
            if (!viewerTargets.empty())
                revToTargets = buildReverseTurnSteppedTurns(cGrid, viewerTargets, 0, 0, cargoMp);
            TilePoint bestTile = INVALID_TILE;
            std::int32_t bestTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
            std::int32_t bestTargetTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
            for (const auto & [stopTile, turns] : unloadStops)
            {
                if (!gridEnterable(cGrid, stopTile))
                    continue;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector st = entryStep(dir);
                    const int ux = stopTile.x + st.dx;
                    const int uy = stopTile.y + st.dy;
                    if (!cGrid.onGrid(ux, uy) || !ctx.map.onMap(ux, uy))
                        continue;
                    if (cGrid.cost(ux, uy, dir) == IMPASSABLE_COST)
                        continue;
                    if (Unit * pOcc = ctx.map.getTerrain(ux, uy)->getUnit(); pOcc != nullptr && pOcc != pTrans)
                        continue;
                    const TilePoint cand{ux, uy};
                    if (std::ranges::find(usedShoreTiles, cand) != usedShoreTiles.end())
                        continue;
                    std::int32_t targetTurns = 0;
                    if (!revToTargets.empty())
                    {
                        const std::size_t candIdx = ctx.maskIdxOf(cand);
                        targetTurns = candIdx < revToTargets.size()
                            ? revToTargets[candIdx] : UNIFIED_PROD_UNREACHABLE_TURNS;
                    }
                    const auto candKey = std::tuple{turns, targetTurns, uy, ux};
                    const auto bestKey = std::tuple{bestTurns, bestTargetTurns, bestTile.y, bestTile.x};
                    if (bestTile == INVALID_TILE || candKey < bestKey)
                    {
                        bestTile = cand;
                        bestTurns = turns;
                        bestTargetTurns = targetTurns;
                    }
                }
            }
            if (bestTile == INVALID_TILE)
                continue;
            usedShoreTiles.push_back(bestTile);
            const QPoint uPt(bestTile.x, bestTile.y);
            ProductionEnemyUnit ceu;
            ceu.knowledgeUnitIndex = NO_UNIT;
            for (std::size_t ti = 0; ti < dstInput.templates.size(); ++ti)
            {
                if (dstInput.templates[ti].unitId == cId)
                {
                    ceu.templateIndex = static_cast<int>(ti);
                    break;
                }
            }
            ceu.tile = bestTile;
            ceu.replacementCost = ctx.queryPlayerUnitCost(cOwner, cId, uPt, *pCargo);
            ceu.hp = isUnitHpHiddenFor(*pCargo, viewer)
                ? UNIFIED_PROD_FULL_HP
                : std::max(0.0, static_cast<double>(pCargo->getHp()));
            ceu.movementPoints = std::max<qint32>(0, pCargo->getMovementpoints(uPt));
            ceu.minRange = std::max<qint32>(1, pCargo->getMinRange(uPt));
            ceu.maxRange = std::max<qint32>(1, pCargo->getMaxRange(uPt));
            ceu.canMoveAndFire = pCargo->canMoveAndFire(uPt);
            ceu.canCounterOnRangeAttacks = ctx.queryCanCounterOnRangeAttacks(cOwner, *pCargo);
            ceu.canCapture = pCargo->canCapture();
            ceu.captureRate = ceu.canCapture ? std::max<std::int32_t>(0, pCargo->getCaptureRate(uPt)) : 0;
            ceu.unitType = pCargo->getUnitType();
            ceu.spawnDelayTurns = bestTurns;
            ceu.bypassesGroundScreen = !pCargo->useTerrainDefense();
            ceu.ignoresCollision = pCargo->getIgnoreUnitCollision();
            ceu.isStealthCapable = ctx.queryActionFlags(cOwner, cId, pCargo).isStealthCapable;
            ceu.isProjected = false;
            ceu.repairsOnTile = false;
            ceu.defenseBonusPct = ctx.effectiveUnitDefenseBonusNoTerrain(
                *pCargo, uPt, dstInput.terrainDefensePerStarPct, dstInput.hpDefenseReduction);
            if (Terrain * pCt = ctx.map.getTerrain(bestTile.x, bestTile.y))
                ceu.defenseStars = ceu.bypassesGroundScreen ? 0 : std::max<qint32>(0, pCt->getDefense(pCargo));
            if (ceu.movementPoints > 0)
                ceu.gridId = ctx.ensureInputGrid(cOwner, cId, dstInput, canonToLocal, localToCanon);
            if (!ceu.ignoresCollision)
                ceu.directAttackSlots = gridAdjacentOpenSlots(cGrid, bestTile);
            if (pCargo->hasWeapons())
            {
                const MilliFunds liveCap = static_cast<MilliFunds>(std::llround(
                    static_cast<double>(ceu.replacementCost) * (ceu.hp / UNIFIED_PROD_FULL_HP)));
                dstInput.totalEnemyCombatCapital += liveCap;
                if (!pCargo->useTerrainDefense())
                    dstInput.enemyAirCapital += liveCap;
                if (ceu.isStealthCapable)
                    dstInput.enemySubCapital += liveCap;
                if (ceu.canMoveAndFire && !ceu.canCapture && pCargo->useTerrainDefense())
                {
                    if ((ceu.unitType & GameEnums::UnitType_Naval) != 0)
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
            }
            dstInput.enemies.push_back(ceu);
            dstUnits.push_back(pCargo);
        }
    }

    void collectSitesForSide(LiveBoardFactCache & ctx, SideUnitRoster & roster,
                             const ProductionModelInput * optMirrorOwnInput)
    {
        const QStringList & viewerAllowed = ctx.ownerBuildList(roster.viewer);
        const int viewerId = roster.viewer.getPlayerID();
        for (const auto & prop : ctx.properties)
        {
            pumpUiEventsIfDue();
            if (!prop.canProduce || !ctx.map.onMap(prop.x, prop.y))
                continue;
            Player * pPropOwner = (prop.ownerId >= 0 && prop.ownerId < ctx.map.getPlayerCount())
                ? ctx.map.getPlayer(prop.ownerId) : nullptr;
            const bool isOwn = prop.ownerId == viewerId;
            const bool isHostile = !isOwn && pPropOwner != nullptr && roster.viewer.isEnemy(pPropOwner);
            if (!isOwn && !isHostile && pPropOwner != nullptr)
                continue;
            Building * pBuilding = ctx.map.getTerrain(prop.x, prop.y)->getBuilding();
            if (pBuilding == nullptr)
                continue;

            UnifiedProductionSite site;
            site.tile = {prop.x, prop.y};
            if (isOwn)
                site.owner = OwnerSign::Ours;
            else if (isHostile)
                site.owner = OwnerSign::Enemy;
            else
                site.owner = OwnerSign::Neutral;
            site.buildingId = prop.buildingId;
            site.defenseStars = std::max<qint32>(0, ctx.map.getTerrain(prop.x, prop.y)->getBaseDefense());
            if (isHostile && pPropOwner != nullptr)
            {
                if (optMirrorOwnInput != nullptr && prop.ownerId == ctx.mainPlayer.getPlayerID())
                {
                    site.ownerAvailableFunds = optMirrorOwnInput->currentFunds;
                    site.ownerLiquidFunds = optMirrorOwnInput->currentFunds + optMirrorOwnInput->nextTurnIncome;
                    site.ownerIncome = optMirrorOwnInput->nextTurnIncome;
                    site.ownerNetPerTurnIncome = optMirrorOwnInput->nextTurnIncome;
                }
                else
                {
                    const MilliFunds eFunds = ctx.ownerFunds(*pPropOwner);
                    const MilliFunds eInc = ctx.ownerIncome(*pPropOwner);
                    site.ownerAvailableFunds = eFunds + eInc;
                    site.ownerLiquidFunds = eFunds + eInc;
                    site.ownerIncome = eInc;
                    site.ownerNetPerTurnIncome = eInc;
                }
            }
            const QStringList & ownerAllowed = isHostile && pPropOwner != nullptr
                ? ctx.ownerBuildList(*pPropOwner) : viewerAllowed;
            const QStringList constructionList = pBuilding->getConstructionList();
            Terrain * pSiteTerrain = ctx.map.getTerrain(prop.x, prop.y);
            const QPoint sitePt(prop.x, prop.y);
            bool anyCustomSiteCost = false;
            bool anyCustomSiteDef = false;
            std::vector<MilliFunds> siteCosts;
            std::vector<std::int32_t> siteDefs;
            for (const QString & unitId : constructionList)
            {
                if (!isAllowedForPlayer(unitId, ownerAllowed))
                    continue;
                const int ti = ensureTemplateForSide(ctx, roster, unitId, site.tile);
                site.buildableTemplateIndices.push_back(ti);
                if (isOwn)
                {
                    const auto & tmplRef = roster.input.templates[static_cast<std::size_t>(ti)];
                    Unit & probeRef = *roster.templateProbes[static_cast<std::size_t>(ti)];
                    const MilliFunds sCost = ctx.queryPlayerUnitCost(roster.viewer, unitId, sitePt, probeRef);
                    siteCosts.push_back(sCost);
                    if (sCost != tmplRef.cost)
                        anyCustomSiteCost = true;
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
            if (anyCustomSiteDef)
                site.buildableTemplateDefenseStars = std::move(siteDefs);
            roster.siteEnemyOwnerId.push_back(isHostile ? prop.ownerId : NO_OWNER);
            if (isOwn)
            {
                roster.ownSiteTiles.push_back(site.tile);
                Unit * pOcc = pSiteTerrain != nullptr ? pSiteTerrain->getUnit() : nullptr;
                if (pOcc != nullptr && pOcc->isStealthed(&roster.viewer))
                    pOcc = nullptr;
                const MobilityCostGrid * occGrid = nullptr;
                if (pOcc != nullptr && pOcc->getOwner() == &roster.viewer)
                {
                    const int occCanon = ctx.ensurePlayerUnitCanonGrid(roster.viewer, pOcc->getUnitID());
                    occGrid = (occCanon >= 0 && static_cast<std::size_t>(occCanon) < ctx.canonGrids.size())
                        ? ctx.canonGrids[static_cast<std::size_t>(occCanon)] : nullptr;
                }
                if (canVacateSiteWave0(ctx, nullptr, occGrid, site.tile, pOcc, roster.viewer))
                    roster.openWave0Tiles.push_back(site.tile);
            }
            roster.input.sites.push_back(std::move(site));
        }
        for (const auto & prop : ctx.properties)
        {
            if (prop.ownerId == viewerId && (prop.objective == ObjectiveKind::Headquarters || prop.canProduce))
                roster.homeTargets.push_back({prop.x, prop.y});
        }
        batchUnpoweredFutureTemplateCosts(ctx, roster);
    }

    static ProductionEnemyUnit makeHostileUnitFromLive(
        LiveBoardFactCache & ctx, SideUnitRoster & roster,
        int ki, Unit & unit, TilePoint tile, const KnownUnit * optKnown)
    {
        Player & uOwner = unit.getOwner() != nullptr ? *unit.getOwner() : ctx.mainPlayer;
        const QString uId = unit.getUnitID();
        const QPoint uPt(tile.x, tile.y);
        ProductionEnemyUnit eu;
        eu.knowledgeUnitIndex = ki;
        eu.templateIndex = roster.templateById.contains(uId) ? roster.templateById[uId] : -1;
        eu.tile = tile;
        if (ki >= 0 && static_cast<std::size_t>(ki) < ctx.liveUnitCostByKi.size() &&
            ctx.liveUnitCostByKi[static_cast<std::size_t>(ki)] >= 0)
        {
            eu.replacementCost = ctx.liveUnitCostByKi[static_cast<std::size_t>(ki)];
        }
        else
        {
            eu.replacementCost = ctx.queryPlayerUnitCost(uOwner, uId, uPt, unit);
            if (ki >= 0 && static_cast<std::size_t>(ki) < ctx.liveUnitCostByKi.size())
                ctx.liveUnitCostByKi[static_cast<std::size_t>(ki)] = eu.replacementCost;
        }
        eu.hp = isUnitHpHiddenFor(unit, roster.viewer)
            ? UNIFIED_PROD_FULL_HP : std::max(0.0, static_cast<double>(unit.getHp()));
        eu.movementPoints = optKnown != nullptr ? optKnown->movementPoints : std::max<qint32>(0, unit.getMovementpoints(uPt));
        eu.minRange = std::max<qint32>(1, optKnown != nullptr ? optKnown->minRange : unit.getMinRange(uPt));
        eu.maxRange = std::max<qint32>(1, optKnown != nullptr ? optKnown->maxRange : unit.getMaxRange(uPt));
        eu.canMoveAndFire = optKnown != nullptr ? optKnown->canMoveAndFire : unit.canMoveAndFire(uPt);
        eu.canCounterOnRangeAttacks = ctx.queryCanCounterOnRangeAttacks(uOwner, unit);
        eu.canCapture = optKnown != nullptr ? optKnown->canCapture : unit.canCapture();
        if (eu.canCapture)
        {
            const std::int32_t rawCapRate = optKnown != nullptr ? optKnown->captureRate : unit.getCaptureRate(uPt);
            eu.captureRate = std::max<std::int32_t>(0, rawCapRate);
        }
        else
        {
            eu.captureRate = 0;
        }
        eu.unitType = unit.getUnitType();
        eu.bypassesGroundScreen = !unit.useTerrainDefense();
        eu.ignoresCollision = unit.getIgnoreUnitCollision();
        eu.isStealthCapable = ctx.queryActionFlags(uOwner, uId, &unit).isStealthCapable;
        if (ki >= 0 && static_cast<std::size_t>(ki) < ctx.liveUnitDefNoTerrainByKi.size() &&
            !std::isnan(ctx.liveUnitDefNoTerrainByKi[static_cast<std::size_t>(ki)]))
        {
            eu.defenseBonusPct = ctx.liveUnitDefNoTerrainByKi[static_cast<std::size_t>(ki)];
        }
        else
        {
            eu.defenseBonusPct = ctx.effectiveUnitDefenseBonusNoTerrain(
                unit, uPt, roster.input.terrainDefensePerStarPct, roster.input.hpDefenseReduction);
            if (ki >= 0 && static_cast<std::size_t>(ki) < ctx.liveUnitDefNoTerrainByKi.size())
                ctx.liveUnitDefNoTerrainByKi[static_cast<std::size_t>(ki)] = eu.defenseBonusPct;
        }
        if (Terrain * pT = ctx.map.getTerrain(tile.x, tile.y))
        {
            eu.defenseStars = !unit.useTerrainDefense() ? 0 : std::max<qint32>(0, pT->getDefense(&unit));
            Building * pBldg = pT->getBuilding();
            qint32 effRepair = 0;
            if (pBldg != nullptr && pBldg->getOwner() == &uOwner && pBldg->canRepair(&unit) && unit.canBeRepaired(uPt))
            {
                const qint32 baseRep = ctx.queryBuildingRepairBaseSteps(*pBldg);
                if (baseRep > 0)
                    effRepair = static_cast<qint32>(std::clamp<std::int64_t>(
                        static_cast<std::int64_t>(baseRep) + unit.getRepairBonus(uPt), 0, UNIT_HP_STEPS));
            }
            eu.repairStepsOnTile = static_cast<double>(effRepair);
            eu.repairsOnTile = (effRepair > 0);
        }
        if (eu.movementPoints > 0)
        {
            eu.gridId = ctx.ensureInputGrid(
                uOwner, uId, roster.input, roster.canonToLocal, roster.localToCanon);
        }
        if (!eu.ignoresCollision)
        {
            const MobilityCostGrid & eGrid = (eu.gridId >= 0 && eu.gridId < static_cast<int>(roster.input.grids.size()))
                ? roster.input.grids[static_cast<std::size_t>(eu.gridId)]
                : ctx.mobilityFields.grid(ctx.map, uOwner, uId);
            eu.directAttackSlots = gridAdjacentOpenSlots(eGrid, tile);
        }
        return eu;
    }

    static void accumulateHostileUnitTotals(ProductionModelInput & dstInput, const ProductionEnemyUnit & eu, bool hasWeapons, bool useTerrainDef)
    {
        if (!hasWeapons)
            return;
        const MilliFunds liveCap = static_cast<MilliFunds>(std::llround(
            static_cast<double>(eu.replacementCost) * (eu.hp / UNIFIED_PROD_FULL_HP)));
        dstInput.totalEnemyCombatCapital += liveCap;
        if (!useTerrainDef)
            dstInput.enemyAirCapital += liveCap;
        if (eu.isStealthCapable)
            dstInput.enemySubCapital += liveCap;
        if (eu.canMoveAndFire && !eu.canCapture && useTerrainDef)
        {
            if ((eu.unitType & GameEnums::UnitType_Naval) != 0)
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
    }

    void collectHostileUnitsForSide(
        LiveBoardFactCache & ctx, SideUnitRoster & roster,
        std::span<const RememberedStealthEnemy> rememberedStealthEnemies)
    {
        const int viewerId = roster.viewer.getPlayerID();
        for (int ki = 0; ki < static_cast<int>(ctx.knowledge.units().size()); ++ki)
        {
            pumpUiEventsIfDue();
            const auto & known = ctx.knowledge.units()[static_cast<std::size_t>(ki)];
            if (known.carrier != KnownUnit::NO_CARRIER || known.hpRounded <= 0 || !ctx.map.onMap(known.x, known.y))
                continue;
            Unit * pUnit = ctx.map.getTerrain(known.x, known.y)->getUnit();
            if (pUnit == nullptr || pUnit->getOwner() == nullptr)
                continue;
            if (known.ownerId == viewerId || !roster.viewer.isEnemy(pUnit->getOwner()))
                continue;
            const ProductionEnemyUnit eu = makeHostileUnitFromLive(
                ctx, roster, ki, *pUnit, {known.x, known.y}, &known);
            accumulateHostileUnitTotals(roster.input, eu, known.hasWeapons, pUnit->useTerrainDefense());
            roster.input.enemies.push_back(eu);
            roster.hostileLiveUnits.push_back(pUnit);
            roster.hostileLiveUnitKis.push_back(ki);
        }

        const std::size_t baseHostileCnt = roster.input.enemies.size();
        for (std::size_t ei = 0; ei < baseHostileCnt; ++ei)
        {
            projectVisibleTransportCargo(
                ctx, roster.hostileLiveUnits[ei], roster.input.enemies[ei].tile,
                roster.input.enemies[ei].movementPoints, roster.viewer, roster.homeTargets,
                roster.input, roster.hostileLiveUnits, roster.canonToLocal, roster.localToCanon);
        }
        while (roster.hostileLiveUnitKis.size() < roster.hostileLiveUnits.size())
            roster.hostileLiveUnitKis.push_back(NO_UNIT);

        for (const auto & rs : rememberedStealthEnemies)
        {
            if (rs.unitId.isEmpty() || rs.lastSeenHp <= 0.0 || rs.replacementCost <= 0 ||
                rs.lastSeenTile == INVALID_TILE || rs.ownerId < 0 || rs.ownerId >= ctx.map.getPlayerCount())
            {
                continue;
            }
            Player * pRsOwner = ctx.map.getPlayer(rs.ownerId);
            if (pRsOwner == nullptr || !roster.viewer.isEnemy(pRsOwner))
                continue;
            bool alreadyVisible = false;
            if (rs.engineUnitId != NO_UNIT)
            {
                for (std::size_t ei = 0; ei < baseHostileCnt && ei < roster.hostileLiveUnits.size(); ++ei)
                {
                    if (roster.hostileLiveUnits[ei] != nullptr && roster.hostileLiveUnits[ei]->getUniqueID() == rs.engineUnitId)
                    {
                        alreadyVisible = true;
                        break;
                    }
                }
            }
            if (alreadyVisible)
                continue;
            Unit & probe = ctx.getDetachedProbe(*pRsOwner, rs.unitId);
            const QPoint pos(rs.lastSeenTile.x, rs.lastSeenTile.y);
            ProductionEnemyUnit eu;
            eu.knowledgeUnitIndex = NO_UNIT;
            eu.templateIndex = roster.templateById.contains(rs.unitId) ? roster.templateById[rs.unitId] : -1;
            eu.tile = rs.lastSeenTile;
            eu.replacementCost = rs.replacementCost;
            eu.hp = std::clamp(rs.lastSeenHp, 0.0, UNIFIED_PROD_FULL_HP);
            eu.movementPoints = rs.movement > 0 ? rs.movement : std::max<qint32>(0, probe.getMovementpoints(pos));
            eu.minRange = std::max<qint32>(1, probe.getMinRange(pos));
            eu.maxRange = std::max<qint32>(1, probe.getMaxRange(pos));
            eu.canMoveAndFire = probe.canMoveAndFire(pos);
            eu.canCounterOnRangeAttacks = ctx.queryCanCounterOnRangeAttacks(*pRsOwner, probe);
            eu.canCapture = probe.canCapture();
            eu.captureRate = eu.canCapture ? std::max<std::int32_t>(0, probe.getCaptureRate(pos)) : 0;
            eu.unitType = rs.unitType != 0 ? rs.unitType : probe.getUnitType();
            eu.bypassesGroundScreen = !probe.useTerrainDefense();
            eu.ignoresCollision = probe.getIgnoreUnitCollision();
            eu.isStealthCapable = true;
            eu.isProjected = false;
            eu.repairsOnTile = false;
            eu.defenseBonusPct = ctx.effectiveUnitDefenseBonusNoTerrain(
                probe, pos, roster.input.terrainDefensePerStarPct, roster.input.hpDefenseReduction);
            if (ctx.map.onMap(pos.x(), pos.y()))
            {
                if (Terrain * pT = ctx.map.getTerrain(pos.x(), pos.y()))
                    eu.defenseStars = !probe.useTerrainDefense() ? 0 : std::max<qint32>(0, pT->getDefense(&probe));
            }
            if (eu.movementPoints > 0)
            {
                eu.gridId = ctx.ensureInputGrid(
                    *pRsOwner, rs.unitId, roster.input, roster.canonToLocal, roster.localToCanon);
            }
            if (!eu.ignoresCollision && eu.gridId >= 0 && eu.gridId < static_cast<int>(roster.input.grids.size()))
                eu.directAttackSlots = gridAdjacentOpenSlots(roster.input.grids[static_cast<std::size_t>(eu.gridId)], eu.tile);
            accumulateHostileUnitTotals(roster.input, eu, probe.hasWeapons(), probe.useTerrainDefense());
            roster.input.enemies.push_back(eu);
            roster.hostileLiveUnits.push_back(&probe);
            roster.hostileLiveUnitKis.push_back(NO_UNIT);
        }
    }

    void collectOwnUnitsForSide(LiveBoardFactCache & ctx, SideUnitRoster & roster)
    {
        const int viewerId = roster.viewer.getPlayerID();
        roster.kiToPassengerIdx.assign(ctx.knowledge.units().size(), -1);
        for (int ki = 0; ki < static_cast<int>(ctx.knowledge.units().size()); ++ki)
        {
            pumpUiEventsIfDue();
            const auto & known = ctx.knowledge.units()[static_cast<std::size_t>(ki)];
            if (known.carrier != KnownUnit::NO_CARRIER || known.hpRounded <= 0 || !ctx.map.onMap(known.x, known.y))
                continue;
            Unit * pUnit = ctx.map.getTerrain(known.x, known.y)->getUnit();
            if (pUnit == nullptr || pUnit->getOwner() == nullptr)
                continue;
            const bool isOwn = known.ownerId == viewerId;
            const bool isAllied = !isOwn && !roster.viewer.isEnemy(pUnit->getOwner());
            if (!isOwn && !isAllied)
                continue;
            roster.ownLiveUnits.push_back(pUnit);
            roster.ownLiveUnitKis.push_back(ki);

            if (isOwn)
            {
                if (pUnit->getHpRounded() < UNIT_HP_STEPS)
                {
                    if (Building * pRb = ctx.map.getTerrain(known.x, known.y)->getBuilding();
                        pRb != nullptr && pRb->getOwner() == &roster.viewer)
                    {
                        const qint32 baseRep = ctx.queryBuildingRepairBaseSteps(*pRb);
                        const MilliFunds w0Rem = std::max<MilliFunds>(
                            0, roster.input.currentFunds - roster.repairWave0);
                        qint32 h0 = 0;
                        const bool isMainPlayer = (&roster.viewer == &ctx.mainPlayer);
                        if (!isMainPlayer)
                        {
                            roster.repairWave0 += ctx.computeRepairStepFromHp(
                                *pRb, *pUnit, {known.x, known.y}, pUnit->getHpRounded(), w0Rem, baseRep, h0);
                        }
                        const qint32 hp1Start = pUnit->getHpRounded() + h0;
                        qint32 h1 = 0;
                        if (hp1Start < UNIT_HP_STEPS)
                        {
                            const MilliFunds w1Base = isMainPlayer
                                ? (roster.input.currentFunds + roster.input.nextTurnIncome)
                                : roster.input.nextTurnIncome;
                            const MilliFunds w1Rem = std::max<MilliFunds>(0, w1Base - roster.repairWave1);
                            roster.repairWave1 += ctx.computeRepairStepFromHp(
                                *pRb, *pUnit, {known.x, known.y}, hp1Start, w1Rem, baseRep, h1);
                        }
                        const qint32 hp2Start = hp1Start + h1;
                        if (hp2Start < UNIT_HP_STEPS)
                        {
                            const MilliFunds w2Rem = std::max<MilliFunds>(
                                0, roster.input.nextTurnIncome - roster.repairWave2);
                            qint32 h2 = 0;
                            roster.repairWave2 += ctx.computeRepairStepFromHp(
                                *pRb, *pUnit, {known.x, known.y}, hp2Start, w2Rem, baseRep, h2);
                        }
                    }
                }
                if (known.canCapture)
                {
                    ++roster.input.friendlyCapperCount;
                    if (known.canMoveAndFire && known.movementPoints > 0 && !pUnit->getIgnoreUnitCollision())
                        roster.totalMobileCapperHp += std::max(0.0, static_cast<double>(pUnit->getHp()));
                }
                else if (!pUnit->getIgnoreUnitCollision() && known.movementPoints > 0 && pUnit->getHp() >= 1.0 &&
                         (known.canMoveAndFire || pUnit->getLoadingPlace() > 0))
                {
                    if ((pUnit->getUnitType() & GameEnums::UnitType_Naval) != 0)
                    {
                        if (!known.hasWeapons)
                            ++roster.input.friendlyNavalScreenBodies;
                    }
                    else if (!pUnit->useTerrainDefense() || !known.hasWeapons)
                    {
                        ++roster.extraGroundScreenBodies;
                    }
                }

                const int unitTmplIdx = roster.templateById.contains(known.unitId)
                    ? roster.templateById[known.unitId] : -1;
                const qint32 liveLoadPlace = pUnit->getLoadingPlace();
                if (liveLoadPlace > 0)
                {
                    const bool hideCargo = (!isOwn) || (&roster.viewer != &ctx.mainPlayer && pUnit->getTransportHidden(&ctx.mainPlayer));
                    const qint32 loadedCnt = hideCargo ? 0 : pUnit->getLoadedUnitCount();
                    std::int32_t loadedCapCnt = 0;
                    int loadedCapGrid = -1;
                    std::int32_t loadedCapMove = 0;
                    std::int32_t loadedCapRate = 0;
                    std::vector<ProductionLoadedCapperProfile> loadedCapProfiles;
                    for (qint32 ci = 0; ci < loadedCnt; ++ci)
                    {
                        Unit * pCargo = pUnit->getLoadedUnit(ci);
                        if (pCargo == nullptr || pCargo->getHp() <= 0.0 || !pCargo->canCapture())
                            continue;
                        ++loadedCapCnt;
                        const QPoint cPos(known.x, known.y);
                        const std::int32_t cMv = std::max<std::int32_t>(0, pCargo->getMovementpoints(cPos));
                        const std::int32_t cRate = std::max<std::int32_t>(1, pCargo->getCaptureRate(cPos));
                        const QString cId = pCargo->getUnitID();
                        const int cTmpl = roster.templateById.contains(cId) ? roster.templateById[cId] : -1;
                        const int cGrid = cTmpl >= 0
                            ? roster.input.templates[static_cast<std::size_t>(cTmpl)].gridId
                            : ctx.ensureInputGrid(roster.viewer, cId, roster.input, roster.canonToLocal, roster.localToCanon);
                        loadedCapProfiles.push_back({cGrid, cMv, cRate});
                        if (loadedCapGrid < 0 || cMv > loadedCapMove)
                        {
                            loadedCapGrid = cGrid;
                            loadedCapMove = cMv;
                            loadedCapRate = cRate;
                        }
                    }
                    roster.input.friendlyTransports.push_back(ProductionFriendlyTransport{
                        .tile = {known.x, known.y},
                        .templateIndex = unitTmplIdx,
                        .loadingPlace = liveLoadPlace,
                        .loadedCount = loadedCnt,
                        .loadedCapperCount = loadedCapCnt,
                        .loadedCapperGridId = loadedCapGrid,
                        .loadedCapperMove = loadedCapMove,
                        .loadedCapperRate = loadedCapRate,
                        .loadedCappers = std::move(loadedCapProfiles),
                    });
                }
                else if (known.movementPoints > 0 && (known.canCapture || known.hasWeapons))
                {
                    int pGridId = unitTmplIdx >= 0 ? roster.input.templates[static_cast<std::size_t>(unitTmplIdx)].gridId : -1;
                    if (pGridId < 0)
                        pGridId = ctx.ensureInputGrid(roster.viewer, known.unitId, roster.input, roster.canonToLocal, roster.localToCanon);
                    const MilliFunds uCost = ctx.queryPlayerUnitCost(roster.viewer, known.unitId, QPoint(known.x, known.y), *pUnit);
                    const MilliFunds pLiveCap = static_cast<MilliFunds>(std::llround(
                        static_cast<double>(uCost) * (std::max(0.0, static_cast<double>(pUnit->getHp())) / UNIFIED_PROD_FULL_HP)));
                    roster.kiToPassengerIdx[static_cast<std::size_t>(ki)] = static_cast<int>(roster.input.friendlyPassengers.size());
                    roster.input.friendlyPassengers.push_back(ProductionFriendlyPassenger{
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
                Player & fOwner = *pUnit->getOwner();
                const MilliFunds fullUnitCost = ctx.queryPlayerUnitCost(fOwner, known.unitId, QPoint(known.x, known.y), *pUnit);
                if (static_cast<std::size_t>(ki) < ctx.liveUnitCostByKi.size())
                    ctx.liveUnitCostByKi[static_cast<std::size_t>(ki)] = fullUnitCost;
                const MilliFunds liveCap = static_cast<MilliFunds>(std::llround(
                    static_cast<double>(fullUnitCost) * (std::max(0.0, static_cast<double>(pUnit->getHp())) / UNIFIED_PROD_FULL_HP)));
                roster.input.totalFriendlyCombatCapital += liveCap;
                ++roster.input.friendlyCombatUnitCount;
                if (liveCap > 0)
                {
                    const int fcGridId = known.movementPoints > 0
                        ? ctx.ensureInputGrid(fOwner, known.unitId, roster.input, roster.canonToLocal, roster.localToCanon) : -1;
                    roster.input.friendlyCombatUnits.push_back(ProductionFriendlyCombatUnit{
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
                        .templateIndex = roster.templateById.contains(known.unitId) ? roster.templateById[known.unitId] : -1,
                    });
                    roster.friendlyCombatLiveUnits.push_back(pUnit);
                }
                if (isOwn)
                {
                    if (ctx.queryActionFlags(fOwner, known.unitId, pUnit).isStealthCapable)
                        roster.input.friendlyStealthCapital += liveCap;
                    if ((pUnit->getUnitType() & GameEnums::UnitType_Naval) != 0)
                    {
                        if (known.canMoveAndFire && !known.canCapture)
                        {
                            roster.input.friendlyNavalDirectCapital += liveCap;
                            ++roster.input.friendlyNavalDirectCount;
                        }
                        else if (!known.canMoveAndFire && known.maxRange > 1)
                        {
                            ++roster.input.friendlyNavalIndirectCount;
                        }
                    }
                    else if (known.canMoveAndFire && !known.canCapture && pUnit->useTerrainDefense())
                    {
                        roster.input.friendlyDirectCapital += liveCap;
                        ++roster.input.friendlyDirectVehicleCount;
                    }
                    else if (!known.canMoveAndFire && known.maxRange > 1)
                    {
                        ++roster.input.friendlyIndirectCount;
                        roster.input.friendlyIndirectCapital += liveCap;
                    }
                }
            }
        }
    }

    static bool canBoardFriendlyTransportWithin(
        LiveBoardFactCache & ctx, const ProductionModelInput & dstInput,
        std::span<Unit * const> dstUnits, Unit * pPass, TilePoint passTile,
        std::int32_t passMp, int passCanon, Player & uOwner, std::int32_t H)
    {
        if (passMp <= 0)
            return false;
        const QString pId = pPass->getUnitID();
        const auto & pFwd = ctx.getLiveFwd(passCanon, passTile);
        const bool passStepped = ctx.canonGrids[static_cast<std::size_t>(passCanon)]->maxEdgeCost() > 1;
        const std::vector<std::int32_t> & pTs = passStepped
            ? ctx.getLiveTurnStepped(passCanon, passTile, passMp) : pFwd;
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
            const int trCanon = ctx.ensurePlayerUnitCanonGrid(uOwner, pTr->getUnitID());
            const auto & trFwd = ctx.getLiveFwd(trCanon, trEu.tile);
            const bool trStepped = ctx.canonGrids[static_cast<std::size_t>(trCanon)]->maxEdgeCost() > 1;
            const std::vector<std::int32_t> & trTs = trStepped
                ? ctx.getLiveTurnStepped(trCanon, trEu.tile, trEu.movementPoints) : trFwd;
            for (std::size_t cell = 0; cell < ctx.liveMapCells; ++cell)
            {
                if (cell >= pFwd.size() || cell >= trFwd.size() ||
                    pFwd[cell] >= std::numeric_limits<std::int32_t>::max() ||
                    trFwd[cell] >= std::numeric_limits<std::int32_t>::max())
                {
                    continue;
                }
                const std::int32_t linPT = pFwd[cell] == 0 ? 0 : (pFwd[cell] + passMp - 1) / passMp;
                const std::int32_t pT = passStepped ? pTs[cell] : linPT;
                const std::int32_t linTrT =
                    trFwd[cell] == 0 ? 0 : (trFwd[cell] + trEu.movementPoints - 1) / trEu.movementPoints;
                const std::int32_t trT = trStepped ? trTs[cell] : linTrT;
                if (pT < H && trT < H && std::max(pT, trT) < H)
                    return true;
            }
        }
        return false;
    }

    static bool checkNonCapperTransportMission(
        LiveBoardFactCache & ctx, const ProductionModelInput & dstInput,
        std::span<Unit * const> dstUnits, Unit * pU, const ProductionEnemyUnit & eu,
        Player & uOwner, int trCanon, const std::vector<std::int32_t> * trFwdPtr, std::int32_t H)
    {
        if (pU->getLoadingPlace() <= 0 || trCanon < 0 || trFwdPtr == nullptr)
            return false;
        const QStringList allowed = pU->getTransportUnits();
        const bool trStepped = ctx.canonGrids[static_cast<std::size_t>(trCanon)]->maxEdgeCost() > 1;
        const std::vector<std::int32_t> & trTs = trStepped
            ? ctx.getLiveTurnStepped(trCanon, eu.tile, eu.movementPoints) : *trFwdPtr;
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
            const int pCanon = ctx.ensurePlayerUnitCanonGrid(uOwner, pPass->getUnitID());
            const auto & pFwd = ctx.getLiveFwd(pCanon, pEu.tile);
            const bool pStepped = ctx.canonGrids[static_cast<std::size_t>(pCanon)]->maxEdgeCost() > 1;
            const std::vector<std::int32_t> & pTs = pStepped
                ? ctx.getLiveTurnStepped(pCanon, pEu.tile, pEu.movementPoints) : pFwd;
            for (std::size_t cell = 0; cell < ctx.liveMapCells; ++cell)
            {
                if (cell >= trFwdPtr->size() || cell >= pFwd.size() ||
                    (*trFwdPtr)[cell] >= std::numeric_limits<std::int32_t>::max() ||
                    pFwd[cell] >= std::numeric_limits<std::int32_t>::max())
                {
                    continue;
                }
                const std::int32_t linTrT =
                    (*trFwdPtr)[cell] == 0 ? 0 : ((*trFwdPtr)[cell] + eu.movementPoints - 1) / eu.movementPoints;
                const std::int32_t trT = trStepped ? trTs[cell] : linTrT;
                const std::int32_t linPT = pFwd[cell] == 0 ? 0 : (pFwd[cell] + pEu.movementPoints - 1) / pEu.movementPoints;
                const std::int32_t pT = pStepped ? pTs[cell] : linPT;
                if (trT < H && pT < H && std::max(trT, pT) < H - 1)
                    return true;
            }
        }
        for (std::size_t bi = 0; bi < ctx.allBuildings.size(); ++bi)
        {
            Building * pB = ctx.allBuildings[bi];
            if (pB == nullptr || pB->getOwner() != &uOwner || !pB->isProductionBuilding())
                continue;
            for (const QString & uId : pB->getConstructionList())
            {
                if (!allowed.contains(uId))
                    continue;
                Unit & probe = ctx.getDetachedProbe(uOwner, uId);
                if (!probe.canCapture() && !probe.hasWeapons())
                    continue;
                const qint32 pMp = probe.getMovementpoints(QPoint(ctx.allBuildingTiles[bi].x, ctx.allBuildingTiles[bi].y));
                if (pMp <= 0)
                    continue;
                const int pCanon = ctx.ensurePlayerUnitCanonGrid(uOwner, uId);
                const auto & pFwd = ctx.getLiveFwd(pCanon, ctx.allBuildingTiles[bi]);
                const bool pStepped = ctx.canonGrids[static_cast<std::size_t>(pCanon)]->maxEdgeCost() > 1;
                const std::vector<std::int32_t> & pTs = pStepped
                    ? ctx.getLiveTurnStepped(pCanon, ctx.allBuildingTiles[bi], pMp) : pFwd;
                for (std::size_t cell = 0; cell < ctx.liveMapCells; ++cell)
                {
                    if (cell >= trFwdPtr->size() || cell >= pFwd.size() ||
                        (*trFwdPtr)[cell] >= std::numeric_limits<std::int32_t>::max() ||
                        pFwd[cell] >= std::numeric_limits<std::int32_t>::max())
                    {
                        continue;
                    }
                    const std::int32_t linTrT =
                        (*trFwdPtr)[cell] == 0 ? 0 : ((*trFwdPtr)[cell] + eu.movementPoints - 1) / eu.movementPoints;
                    const std::int32_t trT = trStepped ? trTs[cell] : linTrT;
                    const std::int32_t linPT = pFwd[cell] == 0 ? 0 : (pFwd[cell] + pMp - 1) / pMp;
                    const std::int32_t pT = pStepped ? pTs[cell] : linPT;
                    if (trT < H && pT < H && std::max(trT, pT) < H - 1)
                        return true;
                }
            }
        }
        return false;
    }

    void adjustOperationalCostsForSide(
        LiveBoardFactCache & ctx, ProductionModelInput & dstInput,
        std::span<Unit * const> dstUnits, Player &,
        std::span<Unit * const> viewerLiveUnits,
        std::span<Unit * const> templateProbes)
    {
        const std::int32_t H = std::max<std::int32_t>(1, dstInput.horizonTurns);
        if (dstInput.enemies.empty() || ctx.liveMapCells == 0)
            return;
        std::vector<TilePoint> viewerSiteTiles;
        for (const auto & s : dstInput.sites)
        {
            if (s.owner == OwnerSign::Ours && s.tile != INVALID_TILE)
                viewerSiteTiles.push_back(s.tile);
        }
        std::vector<Unit *> viewerBuildableProbes;
        for (std::size_t ti = 0; ti < dstInput.templates.size() && ti < templateProbes.size(); ++ti)
        {
            if (templateProbes[ti] == nullptr)
                continue;
            const bool builtByViewer = std::ranges::any_of(dstInput.sites, [&](const auto & s) {
                return s.owner == OwnerSign::Ours &&
                       std::ranges::find(s.buildableTemplateIndices, static_cast<int>(ti)) !=
                           s.buildableTemplateIndices.end();
            });
            if (builtByViewer)
                viewerBuildableProbes.push_back(templateProbes[ti]);
        }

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
            if (pU->getLoadingPlace() > 0 && pU->getLoadedUnitCount() > 0)
                continue;

            MilliFunds effCost = rawCost;
            if (!pU->hasWeapons() && !eu.canCapture)
            {
                const int trCanon = eu.movementPoints > 0
                    ? ctx.ensurePlayerUnitCanonGrid(uOwner, pU->getUnitID()) : -1;
                const auto * trFwdPtr = trCanon >= 0 ? &ctx.getLiveFwd(trCanon, eu.tile) : nullptr;
                const ResupplyCapability rCap = ctx.queryActionFlags(uOwner, pU->getUnitID(), pU).resupply;
                bool hasGoal = false;
                if (rCap.any() && trCanon >= 0)
                {
                    for (std::size_t ai = 0; ai < dstInput.enemies.size() && ai < dstUnits.size() && !hasGoal; ++ai)
                    {
                        Unit * pAlly = dstUnits[ai];
                        const auto & aEu = dstInput.enemies[ai];
                        if (pAlly == nullptr || pAlly == pU || aEu.isProjected || aEu.hp <= 0.0 ||
                            pAlly->getOwner() != &uOwner)
                        {
                            continue;
                        }
                        const bool damaged = rCap.singleRepair && pAlly->getHpRounded() < UNIT_HP_STEPS;
                        const bool lowFuel = pAlly->getMaxFuel() > 0 && pAlly->getFuel() < pAlly->getMaxFuel();
                        const bool lowAmmo = (pAlly->getMaxAmmo1() > 0 && pAlly->getAmmo1() < pAlly->getMaxAmmo1()) ||
                                             (pAlly->getMaxAmmo2() > 0 && pAlly->getAmmo2() < pAlly->getMaxAmmo2());
                        if (!damaged && !lowFuel && !lowAmmo)
                            continue;
                        for (const EntryDirection dir : ENTRY_DIRECTIONS)
                        {
                            const StepVector sv = entryStep(dir);
                            const TilePoint adj{aEu.tile.x + sv.dx, aEu.tile.y + sv.dy};
                            if (ctx.liveMoveTurnsBetween(trCanon, eu.tile, eu.movementPoints, adj, trFwdPtr) < H)
                            {
                                hasGoal = true;
                                break;
                            }
                        }
                    }
                }
                if (!hasGoal)
                    hasGoal = checkNonCapperTransportMission(ctx, dstInput, dstUnits, pU, eu, uOwner, trCanon, trFwdPtr, H);
                effCost = hasGoal ? rawCost : 0;
            }
            else
            {
                const int uCanon = eu.movementPoints > 0
                    ? ctx.ensurePlayerUnitCanonGrid(uOwner, pU->getUnitID()) : -1;
                const auto * uFwdPtr = uCanon >= 0 ? &ctx.getLiveFwd(uCanon, eu.tile) : nullptr;
                bool hasValidMission = false;
                if (eu.canCapture && eu.captureRate > 0 && uCanon >= 0 && uFwdPtr != nullptr)
                {
                    const std::int32_t capTurns = std::max<std::int32_t>(
                        1, (dstInput.capturePointsToCapture + eu.captureRate - 1) / eu.captureRate);
                    for (const auto & prop : ctx.properties)
                    {
                        if (!prop.capturable || prop.ownerId == uOwner.getPlayerID())
                            continue;
                        Player * pPo = (prop.ownerId >= 0 && prop.ownerId < ctx.map.getPlayerCount())
                            ? ctx.map.getPlayer(prop.ownerId) : nullptr;
                        if (pPo != nullptr && !uOwner.isEnemy(pPo))
                            continue;
                        const std::int32_t mt = ctx.liveMoveTurnsBetween(
                            uCanon, eu.tile, eu.movementPoints, {prop.x, prop.y}, uFwdPtr);
                        const std::int32_t wt = mt > 0 ? (mt - 1) : 0;
                        if (mt < UNIFIED_PROD_UNREACHABLE_TURNS && wt + capTurns < H)
                        {
                            hasValidMission = true;
                            break;
                        }
                    }
                    if (!hasValidMission)
                    {
                        for (const TilePoint st : ctx.unfiredSiloTiles)
                        {
                            const std::int32_t mt = ctx.liveMoveTurnsBetween(
                                uCanon, eu.tile, eu.movementPoints, st, uFwdPtr);
                            if (mt < UNIFIED_PROD_UNREACHABLE_TURNS && std::max<std::int32_t>(0, mt - 1) < H)
                            {
                                hasValidMission = true;
                                break;
                            }
                        }
                    }
                    if (!hasValidMission && canBoardFriendlyTransportWithin(
                            ctx, dstInput, dstUnits, pU, eu.tile, eu.movementPoints, uCanon, uOwner, H))
                    {
                        hasValidMission = true;
                    }
                }
                if (!hasValidMission && pU->hasWeapons())
                {
                    bool anyDomainTarget = false;
                    for (Unit * pV : viewerLiveUnits)
                    {
                        if (pV != nullptr && pV->getHp() > 0.0 &&
                            ctx.oracle.baseDamageAgainst(*pU, *pV, eu.minRange, eu.minRange, eu.maxRange) > 0.0)
                        {
                            anyDomainTarget = true;
                            break;
                        }
                    }
                    if (!anyDomainTarget)
                    {
                        for (Unit * pProbe : viewerBuildableProbes)
                        {
                            if (ctx.oracle.baseDamageAgainst(*pU, *pProbe, eu.minRange, eu.minRange, eu.maxRange) > 0.0)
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
                            if (ctx.oracle.baseDamageAgainst(*pU, *pV, eu.minRange, eu.minRange, eu.maxRange) <= 0.0)
                                continue;
                            if (ctx.minTurnsToStrikeTile(uFwdPtr, eu.tile, eu.movementPoints, eu.canMoveAndFire,
                                                         eu.minRange, eu.maxRange, {pV->Unit::getX(), pV->Unit::getY()}) < H)
                            {
                                hasValidMission = true;
                                break;
                            }
                        }
                        if (!hasValidMission)
                        {
                            for (const TilePoint sTile : viewerSiteTiles)
                            {
                                if (ctx.minTurnsToStrikeTile(uFwdPtr, eu.tile, eu.movementPoints, eu.canMoveAndFire,
                                                             eu.minRange, eu.maxRange, sTile) < H)
                                {
                                    hasValidMission = true;
                                    break;
                                }
                            }
                        }
                        if (!hasValidMission && uCanon >= 0 &&
                            canBoardFriendlyTransportWithin(ctx, dstInput, dstUnits, pU, eu.tile, eu.movementPoints, uCanon, uOwner, H))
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
                                for (std::size_t bi = 0; bi < ctx.allBuildings.size(); ++bi)
                                {
                                    Building * pB = ctx.allBuildings[bi];
                                    if (pB == nullptr || pB->getOwner() != &uOwner)
                                        continue;
                                    const std::int32_t mt = ctx.liveMoveTurnsBetween(
                                        uCanon, eu.tile, eu.movementPoints, ctx.allBuildingTiles[bi], uFwdPtr);
                                    if (mt < resupplyTurns && pB->canRepair(pU, true))
                                        resupplyTurns = mt;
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
                                if (!ctx.queryActionFlags(uOwner, pAlly->getUnitID(), pAlly).resupply.any())
                                    continue;
                                const int aCanon = ctx.ensurePlayerUnitCanonGrid(uOwner, pAlly->getUnitID());
                                const auto & aFwd = ctx.getLiveFwd(aCanon, aEu.tile);
                                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                                {
                                    const StepVector sv = entryStep(dir);
                                    resupplyTurns = std::min(
                                        resupplyTurns,
                                        ctx.liveMoveTurnsBetween(
                                            aCanon, aEu.tile, aEu.movementPoints, {eu.tile.x + sv.dx, eu.tile.y + sv.dy}, &aFwd));
                                }
                            }
                            if (resupplyTurns >= H)
                                hasValidMission = false;
                            else
                                eu.spawnDelayTurns = std::max(eu.spawnDelayTurns, resupplyTurns);
                        }
                    }
                }
                effCost = hasValidMission ? rawCost : 0;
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
                    if (!pU->useTerrainDefense())
                        dstInput.enemyAirCapital = std::max<MilliFunds>(0, dstInput.enemyAirCapital - deltaCap);
                    if (eu.isStealthCapable)
                        dstInput.enemySubCapital = std::max<MilliFunds>(0, dstInput.enemySubCapital - deltaCap);
                    if (eu.canMoveAndFire && !eu.canCapture && pU->useTerrainDefense())
                    {
                        if ((eu.unitType & GameEnums::UnitType_Naval) != 0)
                            dstInput.enemyNavalDirectCapital = std::max<MilliFunds>(0, dstInput.enemyNavalDirectCapital - deltaCap);
                        else
                            dstInput.enemyDirectCapital = std::max<MilliFunds>(0, dstInput.enemyDirectCapital - deltaCap);
                    }
                }
            }
        }
    }

    static std::int32_t measureCorridorForDomain(
        const ProductionModelInput & dstInp, const std::vector<int> * pSiteOwners,
        const std::vector<Unit *> * pEnemyUnits, std::size_t liveCnt, bool navalDomain)
    {
        // Decouple collision physics from terrain-defense flags by checking !ignoresCollision and domain grids.
        const auto tmplMatches = [&](const ProductionUnitTemplate & t) {
            const bool isNaval = (t.unitType & GameEnums::UnitType_Naval) != 0;
            return !t.ignoresCollision && (navalDomain ? isNaval : !isNaval);
        };
        // Collect all distinct movement grids in this domain so multi-modal corridors (treads/tires/boots/hover) are preserved.
        std::vector<int> domainGridIds;
        const auto addDomainGrid = [&](int gid) {
            if (gid >= 0 && gid < static_cast<int>(dstInp.grids.size()) &&
                std::ranges::find(domainGridIds, gid) == domainGridIds.end())
            {
                domainGridIds.push_back(gid);
            }
        };
        for (const auto & tmpl : dstInp.templates)
        {
            if (tmpl.hasWeapons && tmpl.canMoveAndFire && !tmpl.canCapture && tmplMatches(tmpl))
                addDomainGrid(tmpl.gridId);
        }
        if (domainGridIds.empty())
        {
            for (const auto & tmpl : dstInp.templates)
            {
                if (tmplMatches(tmpl))
                    addDomainGrid(tmpl.gridId);
            }
        }
        if (domainGridIds.empty())
        {
            for (const auto & eu : dstInp.enemies)
            {
                const bool isNaval = (eu.unitType & GameEnums::UnitType_Naval) != 0;
                if (eu.hp > 0.0 && !eu.ignoresCollision && (navalDomain ? isNaval : !isNaval))
                    addDomainGrid(eu.gridId);
            }
        }
        if (domainGridIds.empty())
            return 0;
        MobilityCostGrid unionGrid;
        const MobilityCostGrid * pChokeGrid = &dstInp.grids[static_cast<std::size_t>(domainGridIds.front())];
        if (domainGridIds.size() >= 2)
        {
            const std::int32_t w = pChokeGrid->width();
            const std::int32_t h = pChokeGrid->height();
            unionGrid = MobilityCostGrid(w, h);
            for (std::int32_t y = 0; y < h; ++y)
            {
                for (std::int32_t x = 0; x < w; ++x)
                {
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        std::int32_t bestEdge = IMPASSABLE_COST;
                        for (const int gid : domainGridIds)
                        {
                            const std::int32_t c = dstInp.grids[static_cast<std::size_t>(gid)].cost(x, y, dir);
                            if (c != IMPASSABLE_COST && (bestEdge == IMPASSABLE_COST || c < bestEdge))
                                bestEdge = c;
                        }
                        unionGrid.setCost(x, y, dir, bestEdge);
                    }
                }
            }
            pChokeGrid = &unionGrid;
        }
        const auto isDomainSite = [&](const UnifiedProductionSite & s) {
            return std::ranges::any_of(s.buildableTemplateIndices, [&](int ti) {
                return ti >= 0 && ti < static_cast<int>(dstInp.templates.size()) &&
                    tmplMatches(dstInp.templates[static_cast<std::size_t>(ti)]);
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
                if (fu.liveCapital > 0 && fu.tile != INVALID_TILE && !fu.ignoresCollision &&
                    (navalDomain ? isNaval : !isNaval))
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
                if (eu.hp > 0.0 && !eu.ignoresCollision && (navalDomain ? isNaval : !isNaval) &&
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
                    if (eu.hp > 0.0 && !eu.ignoresCollision && (navalDomain ? isNaval : !isNaval) &&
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
    }

    void measureDomainCorridorWidths(
        const LiveBoardFactCache &, ProductionModelInput & dstInp,
        const std::vector<int> * pSiteOwners,
        const std::vector<Unit *> * pEnemyUnits,
        std::size_t liveCnt)
    {
        if (dstInp.width <= 0 || dstInp.height <= 0 || (dstInp.width == 1 && dstInp.height == 1))
            return;
        dstInp.totalFrontDirectSlots = measureCorridorForDomain(dstInp, pSiteOwners, pEnemyUnits, liveCnt, false);
        dstInp.navalFrontDirectSlots = measureCorridorForDomain(dstInp, pSiteOwners, pEnemyUnits, liveCnt, true);
        dstInp.frontDirectSlotsMeasured = true;
    }
}
