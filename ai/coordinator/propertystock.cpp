#include "ai/coordinator/propertystock.h"

#include <algorithm>

namespace Coordinator
{
    void AssignmentSolver::solve(std::int32_t rowCount, std::int32_t columnCount, std::span<const MilliFunds> weights)
    {
        m_assignmentReady = false;
        m_rowCount = rowCount;
        m_columnCount = columnCount;
        m_weights.assign(weights.begin(), weights.end());
        m_rowPotential.assign(static_cast<std::size_t>(m_rowCount) + 1, 0);
        m_columnPotential.assign(static_cast<std::size_t>(m_columnCount) + 1, 0);
        m_columnRow.assign(static_cast<std::size_t>(m_columnCount) + 1, FREE_COLUMN);
        m_columnPredecessor.assign(static_cast<std::size_t>(m_columnCount) + 1, 0);
        m_columnAvailable.assign(static_cast<std::size_t>(m_columnCount) + 1, 1);
        m_augmentations = 0;
        for (std::int32_t row = 1; row <= m_rowCount; ++row)
        {
            augmentFrom(row);
        }
        m_assignmentReady = true;
    }

    MilliFunds AssignmentSolver::solveValue(std::int32_t rowCount, std::int32_t columnCount,
                                            std::span<const MilliFunds> weights)
    {
        if (!m_assignmentReady || rowCount != m_rowCount || columnCount != m_columnCount ||
            weights.size() != m_weights.size())
        {
            solve(rowCount, columnCount, weights);
            return optimum();
        }

        m_changedRows.assign(static_cast<std::size_t>(m_rowCount) + 1, 0);
        const auto columns = static_cast<std::size_t>(m_columnCount);
        std::int32_t changes = 0;
        for (std::int32_t row = 1; row <= m_rowCount; ++row)
        {
            const auto offset = static_cast<std::size_t>(row - 1) * columns;
            if (!std::ranges::equal(weights.subspan(offset, columns),
                                    std::span<const MilliFunds>(m_weights).subspan(offset, columns)))
            {
                m_changedRows[static_cast<std::size_t>(row)] = 1;
                ++changes;
            }
        }
        m_augmentations = 0;
        if (changes == 0)
            return optimum();
        if (changes == m_rowCount)
        {
            solve(rowCount, columnCount, weights);
            return optimum();
        }

        m_assignmentReady = false;
        for (std::int32_t col = 1; col <= m_columnCount; ++col)
        {
            auto & matched = m_columnRow[static_cast<std::size_t>(col)];
            if (m_changedRows[static_cast<std::size_t>(matched)] != 0)
                matched = FREE_COLUMN;
        }
        for (std::int32_t row = 1; row <= m_rowCount; ++row)
        {
            const auto rowIndex = static_cast<std::size_t>(row);
            if (m_changedRows[rowIndex] == 0)
                continue;
            const auto offset = static_cast<std::size_t>(row - 1) * columns;
            std::ranges::copy(weights.subspan(offset, columns), m_weights.begin() + offset);
            // Repair feasibility for this row (capped at 0 for the virtual unmatched sink).
            MilliFunds potential = 0;
            for (std::int32_t col = 1; col <= m_columnCount; ++col)
            {
                potential = std::min(potential, costOf(row, col) - m_columnPotential[static_cast<std::size_t>(col)]);
            }
            m_rowPotential[rowIndex] = potential;
        }
        for (std::int32_t row = 1; row <= m_rowCount; ++row)
        {
            if (m_changedRows[static_cast<std::size_t>(row)] != 0)
                augmentFrom(row);
        }

        // Repair any freed column retaining a negative dual via O(V^2) transposed augmentation instead of cold restart.
        bool builtRowCol = false;
        for (std::int32_t col = 1; col <= m_columnCount; ++col)
        {
            const auto index = static_cast<std::size_t>(col);
            if (m_columnRow[index] == FREE_COLUMN && m_columnPotential[index] < 0)
            {
                if (!builtRowCol)
                {
                    m_rowCol.assign(static_cast<std::size_t>(m_rowCount) + 1, FREE_COLUMN);
                    for (std::int32_t c = 1; c <= m_columnCount; ++c)
                    {
                        const std::int32_t r = m_columnRow[static_cast<std::size_t>(c)];
                        if (r != FREE_COLUMN)
                            m_rowCol[static_cast<std::size_t>(r)] = c;
                    }
                    builtRowCol = true;
                }
                repairFreeColumn(col);
            }
        }
        m_assignmentReady = true;
        return optimum();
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
        m_reduced.assign(static_cast<std::size_t>(m_columnCount) + 1, ASSIGNMENT_INFINITY);
        m_visited.assign(static_cast<std::size_t>(m_columnCount) + 1, 0);
        m_columnRow[0] = row;
        std::int32_t current = 0;
        MilliFunds dummySlack = ASSIGNMENT_INFINITY;
        std::int32_t dummyPred = 0;
        bool reachedDummy = false;
        do
        {
            m_visited[static_cast<std::size_t>(current)] = 1;
            const std::int32_t sourceRow = m_columnRow[static_cast<std::size_t>(current)];
            const MilliFunds rowPot = m_rowPotential[static_cast<std::size_t>(sourceRow)];
            const MilliFunds toDummy = -rowPot;
            if (toDummy < dummySlack)
            {
                dummySlack = toDummy;
                dummyPred = current;
            }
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
            // Strict '<' preserves identical tie-breaking against real columns 1..C before the virtual dummy sink.
            if (dummySlack < step)
            {
                step = dummySlack;
                reachedDummy = true;
            }
            for (std::int32_t column = 0; column <= m_columnCount; ++column)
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
            dummySlack -= step;
            if (reachedDummy)
            {
                current = dummyPred;
                break;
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

    void AssignmentSolver::repairFreeColumn(std::int32_t freeCol)
    {
        ++m_augmentations;
        const auto cols = static_cast<std::size_t>(m_columnCount);
        const auto rows = static_cast<std::size_t>(m_rowCount);
        m_visited.assign(cols + 1, 0);
        m_colPredRow.assign(cols + 1, 0);
        m_rowVisited.assign(rows + 1, 0);
        m_rowPredCol.assign(rows + 1, 0);
        m_rowReduced.assign(rows + 1, ASSIGNMENT_INFINITY);

        std::int32_t curCol = freeCol;
        m_visited[static_cast<std::size_t>(freeCol)] = 1;
        MilliFunds freeSinkSlack = -m_columnPotential[static_cast<std::size_t>(freeCol)];
        std::int32_t freeSinkCol = freeCol;

        for (;;)
        {
            const MilliFunds colPot = m_columnPotential[static_cast<std::size_t>(curCol)];
            MilliFunds rowStep = ASSIGNMENT_INFINITY;
            std::int32_t bestRow = 0;
            for (std::int32_t r = 1; r <= m_rowCount; ++r)
            {
                const auto rSlot = static_cast<std::size_t>(r);
                if (m_rowVisited[rSlot] != 0)
                    continue;
                const MilliFunds w = m_weights[(rSlot - 1) * cols + static_cast<std::size_t>(curCol - 1)];
                const MilliFunds cand = -w - m_rowPotential[rSlot] - colPot;
                if (cand < m_rowReduced[rSlot])
                {
                    m_rowReduced[rSlot] = cand;
                    m_rowPredCol[rSlot] = curCol;
                }
                if (m_rowReduced[rSlot] < rowStep)
                {
                    rowStep = m_rowReduced[rSlot];
                    bestRow = r;
                }
            }
            if (freeSinkSlack <= rowStep)
            {
                const MilliFunds step = freeSinkSlack;
                for (std::int32_t c = 1; c <= m_columnCount; ++c)
                {
                    if (m_visited[static_cast<std::size_t>(c)] != 0)
                        m_columnPotential[static_cast<std::size_t>(c)] += step;
                }
                for (std::int32_t r = 1; r <= m_rowCount; ++r)
                {
                    if (m_rowVisited[static_cast<std::size_t>(r)] != 0)
                        m_rowPotential[static_cast<std::size_t>(r)] -= step;
                }
                std::int32_t c = freeSinkCol;
                m_columnRow[static_cast<std::size_t>(c)] = FREE_COLUMN;
                while (c != freeCol)
                {
                    const std::int32_t r = m_colPredRow[static_cast<std::size_t>(c)];
                    const std::int32_t prevC = m_rowPredCol[static_cast<std::size_t>(r)];
                    m_columnRow[static_cast<std::size_t>(prevC)] = r;
                    m_rowCol[static_cast<std::size_t>(r)] = prevC;
                    c = prevC;
                }
                return;
            }
            const MilliFunds step = rowStep;
            for (std::int32_t c = 1; c <= m_columnCount; ++c)
            {
                if (m_visited[static_cast<std::size_t>(c)] != 0)
                    m_columnPotential[static_cast<std::size_t>(c)] += step;
            }
            for (std::int32_t r = 1; r <= m_rowCount; ++r)
            {
                const auto rSlot = static_cast<std::size_t>(r);
                if (m_rowVisited[rSlot] != 0)
                    m_rowPotential[rSlot] -= step;
                else if (m_rowReduced[rSlot] != ASSIGNMENT_INFINITY)
                    m_rowReduced[rSlot] -= step;
            }
            freeSinkSlack -= step;
            const std::int32_t nextCol = m_rowCol[static_cast<std::size_t>(bestRow)];
            if (nextCol == FREE_COLUMN)
            {
                std::int32_t r = bestRow;
                std::int32_t c = m_rowPredCol[static_cast<std::size_t>(r)];
                for (;;)
                {
                    const std::int32_t prevR = m_colPredRow[static_cast<std::size_t>(c)];
                    m_columnRow[static_cast<std::size_t>(c)] = r;
                    m_rowCol[static_cast<std::size_t>(r)] = c;
                    if (c == freeCol)
                        return;
                    r = prevR;
                    c = m_rowPredCol[static_cast<std::size_t>(r)];
                }
            }
            m_rowVisited[static_cast<std::size_t>(bestRow)] = 1;
            m_visited[static_cast<std::size_t>(nextCol)] = 1;
            m_colPredRow[static_cast<std::size_t>(nextCol)] = bestRow;
            const MilliFunds nextSlack = -m_columnPotential[static_cast<std::size_t>(nextCol)];
            if (nextSlack < freeSinkSlack)
            {
                freeSinkSlack = nextSlack;
                freeSinkCol = nextCol;
            }
            curCol = nextCol;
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
