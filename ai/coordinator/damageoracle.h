#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include <QString>
#include <QtGlobal>

#include "ai/coordinator/coordinatorcommon.h"
#include "ai/coordinator/ownfirereport.h"
#include "ai/fastbattleestimate.h"
#include "coreengine/globalutils.h"

class GameMap;
class Unit;

namespace Coordinator
{
    enum class WeaponSlotKind : std::int8_t
    {
        None = 0,
        Primary = 1,
        Secondary = 2,
    };

    enum class DamageQueryMode : std::uint8_t
    {
        Average = 0,
        LuckPeek = 1,
    };

    quint32 computePeekedShotSeed(quint32 turnNonce, qint32 attackerUniqueId,
                                  TilePoint attackerTile, TilePoint targetTile,
                                  double attackerHp, double targetHp);

    constexpr std::int32_t ceilHpSteps(double hp)
    {
        const std::int32_t truncated = static_cast<std::int32_t>(hp);
        if (hp > static_cast<double>(truncated))
        {
            return truncated + 1;
        }
        return truncated;
    }

    constexpr std::int32_t hpStepsAfterDamage(double hpBefore, double reportedDamage)
    {
        const double remaining = hpBefore - reportedDamage / FastBattleEstimate::HP_SCALE;
        if (remaining <= 0)
        {
            return 0;
        }
        return ceilHpSteps(remaining);
    }

    constexpr std::int32_t damageStepsFrom(double hpBefore, double reportedDamage)
    {
        const std::int32_t stepsBefore = ceilHpSteps(hpBefore);
        const std::int32_t stepsAfter = hpStepsAfterDamage(hpBefore, reportedDamage);
        return stepsBefore > stepsAfter ? (stepsBefore - stepsAfter) : 0;
    }

    struct DamageEstimate
    {
        std::int32_t damageSteps{0};
        std::int32_t counterSteps{0};
        bool possible{false};
        double reportedDamage{0};
        OwnFireReport report;
    };

    class DamageOracle
    {
    public:
        explicit DamageOracle(GameMap & map)
            : m_pMap(&map)
        {
        }

        DamageEstimate estimate(std::int32_t attackerUnitIndex, Unit & attacker, const TilePoint & attackerTile,
                                std::int32_t defenderUnitIndex, Unit & defender, const TilePoint & defenderTile);

        OwnFireReport estimateAtHp(int actorIndex, Unit &actor, TilePoint from, int targetIndex,
                                   Unit &target, TilePoint to, double actorHp, double targetHp,
                                   std::array<int, 2> targetAmmo);

        double baseDamageAgainst(Unit & attacker, Unit & defender, std::int32_t distance,
                                 std::int32_t minRange, std::int32_t maxRange);

        double baseDamageWithAmmo(Unit & attacker, Unit & defender, std::int32_t distance,
                                  std::int32_t minRange, std::int32_t maxRange);
        double bestSlotDamage(Unit & attacker, Unit & defender, std::int32_t distance, std::int32_t minRange,
                              std::int32_t maxRange, bool firstHasAmmo, bool secondHasAmmo);
        std::pair<double, WeaponSlotKind> bestSlotDamageWithKind(Unit & attacker, Unit & defender,
                                                                 std::int32_t distance, std::int32_t minRange,
                                                                 std::int32_t maxRange,
                                                                 bool firstHasAmmo, bool secondHasAmmo);
        void setLuckPeek(quint32 turnNonce, qint32 ownPlayerId);
        void clearLuckPeek();
        void ensureActionEpoch(GameMap & map);
        void invalidateActionEpoch();
        void clear();
        void clearCachedDamage();

        std::int64_t callCount() const
        {
            return m_callCount;
        }

        std::int64_t hitCount() const
        {
            return m_hitCount;
        }

    private:
        struct ActionEpoch
        {
            const GameMap* map{nullptr};
            qint32 day{-1};
            qint32 currentPlayerId{NO_OWNER};
            qint32 width{0};
            qint32 height{0};
            qint32 terrainGeneration{0};
            std::uint64_t buildingGeneration{0};
            std::uint64_t buildingOwnerHash{0};
            std::uint64_t scriptEpoch{0};
            qint32 damageFormula{0};
            qint32 terrainDefense{0};
            qint32 fogMode{0};
            bool hpDefenseReduction{false};
            bool rankingSystem{false};
            bool coGlobalD2D{true};
            bool enableDayToDayCoAbilities{true};
            QString weatherId;
            std::uint64_t playerStateHash{0};
            std::uint64_t unitStateHash{0};
            bool valid{false};

            friend bool operator==(const ActionEpoch &, const ActionEpoch &) = default;
        };

        struct DamageKey
        {
            std::int32_t attackerUniqueId{NO_UNIT};
            std::int32_t defenderUniqueId{NO_UNIT};
            std::int32_t attackerX{0};
            std::int32_t attackerY{0};
            std::int32_t defenderX{0};
            std::int32_t defenderY{0};
            std::int32_t actorCentiHp{0};
            std::int32_t targetCentiHp{0};
            std::array<int, 2> actorAmmo{0, 0};
            std::array<int, 2> targetAmmo{0, 0};
            DamageQueryMode queryMode{DamageQueryMode::Average};

            friend bool operator==(const DamageKey &, const DamageKey &) = default;
        };

        struct WeaponKey
        {
            QString weaponId;
            QString defenderUnitId;

            friend bool operator==(const WeaponKey &, const WeaponKey &) = default;
        };

        struct EstimateEntry
        {
            bool occupied{false};
            DamageKey key;
            DamageEstimate value;
        };

        struct ProjectedEntry
        {
            bool occupied{false};
            DamageKey key;
            OwnFireReport value;
        };

        struct WeaponEntry
        {
            bool occupied{false};
            WeaponKey key;
            double value{0.0};
        };

        struct WeaponSlot
        {
            QString weaponId;
            bool hasAmmo{false};
            std::int32_t weaponType{0};
        };

        const DamageEstimate* findEstimate(const DamageKey & key) const;
        void insertEstimate(const DamageKey & key, const DamageEstimate & value);

        const OwnFireReport* findProjected(const DamageKey & key) const;
        void insertProjected(const DamageKey & key, const OwnFireReport & value);

        const double* findWeaponDamage(const WeaponKey & key) const;
        void insertWeaponDamage(const WeaponKey & key, double value);

        DamageQueryMode queryModeFor(Unit & attacker) const;
        void configureShotLuckScope(Unit & attacker, const TilePoint & attackerTile,
                                    const TilePoint & defenderTile, double attackerHp, double defenderHp,
                                    std::optional<GlobalUtils::ScopedDeterministicSeed> & outScope) const;
        double weaponBaseDamage(const QString & weaponId, Unit & defender);
        double slotBaseDamage(const WeaponSlot & slot, Unit & defender, std::int32_t distance,
                              std::int32_t minRange, std::int32_t maxRange);

        GameMap* m_pMap{nullptr};
        ActionEpoch m_actionEpoch;
        std::vector<ProjectedEntry> m_projected;
        std::size_t m_projectedCount{0};
        std::vector<EstimateEntry> m_estimates;
        std::size_t m_estimateCount{0};
        std::vector<WeaponEntry> m_weaponBaseDamage;
        std::size_t m_weaponCount{0};
        std::int64_t m_callCount{0};
        std::int64_t m_hitCount{0};
        bool m_luckPeekEnabled{false};
        quint32 m_turnLuckNonce{0};
        qint32 m_ownPlayerId{NO_OWNER};
    };
}
