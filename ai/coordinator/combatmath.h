#pragma once

#include <algorithm>
#include <cstdint>

#include "ai/coordinator/economicledger.h"
#include "coreengine/precisiongrid.h"
#include "ai/fastbattleestimate.h"

namespace Coordinator
{
    enum class CaptureDamageFormula : std::int8_t
    {
        AdvanceWars4,
        AdvanceWars1To3,
    };

    constexpr double NEUTRAL_DEFENSE = 100;
    constexpr double NEUTRAL_OFFENSE = 100;
    constexpr double CLASSIC_DEFENSE_CEILING = 200;
    // weapon.js calculateDamage replaces a defence at or below zero with this and moves the deficit to offence.
    constexpr double MIN_DEFENSE = 1;
    // ACTION_FIRE.getDefaultLuck, a script value with no C++ accessor.
    constexpr double ENGINE_DEFAULT_LUCK = 10;
    constexpr double NO_MISFORTUNE = 0;
    // Unit.cpp's file local FLOAT_PRECISION, the grid Unit::setHp floors stored hp to.
    constexpr double ENGINE_HP_PRECISION = 100;
    constexpr MilliFunds HP_HUNDREDTHS_SCALE = 100;

    // TERRAIN keeps base damage, terrain stars and average default luck; CO, unit, weather, building, field, support and true damage are out.
    struct TerrainDefenseRule
    {
        std::int32_t stars{0};
        std::int32_t defensePerStar{0};
        bool hpScaled{false};
        CaptureDamageFormula formula{CaptureDamageFormula::AdvanceWars4};
        double luck{0};

        friend bool operator==(const TerrainDefenseRule &, const TerrainDefenseRule &) = default;
    };

    // ACTION_FIRE.calcDamage in LuckDamageMode_Average, which rolls nothing.
    constexpr double averageLuck(double luck, double misfortune)
    {
        if (luck > -misfortune)
        {
            return (luck - misfortune) / 2;
        }
        return 0;
    }

    // Unit::getBonusDefensive truncates its integer bonus, and here the terrain term is the whole bonus.
    constexpr std::int32_t terrainDefenseBonus(const TerrainDefenseRule & rule, std::int32_t hpSteps)
    {
        double scale = 1;
        if (rule.hpScaled)
        {
            scale = static_cast<double>(hpSteps) / UNIT_HP_STEPS;
        }
        return static_cast<std::int32_t>(static_cast<double>(rule.stars * rule.defensePerStar) * scale);
    }

    double terrainReducedDamage(const TerrainDefenseRule & rule, double baseDamage,
                                double offensiveHp, std::int32_t defenderHpSteps);
    double sameActionCounterDamage(const TerrainDefenseRule & cover, double base, double hpBeforeHit,
                                   double rawPrimary, std::int32_t primaryShooterHpSteps);
    double scaleCombatDamage(CaptureDamageFormula formula, double rawBase,
                             std::int32_t offBonus, std::int32_t defBonus);
    double engineShotDamage(double damage);
    double engineHpAfterReply(double hpBefore, double damage);

    MilliFunds liveCombatCapital(MilliFunds cost, double hp);
    inline MilliFunds combatCapitalLoss(MilliFunds cost, double before, double after)
    {
        return liveCombatCapital(cost, before) - liveCombatCapital(cost, after);
    }
}
