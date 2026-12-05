#include "ai/coordinator/combatterrainbuilder.h"

#include <QJSValue>
#include <QScopeGuard>
#include <QSet>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include <unordered_set>
#include <vector>

#include "ai/coordinator/battlefieldknowledge.h"
#include "ai/coordinator/bundlebuilder.h"
#include "ai/coordinator/combatmilestone.h"
#include "ai/coordinator/mobilityfieldcache.h"
#include "ai/coordinator/replyfactsbuilder.h"
#include "ai/coordinator/townnativebindings.h"
#include "ai/coreai.h"
#include "coreengine/interpreter.h"
#include "coreengine/jsthis.h"
#include "coreengine/memorymanagement.h"
#include "coreengine/settings.h"
#include "game/building.h"
#include "game/gameaction.h"
#include "game/gamemap.h"
#include "game/gamerules.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"
#include "game/weather.h"
#include "resource_management/movementtablemanager.h"

namespace Coordinator
{
    namespace
    {
        constexpr qint32 OFF_MAP_PROBE_COORD = -10;
        constexpr QLatin1String SUPPORT_ACTION_PREFIX("ACTION_SUPPORT");

        MilliFunds sumNestedCargoCapital(const Unit * u)
        {
            if (u == nullptr)
                return 0;
            MilliFunds totalCargo = 0;
            for (qint32 c = 0; c < u->getLoadedUnitCount(); ++c)
            {
                if (const Unit * cargo = u->getLoadedUnit(c))
                {
                    totalCargo += (toMilliFunds(std::max<qint32>(0, cargo->getUnitCosts())) *
                                   std::max<qint32>(1, cargo->getHpRounded())) / UNIT_HP_STEPS;
                    totalCargo += sumNestedCargoCapital(cargo);
                }
            }
            return totalCargo;
        }

        bool underlyingTilePassableForCapper(Terrain * pTile, MovementTableManager * pMoveMgr,
                                             const QString & capperMoveType, Unit * pSampleCapper)
        {
            if (pTile == nullptr)
                return false;
            Terrain * pBase = pTile->getBaseTerrain(QString());
            if (pBase == nullptr || pBase == pTile)
                return true;
            if (pMoveMgr == nullptr || capperMoveType.isEmpty())
                return true;
            return pMoveMgr->getBaseMovementPoints(capperMoveType, pBase, pBase, pSampleCapper) > 0;
        }

        Unit * resolveLiveUnit(GameMap & map, const BattlefieldKnowledge & knowledge,
                               const std::vector<Unit *> & liveUnits, int ki)
        {
            if (ki < 0 || ki >= static_cast<int>(knowledge.units().size()))
                return nullptr;
            if (ki < static_cast<int>(liveUnits.size()) && liveUnits[static_cast<std::size_t>(ki)] != nullptr)
                return liveUnits[static_cast<std::size_t>(ki)];
            const auto & u = knowledge.units()[static_cast<std::size_t>(ki)];
            if (!map.onMap(u.x, u.y))
                return nullptr;
            Terrain * pT = map.getTerrain(u.x, u.y);
            return pT != nullptr ? pT->getUnit() : nullptr;
        }

        double scaleWeaponAtDistance(GameMap & map, CaptureDamageFormula formula, bool hasCombatMods,
                                     Unit & attacker, Unit & defender, int distance, double rawBase)
        {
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
            return coScaledBaseDamage(map, formula, attacker, atkPos, defender, defPos, rawBase, false);
        }

        struct FlatCanRepairLookup
        {
            int width{0};
            int height{0};
            std::size_t unitCount{0};
            std::size_t siteCount{0};
            std::shared_ptr<const std::vector<std::int32_t>> siteIdxByCell;
            std::shared_ptr<const std::vector<std::uint8_t>> canRepairTable;

            bool operator()(int i, TilePoint tile) const
            {
                if (i < 0 || static_cast<std::size_t>(i) >= unitCount ||
                    tile.x < 0 || tile.x >= width || tile.y < 0 || tile.y >= height || siteCount == 0)
                {
                    return false;
                }
                const std::size_t cell = static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(width) +
                                         static_cast<std::size_t>(tile.x);
                const std::int32_t sIdx = (*siteIdxByCell)[cell];
                if (sIdx < 0)
                    return false;
                return (*canRepairTable)[static_cast<std::size_t>(i) * siteCount + static_cast<std::size_t>(sIdx)] != 0;
            }
        };

        struct FlatRepairStepsLookup
        {
            int width{0};
            int height{0};
            std::size_t unitCount{0};
            std::size_t siteCount{0};
            std::shared_ptr<const std::vector<std::int32_t>> siteIdxByCell;
            std::shared_ptr<const std::vector<std::int32_t>> repairStepsTable;

            std::int32_t operator()(int i, TilePoint tile) const
            {
                if (i < 0 || static_cast<std::size_t>(i) >= unitCount ||
                    tile.x < 0 || tile.x >= width || tile.y < 0 || tile.y >= height || siteCount == 0)
                {
                    return 0;
                }
                const std::size_t cell = static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(width) +
                                         static_cast<std::size_t>(tile.x);
                const std::int32_t sIdx = (*siteIdxByCell)[cell];
                if (sIdx < 0)
                    return 0;
                return (*repairStepsTable)[static_cast<std::size_t>(i) * siteCount + static_cast<std::size_t>(sIdx)];
            }
        };

        struct FlatEnvWeaponLookup
        {
            int width{0};
            int height{0};
            std::size_t unitCount{0};
            std::size_t targetCount{0};
            std::shared_ptr<const std::vector<std::int32_t>> targetIdxByCell;
            std::shared_ptr<const std::vector<double>> envWeaponTable;

            double operator()(int actorKi, TilePoint targetTile) const
            {
                if (actorKi < 0 || static_cast<std::size_t>(actorKi) >= unitCount ||
                    targetTile.x < 0 || targetTile.x >= width || targetTile.y < 0 || targetTile.y >= height ||
                    targetCount == 0)
                {
                    return 0.0;
                }
                const std::size_t cell = static_cast<std::size_t>(targetTile.y) * static_cast<std::size_t>(width) +
                                         static_cast<std::size_t>(targetTile.x);
                const std::int32_t tIdx = (*targetIdxByCell)[cell];
                if (tIdx < 0)
                    return 0.0;
                return (*envWeaponTable)[static_cast<std::size_t>(actorKi) * targetCount +
                                         static_cast<std::size_t>(tIdx)];
            }
        };

        void prewarmRepairTables(GameMap & map, const BattlefieldKnowledge & knowledge,
                                 const std::vector<Unit *> & liveUnits, CombatTerrain & terrain)
        {
            const int w = terrain.width;
            const int h = terrain.height;
            const std::size_t unitCount = knowledge.units().size();
            const std::size_t cellCount = static_cast<std::size_t>(std::max(0, w)) * static_cast<std::size_t>(std::max(0, h));
            auto siteIdxByCell = std::make_shared<std::vector<std::int32_t>>(cellCount, -1);
            struct RepairSite
            {
                int x{0};
                int y{0};
                Building * site{nullptr};
                qint32 baseSteps{0};
            };
            std::vector<RepairSite> sites;
            for (int y = 0; y < h; ++y)
            {
                for (int x = 0; x < w; ++x)
                {
                    Terrain * pT = map.getTerrain(x, y);
                    Building * pB = pT != nullptr ? pT->getBuilding() : nullptr;
                    if (pB == nullptr)
                        continue;
                    const std::size_t cell = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                             static_cast<std::size_t>(x);
                    (*siteIdxByCell)[cell] = static_cast<std::int32_t>(sites.size());
                    sites.push_back(RepairSite{x, y, pB, pB->quoteDawnBaseRepairSteps().value_or(0)});
                }
            }
            const std::size_t siteCount = sites.size();
            auto canRepairTable = std::make_shared<std::vector<std::uint8_t>>(unitCount * siteCount, 0);
            auto repairStepsTable = std::make_shared<std::vector<std::int32_t>>(unitCount * siteCount, 0);
            for (std::size_t uIdx = 0; uIdx < unitCount; ++uIdx)
            {
                Unit * source = resolveLiveUnit(map, knowledge, liveUnits, static_cast<int>(uIdx));
                if (source == nullptr)
                    continue;
                for (std::size_t sIdx = 0; sIdx < siteCount; ++sIdx)
                {
                    const RepairSite & site = sites[sIdx];
                    const QPoint pt(site.x, site.y);
                    if (!site.site->canRepair(source, true) || !source->canBeRepaired(pt))
                        continue;
                    const std::size_t flat = uIdx * siteCount + sIdx;
                    (*canRepairTable)[flat] = 1;
                    if (site.baseSteps > 0)
                    {
                        const auto steps = static_cast<std::int64_t>(site.baseSteps) + source->getRepairBonus(pt);
                        (*repairStepsTable)[flat] = static_cast<std::int32_t>(
                            std::clamp<std::int64_t>(steps, 0, Unit::MAX_UNIT_HP));
                    }
                }
            }
            terrain.canRepairOnTerrain = FlatCanRepairLookup{w, h, unitCount, siteCount, siteIdxByCell, canRepairTable};
            terrain.repairStepsOnTerrain = FlatRepairStepsLookup{w, h, unitCount, siteCount, siteIdxByCell, repairStepsTable};
        }

        void prewarmEnvWeaponTable(GameMap & map, const BattlefieldKnowledge & knowledge,
                                   const std::vector<Unit *> & liveUnits, CombatTerrain & terrain)
        {
            const int w = terrain.width;
            const int h = terrain.height;
            const std::size_t unitCount = knowledge.units().size();
            const std::size_t cellCount = static_cast<std::size_t>(std::max(0, w)) * static_cast<std::size_t>(std::max(0, h));
            auto targetIdxByCell = std::make_shared<std::vector<std::int32_t>>(cellCount, -1);
            std::vector<QString> targetObjectIds;
            for (int y = 0; y < h; ++y)
            {
                for (int x = 0; x < w; ++x)
                {
                    Terrain * pT = map.getTerrain(x, y);
                    if (pT == nullptr)
                        continue;
                    QString objId;
                    if (Building * pB = pT->getBuilding(); pB != nullptr && pB->getHp() > 0)
                        objId = pB->getBuildingID();
                    else if (pT->getHp() > 0)
                        objId = pT->getID();
                    if (objId.isEmpty())
                        continue;
                    const std::size_t cell = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                             static_cast<std::size_t>(x);
                    (*targetIdxByCell)[cell] = static_cast<std::int32_t>(targetObjectIds.size());
                    targetObjectIds.push_back(objId);
                }
            }
            const std::size_t targetCount = targetObjectIds.size();
            auto envWeaponTable = std::make_shared<std::vector<double>>(unitCount * targetCount, 0.0);
            for (std::size_t uIdx = 0; uIdx < unitCount; ++uIdx)
            {
                Unit * pU = resolveLiveUnit(map, knowledge, liveUnits, static_cast<int>(uIdx));
                if (pU == nullptr)
                    continue;
                for (std::size_t tIdx = 0; tIdx < targetCount; ++tIdx)
                {
                    (*envWeaponTable)[uIdx * targetCount + tIdx] =
                        static_cast<double>(pU->getEnvironmentDamage(targetObjectIds[tIdx]));
                }
            }
            terrain.envWeapon = FlatEnvWeaponLookup{w, h, unitCount, targetCount, targetIdxByCell, envWeaponTable};
        }

        struct OwnFireFunctor
        {
            GameMap * pMap{nullptr};
            const BattlefieldKnowledge * pKnowledge{nullptr};
            std::vector<Unit *> liveUnits;
            DamageOracle oracle;

            OwnFireReport operator()(int a, TilePoint from, int b, double actorHp, double targetHp,
                                     std::array<int, 2> targetAmmo)
            {
                if (isTerrainTargetId(b) || pMap == nullptr || pKnowledge == nullptr)
                    return OwnFireReport{};
                Unit * ua = resolveLiveUnit(*pMap, *pKnowledge, liveUnits, a);
                Unit * ub = resolveLiveUnit(*pMap, *pKnowledge, liveUnits, b);
                if (ua == nullptr || ub == nullptr)
                    return OwnFireReport{};
                const auto & victim = pKnowledge->units()[static_cast<std::size_t>(b)];
                return oracle.estimateAtHp(a, *ua, from, b, *ub, {victim.x, victim.y},
                                           actorHp, targetHp, targetAmmo);
            }
        };

        struct WeaponQueryFunctor
        {
            GameMap * pMap{nullptr};
            const BattlefieldKnowledge * pKnowledge{nullptr};
            std::vector<Unit *> liveUnits;
            DamageOracle oracle;
            CaptureDamageFormula activeFormula{CaptureDamageFormula::AdvanceWars4};
            bool hasCombatMods{false};
            std::size_t unitCount{0};
            std::shared_ptr<std::vector<double>> weaponD1;
            std::shared_ptr<std::vector<std::uint8_t>> weaponD1Filled;

            double operator()(TownStockWeapon::Map & cache, int a, int b, int distance)
            {
                if (pMap == nullptr || pKnowledge == nullptr ||
                    a < 0 || b < 0 || static_cast<std::size_t>(a) >= unitCount ||
                    static_cast<std::size_t>(b) >= unitCount)
                {
                    return -1.0;
                }
                if (distance == 1)
                {
                    const std::size_t idx = static_cast<std::size_t>(a) * unitCount + static_cast<std::size_t>(b);
                    if ((*weaponD1Filled)[idx] == 0)
                    {
                        Unit * ua = resolveLiveUnit(*pMap, *pKnowledge, liveUnits, a);
                        Unit * ub = resolveLiveUnit(*pMap, *pKnowledge, liveUnits, b);
                        if (ua != nullptr && ub != nullptr)
                        {
                            const auto & ku = pKnowledge->units()[static_cast<std::size_t>(a)];
                            const double raw = oracle.baseDamageAgainst(*ua, *ub, distance, ku.minRange, ku.maxRange);
                            (*weaponD1)[idx] = scaleWeaponAtDistance(
                                *pMap, activeFormula, hasCombatMods, *ua, *ub, distance, raw);
                        }
                        else
                        {
                            (*weaponD1)[idx] = -1.0;
                        }
                        (*weaponD1Filled)[idx] = 1;
                    }
                    return (*weaponD1)[idx];
                }
                auto [it, fresh] = cache.try_emplace({a, b, distance});
                if (fresh)
                {
                    Unit * ua = resolveLiveUnit(*pMap, *pKnowledge, liveUnits, a);
                    Unit * ub = resolveLiveUnit(*pMap, *pKnowledge, liveUnits, b);
                    if (ua != nullptr && ub != nullptr)
                    {
                        const auto & ku = pKnowledge->units()[static_cast<std::size_t>(a)];
                        const double raw = oracle.baseDamageAgainst(*ua, *ub, distance, ku.minRange, ku.maxRange);
                        it->second = scaleWeaponAtDistance(
                            *pMap, activeFormula, hasCombatMods, *ua, *ub, distance, raw);
                    }
                    else
                    {
                        it->second = -1.0;
                    }
                }
                return it->second;
            }
        };

        struct WeaponSlotsQueryFunctor
        {
            GameMap * pMap{nullptr};
            const BattlefieldKnowledge * pKnowledge{nullptr};
            std::vector<Unit *> liveUnits;
            DamageOracle oracle;
            CaptureDamageFormula activeFormula{CaptureDamageFormula::AdvanceWars4};
            bool hasCombatMods{false};
            std::size_t unitCount{0};
            std::shared_ptr<std::vector<std::array<double, 2>>> weaponSlotsD1;
            std::shared_ptr<std::vector<std::uint8_t>> weaponSlotsD1Filled;

            std::array<double, 2> operator()(TownStockSlots::Map & cache, int actor, int target, int distance)
            {
                if (pMap == nullptr || pKnowledge == nullptr ||
                    actor < 0 || target < 0 || static_cast<std::size_t>(actor) >= unitCount ||
                    static_cast<std::size_t>(target) >= unitCount)
                {
                    return {-1.0, -1.0};
                }
                if (distance == 1)
                {
                    const std::size_t idx =
                        static_cast<std::size_t>(actor) * unitCount + static_cast<std::size_t>(target);
                    if ((*weaponSlotsD1Filled)[idx] == 0)
                    {
                        Unit * ua = resolveLiveUnit(*pMap, *pKnowledge, liveUnits, actor);
                        Unit * ub = resolveLiveUnit(*pMap, *pKnowledge, liveUnits, target);
                        if (ua != nullptr && ub != nullptr)
                        {
                            const auto & unit = pKnowledge->units()[static_cast<std::size_t>(actor)];
                            const double s0 = oracle.bestSlotDamage(
                                *ua, *ub, distance, unit.minRange, unit.maxRange, true, false);
                            const double s1 = oracle.bestSlotDamage(
                                *ua, *ub, distance, unit.minRange, unit.maxRange, false, true);
                            (*weaponSlotsD1)[idx] = {
                                scaleWeaponAtDistance(*pMap, activeFormula, hasCombatMods, *ua, *ub, distance, s0),
                                scaleWeaponAtDistance(*pMap, activeFormula, hasCombatMods, *ua, *ub, distance, s1)};
                        }
                        else
                        {
                            (*weaponSlotsD1)[idx] = {-1.0, -1.0};
                        }
                        (*weaponSlotsD1Filled)[idx] = 1;
                    }
                    return (*weaponSlotsD1)[idx];
                }
                auto [it, fresh] = cache.try_emplace({actor, target, distance});
                if (fresh)
                {
                    Unit * ua = resolveLiveUnit(*pMap, *pKnowledge, liveUnits, actor);
                    Unit * ub = resolveLiveUnit(*pMap, *pKnowledge, liveUnits, target);
                    if (ua != nullptr && ub != nullptr)
                    {
                        const auto & unit = pKnowledge->units()[static_cast<std::size_t>(actor)];
                        const double s0 = oracle.bestSlotDamage(
                            *ua, *ub, distance, unit.minRange, unit.maxRange, true, false);
                        const double s1 = oracle.bestSlotDamage(
                            *ua, *ub, distance, unit.minRange, unit.maxRange, false, true);
                        it->second = {
                            scaleWeaponAtDistance(*pMap, activeFormula, hasCombatMods, *ua, *ub, distance, s0),
                            scaleWeaponAtDistance(*pMap, activeFormula, hasCombatMods, *ua, *ub, distance, s1)};
                    }
                    else
                    {
                        it->second = {-1.0, -1.0};
                    }
                }
                return it->second;
            }
        };

        struct BaseDefenseLookupFunctor
        {
            std::shared_ptr<TownDefenseGrid> defenseGrid;

            TerrainDefenseRule operator()(TownStockDefense::Map &, int i, TilePoint at) const
            {
                return defenseGrid->lookup(i, at);
            }
        };

        struct ModifiedDefenseLookupFunctor
        {
            std::shared_ptr<TownDefenseGrid> defenseGrid;
            std::shared_ptr<std::vector<int>> unitStarTableIdx;
            std::shared_ptr<std::vector<std::vector<int>>> effectiveStarTables;

            TerrainDefenseRule operator()(TownStockDefense::Map &, int i, TilePoint at) const
            {
                TerrainDefenseRule out = defenseGrid->base;
                if (i >= 0 && i < static_cast<int>(unitStarTableIdx->size()) &&
                    at.x >= 0 && at.x < defenseGrid->width && at.y >= 0 && at.y < defenseGrid->height)
                {
                    const int tIdx = (*unitStarTableIdx)[static_cast<std::size_t>(i)];
                    if (tIdx >= 0 && tIdx < static_cast<int>(effectiveStarTables->size()))
                    {
                        out.stars = (*effectiveStarTables)[static_cast<std::size_t>(tIdx)][
                            static_cast<std::size_t>(at.y) * static_cast<std::size_t>(defenseGrid->width) +
                            static_cast<std::size_t>(at.x)];
                    }
                }
                return out;
            }
        };

        bool isSupportActionId(const QString & action)
        {
            return action.startsWith(SUPPORT_ACTION_PREFIX);
        }

        void populateObserverFunds(GameMap & map, const BattlefieldKnowledge & knowledge, CombatTerrain & terrain)
        {
            Player * obsPlayer = knowledge.observerId() >= 0 && knowledge.observerId() < map.getPlayerCount()
                ? map.getPlayer(knowledge.observerId()) : nullptr;
            if (obsPlayer == nullptr)
                return;
            terrain.observerFunds = toMilliFunds(std::max<qint32>(0, obsPlayer->getFunds()));
            MilliFunds totalEnemyFunds = 0;
            bool anyEnemy = false;
            for (qint32 pid = 0; pid < map.getPlayerCount(); ++pid)
            {
                if (knowledge.relation(pid) != Relation::Enemy)
                    continue;
                if (auto * ep = map.getPlayer(pid); ep != nullptr && !ep->getIsDefeated())
                {
                    checkedAdd(totalEnemyFunds, toMilliFunds(std::max<qint32>(0, ep->getFunds())));
                    anyEnemy = true;
                }
            }
            if (anyEnemy)
                terrain.enemyFunds = totalEnemyFunds;
        }

        void populateRememberedStealth(GameMap & map, const BattlefieldKnowledge & knowledge,
                                       const std::vector<Unit *> & liveUnits,
                                       std::span<const RememberedStealthEnemy> rememberedStealth,
                                       CombatTerrain & terrain)
        {
            if (rememberedStealth.empty())
                return;
            std::set<std::int32_t> visibleIds;
            for (const auto & p : terrain.units)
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
                entry.ignoresCollision = probe->getIgnoreUnitCollision();
                entry.friendlyBaseDamage.assign(terrain.units.size(), 0.0);
                entry.counterBaseDamage.assign(terrain.units.size(), 0.0);
                const qint32 probeMinR = std::max<qint32>(1, probe->getMinRange(QPoint(-1, -1)));
                const qint32 probeMaxR = std::max<qint32>(probeMinR, probe->getMaxRange(QPoint(-1, -1)));
                for (std::size_t ki = 0; ki < terrain.units.size(); ++ki)
                {
                    const auto & fp = terrain.units[ki];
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
                    if (probeMinR <= 1)
                    {
                        const double cntr = stealthOracle.baseDamageAgainst(*probe, *pFriendly, 1, 1, probeMaxR);
                        if (cntr > 0.0)
                            entry.counterBaseDamage[ki] = cntr;
                    }
                }
                terrain.rememberedStealthEnemies.push_back(std::move(entry));
            }
        }
    }

    MilliFunds visibleLoadedCargoCapital(Unit* pUnit, Player* pViewer)
    {
        if (pUnit == nullptr || pViewer == nullptr || pUnit->getLoadedUnitCount() <= 0 ||
            pUnit->getTransportHidden(pViewer))
        {
            return 0;
        }
        MilliFunds total = 0;
        const qint32 count = pUnit->getLoadedUnitCount();
        for (qint32 i = 0; i < count; ++i)
        {
            Unit* pCargo = pUnit->getLoadedUnit(i);
            if (pCargo == nullptr || pCargo->getHp() <= 0.0)
            {
                continue;
            }
            const MilliFunds cCost =
                toMilliFunds(std::max<qint32>(0, pCargo->getUnitCosts()));
            const double cHp = std::clamp(pCargo->getHp(), 0.0, static_cast<double>(UNIT_HP_STEPS));
            total += static_cast<MilliFunds>(std::llround(
                static_cast<double>(cCost) * cHp / static_cast<double>(UNIT_HP_STEPS)));
            total += visibleLoadedCargoCapital(pCargo, pViewer);
        }
        return total;
    }

    SiloRuleParameters probeSiloParameters(GameMap & map)
    {
        SiloRuleParameters rules;
        auto * interpreter = Interpreter::getInstance();
        if (interpreter == nullptr)
            return rules;
        const QString actionId = QLatin1String(CoreAI::ACTION_MISSILE);
        const QJSValue action = interpreter->getGlobal(actionId);
        if (!action.isObject())
            return rules;
        const QJSValueList arguments{GameMap::getMapJsThis(&map)};
        const auto call = [&](const QString & name) {
            return action.property(name).isCallable() ? interpreter->doFunction(actionId, name, arguments) : QJSValue{};
        };
        const QJSValue quote = call(QStringLiteral("getRuleParameters"));
        const auto integerOr = [](const QJSValue & value, std::int32_t fallback) {
            if (!value.isNumber())
                return fallback;
            const double number = value.toNumber();
            return number >= 0.0 && number <= std::numeric_limits<std::int32_t>::max() &&
                std::trunc(number) == number ? static_cast<std::int32_t>(number) : fallback;
        };
        if (quote.isObject())
        {
            rules.damageSteps = integerOr(quote.property(QStringLiteral("damage")), rules.damageSteps);
            rules.blastRadius = integerOr(quote.property(QStringLiteral("radius")), rules.blastRadius);
        }
        else
        {
            const auto damage = call(QStringLiteral("getDamage"));
            const auto radius = call(QStringLiteral("getRadius"));
            const auto range = radius.isNumber() ? radius : call(QStringLiteral("getRange"));
            rules.damageSteps = integerOr(damage, integerOr(action.property(QStringLiteral("missileDamage")), rules.damageSteps));
            rules.blastRadius = integerOr(range, integerOr(action.property(QStringLiteral("missileRadius")), rules.blastRadius));
        }
        const auto buildings = quote.isObject() ? quote.property(QStringLiteral("buildings")) : call(QStringLiteral("getMissileBuildings"));
        if (buildings.isArray())
            rules.launchBuildings = buildings.toVariant().toStringList();
        const auto boardDiameter = std::max<std::int64_t>(0,
            static_cast<std::int64_t>(map.getMapWidth()) + map.getMapHeight() - 2);
        rules.blastRadius = static_cast<std::int32_t>(std::min<std::int64_t>(rules.blastRadius, boardDiameter));
        return rules;
    }

    DailyFuelUpkeep probeUnitDailyFuelUpkeep(GameMap & map, Player & owner, const QString & unitId, bool canStealth)
    {
        DailyFuelUpkeep out;
        if (unitId.isEmpty() || map.getMapWidth() <= 0 || map.getMapHeight() <= 0)
            return out;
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

    std::shared_ptr<CombatTerrain> buildCombatTerrain(
        GameMap & map,
        const BattlefieldKnowledge & knowledge,
        MobilityFieldCache & mobility,
        std::int64_t &,
        std::optional<quint32> turnLuckNonce,
        std::span<const RememberedStealthEnemy> rememberedStealth)
    {
        auto terrain = std::make_shared<CombatTerrain>();
        terrain->movementCache = std::make_shared<CombatMovementCache>();
        terrain->width = knowledge.width();
        terrain->height = knowledge.height();
        populateObserverFunds(map, knowledge, *terrain);
        std::map<std::pair<int, QString>, int> profiles;
        terrain->transporterRefresh =
            map.getGameRules() == nullptr || map.getGameRules()->getTransporterRefresh();
        std::vector<Unit *> liveUnits(knowledge.units().size(), nullptr);
        std::map<std::tuple<qint32, QString, bool>, DailyFuelUpkeep> fuelUpkeepCache;
        for (std::size_t ki = 0; ki < knowledge.units().size(); ++ki)
        {
            const KnownUnit & unit = knowledge.units()[ki];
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
                Terrain * pUnitT = map.onMap(unit.x, unit.y) ? map.getTerrain(unit.x, unit.y) : nullptr;
                Unit * live = pUnitT != nullptr ? pUnitT->getUnit() : nullptr;
                if (live == nullptr)
                {
                    pawn.present = false;
                }
                else
                {
                    liveUnits[ki] = live;
                    const auto untrimmed = static_cast<std::int64_t>(live->getBaseMovementPoints()) +
                        live->getBonusMovementpoints(QPoint(unit.x, unit.y));
                    pawn.movementBeforeFuel = static_cast<int>(
                        std::clamp<std::int64_t>(untrimmed, 0, std::numeric_limits<int>::max()));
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
                    pawn.supportsUnits = std::any_of(supportActions.begin(), supportActions.end(), isSupportActionId);
                    pawn.autoRation = supportActions.contains(QLatin1String(CoreAI::ACTION_SUPPORTALL_RATION)) ||
                                      supportActions.contains(QLatin1String(CoreAI::ACTION_SUPPORTALL_RATION_MONEY));
                    pawn.canStealth = supportActions.contains(QLatin1String(CoreAI::ACTION_STEALTH));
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
                    pawn.loadedCargoCost = hideEnemyCargo ? 0 : sumNestedCargoCapital(live);
                    pawn.ammoByWeapon = {live->getMaxAmmo1() < 0 ? -1 : live->getAmmo1(),
                                         live->getMaxAmmo2() < 0 ? -1 : live->getAmmo2()};
                    pawn.maxAmmoByWeapon = {live->getMaxAmmo1(), live->getMaxAmmo2()};
                    pawn.replacementCost = toMilliFunds(live->getUnitCosts());
                    pawn.repairCostModifier = std::max(0.0, static_cast<double>(live->getRepairCostModifier()));
                    pawn.availableShots = std::numeric_limits<int>::max();
                    if (!live->getWeapon1ID().isEmpty() && live->getMaxAmmo1() > 0 && live->hasAmmo1())
                        pawn.availableShots = live->getAmmo1();
                    if (!live->getWeapon2ID().isEmpty() && live->getMaxAmmo2() > 0 && live->hasAmmo2())
                        pawn.availableShots = std::min(pawn.availableShots, live->getAmmo2());
                }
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
                        pawn.repairCostModifier = std::max(0.0, static_cast<double>(pCargo->getRepairCostModifier()));
                        pawn.cargoHasMoved = pCargo->getHasMoved();
                        pawn.loadingPlace = pCargo->getLoadingPlace();
                        pawn.loadedUnitCount = pCargo->getLoadedUnitCount();
                        pawn.transportCapacity = pawn.loadingPlace > 0;
                        pawn.loadedCargoCost = sumNestedCargoCapital(pCargo);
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
                if (Player * pUnitOwner = map.getPlayer(unit.ownerId))
                {
                    auto [entry, fresh] = profiles.try_emplace({unit.ownerId, unit.unitId}, terrain->grids.size());
                    if (fresh)
                        terrain->grids.push_back(mobility.grid(map, *pUnitOwner, unit.unitId));
                    pawn.travelGrid = entry->second;
                    if (unit.canCapture || (unit.canMoveAndFire && (unit.canFire || canRefreshWeapon)))
                        pawn.grid = entry->second;
                }
            }
            terrain->units.push_back(pawn);
        }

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

        populateRememberedStealth(map, knowledge, liveUnits, rememberedStealth, *terrain);

        prewarmRepairTables(map, knowledge, liveUnits, *terrain);

        DamageOracle ownFireOracle(map);
        if (turnLuckNonce.has_value())
            ownFireOracle.setLuckPeek(*turnLuckNonce, knowledge.observerId());
        terrain->ownFire = OwnFireFunctor{&map, &knowledge, liveUnits, std::move(ownFireOracle)};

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
        const CaptureDamageFormula activeFormula = pCombatRules != nullptr
            ? damageFormula(pCombatRules->getDamageFormula())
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
        const std::size_t weaponUnitCount = terrain->units.size();
        const std::size_t weaponPairCount = weaponUnitCount * weaponUnitCount;
        auto weaponD1 = std::make_shared<std::vector<double>>(weaponPairCount, 0.0);
        auto weaponD1Filled = std::make_shared<std::vector<std::uint8_t>>(weaponPairCount, 0);
        terrain->weapon = TownStockWeapon{
            {},
            WeaponQueryFunctor{&map, &knowledge, liveUnits, DamageOracle(map), activeFormula, hasCombatMods,
                               weaponUnitCount, weaponD1, weaponD1Filled}};
        auto weaponSlotsD1 = std::make_shared<std::vector<std::array<double, 2>>>(weaponPairCount);
        auto weaponSlotsD1Filled = std::make_shared<std::vector<std::uint8_t>>(weaponPairCount, 0);
        terrain->weaponSlots = TownStockSlots{
            {},
            WeaponSlotsQueryFunctor{&map, &knowledge, liveUnits, DamageOracle(map), activeFormula, hasCombatMods,
                                    weaponUnitCount, weaponSlotsD1, weaponSlotsD1Filled}};

        auto defenseGrid = std::make_shared<TownDefenseGrid>();
        defenseGrid->width = terrain->width;
        defenseGrid->height = terrain->height;
        defenseGrid->tileStars.resize(cellCount, 0);
        for (int y = 0; y < terrain->height; ++y)
        {
            for (int x = 0; x < terrain->width; ++x)
            {
                if (Terrain * pTerrain = map.getTerrain(x, y))
                {
                    defenseGrid->tileStars[static_cast<std::size_t>(y) * static_cast<std::size_t>(terrain->width) +
                                           static_cast<std::size_t>(x)] = pTerrain->getBaseDefense();
                }
            }
        }
        defenseGrid->unitUsesDefense.resize(terrain->units.size(), 0);
        bool initializedBase = false;
        for (int i = 0; i < static_cast<int>(terrain->units.size()); ++i)
        {
            if (terrain->units[static_cast<std::size_t>(i)].present)
            {
                if (Unit * u = resolveLiveUnit(map, knowledge, liveUnits, i))
                {
                    if (!initializedBase)
                    {
                        defenseGrid->base = projectedTerrainRule(map, *u, {0, 0});
                        defenseGrid->base.stars = 0;
                        initializedBase = true;
                    }
                    defenseGrid->unitUsesDefense[static_cast<std::size_t>(i)] = u->useTerrainDefense() ? 1 : 0;
                }
            }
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
                Unit * u = resolveLiveUnit(map, knowledge, liveUnits, i);
                if (u == nullptr)
                    continue;
                const auto pKey = std::pair{knowledge.units()[static_cast<std::size_t>(i)].ownerId,
                                            knowledge.units()[static_cast<std::size_t>(i)].unitId};
                auto [it, fresh] = starTableByProfile.try_emplace(pKey, static_cast<int>(effectiveStarTables->size()));
                if (fresh)
                {
                    std::vector<int> tbl(cellCount, 0);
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
            stockDefense.invoke = BaseDefenseLookupFunctor{defenseGrid};
        }
        else
        {
            stockDefense.invoke = ModifiedDefenseLookupFunctor{defenseGrid, unitStarTableIdx, effectiveStarTables};
        }
        terrain->defense = std::move(stockDefense);

        Unit * pSampleFriendly = nullptr;
        Unit * pSampleCapper = nullptr;
        MilliFunds totalFriendlyCap = 0;
        std::int32_t friendlyCapCount = 0;
        MilliFunds totalEnemyCap = 0;
        std::int32_t enemyCapCount = 0;
        for (std::size_t ki = 0; ki < terrain->units.size(); ++ki)
        {
            const auto & p = terrain->units[ki];
            if (!p.present || p.replacementCost <= 0)
                continue;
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
                    pSampleFriendly = resolveLiveUnit(map, knowledge, liveUnits, static_cast<int>(ki));
                if (pSampleCapper == nullptr && p.capper)
                    pSampleCapper = resolveLiveUnit(map, knowledge, liveUnits, static_cast<int>(ki));
            }
        }
        const MilliFunds avgFriendlyCost = friendlyCapCount > 0 ? totalFriendlyCap / friendlyCapCount : 0;
        const MilliFunds avgEnemyCost = enemyCapCount > 0 ? totalEnemyCap / enemyCapCount : 0;
        const std::int32_t horizonTurns = std::max<std::int32_t>(1, makeValuationContext(map).horizonTurns);
        const bool specialDestruction = map.getGameRules() != nullptr && map.getGameRules()->getSpecialDestruction();
        terrain->specialDestruction = specialDestruction;
        terrain->siloRules = probeSiloParameters(map);
        if (specialDestruction)
        {
            Player * observer = map.getPlayer(knowledge.observerId());
            terrain->siloCargoCapital.reserve(liveUnits.size());
            for (Unit * unit : liveUnits)
                terrain->siloCargoCapital.push_back(visibleLoadedCargoCapital(unit, observer));
        }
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
        const QString capperMoveType = pSampleCapper != nullptr ? pSampleCapper->getMovementType() : QString();
        MovementTableManager * pMoveMgr = MovementTableManager::getInstance();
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
                                    // emptyField=true bypasses current-player check to probe enemy fireCount rules.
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
                    if (!bt.opensPlasma || underlyingTilePassableForCapper(pT, pMoveMgr, capperMoveType, pSampleCapper))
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
                            if (pN != nullptr && underlyingTilePassableForCapper(pN, pMoveMgr, capperMoveType, pSampleCapper))
                                bt.openedTiles.push_back(TilePoint{pt.x(), pt.y()});
                        }
                    }
                }
                terrain->breakableTerrains.push_back(std::move(bt));
            }
        }

        prewarmEnvWeaponTable(map, knowledge, liveUnits, *terrain);
        return terrain;
    }
}
