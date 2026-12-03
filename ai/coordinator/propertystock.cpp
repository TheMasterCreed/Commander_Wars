#include "ai/coordinator/propertystock.h"

#include <algorithm>

namespace Coordinator
{
    void AssignmentSolver::solve(std::int32_t rowCount, std::int32_t columnCount, std::span<const MilliFunds> weights)
    {
        m_rowCount = rowCount;
        m_columnCount = columnCount;
        m_paddedColumnCount = columnCount + rowCount;
        m_weights.assign(weights.begin(), weights.end());
        m_rowPotential.assign(static_cast<std::size_t>(m_rowCount) + 1, 0);
        m_columnPotential.assign(static_cast<std::size_t>(m_paddedColumnCount) + 1, 0);
        m_columnRow.assign(static_cast<std::size_t>(m_paddedColumnCount) + 1, FREE_COLUMN);
        m_columnPredecessor.assign(static_cast<std::size_t>(m_paddedColumnCount) + 1, 0);
        m_columnAvailable.assign(static_cast<std::size_t>(m_paddedColumnCount) + 1, 1);
        m_augmentations = 0;
        for (std::int32_t row = 1; row <= m_rowCount; ++row)
        {
            augmentFrom(row);
        }
    }

    MilliFunds AssignmentSolver::optimum() const
    {
        MilliFunds total = 0;
        for (std::int32_t column = 1; column <= m_columnCount; ++column)
        {
            const std::int32_t row = m_columnRow[static_cast<std::size_t>(column)];
            if (row != FREE_COLUMN)
            {
                total += weightOf(row, column);
            }
        }
        return total;
    }

    std::int32_t AssignmentSolver::matchedRowOf(std::int32_t columnSlot) const
    {
        const std::int32_t row = m_columnRow[static_cast<std::size_t>(columnSlot) + 1];
        if (row == FREE_COLUMN)
        {
            return NO_STOCK_ROW;
        }
        return row - 1;
    }

    std::vector<std::int32_t> AssignmentSolver::positiveMatching(std::span<const std::int32_t> columnOfSlot) const
    {
        std::vector<std::int32_t> result(static_cast<std::size_t>(m_rowCount), NO_STOCK_COLUMN);
        if (columnOfSlot.size() != static_cast<std::size_t>(m_columnCount))
        {
            return result;
        }
        for (std::int32_t column = 1; column <= m_columnCount; ++column)
        {
            const std::int32_t row = m_columnRow[static_cast<std::size_t>(column)];
            if (row != FREE_COLUMN && weightOf(row, column) > 0)
            {
                result[static_cast<std::size_t>(row - 1)] = columnOfSlot[static_cast<std::size_t>(column - 1)];
            }
        }
        return result;
    }

    MilliFunds AssignmentSolver::optimumWithoutColumn(std::int32_t columnSlot) const
    {
        if (!isColumnMatched(columnSlot))
        {
            return optimum();
        }
        AssignmentSolver reduced = *this;
        reduced.withdrawColumn(columnSlot + 1);
        return reduced.optimum();
    }

    MilliFunds AssignmentSolver::weightOf(std::int32_t row, std::int32_t column) const
    {
        if (column > m_columnCount)
        {
            return 0;
        }
        const std::size_t offset = static_cast<std::size_t>(row - 1) * static_cast<std::size_t>(m_columnCount) +
                                   static_cast<std::size_t>(column - 1);
        return m_weights[offset];
    }

    void AssignmentSolver::withdrawColumn(std::int32_t column)
    {
        const std::int32_t freedRow = m_columnRow[static_cast<std::size_t>(column)];
        m_columnAvailable[static_cast<std::size_t>(column)] = 0;
        m_columnRow[static_cast<std::size_t>(column)] = FREE_COLUMN;
        augmentFrom(freedRow);
    }

    void AssignmentSolver::augmentFrom(std::int32_t row)
    {
        ++m_augmentations;
        m_reduced.assign(static_cast<std::size_t>(m_paddedColumnCount) + 1, ASSIGNMENT_INFINITY);
        m_visited.assign(static_cast<std::size_t>(m_paddedColumnCount) + 1, 0);
        m_columnRow[0] = row;
        std::int32_t current = 0;
        do
        {
            m_visited[static_cast<std::size_t>(current)] = 1;
            const std::int32_t sourceRow = m_columnRow[static_cast<std::size_t>(current)];
            const MilliFunds rowPot = m_rowPotential[static_cast<std::size_t>(sourceRow)];
            const MilliFunds* rowWeights =
                m_weights.data() + static_cast<std::size_t>(sourceRow - 1) * static_cast<std::size_t>(m_columnCount);
            MilliFunds step = ASSIGNMENT_INFINITY;
            std::int32_t next = 0;
            for (std::int32_t column = 1; column <= m_columnCount; ++column)
            {
                const std::size_t slot = static_cast<std::size_t>(column);
                if (m_visited[slot] != 0 || m_columnAvailable[slot] == 0)
                {
                    continue;
                }
                const MilliFunds candidate = -rowWeights[slot - 1] - rowPot - m_columnPotential[slot];
                if (candidate < m_reduced[slot])
                {
                    m_reduced[slot] = candidate;
                    m_columnPredecessor[slot] = current;
                }
                if (m_reduced[slot] < step)
                {
                    step = m_reduced[slot];
                    next = column;
                }
            }
            for (std::int32_t column = m_columnCount + 1; column <= m_paddedColumnCount; ++column)
            {
                const std::size_t slot = static_cast<std::size_t>(column);
                if (m_visited[slot] != 0 || m_columnAvailable[slot] == 0)
                {
                    continue;
                }
                const MilliFunds candidate = -rowPot - m_columnPotential[slot];
                if (candidate < m_reduced[slot])
                {
                    m_reduced[slot] = candidate;
                    m_columnPredecessor[slot] = current;
                }
                if (m_reduced[slot] < step)
                {
                    step = m_reduced[slot];
                    next = column;
                }
            }
            for (std::int32_t column = 0; column <= m_paddedColumnCount; ++column)
            {
                const std::size_t slot = static_cast<std::size_t>(column);
                if (m_visited[slot] != 0)
                {
                    m_rowPotential[static_cast<std::size_t>(m_columnRow[slot])] += step;
                    m_columnPotential[slot] -= step;
                }
                else if (m_reduced[slot] != ASSIGNMENT_INFINITY)
                {
                    m_reduced[slot] -= step;
                }
            }
            current = next;
        }
        while (m_columnRow[static_cast<std::size_t>(current)] != FREE_COLUMN);
        while (current != 0)
        {
            const std::int32_t predecessor = m_columnPredecessor[static_cast<std::size_t>(current)];
            m_columnRow[static_cast<std::size_t>(current)] = m_columnRow[static_cast<std::size_t>(predecessor)];
            current = predecessor;
        }
    }

    AssignmentSubInstance subInstanceWithout(const PropertyStockInstance & instance, std::int32_t excludedRow,
                                               std::int32_t excludedColumn)
    {
        AssignmentSubInstance sub;
        for (std::int32_t column = 0; column < instance.columnCount(); ++column)
        {
            if (column != excludedColumn)
            {
                sub.columnSlots.push_back(column);
            }
        }
        sub.columnCount = static_cast<std::int32_t>(sub.columnSlots.size());
        for (std::int32_t row = 0; row < instance.rowCount(); ++row)
        {
            if (row == excludedRow)
            {
                continue;
            }
            const std::span<const MilliFunds> source = instance.weightRow(row);
            for (const std::int32_t column : sub.columnSlots)
            {
                sub.weights.push_back(source[static_cast<std::size_t>(column)]);
            }
            ++sub.rowCount;
        }
        return sub;
    }

    MarginalTable buildMarginalTable(const PropertyStockInstance & instance, std::int32_t actingRow,
                                     std::int32_t excludedColumn)
    {
        const AssignmentSubInstance sub = subInstanceWithout(instance, actingRow, excludedColumn);
        AssignmentSolver solver;
        solver.solve(sub.rowCount, sub.columnCount, sub.weights);
        MarginalTable table;
        table.unmatched = solver.optimum();
        table.solves = 1;
        table.withoutColumn.assign(static_cast<std::size_t>(instance.columnCount()), table.unmatched);
        for (std::int32_t column = 0; column < sub.columnCount; ++column)
        {
            if (!solver.isColumnMatched(column))
            {
                continue;
            }
            const std::size_t slot = static_cast<std::size_t>(sub.columnSlots[static_cast<std::size_t>(column)]);
            table.withoutColumn[slot] = solver.optimumWithoutColumn(column);
        }
        table.augmentations = solver.augmentationCount();
        return table;
    }

    MarginalTable buildMarginalTableFromScratch(const PropertyStockInstance & instance, std::int32_t actingRow,
                                                std::int32_t excludedColumn)
    {
        const AssignmentSubInstance sub = subInstanceWithout(instance, actingRow, excludedColumn);
        AssignmentSolver solver;
        solver.solve(sub.rowCount, sub.columnCount, sub.weights);
        MarginalTable table;
        table.unmatched = solver.optimum();
        table.solves = 1;
        table.withoutColumn.assign(static_cast<std::size_t>(instance.columnCount()), table.unmatched);
        for (std::int32_t column = 0; column < sub.columnCount; ++column)
        {
            const std::int32_t fullSlot = sub.columnSlots[static_cast<std::size_t>(column)];
            const AssignmentSubInstance reduced = subInstanceWithout(instance, actingRow, fullSlot);
            AssignmentSolver reducedSolver;
            reducedSolver.solve(reduced.rowCount, reduced.columnCount, reduced.weights);
            table.withoutColumn[static_cast<std::size_t>(fullSlot)] = reducedSolver.optimum();
            ++table.solves;
        }
        return table;
    }

    MilliFunds instanceOptimum(const PropertyStockInstance & instance)
    {
        AssignmentSolver solver;
        solver.solve(instance.rowCount(), instance.columnCount(), instance.weights);
        return solver.optimum();
    }

    MilliFunds positionalOptimum(const MarginalTable & marginal, std::span<const MilliFunds> actingWeights,
                                   std::int32_t excludedColumn)
    {
        MilliFunds best = marginal.unmatched;
        for (std::size_t slot = 0; slot < actingWeights.size(); ++slot)
        {
            if (static_cast<std::int32_t>(slot) == excludedColumn || actingWeights[slot] == 0)
            {
                continue;
            }
            best = std::max(best, actingWeights[slot] + marginal.withoutColumn[slot]);
        }
        return best;
    }
}
