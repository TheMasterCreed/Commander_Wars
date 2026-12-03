#include "ai/coordinator/damageoracle.h"

#include <cmath>

#include <QPoint>
#include <QRectF>

#include "ai/coreai.h"
#include "coreengine/globalutils.h"

#include "game/GameEnums.h"
#include "game/player.h"
#include "game/scopedcombatunitstate.h"
#include "game/unit.h"
#include "game/weaponrangecheck.h"

#include "resource_management/weaponmanager.h"

namespace
{
    constexpr float NO_TAKEN_DAMAGE = 0.0f;
    constexpr bool IGNORE_OUT_OF_VISION_RANGE = false;
    constexpr bool FAST_INACCURATE_DAMAGE = false;
    constexpr double NO_WEAPON_DAMAGE = -1;
    constexpr double HP_CENTI_SCALE = 100.0;
    constexpr std::uint64_t SPLITMIX_INC = 0x9e3779b97f4a7c15ULL;
    constexpr std::uint64_t SPLITMIX_MUL1 = 0xbf58476d1ce4e5b9ULL;
    constexpr std::uint64_t SPLITMIX_MUL2 = 0x94d049bb133111ebULL;
    constexpr int SHIFT_A = 30;
    constexpr int SHIFT_B = 27;
    constexpr int SHIFT_C = 31;
    constexpr int SEED_FOLD_SHIFT = 32;
    constexpr quint32 FALLBACK_SHOT_SEED = 1u;
    constexpr std::size_t HASH_COMBINE_MAGIC = 0x9e3779b97f4a7c15ULL;
    constexpr std::size_t HASH_SHIFT_LEFT = 6;
    constexpr std::size_t HASH_SHIFT_RIGHT = 2;

    std::size_t hashCombine(std::size_t seed, std::size_t value) noexcept
    {
        return seed ^ (value + HASH_COMBINE_MAGIC + (seed << HASH_SHIFT_LEFT) + (seed >> HASH_SHIFT_RIGHT));
    }

    std::int32_t quantizeCentiHp(double hp)
    {
        return static_cast<std::int32_t>(std::llround(hp * HP_CENTI_SCALE));
    }
}

namespace Coordinator
{
    quint32 computePeekedShotSeed(quint32 turnNonce, qint32 attackerUniqueId,
                                  TilePoint attackerTile, TilePoint targetTile,
                                  double attackerHp, double targetHp)
    {
        const auto mix = [](std::uint64_t acc, std::uint64_t v) {
            std::uint64_t z = acc ^ (v + SPLITMIX_INC);
            z = (z ^ (z >> SHIFT_A)) * SPLITMIX_MUL1;
            z = (z ^ (z >> SHIFT_B)) * SPLITMIX_MUL2;
            return z ^ (z >> SHIFT_C);
        };
        std::uint64_t state = static_cast<std::uint64_t>(turnNonce);
        state = mix(state, static_cast<std::uint64_t>(static_cast<std::uint32_t>(attackerUniqueId)));
        state = mix(state, static_cast<std::uint64_t>(static_cast<std::uint32_t>(attackerTile.x)));
        state = mix(state, static_cast<std::uint64_t>(static_cast<std::uint32_t>(attackerTile.y)));
        state = mix(state, static_cast<std::uint64_t>(static_cast<std::uint32_t>(targetTile.x)));
        state = mix(state, static_cast<std::uint64_t>(static_cast<std::uint32_t>(targetTile.y)));
        state = mix(state, static_cast<std::uint64_t>(quantizeCentiHp(attackerHp)));
        state = mix(state, static_cast<std::uint64_t>(quantizeCentiHp(targetHp)));
        const quint32 out = static_cast<quint32>(state ^ (state >> SEED_FOLD_SHIFT));
        return out == 0 ? FALLBACK_SHOT_SEED : out;
    }

    std::size_t DamageOracle::KeyHash::operator()(const Key & k) const noexcept
    {
        std::size_t h = std::hash<std::int32_t>{}(k.attackerUnitIndex);
        h = hashCombine(h, std::hash<std::int32_t>{}(k.defenderUnitIndex));
        h = hashCombine(h, std::hash<std::int32_t>{}(k.attackerX));
        h = hashCombine(h, std::hash<std::int32_t>{}(k.attackerY));
        h = hashCombine(h, std::hash<std::int32_t>{}(k.defenderX));
        h = hashCombine(h, std::hash<std::int32_t>{}(k.defenderY));
        return h;
    }

    std::size_t DamageOracle::ProjectedKeyHash::operator()(const ProjectedKey & k) const noexcept
    {
        std::size_t h = KeyHash{}(k.tiles);
        h = hashCombine(h, std::hash<std::int32_t>{}(k.actorCentiHp));
        h = hashCombine(h, std::hash<std::int32_t>{}(k.targetCentiHp));
        h = hashCombine(h, std::hash<int>{}(k.actorAmmo[0]));
        h = hashCombine(h, std::hash<int>{}(k.actorAmmo[1]));
        h = hashCombine(h, std::hash<int>{}(k.targetAmmo[0]));
        h = hashCombine(h, std::hash<int>{}(k.targetAmmo[1]));
        return h;
    }

    std::size_t DamageOracle::WeaponKeyHash::operator()(const WeaponKey & k) const noexcept
    {
        return hashCombine(qHash(k.weaponId), qHash(k.defenderUnitId));
    }

    void DamageOracle::configureShotLuckScope(
        Unit & attacker,
        const TilePoint & attackerTile,
        const TilePoint & defenderTile,
        double attackerHp,
        double defenderHp,
        std::optional<GlobalUtils::ScopedDeterministicSeed> & outScope) const
    {
        const bool usePeek = m_luckPeekEnabled && attacker.getOwner() != nullptr &&
                             attacker.getOwner()->getPlayerID() == m_ownPlayerId;
        if (!usePeek)
        {
            return;
        }
        const quint32 shotSeed = computePeekedShotSeed(
            m_turnLuckNonce, attacker.getUniqueID(), attackerTile, defenderTile, attackerHp, defenderHp);
        outScope.emplace(shotSeed);
    }

    DamageEstimate DamageOracle::estimate(std::int32_t attackerUnitIndex, Unit & attacker, const TilePoint & attackerTile,
                                          std::int32_t defenderUnitIndex, Unit & defender, const TilePoint & defenderTile)
    {
        ++m_callCount;
        const Key key{
            .attackerUnitIndex = attackerUnitIndex,
            .defenderUnitIndex = defenderUnitIndex,
            .attackerX = attackerTile.x,
            .attackerY = attackerTile.y,
            .defenderX = defenderTile.x,
            .defenderY = defenderTile.y,
        };
        const auto known = m_estimates.find(key);
        if (known != m_estimates.end())
        {
            ++m_hitCount;
            return known->second;
        }
        std::optional<GlobalUtils::ScopedDeterministicSeed> rngScope;
        configureShotLuckScope(attacker, attackerTile, defenderTile, attacker.getHp(), defender.getHp(), rngScope);
        const GameEnums::LuckDamageMode luckMode =
            rngScope.has_value() ? GameEnums::LuckDamageMode_On : GameEnums::LuckDamageMode_Average;
        const QRectF report = CoreAI::calcVirtuelUnitDamage(m_pMap,
                                                            &attacker, NO_TAKEN_DAMAGE, QPoint(attackerTile.x, attackerTile.y),
                                                            luckMode,
                                                            &defender, NO_TAKEN_DAMAGE, QPoint(defenderTile.x, defenderTile.y),
                                                            luckMode,
                                                            IGNORE_OUT_OF_VISION_RANGE, FAST_INACCURATE_DAMAGE);
        DamageEstimate result;
        result.possible = report.x() >= 0;
        if (result.possible)
        {
            result.reportedDamage = report.x();
            result.report = {report.x(), report.width(), static_cast<int>(report.y()), static_cast<int>(report.height())};
            result.damageSteps = damageStepsFrom(defender.getHp(), report.x());
            result.counterSteps = damageStepsFrom(attacker.getHp(), report.width());
        }
        m_estimates.emplace(key, result);
        return result;
    }

    OwnFireReport DamageOracle::estimateAtHp(int actorIndex, Unit &actor, TilePoint from, int targetIndex,
                                              Unit &target, TilePoint to, double actorHp, double targetHp,
                                              std::array<int, 2> targetAmmo)
    {
        if (!std::isfinite(actorHp) || !std::isfinite(targetHp) || actorHp <= 0 || actorHp > Unit::MAX_UNIT_HP ||
            targetHp <= 0 || targetHp > Unit::MAX_UNIT_HP)
        {
            return {};
        }
        const std::array<int, 2> actorAmmo{actor.getAmmo1(), actor.getAmmo2()};
        const ProjectedKey key{
            Key{actorIndex, targetIndex, from.x, from.y, to.x, to.y},
            quantizeCentiHp(actorHp),
            quantizeCentiHp(targetHp),
            actorAmmo,
            targetAmmo,
        };
        const auto found = m_projected.find(key);
        if (found != m_projected.end())
        {
            return found->second;
        }
        ScopedCombatUnitState attacker(actor, actorHp, actorAmmo);
        ScopedCombatUnitState defender(target, targetHp, targetAmmo);
        std::optional<GlobalUtils::ScopedDeterministicSeed> rngScope;
        configureShotLuckScope(actor, from, to, actorHp, targetHp, rngScope);
        const GameEnums::LuckDamageMode luckMode =
            rngScope.has_value() ? GameEnums::LuckDamageMode_On : GameEnums::LuckDamageMode_Average;
        const auto native = CoreAI::calcVirtuelUnitDamage(
            m_pMap, &actor, NO_TAKEN_DAMAGE, QPoint(from.x, from.y),
            luckMode, &target, NO_TAKEN_DAMAGE, QPoint(to.x, to.y),
            luckMode, IGNORE_OUT_OF_VISION_RANGE, FAST_INACCURATE_DAMAGE);
        OwnFireReport result{native.x(), native.width(), static_cast<int>(native.y()), static_cast<int>(native.height())};
        m_projected.emplace(key, result);
        return result;
    }

    double DamageOracle::weaponBaseDamage(const QString & weaponId, Unit & defender)
    {
        const WeaponKey key{weaponId, defender.getUnitID()};
        const auto known = m_weaponBaseDamage.find(key);
        if (known != m_weaponBaseDamage.end())
        {
            return known->second;
        }
        const double damage = WeaponManager::getInstance()->getBaseDamage(weaponId, &defender);
        m_weaponBaseDamage.emplace(key, damage);
        return damage;
    }

    // Mirrors the weapon gate in Unit::canAttackWithWeapon so an indirect slot never answers at melee range.
    double DamageOracle::slotBaseDamage(const WeaponSlot & slot, Unit & defender, std::int32_t distance,
                                        std::int32_t minRange, std::int32_t maxRange)
    {
        const WeaponRangeCheck::Slot usable{!slot.weaponId.isEmpty(), slot.hasAmmo};
        if (!WeaponRangeCheck::canAttack(usable, static_cast<WeaponRangeCheck::WeaponType>(slot.weaponType), distance,
                                         minRange, maxRange, WeaponRangeCheck::RangeCheck::All))
        {
            return NO_WEAPON_DAMAGE;
        }
        return weaponBaseDamage(slot.weaponId, defender);
    }

    double DamageOracle::baseDamageAgainst(Unit & attacker, Unit & defender, std::int32_t distance,
                                           std::int32_t minRange, std::int32_t maxRange)
    {
        return bestSlotDamage(attacker, defender, distance, minRange, maxRange, attacker.hasAmmo1(),
                              attacker.hasAmmo2());
    }

    double DamageOracle::baseDamageWithAmmo(Unit & attacker, Unit & defender, std::int32_t distance,
                                            std::int32_t minRange, std::int32_t maxRange)
    {
        return bestSlotDamage(attacker, defender, distance, minRange, maxRange, true, true);
    }

    double DamageOracle::bestSlotDamage(Unit & attacker, Unit & defender, std::int32_t distance, std::int32_t minRange,
                                        std::int32_t maxRange, bool firstHasAmmo, bool secondHasAmmo)
    {
        return bestSlotDamageWithKind(attacker, defender, distance, minRange, maxRange, firstHasAmmo, secondHasAmmo).first;
    }

    std::pair<double, WeaponSlotKind> DamageOracle::bestSlotDamageWithKind(
        Unit & attacker, Unit & defender, std::int32_t distance, std::int32_t minRange,
        std::int32_t maxRange, bool firstHasAmmo, bool secondHasAmmo)
    {
        if ((!firstHasAmmo && !secondHasAmmo) ||
            (defender.isStatusStealthed() && !attacker.canAttackStealthedUnit(&defender)))
        {
            return {NO_WEAPON_DAMAGE, WeaponSlotKind::None};
        }
        double best = NO_WEAPON_DAMAGE;
        WeaponSlotKind bestSlot = WeaponSlotKind::None;
        if (firstHasAmmo)
        {
            const WeaponSlot first{attacker.getWeapon1ID(), true,
                                   static_cast<std::int32_t>(attacker.getTypeOfWeapon1())};
            const double dmg1 = slotBaseDamage(first, defender, distance, minRange, maxRange);
            if (dmg1 > best)
            {
                best = dmg1;
                bestSlot = WeaponSlotKind::Primary;
            }
        }
        if (secondHasAmmo)
        {
            const WeaponSlot second{attacker.getWeapon2ID(), true,
                                    static_cast<std::int32_t>(attacker.getTypeOfWeapon2())};
            const double dmg2 = slotBaseDamage(second, defender, distance, minRange, maxRange);
            if (dmg2 > best)
            {
                best = dmg2;
                bestSlot = WeaponSlotKind::Secondary;
            }
        }
        return {best, best > 0.0 ? bestSlot : WeaponSlotKind::None};
    }

    std::pair<double, std::int8_t> DamageOracle::bestSlotDamageWithSlot(
        Unit & attacker, Unit & defender, std::int32_t distance, std::int32_t minRange,
        std::int32_t maxRange, bool firstHasAmmo, bool secondHasAmmo)
    {
        const auto [dmg, kind] = bestSlotDamageWithKind(
            attacker, defender, distance, minRange, maxRange, firstHasAmmo, secondHasAmmo);
        return {dmg, static_cast<std::int8_t>(kind)};
    }

    void DamageOracle::setLuckPeek(quint32 turnNonce, qint32 ownPlayerId)
    {
        if (m_luckPeekEnabled && m_turnLuckNonce == turnNonce && m_ownPlayerId == ownPlayerId)
        {
            return;
        }
        m_luckPeekEnabled = true;
        m_turnLuckNonce = turnNonce;
        m_ownPlayerId = ownPlayerId;
        clearCachedDamage();
    }

    void DamageOracle::clearLuckPeek()
    {
        if (!m_luckPeekEnabled)
        {
            return;
        }
        m_luckPeekEnabled = false;
        m_turnLuckNonce = 0;
        m_ownPlayerId = NO_OWNER;
        clearCachedDamage();
    }

    void DamageOracle::clearCachedDamage()
    {
        m_estimates.clear();
        m_projected.clear();
        m_weaponBaseDamage.clear();
        m_callCount = 0;
        m_hitCount = 0;
    }

    void DamageOracle::clear()
    {
        m_luckPeekEnabled = false;
        m_turnLuckNonce = 0;
        m_ownPlayerId = NO_OWNER;
        clearCachedDamage();
    }
}
