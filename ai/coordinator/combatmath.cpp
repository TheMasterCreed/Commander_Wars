#include "ai/coordinator/combatmath.h"

#include <algorithm>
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
        return std::max(PrecisionGrid::floor(hpBefore - damage / FastBattleEstimate::HP_SCALE, ENGINE_HP_PRECISION),
                        0.0);
    }

    // Unit::getUnitValue values a living unit at whole-fund cost * real HP / 10, truncating to funds.
    MilliFunds liveCombatCapital(MilliFunds cost, double hp)
    {
        if (hp <= 0 || cost <= 0)
        {
            return 0;
        }
        constexpr MilliFunds scale = MILLI_FUNDS_PER_FUND;
        if (cost % scale == 0 && cost / scale <= std::numeric_limits<int>::max())
        {
            return static_cast<MilliFunds>((cost / scale) * hp / UNIT_HP_STEPS) * scale;
        }
        // Synthetic/fixed-point prices may exceed engine prices; split to preserve truncation without overflow.
        const auto hundredths = std::clamp<MilliFunds>(std::llround(hp * HP_HUNDREDTHS_SCALE),
                                                       0, UNIT_HP_STEPS * HP_HUNDREDTHS_SCALE);
        constexpr MilliFunds denominator = scale * UNIT_HP_STEPS * HP_HUNDREDTHS_SCALE;
        return ((cost / denominator) * hundredths + (cost % denominator) * hundredths / denominator) * scale;
    }
}
