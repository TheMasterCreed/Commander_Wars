#pragma once

#include <QJsonObject>
#include <cstdint>
#include <optional>
#include <span>

class GameMap;
class Player;
class QString;

namespace Coordinator
{
    struct DailyFuelUpkeep
    {
        std::int32_t baseDaily{0};
        std::int32_t stealthExtra{0};
    };
    DailyFuelUpkeep probeUnitDailyFuelUpkeep(GameMap &map, Player &owner, const QString &unitId, bool canStealth);
    class BattlefieldKnowledge;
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
                                bool seedTurnPoolFromDynamic = false);
} // namespace Coordinator
