#include "ai/coordinator/mobilityfieldcache.h"

#include <map>
#include <tuple>

#include <QSet>

#include "coreengine/interpreter.h"
#include "coreengine/memorymanagement.h"

#include "game/building.h"
#include "game/co.h"
#include "game/gamemap.h"
#include "game/gamerules.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"

#include "resource_management/movementtablemanager.h"

namespace
{
    constexpr qint32 NO_BUILDING_ALLY = -1;
    const QString MOVEMENT_COST_MODIFIER_FN = QStringLiteral("getMovementcostModifier");

    qint32 normalizeCost(qint32 cost)
    {
        return cost < 0 ? Coordinator::IMPASSABLE_COST : cost;
    }

    bool mapHasCoMovementModifier(GameMap & map)
    {
        Interpreter* pInterpreter = Interpreter::getInstance();
        if (pInterpreter == nullptr)
        {
            return true;
        }
        QSet<QString> checked;
        const qint32 playerCount = map.getPlayerCount();
        for (qint32 player = 0; player < playerCount; ++player)
        {
            Player* pPlayer = map.getPlayer(player);
            if (pPlayer == nullptr)
            {
                continue;
            }
            for (qint32 slot = 0; slot < Coordinator::MobilityEpoch::CO_SLOT_COUNT; ++slot)
            {
                CO* pCO = pPlayer->getCO(static_cast<quint8>(slot));
                if (pCO == nullptr)
                {
                    continue;
                }
                const QString coId = pCO->getCoID();
                if (!coId.isEmpty() && !checked.contains(coId))
                {
                    checked.insert(coId);
                    if (pInterpreter->exists(coId, MOVEMENT_COST_MODIFIER_FN))
                    {
                        return true;
                    }
                }
                for (const QString & perk : pCO->getPerkList())
                {
                    if (!perk.isEmpty() && !checked.contains(perk))
                    {
                        checked.insert(perk);
                        if (pInterpreter->exists(perk, MOVEMENT_COST_MODIFIER_FN))
                        {
                            return true;
                        }
                    }
                }
            }
        }
        return false;
    }

    bool mapHasTerrainMovementModifier(GameMap & map)
    {
        Interpreter* pInterpreter = Interpreter::getInstance();
        if (pInterpreter == nullptr)
        {
            return true;
        }
        QSet<QString> checked;
        const qint32 width = map.getMapWidth();
        const qint32 height = map.getMapHeight();
        for (qint32 y = 0; y < height; ++y)
        {
            for (qint32 x = 0; x < width; ++x)
            {
                Terrain* pTerrain = map.getTerrain(x, y);
                if (pTerrain == nullptr)
                {
                    continue;
                }
                const QString terrainId = pTerrain->getTerrainID();
                if (checked.contains(terrainId))
                {
                    continue;
                }
                checked.insert(terrainId);
                if (pInterpreter->exists(terrainId, MOVEMENT_COST_MODIFIER_FN))
                {
                    return true;
                }
            }
        }
        return false;
    }

    struct TileCostKey
    {
        QString terrainId;
        QString baseTerrainId;
        QString buildingId;
        qint32 buildingAllyState{NO_BUILDING_ALLY};

        friend auto operator<=>(const TileCostKey &, const TileCostKey &) = default;
    };

    Coordinator::MobilityCostGrid buildMobilityGrid(GameMap & map, Player & owner, const QString & unitId,
                                                    bool hasTerrainMod, bool hasCoMoveMod)
    {
        const qint32 width = map.getMapWidth();
        const qint32 height = map.getMapHeight();
        Coordinator::MobilityCostGrid grid(width, height);
        spUnit pUnit = MemoryManagement::create<Unit>(unitId, &owner, false, &map);
        const bool directionIndependent =
            MovementTableManager::getInstance()->getSupportsFastPfs(pUnit->getMovementType()) &&
            !hasTerrainMod;
        if (directionIndependent)
        {
            const bool memoizeByTileKind = !hasCoMoveMod;
            std::map<TileCostKey, qint32> costByTileKind;
            for (qint32 y = 0; y < height; ++y)
            {
                for (qint32 x = 0; x < width; ++x)
                {
                    qint32 sampleFromX = -1;
                    qint32 sampleFromY = -1;
                    for (const Coordinator::EntryDirection direction : Coordinator::ENTRY_DIRECTIONS)
                    {
                        const Coordinator::StepVector step = Coordinator::entryStep(direction);
                        const qint32 fromX = x - step.dx;
                        const qint32 fromY = y - step.dy;
                        if (map.onMap(fromX, fromY))
                        {
                            sampleFromX = fromX;
                            sampleFromY = fromY;
                            break;
                        }
                    }
                    if (sampleFromX < 0)
                    {
                        continue;
                    }
                    qint32 tileCost = Coordinator::IMPASSABLE_COST;
                    if (memoizeByTileKind)
                    {
                        Terrain* pTerrain = map.getTerrain(x, y);
                        Building* pBuilding = pTerrain != nullptr ? pTerrain->getBuilding() : nullptr;
                        qint32 allyState = NO_BUILDING_ALLY;
                        if (pBuilding != nullptr)
                        {
                            Player* pBuildingOwner = pBuilding->getOwner();
                            allyState = pBuildingOwner != nullptr && owner.isAlly(pBuildingOwner) ? 1 : 0;
                        }
                        const TileCostKey key{
                            pTerrain != nullptr ? pTerrain->getTerrainID() : QString(),
                            pTerrain != nullptr ? pTerrain->getBaseTerrainID() : QString(),
                            pBuilding != nullptr ? pBuilding->getBuildingID() : QString(),
                            allyState,
                        };
                        const auto found = costByTileKind.find(key);
                        if (found != costByTileKind.end())
                        {
                            tileCost = found->second;
                        }
                        else
                        {
                            tileCost = normalizeCost(pUnit->getMovementCosts(x, y, sampleFromX, sampleFromY));
                            costByTileKind.emplace(key, tileCost);
                        }
                    }
                    else
                    {
                        tileCost = normalizeCost(pUnit->getMovementCosts(x, y, sampleFromX, sampleFromY));
                    }
                    for (const Coordinator::EntryDirection direction : Coordinator::ENTRY_DIRECTIONS)
                    {
                        const Coordinator::StepVector step = Coordinator::entryStep(direction);
                        const qint32 fromX = x - step.dx;
                        const qint32 fromY = y - step.dy;
                        if (map.onMap(fromX, fromY))
                        {
                            grid.setCost(x, y, direction, tileCost);
                        }
                    }
                }
            }
            return grid;
        }
        for (qint32 y = 0; y < height; ++y)
        {
            for (qint32 x = 0; x < width; ++x)
            {
                for (const Coordinator::EntryDirection direction : Coordinator::ENTRY_DIRECTIONS)
                {
                    const Coordinator::StepVector step = Coordinator::entryStep(direction);
                    const qint32 fromX = x - step.dx;
                    const qint32 fromY = y - step.dy;
                    if (map.onMap(fromX, fromY))
                    {
                        grid.setCost(x, y, direction, normalizeCost(pUnit->getMovementCosts(x, y, fromX, fromY)));
                    }
                    else
                    {
                        grid.setCost(x, y, direction, Coordinator::IMPASSABLE_COST);
                    }
                }
            }
        }
        return grid;
    }
}

namespace Coordinator
{
    MobilityEpoch MobilityEpoch::capture(GameMap & map)
    {
        MobilityEpoch epoch;
        epoch.terrainGeneration = map.getTerrainGeneration();
        GameRules* pRules = map.getGameRules();
        if (pRules != nullptr)
        {
            epoch.weatherId = pRules->getCurrentWeatherId();
        }
        const qint32 playerCount = map.getPlayerCount();
        epoch.playerTeams.reserve(static_cast<std::size_t>(playerCount));
        epoch.coIds.reserve(playerCount * CO_SLOT_COUNT);
        epoch.coPowerModes.reserve(static_cast<std::size_t>(playerCount) * CO_SLOT_COUNT);
        epoch.coUnitCoords.reserve(static_cast<std::size_t>(playerCount) * CO_SLOT_COUNT * 2);
        for (qint32 player = 0; player < playerCount; ++player)
        {
            Player* pPlayer = map.getPlayer(player);
            epoch.playerTeams.push_back(pPlayer != nullptr ? pPlayer->getTeam() : Coordinator::NO_OWNER);
            for (qint32 slot = 0; slot < CO_SLOT_COUNT; ++slot)
            {
                CO* pCO = pPlayer != nullptr ? pPlayer->getCO(static_cast<quint8>(slot)) : nullptr;
                epoch.coIds.append(pCO != nullptr ? pCO->getCoID() : QString());
                epoch.coPerks.append(pCO != nullptr ? pCO->getPerkList().join(QChar(',')) : QString());
                epoch.coPowerModes.push_back(pCO != nullptr ? static_cast<qint32>(pCO->getPowerMode()) : NO_CO);
                Unit* pCoUnit = pCO != nullptr ? pCO->getCOUnit() : nullptr;
                const bool onBoard = pCoUnit != nullptr && pCoUnit->getTerrain() != nullptr;
                epoch.coUnitCoords.push_back(onBoard ? pCoUnit->getX() : -1);
                epoch.coUnitCoords.push_back(onBoard ? pCoUnit->getY() : -1);
            }
        }
        // Building::setOwner never touches the terrain generation, so ownership is fingerprinted directly.
        const qint32 width = map.getMapWidth();
        const qint32 height = map.getMapHeight();
        for (qint32 y = 0; y < height; ++y)
        {
            for (qint32 x = 0; x < width; ++x)
            {
                Terrain* pTerrain = map.getTerrain(x, y);
                Building* pBuilding = pTerrain != nullptr ? pTerrain->getBuilding() : nullptr;
                if (pBuilding == nullptr)
                {
                    continue;
                }
                Player* pOwner = pBuilding->getOwner();
                epoch.buildingOwners.push_back(pOwner != nullptr ? pOwner->getPlayerID() : Coordinator::NO_OWNER);
            }
        }
        return epoch;
    }

    const MobilityCostGrid & MobilityFieldCache::grid(GameMap & map, Player & owner, const QString & unitId)
    {
        const Entry & entry = m_entries[entryIndex(map, owner, unitId)];
        return *m_grids[entry.gridIndex];
    }

    void MobilityFieldCache::clear()
    {
        m_entries.clear();
        m_grids.clear();
        m_epoch = MobilityEpoch();
        m_hasEpoch = false;
        m_freezeDepth = 0;
        m_epochHasTerrainMod.reset();
        m_epochHasCoMoveMod.reset();
        m_buildCount = 0;
    }

    bool MobilityFieldCache::matchesEpoch(GameMap & map) const
    {
        if (!m_hasEpoch || map.getTerrainGeneration() != m_epoch.terrainGeneration)
        {
            return false;
        }
        GameRules* pRules = map.getGameRules();
        const qint32 weatherId = pRules != nullptr ? pRules->getCurrentWeatherId() : MobilityEpoch::NO_WEATHER;
        if (weatherId != m_epoch.weatherId)
        {
            return false;
        }
        const qint32 playerCount = map.getPlayerCount();
        if (static_cast<std::size_t>(std::max<qint32>(0, playerCount)) != m_epoch.playerTeams.size() ||
            static_cast<std::size_t>(std::max<qint32>(0, playerCount)) * MobilityEpoch::CO_SLOT_COUNT * 2 !=
                m_epoch.coUnitCoords.size())
        {
            return false;
        }
        qsizetype coSlotIndex = 0;
        for (qint32 player = 0; player < playerCount; ++player)
        {
            Player* pPlayer = map.getPlayer(player);
            const qint32 team = pPlayer != nullptr ? pPlayer->getTeam() : Coordinator::NO_OWNER;
            if (team != m_epoch.playerTeams[static_cast<std::size_t>(player)])
            {
                return false;
            }
            for (qint32 slot = 0; slot < MobilityEpoch::CO_SLOT_COUNT; ++slot, ++coSlotIndex)
            {
                CO* pCO = pPlayer != nullptr ? pPlayer->getCO(static_cast<quint8>(slot)) : nullptr;
                const qint32 powerMode = pCO != nullptr ? static_cast<qint32>(pCO->getPowerMode()) : MobilityEpoch::NO_CO;
                if (powerMode != m_epoch.coPowerModes[static_cast<std::size_t>(coSlotIndex)])
                {
                    return false;
                }
                Unit* pCoUnit = pCO != nullptr ? pCO->getCOUnit() : nullptr;
                const bool onBoard = pCoUnit != nullptr && pCoUnit->getTerrain() != nullptr;
                const qint32 coX = onBoard ? pCoUnit->getX() : -1;
                const qint32 coY = onBoard ? pCoUnit->getY() : -1;
                const std::size_t coordBase = static_cast<std::size_t>(coSlotIndex) * 2;
                if (coX != m_epoch.coUnitCoords[coordBase] || coY != m_epoch.coUnitCoords[coordBase + 1])
                {
                    return false;
                }
                if (pCO == nullptr)
                {
                    if (!m_epoch.coIds[coSlotIndex].isEmpty() || !m_epoch.coPerks[coSlotIndex].isEmpty())
                    {
                        return false;
                    }
                    continue;
                }
                if (pCO->getCoID() != m_epoch.coIds[coSlotIndex])
                {
                    return false;
                }
                const QStringList perks = pCO->getPerkList();
                const QString & expectedPerks = m_epoch.coPerks[coSlotIndex];
                if (perks.isEmpty())
                {
                    if (!expectedPerks.isEmpty())
                    {
                        return false;
                    }
                }
                else if (perks.size() == 1)
                {
                    if (perks.front() != expectedPerks)
                    {
                        return false;
                    }
                }
                else if (perks.join(QChar(',')) != expectedPerks)
                {
                    return false;
                }
            }
        }
        const qint32 width = map.getMapWidth();
        const qint32 height = map.getMapHeight();
        std::size_t bldgIdx = 0;
        for (qint32 y = 0; y < height; ++y)
        {
            for (qint32 x = 0; x < width; ++x)
            {
                Terrain* pTerrain = map.getTerrain(x, y);
                Building* pBuilding = pTerrain != nullptr ? pTerrain->getBuilding() : nullptr;
                if (pBuilding == nullptr)
                {
                    continue;
                }
                if (bldgIdx >= m_epoch.buildingOwners.size())
                {
                    return false;
                }
                Player* pOwner = pBuilding->getOwner();
                const qint32 ownerId = pOwner != nullptr ? pOwner->getPlayerID() : Coordinator::NO_OWNER;
                if (ownerId != m_epoch.buildingOwners[bldgIdx++])
                {
                    return false;
                }
            }
        }
        return bldgIdx == m_epoch.buildingOwners.size();
    }

    void MobilityFieldCache::ensureEpoch(GameMap & map)
    {
        if (m_hasEpoch && matchesEpoch(map))
        {
            return;
        }
        MobilityEpoch epoch = MobilityEpoch::capture(map);
        if (!m_hasEpoch || !(epoch == m_epoch))
        {
            if (m_hasEpoch)
            {
                ++m_epochChanges;
            }
            clear();
            m_epoch = std::move(epoch);
            m_hasEpoch = true;
        }
    }

    std::size_t MobilityFieldCache::entryIndex(GameMap & map, Player & owner, const QString & unitId)
    {
        if (!m_hasEpoch || m_freezeDepth == 0)
        {
            ensureEpoch(map);
        }
        const MobilityProfile profile{owner.getPlayerID(), unitId};
        for (std::size_t entry = 0; entry < m_entries.size(); ++entry)
        {
            if (m_entries[entry].profile == profile)
            {
                return entry;
            }
        }
        if (!m_epochHasTerrainMod.has_value())
        {
            m_epochHasTerrainMod = mapHasTerrainMovementModifier(map);
        }
        if (!m_epochHasCoMoveMod.has_value())
        {
            m_epochHasCoMoveMod = mapHasCoMovementModifier(map);
        }
        MobilityCostGrid grid = buildMobilityGrid(map, owner, unitId, *m_epochHasTerrainMod, *m_epochHasCoMoveMod);
        ++m_buildCount;
        std::size_t gridIndex = m_grids.size();
        for (std::size_t candidate = 0; candidate < m_grids.size(); ++candidate)
        {
            if (*m_grids[candidate] == grid)
            {
                gridIndex = candidate;
                break;
            }
        }
        if (gridIndex == m_grids.size())
        {
            m_grids.push_back(std::make_unique<MobilityCostGrid>(std::move(grid)));
        }
        m_entries.push_back(Entry{profile, gridIndex});
        return m_entries.size() - 1;
    }
}
