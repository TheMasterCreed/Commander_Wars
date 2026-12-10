#include "ai/coordinator/combatmath.h"
#include "ai/coordinator/economicledger.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

namespace Coordinator
{
    // weapon.js calculateDamage term for term in its own operation order, so the truncated shot matches the engine's.
    double terrainReducedDamage(const TerrainDefenseRule & rule, double baseDamage,
                                double offensiveHp, std::int32_t defenderHpSteps)
    {
        if (baseDamage <= 0)
        {
            return baseDamage;
        }
        double offense = NEUTRAL_OFFENSE;
        double defense = NEUTRAL_DEFENSE + terrainDefenseBonus(rule, defenderHpSteps);
        if (defense <= 0)
        {
            offense += defense;
            defense = MIN_DEFENSE;
        }
        const double hpFactor = offensiveHp / UNIT_HP_STEPS;
        switch (rule.formula)
        {
            case CaptureDamageFormula::AdvanceWars4:
                return std::max(hpFactor * baseDamage * (offense / defense) +
                                    rule.luck * hpFactor * NEUTRAL_DEFENSE / defense, 0.0);
            case CaptureDamageFormula::AdvanceWars1To3:
                break;
        }
        const double classic = (CLASSIC_DEFENSE_CEILING - defense) / NEUTRAL_DEFENSE;
        return std::max(hpFactor * (baseDamage * offense) / NEUTRAL_DEFENSE * classic + rule.luck * hpFactor * classic,
                        0.0);
    }

    double sameActionCounterDamage(const TerrainDefenseRule & cover, double base, double hpBeforeHit,
                                   double rawPrimary, std::int32_t primaryShooterHpSteps)
    {
        const double remaining = hpBeforeHit - rawPrimary / FastBattleEstimate::HP_SCALE;
        return remaining > 0 ? terrainReducedDamage(cover, base, remaining, primaryShooterHpSteps) : 0.0;
    }

    double scaleCombatDamage(CaptureDamageFormula formula, double rawBase,
                             std::int32_t offBonus, std::int32_t defBonus)
    {
        if (rawBase <= 0.0 || (offBonus == 0 && defBonus == 0))
        {
            return rawBase;
        }
        double effOff = NEUTRAL_OFFENSE + static_cast<double>(offBonus);
        double effDef = NEUTRAL_DEFENSE + static_cast<double>(defBonus);
        if (effDef <= 0.0)
        {
            effOff += effDef;
            effDef = MIN_DEFENSE;
        }
        if (effOff <= 0.0)
        {
            return 0.0;
        }
        if (formula == CaptureDamageFormula::AdvanceWars4)
        {
            return rawBase * (effOff / effDef);
        }
        const double classicDef = std::max(0.0, (CLASSIC_DEFENSE_CEILING - effDef) / NEUTRAL_DEFENSE);
        return rawBase * (effOff / NEUTRAL_OFFENSE) * classicDef;
    }

    // ACTION_FIRE passes each shot through writeDataInt32, which drops the fraction.
    double engineShotDamage(double damage)
    {
        return std::trunc(std::max(damage, 0.0));
    }

    // Unit::setHp floors to the precision grid, and getHpRounded rounds that stored value up.
    double engineHpAfterReply(double hpBefore, double damage)
    {
        const double hp = hpBefore - damage / FastBattleEstimate::HP_SCALE;
        if (hp > 0.0 && hp <= UNIT_HP_STEPS)
        {
            const double scaledHp = hp * ENGINE_HP_PRECISION;
            const auto lower = static_cast<std::int32_t>(scaledHp);
            const double upper = static_cast<double>(lower + 1);
            const double previous = std::bit_cast<double>(std::bit_cast<std::uint64_t>(upper) - 1);
            const double tolerance = (upper - previous) * PrecisionGrid::BOUNDARY_ULPS;
            // A floor changes only when the input snaps up to the next integer.
            const double snapped = upper - scaledHp <= tolerance ? upper : static_cast<double>(lower);
            return snapped / ENGINE_HP_PRECISION;
        }
        if (hp <= -1.0 / ENGINE_HP_PRECISION)
        {
            return 0.0;
        }
        return std::max(PrecisionGrid::floor(hp, ENGINE_HP_PRECISION), 0.0);
    }

    // Keep continuous HP valuations aligned with ReplacementCostPolicy sub-fund MilliFunds rounding.
    MilliFunds liveCombatCapital(MilliFunds cost, double hp)
    {
        if (hp <= 0.0 || cost <= 0)
        {
            return 0;
        }
        const auto hundredths = std::clamp<MilliFunds>(std::llround(hp * HP_HUNDREDTHS_SCALE),
                                                       0, UNIT_HP_STEPS * HP_HUNDREDTHS_SCALE);
        constexpr std::int64_t denominator = UNIT_HP_STEPS * HP_HUNDREDTHS_SCALE;
        if (cost % denominator == 0)
        {
            return (cost / denominator) * hundredths;
        }
        constexpr MilliFunds roundingOffset = denominator / 2;
        constexpr MilliFunds maxNarrowCost = (std::numeric_limits<MilliFunds>::max() - roundingOffset) / denominator;
        if (cost <= maxNarrowCost)
        {
            return (cost * hundredths + roundingOffset) / denominator;
        }
        return divideRoundHalfAwayFromZero128(
            static_cast<__int128>(cost) * static_cast<__int128>(hundredths), denominator);
    }
}
