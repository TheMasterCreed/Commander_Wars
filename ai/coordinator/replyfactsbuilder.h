#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include <QString>

#include "ai/coordinator/attackopportunityfield.h"
#include "ai/coordinator/battlefieldknowledge.h"
#include "ai/coordinator/damageoracle.h"
#include "ai/coordinator/propertyeconomics.h"
#include "ai/coordinator/propertystockfield.h"
#include "ai/coordinator/replyfacts.h"
#include "game/GameEnums.h"

class GameMap;
class Unit;

namespace Coordinator
{
    bool mapHasCombatModifiers(GameMap & map);
    CaptureDamageFormula damageFormula(GameEnums::DamageFormula formula);
    double coScaledBaseDamage(GameMap & map, CaptureDamageFormula formula,
                              Unit & attacker, QPoint atkPos, Unit & defender, QPoint defPos,
                              double rawBase, bool isDefender);
    TerrainDefenseRule projectedTerrainRule(GameMap &map, Unit &actor, const TilePoint &tile);
    bool ownBuildingAt(GameMap & map, const TilePoint & tile, std::int32_t ownerId);
    ReplyBoard replyBoardOf(const BattlefieldKnowledge & knowledge);

    // No engine damage call; the scripts it does run are weapon, unit-type, terrain and our actor's own.
    class ReplyFactsBuilder
    {
    public:
        ReplyFactsBuilder(GameMap & map, const BattlefieldKnowledge & knowledge,
                          const AttackOpportunityField & enemyReach, std::span<const PropertyFacts> properties,
                          const PropertyStockField & propertyStock, DamageOracle & oracle);

        std::shared_ptr<const ReplyTileFacts> tileFacts(const TilePoint & target);
        std::shared_ptr<const ReplyFacts> factsFor(std::int32_t actorIndex, Unit & actor,
                                                   const TilePoint & destination);

        void countCandidate()
        {
            ++m_stats.candidates;
        }

        const ReplyFactsStats & stats() const
        {
            return m_stats;
        }

    private:
        struct ActorKey
        {
            std::int32_t actorIndex{NO_UNIT};
            std::int32_t x{0};
            std::int32_t y{0};

            friend bool operator==(const ActorKey &, const ActorKey &) = default;
        };

        struct ActorEntry
        {
            bool occupied{false};
            ActorKey key;
            std::shared_ptr<const ReplyFacts> value;
        };

        struct BaseCostEntry
        {
            bool occupied{false};
            QString unitId;
            MilliFunds cost{0};
        };

        const KnownUnit & known(std::int32_t knowledgeIndex) const;
        std::shared_ptr<const ReplyTileFacts> cachedTileFacts(const TilePoint & target);
        std::shared_ptr<const ReplyFacts> findActorFacts(const ActorKey & key) const;
        void insertActorFacts(const ActorKey & key, const std::shared_ptr<const ReplyFacts> & value);
        MilliFunds cachedBaseCost(const QString & unitId);
        ReplyShooterFacts shooterFacts(const EnemyShot & shot, const TilePoint & target);
        void priceShooter(ReplyShooterFacts & shooter);

        GameMap & m_map;
        const BattlefieldKnowledge & m_knowledge;
        const AttackOpportunityField & m_enemyReach;
        std::span<const PropertyFacts> m_properties;
        const PropertyStockField & m_propertyStock;
        DamageOracle & m_oracle;
        PlannedOccupancy m_emptyBoard;
        std::int32_t m_width{0};
        std::int32_t m_height{0};
        std::vector<std::shared_ptr<const ReplyTileFacts>> m_tiles;
        std::vector<ActorEntry> m_actors;
        std::size_t m_actorCount{0};
        std::vector<BaseCostEntry> m_baseCosts;
        std::size_t m_baseCostCount{0};
        std::vector<std::int16_t> m_tileBaseDefense;
        bool m_hasRulesCache{false};
        std::int32_t m_ruleDefensePerStar{0};
        bool m_ruleHpScaled{false};
        CaptureDamageFormula m_ruleFormula{CaptureDamageFormula::AdvanceWars4};
        bool m_hasCombatModifiers{false};
        bool m_profileTimings{false};
        ReplyFactsStats m_stats;
    };
}
