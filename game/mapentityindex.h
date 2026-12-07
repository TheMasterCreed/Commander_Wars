#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include <QtGlobal>

class Building;
class GameMap;
class Player;
class QmlVectorBuilding;
class QmlVectorUnit;
class Unit;

enum class BuildingBonusCallback : std::uint8_t
{
    GetOffensiveBonus = 0,
    GetDefensiveBonus,
    GetVisionBonus,
    GetCostReduction,
    GetPowerChargeBonus,
    Count
};

class MapEntityIndex
{
public:
    static constexpr std::size_t NEUTRAL_BUCKET_INDEX = 0;
    static constexpr std::size_t PLAYER_BUCKET_OFFSET = 1;
    static constexpr std::size_t INVALID_ENTITY_BUCKET = std::numeric_limits<std::size_t>::max();
    static constexpr std::size_t INVALID_ENTITY_SLOT = std::numeric_limits<std::size_t>::max();
    static constexpr std::int64_t INVALID_ENTITY_TILE_KEY = -1;
    static constexpr std::size_t INLINE_MERGE_BUCKETS = 16;
    static constexpr std::size_t BUILDING_BONUS_CALLBACK_COUNT = static_cast<std::size_t>(BuildingBonusCallback::Count);

    struct UnitBucket
    {
        std::vector<Unit*> units;
        bool sorted{true};
    };

    MapEntityIndex() = default;
    MapEntityIndex(const MapEntityIndex&) = delete;
    MapEntityIndex& operator=(const MapEntityIndex&) = delete;

    void clear();
    void setMapWidth(qint32 mapWidth);
    void rebuildFromMap(const GameMap& map);
    void prepareForReadOnlyAccess();

    void onBuildingPlaced(Building* pBuilding);
    void onBuildingRemoved(Building* pBuilding);
    void onBuildingOwnerChanged(Building* pBuilding);

    void onUnitPlaced(Unit* pUnit);
    void onUnitRemoved(Unit* pUnit);
    void onUnitOwnerChanged(Unit* pUnit);

    std::span<Building* const> buildingsForOwner(const Player* pOwner) const;
    std::span<Building* const> buildingsForBucket(std::size_t bucket) const;
    std::span<const std::vector<Building*>> allBuildingBuckets() const;

    std::span<Building* const> ownedBuildingsWithCallback(const Player* pOwner, BuildingBonusCallback callback);
    std::span<Building* const> ownedBuildingsWithCallbackPrepared(const Player* pOwner, BuildingBonusCallback callback) const;

    std::span<Unit* const> unitsForOwnerUnordered(const Player* pOwner) const;
    std::span<Unit* const> unitsForOwnerOrdered(const Player* pOwner);
    std::span<Unit* const> unitsForOwnerOrderedConst(const Player* pOwner) const;
    std::span<const UnitBucket> allUnitBuckets() const;

    void collectBuildingsOrdered(std::span<const std::size_t> buckets, std::vector<Building*>& out) const;
    void collectBuildingsOrdered(std::span<const std::size_t> buckets, QmlVectorBuilding& out) const;
    void collectUnitsOrdered(std::span<const std::size_t> buckets, std::vector<Unit*>& out);
    void collectUnitsOrdered(std::span<const std::size_t> buckets, QmlVectorUnit& out);

    std::size_t bucketForOwner(const Player* pOwner) const;
    std::uint64_t buildingGeneration() const;
    std::uint64_t buildingOwnerHash() const;

    bool verifyAgainstMap(const GameMap& map) const;

private:
    struct CallbackSubsetCache
    {
        std::uint64_t buildingGeneration{0};
        std::uint64_t scriptEpoch{0};
        bool valid{false};
        std::vector<Building*> buildings;
    };

    void ensureBuildingBucket(std::size_t bucket);
    void ensureUnitBucket(std::size_t bucket);
    void ensureUnitBucketSorted(std::size_t bucket);
    void rebuildCallbackSubset(std::size_t bucket, BuildingBonusCallback callback, std::uint64_t scriptEpoch);
    std::int64_t buildingTileKey(const Building* pBuilding) const;
    std::int64_t unitTileKey(const Unit* pUnit) const;
    static std::uint64_t mixBuildingOwnerEntry(std::int64_t tileIdx, std::size_t bucket);

private:
    qint32 m_mapWidth{0};
    std::uint64_t m_buildingGeneration{0};
    std::uint64_t m_buildingOwnerHash{0};
    std::vector<std::vector<Building*>> m_buildingsByOwner;
    std::vector<std::array<CallbackSubsetCache, BUILDING_BONUS_CALLBACK_COUNT>> m_buildingCallbackSubsets;
    std::vector<UnitBucket> m_unitsByOwner;
};
