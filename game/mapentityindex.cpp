#include "game/mapentityindex.h"

#include <algorithm>

#include "coreengine/gameconsole.h"
#include "coreengine/interpreter.h"
#include "coreengine/qmlvector.h"
#include "game/building.h"
#include "game/gamemap.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"

namespace
{
    constexpr std::array<JsCallbackId, MapEntityIndex::BUILDING_BONUS_CALLBACK_COUNT> BUILDING_BONUS_CALLBACK_IDS = {
        JsCallbackId::GetOffensiveBonus,
        JsCallbackId::GetDefensiveBonus,
        JsCallbackId::GetVisionBonus,
        JsCallbackId::GetCostReduction,
        JsCallbackId::GetPowerChargeBonus
    };

    constexpr std::uint64_t HASH_MIX_MULT_1 = 0x9E3779B97F4A7C15ULL;
    constexpr std::uint64_t HASH_MIX_MULT_2 = 0xBF58476D1CE4E5B9ULL;
    constexpr std::uint64_t HASH_MIX_MULT_3 = 0x94D049BB133111EBULL;
    constexpr unsigned int HASH_MIX_SHIFT_1 = 30U;
    constexpr unsigned int HASH_MIX_SHIFT_2 = 27U;
    constexpr unsigned int HASH_MIX_SHIFT_3 = 31U;

    JsCallbackId callbackIdForBuildingBonus(BuildingBonusCallback callback)
    {
        const std::size_t idx = static_cast<std::size_t>(callback);
        if (idx < BUILDING_BONUS_CALLBACK_IDS.size())
        {
            return BUILDING_BONUS_CALLBACK_IDS[idx];
        }
        return JsCallbackId::GetOffensiveBonus;
    }

    template <typename EntityT, typename FetchSpanFn, typename KeyFn, typename ReserveFn, typename EmitFn>
    void collectAndMergeOrdered(std::span<const std::size_t> buckets,
                                FetchSpanFn&& fetchSpan,
                                KeyFn&& keyFn,
                                ReserveFn&& reserveFn,
                                EmitFn&& emitFn)
    {
        std::array<std::span<EntityT* const>, MapEntityIndex::INLINE_MERGE_BUCKETS> inlineActive;
        std::vector<std::span<EntityT* const>> heapActive;
        std::size_t activeCount = 0;
        std::size_t total = 0;
        for (std::size_t bucket : buckets)
        {
            const std::span<EntityT* const> span = fetchSpan(bucket);
            if (!span.empty())
            {
                if (heapActive.empty() && activeCount < MapEntityIndex::INLINE_MERGE_BUCKETS)
                {
                    inlineActive[activeCount++] = span;
                }
                else
                {
                    if (heapActive.empty())
                    {
                        heapActive.assign(inlineActive.begin(), inlineActive.begin() + activeCount);
                    }
                    heapActive.push_back(span);
                    ++activeCount;
                }
                total += span.size();
            }
        }
        if (total == 0)
        {
            return;
        }
        reserveFn(total);
        const std::span<const std::span<EntityT* const>> active = heapActive.empty()
            ? std::span<const std::span<EntityT* const>>(inlineActive.data(), activeCount)
            : std::span<const std::span<EntityT* const>>(heapActive.data(), heapActive.size());
        if (active.size() == 1)
        {
            for (EntityT* pEntity : active[0])
            {
                emitFn(pEntity);
            }
            return;
        }
        std::array<std::size_t, MapEntityIndex::INLINE_MERGE_BUCKETS> inlineCursors{};
        std::array<std::int64_t, MapEntityIndex::INLINE_MERGE_BUCKETS> inlineHeadKeys{};
        std::vector<std::size_t> heapCursors;
        std::vector<std::int64_t> heapHeadKeys;
        std::size_t* pCursors = inlineCursors.data();
        std::int64_t* pHeadKeys = inlineHeadKeys.data();
        if (active.size() > MapEntityIndex::INLINE_MERGE_BUCKETS)
        {
            heapCursors.assign(active.size(), 0);
            heapHeadKeys.resize(active.size());
            pCursors = heapCursors.data();
            pHeadKeys = heapHeadKeys.data();
        }
        for (std::size_t i = 0; i < active.size(); ++i)
        {
            pHeadKeys[i] = keyFn(active[i][0]);
        }
        for (std::size_t produced = 0; produced < total; ++produced)
        {
            std::size_t bestIdx = active.size();
            std::int64_t bestKey = std::numeric_limits<std::int64_t>::max();
            for (std::size_t i = 0; i < active.size(); ++i)
            {
                if (pHeadKeys[i] < bestKey)
                {
                    bestKey = pHeadKeys[i];
                    bestIdx = i;
                }
            }
            const std::size_t cur = pCursors[bestIdx]++;
            emitFn(active[bestIdx][cur]);
            if (pCursors[bestIdx] < active[bestIdx].size())
            {
                pHeadKeys[bestIdx] = keyFn(active[bestIdx][pCursors[bestIdx]]);
            }
            else
            {
                pHeadKeys[bestIdx] = std::numeric_limits<std::int64_t>::max();
            }
        }
    }
}

void MapEntityIndex::clear()
{
    for (auto & bucket : m_buildingsByOwner)
    {
        for (Building* pBuilding : bucket)
        {
            if (pBuilding != nullptr)
            {
                pBuilding->resetIndexedLocation();
            }
        }
        bucket.clear();
    }
    m_buildingsByOwner.clear();
    m_buildingCallbackSubsets.clear();

    for (auto & bucket : m_unitsByOwner)
    {
        for (Unit* pUnit : bucket.units)
        {
            if (pUnit != nullptr)
            {
                pUnit->resetIndexedLocation();
            }
        }
        bucket.units.clear();
        bucket.sorted = true;
    }
    m_unitsByOwner.clear();
    m_mapWidth = 0;
    m_buildingOwnerHash = 0;
    ++m_buildingGeneration;
}

void MapEntityIndex::setMapWidth(qint32 mapWidth)
{
    m_mapWidth = mapWidth > 0 ? mapWidth : 0;
}

void MapEntityIndex::rebuildFromMap(const GameMap& map)
{
    clear();
    const qint32 width = map.getMapWidth();
    const qint32 height = map.getMapHeight();
    m_mapWidth = width > 0 ? width : 0;
    const std::size_t bucketCount = static_cast<std::size_t>(std::max<qint32>(0, map.getPlayerCount())) + PLAYER_BUCKET_OFFSET;
    m_buildingsByOwner.resize(bucketCount);
    m_buildingCallbackSubsets.resize(bucketCount);
    m_unitsByOwner.resize(bucketCount);

    for (qint32 y = 0; y < height; ++y)
    {
        for (qint32 x = 0; x < width; ++x)
        {
            Terrain* pTerrain = map.getTerrain(x, y);
            if (pTerrain == nullptr)
            {
                continue;
            }
            Building* pBuilding = pTerrain->getBuilding();
            if (pBuilding != nullptr && pBuilding->getTerrain() == pTerrain)
            {
                const std::size_t bucket = bucketForOwner(pBuilding->getOwner());
                if (bucket != INVALID_ENTITY_BUCKET)
                {
                    ensureBuildingBucket(bucket);
                    const std::int64_t key = buildingTileKey(pBuilding);
                    m_buildingsByOwner[bucket].push_back(pBuilding);
                    pBuilding->setIndexedLocation(bucket, key);
                    m_buildingOwnerHash ^= mixBuildingOwnerEntry(key, bucket);
                }
            }
            Unit* pUnit = pTerrain->getUnit();
            if (pUnit != nullptr)
            {
                const std::size_t bucket = bucketForOwner(pUnit->getOwner());
                if (bucket != INVALID_ENTITY_BUCKET)
                {
                    ensureUnitBucket(bucket);
                    auto & unitVec = m_unitsByOwner[bucket].units;
                    const std::size_t slot = unitVec.size();
                    unitVec.push_back(pUnit);
                    pUnit->setIndexedLocation(bucket, slot);
                }
            }
        }
    }
    for (auto & bucket : m_unitsByOwner)
    {
        bucket.sorted = true;
    }
    ++m_buildingGeneration;
}

void MapEntityIndex::prepareForReadOnlyAccess()
{
    for (std::size_t bucket = 0; bucket < m_unitsByOwner.size(); ++bucket)
    {
        ensureUnitBucketSorted(bucket);
    }
    Interpreter* pInterpreter = Interpreter::exists() ? Interpreter::getInstance() : nullptr;
    if (pInterpreter == nullptr)
    {
        return;
    }
    const std::uint64_t scriptEpoch = Interpreter::currentScriptEpoch();
    for (std::size_t bucket = 0; bucket < m_buildingsByOwner.size(); ++bucket)
    {
        for (std::size_t slot = 0; slot < BUILDING_BONUS_CALLBACK_COUNT; ++slot)
        {
            const auto cb = static_cast<BuildingBonusCallback>(slot);
            const auto & cache = m_buildingCallbackSubsets[bucket][slot];
            if (!cache.valid ||
                cache.buildingGeneration != m_buildingGeneration ||
                cache.scriptEpoch != scriptEpoch)
            {
                rebuildCallbackSubset(bucket, cb, scriptEpoch);
            }
        }
    }
}

void MapEntityIndex::onBuildingPlaced(Building* pBuilding)
{
    if (pBuilding == nullptr)
    {
        return;
    }
    if (pBuilding->indexedOwnerBucket() != INVALID_ENTITY_BUCKET)
    {
        onBuildingRemoved(pBuilding);
    }
    const std::size_t bucket = bucketForOwner(pBuilding->getOwner());
    if (bucket == INVALID_ENTITY_BUCKET)
    {
        return;
    }
    ensureBuildingBucket(bucket);
    auto & vec = m_buildingsByOwner[bucket];
    const std::int64_t key = buildingTileKey(pBuilding);
    auto it = std::lower_bound(vec.begin(), vec.end(), key, [this](const Building* pExisting, std::int64_t targetKey)
    {
        return buildingTileKey(pExisting) < targetKey;
    });
    vec.insert(it, pBuilding);
    pBuilding->setIndexedLocation(bucket, key);
    m_buildingOwnerHash ^= mixBuildingOwnerEntry(key, bucket);
    ++m_buildingGeneration;
}

void MapEntityIndex::onBuildingRemoved(Building* pBuilding)
{
    if (pBuilding == nullptr)
    {
        return;
    }
    const std::size_t bucket = pBuilding->indexedOwnerBucket();
    if (bucket == INVALID_ENTITY_BUCKET)
    {
        return;
    }
    if (bucket >= m_buildingsByOwner.size())
    {
        CONSOLE_PRINT("MapEntityIndex::onBuildingRemoved bucket out of range", GameConsole::eERROR);
        pBuilding->resetIndexedLocation();
        return;
    }
    auto & vec = m_buildingsByOwner[bucket];
    const std::int64_t storedKey = pBuilding->indexedTileKey();
    auto it = std::lower_bound(vec.begin(), vec.end(), storedKey, [this](const Building* pExisting, std::int64_t targetKey)
    {
        return buildingTileKey(pExisting) < targetKey;
    });
    bool removed = false;
    while (it != vec.end() && buildingTileKey(*it) == storedKey)
    {
        if (*it == pBuilding)
        {
            vec.erase(it);
            removed = true;
            break;
        }
        ++it;
    }
    if (!removed)
    {
        auto fallbackIt = std::find(vec.begin(), vec.end(), pBuilding);
        if (fallbackIt != vec.end())
        {
            vec.erase(fallbackIt);
            removed = true;
        }
        else
        {
            CONSOLE_PRINT("MapEntityIndex::onBuildingRemoved building missing from indexed bucket", GameConsole::eERROR);
        }
    }
    if (removed)
    {
        m_buildingOwnerHash ^= mixBuildingOwnerEntry(storedKey, bucket);
        ++m_buildingGeneration;
    }
    pBuilding->resetIndexedLocation();
}

void MapEntityIndex::onBuildingOwnerChanged(Building* pBuilding)
{
    if (pBuilding == nullptr || pBuilding->indexedOwnerBucket() == INVALID_ENTITY_BUCKET)
    {
        return;
    }
    const std::size_t oldBucket = pBuilding->indexedOwnerBucket();
    const std::size_t newBucket = bucketForOwner(pBuilding->getOwner());
    if (oldBucket == newBucket)
    {
        return;
    }
    onBuildingRemoved(pBuilding);
    onBuildingPlaced(pBuilding);
}

void MapEntityIndex::onUnitPlaced(Unit* pUnit)
{
    if (pUnit == nullptr)
    {
        return;
    }
    if (pUnit->indexedOwnerBucket() != INVALID_ENTITY_BUCKET)
    {
        onUnitRemoved(pUnit);
    }
    const std::size_t bucket = bucketForOwner(pUnit->getOwner());
    if (bucket == INVALID_ENTITY_BUCKET)
    {
        return;
    }
    ensureUnitBucket(bucket);
    auto & unitBucket = m_unitsByOwner[bucket];
    if (unitBucket.sorted && !unitBucket.units.empty())
    {
        if (unitTileKey(unitBucket.units.back()) > unitTileKey(pUnit))
        {
            unitBucket.sorted = false;
        }
    }
    const std::size_t slot = unitBucket.units.size();
    unitBucket.units.push_back(pUnit);
    pUnit->setIndexedLocation(bucket, slot);
}

void MapEntityIndex::onUnitRemoved(Unit* pUnit)
{
    if (pUnit == nullptr)
    {
        return;
    }
    const std::size_t bucket = pUnit->indexedOwnerBucket();
    if (bucket == INVALID_ENTITY_BUCKET)
    {
        return;
    }
    const std::size_t slot = pUnit->indexedUnitSlot();
    if (bucket >= m_unitsByOwner.size() ||
        slot >= m_unitsByOwner[bucket].units.size() ||
        m_unitsByOwner[bucket].units[slot] != pUnit)
    {
        CONSOLE_PRINT("MapEntityIndex::onUnitRemoved unit slot mismatch", GameConsole::eERROR);
        pUnit->resetIndexedLocation();
        return;
    }
    auto & unitBucket = m_unitsByOwner[bucket];
    const std::size_t lastSlot = unitBucket.units.size() - 1;
    if (slot != lastSlot)
    {
        Unit* pMoved = unitBucket.units[lastSlot];
        unitBucket.units[slot] = pMoved;
        pMoved->setIndexedLocation(bucket, slot);
        unitBucket.sorted = false;
    }
    unitBucket.units.pop_back();
    pUnit->resetIndexedLocation();
}

void MapEntityIndex::onUnitOwnerChanged(Unit* pUnit)
{
    if (pUnit == nullptr || pUnit->indexedOwnerBucket() == INVALID_ENTITY_BUCKET)
    {
        return;
    }
    const std::size_t oldBucket = pUnit->indexedOwnerBucket();
    const std::size_t newBucket = bucketForOwner(pUnit->getOwner());
    if (oldBucket == newBucket)
    {
        return;
    }
    onUnitRemoved(pUnit);
    onUnitPlaced(pUnit);
}

std::span<Building* const> MapEntityIndex::buildingsForOwner(const Player* pOwner) const
{
    const std::size_t bucket = bucketForOwner(pOwner);
    return buildingsForBucket(bucket);
}

std::span<Building* const> MapEntityIndex::buildingsForBucket(std::size_t bucket) const
{
    if (bucket < m_buildingsByOwner.size())
    {
        return m_buildingsByOwner[bucket];
    }
    return {};
}

std::span<const std::vector<Building*>> MapEntityIndex::allBuildingBuckets() const
{
    return m_buildingsByOwner;
}

std::span<Building* const> MapEntityIndex::ownedBuildingsWithCallback(const Player* pOwner, BuildingBonusCallback callback)
{
    const std::size_t bucket = bucketForOwner(pOwner);
    const std::size_t slot = static_cast<std::size_t>(callback);
    if (bucket >= m_buildingsByOwner.size() || slot >= BUILDING_BONUS_CALLBACK_COUNT)
    {
        return {};
    }
    if (m_buildingsByOwner[bucket].empty())
    {
        return {};
    }
    Interpreter* pInterpreter = Interpreter::exists() ? Interpreter::getInstance() : nullptr;
    if (pInterpreter == nullptr)
    {
        return m_buildingsByOwner[bucket];
    }
    const std::uint64_t scriptEpoch = Interpreter::currentScriptEpoch();
    auto & cache = m_buildingCallbackSubsets[bucket][slot];
    if (!cache.valid ||
        cache.buildingGeneration != m_buildingGeneration ||
        cache.scriptEpoch != scriptEpoch)
    {
        rebuildCallbackSubset(bucket, callback, scriptEpoch);
    }
    return cache.buildings;
}

std::span<Building* const> MapEntityIndex::ownedBuildingsWithCallbackPrepared(const Player* pOwner, BuildingBonusCallback callback) const
{
    const std::size_t bucket = bucketForOwner(pOwner);
    const std::size_t slot = static_cast<std::size_t>(callback);
    if (bucket >= m_buildingCallbackSubsets.size() || slot >= BUILDING_BONUS_CALLBACK_COUNT)
    {
        return {};
    }
    const auto & cache = m_buildingCallbackSubsets[bucket][slot];
    if (cache.valid &&
        cache.buildingGeneration == m_buildingGeneration &&
        cache.scriptEpoch == Interpreter::currentScriptEpoch())
    {
        return cache.buildings;
    }
    return buildingsForBucket(bucket);
}

std::span<Unit* const> MapEntityIndex::unitsForOwnerUnordered(const Player* pOwner) const
{
    const std::size_t bucket = bucketForOwner(pOwner);
    if (bucket < m_unitsByOwner.size())
    {
        return m_unitsByOwner[bucket].units;
    }
    return {};
}

std::span<Unit* const> MapEntityIndex::unitsForOwnerOrdered(const Player* pOwner)
{
    const std::size_t bucket = bucketForOwner(pOwner);
    if (bucket >= m_unitsByOwner.size())
    {
        return {};
    }
    ensureUnitBucketSorted(bucket);
    return m_unitsByOwner[bucket].units;
}

std::span<Unit* const> MapEntityIndex::unitsForOwnerOrderedConst(const Player* pOwner) const
{
    const std::size_t bucket = bucketForOwner(pOwner);
    if (bucket < m_unitsByOwner.size())
    {
        if (!m_unitsByOwner[bucket].sorted)
        {
            CONSOLE_PRINT("MapEntityIndex::unitsForOwnerOrderedConst called on unsorted bucket", GameConsole::eERROR);
            Q_ASSERT(m_unitsByOwner[bucket].sorted);
        }
        return m_unitsByOwner[bucket].units;
    }
    return {};
}

std::span<const MapEntityIndex::UnitBucket> MapEntityIndex::allUnitBuckets() const
{
    return m_unitsByOwner;
}

void MapEntityIndex::collectBuildingsOrdered(std::span<const std::size_t> buckets, std::vector<Building*>& out) const
{
    out.clear();
    collectAndMergeOrdered<Building>(
        buckets,
        [this](std::size_t bucket) { return buildingsForBucket(bucket); },
        [this](const Building* pBuilding) { return buildingTileKey(pBuilding); },
        [&out](std::size_t total) { out.reserve(total); },
        [&out](Building* pBuilding) { out.push_back(pBuilding); });
}

void MapEntityIndex::collectBuildingsOrdered(std::span<const std::size_t> buckets, QmlVectorBuilding& out) const
{
    collectAndMergeOrdered<Building>(
        buckets,
        [this](std::size_t bucket) { return buildingsForBucket(bucket); },
        [this](const Building* pBuilding) { return buildingTileKey(pBuilding); },
        [&out](std::size_t total) { out.reserve(total); },
        [&out](Building* pBuilding) { out.append(pBuilding); });
}

void MapEntityIndex::collectUnitsOrdered(std::span<const std::size_t> buckets, std::vector<Unit*>& out)
{
    out.clear();
    collectAndMergeOrdered<Unit>(
        buckets,
        [this](std::size_t bucket) -> std::span<Unit* const>
        {
            if (bucket < m_unitsByOwner.size() && !m_unitsByOwner[bucket].units.empty())
            {
                ensureUnitBucketSorted(bucket);
                return m_unitsByOwner[bucket].units;
            }
            return {};
        },
        [this](const Unit* pUnit) { return unitTileKey(pUnit); },
        [&out](std::size_t total) { out.reserve(total); },
        [&out](Unit* pUnit) { out.push_back(pUnit); });
}

void MapEntityIndex::collectUnitsOrdered(std::span<const std::size_t> buckets, QmlVectorUnit& out)
{
    collectAndMergeOrdered<Unit>(
        buckets,
        [this](std::size_t bucket) -> std::span<Unit* const>
        {
            if (bucket < m_unitsByOwner.size() && !m_unitsByOwner[bucket].units.empty())
            {
                ensureUnitBucketSorted(bucket);
                return m_unitsByOwner[bucket].units;
            }
            return {};
        },
        [this](const Unit* pUnit) { return unitTileKey(pUnit); },
        [&out](std::size_t total) { out.reserve(total); },
        [&out](Unit* pUnit) { out.append(pUnit); });
}

std::size_t MapEntityIndex::bucketForOwner(const Player* pOwner) const
{
    if (pOwner == nullptr)
    {
        return NEUTRAL_BUCKET_INDEX;
    }
    const qint32 playerId = pOwner->resolvePlayerID();
    if (playerId < 0)
    {
        CONSOLE_PRINT("MapEntityIndex::bucketForOwner received unindexed player id", GameConsole::eERROR);
        return INVALID_ENTITY_BUCKET;
    }
    return static_cast<std::size_t>(playerId) + PLAYER_BUCKET_OFFSET;
}

std::uint64_t MapEntityIndex::buildingGeneration() const
{
    return m_buildingGeneration;
}

std::uint64_t MapEntityIndex::buildingOwnerHash() const
{
    return m_buildingOwnerHash;
}

bool MapEntityIndex::verifyAgainstMap(const GameMap& map) const
{
    const qint32 width = map.getMapWidth();
    const qint32 height = map.getMapHeight();
    if (m_mapWidth != width)
    {
        CONSOLE_PRINT("MapEntityIndex::verifyAgainstMap mapWidth mismatch", GameConsole::eERROR);
        return false;
    }
    const std::size_t expectedBuckets = static_cast<std::size_t>(std::max<qint32>(0, map.getPlayerCount())) + PLAYER_BUCKET_OFFSET;
    std::vector<std::vector<Building*>> expectedBuildings(expectedBuckets);
    std::vector<std::vector<Unit*>> expectedUnits(expectedBuckets);
    std::uint64_t expectedHash = 0;

    for (qint32 y = 0; y < height; ++y)
    {
        for (qint32 x = 0; x < width; ++x)
        {
            Terrain* pTerrain = map.getTerrain(x, y);
            if (pTerrain == nullptr)
            {
                continue;
            }
            Building* pBuilding = pTerrain->getBuilding();
            if (pBuilding != nullptr && pBuilding->getTerrain() == pTerrain)
            {
                const std::size_t bucket = bucketForOwner(pBuilding->getOwner());
                if (bucket >= expectedBuckets)
                {
                    CONSOLE_PRINT("MapEntityIndex::verifyAgainstMap building owner bucket out of range", GameConsole::eERROR);
                    return false;
                }
                const std::int64_t expectedKey = static_cast<std::int64_t>(y) * width + x;
                if (pBuilding->indexedOwnerBucket() != bucket || pBuilding->indexedTileKey() != expectedKey)
                {
                    CONSOLE_PRINT("MapEntityIndex::verifyAgainstMap building indexed location mismatch", GameConsole::eERROR);
                    return false;
                }
                expectedBuildings[bucket].push_back(pBuilding);
                expectedHash ^= mixBuildingOwnerEntry(expectedKey, bucket);
            }
            Unit* pUnit = pTerrain->getUnit();
            if (pUnit != nullptr)
            {
                const std::size_t bucket = bucketForOwner(pUnit->getOwner());
                if (bucket >= expectedBuckets)
                {
                    CONSOLE_PRINT("MapEntityIndex::verifyAgainstMap unit owner bucket out of range", GameConsole::eERROR);
                    return false;
                }
                const std::size_t slot = pUnit->indexedUnitSlot();
                if (pUnit->indexedOwnerBucket() != bucket ||
                    bucket >= m_unitsByOwner.size() ||
                    slot >= m_unitsByOwner[bucket].units.size() ||
                    m_unitsByOwner[bucket].units[slot] != pUnit)
                {
                    CONSOLE_PRINT("MapEntityIndex::verifyAgainstMap unit indexed slot mismatch", GameConsole::eERROR);
                    return false;
                }
                expectedUnits[bucket].push_back(pUnit);
            }
        }
    }

    if (m_buildingOwnerHash != expectedHash)
    {
        CONSOLE_PRINT("MapEntityIndex::verifyAgainstMap buildingOwnerHash mismatch", GameConsole::eERROR);
        return false;
    }

    const std::size_t maxBuildingBuckets = std::max(expectedBuckets, m_buildingsByOwner.size());
    for (std::size_t b = 0; b < maxBuildingBuckets; ++b)
    {
        const auto actual = buildingsForBucket(b);
        const std::vector<Building*>* pExpected = (b < expectedBuckets) ? &expectedBuildings[b] : nullptr;
        const std::size_t expectedSize = pExpected != nullptr ? pExpected->size() : 0;
        if (actual.size() != expectedSize)
        {
            CONSOLE_PRINT("MapEntityIndex::verifyAgainstMap building bucket size mismatch", GameConsole::eERROR);
            return false;
        }
        for (std::size_t i = 0; i < expectedSize; ++i)
        {
            if (actual[i] != (*pExpected)[i])
            {
                CONSOLE_PRINT("MapEntityIndex::verifyAgainstMap building order mismatch", GameConsole::eERROR);
                return false;
            }
        }
    }

    const std::size_t maxUnitBuckets = std::max(expectedBuckets, m_unitsByOwner.size());
    for (std::size_t b = 0; b < maxUnitBuckets; ++b)
    {
        const std::size_t actualSize = (b < m_unitsByOwner.size()) ? m_unitsByOwner[b].units.size() : 0;
        const std::size_t expectedSize = (b < expectedBuckets) ? expectedUnits[b].size() : 0;
        if (actualSize != expectedSize)
        {
            CONSOLE_PRINT("MapEntityIndex::verifyAgainstMap unit bucket size mismatch", GameConsole::eERROR);
            return false;
        }
        if (expectedSize == 0)
        {
            continue;
        }
        if (m_unitsByOwner[b].sorted)
        {
            for (std::size_t i = 0; i < expectedSize; ++i)
            {
                if (m_unitsByOwner[b].units[i] != expectedUnits[b][i])
                {
                    CONSOLE_PRINT("MapEntityIndex::verifyAgainstMap sorted unit order mismatch", GameConsole::eERROR);
                    return false;
                }
            }
        }
        else
        {
            std::vector<Unit*> actualSorted = m_unitsByOwner[b].units;
            std::sort(actualSorted.begin(), actualSorted.end(), [this](const Unit* pLhs, const Unit* pRhs)
            {
                return unitTileKey(pLhs) < unitTileKey(pRhs);
            });
            if (actualSorted != expectedUnits[b])
            {
                CONSOLE_PRINT("MapEntityIndex::verifyAgainstMap unsorted unit set mismatch", GameConsole::eERROR);
                return false;
            }
        }
    }
    return true;
}

void MapEntityIndex::ensureBuildingBucket(std::size_t bucket)
{
    if (bucket >= m_buildingsByOwner.size())
    {
        m_buildingsByOwner.resize(bucket + 1);
        m_buildingCallbackSubsets.resize(bucket + 1);
    }
}

void MapEntityIndex::ensureUnitBucket(std::size_t bucket)
{
    if (bucket >= m_unitsByOwner.size())
    {
        m_unitsByOwner.resize(bucket + 1);
    }
}

void MapEntityIndex::ensureUnitBucketSorted(std::size_t bucket)
{
    auto & unitBucket = m_unitsByOwner[bucket];
    if (unitBucket.sorted)
    {
        return;
    }
    std::sort(unitBucket.units.begin(), unitBucket.units.end(), [this](const Unit* pLhs, const Unit* pRhs)
    {
        return unitTileKey(pLhs) < unitTileKey(pRhs);
    });
    for (std::size_t i = 0; i < unitBucket.units.size(); ++i)
    {
        unitBucket.units[i]->setIndexedLocation(bucket, i);
    }
    unitBucket.sorted = true;
}

void MapEntityIndex::rebuildCallbackSubset(std::size_t bucket, BuildingBonusCallback callback, std::uint64_t scriptEpoch)
{
    const std::size_t slot = static_cast<std::size_t>(callback);
    auto & cache = m_buildingCallbackSubsets[bucket][slot];
    cache.buildings.clear();
    Interpreter* pInterpreter = Interpreter::exists() ? Interpreter::getInstance() : nullptr;
    if (pInterpreter != nullptr)
    {
        const JsCallbackId callbackId = callbackIdForBuildingBonus(callback);
        JsCallbackRegistry& registry = pInterpreter->callbackRegistry();
        for (Building* pBuilding : m_buildingsByOwner[bucket])
        {
            if (pBuilding != nullptr && registry.hasCallableSlot(pBuilding->m_jsObjectRef, pBuilding->getBuildingID(), callbackId))
            {
                cache.buildings.push_back(pBuilding);
            }
        }
    }
    cache.buildingGeneration = m_buildingGeneration;
    cache.scriptEpoch = scriptEpoch;
    cache.valid = true;
}

std::int64_t MapEntityIndex::buildingTileKey(const Building* pBuilding) const
{
    return static_cast<std::int64_t>(pBuilding->Building::getY()) * static_cast<std::int64_t>(m_mapWidth) +
           static_cast<std::int64_t>(pBuilding->Building::getX());
}

std::int64_t MapEntityIndex::unitTileKey(const Unit* pUnit) const
{
    return static_cast<std::int64_t>(pUnit->Unit::getY()) * static_cast<std::int64_t>(m_mapWidth) +
           static_cast<std::int64_t>(pUnit->Unit::getX());
}

std::uint64_t MapEntityIndex::mixBuildingOwnerEntry(std::int64_t tileIdx, std::size_t bucket)
{
    // SplitMix64 mixing keeps XOR order-independent across incremental edits and full rebuilds.
    std::uint64_t z = (static_cast<std::uint64_t>(tileIdx) + 1ULL) * HASH_MIX_MULT_1 ^
                      (static_cast<std::uint64_t>(bucket) + 1ULL) * HASH_MIX_MULT_2;
    z = (z ^ (z >> HASH_MIX_SHIFT_1)) * HASH_MIX_MULT_2;
    z = (z ^ (z >> HASH_MIX_SHIFT_2)) * HASH_MIX_MULT_3;
    return z ^ (z >> HASH_MIX_SHIFT_3);
}
