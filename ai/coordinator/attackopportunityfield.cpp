#include "ai/coordinator/attackopportunityfield.h"

#include <algorithm>
#include <cstdlib>

namespace Coordinator
{
    namespace
    {
        std::vector<std::uint8_t> buildOccupiedMask(std::int32_t width, std::int32_t height,
                                                    std::span<const TilePoint> occupiedTiles)
        {
            if (occupiedTiles.empty() || width <= 0 || height <= 0)
            {
                return {};
            }
            const auto w = static_cast<std::size_t>(width);
            std::vector<std::uint8_t> mask(w * static_cast<std::size_t>(height), 0);
            for (const TilePoint & tile : occupiedTiles)
            {
                if (tile.x >= 0 && tile.y >= 0 && tile.x < width && tile.y < height)
                {
                    mask[static_cast<std::size_t>(tile.y) * w + static_cast<std::size_t>(tile.x)] = 1;
                }
            }
            return mask;
        }
    }

    AttackOpportunityField::AttackOpportunityField(std::int32_t width, std::int32_t height)
        : m_width(std::max(width, 0)),
          m_height(std::max(height, 0))
    {
    }

    AttackOpportunityField AttackOpportunityField::build(std::int32_t width, std::int32_t height,
                                                         const std::vector<AttackerSpec> & attackers,
                                                         std::span<const TilePoint> occupiedTiles)
    {
        AttackOpportunityField field(width, height);
        field.m_attackers = attackers;
        const MobilityCostGrid blockedGrid(field.m_width, field.m_height);
        const std::vector<std::uint8_t> occupiedMask = buildOccupiedMask(field.m_width, field.m_height, occupiedTiles);
        field.m_slots.reserve(attackers.size());
        for (const AttackerSpec & spec : attackers)
        {
            field.m_slots.push_back(field.buildSlot(spec, blockedGrid, occupiedMask));
        }
        // Cleared so attacker() never hands out a grid the caller may have freed.
        for (AttackerSpec & spec : field.m_attackers)
        {
            spec.grid = nullptr;
        }
        field.buildTileIndex();
        return field;
    }

    std::span<const std::int32_t> AttackOpportunityField::attackerSlotsAt(std::int32_t x, std::int32_t y) const
    {
        if (!onGrid(x, y))
        {
            return {};
        }
        const std::size_t tile = index(x, y);
        const std::size_t begin = m_slotOffsets[tile];
        const std::size_t end = m_slotOffsets[tile + 1];
        return std::span<const std::int32_t>(m_tileSlots.data() + begin, end - begin);
    }

    bool AttackOpportunityField::canAttack(std::int32_t slot, std::int32_t x, std::int32_t y) const
    {
        if (!onGrid(x, y) || !onSlot(slot))
        {
            return false;
        }
        return m_slots[static_cast<std::size_t>(slot)].targets[index(x, y)];
    }

    bool AttackOpportunityField::canOriginateFrom(std::int32_t slot, std::int32_t x, std::int32_t y) const
    {
        if (!onGrid(x, y) || !onSlot(slot))
        {
            return false;
        }
        return m_slots[static_cast<std::size_t>(slot)].origins[index(x, y)];
    }

    DistanceField AttackOpportunityField::buildReach(const AttackerSpec & spec, const MobilityCostGrid & blockedGrid,
                                                     bool usable)
    {
        if (!usable)
        {
            return DistanceField::build(blockedGrid, {}, FieldExpansion::FromSources, 0);
        }
        const std::int32_t limit = spec.canMoveAndFire ? std::max(spec.movementPoints, 0) : 0;
        return DistanceField::build(*spec.grid, {{spec.x, spec.y}}, FieldExpansion::FromSources, limit);
    }

    AttackOpportunityField::SlotData AttackOpportunityField::buildSlot(const AttackerSpec & spec,
                                                                       const MobilityCostGrid & blockedGrid,
                                                                       std::span<const std::uint8_t> occupiedMask) const
    {
        const bool usable = isUsable(spec);
        SlotData slot{buildReach(spec, blockedGrid, usable),
                      std::vector<bool>(tileCount(), false),
                      std::vector<bool>(tileCount(), false)};
        if (!usable)
        {
            return slot;
        }
        std::vector<TilePoint> markedOrigins;
        markOrigins(spec, occupiedMask, slot, markedOrigins);
        markTargets(spec, markedOrigins, slot);
        return slot;
    }

    void AttackOpportunityField::markOrigins(const AttackerSpec & spec, std::span<const std::uint8_t> occupiedMask,
                                             SlotData & slot, std::vector<TilePoint> & markedOrigins) const
    {
        // Firing without moving is always legal, even with a negative allowance or on own occupied tile.
        slot.origins[index(spec.x, spec.y)] = true;
        markedOrigins.push_back(TilePoint{spec.x, spec.y});
        if (!spec.canMoveAndFire || spec.movementPoints <= 0)
        {
            return;
        }
        const bool manhattanBounded = !spec.grid->hasZeroCost();
        const std::int32_t minY = manhattanBounded ? std::max<std::int32_t>(0, spec.y - spec.movementPoints) : 0;
        const std::int32_t maxY = manhattanBounded ? std::min<std::int32_t>(m_height - 1, spec.y + spec.movementPoints)
                                                   : m_height - 1;
        const std::int32_t minX = manhattanBounded ? std::max<std::int32_t>(0, spec.x - spec.movementPoints) : 0;
        const std::int32_t maxX = manhattanBounded ? std::min<std::int32_t>(m_width - 1, spec.x + spec.movementPoints)
                                                   : m_width - 1;
        for (std::int32_t y = minY; y <= maxY; ++y)
        {
            for (std::int32_t x = minX; x <= maxX; ++x)
            {
                if (x == spec.x && y == spec.y)
                {
                    continue;
                }
                const std::size_t tileIdx = index(x, y);
                if (!occupiedMask.empty() && occupiedMask[tileIdx] != 0)
                {
                    continue;
                }
                if (slot.reach.reachable(x, y, spec.movementPoints))
                {
                    slot.origins[tileIdx] = true;
                    markedOrigins.push_back(TilePoint{x, y});
                }
            }
        }
    }

    void AttackOpportunityField::markTargets(const AttackerSpec & spec, const std::vector<TilePoint> & markedOrigins,
                                             SlotData & slot) const
    {
        for (const TilePoint & origin : markedOrigins)
        {
            markRing(spec, origin.x, origin.y, slot);
        }
    }

    void AttackOpportunityField::markRing(const AttackerSpec & spec, std::int32_t originX, std::int32_t originY,
                                          SlotData & slot) const
    {
        for (std::int32_t dy = -spec.maxRange; dy <= spec.maxRange; ++dy)
        {
            const std::int32_t verticalSteps = std::abs(dy);
            const std::int32_t horizontalBudget = spec.maxRange - verticalSteps;
            for (std::int32_t dx = -horizontalBudget; dx <= horizontalBudget; ++dx)
            {
                const std::int32_t horizontalSteps = std::abs(dx);
                if (verticalSteps + horizontalSteps < spec.minRange)
                {
                    continue;
                }
                const std::int32_t targetX = originX + dx;
                const std::int32_t targetY = originY + dy;
                if (onGrid(targetX, targetY))
                {
                    slot.targets[index(targetX, targetY)] = true;
                }
            }
        }
    }

    void AttackOpportunityField::buildTileIndex()
    {
        const std::size_t tiles = tileCount();
        m_slotOffsets.assign(tiles + 1, 0);
        for (const SlotData & slot : m_slots)
        {
            for (std::size_t tile = 0; tile < tiles; ++tile)
            {
                if (slot.targets[tile])
                {
                    ++m_slotOffsets[tile + 1];
                }
            }
        }
        for (std::size_t tile = 0; tile < tiles; ++tile)
        {
            m_slotOffsets[tile + 1] += m_slotOffsets[tile];
        }
        m_tileSlots.assign(m_slotOffsets[tiles], 0);
        std::vector<std::size_t> cursors(m_slotOffsets.begin(), m_slotOffsets.end() - 1);
        // Slots ascend because the outer loop walks them in order.
        for (std::size_t slot = 0; slot < m_slots.size(); ++slot)
        {
            for (std::size_t tile = 0; tile < tiles; ++tile)
            {
                if (m_slots[slot].targets[tile])
                {
                    m_tileSlots[cursors[tile]] = static_cast<std::int32_t>(slot);
                    ++cursors[tile];
                }
            }
        }
    }
}
