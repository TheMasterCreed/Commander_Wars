#include "ai/coordinator/damageoracle.h"

#include <cmath>

#include <QHash>
#include <QPoint>
#include <QRectF>

#include "ai/coreai.h"
#include "coreengine/globalutils.h"
#include "coreengine/interpreter.h"

#include "game/GameEnums.h"
#include "game/co.h"
#include "game/gamemap.h"
#include "game/gamerules.h"
#include "game/mapentityindex.h"
#include "game/player.h"
#include "game/scopedcombatunitstate.h"
#include "game/unit.h"
#include "game/weaponrangecheck.h"
#include "game/weather.h"

#include "resource_management/weaponmanager.h"

namespace
{
    constexpr float NO_TAKEN_DAMAGE = 0.0f;
    constexpr bool IGNORE_OUT_OF_VISION_RANGE = false;
    constexpr bool FAST_INACCURATE_DAMAGE = false;
    constexpr double NO_WEAPON_DAMAGE = -1;
    constexpr double HP_CENTI_SCALE = 100.0;
    constexpr double POWER_CENTI_SCALE = 100.0;
    constexpr std::uint64_t SPLITMIX_INC = 0x9e3779b97f4a7c15ULL;
    constexpr std::uint64_t SPLITMIX_MUL1 = 0xbf58476d1ce4e5b9ULL;
    constexpr std::uint64_t SPLITMIX_MUL2 = 0x94d049bb133111ebULL;
    constexpr int SHIFT_A = 30;
    constexpr int SHIFT_B = 27;
    constexpr int SHIFT_C = 31;
    constexpr int SEED_FOLD_SHIFT = 32;
    constexpr quint32 FALLBACK_SHOT_SEED = 1u;
    constexpr std::size_t INITIAL_TABLE_CAPACITY = 64;

    std::uint64_t mix64(std::uint64_t acc, std::uint64_t value) noexcept
    {
        std::uint64_t z = acc ^ (value + SPLITMIX_INC);
        z = (z ^ (z >> SHIFT_A)) * SPLITMIX_MUL1;
        z = (z ^ (z >> SHIFT_B)) * SPLITMIX_MUL2;
        return z ^ (z >> SHIFT_C);
    }

    std::int32_t quantizeCentiHp(double hp)
    {
        return static_cast<std::int32_t>(std::llround(hp * HP_CENTI_SCALE));
    }

    std::uint64_t hashPlayerState(GameMap & map)
    {
        const qint32 playerCount = map.getPlayerCount();
        std::uint64_t h = mix64(0, static_cast<std::uint64_t>(playerCount));
        for (qint32 pid = 0; pid < playerCount; ++pid)
        {
            Player* pPlayer = map.getPlayer(pid);
            if (pPlayer == nullptr)
            {
                h = mix64(h, 0);
                continue;
            }
            h = mix64(h, static_cast<std::uint64_t>(pPlayer->getIsDefeated() ? 1 : 0));
            h = mix64(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(pPlayer->getTeam())));
            h = mix64(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(pPlayer->getFunds())));
            const qint32 maxCo = pPlayer->getMaxCoCount();
            h = mix64(h, static_cast<std::uint64_t>(maxCo));
            for (qint32 slot = 0; slot < maxCo; ++slot)
            {
                CO* pCo = pPlayer->getCO(static_cast<quint8>(slot));
                if (pCo == nullptr)
                {
                    h = mix64(h, 0);
                    continue;
                }
                h = mix64(h, static_cast<std::uint64_t>(qHash(pCo->getCoID())));
                h = mix64(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(pCo->getPowerMode())));
                const auto powerCenti = static_cast<std::int64_t>(std::llround(pCo->getPowerFilled() * POWER_CENTI_SCALE));
                h = mix64(h, static_cast<std::uint64_t>(powerCenti));
                Unit* pCoUnit = pCo->getCOUnit();
                if (pCoUnit != nullptr)
                {
                    h = mix64(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(pCoUnit->getUniqueID())));
                    h = mix64(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(pCoUnit->getX())));
                    h = mix64(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(pCoUnit->getY())));
                }
                else
                {
                    h = mix64(h, 0);
                }
                const QStringList perks = pCo->getPerkList();
                h = mix64(h, static_cast<std::uint64_t>(perks.size()));
                for (const QString & perk : perks)
                {
                    h = mix64(h, static_cast<std::uint64_t>(qHash(perk)));
                }
            }
        }
        return h;
    }

    std::uint64_t hashUnitState(const GameMap & map)
    {
        std::uint64_t h = 0;
        for (const auto & bucket : map.getEntityIndex().allUnitBuckets())
        {
            h = mix64(h, static_cast<std::uint64_t>(bucket.units.size()));
            for (Unit* pUnit : bucket.units)
            {
                if (pUnit == nullptr)
                {
                    continue;
                }
                std::uint64_t uh = mix64(0, static_cast<std::uint64_t>(static_cast<std::uint32_t>(pUnit->getUniqueID())));
                Player* pOwner = pUnit->getOwner();
                const qint32 ownerId = pOwner != nullptr ? pOwner->getPlayerID() : Coordinator::NO_OWNER;
                uh = mix64(uh, static_cast<std::uint64_t>(static_cast<std::uint32_t>(ownerId)));
                uh = mix64(uh, static_cast<std::uint64_t>(static_cast<std::uint32_t>(pUnit->getX())));
                uh = mix64(uh, static_cast<std::uint64_t>(static_cast<std::uint32_t>(pUnit->getY())));
                uh = mix64(uh, static_cast<std::uint64_t>(static_cast<std::uint32_t>(pUnit->getUnitRank())));
                uh = mix64(uh, static_cast<std::uint64_t>(static_cast<std::uint32_t>(quantizeCentiHp(pUnit->getHp()))));
                uh = mix64(uh, static_cast<std::uint64_t>(static_cast<std::uint32_t>(pUnit->getAmmo1())));
                uh = mix64(uh, static_cast<std::uint64_t>(static_cast<std::uint32_t>(pUnit->getAmmo2())));
                uh = mix64(uh, static_cast<std::uint64_t>(static_cast<std::uint32_t>(pUnit->getFuel())));
                uh = mix64(uh, static_cast<std::uint64_t>(pUnit->getHidden() ? 1 : 0));
                uh = mix64(uh, static_cast<std::uint64_t>(pUnit->getHasMoved() ? 1 : 0));
                uh = mix64(uh, static_cast<std::uint64_t>(static_cast<std::uint32_t>(pUnit->getCapturePoints())));
                uh = mix64(uh, static_cast<std::uint64_t>(static_cast<std::uint32_t>(pUnit->getLoadedUnitCount())));
                // XOR across units so unsorted buckets hash identically regardless of bucket order.
                h ^= uh;
            }
        }
        return h;
    }

    template <typename Entry, typename Key, typename HashFn>
    const decltype(Entry::value)* findFlatValue(const std::vector<Entry> & table, const Key & key, HashFn hashFn)
    {
        if (table.empty())
        {
            return nullptr;
        }
        const std::size_t mask = table.size() - 1;
        std::size_t slot = static_cast<std::size_t>(hashFn(key)) & mask;
        while (table[slot].occupied)
        {
            if (table[slot].key == key)
            {
                return &table[slot].value;
            }
            slot = (slot + 1) & mask;
        }
        return nullptr;
    }

    template <typename Entry, typename HashFn>
    void rehashFlatTable(std::vector<Entry> & table, std::size_t newCapacity, HashFn hashFn)
    {
        std::vector<Entry> next(newCapacity);
        const std::size_t mask = newCapacity - 1;
        for (Entry & entry : table)
        {
            if (!entry.occupied)
            {
                continue;
            }
            std::size_t slot = static_cast<std::size_t>(hashFn(entry.key)) & mask;
            while (next[slot].occupied)
            {
                slot = (slot + 1) & mask;
            }
            next[slot] = std::move(entry);
        }
        table.swap(next);
    }

    template <typename Entry, typename Key, typename Value, typename HashFn>
    void insertFlatValue(std::vector<Entry> & table, std::size_t & count, const Key & key,
                         const Value & value, HashFn hashFn)
    {
        if (table.empty())
        {
            table.resize(INITIAL_TABLE_CAPACITY);
        }
        else if ((count + 1) * 2 > table.size())
        {
            rehashFlatTable(table, table.size() * 2, hashFn);
        }
        const std::size_t mask = table.size() - 1;
        std::size_t slot = static_cast<std::size_t>(hashFn(key)) & mask;
        while (table[slot].occupied)
        {
            if (table[slot].key == key)
            {
                table[slot].value = value;
                return;
            }
            slot = (slot + 1) & mask;
        }
        table[slot].occupied = true;
        table[slot].key = key;
        table[slot].value = value;
        ++count;
    }
}

namespace Coordinator
{
    quint32 computePeekedShotSeed(quint32 turnNonce, qint32 attackerUniqueId,
                                  TilePoint attackerTile, TilePoint targetTile,
                                  double attackerHp, double targetHp)
    {
        std::uint64_t state = static_cast<std::uint64_t>(turnNonce);
        state = mix64(state, static_cast<std::uint64_t>(static_cast<std::uint32_t>(attackerUniqueId)));
        state = mix64(state, static_cast<std::uint64_t>(static_cast<std::uint32_t>(attackerTile.x)));
        state = mix64(state, static_cast<std::uint64_t>(static_cast<std::uint32_t>(attackerTile.y)));
        state = mix64(state, static_cast<std::uint64_t>(static_cast<std::uint32_t>(targetTile.x)));
        state = mix64(state, static_cast<std::uint64_t>(static_cast<std::uint32_t>(targetTile.y)));
        state = mix64(state, static_cast<std::uint64_t>(quantizeCentiHp(attackerHp)));
        state = mix64(state, static_cast<std::uint64_t>(quantizeCentiHp(targetHp)));
        const quint32 out = static_cast<quint32>(state ^ (state >> SEED_FOLD_SHIFT));
        return out == 0 ? FALLBACK_SHOT_SEED : out;
    }

    namespace
    {
        std::uint64_t hashDamageKey(std::int32_t atkUnique, std::int32_t defUnique,
                                    std::int32_t atkX, std::int32_t atkY,
                                    std::int32_t defX, std::int32_t defY,
                                    std::int32_t actorCentiHp, std::int32_t targetCentiHp,
                                    const std::array<int, 2> & actorAmmo,
                                    const std::array<int, 2> & targetAmmo,
                                    DamageQueryMode mode) noexcept
        {
            std::uint64_t h = mix64(0, static_cast<std::uint64_t>(static_cast<std::uint32_t>(atkUnique)));
            h = mix64(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(defUnique)));
            h = mix64(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(atkX)));
            h = mix64(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(atkY)));
            h = mix64(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(defX)));
            h = mix64(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(defY)));
            h = mix64(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(actorCentiHp)));
            h = mix64(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(targetCentiHp)));
            h = mix64(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(actorAmmo[0])));
            h = mix64(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(actorAmmo[1])));
            h = mix64(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(targetAmmo[0])));
            h = mix64(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(targetAmmo[1])));
            return mix64(h, static_cast<std::uint64_t>(mode));
        }

        std::uint64_t hashWeaponKey(const QString & weaponId, const QString & defenderUnitId) noexcept
        {
            return mix64(static_cast<std::uint64_t>(qHash(weaponId)),
                         static_cast<std::uint64_t>(qHash(defenderUnitId)));
        }
    }

    const DamageEstimate* DamageOracle::findEstimate(const DamageKey & key) const
    {
        return findFlatValue(m_estimates, key, [](const DamageKey & k) noexcept {
            return hashDamageKey(k.attackerUniqueId, k.defenderUniqueId,
                                 k.attackerX, k.attackerY, k.defenderX, k.defenderY,
                                 k.actorCentiHp, k.targetCentiHp, k.actorAmmo, k.targetAmmo, k.queryMode);
        });
    }

    void DamageOracle::insertEstimate(const DamageKey & key, const DamageEstimate & value)
    {
        insertFlatValue(m_estimates, m_estimateCount, key, value, [](const DamageKey & k) noexcept {
            return hashDamageKey(k.attackerUniqueId, k.defenderUniqueId,
                                 k.attackerX, k.attackerY, k.defenderX, k.defenderY,
                                 k.actorCentiHp, k.targetCentiHp, k.actorAmmo, k.targetAmmo, k.queryMode);
        });
    }

    const OwnFireReport* DamageOracle::findProjected(const DamageKey & key) const
    {
        return findFlatValue(m_projected, key, [](const DamageKey & k) noexcept {
            return hashDamageKey(k.attackerUniqueId, k.defenderUniqueId,
                                 k.attackerX, k.attackerY, k.defenderX, k.defenderY,
                                 k.actorCentiHp, k.targetCentiHp, k.actorAmmo, k.targetAmmo, k.queryMode);
        });
    }

    void DamageOracle::insertProjected(const DamageKey & key, const OwnFireReport & value)
    {
        insertFlatValue(m_projected, m_projectedCount, key, value, [](const DamageKey & k) noexcept {
            return hashDamageKey(k.attackerUniqueId, k.defenderUniqueId,
                                 k.attackerX, k.attackerY, k.defenderX, k.defenderY,
                                 k.actorCentiHp, k.targetCentiHp, k.actorAmmo, k.targetAmmo, k.queryMode);
        });
    }

    const double* DamageOracle::findWeaponDamage(const WeaponKey & key) const
    {
        return findFlatValue(m_weaponBaseDamage, key, [](const WeaponKey & k) noexcept {
            return hashWeaponKey(k.weaponId, k.defenderUnitId);
        });
    }

    void DamageOracle::insertWeaponDamage(const WeaponKey & key, double value)
    {
        insertFlatValue(m_weaponBaseDamage, m_weaponCount, key, value, [](const WeaponKey & k) noexcept {
            return hashWeaponKey(k.weaponId, k.defenderUnitId);
        });
    }

    DamageQueryMode DamageOracle::queryModeFor(Unit & attacker) const
    {
        const bool usePeek = m_luckPeekEnabled && attacker.getOwner() != nullptr &&
                             attacker.getOwner()->getPlayerID() == m_ownPlayerId;
        return usePeek ? DamageQueryMode::LuckPeek : DamageQueryMode::Average;
    }

    void DamageOracle::configureShotLuckScope(
        Unit & attacker,
        const TilePoint & attackerTile,
        const TilePoint & defenderTile,
        double attackerHp,
        double defenderHp,
        std::optional<GlobalUtils::ScopedDeterministicSeed> & outScope) const
    {
        if (queryModeFor(attacker) != DamageQueryMode::LuckPeek)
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
        (void)attackerUnitIndex;
        (void)defenderUnitIndex;
        ++m_callCount;
        const double attackerHp = attacker.getHp();
        const double defenderHp = defender.getHp();
        const std::array<int, 2> attackerAmmo{attacker.getAmmo1(), attacker.getAmmo2()};
        const std::array<int, 2> defenderAmmo{defender.getAmmo1(), defender.getAmmo2()};
        const std::int32_t atkUniqueId = attacker.getUniqueID();
        const std::int32_t defUniqueId = defender.getUniqueID();
        // Skip estimate/projected memoization for detached probe units without live unique IDs.
        const bool cacheable = atkUniqueId > 0 && defUniqueId > 0;
        const DamageKey key{
            .attackerUniqueId = atkUniqueId,
            .defenderUniqueId = defUniqueId,
            .attackerX = attackerTile.x,
            .attackerY = attackerTile.y,
            .defenderX = defenderTile.x,
            .defenderY = defenderTile.y,
            .actorCentiHp = quantizeCentiHp(attackerHp),
            .targetCentiHp = quantizeCentiHp(defenderHp),
            .actorAmmo = attackerAmmo,
            .targetAmmo = defenderAmmo,
            .queryMode = queryModeFor(attacker),
        };
        if (cacheable)
        {
            if (const DamageEstimate* known = findEstimate(key); known != nullptr)
            {
                ++m_hitCount;
                return *known;
            }
        }
        const bool liveUnscoped =
            ScopedCombatUnitState::forUnit(&attacker) == nullptr && ScopedCombatUnitState::forUnit(&defender) == nullptr;
        if (cacheable && liveUnscoped)
        {
            if (const OwnFireReport* projected = findProjected(key); projected != nullptr)
            {
                DamageEstimate result;
                result.possible = projected->damage >= 0;
                if (result.possible)
                {
                    result.reportedDamage = projected->damage;
                    result.report = *projected;
                    result.damageSteps = damageStepsFrom(defenderHp, projected->damage);
                    result.counterSteps = damageStepsFrom(attackerHp, projected->counter);
                }
                insertEstimate(key, result);
                return result;
            }
        }
        std::optional<GlobalUtils::ScopedDeterministicSeed> rngScope;
        configureShotLuckScope(attacker, attackerTile, defenderTile, attackerHp, defenderHp, rngScope);
        const GameEnums::LuckDamageMode luckMode =
            rngScope.has_value() ? GameEnums::LuckDamageMode_On : GameEnums::LuckDamageMode_Average;
        const QRectF report = CoreAI::calcVirtuelUnitDamage(m_pMap,
                                                            &attacker, NO_TAKEN_DAMAGE, QPoint(attackerTile.x, attackerTile.y),
                                                            luckMode,
                                                            &defender, NO_TAKEN_DAMAGE, QPoint(defenderTile.x, defenderTile.y),
                                                            luckMode,
                                                            IGNORE_OUT_OF_VISION_RANGE, FAST_INACCURATE_DAMAGE);
        const OwnFireReport rawReport{report.x(), report.width(), static_cast<int>(report.y()), static_cast<int>(report.height())};
        DamageEstimate result;
        result.possible = report.x() >= 0;
        if (result.possible)
        {
            result.reportedDamage = report.x();
            result.report = rawReport;
            result.damageSteps = damageStepsFrom(defenderHp, report.x());
            result.counterSteps = damageStepsFrom(attackerHp, report.width());
        }
        if (cacheable)
        {
            insertEstimate(key, result);
            if (liveUnscoped && attackerHp > 0 && attackerHp <= Unit::MAX_UNIT_HP &&
                defenderHp > 0 && defenderHp <= Unit::MAX_UNIT_HP)
            {
                insertProjected(key, rawReport);
            }
        }
        return result;
    }

    OwnFireReport DamageOracle::estimateAtHp(int actorIndex, Unit &actor, TilePoint from, int targetIndex,
                                              Unit &target, TilePoint to, double actorHp, double targetHp,
                                              std::array<int, 2> targetAmmo)
    {
        (void)actorIndex;
        (void)targetIndex;
        if (!std::isfinite(actorHp) || !std::isfinite(targetHp) || actorHp <= 0 || actorHp > Unit::MAX_UNIT_HP ||
            targetHp <= 0 || targetHp > Unit::MAX_UNIT_HP)
        {
            return {};
        }
        const std::array<int, 2> actorAmmo{actor.getAmmo1(), actor.getAmmo2()};
        const std::int32_t atkUniqueId = actor.getUniqueID();
        const std::int32_t defUniqueId = target.getUniqueID();
        const bool cacheable = atkUniqueId > 0 && defUniqueId > 0;
        const DamageKey key{
            .attackerUniqueId = atkUniqueId,
            .defenderUniqueId = defUniqueId,
            .attackerX = from.x,
            .attackerY = from.y,
            .defenderX = to.x,
            .defenderY = to.y,
            .actorCentiHp = quantizeCentiHp(actorHp),
            .targetCentiHp = quantizeCentiHp(targetHp),
            .actorAmmo = actorAmmo,
            .targetAmmo = targetAmmo,
            .queryMode = queryModeFor(actor),
        };
        if (cacheable)
        {
            if (const OwnFireReport* found = findProjected(key); found != nullptr)
            {
                return *found;
            }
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
        if (cacheable)
        {
            insertProjected(key, result);
        }
        return result;
    }

    double DamageOracle::weaponBaseDamage(const QString & weaponId, Unit & defender)
    {
        const WeaponKey key{weaponId, defender.getUnitID()};
        if (const double* known = findWeaponDamage(key); known != nullptr)
        {
            return *known;
        }
        const double damage = WeaponManager::getInstance()->getBaseDamage(weaponId, &defender);
        insertWeaponDamage(key, damage);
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

    void DamageOracle::ensureActionEpoch(GameMap & map)
    {
        ActionEpoch current;
        current.map = &map;
        current.day = map.getCurrentDay();
        Player* pCurrent = map.getCurrentPlayer();
        current.currentPlayerId = pCurrent != nullptr ? pCurrent->getPlayerID() : NO_OWNER;
        current.width = map.getMapWidth();
        current.height = map.getMapHeight();
        current.terrainGeneration = map.getTerrainGeneration();
        current.buildingGeneration = map.getEntityIndex().buildingGeneration();
        current.buildingOwnerHash = map.getEntityIndex().buildingOwnerHash();
        current.scriptEpoch = Interpreter::exists() ? Interpreter::currentScriptEpoch() : 0;
        if (GameRules* pRules = map.getGameRules(); pRules != nullptr)
        {
            current.damageFormula = static_cast<qint32>(pRules->getDamageFormula());
            current.terrainDefense = pRules->getTerrainDefense();
            current.fogMode = static_cast<qint32>(pRules->getFogMode());
            current.hpDefenseReduction = pRules->getHpDefenseReduction();
            current.rankingSystem = pRules->getRankingSystem();
            current.coGlobalD2D = pRules->getCoGlobalD2D();
            current.enableDayToDayCoAbilities = pRules->getEnableDayToDayCoAbilities();
            if (Weather* pWeather = pRules->getCurrentWeather(); pWeather != nullptr)
            {
                current.weatherId = pWeather->getWeatherId();
            }
        }
        current.playerStateHash = hashPlayerState(map);
        current.unitStateHash = hashUnitState(map);
        current.valid = true;

        if (!m_actionEpoch.valid || !(m_actionEpoch == current))
        {
            m_pMap = &map;
            clearCachedDamage();
            m_actionEpoch = std::move(current);
        }
        else
        {
            m_pMap = &map;
        }
    }

    void DamageOracle::invalidateActionEpoch()
    {
        m_actionEpoch.valid = false;
        clearCachedDamage();
    }

    void DamageOracle::clearCachedDamage()
    {
        m_estimates.clear();
        m_estimateCount = 0;
        m_projected.clear();
        m_projectedCount = 0;
        m_weaponBaseDamage.clear();
        m_weaponCount = 0;
        m_callCount = 0;
        m_hitCount = 0;
    }

    void DamageOracle::clear()
    {
        m_luckPeekEnabled = false;
        m_turnLuckNonce = 0;
        m_ownPlayerId = NO_OWNER;
        m_actionEpoch.valid = false;
        clearCachedDamage();
    }
}
