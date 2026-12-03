#include "ai/coordinator/combatmilestone.h"

#include <QCryptographicHash>
#include <QDataStream>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QScopeGuard>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <set>
#include <string_view>
#include <unordered_set>

#include "ai/coordinator/battlefieldknowledge.h"
#include "ai/coordinator/bundleassignment.h"
#include "ai/coordinator/bundlebuilder.h"
#include "ai/coordinator/combatinterruption.h"
#include "ai/coordinator/decisiontrace.h"
#include "ai/coordinator/headquartersdefense.h"
#include "ai/coordinator/headquarterstransit.h"
#include "ai/coordinator/masterplanhandoff.h"
#include "ai/coordinator/mobilityfieldcache.h"
#include "ai/coordinator/opentacticalrefinement.h"
#include "ai/coordinator/replyfactsbuilder.h"
#include "ai/coordinator/replypass.h"
#include "ai/coordinator/townnativebindings.h"
#include "ai/coordinator/unifiedproductionlive.h"
#include "ai/coordinator/unifiedteamsearch.h"
#include "ai/coreai.h"
#include "coreengine/interpreter.h"
#include "coreengine/jsthis.h"
#include "coreengine/memorymanagement.h"
#include "coreengine/settings.h"
#include "game/building.h"
#include "game/gameaction.h"
#include "game/gamemap.h"
#include "game/gamerules.h"
#include "game/gamescript.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"
#include "game/victoryrule.h"
#include "game/weather.h"
#include "resource_management/movementtablemanager.h"
#include "resource_management/weaponmanager.h"



namespace Coordinator
{
    CombatMode combatMode()
    {
        const auto value = qgetenv("COW_COORDINATED_COMBAT");
        if (value == "acting")
            return CombatMode::Acting;
        if (value == "recorded")
            return CombatMode::Recorded;
        return CombatMode::Off;
    }

    DailyFuelUpkeep probeUnitDailyFuelUpkeep(GameMap &map, Player &owner, const QString &unitId, bool canStealth)
    {
        DailyFuelUpkeep out;
        if (unitId.isEmpty() || map.getMapWidth() <= 0 || map.getMapHeight() <= 0)
            return out;
        constexpr qint32 OFF_MAP_PROBE_COORD = -10;
        Terrain * pSample = map.getTerrain(0, 0);
        if (pSample == nullptr)
            return out;
        spTerrain scratchTerrain = Terrain::createTerrain(
            pSample->getID(), OFF_MAP_PROBE_COORD, OFF_MAP_PROBE_COORD, QString(), &map);
        if (scratchTerrain.get() == nullptr)
            return out;
        spUnit probe = MemoryManagement::create<Unit>(unitId, &owner, false, &map);
        if (probe.get() == nullptr)
            return out;
        const qint32 maxFuel = probe->getMaxFuel();
        if (maxFuel <= 0)
            return out;
        probe->setTerrain(scratchTerrain.get());
        const auto detachGuard = qScopeGuard([&]() { probe->setTerrain(nullptr); });
        probe->setHidden(false);
        probe->setFuel(maxFuel);
        probe->startOfTurn();
        out.baseDaily = std::max<std::int32_t>(0, maxFuel - probe->getFuel());
        if (canStealth)
        {
            probe->setHidden(true);
            probe->setFuel(maxFuel);
            probe->startOfTurn();
            const std::int32_t hiddenDaily = std::max<std::int32_t>(0, maxFuel - probe->getFuel());
            out.stealthExtra = std::max<std::int32_t>(0, hiddenDaily - out.baseDaily);
        }
        return out;
    }

} // namespace Coordinator

namespace
{
    using namespace Coordinator;
    QJsonArray tile(TilePoint point)
    {
        return {point.x, point.y};
    }

    std::shared_ptr<CombatTerrain> combatTerrain(GameMap &map, const BattlefieldKnowledge &knowledge,
                                                 MobilityFieldCache &mobility,std::int64_t &work,
                                                 std::optional<quint32> turnLuckNonce = std::nullopt,
                                                 std::span<const RememberedStealthEnemy> rememberedStealth = {})
    {
        auto terrain = std::make_shared<CombatTerrain>();
        terrain->movementCache = std::make_shared<CombatMovementCache>();
        auto repairCache = std::make_shared<std::vector<std::int8_t>>(
            static_cast<std::size_t>(knowledge.units().size()) * static_cast<std::size_t>(knowledge.width()) *
                static_cast<std::size_t>(knowledge.height()),
            std::int8_t{-1});
        auto repairStepsCache = std::make_shared<std::vector<std::int8_t>>(
            static_cast<std::size_t>(knowledge.units().size()) * static_cast<std::size_t>(knowledge.width()) *
                static_cast<std::size_t>(knowledge.height()),
            std::int8_t{-1});
        auto bldRepairHealthCache = std::make_shared<std::map<QString, qint32>>();
        auto queryBuildingBaseRepairHealth = [bldRepairHealthCache](const QString & bldId) -> qint32 {
            if (bldId.isEmpty())
                return 0;
            if (const auto it = bldRepairHealthCache->find(bldId); it != bldRepairHealthCache->end())
                return it->second;
            qint32 baseHealth = 2;
            if (Interpreter * pInterp = Interpreter::getInstance(); pInterp != nullptr)
            {
                const QJSValue srcVal = pInterp->evaluate(
                    QStringLiteral("(typeof %1 !== 'undefined' && typeof %1.startOfTurn === 'function') ? %1.startOfTurn.toString() : ''")
                        .arg(bldId));
                if (srcVal.isString())
                {
                    static const QRegularExpression kReplenishRe(
                        QStringLiteral(R"(replenishUnit\s*\(\s*[^,]+,\s*[^,]+,\s*(-?\d+))"));
                    const QRegularExpressionMatch m = kReplenishRe.match(srcVal.toString());
                    if (m.hasMatch())
                    {
                        bool ok = false;
                        const qint32 parsed = m.captured(1).toInt(&ok);
                        if (ok)
                            baseHealth = std::max<qint32>(0, parsed);
                    }
                }
            }
            bldRepairHealthCache->emplace(bldId, baseHealth);
            return baseHealth;
        };
        terrain->canRepairOnTerrain = [&map, &knowledge, repairCache, w = knowledge.width(), h = knowledge.height()](int i, TilePoint tile) {
            if (i < 0 || i >= static_cast<int>(knowledge.units().size()) || tile.x < 0 || tile.x >= w ||
                tile.y < 0 || tile.y >= h || !map.onMap(tile.x, tile.y))
                return false;
            const std::size_t key =
                (static_cast<std::size_t>(i) * static_cast<std::size_t>(h) + static_cast<std::size_t>(tile.y)) *
                    static_cast<std::size_t>(w) +
                static_cast<std::size_t>(tile.x);
            std::int8_t & cached = (*repairCache)[key];
            if (cached >= 0)
                return cached != 0;
            const auto & u = knowledge.units()[i];
            auto * source = map.getTerrain(u.x, u.y)->getUnit();
            auto * site = map.getTerrain(tile.x, tile.y)->getBuilding();
            const bool ok = source && site && site->canRepair(source, true) && source->canBeRepaired(QPoint(tile.x, tile.y));
            cached = ok ? 1 : 0;
            return ok;
        };
        terrain->repairStepsOnTerrain = [&map, &knowledge, repairStepsCache, queryBuildingBaseRepairHealth,
                                         w = knowledge.width(), h = knowledge.height()](int i, TilePoint tile) -> std::int32_t {
            if (i < 0 || i >= static_cast<int>(knowledge.units().size()) || tile.x < 0 || tile.x >= w ||
                tile.y < 0 || tile.y >= h || !map.onMap(tile.x, tile.y))
                return 0;
            const std::size_t key =
                (static_cast<std::size_t>(i) * static_cast<std::size_t>(h) + static_cast<std::size_t>(tile.y)) *
                    static_cast<std::size_t>(w) +
                static_cast<std::size_t>(tile.x);
            std::int8_t & cached = (*repairStepsCache)[key];
            if (cached >= 0)
                return static_cast<std::int32_t>(cached);
            const auto & u = knowledge.units()[i];
            auto * source = map.getTerrain(u.x, u.y)->getUnit();
            auto * site = map.getTerrain(tile.x, tile.y)->getBuilding();
            std::int32_t steps = 0;
            if (source && site && site->canRepair(source, true) && source->canBeRepaired(QPoint(tile.x, tile.y)))
            {
                const qint32 baseHealth = queryBuildingBaseRepairHealth(site->getBuildingID());
                if (baseHealth > 0)
                {
                    steps = std::clamp<std::int32_t>(
                        baseHealth + source->getRepairBonus(QPoint(tile.x, tile.y)), 0, Unit::MAX_UNIT_HP);
                }
            }
            cached = static_cast<std::int8_t>(steps);
            return steps;
        };
        terrain->width = knowledge.width();
        terrain->height = knowledge.height();
        if (auto * obsPlayer = knowledge.observerId() >= 0 && knowledge.observerId() < map.getPlayerCount()
                ? map.getPlayer(knowledge.observerId()) : nullptr)
        {
            terrain->observerFunds = toMilliFunds(std::max<qint32>(0, obsPlayer->getFunds()));
            MilliFunds totalEnemyFunds = 0;
            bool anyEnemy = false;
            for (qint32 pid = 0; pid < map.getPlayerCount(); ++pid)
            {
                if (knowledge.relation(pid) != Relation::Enemy)
                    continue;
                if (auto * ep = map.getPlayer(pid); ep != nullptr && !ep->getIsDefeated())
                {
                    RelativeStockDetail::checkedAdd(totalEnemyFunds, toMilliFunds(std::max<qint32>(0, ep->getFunds())));
                    anyEnemy = true;
                }
            }
            if (anyEnemy)
                terrain->enemyFunds = totalEnemyFunds;
        }
        std::map<std::pair<int, QString>, int> profiles;
        terrain->transporterRefresh =
            map.getGameRules() == nullptr || map.getGameRules()->getTransporterRefresh();
        const auto sumNestedCargoCapital = [](auto && self, const Unit * u) -> MilliFunds {
            if (u == nullptr)
                return 0;
            MilliFunds totalCargo = 0;
            for (qint32 c = 0; c < u->getLoadedUnitCount(); ++c)
            {
                if (const Unit * cargo = u->getLoadedUnit(c))
                {
                    totalCargo += (toMilliFunds(std::max<qint32>(0, cargo->getUnitCosts())) *
                                   std::max<qint32>(1, cargo->getHpRounded())) / UNIT_HP_STEPS;
                    totalCargo += self(self, cargo);
                }
            }
            return totalCargo;
        };
        std::vector<Unit *> liveUnits(knowledge.units().size(), nullptr);
        std::map<std::tuple<qint32, QString, bool>, DailyFuelUpkeep> fuelUpkeepCache;
        for (std::size_t ki = 0; ki < knowledge.units().size(); ++ki)
        {
            const KnownUnit &unit = knowledge.units()[ki];
            CombatPawn pawn{{unit.x, unit.y},
                            unit.carrier == KnownUnit::NO_CARRIER && unit.hpRounded > 0,
                            knowledge.relation(unit.ownerId) == Relation::Enemy,
                            unit.ignoresUnitCollision,
                            -1,
                            unit.movementPoints};
            pawn.capper = unit.canCapture;
            pawn.carrying = unit.canCapture && unit.capturePoints > 0;
            pawn.carrierKnowledgeIndex = unit.carrier;
            if (pawn.present)
            {
                auto *live = map.getTerrain(unit.x, unit.y)->getUnit();
                liveUnits[ki] = live;
                const auto untrimmed=static_cast<std::int64_t>(live->getBaseMovementPoints())+
                    live->getBonusMovementpoints(QPoint(unit.x,unit.y));
                pawn.movementBeforeFuel=static_cast<int>(std::clamp<std::int64_t>(untrimmed,0,std::numeric_limits<int>::max()));
                pawn.engineUnitId = live->getUniqueID();
                Player * pObserver = map.getPlayer(knowledge.observerId());
                const bool hpHidden = pawn.enemy && pObserver != nullptr &&
                    live->getHpHidden(pObserver) && !live->getPerfectHpView(pObserver);
                pawn.realHp = hpHidden ? static_cast<double>(Unit::MAX_UNIT_HP) : live->getHp();
                pawn.hasNativeWeapon = !live->getWeapon1ID().isEmpty() || !live->getWeapon2ID().isEmpty();
                pawn.unitType = live->getUnitType();
                pawn.fuel = live->getFuel();
                pawn.maxFuel = live->getMaxFuel();
                pawn.isStealthed = live->isStatusStealthed();
                const bool hideEnemyCargo = pawn.enemy && pObserver != nullptr && live->getTransportHidden(pObserver);
                pawn.loadingPlace = live->getLoadingPlace();
                pawn.loadedUnitCount = hideEnemyCargo ? 0 : live->getLoadedUnitCount();
                pawn.transportCapacity = pawn.loadingPlace > 0;
                const auto supportActions = live->getActionList();
                pawn.supportsUnits = std::any_of(supportActions.begin(), supportActions.end(), [](const QString &action) {
                    return action.startsWith(QStringLiteral("ACTION_SUPPORT"));
                });
                pawn.autoRation = supportActions.contains(QStringLiteral("ACTION_SUPPORTALL_RATION")) ||
                                  supportActions.contains(QStringLiteral("ACTION_SUPPORTALL_RATION_MONEY"));
                pawn.canStealth = supportActions.contains(QStringLiteral("ACTION_STEALTH"));
                if (pawn.maxFuel > 0)
                {
                    const auto fKey = std::tuple{unit.ownerId, unit.unitId, pawn.canStealth};
                    auto fIt = fuelUpkeepCache.find(fKey);
                    if (fIt == fuelUpkeepCache.end())
                    {
                        Player * owner = live->getOwner();
                        Player * pUnitOwner = owner != nullptr ? owner : pObserver;
                        const DailyFuelUpkeep probed = pUnitOwner != nullptr
                            ? probeUnitDailyFuelUpkeep(map, *pUnitOwner, unit.unitId, pawn.canStealth)
                            : DailyFuelUpkeep{};
                        fIt = fuelUpkeepCache.emplace(fKey, probed).first;
                    }
                    pawn.stealthFuelExtra = fIt->second.stealthExtra;
                    pawn.dailyFuelCost = std::max<std::int32_t>(
                        0, fIt->second.baseDaily + (pawn.isStealthed ? fIt->second.stealthExtra : 0));
                }
                pawn.loadedCargoCost = hideEnemyCargo ? 0 : sumNestedCargoCapital(sumNestedCargoCapital, live);
                pawn.ammoByWeapon = {live->getMaxAmmo1() < 0 ? -1 : live->getAmmo1(),
                                     live->getMaxAmmo2() < 0 ? -1 : live->getAmmo2()};
                pawn.maxAmmoByWeapon = {live->getMaxAmmo1(), live->getMaxAmmo2()};
                pawn.replacementCost = toMilliFunds(live->getUnitCosts());
                pawn.availableShots = std::numeric_limits<int>::max();
                if (!live->getWeapon1ID().isEmpty() && live->getMaxAmmo1() > 0 && live->hasAmmo1())
                    pawn.availableShots = live->getAmmo1();
                if (!live->getWeapon2ID().isEmpty() && live->getMaxAmmo2() > 0 && live->hasAmmo2())
                    pawn.availableShots = std::min(pawn.availableShots, live->getAmmo2());
            }
            else if (unit.carrier != KnownUnit::NO_CARRIER && unit.hpRounded > 0 &&
                     unit.carrier >= 0 && unit.carrier < static_cast<int>(terrain->units.size()))
            {
                const qint32 slotIdx = static_cast<qint32>(
                    terrain->units[static_cast<std::size_t>(unit.carrier)].loadedCargoKis.size());
                terrain->units[static_cast<std::size_t>(unit.carrier)].loadedCargoKis.push_back(static_cast<std::int32_t>(ki));
                pawn.cargoSlotIndex = slotIdx;
                Unit * pCarrier = liveUnits[static_cast<std::size_t>(unit.carrier)];
                if (pCarrier != nullptr && slotIdx >= 0 && slotIdx < pCarrier->getLoadedUnitCount())
                {
                    if (Unit * pCargo = pCarrier->getLoadedUnit(slotIdx))
                    {
                        liveUnits[ki] = pCargo;
                        pawn.engineUnitId = pCargo->getUniqueID();
                        Player * pObserver = map.getPlayer(knowledge.observerId());
                        const bool cargoHpHidden = pawn.enemy && pObserver != nullptr &&
                            pCargo->getHpHidden(pObserver) && !pCargo->getPerfectHpView(pObserver);
                        pawn.realHp = cargoHpHidden ? static_cast<double>(Unit::MAX_UNIT_HP) : pCargo->getHp();
                        pawn.capper = pCargo->canCapture();
                        pawn.hasNativeWeapon = !pCargo->getWeapon1ID().isEmpty() || !pCargo->getWeapon2ID().isEmpty();
                        pawn.unitType = pCargo->getUnitType();
                        const QPoint carrierPos(unit.x, unit.y);
                        pawn.movement = std::max<qint32>(0, pCargo->getMovementpoints(carrierPos));
                        const auto cargoUntrimmed = static_cast<std::int64_t>(pCargo->getBaseMovementPoints()) +
                            pCargo->getBonusMovementpoints(carrierPos);
                        pawn.movementBeforeFuel = static_cast<int>(
                            std::clamp<std::int64_t>(cargoUntrimmed, 0, std::numeric_limits<int>::max()));
                        pawn.replacementCost = toMilliFunds(std::max<qint32>(0, pCargo->getUnitCosts()));
                        pawn.cargoHasMoved = pCargo->getHasMoved();
                        pawn.loadingPlace = pCargo->getLoadingPlace();
                        pawn.loadedUnitCount = pCargo->getLoadedUnitCount();
                        pawn.transportCapacity = pawn.loadingPlace > 0;
                        pawn.loadedCargoCost = sumNestedCargoCapital(sumNestedCargoCapital, pCargo);
                        if (pawn.movement > 0 && pCargo->getOwner() != nullptr)
                        {
                            auto [entry, fresh] = profiles.try_emplace({unit.ownerId, unit.unitId}, terrain->grids.size());
                            if (fresh)
                                terrain->grids.push_back(mobility.grid(map, *pCargo->getOwner(), unit.unitId));
                            pawn.travelGrid = entry->second;
                            pawn.grid = entry->second;
                        }
                    }
                }
            }
            const bool canRefreshWeapon = unit.ownerId == knowledge.observerId() && unit.hasMoved && pawn.hasNativeWeapon;
            if (pawn.present && (unit.movementPoints > 0 || unit.canCapture || unit.canFire || canRefreshWeapon))
            {
                auto [entry, fresh] = profiles.try_emplace({unit.ownerId, unit.unitId}, terrain->grids.size());
                if (fresh)
                    terrain->grids.push_back(mobility.grid(map, *map.getPlayer(unit.ownerId), unit.unitId));
                pawn.travelGrid = entry->second;
                if (unit.canCapture || (unit.canMoveAndFire && (unit.canFire || canRefreshWeapon))) pawn.grid=entry->second;
            }
            terrain->units.push_back(pawn);
        }
        // Populate compatible passengers and engine-truthful load/unload terrain masks for friendly and enemy transports.
        const std::size_t cellCount = static_cast<std::size_t>(terrain->width) * static_cast<std::size_t>(terrain->height);
        std::map<std::pair<QString, QString>, bool> loadTerrainCache;
        std::map<std::pair<QString, QString>, bool> unloadTerrainCache;
        for (int trKi = 0; trKi < static_cast<int>(terrain->units.size()); ++trKi)
        {
            auto & trPawn = terrain->units[static_cast<std::size_t>(trKi)];
            if (!trPawn.present || !trPawn.transportCapacity || trPawn.loadingPlace <= 0)
                continue;
            const auto & trKu = knowledge.units()[static_cast<std::size_t>(trKi)];
            Terrain * pTrTerrain = map.onMap(trKu.x, trKu.y) ? map.getTerrain(trKu.x, trKu.y) : nullptr;
            Unit * pTr = pTrTerrain != nullptr ? pTrTerrain->getUnit() : nullptr;
            if (pTr == nullptr)
                continue;
            const QStringList allowedCargo = pTr->getTransportUnits();
            for (int pKi = 0; pKi < static_cast<int>(terrain->units.size()); ++pKi)
            {
                if (pKi == trKi || !terrain->units[static_cast<std::size_t>(pKi)].present ||
                    terrain->units[static_cast<std::size_t>(pKi)].enemy != trPawn.enemy)
                    continue;
                if (knowledge.units()[static_cast<std::size_t>(pKi)].ownerId != trKu.ownerId)
                    continue;
                if (allowedCargo.contains(knowledge.units()[static_cast<std::size_t>(pKi)].unitId))
                    trPawn.compatiblePassengerKis.push_back(pKi);
            }
            Interpreter * pInterp = Interpreter::getInstance();
            if (pInterp != nullptr)
            {
                std::vector<std::uint8_t> loadMask(cellCount, 1);
                std::vector<std::uint8_t> unloadMask(cellCount, 1);
                bool anyLoadBlocked = false;
                bool anyUnloadBlocked = false;
                for (int y = 0; y < terrain->height; ++y)
                {
                    for (int x = 0; x < terrain->width; ++x)
                    {
                        Terrain * pT = map.getTerrain(x, y);
                        if (pT == nullptr)
                            continue;
                        const QString tid = pT->getID();
                        const auto cacheKey = std::pair{trKu.unitId, tid};
                        auto lIt = loadTerrainCache.find(cacheKey);
                        if (lIt == loadTerrainCache.end())
                        {
                            QJSValueList lArgs({JsThis::getJsThis(pTr), JsThis::getJsThis(pT)});
                            const QJSValue lRet = pInterp->doFunction(
                                QLatin1String(CoreAI::ACTION_LOAD), QStringLiteral("isLoadingTerrain"), lArgs);
                            lIt = loadTerrainCache.emplace(cacheKey, !lRet.isBool() || lRet.toBool()).first;
                        }
                        auto uIt = unloadTerrainCache.find(cacheKey);
                        if (uIt == unloadTerrainCache.end())
                        {
                            QJSValueList uArgs({JsThis::getJsThis(pTr), JsThis::getJsThis(pT), GameMap::getMapJsThis(&map)});
                            const QJSValue uRet = pInterp->doFunction(
                                QLatin1String(CoreAI::ACTION_UNLOAD), QStringLiteral("isUnloadTerrain"), uArgs);
                            uIt = unloadTerrainCache.emplace(cacheKey, !uRet.isBool() || uRet.toBool()).first;
                        }
                        const std::size_t cIdx = static_cast<std::size_t>(y) * static_cast<std::size_t>(terrain->width) +
                                                 static_cast<std::size_t>(x);
                        if (!lIt->second)
                        {
                            loadMask[cIdx] = 0;
                            anyLoadBlocked = true;
                        }
                        if (!uIt->second)
                        {
                            unloadMask[cIdx] = 0;
                            anyUnloadBlocked = true;
                        }
                    }
                }
                if (anyLoadBlocked)
                    terrain->transportLoadTerrainMask.emplace(trKi, std::move(loadMask));
                if (anyUnloadBlocked)
                    terrain->transportUnloadTerrainMask.emplace(trKi, std::move(unloadMask));
            }
        }
        if (!rememberedStealth.empty())
        {
            std::set<std::int32_t> visibleIds;
            for (const auto & p : terrain->units)
            {
                if (p.present && p.enemy && p.engineUnitId != NO_UNIT)
                    visibleIds.insert(p.engineUnitId);
            }
            DamageOracle stealthOracle(map);
            for (const auto & src : rememberedStealth)
            {
                if (src.unitId.isEmpty() || src.beliefTiles.empty() || src.replacementCost <= 0 ||
                    src.lastSeenHp <= 0.0 || visibleIds.contains(src.engineUnitId))
                    continue;
                Player * pEnemyOwner = (src.ownerId >= 0 && src.ownerId < map.getPlayerCount())
                    ? map.getPlayer(src.ownerId) : nullptr;
                if (pEnemyOwner == nullptr)
                {
                    for (qint32 pid = 0; pid < map.getPlayerCount(); ++pid)
                    {
                        if (knowledge.relation(pid) == Relation::Enemy)
                        {
                            pEnemyOwner = map.getPlayer(pid);
                            break;
                        }
                    }
                }
                if (pEnemyOwner == nullptr)
                    continue;
                spUnit probe = MemoryManagement::create<Unit>(src.unitId, pEnemyOwner, false, &map);
                if (probe.get() == nullptr)
                    continue;
                probe->setHidden(true);
                RememberedStealthEnemy entry = src;
                entry.friendlyBaseDamage.assign(terrain->units.size(), 0.0);
                entry.counterBaseDamage.assign(terrain->units.size(), 0.0);
                const qint32 probeMinR = std::max<qint32>(1, probe->getMinRange(QPoint(-1, -1)));
                const qint32 probeMaxR = std::max<qint32>(probeMinR, probe->getMaxRange(QPoint(-1, -1)));
                for (std::size_t ki = 0; ki < terrain->units.size(); ++ki)
                {
                    const auto & fp = terrain->units[ki];
                    if (!fp.present || fp.enemy)
                        continue;
                    Unit * pFriendly = liveUnits[ki];
                    if (pFriendly == nullptr)
                        continue;
                    if (fp.hasNativeWeapon)
                    {
                        const qint32 fMinR = std::max<qint32>(1, pFriendly->getMinRange(QPoint(fp.tile.x, fp.tile.y)));
                        const qint32 fMaxR = std::max<qint32>(fMinR, pFriendly->getMaxRange(QPoint(fp.tile.x, fp.tile.y)));
                        const double dmg = stealthOracle.baseDamageAgainst(*pFriendly, *probe, fMinR, fMinR, fMaxR);
                        if (dmg > 0.0)
                            entry.friendlyBaseDamage[ki] = dmg;
                    }
                    // Populate stealth offensive damage against all present friendly units (including unarmed transports and indirects).
                    if (probeMinR <= 1)
                    {
                        const double cntr = stealthOracle.baseDamageAgainst(*probe, *pFriendly, 1, 1, probeMaxR);
                        if (cntr > 0.0)
                            entry.counterBaseDamage[ki] = cntr;
                    }
                }
                terrain->rememberedStealthEnemies.push_back(std::move(entry));
            }
        }
        auto live = [&map, &knowledge, liveUnits](int i) {
            if (i >= 0 && i < static_cast<int>(liveUnits.size()) && liveUnits[static_cast<std::size_t>(i)] != nullptr)
                return liveUnits[static_cast<std::size_t>(i)];
            const auto &u = knowledge.units()[i];
            return map.getTerrain(u.x, u.y)->getUnit();
        };
        DamageOracle ownFireOracle(map);
        if (turnLuckNonce.has_value())
            ownFireOracle.setLuckPeek(*turnLuckNonce, knowledge.observerId());
        terrain->ownFire = [live, &knowledge, oracle = std::move(ownFireOracle)](int a, TilePoint from, int b, double actorHp,
                                                                          double targetHp, std::array<int,2> targetAmmo) mutable {
            if (isTerrainTargetId(b))
                return OwnFireReport{};
            const auto &victim = knowledge.units()[b];
            return oracle.estimateAtHp(a, *live(a), from, b, *live(b), {victim.x, victim.y}, actorHp, targetHp, targetAmmo);
        };
        bool anyCO = false;
        bool hasCombatMods = false;
        for (qint32 pid = 0; pid < map.getPlayerCount(); ++pid)
        {
            Player * pPlayer = map.getPlayer(pid);
            if (pPlayer != nullptr && !pPlayer->getIsDefeated() &&
                (pPlayer->getCO(0) != nullptr || pPlayer->getCO(1) != nullptr))
            {
                anyCO = true;
                hasCombatMods = true;
                break;
            }
        }
        GameRules * pCombatRules = map.getGameRules();
        const CaptureDamageFormula activeFormula =
            (pCombatRules != nullptr && pCombatRules->getDamageFormula() == GameEnums::DamageFormula_AdvanceWars1_3)
                ? CaptureDamageFormula::AdvanceWars1To3
                : CaptureDamageFormula::AdvanceWars4;
        if (!hasCombatMods && pCombatRules != nullptr)
        {
            Weather * pWeather = pCombatRules->getCurrentWeather();
            if (pCombatRules->getRankingSystem() ||
                (pWeather != nullptr &&
                 (pWeather->getOffensiveModifier() != 0 || pWeather->getDefensiveModifier() != 0)))
            {
                hasCombatMods = true;
            }
        }
        if (!hasCombatMods)
        {
            for (int y = 0; y < terrain->height && !hasCombatMods; ++y)
            {
                for (int x = 0; x < terrain->width; ++x)
                {
                    if (Terrain * pT = map.getTerrain(x, y))
                    {
                        if (Building * pB = pT->getBuilding();
                            pB != nullptr && (pB->getOffensiveBonus() != 0 || pB->getDefensiveBonus() != 0))
                        {
                            hasCombatMods = true;
                            break;
                        }
                    }
                }
            }
        }
        auto scaleCoWeaponDamage = [&map, activeFormula, hasCombatMods](Unit & attacker, Unit & defender,
                                                                         int distance, double rawBase) -> double {
            if (!hasCombatMods || rawBase <= 0.0)
                return rawBase;
            const QPoint defPos = defender.getTerrain() != nullptr ? defender.getPosition() : QPoint(0, 0);
            const QPoint rawAtkPos = attacker.getTerrain() != nullptr ? attacker.getPosition() : defPos;
            const int curManh = std::abs(rawAtkPos.x() - defPos.x()) + std::abs(rawAtkPos.y() - defPos.y());
            QPoint atkPos = rawAtkPos;
            if ((distance > 1 && curManh <= 1) || (distance <= 1 && curManh > 1))
            {
                const int dStep = std::max(1, distance);
                if (map.onMap(defPos.x() + dStep, defPos.y()))
                    atkPos = QPoint(defPos.x() + dStep, defPos.y());
                else if (map.onMap(defPos.x() - dStep, defPos.y()))
                    atkPos = QPoint(defPos.x() - dStep, defPos.y());
            }
            const qint32 offBonus = attacker.getBonusOffensive(
                nullptr, atkPos, &defender, defPos, false, GameEnums::LuckDamageMode_Average);
            qint32 defBonus = defender.getBonusDefensive(
                nullptr, defPos, &attacker, atkPos, true, GameEnums::LuckDamageMode_Average);
            GameRules * pRules = map.getGameRules();
            if (defender.useTerrainDefense() && defender.getTerrain() != nullptr && map.onMap(defPos.x(), defPos.y()))
            {
                qreal hpMalus = 1.0;
                if (pRules != nullptr && pRules->getHpDefenseReduction())
                    hpMalus = static_cast<qreal>(defender.getHpRounded()) / Unit::MAX_UNIT_HP;
                const qint32 perStar = pRules != nullptr ? pRules->getTerrainDefense() : 0;
                defBonus -= static_cast<qint32>(defender.getTerrainDefense(defPos.x(), defPos.y()) * perStar * hpMalus);
            }
            if (offBonus == 0 && defBonus == 0)
                return rawBase;
            double effOff = NEUTRAL_OFFENSE + static_cast<double>(offBonus);
            double effDef = NEUTRAL_DEFENSE + static_cast<double>(defBonus);
            if (effDef <= 0.0)
            {
                effOff += effDef;
                effDef = MIN_DEFENSE;
            }
            if (effOff <= 0.0)
                return 0.0;
            if (activeFormula == CaptureDamageFormula::AdvanceWars4)
                return rawBase * (effOff / effDef);
            const double classicDef = std::max(0.0, (CLASSIC_DEFENSE_CEILING - effDef) / NEUTRAL_DEFENSE);
            return rawBase * (effOff / NEUTRAL_OFFENSE) * classicDef;
        };
        const std::size_t weaponUnitCount = terrain->units.size();
        const std::size_t weaponPairCount = weaponUnitCount * weaponUnitCount;
        auto weaponD1 = std::make_shared<std::vector<double>>(weaponPairCount, 0.0);
        auto weaponD1Filled = std::make_shared<std::vector<std::uint8_t>>(weaponPairCount, 0);
        terrain->weapon = TownStockWeapon{{},[live, &knowledge, oracle = DamageOracle(map), scaleCoWeaponDamage, weaponUnitCount, weaponD1, weaponD1Filled](TownStockWeapon::Map &cache,int a, int b, int distance) mutable {
            if (distance == 1 && a >= 0 && b >= 0 &&
                static_cast<std::size_t>(a) < weaponUnitCount &&
                static_cast<std::size_t>(b) < weaponUnitCount)
            {
                const std::size_t idx = static_cast<std::size_t>(a) * weaponUnitCount + static_cast<std::size_t>(b);
                if ((*weaponD1Filled)[idx] == 0)
                {
                    Unit & ua = *live(a);
                    Unit & ub = *live(b);
                    const double raw = oracle.baseDamageAgainst(ua, ub, distance,
                                                                knowledge.units()[a].minRange,
                                                                knowledge.units()[a].maxRange);
                    (*weaponD1)[idx] = scaleCoWeaponDamage(ua, ub, distance, raw);
                    (*weaponD1Filled)[idx] = 1;
                }
                return (*weaponD1)[idx];
            }
            auto [it, fresh] = cache.try_emplace({a, b, distance});
            if (fresh)
            {
                Unit & ua = *live(a);
                Unit & ub = *live(b);
                const double raw = oracle.baseDamageAgainst(ua, ub, distance, knowledge.units()[a].minRange,
                                                            knowledge.units()[a].maxRange);
                it->second = scaleCoWeaponDamage(ua, ub, distance, raw);
            }
            return it->second;
        }};
        auto weaponSlotsD1 = std::make_shared<std::vector<std::array<double, 2>>>(weaponPairCount);
        auto weaponSlotsD1Filled = std::make_shared<std::vector<std::uint8_t>>(weaponPairCount, 0);
        terrain->weaponSlots = TownStockSlots{{},[live, &knowledge, oracle = DamageOracle(map), scaleCoWeaponDamage, weaponUnitCount, weaponSlotsD1, weaponSlotsD1Filled](TownStockSlots::Map &cache,int actor,int target,int distance) mutable {
            if (distance == 1 && actor >= 0 && target >= 0 &&
                static_cast<std::size_t>(actor) < weaponUnitCount &&
                static_cast<std::size_t>(target) < weaponUnitCount)
            {
                const std::size_t idx = static_cast<std::size_t>(actor) * weaponUnitCount + static_cast<std::size_t>(target);
                if ((*weaponSlotsD1Filled)[idx] == 0)
                {
                    const auto &unit = knowledge.units()[actor];
                    auto &a = *live(actor);
                    auto &b = *live(target);
                    const double s0 = oracle.bestSlotDamage(a,b,distance,unit.minRange,unit.maxRange,true,false);
                    const double s1 = oracle.bestSlotDamage(a,b,distance,unit.minRange,unit.maxRange,false,true);
                    (*weaponSlotsD1)[idx] = {scaleCoWeaponDamage(a, b, distance, s0),
                                             scaleCoWeaponDamage(a, b, distance, s1)};
                    (*weaponSlotsD1Filled)[idx] = 1;
                }
                return (*weaponSlotsD1)[idx];
            }
            auto [it,fresh] = cache.try_emplace({actor,target,distance});
            if (fresh)
            {
                const auto &unit = knowledge.units()[actor];
                auto &a = *live(actor);
                auto &b = *live(target);
                const double s0 = oracle.bestSlotDamage(a,b,distance,unit.minRange,unit.maxRange,true,false);
                const double s1 = oracle.bestSlotDamage(a,b,distance,unit.minRange,unit.maxRange,false,true);
                it->second = {scaleCoWeaponDamage(a, b, distance, s0),
                              scaleCoWeaponDamage(a, b, distance, s1)};
            }
            return it->second;
        }};
        auto defenseGrid = std::make_shared<TownDefenseGrid>();
        defenseGrid->width = terrain->width;
        defenseGrid->height = terrain->height;
        defenseGrid->tileStars.resize(
            static_cast<std::size_t>(terrain->width) * static_cast<std::size_t>(terrain->height), 0);
        for (int y = 0; y < terrain->height; ++y)
            for (int x = 0; x < terrain->width; ++x)
                if (Terrain *pTerrain = map.getTerrain(x, y))
                    defenseGrid->tileStars[static_cast<std::size_t>(y) * static_cast<std::size_t>(terrain->width) +
                                           static_cast<std::size_t>(x)] = pTerrain->getBaseDefense();
        defenseGrid->unitUsesDefense.resize(terrain->units.size(), 0);
        bool initializedBase = false;
        for (int i = 0; i < static_cast<int>(terrain->units.size()); ++i)
            if (terrain->units[i].present)
                if (Unit *u = live(i))
                {
                    if (!initializedBase)
                    {
                        defenseGrid->base = projectedTerrainRule(map, *u, {0, 0});
                        defenseGrid->base.stars = 0;
                        initializedBase = true;
                    }
                    defenseGrid->unitUsesDefense[static_cast<std::size_t>(i)] = u->useTerrainDefense() ? 1 : 0;
                }
        bool anyModifiedTerrainStars = false;
        auto unitStarTableIdx = std::make_shared<std::vector<int>>(terrain->units.size(), -1);
        auto effectiveStarTables = std::make_shared<std::vector<std::vector<int>>>();
        if (anyCO && initializedBase)
        {
            std::map<std::pair<qint32, QString>, int> starTableByProfile;
            for (int i = 0; i < static_cast<int>(terrain->units.size()); ++i)
            {
                if (defenseGrid->unitUsesDefense[static_cast<std::size_t>(i)] == 0)
                    continue;
                Unit * u = live(i);
                if (u == nullptr)
                    continue;
                const auto pKey = std::pair{knowledge.units()[static_cast<std::size_t>(i)].ownerId,
                                            knowledge.units()[static_cast<std::size_t>(i)].unitId};
                auto [it, fresh] = starTableByProfile.try_emplace(pKey, static_cast<int>(effectiveStarTables->size()));
                if (fresh)
                {
                    std::vector<int> tbl(
                        static_cast<std::size_t>(terrain->width) * static_cast<std::size_t>(terrain->height), 0);
                    for (int y = 0; y < terrain->height; ++y)
                    {
                        for (int x = 0; x < terrain->width; ++x)
                        {
                            if (Terrain * pTerrain = map.getTerrain(x, y))
                            {
                                const std::size_t cIdx =
                                    static_cast<std::size_t>(y) * static_cast<std::size_t>(terrain->width) +
                                    static_cast<std::size_t>(x);
                                const int effStars = pTerrain->getDefense(u);
                                tbl[cIdx] = effStars;
                                if (effStars != defenseGrid->tileStars[cIdx])
                                    anyModifiedTerrainStars = true;
                            }
                        }
                    }
                    effectiveStarTables->push_back(std::move(tbl));
                }
                (*unitStarTableIdx)[static_cast<std::size_t>(i)] = it->second;
            }
        }
        TownStockDefense stockDefense;
        if (!anyModifiedTerrainStars)
        {
            stockDefense.grid = defenseGrid;
            stockDefense.invoke = [defenseGrid](TownStockDefense::Map &, int i, TilePoint at) {
                return defenseGrid->lookup(i, at);
            };
        }
        else
        {
            // Pure O(1) per-profile effective-star lookup (zero JS calls inside search/worker threads).
            stockDefense.invoke = [defenseGrid, unitStarTableIdx, effectiveStarTables](TownStockDefense::Map &, int i, TilePoint at) {
                TerrainDefenseRule out = defenseGrid->base;
                if (i >= 0 && i < static_cast<int>(unitStarTableIdx->size()) &&
                    at.x >= 0 && at.x < defenseGrid->width && at.y >= 0 && at.y < defenseGrid->height)
                {
                    const int tIdx = (*unitStarTableIdx)[static_cast<std::size_t>(i)];
                    if (tIdx >= 0 && tIdx < static_cast<int>(effectiveStarTables->size()))
                        out.stars = (*effectiveStarTables)[static_cast<std::size_t>(tIdx)][
                            static_cast<std::size_t>(at.y) * static_cast<std::size_t>(defenseGrid->width) +
                            static_cast<std::size_t>(at.x)];
                }
                return out;
            };
        }
        terrain->defense = std::move(stockDefense);
        // Collect breakable terrain (Pipe Seams, Meteors) and attackable/weaponized buildings (Black Cannons, Lasers, Crystals, Death Rays).
        Unit * pSampleFriendly = nullptr;
        Unit * pSampleCapper = nullptr;
        MilliFunds totalFriendlyCap = 0;
        std::int32_t friendlyCapCount = 0;
        MilliFunds totalEnemyCap = 0;
        std::int32_t enemyCapCount = 0;
        for (std::size_t ki = 0; ki < terrain->units.size(); ++ki)
        {
            const auto & p = terrain->units[ki];
            if (!p.present || p.replacementCost <= 0) continue;
            if (p.enemy)
            {
                totalEnemyCap += p.replacementCost;
                ++enemyCapCount;
            }
            else
            {
                totalFriendlyCap += p.replacementCost;
                ++friendlyCapCount;
                if (pSampleFriendly == nullptr)
                    pSampleFriendly = live(static_cast<int>(ki));
                if (pSampleCapper == nullptr && p.capper)
                    pSampleCapper = live(static_cast<int>(ki));
            }
        }
        const MilliFunds avgFriendlyCost = friendlyCapCount > 0 ? totalFriendlyCap / friendlyCapCount : 0;
        const MilliFunds avgEnemyCost = enemyCapCount > 0 ? totalEnemyCap / enemyCapCount : 0;
        const std::int32_t horizonTurns = std::max<std::int32_t>(1, makeValuationContext(map).horizonTurns);
        const bool specialDestruction = map.getGameRules() != nullptr && map.getGameRules()->getSpecialDestruction();
        terrain->specialDestruction = specialDestruction;
        {
            int ferryCap = 0;
            if (Settings * pSettings = Settings::getInstance();
                pSettings != nullptr && pSettings->getCoordinatedHorizon() != COORDINATED_HORIZON_AUTO)
            {
                ferryCap = horizonTurns;
            }
            if (GameRules * pRules = map.getGameRules(); pRules != nullptr)
            {
                for (const QString & ruleId : {QStringLiteral("VICTORYRULE_TURNLIMIT"),
                                               QStringLiteral("VICTORYRULE_TURNLIMIT_CAPTURE_RACE"),
                                               QStringLiteral("VICTORYRULE_TURNLIMIT_SCORE_RACE")})
                {
                    if (VictoryRule * pTl = pRules->getVictoryRule(ruleId); pTl != nullptr)
                    {
                        const qint32 limit = pTl->getRuleValue(0);
                        if (limit > 0)
                        {
                            const int remDays = std::max<int>(1, static_cast<int>(limit - map.getCurrentDay() + 1));
                            ferryCap = ferryCap > 0 ? std::min(ferryCap, remDays) : remDays;
                        }
                    }
                }
            }
            terrain->maxFerryHorizon = ferryCap;
        }
        const QString capperMoveType = pSampleCapper != nullptr
            ? pSampleCapper->getMovementType() : QString();
        MovementTableManager * pMoveMgr = MovementTableManager::getInstance();
        const auto underlyingTilePassableForCapper = [&](Terrain * pTile) -> bool {
            if (pTile == nullptr)
                return false;
            Terrain * pBase = pTile->getBaseTerrain(QString());
            if (pBase == nullptr || pBase == pTile)
                return true;
            if (pMoveMgr == nullptr || capperMoveType.isEmpty())
                return true;
            return pMoveMgr->getBaseMovementPoints(capperMoveType, pBase, pBase, pSampleCapper) > 0;
        };
        std::unordered_set<const Building *> seenBuildings;
        for (int y = 0; y < terrain->height; ++y)
        {
            for (int x = 0; x < terrain->width; ++x)
            {
                Terrain * pT = map.getTerrain(x, y);
                if (pT == nullptr)
                    continue;
                Building * pB = pT->getBuilding();
                if (pB != nullptr && !seenBuildings.insert(pB).second)
                    continue;
                const bool enemyOrNeutralBld = pB != nullptr &&
                    (pB->getOwner() == nullptr ||
                     knowledge.relation(pB->getOwner()->getPlayerID()) == Relation::Enemy);
                const bool breakableTerrain = pB == nullptr && pT->getHp() > 0;
                const bool breakableBld = enemyOrNeutralBld && pB->getHp() > 0;
                TilePoint targetTile{x, y};
                if (pB != nullptr)
                {
                    const qint32 bx = pB->Building::getX();
                    const qint32 by = pB->Building::getY();
                    targetTile = {bx, by};
                    if (breakableBld)
                    {
                        const qint32 bw = std::max<qint32>(1, pB->getBuildingWidth());
                        const qint32 bh = std::max<qint32>(1, pB->getBuildingHeigth());
                        bool foundWeakSpot = false;
                        for (qint32 fy = by - bh + 1; fy <= by && !foundWeakSpot; ++fy)
                        {
                            for (qint32 fx = bx - bw + 1; fx <= bx && !foundWeakSpot; ++fx)
                            {
                                if (map.onMap(fx, fy) && pB->getIsAttackable(fx, fy))
                                {
                                    targetTile = {fx, fy};
                                    foundWeakSpot = true;
                                }
                            }
                        }
                    }
                }
                std::vector<TilePoint> hazardTiles;
                std::int32_t hazardDmgSteps = 0;
                bool hazardSingleTarget = true;
                bool hazardActiveE0 = false;
                MilliFunds directWeaponStake = 0;
                if (enemyOrNeutralBld)
                {
                    const qint32 bx = pB->Building::getX();
                    const qint32 by = pB->Building::getY();
                    spQmlVectorPoint pFields(pB->getActionTargetFields());
                    if (pFields.get() != nullptr && pFields->size() > 0)
                    {
                        const QPoint offset = pB->getActionTargetOffset();
                        for (const QPoint & pt : pFields->getVector())
                        {
                            const int tx = bx + offset.x() + pt.x();
                            const int ty = by + offset.y() + pt.y();
                            if (map.onMap(tx, ty))
                                hazardTiles.push_back(TilePoint{tx, ty});
                        }
                        const qreal rawDmg = pB->getDamage(pSampleFriendly);
                        const QStringList actions = pB->getActionList();
                        const QStringList allowedActions = map.getGameRules() != nullptr
                            ? map.getGameRules()->getAllowedActions()
                            : QStringList{};
                        bool anyWeaponAction = false;
                        bool anyFieldWeapon = false;
                        bool anyReadyE0 = false;
                        bool hadBannedWeaponAction = false;
                        const qint32 savedFire = pB->getFireCount();
                        for (const QString & actId : actions)
                        {
                            if (actId.isEmpty() || actId == QLatin1String(CoreAI::ACTION_BUILD_UNITS))
                                continue;
                            if (!allowedActions.isEmpty() && !allowedActions.contains(actId))
                            {
                                hadBannedWeaponAction = true;
                                continue;
                            }
                            spGameAction pProbe = MemoryManagement::create<GameAction>(actId, &map);
                            pProbe->setTarget(QPoint(bx, by));
                            if (!pProbe->isFinalStep() && pProbe->getStepInputType() == QStringLiteral("FIELD"))
                            {
                                // Single-target cannons reset fireCount to 1 at enemy startOfTurn, so they fire every E0.
                                anyWeaponAction = true;
                                anyFieldWeapon = true;
                                anyReadyE0 = (pB->getOwner() != nullptr);
                                break;
                            }
                            if (pProbe->isFinalStep())
                            {
                                anyWeaponAction = true;
                                if (pB->getOwner() != nullptr)
                                {
                                    // emptyField=true bypasses current-player ownership check so we can probe enemy fireCount rules.
                                    pB->setFireCount(1);
                                    const bool firesEveryTurn = pProbe->canBePerformed(actId, true, pB->getOwner());
                                    if (firesEveryTurn)
                                    {
                                        anyReadyE0 = true;
                                    }
                                    else
                                    {
                                        pB->setFireCount(savedFire + 1);
                                        if (pProbe->canBePerformed(actId, true, pB->getOwner()))
                                            anyReadyE0 = true;
                                    }
                                    pB->setFireCount(savedFire);
                                }
                            }
                        }
                        hazardSingleTarget = anyFieldWeapon || !anyWeaponAction;
                        const bool targetsUs = pB->getOwner() != nullptr ||
                            pB->getBuildingTargets() != GameEnums::BuildingTarget_Own;
                        if (rawDmg > 0.0 && targetsUs)
                        {
                            hazardDmgSteps = std::clamp<std::int32_t>(
                                static_cast<std::int32_t>(std::llround(rawDmg)), 1, UNIT_HP_STEPS);
                            hazardActiveE0 = anyWeaponAction
                                ? anyReadyE0
                                : (!hadBannedWeaponAction && savedFire > 0);
                            if (breakableBld && avgFriendlyCost > 0)
                            {
                                const std::int32_t effSteps = specialDestruction
                                    ? hazardDmgSteps
                                    : std::min(hazardDmgSteps, UNIT_HP_STEPS - 1);
                                const MilliFunds perShot = bookDamage(avgFriendlyCost, effSteps);
                                std::int32_t aoeScale = 1;
                                if (!hazardSingleTarget)
                                {
                                    std::int32_t friendlyInZone = 0;
                                    for (const TilePoint & ht : hazardTiles)
                                    {
                                        Terrain * pHt = map.getTerrain(ht.x, ht.y);
                                        if (Unit * pU = pHt != nullptr ? pHt->getUnit() : nullptr;
                                            pU != nullptr && pU->getOwner() != nullptr &&
                                            knowledge.relation(pU->getOwner()->getPlayerID()) == Relation::Own)
                                        {
                                            ++friendlyInZone;
                                        }
                                    }
                                    aoeScale = std::max<std::int32_t>(1, friendlyInZone);
                                }
                                const MilliFunds horizonVal = scalePaybackToRelevanceHorizon(
                                    perShot * aoeScale * horizonTurns, horizonTurns);
                                directWeaponStake = totalFriendlyCap > 0
                                    ? std::min(totalFriendlyCap, horizonVal)
                                    : horizonVal;
                            }
                        }
                        else if (rawDmg < 0.0 && breakableBld && pB->getOwner() != nullptr && avgEnemyCost > 0)
                        {
                            const std::int32_t healSteps = std::clamp<std::int32_t>(
                                static_cast<std::int32_t>(std::llround(-rawDmg)), 1, UNIT_HP_STEPS);
                            const MilliFunds perTurnHeal = bookDamage(avgEnemyCost, healSteps);
                            const MilliFunds scaledHeal = scalePaybackToRelevanceHorizon(
                                perTurnHeal * horizonTurns, horizonTurns);
                            directWeaponStake = std::min(
                                totalEnemyCap > 0 ? totalEnemyCap : scaledHeal,
                                scaledHeal);
                        }
                    }
                    if (breakableBld && pB->isProductionBuilding() && pB->getOwner() != nullptr)
                    {
                        const MilliFunds prodStake = scalePaybackToRelevanceHorizon(
                            toMilliFunds(std::max<qint32>(0, pB->getOwner()->calcIncome())) * horizonTurns,
                            horizonTurns);
                        directWeaponStake = std::max(directWeaponStake, prodStake);
                    }
                }
                if (!breakableTerrain && !breakableBld && !(hazardActiveE0 && hazardDmgSteps > 0 && !hazardTiles.empty()))
                    continue;
                BreakableTerrainTile bt;
                bt.tile = targetTile;
                const qint32 rawHp = breakableBld ? pB->getHp() : (breakableTerrain ? pT->getHp() : 0);
                if (rawHp > 0)
                {
                    const double realHp = std::min<double>(
                        UNIT_HP_STEPS,
                        static_cast<double>(rawHp) / TERRAIN_HP_PER_STEP);
                    bt.hpSteps = std::max<std::int32_t>(1, ceilHpSteps(realHp));
                }
                else
                {
                    bt.hpSteps = 0;
                }
                Interpreter * pInterp = Interpreter::getInstance();
                const QString terrainId = pT->getID();
                bt.opensPlasma = breakableTerrain && pInterp != nullptr &&
                    pInterp->exists(terrainId, QStringLiteral("getPlasmaFields"));
                bt.directWeaponStake = directWeaponStake;
                bt.hazardTiles = std::move(hazardTiles);
                bt.hazardDamageSteps = hazardDmgSteps;
                bt.hazardSingleTarget = hazardSingleTarget;
                bt.hazardActiveE0 = hazardActiveE0;
                if (breakableTerrain || breakableBld)
                {
                    if (!bt.opensPlasma || underlyingTilePassableForCapper(pT))
                        bt.openedTiles.push_back(bt.tile);
                }
                if (bt.opensPlasma)
                {
                    std::set<std::pair<int, int>> visited{{x, y}};
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const StepVector step = entryStep(dir);
                        const int nx = x + step.dx;
                        const int ny = y + step.dy;
                        if (!map.onMap(nx, ny))
                            continue;
                        const QJSValue linked = pInterp->doFunction(
                            terrainId, QStringLiteral("getPlasmaFields"),
                            QJSValueList{nx, ny, JsThis::getJsThis(&map)});
                        if (!linked.isArray())
                            continue;
                        const quint32 len = linked.property(QStringLiteral("length")).toUInt();
                        for (quint32 idx = 0; idx < len; ++idx)
                        {
                            const QPoint pt = linked.property(idx).toVariant().toPoint();
                            if (!map.onMap(pt.x(), pt.y()) || !visited.emplace(pt.x(), pt.y()).second)
                                continue;
                            Terrain * pN = map.getTerrain(pt.x(), pt.y());
                            if (pN != nullptr && underlyingTilePassableForCapper(pN))
                                bt.openedTiles.push_back(TilePoint{pt.x(), pt.y()});
                        }
                    }
                }
                terrain->breakableTerrains.push_back(std::move(bt));
            }
        }
        terrain->envWeapon = [live, &map, &knowledge](int actorKi, TilePoint targetTile) -> double {
            if (actorKi < 0 || actorKi >= static_cast<int>(knowledge.units().size()) ||
                !map.onMap(targetTile.x, targetTile.y))
                return 0.0;
            Unit * pU = live(actorKi);
            Terrain * pT = map.getTerrain(targetTile.x, targetTile.y);
            if (pU == nullptr || pT == nullptr)
                return 0.0;
            if (Building * pB = pT->getBuilding(); pB != nullptr && pB->getHp() > 0)
                return static_cast<double>(pU->getEnvironmentDamage(pB->getBuildingID()));
            if (pT->getHp() <= 0)
                return 0.0;
            return static_cast<double>(pU->getEnvironmentDamage(pT->getID()));
        };
        return terrain;
    }


    struct HeadquartersWatch
    {
        TilePoint home{INVALID_TILE}, away{INVALID_TILE};
        std::set<int> approaching;
        std::set<int> approachingTransports;
        std::set<int> directUnloadTransports;
        HeadquartersTransitTiles transit;
        std::vector<TilePoint> sites;
        int standing{NO_UNIT};
        HeadquartersTerrainTurn standingTerrain;
        std::vector<TilePoint> winningEnemyHqs;
        bool hasNoUnitsRule{false};
        bool noUnitsIgnoreWatermines{false};
        int unitsDominationThreshold{0};
        bool unitsDominationIgnoreWatermines{false};
        int ownNoUnitsStart{0};
        bool ownUnitsDomQualified{false};
        int ownUnitsDomStart{0};
        std::map<int, int> enemyNoUnitsStartBySeat;
        std::map<int, int> enemyUnitsDomStartBySeat;
        std::map<int, bool> enemyUnitsDomQualifiedBySeat;
        std::vector<std::uint8_t> isWatermine;
        int buildingLimit{0};
        bool buildingLimitTeamVictory{false};
        int ownBuildings{0};
        int maxEnemyBuildings{0};
        std::map<int, int> enemyBuildingsByKey;
        std::map<int, int> playerTeamById;
        int observerTeam{0};
        int killLimit{0};
        int ownKills{0};
        int maxEnemyKills{0};
        int coUnitLimit{0};
        int ownCoLost{0};
        int minEnemyCoLost{0};
        std::vector<std::uint8_t> isCoUnit;
        bool captureRaceFinalTurn{false};
        bool captureRaceTeamVictory{false};
        int captureRaceOwnBuildings{0};
        int captureRaceMaxEnemyBuildings{0};
        std::map<int, int> captureRaceEnemyBuildingsByKey;
        std::map<std::pair<int, int>, int> buildingOwnerByTile;
        bool turnLimitLossOnFinalTurn{false};
    };

    HeadquartersWatch headquartersWatch(GameMap &map, const BattlefieldKnowledge &knowledge,
                                        const CombatTerrain &terrain)
    {
        HeadquartersWatch watch;
        GameRules * rules = map.getGameRules();
        if (rules == nullptr)
            return watch;
        // Snapshot all non-HQ victory rules once per turn so search evaluation stays zero-JS and symmetric.
        Player * pObs = knowledge.observerId() >= 0 && knowledge.observerId() < map.getPlayerCount()
            ? map.getPlayer(knowledge.observerId()) : nullptr;
        watch.observerTeam = pObs != nullptr ? pObs->getTeam() : 0;
        for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
        {
            if (Player * pPl = map.getPlayer(pi); pPl != nullptr)
                watch.playerTeamById[pi] = pPl->getTeam();
        }
        watch.isWatermine.assign(terrain.units.size(), 0);
        for (std::size_t ki = 0; ki < terrain.units.size() && ki < knowledge.units().size(); ++ki)
        {
            if (knowledge.units()[ki].unitId == QLatin1String("WATERMINE"))
                watch.isWatermine[ki] = 1;
        }
        if (VictoryRule * pNoUnits = rules->getVictoryRule(QStringLiteral("VICTORYRULE_NOUNITS"));
            pNoUnits != nullptr && pObs != nullptr)
        {
            watch.hasNoUnitsRule = true;
            watch.noUnitsIgnoreWatermines = pNoUnits->getRuleValue(1) != 0;
            const auto countFor = [&](Player * pPl) -> int {
                int c = pPl->getUnitCount();
                if (watch.noUnitsIgnoreWatermines)
                    c -= pPl->getUnitCount(QStringLiteral("WATERMINE"));
                return std::max(0, c);
            };
            watch.ownNoUnitsStart = countFor(pObs);
            for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
            {
                Player * pOther = map.getPlayer(pi);
                if (pOther != nullptr && !pOther->getIsDefeated() && knowledge.relation(pi) == Relation::Enemy)
                    watch.enemyNoUnitsStartBySeat[pi] = countFor(pOther);
            }
        }
        if (VictoryRule * pDom = rules->getVictoryRule(QStringLiteral("VICTORYRULE_UNITSDOMINATION"));
            pDom != nullptr && pObs != nullptr)
        {
            watch.unitsDominationThreshold = std::max<qint32>(0, pDom->getRuleValue(0));
            watch.unitsDominationIgnoreWatermines = pDom->getRuleValue(1) != 0;
            const auto countFor = [&](Player * pPl) -> int {
                int c = pPl->getUnitCount();
                if (watch.unitsDominationIgnoreWatermines)
                    c -= pPl->getUnitCount(QStringLiteral("WATERMINE"));
                return std::max(0, c);
            };
            const auto qualifiedFor = [&](Player * pPl, int curCount) -> bool {
                if (watch.unitsDominationThreshold <= 0)
                    return false;
                if (auto * vars = pDom->getVariables(); vars != nullptr)
                {
                    if (auto * var = vars->getVariable(QStringLiteral("Active") + QString::number(pPl->getPlayerID()));
                        var != nullptr)
                    {
                        return var->readDataInt32() >= watch.unitsDominationThreshold;
                    }
                }
                return curCount >= watch.unitsDominationThreshold;
            };
            watch.ownUnitsDomStart = countFor(pObs);
            watch.ownUnitsDomQualified = qualifiedFor(pObs, watch.ownUnitsDomStart);
            for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
            {
                Player * pOther = map.getPlayer(pi);
                if (pOther != nullptr && !pOther->getIsDefeated() && knowledge.relation(pi) == Relation::Enemy)
                {
                    const int c = countFor(pOther);
                    watch.enemyUnitsDomStartBySeat[pi] = c;
                    watch.enemyUnitsDomQualifiedBySeat[pi] = qualifiedFor(pOther, c);
                }
            }
        }
        if (VictoryRule * pBld = rules->getVictoryRule(QStringLiteral("VICTORYRULE_BUILDINGLIMIT"));
            pBld != nullptr && pObs != nullptr)
        {
            watch.buildingLimit = std::max<qint32>(0, pBld->getRuleValue(0));
            watch.buildingLimitTeamVictory = pBld->getRuleValue(1) == 1;
            watch.ownBuildings = std::max<qint32>(0, pBld->getRuleProgress(0, pObs));
            for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
            {
                Player * pOther = map.getPlayer(pi);
                if (pOther != nullptr && !pOther->getIsDefeated() && knowledge.relation(pi) == Relation::Enemy)
                {
                    const int prog = std::max<int>(0, pBld->getRuleProgress(0, pOther));
                    watch.maxEnemyBuildings = std::max<int>(watch.maxEnemyBuildings, prog);
                    const int key = watch.buildingLimitTeamVictory ? pOther->getTeam() : pi;
                    watch.enemyBuildingsByKey[key] = std::max(watch.enemyBuildingsByKey[key], prog);
                }
            }
        }
        if (VictoryRule * pElim = rules->getVictoryRule(QStringLiteral("VICTORYRULE_ELIMINATION"));
            pElim != nullptr && pObs != nullptr)
        {
            watch.killLimit = std::max<qint32>(0, pElim->getRuleValue(0));
            watch.ownKills = std::max<qint32>(0, pElim->getRuleProgress(0, pObs));
            for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
            {
                Player * pOther = map.getPlayer(pi);
                if (pOther != nullptr && !pOther->getIsDefeated() && knowledge.relation(pi) == Relation::Enemy)
                    watch.maxEnemyKills = std::max<int>(watch.maxEnemyKills, pElim->getRuleProgress(0, pOther));
            }
        }
        if (VictoryRule * pCo = rules->getVictoryRule(QStringLiteral("VICTORYRULE_COUNITLOST"));
            pCo != nullptr && pObs != nullptr)
        {
            watch.coUnitLimit = std::max<qint32>(0, pCo->getRuleValue(0));
            watch.ownCoLost = std::max<qint32>(0, pCo->getRuleProgress(0, pObs));
            bool foundEnemy = false;
            for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
            {
                Player * pOther = map.getPlayer(pi);
                if (pOther != nullptr && !pOther->getIsDefeated() && knowledge.relation(pi) == Relation::Enemy)
                {
                    const int lost = std::max<int>(0, pCo->getRuleProgress(0, pOther));
                    watch.minEnemyCoLost = foundEnemy ? std::min(watch.minEnemyCoLost, lost) : lost;
                    foundEnemy = true;
                }
            }
            watch.isCoUnit.assign(terrain.units.size(), 0);
            for (std::size_t ki = 0; ki < terrain.units.size() && ki < knowledge.units().size(); ++ki)
            {
                const auto & ku = knowledge.units()[ki];
                if (!map.onMap(ku.x, ku.y)) continue;
                Unit * pU = map.getTerrain(ku.x, ku.y)->getUnit();
                if (pU != nullptr && pU->getUniqueID() == terrain.units[ki].engineUnitId &&
                    (pU->getUnitRank() == GameEnums::UnitRank_CO0 || pU->getUnitRank() == GameEnums::UnitRank_CO1))
                    watch.isCoUnit[ki] = 1;
            }
        }
        if (VictoryRule * pCapRace = rules->getVictoryRule(QStringLiteral("VICTORYRULE_TURNLIMIT_CAPTURE_RACE"));
            pCapRace != nullptr && pObs != nullptr)
        {
            const qint32 turnLimit = pCapRace->getRuleValue(0);
            if (turnLimit > 0 && map.getCurrentDay() >= turnLimit)
            {
                watch.captureRaceFinalTurn = true;
                watch.captureRaceTeamVictory = pCapRace->getRuleValue(1) == 1;
                watch.captureRaceOwnBuildings = std::max<qint32>(0, pCapRace->getRuleProgress(0, pObs));
                for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
                {
                    Player * pOther = map.getPlayer(pi);
                    if (pOther != nullptr && !pOther->getIsDefeated() && knowledge.relation(pi) == Relation::Enemy)
                    {
                        const int prog = std::max<int>(0, pCapRace->getRuleProgress(0, pOther));
                        watch.captureRaceMaxEnemyBuildings = std::max<int>(watch.captureRaceMaxEnemyBuildings, prog);
                        const int key = watch.captureRaceTeamVictory ? pOther->getTeam() : pi;
                        watch.captureRaceEnemyBuildingsByKey[key] =
                            std::max(watch.captureRaceEnemyBuildingsByKey[key], prog);
                    }
                }
            }
        }
        if (watch.buildingLimit > 0 || watch.captureRaceFinalTurn)
        {
            for (const auto & b : knowledge.buildings())
            {
                if (!map.onMap(b.x, b.y))
                    continue;
                Building * pB = map.getTerrain(b.x, b.y)->getBuilding();
                if (pB == nullptr)
                    continue;
                // Temporary non-producing repair pads do not count toward building-limit / capture-race victory.
                if (!pB->isProductionBuilding() && pB->getActionList().isEmpty() &&
                    pB->getBaseIncome() == 0 && !pB->getConstructionList().isEmpty() && pB->getVisionHide())
                    continue;
                watch.buildingOwnerByTile[{b.x, b.y}] = b.ownerId;
            }
        }
        if (VictoryRule * pTl = rules->getVictoryRule(QStringLiteral("VICTORYRULE_TURNLIMIT"));
            pTl != nullptr && pObs != nullptr)
        {
            const qint32 turnLimit = pTl->getRuleValue(0);
            const qint32 victoryTeam = pTl->getRuleValue(1);
            if (turnLimit > 0 && map.getCurrentDay() >= turnLimit && pObs->getTeam() != victoryTeam - 1)
                watch.turnLimitLossOnFinalTurn = true;
        }
        const bool hasNoHqRule = rules->hasVictoryRule(QStringLiteral("VICTORYRULE_NOHQ")) ||
            rules->hasVictoryRule(QStringLiteral("VICTORYRULE_1NOHQ_TOWN_REPLACE"));
        const bool hasFirstHqRule = rules->hasVictoryRule(QStringLiteral("VICTORYRULE_FIRSTHQ"));
        if (!hasNoHqRule && !hasFirstHqRule)
            return watch;
        int undefeatedEnemyPlayers = 0;
        int soleEnemyPlayerId = -1;
        for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
        {
            Player * pOther = map.getPlayer(pi);
            if (pOther != nullptr && !pOther->getIsDefeated() && knowledge.relation(pi) == Relation::Enemy)
            {
                ++undefeatedEnemyPlayers;
                soleEnemyPlayerId = pi;
            }
        }
        std::vector<TilePoint> own;
        std::map<int, std::vector<TilePoint>> enemyHqsByOwner;
        for (const auto &b : knowledge.buildings())
        {
            auto *site = map.getTerrain(b.x, b.y)->getBuilding();
            if (!site || !site->isHq())
                continue;
            watch.sites.push_back({b.x, b.y});
            if (knowledge.relation(b.ownerId) == Relation::Own)
                own.push_back({b.x, b.y});
            if (knowledge.relation(b.ownerId) == Relation::Enemy)
                enemyHqsByOwner[b.ownerId].push_back({b.x, b.y});
        }
        if (undefeatedEnemyPlayers == 1 && soleEnemyPlayerId >= 0)
        {
            const auto itSole = enemyHqsByOwner.find(soleEnemyPlayerId);
            if (itSole != enemyHqsByOwner.end())
            {
                if (hasFirstHqRule || itSole->second.size() == 1)
                    watch.winningEnemyHqs = itSole->second;
            }
        }
        if (watch.winningEnemyHqs.size() == 1)
            watch.away = watch.winningEnemyHqs.front();
        if (own.size() != 1)
            return watch;
        watch.home = own.front();
        for (int i = 0; i < static_cast<int>(terrain.units.size()); ++i)
        {
            const auto &pawn = terrain.units[i];
            if (!pawn.present || !pawn.enemy || !knowledge.units()[i].canCapture || pawn.grid < 0)
                continue;
            if (pawn.tile == watch.home)
                watch.standing = i;
            if (std::abs(pawn.tile.x - watch.home.x) + std::abs(pawn.tile.y - watch.home.y) > 2 * pawn.movement)
                continue;
            watch.approaching.insert(i);
            if (!pawn.ignoresCollision)
                addHeadquartersTransitTiles(watch.transit,terrain.grids[pawn.grid],pawn.tile,watch.home,pawn.movement);
        }
        // Track legally visible loaded enemy transports carrying a capper within 1 sail turn of own HQ (zero fog cheating).
        for (int trKi = 0; trKi < static_cast<int>(terrain.units.size()); ++trKi)
        {
            const auto & trPawn = terrain.units[static_cast<std::size_t>(trKi)];
            if (!trPawn.present || !trPawn.enemy || !trPawn.transportCapacity ||
                trPawn.loadedUnitCount <= 0 || trPawn.loadedCargoKis.empty() ||
                trPawn.movement <= 0 || trPawn.grid < 0 ||
                trPawn.grid >= static_cast<int>(terrain.grids.size()))
                continue;
            int maxCargoMove = 0;
            for (const int cKi : trPawn.loadedCargoKis)
            {
                if (cKi >= 0 && cKi < static_cast<int>(terrain.units.size()) &&
                    terrain.units[static_cast<std::size_t>(cKi)].capper &&
                    terrain.units[static_cast<std::size_t>(cKi)].movement > 0)
                {
                    maxCargoMove = std::max(maxCargoMove, terrain.units[static_cast<std::size_t>(cKi)].movement);
                }
            }
            if (maxCargoMove <= 0)
                continue;
            const int homeDist = std::abs(trPawn.tile.x - watch.home.x) + std::abs(trPawn.tile.y - watch.home.y);
            if (homeDist > trPawn.movement + maxCargoMove + 1)
                continue;
            const auto maskIt = terrain.transportUnloadTerrainMask.find(trKi);
            const std::vector<std::uint8_t> * unloadMask =
                maskIt != terrain.transportUnloadTerrainMask.end() ? &maskIt->second : nullptr;
            ActivationField trReach;
            trReach.build(terrain.grids[static_cast<std::size_t>(trPawn.grid)], trPawn.tile, trPawn.movement, 1, {});
            const int rad = maxCargoMove + 1;
            const int x0 = std::max(0, watch.home.x - rad);
            const int x1 = std::min(terrain.width - 1, watch.home.x + rad);
            const int y0 = std::max(0, watch.home.y - rad);
            const int y1 = std::min(terrain.height - 1, watch.home.y + rad);
            bool canThreaten = false;
            bool canDirectUnload = false;
            for (int y = y0; y <= y1 && !canDirectUnload; ++y)
            {
                for (int x = x0; x <= x1 && !canDirectUnload; ++x)
                {
                    const int trAct = trReach.activations(x, y);
                    if (trAct == UNREACHABLE || trAct > 1)
                        continue;
                    if (unloadMask != nullptr)
                    {
                        const std::size_t cIdx =
                            static_cast<std::size_t>(y) * static_cast<std::size_t>(terrain.width) +
                            static_cast<std::size_t>(x);
                        if (cIdx < unloadMask->size() && (*unloadMask)[cIdx] == 0)
                            continue;
                    }
                    const int dHome = std::abs(x - watch.home.x) + std::abs(y - watch.home.y);
                    if (dHome <= 1)
                    {
                        canThreaten = true;
                        canDirectUnload = true;
                    }
                    else if (dHome <= maxCargoMove + 1)
                    {
                        canThreaten = true;
                    }
                }
            }
            if (canThreaten)
            {
                watch.approachingTransports.insert(trKi);
                if (canDirectUnload)
                    watch.directUnloadTransports.insert(trKi);
            }
        }
        if(watch.standing!=NO_UNIT)
        {
            const auto &capper=knowledge.units()[watch.standing];
            const auto *siteTerrain=map.getTerrain(watch.home.x,watch.home.y);
            watch.standingTerrain={capper.ownerId<knowledge.observerId(),siteTerrain->getHasStartOfTurn()};
        }
        return watch;
    }

    // Immediate wins/losses outrank the short-range exposure warning and ordinary income.
    using CombatRank = std::tuple<TerminalClass, int, int, MilliFunds>;

    struct OpeningHeadquartersCapture
    {
        bool gained{}, won{};
    };

    OpeningHeadquartersCapture openingHeadquartersCapture(const HeadquartersWatch &watch,
        const MasterAssignmentProblem &problem,const PropertyStockField &field,const ReplyPassEvaluation &plan)
    {
        OpeningHeadquartersCapture result;
        for (const auto &actor : plan.actors)
        {
            const auto &c = problem.actors()[actor.actorSlot].candidates[actor.candidateIndex];
            const auto *part = singleComponentOf(c.source.bundle);
            if (part && part->kind == ComponentKind::Capture &&
                std::find(watch.sites.begin(), watch.sites.end(), c.destination) != watch.sites.end() &&
                field.actionCompletesCapture({actor.stockRow, c.destination, true}))
            {
                result.gained = true;
                if (c.destination == watch.away ||
                    std::find(watch.winningEnemyHqs.begin(), watch.winningEnemyHqs.end(), c.destination) !=
                        watch.winningEnemyHqs.end())
                    result.won = true;
            }
        }
        return result;
    }


    struct HqReachMemo
    {
        struct UnblockedKey
        {
            int gridIdx{-1};
            int sx{0};
            int sy{0};
            int movement{0};
            int maxActs{0};
            bool operator==(const UnblockedKey &) const = default;
        };
        struct UnblockedKeyHash
        {
            static constexpr std::size_t HASH_MIX = 0x9e3779b97f4a7c15ULL;
            static constexpr std::size_t HASH_SHIFT = 6;
            std::size_t operator()(const UnblockedKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.gridIdx) * HASH_MIX;
                h ^= static_cast<std::size_t>(k.sx) + HASH_MIX + (h << HASH_SHIFT) + (h >> 2);
                h ^= static_cast<std::size_t>(k.sy) + HASH_MIX + (h << HASH_SHIFT) + (h >> 2);
                h ^= static_cast<std::size_t>(k.movement) + HASH_MIX + (h << HASH_SHIFT) + (h >> 2);
                h ^= static_cast<std::size_t>(k.maxActs) + HASH_MIX + (h << HASH_SHIFT) + (h >> 2);
                return h;
            }
        };
        struct UnblockedEntry
        {
            int homeArrival{UNREACHABLE};
            std::vector<std::int8_t> activationsByCell;
        };

        int width{0};
        int height{0};
        TilePoint home{INVALID_TILE};
        std::vector<TilePoint> allGridTiles;
        std::vector<TilePoint> homeTargets;
        ActivationField reach;
        std::unordered_map<UnblockedKey, UnblockedEntry, UnblockedKeyHash> unblockedCache;
        std::vector<TilePoint> blockersBuf;
        std::vector<TilePoint> beforeCacheBuf;
        std::vector<std::uint8_t> spentBuf;
        std::vector<std::uint8_t> actorSeenBuf;

        HqReachMemo(int w, int h, TilePoint hqHome)
            : width(std::max(0, w)), height(std::max(0, h)), home(hqHome)
        {
            if (home != INVALID_TILE)
                homeTargets.push_back(home);
        }

        const UnblockedEntry & getUnblocked(int gridIdx, const MobilityCostGrid & grid,
                                            TilePoint start, int movement, int maxActs)
        {
            const UnblockedKey key{gridIdx, start.x, start.y, movement, maxActs};
            auto [it, fresh] = unblockedCache.try_emplace(key);
            if (!fresh)
                return it->second;
            if (allGridTiles.empty() && width > 0 && height > 0)
            {
                allGridTiles.reserve(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
                for (int y = 0; y < height; ++y)
                    for (int x = 0; x < width; ++x)
                        allGridTiles.push_back(TilePoint{x, y});
            }
            reach.build(grid, start, movement, maxActs, allGridTiles);
            UnblockedEntry & entry = it->second;
            entry.homeArrival = reach.activations(home.x, home.y);
            if (entry.homeArrival > 0)
            {
                entry.activationsByCell.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), -1);
                for (int y = 0; y < height; ++y)
                {
                    const std::size_t row = static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
                    for (int x = 0; x < width; ++x)
                    {
                        const int a = reach.activations(x, y);
                        if (a >= 0)
                            entry.activationsByCell[row + static_cast<std::size_t>(x)] = static_cast<std::int8_t>(a);
                    }
                }
            }
            return entry;
        }

        int arrivalWithBlockers(int gridIdx, const MobilityCostGrid & grid,
                                TilePoint start, int movement, int maxActs,
                                bool ignoresCollision, const std::vector<TilePoint> & blockers)
        {
            const UnblockedEntry & entry = getUnblocked(gridIdx, grid, start, movement, maxActs);
            if (entry.homeArrival <= 0 || ignoresCollision)
                return entry.homeArrival;
            bool anyBlockerOnPath = false;
            for (const TilePoint b : blockers)
            {
                if (b.x < 0 || b.y < 0 || b.x >= width || b.y >= height)
                    continue;
                const std::int8_t bAct = entry.activationsByCell[
                    static_cast<std::size_t>(b.y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(b.x)];
                if (bAct >= 0 && bAct <= entry.homeArrival)
                {
                    anyBlockerOnPath = true;
                    break;
                }
            }
            if (!anyBlockerOnPath)
                return entry.homeArrival;
            reach.build(grid.withBlockedTiles(blockers), start, movement, maxActs, homeTargets);
            return reach.activations(home.x, home.y);
        }
    };

    inline std::optional<CombatRank> unifiedHqRank(
        GameMap & map, const HeadquartersWatch & watch, const CombatTerrain & terrain,
        const BattlefieldKnowledge & knowledge, const MasterAssignmentProblem & problem,
        const PropertyStockField & field, const ReplyPassEvaluation & eval,
        HqReachMemo * reachMemo = nullptr, std::int64_t * workLeftOverride = nullptr)
    {
        const auto payHqWork = [&](std::int64_t cost) -> bool {
            if (workLeftOverride != nullptr)
            {
                if (*workLeftOverride < cost)
                    return false;
                *workLeftOverride -= cost;
                return true;
            }
            return terrain.pay(cost);
        };
        TerminalClass terminal = TerminalClass::Unresolved;
        int guard = NO_UNIT;
        const auto ownHQ = openingHeadquartersCapture(watch, problem, field, eval);
        const bool gainedHQ = ownHQ.gained;
        if (ownHQ.won)
            terminal = TerminalClass::ForcedWin;
        bool approaching = false;
        bool canEnterBeforeReturn = false;
        std::vector<std::uint8_t> ownedSpentEnemyActions;
        std::vector<std::uint8_t> & spentEnemyActions =
            reachMemo != nullptr ? reachMemo->spentBuf : ownedSpentEnemyActions;
        bool spentPopulated = false;
        const auto populateSpentEnemyActions = [&]() {
            if (spentPopulated)
                return;
            spentPopulated = true;
            spentEnemyActions.assign(terrain.units.size(), 0);
            if (eval.openingRecruitFight && eval.openingRecruitFight->shooter >= 0 &&
                eval.openingRecruitFight->shooter < static_cast<int>(spentEnemyActions.size()))
                spentEnemyActions[static_cast<std::size_t>(eval.openingRecruitFight->shooter)] = 1;
            for (const auto & shot : eval.shots)
            {
                if (shot.shooterIndex >= 0 && shot.shooterIndex < static_cast<int>(spentEnemyActions.size()))
                    spentEnemyActions[static_cast<std::size_t>(shot.shooterIndex)] = 1;
            }
            for (const auto & order : eval.encirclement.blockOrders)
            {
                if (order.unitIndex >= 0 && order.unitIndex < static_cast<int>(spentEnemyActions.size()))
                    spentEnemyActions[static_cast<std::size_t>(order.unitIndex)] = 1;
            }
            if (eval.enemyWaiting >= 0 && eval.enemyWaiting < static_cast<int>(spentEnemyActions.size()))
                spentEnemyActions[static_cast<std::size_t>(eval.enemyWaiting)] = 1;
        };

        if (!watch.approaching.empty() || !watch.approachingTransports.empty())
        {
            std::vector<TilePoint> ownedBlockers;
            std::vector<TilePoint> & blockers =
                reachMemo != nullptr ? reachMemo->blockersBuf : ownedBlockers;
            blockers.clear();
            blockers.reserve(eval.combatLocations.size());
            for (int i = 0; i < static_cast<int>(eval.combatLocations.size()); ++i)
            {
                const auto tileAt = eval.combatLocations[static_cast<std::size_t>(i)];
                if (tileAt == INVALID_TILE || terrain.units[static_cast<std::size_t>(i)].enemy)
                    continue;
                if (tileAt == watch.home)
                    guard = i;
                else
                    blockers.push_back(tileAt);
            }
            populateSpentEnemyActions();

            bool beforeCacheBuilt = false;
            std::vector<TilePoint> ownedBeforeCache;
            std::vector<TilePoint> & beforeCache =
                reachMemo != nullptr ? reachMemo->beforeCacheBuf : ownedBeforeCache;
            ActivationField localReach;
            const std::vector<TilePoint> localHomeTargets{watch.home};
            for (const int i : watch.approaching)
            {
                const auto & pawn = terrain.units[static_cast<std::size_t>(i)];
                const auto & unit = knowledge.units()[static_cast<std::size_t>(i)];
                const auto it = eval.enemyAfterOwn.find(i);
                const int hp = it == eval.enemyAfterOwn.end() ? unit.hpRounded : it->second;
                if (hp <= 0)
                    continue;
                const bool standing = pawn.tile == watch.home;
                const int rate = replyCaptureRate(unit.captureRate, unit.hpRounded - hp, false, unit.hpRounded);
                if (standing && !ownHQ.won &&
                    openingHqFinish(hp, rate, unit.capturePoints, field.capturePointsToCapture(),
                                    gainedHQ, watch.standingTerrain, false) == OpeningHqFinish::Unverified)
                {
                    constexpr int HQ_CAPTURE_LOSS_SECURITY = -3;
                    return CombatRank{TerminalClass::ForcedLoss, HQ_CAPTURE_LOSS_SECURITY, 0, 0};
                }
                if (!payHqWork(2LL * terrain.width * terrain.height))
                    return {};
                const auto & grid = terrain.grids[static_cast<std::size_t>(pawn.grid)];
                const auto position = eval.combatLocations[static_cast<std::size_t>(i)];
                const bool used = spentEnemyActions[static_cast<std::size_t>(i)] != 0;
                const TilePoint startTile = position == INVALID_TILE ? pawn.tile : position;
                const int maxActs = used ? 1 : 2;
                int arrival = UNREACHABLE;
                if (reachMemo != nullptr)
                {
                    arrival = reachMemo->arrivalWithBlockers(
                        pawn.grid, grid, startTile, pawn.movement, maxActs, pawn.ignoresCollision, blockers);
                }
                else
                {
                    localReach.build(pawn.ignoresCollision ? grid : grid.withBlockedTiles(blockers),
                                     startTile, pawn.movement, maxActs, localHomeTargets);
                    arrival = localReach.activations(watch.home.x, watch.home.y);
                }
                if (arrival > 0 && position != INVALID_TILE)
                {
                    approaching = true;
                    canEnterBeforeReturn |= !used && arrival == 1;
                }
                if (!standing && !ownHQ.won && guard == NO_UNIT &&
                    openingHqFinish(hp, rate, 0, field.capturePointsToCapture(), gainedHQ, {}, false) ==
                        OpeningHqFinish::Unverified)
                {
                    if (!beforeCacheBuilt)
                    {
                        beforeCacheBuilt = true;
                        beforeCache.clear();
                        std::vector<std::uint8_t> ownedActorSeen;
                        std::vector<std::uint8_t> & actorSeen =
                            reachMemo != nullptr ? reachMemo->actorSeenBuf : ownedActorSeen;
                        actorSeen.assign(terrain.units.size(), 0);
                        for (const auto & a : eval.actors)
                        {
                            const auto & actor = problem.actors()[static_cast<std::size_t>(a.actorSlot)];
                            const int ki = actor.knowledgeUnitIndex;
                            if (ki >= 0 && ki < static_cast<int>(actorSeen.size()))
                                actorSeen[static_cast<std::size_t>(ki)] = 1;
                            if (a.stepsAfterOwnActions > 0)
                                beforeCache.push_back(actor.candidates[static_cast<std::size_t>(a.candidateIndex)].destination);
                        }
                        for (int k = 0; k < static_cast<int>(terrain.units.size()); ++k)
                        {
                            if (terrain.units[static_cast<std::size_t>(k)].present &&
                                !terrain.units[static_cast<std::size_t>(k)].enemy &&
                                actorSeen[static_cast<std::size_t>(k)] == 0)
                                beforeCache.push_back(terrain.units[static_cast<std::size_t>(k)].tile);
                        }
                    }
                    if (std::ranges::find(beforeCache, watch.home) == beforeCache.end())
                    {
                        if (!payHqWork(2LL * terrain.width * terrain.height))
                            return {};
                        int beforeArrival = UNREACHABLE;
                        if (reachMemo != nullptr)
                        {
                            beforeArrival = reachMemo->arrivalWithBlockers(
                                pawn.grid, grid, pawn.tile, pawn.movement, 1, pawn.ignoresCollision, beforeCache);
                        }
                        else
                        {
                            localReach.build(pawn.ignoresCollision ? grid : grid.withBlockedTiles(beforeCache),
                                             pawn.tile, pawn.movement, 1, localHomeTargets);
                            beforeArrival = localReach.activations(watch.home.x, watch.home.y);
                        }
                        if (beforeArrival == 1)
                        {
                            constexpr int HQ_CAPTURE_LOSS_SECURITY = -3;
                            return CombatRank{TerminalClass::ForcedLoss, HQ_CAPTURE_LOSS_SECURITY, 0, 0};
                        }
                    }
                }
            }
            for (const int trKi : watch.approachingTransports)
            {
                if (trKi < 0 || trKi >= static_cast<int>(knowledge.units().size()))
                    continue;
                const auto & trUnit = knowledge.units()[static_cast<std::size_t>(trKi)];
                const auto it = eval.enemyAfterOwn.find(trKi);
                const int hp = it == eval.enemyAfterOwn.end() ? trUnit.hpRounded : it->second;
                if (hp <= 0)
                    continue;
                approaching = true;
                if (watch.directUnloadTransports.contains(trKi))
                    canEnterBeforeReturn = true;
            }
        }
        const bool needsCover = approaching && !gainedHQ;
        const int security = !needsCover || guard != NO_UNIT ? 0 : canEnterBeforeReturn ? -2 : -1;
        CombatRank rank{terminal, security, 0, 0};
        const bool needUnitTallies = watch.hasNoUnitsRule || watch.unitsDominationThreshold > 0 ||
            watch.killLimit > 0 || watch.coUnitLimit > 0;
        const bool needCaptureTallies = watch.buildingLimit > 0 || watch.captureRaceFinalTurn;
        if (std::get<0>(rank) == TerminalClass::Unresolved && (needUnitTallies || needCaptureTallies || watch.turnLimitLossOnFinalTurn))
        {
            int enemyInitial = 0;
            int enemyAlive = 0;
            int ownInitial = 0;
            int ownAlive = 0;
            int ownKilledNoUnits = 0;
            int ownKilledDom = 0;
            int enemyCoKilled = 0;
            int ownCoKilled = 0;
            std::map<int, int> enemyKilledNoUnitsBySeat;
            std::map<int, int> enemyKilledDomBySeat;
            int ownFinishedCaps = 0;
            int ownLostToEnemyCaps = 0;
            std::map<int, int> enemyCapDeltaBldByKey;
            std::map<int, int> enemyCapDeltaRaceByKey;
            const auto seatKeyFor = [&](int ownerId, bool teamMode) -> int {
                if (!teamMode)
                    return ownerId;
                const auto it = watch.playerTeamById.find(ownerId);
                return it != watch.playerTeamById.end() ? it->second : ownerId;
            };
            const auto isUnitWatermine = [&](int ki) -> bool {
                return ki >= 0 && static_cast<std::size_t>(ki) < watch.isWatermine.size() &&
                    watch.isWatermine[static_cast<std::size_t>(ki)] != 0;
            };
            if (needUnitTallies)
            {
                const bool pureNoUnitsRule = watch.hasNoUnitsRule && watch.unitsDominationThreshold == 0 &&
                    watch.killLimit == 0 && watch.coUnitLimit == 0 && !watch.noUnitsIgnoreWatermines &&
                    watch.enemyNoUnitsStartBySeat.size() <= 1;
                if (pureNoUnitsRule)
                {
                    for (const auto & actor : eval.actors)
                    {
                        const int ki = problem.actors()[static_cast<std::size_t>(actor.actorSlot)].knowledgeUnitIndex;
                        if (ki >= 0 && ki < static_cast<int>(terrain.units.size()))
                        {
                            ++ownInitial;
                            if (actor.stepsAfterReply > 0)
                                ++ownAlive;
                            else
                                ++ownKilledNoUnits;
                        }
                    }
                    if (ownAlive > 0)
                    {
                        for (int ki = 0; ki < static_cast<int>(terrain.units.size()); ++ki)
                        {
                            const auto & p = terrain.units[static_cast<std::size_t>(ki)];
                            if (!p.present || !p.enemy) continue;
                            ++enemyInitial;
                            int remSteps = ki < static_cast<int>(knowledge.units().size())
                                ? knowledge.units()[static_cast<std::size_t>(ki)].hpRounded
                                : ceilHpSteps(p.realHp >= 0.0 ? p.realHp : UNIT_HP_STEPS);
                            if (const auto itR = eval.enemyReplyHp.find(ki); itR != eval.enemyReplyHp.end())
                                remSteps = itR->second;
                            else if (const auto itO = eval.enemyAfterOwn.find(ki); itO != eval.enemyAfterOwn.end())
                                remSteps = itO->second;
                            if (remSteps > 0)
                            {
                                ++enemyAlive;
                                break;
                            }
                            if (ki < static_cast<int>(knowledge.units().size()))
                                ++enemyKilledNoUnitsBySeat[knowledge.units()[static_cast<std::size_t>(ki)].ownerId];
                        }
                    }
                }
                if (!pureNoUnitsRule || ownAlive == 0)
                {
                    ownInitial = 0;
                    ownAlive = 0;
                    ownKilledNoUnits = 0;
                    ownKilledDom = 0;
                    enemyKilledNoUnitsBySeat.clear();
                    enemyKilledDomBySeat.clear();
                    std::vector<std::uint8_t> seenActor(terrain.units.size(), 0);
                    for (const auto & actor : eval.actors)
                    {
                        const int ki = problem.actors()[static_cast<std::size_t>(actor.actorSlot)].knowledgeUnitIndex;
                        if (ki >= 0 && ki < static_cast<int>(seenActor.size()))
                        {
                            seenActor[static_cast<std::size_t>(ki)] = 1;
                            ++ownInitial;
                            if (actor.stepsAfterReply > 0)
                            {
                                ++ownAlive;
                            }
                            else
                            {
                                const bool wm = isUnitWatermine(ki);
                                if (!watch.noUnitsIgnoreWatermines || !wm)
                                    ++ownKilledNoUnits;
                                if (!watch.unitsDominationIgnoreWatermines || !wm)
                                    ++ownKilledDom;
                                if (ki < static_cast<int>(watch.isCoUnit.size()) && watch.isCoUnit[static_cast<std::size_t>(ki)] != 0)
                                    ++ownCoKilled;
                            }
                        }
                    }
                    for (int ki = 0; ki < static_cast<int>(terrain.units.size()); ++ki)
                    {
                        const auto & p = terrain.units[static_cast<std::size_t>(ki)];
                        if (!p.present) continue;
                        if (p.enemy)
                        {
                            ++enemyInitial;
                            int remSteps = ki < static_cast<int>(knowledge.units().size())
                                ? knowledge.units()[static_cast<std::size_t>(ki)].hpRounded
                                : ceilHpSteps(p.realHp >= 0.0 ? p.realHp : UNIT_HP_STEPS);
                            if (const auto itR = eval.enemyReplyHp.find(ki); itR != eval.enemyReplyHp.end())
                                remSteps = itR->second;
                            else if (const auto itO = eval.enemyAfterOwn.find(ki); itO != eval.enemyAfterOwn.end())
                                remSteps = itO->second;
                            if (remSteps > 0)
                            {
                                ++enemyAlive;
                            }
                            else
                            {
                                const bool wm = isUnitWatermine(ki);
                                const int eOwner = ki < static_cast<int>(knowledge.units().size())
                                    ? knowledge.units()[static_cast<std::size_t>(ki)].ownerId : -1;
                                if (!watch.noUnitsIgnoreWatermines || !wm)
                                    ++enemyKilledNoUnitsBySeat[eOwner];
                                if (!watch.unitsDominationIgnoreWatermines || !wm)
                                    ++enemyKilledDomBySeat[eOwner];
                                if (ki < static_cast<int>(watch.isCoUnit.size()) && watch.isCoUnit[static_cast<std::size_t>(ki)] != 0)
                                    ++enemyCoKilled;
                            }
                        }
                        else if (seenActor[static_cast<std::size_t>(ki)] == 0 &&
                                 ki < static_cast<int>(knowledge.units().size()) &&
                                 knowledge.units()[static_cast<std::size_t>(ki)].hpRounded > 0)
                        {
                            ++ownInitial;
                            bool alive = true;
                            if (const auto itOwn = eval.realAfterReply.find(ki); itOwn != eval.realAfterReply.end())
                                alive = ceilHpSteps(itOwn->second) > 0;
                            if (alive)
                            {
                                ++ownAlive;
                            }
                            else
                            {
                                const bool wm = isUnitWatermine(ki);
                                if (!watch.noUnitsIgnoreWatermines || !wm)
                                    ++ownKilledNoUnits;
                                if (!watch.unitsDominationIgnoreWatermines || !wm)
                                    ++ownKilledDom;
                                if (ki < static_cast<int>(watch.isCoUnit.size()) && watch.isCoUnit[static_cast<std::size_t>(ki)] != 0)
                                    ++ownCoKilled;
                            }
                        }
                        if (pureNoUnitsRule && enemyAlive > 0 && ownAlive > 0)
                            break;
                    }
                }
            }
            if (needCaptureTallies)
            {
                populateSpentEnemyActions();
                for (const auto & actor : eval.actors)
                {
                    const auto & cand = problem.actors()[static_cast<std::size_t>(actor.actorSlot)]
                        .candidates[static_cast<std::size_t>(actor.candidateIndex)];
                    if (cand.capture.has_value() && cand.capture->turnsUntilOwned <= 0)
                    {
                        const auto ownerIt = watch.buildingOwnerByTile.find({cand.destination.x, cand.destination.y});
                        if (ownerIt != watch.buildingOwnerByTile.end())
                        {
                            ++ownFinishedCaps;
                            const int prevOwner = ownerIt->second;
                            if (prevOwner >= 0 && knowledge.relation(prevOwner) == Relation::Enemy)
                            {
                                --enemyCapDeltaBldByKey[seatKeyFor(prevOwner, watch.buildingLimitTeamVictory)];
                                --enemyCapDeltaRaceByKey[seatKeyFor(prevOwner, watch.captureRaceTeamVictory)];
                            }
                        }
                    }
                }
                for (int ki = 0; ki < static_cast<int>(terrain.units.size()) && ki < static_cast<int>(knowledge.units().size()); ++ki)
                {
                    const auto & p = terrain.units[static_cast<std::size_t>(ki)];
                    const auto & ku = knowledge.units()[static_cast<std::size_t>(ki)];
                    if (!p.present || !p.enemy || !ku.canCapture || ku.capturePoints <= 0) continue;
                    if (spentEnemyActions[static_cast<std::size_t>(ki)] != 0) continue;
                    int remSteps = ku.hpRounded;
                    if (const auto itR = eval.enemyReplyHp.find(ki); itR != eval.enemyReplyHp.end())
                        remSteps = itR->second;
                    else if (const auto itO = eval.enemyAfterOwn.find(ki); itO != eval.enemyAfterOwn.end())
                        remSteps = itO->second;
                    const int effEnemyCapRate = remSteps > 0
                        ? replyCaptureRate(ku.captureRate, std::max(0, ku.hpRounded - remSteps), false, ku.hpRounded)
                        : 0;
                    if (remSteps > 0 && ku.capturePoints + effEnemyCapRate >= field.capturePointsToCapture())
                    {
                        const auto ownerIt = watch.buildingOwnerByTile.find({ku.x, ku.y});
                        if (ownerIt == watch.buildingOwnerByTile.end())
                            continue;
                        ++enemyCapDeltaBldByKey[seatKeyFor(ku.ownerId, watch.buildingLimitTeamVictory)];
                        ++enemyCapDeltaRaceByKey[seatKeyFor(ku.ownerId, watch.captureRaceTeamVictory)];
                        const int prevOwner = ownerIt->second;
                        if (prevOwner >= 0)
                        {
                            if (prevOwner == knowledge.observerId() ||
                                (watch.captureRaceTeamVictory && seatKeyFor(prevOwner, true) == watch.observerTeam))
                            {
                                ++ownLostToEnemyCaps;
                            }
                            else if (knowledge.relation(prevOwner) == Relation::Enemy && prevOwner != ku.ownerId)
                            {
                                --enemyCapDeltaBldByKey[seatKeyFor(prevOwner, watch.buildingLimitTeamVictory)];
                                --enemyCapDeltaRaceByKey[seatKeyFor(prevOwner, watch.captureRaceTeamVictory)];
                            }
                        }
                    }
                }
            }
            const int enemyKilled = std::max(0, enemyInitial - enemyAlive);
            const int ownKilled = std::max(0, ownInitial - ownAlive);
            bool wonByNoUnits = false;
            bool lostByNoUnits = false;
            if (watch.hasNoUnitsRule)
            {
                if (watch.ownNoUnitsStart > 0)
                    lostByNoUnits = (watch.ownNoUnitsStart - ownKilledNoUnits) <= 0;
                else
                    lostByNoUnits = ownInitial > 0 && ownAlive == 0;
                if (!watch.enemyNoUnitsStartBySeat.empty())
                {
                    bool allEnemiesEliminated = true;
                    bool anyEnemyQualified = false;
                    for (const auto & [seat, startCount] : watch.enemyNoUnitsStartBySeat)
                    {
                        if (startCount <= 0)
                            continue;
                        anyEnemyQualified = true;
                        const auto kIt = enemyKilledNoUnitsBySeat.find(seat);
                        const int killed = kIt != enemyKilledNoUnitsBySeat.end() ? kIt->second : 0;
                        if (startCount - killed > 0)
                        {
                            allEnemiesEliminated = false;
                            break;
                        }
                    }
                    wonByNoUnits = anyEnemyQualified && allEnemiesEliminated;
                }
                else
                {
                    wonByNoUnits = enemyInitial > 0 && enemyAlive == 0;
                }
            }
            bool wonByUnitsDom = false;
            bool lostByUnitsDom = false;
            if (watch.unitsDominationThreshold > 0)
            {
                lostByUnitsDom = watch.ownUnitsDomQualified &&
                    (watch.ownUnitsDomStart - ownKilledDom) < watch.unitsDominationThreshold;
                if (!watch.enemyUnitsDomStartBySeat.empty())
                {
                    bool allEnemiesDefeated = true;
                    bool anyEnemyDefeated = false;
                    for (const auto & [seat, startCount] : watch.enemyUnitsDomStartBySeat)
                    {
                        const auto qIt = watch.enemyUnitsDomQualifiedBySeat.find(seat);
                        const bool qual = qIt != watch.enemyUnitsDomQualifiedBySeat.end() && qIt->second;
                        const auto kIt = enemyKilledDomBySeat.find(seat);
                        const int killed = kIt != enemyKilledDomBySeat.end() ? kIt->second : 0;
                        const bool seatDefeated = qual && (startCount - killed) < watch.unitsDominationThreshold;
                        if (seatDefeated)
                            anyEnemyDefeated = true;
                        else
                            allEnemiesDefeated = false;
                    }
                    wonByUnitsDom = anyEnemyDefeated && allEnemiesDefeated;
                }
            }
            const bool wonByElim = watch.killLimit > 0 && (watch.ownKills + enemyKilled) >= watch.killLimit;
            const bool lostByElim = watch.killLimit > 0 && (watch.maxEnemyKills + ownKilled) >= watch.killLimit;
            const bool wonByCo = watch.coUnitLimit > 0 && enemyCoKilled > 0 &&
                (watch.minEnemyCoLost + enemyCoKilled) >= watch.coUnitLimit;
            const bool lostByCo = watch.coUnitLimit > 0 && ownCoKilled > 0 &&
                (watch.ownCoLost + ownCoKilled) >= watch.coUnitLimit;
            const bool wonByBld = watch.buildingLimit > 0 && (watch.ownBuildings + ownFinishedCaps) >= watch.buildingLimit;
            bool lostByBld = false;
            if (watch.buildingLimit > 0)
            {
                for (const auto & [key, baseBld] : watch.enemyBuildingsByKey)
                {
                    const auto dIt = enemyCapDeltaBldByKey.find(key);
                    const int delta = dIt != enemyCapDeltaBldByKey.end() ? dIt->second : 0;
                    if (baseBld + delta >= watch.buildingLimit)
                    {
                        lostByBld = true;
                        break;
                    }
                }
            }
            bool wonByCapRace = false;
            bool lostByCapRace = false;
            if (watch.captureRaceFinalTurn)
            {
                const int ownRaceTotal = watch.captureRaceOwnBuildings + ownFinishedCaps - ownLostToEnemyCaps;
                int maxEnemyRaceTotal = 0;
                for (const auto & [key, baseBld] : watch.captureRaceEnemyBuildingsByKey)
                {
                    const auto dIt = enemyCapDeltaRaceByKey.find(key);
                    const int delta = dIt != enemyCapDeltaRaceByKey.end() ? dIt->second : 0;
                    maxEnemyRaceTotal = std::max(maxEnemyRaceTotal, baseBld + delta);
                }
                wonByCapRace = ownRaceTotal > maxEnemyRaceTotal;
                lostByCapRace = ownRaceTotal < maxEnemyRaceTotal;
            }
            if (wonByNoUnits || wonByUnitsDom || wonByElim || wonByCo || wonByBld || wonByCapRace)
                std::get<0>(rank) = TerminalClass::ForcedWin;
            else if (lostByNoUnits || lostByUnitsDom || lostByElim || lostByCo || lostByBld || lostByCapRace ||
                     watch.turnLimitLossOnFinalTurn)
                std::get<0>(rank) = TerminalClass::ForcedLoss;
        }
        return rank;
    }

    inline QJsonObject unifiedScoreToJson(const UnifiedTeamScore & s)
    {
        return QJsonObject{
            {"valid", s.valid},
            {"terminalClass", int(std::get<0>(s.worstHqRank))},
            {"worstEconomicValue", qint64(s.worstEconomicValue)},
            {"geodesicProgress", qint64(s.geodesicProgress)},
            {"realizedMaterial", qint64(s.realizedMaterial)},
            {"postReplyStock", qint64(s.postReplyStock)},
            {"forwardCoverage", qint64(s.forwardCoverage)},
            {"enemyDenial", qint64(s.enemyDenial)},
            {"ownCaptureRisk", qint64(s.ownCaptureRisk)},
            {"factoryValue", qint64(s.factoryValue)},
            {"transportValue", qint64(s.transportValue)}};
    }


    using Cell = std::pair<int,int>;

    // A capacity is a count of legal purchases sharing one treasury. It is a
    // search/diagnostic fact, never an amount to add to the economic score.
    struct PurchaseWindow
    {
        std::vector<std::pair<MilliFunds,Cell>> sitesByCost;
        MilliFunds treasury{};
        int unitSlots{};

        template<class Occupied>
        int affordable(Occupied occupied, int available) const
        {
            MilliFunds funds=treasury;
            int builds=0;
            for (const auto &[cost,site]:sitesByCost)
            {
                if (builds>=available || cost>funds) break;
                if (occupied(site)) continue;
                funds-=cost;
                ++builds;
            }
            return builds;
        }
    };

    struct PurchaseBoundary
    {
        std::set<Cell> occupied;
        int available{};
        std::vector<std::pair<int,TilePoint>> defenders;
    };

    PurchaseBoundary purchaseBoundary(const MasterAssignmentProblem &problem, const CombatTerrain &terrain,
                                      const ReplyPassEvaluation &team, int available)
    {
        PurchaseBoundary result{{},available};
        std::vector<bool> acted(terrain.units.size());
        for (const auto &actor:team.actors)
        {
            const auto & member = problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            acted[member.knowledgeUnitIndex]=true;
            if (actor.stepsAfterOwnActions>0)
            {
                const auto at = member.candidates[static_cast<std::size_t>(actor.candidateIndex)].destination;
                result.occupied.emplace(at.x,at.y);
                result.defenders.emplace_back(member.knowledgeUnitIndex,at);
            }
            else if (result.available<std::numeric_limits<int>::max()) ++result.available;
        }
        for (int i=0;i<static_cast<int>(terrain.units.size());++i)
        {
            const auto &unit=terrain.units[i];
            if (!unit.present || acted[i]) continue;
            const auto hp=team.enemyAfterOwn.find(i);
            if (hp!=team.enemyAfterOwn.end() && hp->second<=0) continue;
            result.occupied.emplace(unit.tile.x,unit.tile.y);
            if (!unit.enemy) result.defenders.emplace_back(i,unit.tile);
        }
        return result;
    }

    struct FastBuildSlots
    {
        static constexpr std::size_t INLINE_SITE_CAP = 64;

        const MasterAssignmentProblem * problem{nullptr};
        const CombatTerrain * terrain{nullptr};
        const PurchaseWindow * window{nullptr};
        int width{0};
        int height{0};
        bool useFallback{false};
        std::vector<std::int16_t> siteIndexAtGrid;
        std::vector<std::pair<int, std::int16_t>> nonActorUnitsOnSites;

        FastBuildSlots(const MasterAssignmentProblem & prob, const CombatTerrain & terr, const PurchaseWindow & win)
            : problem(&prob), terrain(&terr), window(&win), width(std::max(0, terr.width)), height(std::max(0, terr.height))
        {
            if (win.sitesByCost.empty() || win.treasury < win.sitesByCost.front().first)
                return;
            if (width <= 0 || height <= 0 ||
                win.sitesByCost.size() > static_cast<std::size_t>(std::numeric_limits<std::int16_t>::max()))
            {
                useFallback = true;
                return;
            }
            siteIndexAtGrid.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), -1);
            for (std::size_t k = 0; k < win.sitesByCost.size(); ++k)
            {
                const Cell site = win.sitesByCost[k].second;
                if (site.first < 0 || site.second < 0 || site.first >= width || site.second >= height)
                {
                    useFallback = true;
                    return;
                }
                const std::size_t ci = static_cast<std::size_t>(site.second) * static_cast<std::size_t>(width) +
                    static_cast<std::size_t>(site.first);
                if (siteIndexAtGrid[ci] >= 0)
                {
                    useFallback = true;
                    return;
                }
                siteIndexAtGrid[ci] = static_cast<std::int16_t>(k);
            }
            std::vector<std::uint8_t> isActorKi(terr.units.size(), 0);
            for (const auto & member : prob.actors())
            {
                if (member.knowledgeUnitIndex >= 0 && member.knowledgeUnitIndex < static_cast<int>(isActorKi.size()))
                    isActorKi[static_cast<std::size_t>(member.knowledgeUnitIndex)] = 1;
            }
            for (int i = 0; i < static_cast<int>(terr.units.size()); ++i)
            {
                const auto & unit = terr.units[static_cast<std::size_t>(i)];
                if (!unit.present || isActorKi[static_cast<std::size_t>(i)] != 0)
                    continue;
                if (unit.tile.x < 0 || unit.tile.y < 0 || unit.tile.x >= width || unit.tile.y >= height)
                    continue;
                const std::size_t ci = static_cast<std::size_t>(unit.tile.y) * static_cast<std::size_t>(width) +
                    static_cast<std::size_t>(unit.tile.x);
                if (siteIndexAtGrid[ci] >= 0)
                    nonActorUnitsOnSites.emplace_back(i, siteIndexAtGrid[ci]);
            }
        }

        int count(const ReplyPassEvaluation & eval) const
        {
            if (window->sitesByCost.empty() || window->treasury < window->sitesByCost.front().first)
                return 0;
            if (useFallback || eval.actors.size() != problem->actors().size())
            {
                const auto at = purchaseBoundary(*problem, *terrain, eval, window->unitSlots);
                return window->affordable([&](Cell c) { return at.occupied.contains(c); }, at.available);
            }
            const std::size_t siteCount = window->sitesByCost.size();
            std::array<std::uint8_t, INLINE_SITE_CAP> stackOcc{};
            std::vector<std::uint8_t> heapOcc;
            std::uint8_t * occ = stackOcc.data();
            if (siteCount > INLINE_SITE_CAP)
            {
                heapOcc.assign(siteCount, 0);
                occ = heapOcc.data();
            }
            int available = window->unitSlots;
            for (const auto & actor : eval.actors)
            {
                if (actor.stepsAfterOwnActions > 0)
                {
                    const TilePoint at = problem->actors()[static_cast<std::size_t>(actor.actorSlot)]
                        .candidates[static_cast<std::size_t>(actor.candidateIndex)].destination;
                    if (at.x >= 0 && at.y >= 0 && at.x < width && at.y < height)
                    {
                        const std::int16_t sIdx = siteIndexAtGrid[static_cast<std::size_t>(at.y) * static_cast<std::size_t>(width) +
                            static_cast<std::size_t>(at.x)];
                        if (sIdx >= 0)
                            occ[static_cast<std::size_t>(sIdx)] = 1;
                    }
                }
                else if (available < std::numeric_limits<int>::max())
                {
                    ++available;
                }
            }
            for (const auto & [uIdx, sIdx] : nonActorUnitsOnSites)
            {
                if (occ[static_cast<std::size_t>(sIdx)] != 0)
                    continue;
                const auto hp = eval.enemyAfterOwn.find(uIdx);
                if (hp != eval.enemyAfterOwn.end() && hp->second <= 0)
                    continue;
                occ[static_cast<std::size_t>(sIdx)] = 1;
            }
            MilliFunds funds = window->treasury;
            int builds = 0;
            for (std::size_t k = 0; k < siteCount; ++k)
            {
                const MilliFunds cost = window->sitesByCost[k].first;
                if (builds >= available || cost > funds)
                    break;
                if (occ[k] != 0)
                    continue;
                funds -= cost;
                ++builds;
            }
            return builds;
        }
    };

    // A gun cannot remove a screen and move through it on the same activation.
    // Keep blockers that no OTHER living, loaded hostile could even hit this
    // turn. A merely possible supporting hit is treated as a possible clearance.

    bool publish(const MasterPlanHandoff &handoff, const ReplyPassEvaluation &replay, int changed,
                 const ReplyPassEvaluation &reference, AssignmentResult &assignment)
    {
        if (!masterPlanEquivalent(handoff.problem, reference.replay.plan, reference.replay.ordering.order,
                                  assignment.plan, assignment.executionOrder))
            return false;
        AssignmentResult next = assignment;
        for (const auto &actor : replay.actors)
        {
            auto it = std::find_if(next.selections.begin(), next.selections.end(),
                                   [&](const auto &s) { return s.engineUnitId == actor.engineUnitId; });
            if (it == next.selections.end() || it->candidateIndex != handoff.choices[actor.actorSlot])
                return false;
            it->candidateIndex = actor.candidateIndex;
            it->actionIndex = actor.actionIndex;
            it->seatedValue = replay.replay.seatedValues[actor.actorSlot];
            if (actor.actorSlot == changed || actor.candidateIndex != handoff.choices[actor.actorSlot])
                it->phase = AssignmentResult::SelectionPhase::Master;
            it->completeValues.clear();
        }
        next.plan = replay.replay.plan;
        next.executionOrder = replay.replay.ordering.order;
        assignment = std::move(next);
        return true;
    }

    QJsonObject buildPhysicalTeamJson(const DecisionTraceIdentity &identity, const MasterAssignmentProblem &problem,
                                      int horizonTurns, const ReplyPassEvaluation &team, CombatFireOrder fire,
                                      const QJsonObject &receipt)
    {
        QJsonArray orders, execution;
        for (const auto &a : team.actors)
        {
            const auto &candidate = problem.actors()[a.actorSlot].candidates[a.candidateIndex];
            const auto &action = team.replay.plan.action(a.actionIndex);
            QJsonArray path;
            for (const auto &at : action.path)
                path.append(tile(at));
            QJsonObject shot;
            if (a.ownShot.target != NO_UNIT)
                shot = {{"actorHp", a.ownShot.attackerAfter}, {"targetHp", a.ownShot.targetAfter}};
            orders.append(QJsonObject{{"combatAfter", shot}, {"slot", a.actorSlot}, {"unit", a.engineUnitId},
                {"candidate", a.candidateIndex}, {"kind", int(candidate.actionKind)}, {"action", action.actionId},
                {"from", tile(candidate.origin)}, {"to", tile(action.destination)}, {"target", tile(action.target)},
                {"targetUnit", action.targetUnitId}, {"path", path}, {"actionIndex", a.actionIndex}});
        }
        for (int i : team.replay.ordering.order)
            execution.append(i);
        return QJsonObject{{"day", identity.day}, {"player", identity.playerId},
            {"planSequence", static_cast<qint64>(identity.planSequence)}, {"horizon", horizonTurns},
            {"orders", orders}, {"executionOrder", execution}, {"fireOrder", QJsonArray{fire.first, fire.second}},
            {"purchaseBoundary", receipt.value("purchaseBoundary")}};
    }

    // Order stealth spotters before reachable killers so mid-turn reveal replans run with killers still unmoved.
    void applyStealthSpotterOrdering(const MasterAssignmentProblem &problem,
                                     const CombatTerrain &local,
                                     ReplyPassEvaluation &team)
    {
        if (local.rememberedStealthEnemies.empty() || !team.replay.valid() || !team.replay.complete())
            return;
        for (const auto & re : local.rememberedStealthEnemies)
        {
            if (re.beliefTiles.empty())
                continue;
            struct SpotterInfo
            {
                std::int32_t actionIndex{NO_ACTION};
                std::vector<TilePoint> covered;
            };
            std::vector<SpotterInfo> spotters;
            struct KillerInfo
            {
                std::int32_t actionIndex{NO_ACTION};
                TilePoint origin{INVALID_TILE};
                std::int32_t reach{0};
            };
            std::vector<KillerInfo> killers;
            for (const auto & actor : team.actors)
            {
                if (actor.actorSlot < 0 || actor.actorSlot >= static_cast<int>(problem.actors().size()))
                    continue;
                const auto & member = problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                if (actor.candidateIndex < 0 || actor.candidateIndex >= static_cast<int>(member.candidates.size()))
                    continue;
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                std::vector<TilePoint> covered;
                for (const TilePoint bt : re.beliefTiles)
                {
                    if (manhattanDistance(cand.destination, bt) <= 1)
                        covered.push_back(bt);
                }
                if (!covered.empty())
                    spotters.push_back({actor.actionIndex, std::move(covered)});
                const int ki = member.knowledgeUnitIndex;
                if (ki >= 0 && static_cast<std::size_t>(ki) < re.friendlyBaseDamage.size() &&
                    re.friendlyBaseDamage[static_cast<std::size_t>(ki)] > 0.0 &&
                    static_cast<std::size_t>(ki) < local.units.size())
                {
                    const auto & kp = local.units[static_cast<std::size_t>(ki)];
                    // Lower-bound Manhattan reach (movement + direct range) for killer standby eligibility.
                    const std::int32_t reach = std::max<std::int32_t>(1, kp.movement) + 1;
                    killers.push_back({actor.actionIndex, cand.origin, reach});
                }
            }
            if (spotters.empty() || killers.empty())
                continue;
            for (const auto & sp : spotters)
            {
                for (const auto & kl : killers)
                {
                    if (sp.actionIndex == kl.actionIndex)
                        continue;
                    bool killerCanReach = false;
                    for (const TilePoint bt : sp.covered)
                    {
                        if (manhattanDistance(kl.origin, bt) <= kl.reach)
                        {
                            killerCanReach = true;
                            break;
                        }
                    }
                    if (!killerCanReach || team.replay.plan.hasEdge(sp.actionIndex, kl.actionIndex))
                        continue;
                    TurnPlan trial = team.replay.plan;
                    if (trial.addEdge(sp.actionIndex, kl.actionIndex, PlanEdgeKind::Coverage))
                    {
                        const auto ord = trial.executionOrder();
                        if (ord.cycleMembers.empty() && ord.blockedByCycle.empty())
                        {
                            team.replay.plan = std::move(trial);
                            team.replay.ordering = ord;
                        }
                    }
                }
            }
        }
    }

} // namespace

namespace Coordinator
{
    namespace
    {
        static constexpr std::int64_t UNIFIED_FULL_SEARCH_WORK_BUDGET = 1'000'000'000;

        std::size_t countOwnedLiveUnits(const BattlefieldKnowledge & knowledge)
        {
            std::size_t ownedUnits = 0;
            for (const auto & u : knowledge.units())
            {
                if (knowledge.relation(u.ownerId) == Relation::Own && u.hpRounded > 0)
                    ++ownedUnits;
            }
            return ownedUnits;
        }

        std::int64_t unifiedDynamicWorkBudget(std::size_t ownedUnits, std::size_t actorCount,
                                              std::int64_t replayTariff, std::int64_t allowance)
        {
            const std::size_t effectiveCount = std::max(ownedUnits, actorCount);
            const std::int64_t evalScaledWork =
                replayTariff * static_cast<std::int64_t>(unifiedDynamicEvalBudget(static_cast<int>(effectiveCount)));
            return std::max({std::max<std::int64_t>(allowance, 0), UNIFIED_FULL_SEARCH_WORK_BUDGET, evalScaledWork});
        }

        void installUnifiedPhysicalTeam(const DecisionTraceIdentity & identity,
                                        const MasterAssignmentProblem & problem,
                                        const CombatTerrain & local,
                                        std::int32_t horizonTurns,
                                        const ReplyPassEvaluation & finalTeam,
                                        const PurchaseWindow & purchaseWindow,
                                        const UnifiedTeamSearchResult & search,
                                        AssignmentResult & nextAssignment,
                                        AssignmentResult & assignment,
                                        QJsonObject & unifiedReceipt,
                                        QJsonObject & result)
        {
            const auto at = purchaseBoundary(problem, local, finalTeam, purchaseWindow.unitSlots);
            const auto count = purchaseWindow.affordable(
                [&](Cell c) { return at.occupied.contains(c); }, at.available);
            QJsonArray available;
            for (const auto & [cost, site] : purchaseWindow.sitesByCost)
                if (cost <= purchaseWindow.treasury && !at.occupied.contains(site))
                    available.append(QJsonArray{site.first, site.second});
            if (count == 0)
                available = {};
            const QJsonObject boundaryReceipt{{"purchaseBoundary", QJsonObject{
                {"openAffordableSites", available},
                {"spendableFunds", qint64(purchaseWindow.treasury)},
                {"affordableBuildSlots", count}}}};
            const CombatFireOrder primaryFireOrder = search.bestFireOrders.empty()
                ? CombatFireOrder{}
                : search.bestFireOrders.front();
            const auto physicalTeam = buildPhysicalTeamJson(
                identity, problem, horizonTurns, finalTeam, primaryFireOrder, boundaryReceipt);
            assignment = std::move(nextAssignment);
            QJsonArray chosen;
            for (int c : search.bestTeam)
                chosen.append(c);
            unifiedReceipt["status"] = "OPEN_TACTICAL_REFINEMENT";
            unifiedReceipt["selectedPhysicalTeam"] = physicalTeam;
            result["openTacticalHearing"] = unifiedReceipt;
            result["installed"] = true;
            result["status"] = "OPEN_TACTICAL_REFINEMENT";
            result["choices"] = chosen;
            result["executionOrder"] = physicalTeam["executionOrder"];
        }
    }

    QJsonObject planUnifiedTurn(const DecisionTraceIdentity &identity, GameMap &map,
                                const BattlefieldKnowledge &knowledge, MobilityFieldCache &mobility,
                                const MasterPlanHandoff &handoff, const ReplyBoard &initialBoard,
                                const PropertyStockField &field, AssignmentResult &assignment,
                                std::span<const PropertyFacts> properties,
                                std::int64_t allowance,
                                ReplyFactsBuilder *replyFacts,
                                std::optional<quint32> turnLuckNonce,
                                std::span<const RememberedStealthEnemy> rememberedStealth)
    {
        QJsonObject result{{"schema", 1},
                           {"day", identity.day},
                           {"player", identity.playerId},
                           {"planSequence", static_cast<qint64>(identity.planSequence)},
                           {"horizon", identity.horizonTurns},
                           {"acting", true},
                           {"status", "NO_HANDOFF"},
                           {"installed", false},
                           {"planSource", "open_tactical"}};
        const auto & problem = handoff.problem;
        MobilityFieldCache::ScopedFreeze mobilityFreeze(mobility, map);
        const char * profilePath = std::getenv("COW_UNIFIED_PROFILE");
        const bool profileEnabled = profilePath != nullptr && profilePath[0] != '\0';
        using ProfileClock = std::chrono::steady_clock;
        static constexpr double PROFILE_NS_TO_MS = 1'000'000.0;
        double profTerrainMs = 0.0;
        double profProdMs = 0.0;
        double profRefMs = 0.0;
        double profSearchMs = 0.0;
        double profFinalMs = 0.0;
        ProfileClock::time_point profPhaseStart;
        const auto flushPlanProfile = qScopeGuard([&]() {
            if (!profileEnabled)
                return;
            if (std::FILE * f = std::fopen(profilePath, "a"))
            {
                std::fprintf(f, "plan_terrain=%.1f plan_prod=%.1f plan_ref=%.1f plan_search=%.1f plan_final=%.1f\n",
                             profTerrainMs, profProdMs, profRefMs, profSearchMs, profFinalMs);
                std::fclose(f);
            }
        });
        if (profileEnabled)
            profPhaseStart = ProfileClock::now();
        std::int64_t geometry = std::max<std::int64_t>(UNIFIED_SEARCH_WORK_BUDGET, allowance);
        auto terrain = combatTerrain(map, knowledge, mobility, geometry, turnLuckNonce, rememberedStealth);
        if (!terrain)
        {
            if (profileEnabled)
                profTerrainMs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    ProfileClock::now() - profPhaseStart).count() / PROFILE_NS_TO_MS;
            result["status"] = "TERRAIN_UNAVAILABLE";
            return result;
        }
        auto local = std::make_shared<CombatTerrain>(*terrain);
        local->policy = TacticalReply::Economic;
        local->replyTarget = NO_UNIT;
        local->openingRecruitTarget = nullptr;
        local->orderedOpening = nullptr;
        local->friendlyBirthSites.clear();
        local->containFrom = INVALID_TILE;
        local->containShooter = NO_UNIT;
        const auto hq = headquartersWatch(map, knowledge, *local);
        local->guardedHQ = hq.home;
        local->workLeft = &geometry;
        if (replyFacts != nullptr)
        {
            for (int i = 0; i < static_cast<int>(knowledge.units().size()); ++i)
            {
                const auto & known = knowledge.units()[static_cast<std::size_t>(i)];
                const Relation rel = knowledge.relation(known.ownerId);
                if ((rel != Relation::Own && rel != Relation::Allied) ||
                    known.carrier != KnownUnit::NO_CARRIER || known.hpRounded <= 0)
                    continue;
                if (rel == Relation::Own && std::ranges::any_of(problem.actors(), [&](const MasterActor & m) {
                        return m.knowledgeUnitIndex == i;
                    }))
                    continue;
                const auto & pawn = local->units[static_cast<std::size_t>(i)];
                Unit * live = pawn.present && map.getTerrain(known.x, known.y) != nullptr
                    ? map.getTerrain(known.x, known.y)->getUnit() : nullptr;
                if (live == nullptr || live->getUniqueID() != pawn.engineUnitId)
                    continue;
                const auto facts = replyFacts->factsFor(i, *live, pawn.tile);
                if (!facts || !facts->tile || facts->tile->shooters.size() != facts->shots.size())
                    continue;
                // Cargo capital is booked on lethal kill only inside replypassevaluation via pawn.loadedCargoCost.
                local->observedDefenders.push_back(
                    {i, pawn.engineUnitId, pawn.tile, pawn.replacementCost, facts,
                     rel == Relation::Own ? field.ourRowOf(i) : NO_STOCK_ROW});
            }
        }
        ReplyBoard actingBoard = initialBoard;
        actingBoard.combat = local;
        if (profileEnabled)
        {
            const auto now = ProfileClock::now();
            profTerrainMs = std::chrono::duration_cast<std::chrono::nanoseconds>(now - profPhaseStart).count() /
                PROFILE_NS_TO_MS;
            profPhaseStart = now;
        }

        PurchaseWindow purchaseWindow;
        std::optional<UnifiedProductionModel> prodModel;
        if (Player * pObserver = map.getPlayer(knowledge.observerId()))
        {
            const int limit = map.getGameRules() != nullptr ? map.getGameRules()->getUnitLimit() : 0;
            purchaseWindow.unitSlots = limit > 0
                ? std::max(0, limit - pObserver->getUnitCount())
                : std::numeric_limits<int>::max();
            purchaseWindow.treasury = toMilliFunds(std::max<qint32>(0, pObserver->getFunds()));
            DamageOracle prodOracle(map);
            prodModel = buildLiveUnifiedProductionModel(
                map, *pObserver, knowledge, mobility, prodOracle, properties, field, true, rememberedStealth);
            if (prodModel && prodModel->valid())
            {
                for (const auto & site : prodModel->input().sites)
                {
                    if (site.owner != OwnerSign::Ours)
                        continue;
                    MilliFunds minCost = std::numeric_limits<MilliFunds>::max();
                    for (const int tIdx : site.buildableTemplateIndices)
                    {
                        if (tIdx >= 0 && tIdx < static_cast<int>(prodModel->input().templates.size()))
                            minCost = std::min(minCost, prodModel->input().templates[static_cast<std::size_t>(tIdx)].cost);
                    }
                    if (minCost < std::numeric_limits<MilliFunds>::max() && minCost > 0 && minCost <= purchaseWindow.treasury)
                        purchaseWindow.sitesByCost.emplace_back(minCost, Cell{site.tile.x, site.tile.y});
                }
                std::sort(purchaseWindow.sitesByCost.begin(), purchaseWindow.sitesByCost.end());
            }
        }
        if (profileEnabled)
        {
            const auto now = ProfileClock::now();
            profProdMs = std::chrono::duration_cast<std::chrono::nanoseconds>(now - profPhaseStart).count() /
                PROFILE_NS_TO_MS;
            profPhaseStart = now;
        }

        const std::size_t ownedUnits = countOwnedLiveUnits(knowledge);
        const std::int64_t replayTariff = std::max<std::int64_t>(
            1, static_cast<std::int64_t>(problem.actors().size()) * 16 +
                   static_cast<std::int64_t>(local->units.size()) * 8);
        std::int64_t unifiedWork = unifiedDynamicWorkBudget(ownedUnits, problem.actors().size(), replayTariff, allowance);
        std::int64_t refWork = std::max(unifiedWork, replayTariff * 2 + UNIFIED_FINAL_REPLAY_WORK_FLOOR);
        local->workLeft = &refWork;
        const auto sourceReference = evaluateReplyPassPlan(problem, handoff.choices, actingBoard);
        if (profileEnabled)
        {
            const auto now = ProfileClock::now();
            profRefMs = std::chrono::duration_cast<std::chrono::nanoseconds>(now - profPhaseStart).count() /
                PROFILE_NS_TO_MS;
            profPhaseStart = now;
        }
        if (!sourceReference.valued())
        {
            result["status"] = "REFERENCE_UNAVAILABLE";
            return result;
        }
        const std::int64_t unifiedWorkStart = unifiedWork;
        local->workLeft = &unifiedWork;
        HqReachMemo hqReachMemo(local->width, local->height, hq.home);
        // Prewarm unblocked HQ-reach fields for approaching enemies before worker dispatch so workers run lock-free.
        for (const int i : hq.approaching)
        {
            if (i < 0 || static_cast<std::size_t>(i) >= local->units.size())
                continue;
            const auto & pawn = local->units[static_cast<std::size_t>(i)];
            if (pawn.grid < 0 || static_cast<std::size_t>(pawn.grid) >= local->grids.size())
                continue;
            const auto & grid = local->grids[static_cast<std::size_t>(pawn.grid)];
            (void)hqReachMemo.getUnblocked(pawn.grid, grid, pawn.tile, pawn.movement, 1);
            (void)hqReachMemo.getUnblocked(pawn.grid, grid, pawn.tile, pawn.movement, 2);
        }
        const auto hqRankFor = [&](const ReplyPassEvaluation & eval) -> std::optional<CombatRank> {
            return unifiedHqRank(map, hq, *local, knowledge, problem, field, eval, &hqReachMemo);
        };
        const auto hqRankWorkerFactory = [&, baseUnblocked = hqReachMemo.unblockedCache](
                                             std::int64_t * workerWorkLeft) -> UnifiedHqRankFn {
            auto workerMemo = std::make_shared<HqReachMemo>(local->width, local->height, hq.home);
            workerMemo->unblockedCache = baseUnblocked;
            const CombatTerrain & terrainRef = *local;
            return [&map, &hq, &terrainRef, &knowledge, &problem, &field, workerMemo = std::move(workerMemo),
                    workerWorkLeft](const ReplyPassEvaluation & eval) -> std::optional<CombatRank> {
                return unifiedHqRank(map, hq, terrainRef, knowledge, problem, field, eval,
                                     workerMemo.get(), workerWorkLeft);
            };
        };
        const FastBuildSlots fastBuildSlots(problem, *local, purchaseWindow);
        const auto buildSlotsFor = [&](const ReplyPassEvaluation & eval) {
            return fastBuildSlots.count(eval);
        };
        if (problem.actors().empty())
        {
            UnifiedTeamEvaluator zeroEval(
                problem, knowledge, field, properties, *local, actingBoard,
                replayTariff, unifiedWork, hqRankFor, buildSlotsFor, prodModel ? &*prodModel : nullptr);
            const UnifiedTeamScore zeroScore = zeroEval.evaluate(std::span<const int>{});
            result["openTacticalHearing"] = QJsonObject{
                {"mode", "UNIFIED_VALUE_OVER_TIME"},
                {"status", "EMPTY_TEAM"},
                {"baseline", unifiedScoreToJson(zeroScore)},
                {"selected", unifiedScoreToJson(zeroScore)}};
            result["status"] = "EMPTY_TEAM";
            return result;
        }
        const auto allowAll = [&](const std::vector<int> &) { return true; };
        const auto stockProposed = handoff.stockProposal
            ? std::span<const int>(handoff.stockProposal->choices)
            : std::span<const int>{};
        const auto search = optimizeUnifiedTeam(
            problem, knowledge, field, properties, *local, actingBoard,
            handoff.choices, stockProposed, replayTariff, unifiedWork,
            hqRankFor, buildSlotsFor, allowAll, prodModel ? &*prodModel : nullptr, hqRankWorkerFactory);
        if (profileEnabled)
        {
            const auto now = ProfileClock::now();
            profSearchMs = std::chrono::duration_cast<std::chrono::nanoseconds>(now - profPhaseStart).count() /
                PROFILE_NS_TO_MS;
            profPhaseStart = now;
        }
        const auto scoreJson = [](const UnifiedTeamScore & s) {
            return unifiedScoreToJson(s);
        };
        QJsonObject unifiedReceipt{
            {"mode", "UNIFIED_VALUE_OVER_TIME"},
            {"winningSeed", search.winningSeed},
            {"sweeps", search.sweeps},
            {"evals", search.evals},
            {"pruned", search.pruned},
            {"pairImprovements", search.pairImprovements},
            {"workUsed", qint64(unifiedWorkStart - unifiedWork)},
            {"baseline", scoreJson(search.baselineScore)},
            {"selected", scoreJson(search.bestScore)}};
        if (!search.bestScore.valid)
        {
            unifiedReceipt["status"] = "UNIFIED_NO_VALID_PLAN";
            result["openTacticalHearing"] = unifiedReceipt;
            result["status"] = "UNIFIED_NO_VALID_PLAN";
            return result;
        }
        std::int64_t finalWork = std::max(allowance, replayTariff + UNIFIED_FINAL_REPLAY_WORK_FLOOR);
        local->policy = TacticalReply::Economic;
        local->replyTarget = NO_UNIT;
        local->containShooter = NO_UNIT;
        local->containFrom = INVALID_TILE;
        local->workLeft = &finalWork;
        const auto mapAtStart = map.getMapHash();
        auto finalTeam = evaluateReplyPassPlan(
            problem, search.bestTeam, actingBoard, {}, search.bestFireOrders);
        applyStealthSpotterOrdering(problem, *local, finalTeam);
        const bool teamOk = finalTeam.valued() && finalTeam.replay.valid() && finalTeam.replay.complete();
        const auto mismatch = std::mismatch(search.bestTeam.begin(), search.bestTeam.end(), handoff.choices.begin());
        const int changedSlot = mismatch.first == search.bestTeam.end()
            ? NO_REPLY_PASS_ACTOR
            : static_cast<int>(mismatch.first - search.bestTeam.begin());
        auto nextAssignment = assignment;
        const bool mapOk = map.getMapHash() == mapAtStart;
        if (teamOk && mapOk && publish(handoff, finalTeam, changedSlot, sourceReference, nextAssignment))
        {
            installUnifiedPhysicalTeam(
                identity, problem, *local, field.horizonTurns(), finalTeam,
                purchaseWindow, search, nextAssignment, assignment, unifiedReceipt, result);
            if (profileEnabled)
                profFinalMs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    ProfileClock::now() - profPhaseStart).count() / PROFILE_NS_TO_MS;
            return result;
        }
        if (profileEnabled)
            profFinalMs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                ProfileClock::now() - profPhaseStart).count() / PROFILE_NS_TO_MS;
        unifiedReceipt["status"] = "PUBLICATION_REFUSED";
        unifiedReceipt["refusalReason"] = !teamOk ? "NO_FINAL_TEAM"
            : !mapOk ? "MAP_CHANGED"
            : "PUBLISH_FAILED";
        result["openTacticalHearing"] = unifiedReceipt;
        result["status"] = "PUBLICATION_REFUSED";
        return result;
    }


} // namespace Coordinator
