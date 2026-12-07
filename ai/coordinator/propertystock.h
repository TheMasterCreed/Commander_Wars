#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include "ai/coordinator/bundlevaluation.h"
#include "ai/coordinator/coordinatorcommon.h"
#include "ai/coordinator/mobilityfield.h"
#include "ai/coordinator/ownershipschedule.h"
#include "ai/coordinator/propertyeconomics.h"

namespace Coordinator
{
    constexpr std::int32_t NO_STOCK_ROW = -1;
    constexpr std::int32_t NO_STOCK_COLUMN = -1;
    constexpr std::int32_t NO_BUILDING_INDEX = -1;
    constexpr std::int32_t UNLIMITED_FUEL = -1;

    enum class FuelProjectionMode : std::int8_t
    {
        Relaxed,
        Projected,
    };

    constexpr OwnerSign STOCK_OWNER_AFTER = OwnerSign::Ours;

    struct PropertyStockHolding
    {
        PropertyIncome income{};
        OwnerSign owner{OwnerSign::Neutral};
    };

    struct PropertyStockColumn
    {
        std::int32_t slot{NO_STOCK_COLUMN};
        TilePoint tile{INVALID_TILE};
        PropertyIncome income{};
        OwnerSign ownerBefore{OwnerSign::Neutral};
        std::int32_t buildingIndex{NO_BUILDING_INDEX};

        friend constexpr bool operator==(const PropertyStockColumn &, const PropertyStockColumn &) = default;
    };

    struct PropertyStockRow
    {
        std::int32_t knowledgeIndex{NO_UNIT};
        std::int32_t gridIdentity{NO_STOCK_ROW};
        std::int32_t movementPoints{0};
        std::int32_t capturePoints{0};
        std::int32_t captureRate{0};
        TilePoint tile{INVALID_TILE};

        friend constexpr bool operator==(const PropertyStockRow &, const PropertyStockRow &) = default;
    };

    struct ArrivalFacts
    {
        std::int32_t arrivalActivations{UNREACHABLE};
        std::int32_t carriedPoints{0};
        std::int32_t ratePerTurn{0};
    };

    enum class RawOwnershipStatus : std::int8_t
    {
        Owned,
        Never,
        Overflow,
    };

    struct RawOwnership
    {
        RawOwnershipStatus status{RawOwnershipStatus::Never};
        std::int32_t turns{NO_CAPTURE_TURNS};
    };

    // First ownership with no horizon cut; Owned can still be below 1 when the capture completes today.
    constexpr RawOwnership rawOwnedTurns(std::int32_t arrivalActivations, std::int32_t carriedPoints,
                                         std::int32_t ratePerTurn, std::int32_t pointsToCapture)
    {
        if (arrivalActivations <= 0 || ratePerTurn <= 0)
        {
            return {};
        }
        const std::int64_t ownedTurns = static_cast<std::int64_t>(arrivalActivations) +
            widenedCaptureTurns(carriedPoints, ratePerTurn, pointsToCapture) - 1;
        if (ownedTurns > std::numeric_limits<std::int32_t>::max())
        {
            return {RawOwnershipStatus::Overflow, NO_CAPTURE_TURNS};
        }
        return {RawOwnershipStatus::Owned, static_cast<std::int32_t>(ownedTurns)};
    }

    constexpr std::int32_t ownedTurnsUntil(std::int32_t arrivalActivations, std::int32_t carriedPoints,
                                           std::int32_t ratePerTurn, std::int32_t pointsToCapture,
                                           std::int32_t horizonTurns)
    {
        const RawOwnership raw = rawOwnedTurns(arrivalActivations, carriedPoints, ratePerTurn, pointsToCapture);
        if (raw.status != RawOwnershipStatus::Owned || raw.turns >= horizonTurns)
        {
            return NO_CAPTURE_TURNS;
        }
        return raw.turns;
    }

    constexpr MilliFunds columnStreamValue(const PropertyStockColumn & column, std::int32_t ownedTurns,
                                           std::int32_t horizonTurns)
    {
        const CaptureFacts facts{
            .income = column.income,
            .ownerBefore = column.ownerBefore,
            .ownerAfter = STOCK_OWNER_AFTER,
            .turnsUntilOwned = ownedTurns,
        };
        return capturePropertyContinuation(facts, horizonTurns);
    }

    constexpr MilliFunds columnWeight(const PropertyStockColumn & column, const ArrivalFacts & arrival,
                                      std::int32_t pointsToCapture, std::int32_t horizonTurns)
    {
        const std::int32_t ownedTurns = ownedTurnsUntil(arrival.arrivalActivations, arrival.carriedPoints,
                                                        arrival.ratePerTurn, pointsToCapture, horizonTurns);
        return columnStreamValue(column, ownedTurns, horizonTurns);
    }

    constexpr MilliFunds ownedBaseline(std::span<const PropertyStockHolding> holdings, std::int32_t horizonTurns)
    {
        MilliFunds total = 0;
        for (const PropertyStockHolding & holding : holdings)
        {
            total += holding.income.valuePerTurn(holding.owner) * horizonTurns;
        }
        return total;
    }

    constexpr MilliFunds ownershipFlipSwing(const PropertyStockColumn & column, std::int32_t horizonTurns)
    {
        return incomeSwing(column.income, horizonTurns, column.ownerBefore, STOCK_OWNER_AFTER);
    }

    constexpr std::int32_t COLUMN_CEILING_TERMS = 2;

    constexpr MilliFunds propertyStockCeiling(std::span<const PropertyStockColumn> columns,
                                              MilliFunds ownedBaseline, std::int32_t horizonTurns)
    {
        MilliFunds total = ownedBaseline;
        for (const PropertyStockColumn & column : columns)
        {
            const MilliFunds swing = ownershipFlipSwing(column, horizonTurns);
            if (swing > 0)
            {
                total += COLUMN_CEILING_TERMS * swing;
            }
        }
        return total;
    }

    inline PropertyStockColumn mirroredColumn(const PropertyStockColumn & column)
    {
        PropertyStockColumn mirrored = column;
        mirrored.income = column.income.mirrored();
        mirrored.ownerBefore = mirroredSign(column.ownerBefore);
        return mirrored;
    }

    inline PropertyStockColumn capturedColumn(const PropertyStockColumn & column)
    {
        PropertyStockColumn captured = column;
        captured.ownerBefore = STOCK_OWNER_AFTER;
        return captured;
    }

    constexpr MilliFunds ASSIGNMENT_INFINITY_HEADROOM = 4;
    constexpr MilliFunds ASSIGNMENT_INFINITY = std::numeric_limits<MilliFunds>::max() / ASSIGNMENT_INFINITY_HEADROOM;

    class AssignmentSolver
    {
    public:
        void solve(std::int32_t rowCount, std::int32_t columnCount, std::span<const MilliFunds> weights);
        // Reuses duals for value queries. Use solve() when consuming a canonical witness.
        MilliFunds solveValue(std::int32_t rowCount, std::int32_t columnCount, std::span<const MilliFunds> weights);
        MilliFunds optimum() const;

        bool isColumnMatched(std::int32_t columnSlot) const
        {
            return m_columnRow[static_cast<std::size_t>(columnSlot) + 1] != FREE_COLUMN;
        }

        std::int32_t matchedRowOf(std::int32_t columnSlot) const;
        // One entry per row: the column a positive-weight match pairs it with, else NO_STOCK_COLUMN.
        std::vector<std::int32_t> positiveMatching(std::span<const std::int32_t> columnOfSlot) const;
        MilliFunds optimumWithoutColumn(std::int32_t columnSlot) const;

        std::int64_t augmentationCount() const
        {
            return m_augmentations;
        }

    private:
        static constexpr std::int32_t FREE_COLUMN = 0;

        MilliFunds weightOf(std::int32_t row, std::int32_t column) const;

        MilliFunds costOf(std::int32_t row, std::int32_t column) const
        {
            return -weightOf(row, column);
        }

        void withdrawColumn(std::int32_t column);
        void augmentFrom(std::int32_t row);
        void repairFreeColumn(std::int32_t freeCol);

        std::int32_t m_rowCount{0};
        std::int32_t m_columnCount{0};
        std::vector<MilliFunds> m_weights;
        std::vector<MilliFunds> m_rowPotential;
        std::vector<MilliFunds> m_columnPotential;
        std::vector<std::int32_t> m_columnRow;
        std::vector<std::int32_t> m_columnPredecessor;
        std::vector<std::uint8_t> m_columnAvailable;
        std::vector<MilliFunds> m_reduced;
        std::vector<std::uint8_t> m_visited;
        std::vector<std::uint8_t> m_changedRows;
        std::vector<std::int32_t> m_rowCol;
        std::vector<std::int32_t> m_colPredRow;
        std::vector<std::int32_t> m_rowPredCol;
        std::vector<MilliFunds> m_rowReduced;
        std::vector<std::uint8_t> m_rowVisited;
        bool m_assignmentReady{false};
        std::int64_t m_augmentations{0};
    };

    struct PropertyStockInstance
    {
        std::vector<PropertyStockRow> rows;
        std::vector<PropertyStockColumn> columns;
        std::vector<MilliFunds> weights;

        std::int32_t rowCount() const
        {
            return static_cast<std::int32_t>(rows.size());
        }

        std::int32_t columnCount() const
        {
            return static_cast<std::int32_t>(columns.size());
        }

        std::span<const MilliFunds> weightRow(std::int32_t row) const
        {
            const std::size_t offset = static_cast<std::size_t>(row) * columns.size();
            return std::span<const MilliFunds>(weights.data() + offset, columns.size());
        }
    };

    struct MarginalTable
    {
        MilliFunds unmatched{0};
        std::vector<MilliFunds> withoutColumn;
        std::int64_t solves{0};
        std::int64_t augmentations{0};
    };

    struct AssignmentSubInstance
    {
        std::vector<MilliFunds> weights;
        std::vector<std::int32_t> columnSlots;
        std::int32_t rowCount{0};
        std::int32_t columnCount{0};
    };

    AssignmentSubInstance subInstanceWithout(const PropertyStockInstance & instance, std::int32_t excludedRow,
                                               std::int32_t excludedColumn);
    MarginalTable buildMarginalTable(const PropertyStockInstance & instance, std::int32_t actingRow,
                                     std::int32_t excludedColumn);
    MarginalTable buildMarginalTableFromScratch(const PropertyStockInstance & instance, std::int32_t actingRow,
                                                std::int32_t excludedColumn);
    MilliFunds instanceOptimum(const PropertyStockInstance & instance);
    MilliFunds positionalOptimum(const MarginalTable & marginal, std::span<const MilliFunds> actingWeights,
                                   std::int32_t excludedColumn);
}
