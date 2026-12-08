#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>

#include <QtGlobal>

#include "ai/coordinator/combatforecast.h"

class GameMap;

namespace Coordinator
{
    class BattlefieldKnowledge;
    class DamageOracle;
    class MobilityFieldCache;
    struct PropertyFacts;

    std::shared_ptr<CombatTerrain> buildCombatTerrain(
        GameMap & map,
        const BattlefieldKnowledge & knowledge,
        MobilityFieldCache & mobility,
        std::int64_t & work,
        std::optional<quint32> turnLuckNonce = std::nullopt,
        std::span<const RememberedStealthEnemy> rememberedStealth = {},
        DamageOracle * pSharedAverageOracle = nullptr,
        DamageOracle * pSharedLuckOracle = nullptr);
}
