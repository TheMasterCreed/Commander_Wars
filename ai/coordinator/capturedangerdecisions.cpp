#include "ai/coordinator/capturedangerdecisions.h"

namespace Coordinator
{
    PlannedOccupancy::PlannedOccupancy(std::int32_t width, std::int32_t height, std::span<const OccupantAt> ours,
                                       std::span<const PlannedMove> moves)
        : m_width(width),
          m_height(height),
          m_occupants(static_cast<std::size_t>(std::max(width, 0)) * static_cast<std::size_t>(std::max(height, 0)),
                      NO_UNIT)
    {
        for (const OccupantAt & unit : ours)
        {
            set(unit.tile, unit.unitIndex);
        }
        for (const PlannedMove & move : moves)
        {
            if (at(move.origin.x, move.origin.y) == move.unitIndex)
            {
                set(move.origin, NO_UNIT);
            }
        }
        for (const PlannedMove & move : moves)
        {
            set(move.destination, move.unitIndex);
        }
    }

    std::int32_t PlannedOccupancy::at(std::int32_t x, std::int32_t y) const
    {
        if (!onMap(x, y))
        {
            return NO_UNIT;
        }
        return m_occupants[slot(x, y)];
    }

    PlannedOccupancy PlannedOccupancy::withoutUnits(std::span<const std::int32_t> units) const
    {
        PlannedOccupancy result = *this;
        for (auto & occupant : result.m_occupants)
        {
            if (std::find(units.begin(), units.end(), occupant) != units.end())
            {
                occupant = NO_UNIT;
            }
        }
        return result;
    }

    void PlannedOccupancy::set(const TilePoint & tile, std::int32_t unitIndex)
    {
        if (onMap(tile.x, tile.y))
        {
            m_occupants[slot(tile.x, tile.y)] = unitIndex;
        }
    }

    std::int32_t distinctTileCount(std::vector<TilePoint> tiles)
    {
        const auto before = [](const TilePoint & left, const TilePoint & right)
        {
            return left.y != right.y ? left.y < right.y : left.x < right.x;
        };
        std::sort(tiles.begin(), tiles.end(), before);
        return static_cast<std::int32_t>(std::unique(tiles.begin(), tiles.end()) - tiles.begin());
    }

    ActionCounterDamage isolatedActionCounter(const FireFacts & fire, std::int32_t, std::int32_t)
    {
        return {fire.counterSteps, ActionCounterSource::Isolated};
    }

    ActionHpOutcome hpAfterActionOn(const ActionBundle & bundle, std::int32_t actorHpSteps, TargetHpChain & chain)
    {
        return hpAfterActionOn(bundle, actorHpSteps, chain, isolatedActionCounter);
    }

    ActionHpOutcome hpAfterAction(const ActionBundle & bundle, std::int32_t actorHpSteps)
    {
        TargetHpChain chain;
        return hpAfterActionOn(bundle, actorHpSteps, chain);
    }
}
