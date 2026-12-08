#pragma once

#include <QJsonObject>
#include <cstdint>
#include <optional>
#include <span>

class GameMap;

namespace Coordinator
{
    class BattlefieldKnowledge;
    class DamageOracle;
    class EnemyProdRolloutCache;
    class MobilityFieldCache;
    class PropertyStockField;
    struct AssignmentResult;
    struct DecisionTraceIdentity;
    struct MasterPlanHandoff;
    struct PropertyFacts;
    struct RememberedStealthEnemy;
    struct ReplyBoard;
    class ReplyFactsBuilder;
    enum class CombatMode
    {
        Off,
        Recorded,
        Acting
    };
    CombatMode combatMode();
    QJsonObject planUnifiedTurn(const DecisionTraceIdentity &identity, GameMap &map,
                                const BattlefieldKnowledge &knowledge, MobilityFieldCache &mobility,
                                const MasterPlanHandoff &handoff, const ReplyBoard &initialBoard,
                                const PropertyStockField &field, AssignmentResult &assignment,
                                std::span<const PropertyFacts> properties,
                                std::int64_t allowance = 0,
                                ReplyFactsBuilder *replyFacts = nullptr,
                                std::optional<quint32> turnLuckNonce = std::nullopt,
                                std::span<const RememberedStealthEnemy> rememberedStealth = {},
                                std::int64_t *turnWorkPool = nullptr,
                                bool seedTurnPoolFromDynamic = false,
                                DamageOracle *pSharedAverageOracle = nullptr,
                                DamageOracle *pSharedLuckOracle = nullptr,
                                EnemyProdRolloutCache *pEnemyProdCache = nullptr);
} // namespace Coordinator
