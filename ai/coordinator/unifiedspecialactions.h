#pragma once

#include <cstdint>
#include <span>

#include <QString>
#include <QStringList>

#include "ai/coordinator/coordinatorcommon.h"
#include "ai/coordinator/economicledger.h"
#include "game/GameEnums.h"

class GameMap;
class Player;
class Unit;

namespace Coordinator
{
    class UnifiedProductionModel;

    inline constexpr std::int32_t UNIFIED_SILO_BLAST_RADIUS = 2;
    inline constexpr std::int32_t UNIFIED_SILO_DAMAGE_STEPS = 3;
    inline constexpr std::int32_t UNIFIED_NONLETHAL_MIN_HP_STEPS = 1;
    inline constexpr double UNIFIED_NONLETHAL_MIN_REAL_HP = 0.1;
    inline constexpr double UNIFIED_UNSPECIFIED_REAL_HP = -1.0;

    struct SiloRuleParameters
    {
        std::int32_t blastRadius{UNIFIED_SILO_BLAST_RADIUS};
        std::int32_t damageSteps{UNIFIED_SILO_DAMAGE_STEPS};
        QStringList launchBuildings{QLatin1String(SILO_ROCKET_BUILDING_ID)};
    };

    SiloRuleParameters probeSiloParameters(GameMap & map);
    MilliFunds visibleLoadedCargoCapital(Unit * unit, Player * viewer);

    struct SpecialActionUnit
    {
        TilePoint tile{INVALID_TILE};
        MilliFunds replacementCost{0};
        std::int32_t hpSteps{0};
        bool isEnemy{false};
        bool hasMoved{false};
        bool needsSupplyRefill{false};
        std::int32_t engineUnitId{NO_UNIT};
        double realHp{UNIFIED_UNSPECIFIED_REAL_HP};
        MilliFunds loadedCargoCapital{0};
        bool isExactOwner{true};
    };

    struct SiloStrikeQuote
    {
        TilePoint targetCenter{INVALID_TILE};
        MilliFunds netValue{0};
        MilliFunds enemyLoss{0};
        MilliFunds friendlyLoss{0};
        bool hitsUnmovedFriendly{false};
        bool killsOrCripplesEnemy{false};
    };

    struct AreaBuildingActionQuote
    {
        MilliFunds netValue{0};
        MilliFunds enemyLoss{0};
        MilliFunds friendlyLoss{0};
        MilliFunds maxEnemyUnitCost{0};
        bool killsOrCripplesEnemy{false};
        bool refillsFullHpFriendly{false};
    };

    MilliFunds specialDamageCapitalDelta(MilliFunds replacementCost,
                                         std::int32_t hpStepsBefore,
                                         std::int32_t damageSteps,
                                         bool specialDestruction,
                                         double realHpBefore = UNIFIED_UNSPECIFIED_REAL_HP,
                                         MilliFunds loadedCargoCapital = 0);

    SiloStrikeQuote evaluateBestSiloStrike(int mapWidth,
                                           int mapHeight,
                                           TilePoint actorOrigin,
                                           TilePoint siloTile,
                                           MilliFunds actorCost,
                                           std::int32_t actorHpSteps,
                                           std::span<const SpecialActionUnit> boardUnits,
                                           bool specialDestruction,
                                           std::int32_t damageSteps = UNIFIED_SILO_DAMAGE_STEPS,
                                           std::int32_t blastRadius = UNIFIED_SILO_BLAST_RADIUS);

    AreaBuildingActionQuote evaluateAreaBuildingAction(std::span<const TilePoint> targetTiles,
                                                       std::span<const SpecialActionUnit> boardUnits,
                                                       std::int32_t damageSteps,
                                                       GameEnums::BuildingTarget targetMode,
                                                       bool specialDestruction);

    QString selectZeroCostDoorUnit(const UnifiedProductionModel & baseModel,
                                   TilePoint doorSpawnTile,
                                   const QStringList & legalUnitIds);
}
