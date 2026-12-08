#include "ai/coordinator/attackopportunitybuilder.h"

#include <deque>
#include <unordered_map>

#include "ai/coordinator/battlefieldknowledge.h"
#include "ai/coordinator/mobilityfieldcache.h"

#include "game/gamemap.h"
#include "game/player.h"

namespace Coordinator
{
    AttackOpportunityField buildAttackOpportunityField(GameMap & map, const BattlefieldKnowledge & knowledge, MobilityFieldCache & cache)
    {
        const MobilityFieldCache::ScopedFreeze freeze(cache, map);
        std::vector<TilePoint> nonEnemyBlockers;
        std::vector<TilePoint> occupiedTiles;
        const std::vector<KnownUnit> & units = knowledge.units();
        nonEnemyBlockers.reserve(units.size());
        occupiedTiles.reserve(units.size());
        for (const KnownUnit & unit : units)
        {
            if (unit.carrier != KnownUnit::NO_CARRIER || unit.hpRounded <= 0)
            {
                continue;
            }
            const Relation rel = knowledge.relation(unit.ownerId);
            // Unmoved friendly units can vacate during F0; CombatReplyPosition resolves post-F0 occupancy.
            if (rel == Relation::Own && !unit.hasMoved)
            {
                continue;
            }
            occupiedTiles.push_back(TilePoint{unit.x, unit.y});
            if (rel != Relation::Enemy)
            {
                nonEnemyBlockers.push_back(TilePoint{unit.x, unit.y});
            }
        }
        std::deque<MobilityCostGrid> blockedGrids;
        std::unordered_map<const MobilityCostGrid*, const MobilityCostGrid*> blockedByRawGrid;
        std::vector<AttackerSpec> attackers;
        for (std::size_t i = 0; i < units.size(); ++i)
        {
            const KnownUnit & unit = units[i];
            if (knowledge.relation(unit.ownerId) != Relation::Enemy ||
                unit.carrier != KnownUnit::NO_CARRIER ||
                !unit.canFire)
            {
                continue;
            }
            Player* pOwner = map.getPlayer(unit.ownerId);
            if (pOwner == nullptr)
            {
                continue;
            }
            const MobilityCostGrid & rawGrid = cache.grid(map, *pOwner, unit.unitId);
            const MobilityCostGrid* pEffectiveGrid = &rawGrid;
            if (!unit.ignoresUnitCollision && !nonEnemyBlockers.empty())
            {
                auto [it, inserted] = blockedByRawGrid.try_emplace(&rawGrid, nullptr);
                if (inserted)
                {
                    blockedGrids.push_back(rawGrid.withBlockedTiles(nonEnemyBlockers));
                    it->second = &blockedGrids.back();
                }
                pEffectiveGrid = it->second;
            }
            attackers.push_back(AttackerSpec{
                .unitIndex = static_cast<std::int32_t>(i),
                .x = unit.x,
                .y = unit.y,
                .movementPoints = unit.movementPoints,
                .minRange = unit.minRange,
                .maxRange = unit.maxRange,
                .canMoveAndFire = unit.canMoveAndFire,
                .grid = pEffectiveGrid,
            });
        }
        return AttackOpportunityField::build(knowledge.width(), knowledge.height(), attackers, occupiedTiles);
    }
}
