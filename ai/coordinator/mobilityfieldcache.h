#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

#include <QPoint>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QtGlobal>

#include "ai/coordinator/mobilityfield.h"

class GameMap;
class Player;
class Unit;
class UnitPathFindingSystem;

namespace Coordinator
{
    // Keyed by unit id: weather immunity and CO hooks dispatch on it.
    struct MobilityProfile
    {
        qint32 playerId{-1};
        QString unitId;

        friend bool operator==(const MobilityProfile &, const MobilityProfile &) = default;
    };

    // What Unit::getMovementCosts reads besides unit id and owner.
    struct MobilityEpoch
    {
        static constexpr qint32 CO_SLOT_COUNT = 2;
        static constexpr qint32 NO_CO = -1;
        static constexpr qint32 NO_WEATHER = -1;

        qint32 terrainGeneration{0};
        qint32 weatherId{NO_WEATHER};
        bool d2dEnabled{true};
        bool shipBridges{true};
        std::uint64_t buildingGeneration{0};
        std::uint64_t buildingOwnerHash{0};
        std::uint64_t scriptEpoch{0};
        std::vector<qint32> playerTeams;
        std::vector<qint32> playerCoCounts;
        QStringList coIds;
        QStringList coPerks;
        std::vector<qint32> coPowerModes;
        std::vector<qint32> coUnitCoords;

        static MobilityEpoch capture(GameMap & map);

        friend bool operator==(const MobilityEpoch &, const MobilityEpoch &) = default;
    };

    class MobilityFieldCache
    {
    public:
        // Validates epoch once on entry and prepares MapEntityIndex for read-only worker access.
        class ScopedFreeze
        {
        public:
            ScopedFreeze(MobilityFieldCache & cache, GameMap & map);
            ~ScopedFreeze();

            ScopedFreeze(const ScopedFreeze &) = delete;
            ScopedFreeze & operator=(const ScopedFreeze &) = delete;

        private:
            MobilityFieldCache* m_cache{nullptr};
        };

        struct UnitGridQuery
        {
            const MobilityCostGrid* pGrid{nullptr};
            bool exactForUnit{false};
            bool canUseSelfPassable{false};
        };

        // The reference stays valid until the next grid() call, which may detect a new epoch and drop every grid.
        const MobilityCostGrid & grid(GameMap & map, Player & owner, const QString & unitId);
        UnitGridQuery queryForUnit(GameMap & map, Unit & unit);
        void clear();

        qint32 profileCount() const
        {
            return static_cast<qint32>(m_entries.size());
        }

        qint32 gridCount() const
        {
            return static_cast<qint32>(m_grids.size());
        }

        qint32 buildCount() const
        {
            return m_buildCount;
        }

        // Survives clear() so tests can observe epoch driven invalidation.
        qint32 epochChangeCount() const
        {
            return m_epochChanges;
        }

    private:
        struct Entry
        {
            MobilityProfile profile;
            std::size_t gridIndex{0};
            QString defaultMovementType;
            bool pureBaseCosts{false};
            bool vanillaMovementTable{false};
        };

        bool matchesEpoch(GameMap & map) const;
        void ensureEpoch(GameMap & map);
        std::size_t entryIndex(GameMap & map, Player & owner, const QString & unitId);

        MobilityEpoch m_epoch;
        bool m_hasEpoch{false};
        std::int32_t m_freezeDepth{0};
        std::optional<bool> m_epochHasTerrainMod;
        std::optional<bool> m_epochHasCoMoveMod;
        std::optional<bool> m_epochHasWeatherMod;
        std::vector<Entry> m_entries;
        // Owning pointers keep grid() references valid across later inserts.
        std::vector<std::unique_ptr<MobilityCostGrid>> m_grids;
        qint32 m_buildCount{0};
        qint32 m_epochChanges{0};
    };

    // Cached MobilityCostGrid-backed single-turn pathfinder with transparent fallback to UnitPathFindingSystem.
    class SingleTurnMoveMap
    {
    public:
        SingleTurnMoveMap(MobilityFieldCache & cache,
                          GameMap & map,
                          Unit & unit,
                          Player & viewer,
                          const QSet<qint32>* pIgnoredEnemyIds = nullptr);
        ~SingleTurnMoveMap();

        SingleTurnMoveMap(const SingleTurnMoveMap &) = delete;
        SingleTurnMoveMap & operator=(const SingleTurnMoveMap &) = delete;

        bool isReachable(qint32 x, qint32 y) const;
        std::vector<QPoint> getAllNodePointsFast(qint32 exclusiveBound = std::numeric_limits<qint32>::max()) const;
        std::vector<QPoint> getPathFast(qint32 x, qint32 y) const;
        qint32 getCosts(const std::vector<QPoint> & path) const;

    private:
        bool m_usesFastField{false};
        SingleTurnPathField m_fastField;
        std::unique_ptr<UnitPathFindingSystem> m_pFallbackPfs;
    };

    bool canUnitStandOnBaseTile(const MobilityFieldCache::UnitGridQuery & query, Unit & unit, qint32 x, qint32 y);
    bool canUnitStepBaseTile(const MobilityFieldCache::UnitGridQuery & query,
                             Unit & unit,
                             qint32 toX,
                             qint32 toY,
                             qint32 fromX,
                             qint32 fromY);
}
