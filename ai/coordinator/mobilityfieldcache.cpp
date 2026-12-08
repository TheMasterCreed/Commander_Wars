#include "ai/coordinator/mobilityfieldcache.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>

#include "coreengine/interpreter.h"
#include "coreengine/jscallbackregistry.h"
#include "coreengine/jsvanillafastpaths.h"
#include "coreengine/memorymanagement.h"

#include "game/building.h"
#include "game/co.h"
#include "game/gamemap.h"
#include "game/gamerules.h"
#include "game/mapentityindex.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"
#include "game/unitpathfindingsystem.h"
#include "game/weather.h"

#include "resource_management/movementtablemanager.h"

namespace
{
    constexpr std::int8_t NO_BUILDING_ALLY = -1;
    constexpr std::size_t INITIAL_TILE_COST_CAPACITY = 64;
    constexpr std::size_t GRID_WORD_BITS = 64;
    constexpr std::uint64_t HASH_MIX_SHIFT_1 = 30;
    constexpr std::uint64_t HASH_MIX_SHIFT_2 = 27;
    constexpr std::uint64_t HASH_MIX_SHIFT_3 = 31;
    constexpr std::uint64_t HASH_MIX_MUL_1 = 0xbf58476d1ce4e5b9ULL;
    constexpr std::uint64_t HASH_MIX_MUL_2 = 0x94d049bb133111ebULL;
    constexpr std::uint64_t HASH_COMBINE_SEED = 0x9e3779b97f4a7c15ULL;
    constexpr std::uint32_t HANDLE_HIGH_SHIFT = 32;

    std::uint64_t mixHash64(std::uint64_t value)
    {
        value ^= value >> HASH_MIX_SHIFT_1;
        value *= HASH_MIX_MUL_1;
        value ^= value >> HASH_MIX_SHIFT_2;
        value *= HASH_MIX_MUL_2;
        value ^= value >> HASH_MIX_SHIFT_3;
        return value;
    }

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
        const qint32 playerCount = map.getPlayerCount();
        for (qint32 player = 0; player < playerCount; ++player)
        {
            Player* pPlayer = map.getPlayer(player);
            if (pPlayer == nullptr)
            {
                continue;
            }
            const qint32 coCount = pPlayer->getMaxCoCount();
            for (qint32 slot = 0; slot < coCount; ++slot)
            {
                CO* pCO = pPlayer->getCO(static_cast<quint8>(slot));
                if (pCO != nullptr &&
                    pCO->hasActivePerkCallback(pInterpreter, JsCallbackId::GetMovementcostModifier))
                {
                    return true;
                }
            }
        }
        return false;
    }

    bool mapHasTerrainMovementModifier()
    {
        Interpreter* pInterpreter = Interpreter::getInstance();
        if (pInterpreter == nullptr)
        {
            return true;
        }
        return pInterpreter->callbackRegistry().anyTerrainHasCallback(JsCallbackId::GetMovementcostModifier);
    }

    bool mapHasWeatherMovementModifier(GameMap & map)
    {
        GameRules* pRules = map.getGameRules();
        Weather* pWeather = pRules != nullptr ? pRules->getCurrentWeather() : nullptr;
        return pWeather != nullptr && pWeather->hasMovementCostModifier();
    }

    bool isMovementTableVanilla(Interpreter* pInterpreter, const QString & movementType, Unit & unit, GameMap & map)
    {
        if (pInterpreter == nullptr || map.getMapWidth() <= 0 || map.getMapHeight() <= 0)
        {
            return false;
        }
        Terrain* pProbeTerrain = map.getTerrain(0, 0);
        if (pProbeTerrain == nullptr)
        {
            return false;
        }
        const QJSValue moveFunc = pInterpreter->callbackRegistry().tryResolveSlot(
            movementType, JsCallbackId::GetMovementpoints);
        if (!moveFunc.isCallable())
        {
            return false;
        }
        qint32 probeCost = 0;
        return pInterpreter->vanillaFastPaths().tryGetMovementPoints(
            moveFunc, nullptr, movementType, pProbeTerrain, pProbeTerrain, &unit, probeCost);
    }

    struct TileCostKey
    {
        std::uint32_t terrainHandle{JsObjectRef::INVALID_HANDLE};
        std::uint32_t baseTerrainHandle{JsObjectRef::INVALID_HANDLE};
        std::uint32_t buildingHandle{JsObjectRef::INVALID_HANDLE};
        std::int8_t buildingAllyState{NO_BUILDING_ALLY};

        friend bool operator==(const TileCostKey &, const TileCostKey &) = default;
    };

    std::uint64_t hashTileCostKey(const TileCostKey & key)
    {
        const std::uint64_t lo = (static_cast<std::uint64_t>(key.terrainHandle) << HANDLE_HIGH_SHIFT) |
                                 static_cast<std::uint64_t>(key.baseTerrainHandle);
        const std::uint64_t hi = (static_cast<std::uint64_t>(key.buildingHandle) << HANDLE_HIGH_SHIFT) |
                                 static_cast<std::uint64_t>(static_cast<std::uint8_t>(key.buildingAllyState));
        return mixHash64(lo ^ mixHash64(hi + HASH_COMBINE_SEED));
    }

    class FlatTileCostTable
    {
    public:
        bool tryLookup(const TileCostKey & key, qint32 & outCost) const
        {
            if (m_entries.empty())
            {
                return false;
            }
            const std::size_t mask = m_entries.size() - 1;
            std::size_t slot = static_cast<std::size_t>(hashTileCostKey(key)) & mask;
            while (m_entries[slot].occupied)
            {
                if (m_entries[slot].key == key)
                {
                    outCost = m_entries[slot].cost;
                    return true;
                }
                slot = (slot + 1) & mask;
            }
            return false;
        }

        void insert(const TileCostKey & key, qint32 cost)
        {
            if (m_entries.empty())
            {
                m_entries.resize(INITIAL_TILE_COST_CAPACITY);
            }
            else if ((m_count + 1) * 2 > m_entries.size())
            {
                rehash(m_entries.size() * 2);
            }
            const std::size_t mask = m_entries.size() - 1;
            std::size_t slot = static_cast<std::size_t>(hashTileCostKey(key)) & mask;
            while (m_entries[slot].occupied)
            {
                if (m_entries[slot].key == key)
                {
                    m_entries[slot].cost = cost;
                    return;
                }
                slot = (slot + 1) & mask;
            }
            m_entries[slot] = Slot{key, cost, true};
            ++m_count;
        }

    private:
        struct Slot
        {
            TileCostKey key;
            qint32 cost{Coordinator::IMPASSABLE_COST};
            bool occupied{false};
        };

        void rehash(std::size_t newCapacity)
        {
            std::vector<Slot> grown(newCapacity);
            const std::size_t mask = newCapacity - 1;
            for (const Slot & entry : m_entries)
            {
                if (!entry.occupied)
                {
                    continue;
                }
                std::size_t slot = static_cast<std::size_t>(hashTileCostKey(entry.key)) & mask;
                while (grown[slot].occupied)
                {
                    slot = (slot + 1) & mask;
                }
                grown[slot] = entry;
            }
            m_entries = std::move(grown);
        }

        std::vector<Slot> m_entries;
        std::size_t m_count{0};
    };

    struct BuiltMobilityGrid
    {
        Coordinator::MobilityCostGrid grid;
        QString defaultMovementType;
        bool pureBaseCosts{false};
        bool vanillaMovementTable{false};
    };

    BuiltMobilityGrid buildMobilityGrid(GameMap & map, Player & owner, const QString & unitId,
                                        bool hasTerrainMod, bool hasCoMoveMod, bool hasWeatherMod)
    {
        const qint32 width = map.getMapWidth();
        const qint32 height = map.getMapHeight();
        BuiltMobilityGrid built;
        built.grid = Coordinator::MobilityCostGrid(width, height);
        spUnit pUnit = MemoryManagement::create<Unit>(unitId, &owner, false, &map);
        built.defaultMovementType = pUnit->getMovementType();
        built.pureBaseCosts = !hasTerrainMod && !hasCoMoveMod && !hasWeatherMod;
        Interpreter* pInterpreter = Interpreter::getInstance();
        built.vanillaMovementTable = isMovementTableVanilla(pInterpreter, built.defaultMovementType, *pUnit, map);
        JsCallbackRegistry* pRegistry = pInterpreter != nullptr ? &pInterpreter->callbackRegistry() : nullptr;

        const bool directionIndependent =
            MovementTableManager::getInstance()->getSupportsFastPfs(built.defaultMovementType) &&
            !hasTerrainMod;
        if (directionIndependent)
        {
            const bool memoizeByTileKind = built.vanillaMovementTable && !hasCoMoveMod && !hasWeatherMod && pRegistry != nullptr;
            const std::uint64_t startRegistryEpoch = pRegistry != nullptr ? pRegistry->epoch() : 0;
            FlatTileCostTable costByTileKind;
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
                        built.grid.setSelfPassable(x, y, pUnit->getBaseMovementCosts(x, y, x, y) > 0);
                        continue;
                    }
                    qint32 tileCost = Coordinator::IMPASSABLE_COST;
                    Terrain* pTerrain = map.getTerrain(x, y);
                    Terrain* pSampleTerrain = map.getTerrain(sampleFromX, sampleFromY);
                    Terrain* pNextBase = pTerrain != nullptr ? pTerrain->getNextBaseTerrain() : nullptr;
                    const bool multiLayerBase = pNextBase != nullptr && pNextBase->getNextBaseTerrain() != nullptr;
                    // Skip tile-kind memoization on occupied tiles or multi-layer bases so unit-aware mods stay exact.
                    const bool canMemoizeTile = memoizeByTileKind && pTerrain != nullptr &&
                                                pSampleTerrain != nullptr &&
                                                pTerrain->getUnit() == nullptr &&
                                                pSampleTerrain->getUnit() == nullptr &&
                                                !multiLayerBase;
                    if (canMemoizeTile)
                    {
                        Building* pBuilding = pTerrain->getBuilding();
                        std::int8_t allyState = NO_BUILDING_ALLY;
                        std::uint32_t buildingHandle = JsObjectRef::INVALID_HANDLE;
                        if (pBuilding != nullptr)
                        {
                            Player* pBuildingOwner = pBuilding->getOwner();
                            allyState = pBuildingOwner != nullptr && owner.isAlly(pBuildingOwner) ? 1 : 0;
                            buildingHandle = pRegistry->resolveObjectHandle(pBuilding->getBuildingID());
                        }
                        Terrain* pBaseTerrain = pNextBase != nullptr ? pNextBase : pTerrain;
                        const TileCostKey key{
                            pTerrain->resolveJsHandle(*pRegistry),
                            pBaseTerrain->resolveJsHandle(*pRegistry),
                            buildingHandle,
                            allyState,
                        };
                        const bool validHandles = key.terrainHandle != JsObjectRef::INVALID_HANDLE &&
                                                  key.baseTerrainHandle != JsObjectRef::INVALID_HANDLE &&
                                                  (pBuilding == nullptr || key.buildingHandle != JsObjectRef::INVALID_HANDLE);
                        if (validHandles && costByTileKind.tryLookup(key, tileCost))
                        {
                            // Cached exact cost for this unoccupied tile kind.
                        }
                        else
                        {
                            tileCost = normalizeCost(pUnit->getMovementCosts(x, y, sampleFromX, sampleFromY));
                            if (validHandles && pRegistry->epoch() == startRegistryEpoch)
                            {
                                costByTileKind.insert(key, tileCost);
                            }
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
                            built.grid.setCost(x, y, direction, tileCost);
                        }
                    }
                    const bool selfOk = (built.pureBaseCosts && built.vanillaMovementTable)
                        ? (tileCost > 0)
                        : (pUnit->getBaseMovementCosts(x, y, x, y) > 0);
                    built.grid.setSelfPassable(x, y, selfOk);
                }
            }
            return built;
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
                        built.grid.setCost(x, y, direction, normalizeCost(pUnit->getMovementCosts(x, y, fromX, fromY)));
                    }
                    else
                    {
                        built.grid.setCost(x, y, direction, Coordinator::IMPASSABLE_COST);
                    }
                }
                built.grid.setSelfPassable(x, y, pUnit->getBaseMovementCosts(x, y, x, y) > 0);
            }
        }
        return built;
    }

    qint32 effectiveSingleTurnMovePoints(Unit & unit, qint32 baseMovepoints)
    {
        qint32 mp = baseMovepoints;
        if (mp > 0)
        {
            const qint32 fuel = unit.getFuel();
            if (fuel >= 0)
            {
                qint32 fuelCosts = unit.getMovementFuelCostModifier(mp) + mp;
                while (fuelCosts > fuel && mp > 0)
                {
                    --mp;
                    fuelCosts = unit.getMovementFuelCostModifier(mp) + mp;
                }
            }
        }
        return mp;
    }

    void populateEnemyBlockedWords(GameMap & map,
                                   Unit & unit,
                                   Player & viewer,
                                   const QSet<qint32>* pIgnoredEnemyIds,
                                   const Coordinator::MobilityCostGrid & grid,
                                   std::vector<std::uint64_t> & outWords)
    {
        outWords.clear();
        Player* pUnitOwner = unit.getOwner();
        if (pUnitOwner == nullptr || unit.getIgnoreUnitCollision())
        {
            return;
        }
        const std::size_t rowWords = grid.rowWordCount();
        outWords.assign(rowWords * static_cast<std::size_t>(grid.height()), 0);
        const auto & unitBuckets = map.getEntityIndex().allUnitBuckets();
        for (std::size_t bucket = 0; bucket < unitBuckets.size(); ++bucket)
        {
            Player* pBucketPlayer = bucket >= MapEntityIndex::PLAYER_BUCKET_OFFSET
                ? map.getPlayer(static_cast<qint32>(bucket - MapEntityIndex::PLAYER_BUCKET_OFFSET))
                : nullptr;
            if (!pUnitOwner->isEnemy(pBucketPlayer))
            {
                continue;
            }
            for (Unit* pOther : unitBuckets[bucket].units)
            {
                if (pOther == nullptr || pOther->getHp() <= 0.0 || pOther->isStealthed(&viewer))
                {
                    continue;
                }
                if (pIgnoredEnemyIds != nullptr && pIgnoredEnemyIds->contains(pOther->getUniqueID()))
                {
                    continue;
                }
                const qint32 ux = pOther->Unit::getX();
                const qint32 uy = pOther->Unit::getY();
                if (grid.onGrid(ux, uy))
                {
                    const auto col = static_cast<std::size_t>(ux);
                    const std::size_t wordIdx = static_cast<std::size_t>(uy) * rowWords + col / GRID_WORD_BITS;
                    outWords[wordIdx] |= (std::uint64_t{1} << (col % GRID_WORD_BITS));
                }
            }
        }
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
            epoch.d2dEnabled = pRules->getEnableDayToDayCoAbilities();
            epoch.shipBridges = pRules->getShipBridges();
        }
        const MapEntityIndex & entityIndex = map.getEntityIndex();
        epoch.buildingGeneration = entityIndex.buildingGeneration();
        epoch.buildingOwnerHash = entityIndex.buildingOwnerHash();
        epoch.scriptEpoch = Interpreter::currentScriptEpoch();

        const qint32 playerCount = map.getPlayerCount();
        epoch.playerTeams.reserve(static_cast<std::size_t>(playerCount));
        epoch.playerCoCounts.reserve(static_cast<std::size_t>(playerCount));
        const std::size_t estCoSlots = static_cast<std::size_t>(std::max<qint32>(0, playerCount)) * CO_SLOT_COUNT;
        epoch.coIds.reserve(static_cast<qsizetype>(estCoSlots));
        epoch.coPerks.reserve(static_cast<qsizetype>(estCoSlots));
        epoch.coPowerModes.reserve(estCoSlots);
        epoch.coUnitCoords.reserve(estCoSlots * 2);
        for (qint32 player = 0; player < playerCount; ++player)
        {
            Player* pPlayer = map.getPlayer(player);
            epoch.playerTeams.push_back(pPlayer != nullptr ? pPlayer->getTeam() : Coordinator::NO_OWNER);
            const qint32 coCount = pPlayer != nullptr ? pPlayer->getMaxCoCount() : 0;
            epoch.playerCoCounts.push_back(coCount);
            for (qint32 slot = 0; slot < coCount; ++slot)
            {
                CO* pCO = pPlayer->getCO(static_cast<quint8>(slot));
                epoch.coIds.append(pCO != nullptr ? pCO->getCoID() : QString());
                epoch.coPerks.append(pCO != nullptr ? pCO->getPerkList().join(QChar(',')) : QString());
                epoch.coPowerModes.push_back(pCO != nullptr ? static_cast<qint32>(pCO->getPowerMode()) : NO_CO);
                Unit* pCoUnit = pCO != nullptr ? pCO->getCOUnit() : nullptr;
                const bool onBoard = pCoUnit != nullptr && pCoUnit->getTerrain() != nullptr;
                epoch.coUnitCoords.push_back(onBoard ? pCoUnit->getX() : -1);
                epoch.coUnitCoords.push_back(onBoard ? pCoUnit->getY() : -1);
            }
        }
        return epoch;
    }

    MobilityFieldCache::ScopedFreeze::ScopedFreeze(MobilityFieldCache & cache, GameMap & map)
        : m_cache(&cache)
    {
        if (m_cache->m_freezeDepth == 0)
        {
            m_cache->ensureEpoch(map);
            map.getEntityIndex().prepareForReadOnlyAccess();
        }
        ++m_cache->m_freezeDepth;
    }

    MobilityFieldCache::ScopedFreeze::~ScopedFreeze()
    {
        if (m_cache != nullptr && m_cache->m_freezeDepth > 0)
        {
            --m_cache->m_freezeDepth;
        }
    }

    const MobilityCostGrid & MobilityFieldCache::grid(GameMap & map, Player & owner, const QString & unitId)
    {
        const Entry & entry = m_entries[entryIndex(map, owner, unitId)];
        return *m_grids[entry.gridIndex];
    }

    MobilityFieldCache::UnitGridQuery MobilityFieldCache::queryForUnit(GameMap & map, Unit & unit)
    {
        Player* pOwner = unit.getOwner();
        if (pOwner == nullptr)
        {
            return UnitGridQuery{};
        }
        const Entry & entry = m_entries[entryIndex(map, *pOwner, unit.getUnitID())];
        const MobilityCostGrid* pGrid = m_grids[entry.gridIndex].get();
        const bool movementMatches = entry.vanillaMovementTable && unit.getMovementType() == entry.defaultMovementType;
        return UnitGridQuery{
            .pGrid = pGrid,
            .exactForUnit = movementMatches && entry.pureBaseCosts,
            .canUseSelfPassable = movementMatches && pGrid != nullptr && pGrid->hasSelfPassable(),
        };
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
        m_epochHasWeatherMod.reset();
        m_buildCount = 0;
    }

    bool MobilityFieldCache::matchesEpoch(GameMap & map) const
    {
        if (!m_hasEpoch || map.getTerrainGeneration() != m_epoch.terrainGeneration)
        {
            return false;
        }
        const MapEntityIndex & entityIndex = map.getEntityIndex();
        if (entityIndex.buildingGeneration() != m_epoch.buildingGeneration ||
            entityIndex.buildingOwnerHash() != m_epoch.buildingOwnerHash ||
            Interpreter::currentScriptEpoch() != m_epoch.scriptEpoch)
        {
            return false;
        }
        GameRules* pRules = map.getGameRules();
        const qint32 weatherId = pRules != nullptr ? pRules->getCurrentWeatherId() : MobilityEpoch::NO_WEATHER;
        const bool d2dEnabled = pRules != nullptr ? pRules->getEnableDayToDayCoAbilities() : true;
        const bool shipBridges = pRules != nullptr ? pRules->getShipBridges() : true;
        if (weatherId != m_epoch.weatherId || d2dEnabled != m_epoch.d2dEnabled || shipBridges != m_epoch.shipBridges)
        {
            return false;
        }
        const qint32 playerCount = map.getPlayerCount();
        if (static_cast<std::size_t>(std::max<qint32>(0, playerCount)) != m_epoch.playerTeams.size() ||
            static_cast<std::size_t>(std::max<qint32>(0, playerCount)) != m_epoch.playerCoCounts.size())
        {
            return false;
        }
        std::size_t coSlotIndex = 0;
        for (qint32 player = 0; player < playerCount; ++player)
        {
            Player* pPlayer = map.getPlayer(player);
            const qint32 team = pPlayer != nullptr ? pPlayer->getTeam() : Coordinator::NO_OWNER;
            const qint32 coCount = pPlayer != nullptr ? pPlayer->getMaxCoCount() : 0;
            if (team != m_epoch.playerTeams[static_cast<std::size_t>(player)] ||
                coCount != m_epoch.playerCoCounts[static_cast<std::size_t>(player)])
            {
                return false;
            }
            for (qint32 slot = 0; slot < coCount; ++slot, ++coSlotIndex)
            {
                const auto qSlot = static_cast<qsizetype>(coSlotIndex);
                if (qSlot >= m_epoch.coIds.size())
                {
                    return false;
                }
                CO* pCO = pPlayer->getCO(static_cast<quint8>(slot));
                const qint32 powerMode = pCO != nullptr ? static_cast<qint32>(pCO->getPowerMode()) : MobilityEpoch::NO_CO;
                if (powerMode != m_epoch.coPowerModes[coSlotIndex])
                {
                    return false;
                }
                Unit* pCoUnit = pCO != nullptr ? pCO->getCOUnit() : nullptr;
                const bool onBoard = pCoUnit != nullptr && pCoUnit->getTerrain() != nullptr;
                const qint32 coX = onBoard ? pCoUnit->getX() : -1;
                const qint32 coY = onBoard ? pCoUnit->getY() : -1;
                const std::size_t coordBase = coSlotIndex * 2;
                if (coX != m_epoch.coUnitCoords[coordBase] || coY != m_epoch.coUnitCoords[coordBase + 1])
                {
                    return false;
                }
                if (pCO == nullptr)
                {
                    if (!m_epoch.coIds[qSlot].isEmpty() || !m_epoch.coPerks[qSlot].isEmpty())
                    {
                        return false;
                    }
                    continue;
                }
                if (pCO->getCoID() != m_epoch.coIds[qSlot])
                {
                    return false;
                }
                const QStringList perks = pCO->getPerkList();
                const QString & expectedPerks = m_epoch.coPerks[qSlot];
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
        return static_cast<qsizetype>(coSlotIndex) == m_epoch.coIds.size();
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
            m_epochHasTerrainMod = mapHasTerrainMovementModifier();
        }
        if (!m_epochHasCoMoveMod.has_value())
        {
            m_epochHasCoMoveMod = mapHasCoMovementModifier(map);
        }
        if (!m_epochHasWeatherMod.has_value())
        {
            m_epochHasWeatherMod = mapHasWeatherMovementModifier(map);
        }
        BuiltMobilityGrid built = buildMobilityGrid(
            map, owner, unitId, *m_epochHasTerrainMod, *m_epochHasCoMoveMod, *m_epochHasWeatherMod);
        ++m_buildCount;
        std::size_t gridIndex = m_grids.size();
        for (std::size_t candidate = 0; candidate < m_grids.size(); ++candidate)
        {
            if (*m_grids[candidate] == built.grid)
            {
                gridIndex = candidate;
                break;
            }
        }
        if (gridIndex == m_grids.size())
        {
            m_grids.push_back(std::make_unique<MobilityCostGrid>(std::move(built.grid)));
        }
        m_entries.push_back(Entry{
            profile,
            gridIndex,
            std::move(built.defaultMovementType),
            built.pureBaseCosts,
            built.vanillaMovementTable,
        });
        return m_entries.size() - 1;
    }

    SingleTurnMoveMap::SingleTurnMoveMap(MobilityFieldCache & cache,
                                         GameMap & map,
                                         Unit & unit,
                                         Player & viewer,
                                         const QSet<qint32>* pIgnoredEnemyIds)
    {
        const TilePoint origin{unit.Unit::getX(), unit.Unit::getY()};
        const MobilityFieldCache::UnitGridQuery query = cache.queryForUnit(map, unit);
        if (query.exactForUnit && query.pGrid != nullptr && map.onMap(origin.x, origin.y))
        {
            const qint32 baseMovepoints = unit.getMovementpoints(QPoint(origin.x, origin.y));
            if (baseMovepoints >= 0)
            {
                const qint32 mp = effectiveSingleTurnMovePoints(unit, baseMovepoints);
                std::vector<std::uint64_t> blockedWords;
                populateEnemyBlockedWords(map, unit, viewer, pIgnoredEnemyIds, *query.pGrid, blockedWords);
                m_fastField.explore(*query.pGrid, origin, mp, blockedWords);
                m_usesFastField = true;
                return;
            }
        }
        m_pFallbackPfs = std::make_unique<UnitPathFindingSystem>(&map, &unit, &viewer);
        if (pIgnoredEnemyIds != nullptr && !pIgnoredEnemyIds->isEmpty())
        {
            m_pFallbackPfs->setIgnoredEnemyUnits(*pIgnoredEnemyIds);
        }
        m_pFallbackPfs->explore();
    }

    SingleTurnMoveMap::~SingleTurnMoveMap() = default;

    bool SingleTurnMoveMap::isReachable(qint32 x, qint32 y) const
    {
        if (m_usesFastField)
        {
            return m_fastField.isReachable(x, y);
        }
        return m_pFallbackPfs != nullptr && m_pFallbackPfs->isReachable(x, y);
    }

    std::vector<QPoint> SingleTurnMoveMap::getAllNodePointsFast(qint32 exclusiveBound) const
    {
        if (m_usesFastField)
        {
            const std::vector<TilePoint> nodes = m_fastField.reachableNodes(exclusiveBound);
            std::vector<QPoint> points;
            points.reserve(nodes.size());
            for (const TilePoint & node : nodes)
            {
                points.emplace_back(node.x, node.y);
            }
            return points;
        }
        if (m_pFallbackPfs != nullptr)
        {
            return m_pFallbackPfs->getAllNodePointsFast(exclusiveBound);
        }
        return {};
    }

    std::vector<QPoint> SingleTurnMoveMap::getPathFast(qint32 x, qint32 y) const
    {
        if (m_usesFastField)
        {
            const std::vector<TilePoint> tiles = m_fastField.pathReversed(x, y);
            std::vector<QPoint> points;
            points.reserve(tiles.size());
            for (const TilePoint & tile : tiles)
            {
                points.emplace_back(tile.x, tile.y);
            }
            return points;
        }
        if (m_pFallbackPfs != nullptr)
        {
            return m_pFallbackPfs->getPathFast(x, y);
        }
        return {};
    }

    qint32 SingleTurnMoveMap::getCosts(const std::vector<QPoint> & path) const
    {
        if (m_usesFastField)
        {
            if (path.size() <= 1)
            {
                return 0;
            }
            const qint32 cost = m_fastField.targetCost(path.front().x(), path.front().y());
            return cost >= 0 ? cost : 0;
        }
        if (m_pFallbackPfs != nullptr)
        {
            return m_pFallbackPfs->getCosts(path);
        }
        return 0;
    }

    bool canUnitStandOnBaseTile(const MobilityFieldCache::UnitGridQuery & query, Unit & unit, qint32 x, qint32 y)
    {
        if (query.canUseSelfPassable && query.pGrid != nullptr)
        {
            return query.pGrid->selfPassable(x, y);
        }
        return unit.getBaseMovementCosts(x, y, x, y) > 0;
    }

    bool canUnitStepBaseTile(const MobilityFieldCache::UnitGridQuery & query,
                             Unit & unit,
                             qint32 toX,
                             qint32 toY,
                             qint32 fromX,
                             qint32 fromY)
    {
        const qint32 manhattan = std::abs(toX - fromX) + std::abs(toY - fromY);
        if (manhattan == 1 && query.exactForUnit && query.pGrid != nullptr)
        {
            const EntryDirection dir = entryDirection(fromX, fromY, toX, toY);
            return query.pGrid->cost(toX, toY, dir) > 0;
        }
        return unit.getBaseMovementCosts(toX, toY, fromX, fromY) > 0;
    }
}
