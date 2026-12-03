#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <utility>

#include <QHash>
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
        // WAVE1-SHIM: kept for unifiedproductionlive.cpp until Wave 2 switches to WeaponSlotKind.
        std::pair<double, std::int8_t> bestSlotDamageWithSlot(Unit & attacker, Unit & defender,
                                                              std::int32_t distance, std::int32_t minRange,
                                                              std::int32_t maxRange,
                                                              bool firstHasAmmo, bool secondHasAmmo);
        void setLuckPeek(quint32 turnNonce, qint32 ownPlayerId);
        void clearLuckPeek();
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
        struct Key
        {
            std::int32_t attackerUnitIndex{NO_UNIT};
            std::int32_t defenderUnitIndex{NO_UNIT};
            std::int32_t attackerX{0};
            std::int32_t attackerY{0};
            std::int32_t defenderX{0};
            std::int32_t defenderY{0};

            friend bool operator==(const Key &, const Key &) = default;
        };

        struct ProjectedKey
        {
            Key tiles;
            std::int32_t actorCentiHp{0};
            std::int32_t targetCentiHp{0};
            std::array<int, 2> actorAmmo{0, 0};
            std::array<int, 2> targetAmmo{0, 0};

            friend bool operator==(const ProjectedKey &, const ProjectedKey &) = default;
        };

        struct WeaponKey
        {
            QString weaponId;
            QString defenderUnitId;

            friend bool operator==(const WeaponKey &, const WeaponKey &) = default;
        };

        struct KeyHash
        {
            std::size_t operator()(const Key & k) const noexcept;
        };

        struct ProjectedKeyHash
        {
            std::size_t operator()(const ProjectedKey & k) const noexcept;
        };

        struct WeaponKeyHash
        {
            std::size_t operator()(const WeaponKey & k) const noexcept;
        };

        struct WeaponSlot
        {
            QString weaponId;
            bool hasAmmo{false};
            std::int32_t weaponType{0};
        };

        void configureShotLuckScope(Unit & attacker, const TilePoint & attackerTile,
                                    const TilePoint & defenderTile, double attackerHp, double defenderHp,
                                    std::optional<GlobalUtils::ScopedDeterministicSeed> & outScope) const;
        double weaponBaseDamage(const QString & weaponId, Unit & defender);
        double slotBaseDamage(const WeaponSlot & slot, Unit & defender, std::int32_t distance,
                              std::int32_t minRange, std::int32_t maxRange);

        GameMap* m_pMap{nullptr};
        std::unordered_map<ProjectedKey, OwnFireReport, ProjectedKeyHash> m_projected;
        // Hp is read live and never keyed on, so nothing may take damage between clear() calls.
        std::unordered_map<Key, DamageEstimate, KeyHash> m_estimates;
        std::unordered_map<WeaponKey, double, WeaponKeyHash> m_weaponBaseDamage;
        std::int64_t m_callCount{0};
        std::int64_t m_hitCount{0};
        bool m_luckPeekEnabled{false};
        quint32 m_turnLuckNonce{0};
        qint32 m_ownPlayerId{NO_OWNER};
    };
}
