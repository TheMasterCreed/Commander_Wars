#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "ai/coordinator/mobilityfield.h"

namespace Coordinator
{
    struct AttackerSpec
    {
        std::int32_t unitIndex{-1};
        std::int32_t x{0};
        std::int32_t y{0};
        std::int32_t movementPoints{0};
        std::int32_t minRange{1};
        std::int32_t maxRange{1};
        bool canMoveAndFire{false};
        // Caller owned, read during build() only.
        const MobilityCostGrid* grid{nullptr};
    };

    class AttackOpportunityField
    {
    public:
        AttackOpportunityField() = default;

        static AttackOpportunityField build(std::int32_t width, std::int32_t height,
                                            const std::vector<AttackerSpec> & attackers,
                                            std::span<const TilePoint> occupiedTiles = {});

        std::int32_t width() const
        {
            return m_width;
        }

        std::int32_t height() const
        {
            return m_height;
        }

        std::int32_t attackerCount() const
        {
            return static_cast<std::int32_t>(m_attackers.size());
        }

        // Precondition for attacker() and reach(): 0 <= slot < attackerCount().
        const AttackerSpec & attacker(std::int32_t slot) const
        {
            return m_attackers[static_cast<std::size_t>(slot)];
        }

        std::span<const std::int32_t> attackerSlotsAt(std::int32_t x, std::int32_t y) const;
        bool canAttack(std::int32_t slot, std::int32_t x, std::int32_t y) const;
        bool canOriginateFrom(std::int32_t slot, std::int32_t x, std::int32_t y) const;

        const DistanceField & reach(std::int32_t slot) const
        {
            return m_slots[static_cast<std::size_t>(slot)].reach;
        }

        bool threatened(std::int32_t x, std::int32_t y) const
        {
            return !attackerSlotsAt(x, y).empty();
        }

    private:
        struct SlotData
        {
            DistanceField reach;
            std::vector<bool> origins;
            std::vector<bool> targets;
        };

        AttackOpportunityField(std::int32_t width, std::int32_t height);

        bool onGrid(std::int32_t x, std::int32_t y) const
        {
            return x >= 0 && y >= 0 && x < m_width && y < m_height;
        }

        bool onSlot(std::int32_t slot) const
        {
            return slot >= 0 && slot < attackerCount();
        }

        std::size_t index(std::int32_t x, std::int32_t y) const
        {
            return static_cast<std::size_t>(y) * static_cast<std::size_t>(m_width) + static_cast<std::size_t>(x);
        }

        std::size_t tileCount() const
        {
            return static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height);
        }

        bool isUsable(const AttackerSpec & spec) const
        {
            return spec.grid != nullptr && spec.grid->onGrid(spec.x, spec.y) && onGrid(spec.x, spec.y);
        }

        static DistanceField buildReach(const AttackerSpec & spec, const MobilityCostGrid & blockedGrid, bool usable);
        SlotData buildSlot(const AttackerSpec & spec, const MobilityCostGrid & blockedGrid,
                           std::span<const std::uint8_t> occupiedMask) const;
        void markOrigins(const AttackerSpec & spec, std::span<const std::uint8_t> occupiedMask, SlotData & slot,
                         std::vector<TilePoint> & markedOrigins) const;
        void markTargets(const AttackerSpec & spec, const std::vector<TilePoint> & markedOrigins, SlotData & slot) const;
        void markRing(const AttackerSpec & spec, std::int32_t originX, std::int32_t originY, SlotData & slot) const;
        void buildTileIndex();

        std::int32_t m_width{0};
        std::int32_t m_height{0};
        std::vector<AttackerSpec> m_attackers;
        std::vector<SlotData> m_slots;
        std::vector<std::size_t> m_slotOffsets;
        std::vector<std::int32_t> m_tileSlots;
    };
}
