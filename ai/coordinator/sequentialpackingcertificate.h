#pragma once

#ifndef COW_COORDINATED_REFINEMENT_TESTING
#error "Sequential packing certificates are diagnostic-only."
#endif

#include <algorithm>
#include <cstdint>
#include <limits>
#include <numeric>
#include <span>
#include <utility>
#include <vector>

#include "ai/coordinator/propertystocksequential.h"

namespace Coordinator
{
    constexpr std::int32_t NO_SEQUENTIAL_OPTION = -1;

    class SequentialOperationBudget
    {
    public:
        explicit SequentialOperationBudget(std::int64_t limit)
            : m_limit(std::max<std::int64_t>(limit, 0))
        {
        }

        bool spend(std::int64_t amount = 1)
        {
            if (amount < 0 || amount > m_limit - m_used)
            {
                m_exhausted = true;
                return false;
            }
            m_used += amount;
            return true;
        }

        std::int64_t used() const
        {
            return m_used;
        }

        std::int64_t remaining() const
        {
            return m_limit - m_used;
        }

        bool exhausted() const
        {
            return m_exhausted;
        }

    private:
        std::int64_t m_limit{0};
        std::int64_t m_used{0};
        bool m_exhausted{false};
    };

    class SequentialNodeMask
    {
    public:
        explicit SequentialNodeMask(std::int32_t nodeCount = 0)
            : m_nodeCount(nodeCount),
              m_words(nodeCount >= 0
                          ? (static_cast<std::size_t>(nodeCount) + 63U) /
                                64U
                          : 0U,
                      0)
        {
        }

        bool valid() const
        {
            return m_nodeCount >= 0;
        }

        std::int32_t nodeCount() const
        {
            return m_nodeCount;
        }

        bool set(std::int32_t node)
        {
            if (node < 0 || node >= m_nodeCount)
            {
                return false;
            }
            m_words[static_cast<std::size_t>(node) / 64U] |=
                std::uint64_t{1}
                << (static_cast<std::uint32_t>(node) % 64U);
            return true;
        }

        bool contains(std::int32_t node) const
        {
            return node >= 0 && node < m_nodeCount &&
                (m_words[static_cast<std::size_t>(node) / 64U] &
                 (std::uint64_t{1}
                  << (static_cast<std::uint32_t>(node) % 64U))) != 0;
        }

        bool disjoint(const SequentialNodeMask & other) const
        {
            if (m_nodeCount != other.m_nodeCount)
            {
                return false;
            }
            for (std::size_t word = 0; word < m_words.size(); ++word)
            {
                if ((m_words[word] & other.m_words[word]) != 0)
                {
                    return false;
                }
            }
            return true;
        }

        bool merge(const SequentialNodeMask & other)
        {
            if (!disjoint(other))
            {
                return false;
            }
            for (std::size_t word = 0; word < m_words.size(); ++word)
            {
                m_words[word] |= other.m_words[word];
            }
            return true;
        }

        std::vector<std::int32_t> nodes() const
        {
            std::vector<std::int32_t> result;
            for (std::int32_t node = 0; node < m_nodeCount; ++node)
            {
                if (contains(node))
                {
                    result.push_back(node);
                }
            }
            return result;
        }

        friend bool operator==(const SequentialNodeMask &,
                               const SequentialNodeMask &) = default;

    private:
        std::int32_t m_nodeCount{0};
        std::vector<std::uint64_t> m_words;
    };

    struct SequentialIndexedOption
    {
        std::int32_t index{NO_SEQUENTIAL_OPTION};
        const SequentialDetail::RowOption* pOption{nullptr};
        SequentialNodeMask nodes;
    };

    struct SequentialIndexedRow
    {
        std::int32_t row{NO_STOCK_ROW};
        std::vector<SequentialIndexedOption> options;
    };

    struct SequentialPackingCatalog
    {
        std::int32_t nodeCount{0};
        std::int64_t constructionWork{0};
        std::int64_t optionRecords{0};
        std::int64_t nodeIncidences{0};
        std::vector<SequentialIndexedRow> rows;
        bool complete{false};

        const SequentialIndexedRow* find(std::int32_t row) const
        {
            const auto found = std::lower_bound(
                rows.begin(),
                rows.end(),
                row,
                [](const SequentialIndexedRow & entry,
                   std::int32_t key)
                {
                    return entry.row < key;
                });
            return found != rows.end() && found->row == row
                ? &*found
                : nullptr;
        }
    };

    SequentialPackingCatalog buildSequentialPackingCatalog(
        std::span<const SequentialRowCatalogAudit> source,
        std::int32_t nodeCount,
        std::int64_t operationLimit);

    struct SequentialPrimalRepairResult
    {
        std::vector<std::int32_t> optionIndices;
        std::vector<SequentialRowWitness> witness;
        MilliFunds lowerBefore{0};
        MilliFunds lowerAfter{0};
        std::int32_t repairPasses{0};
        std::int64_t oneRowTrials{0};
        std::int64_t twoRowTrials{0};
        std::int64_t compatibilityChecks{0};
        std::int64_t witnessImprovements{0};
        std::int64_t deterministicOperationCost{0};
        bool completed{false};
        bool replayValid{false};
        bool valid{false};
    };

    SequentialPrimalRepairResult repairSequentialPackingWitness(
        const SequentialInstance & instance,
        const SequentialPackingCatalog & catalog,
        std::span<const SequentialRowWitness> initialWitness,
        MilliFunds lower,
        std::int32_t passLimit,
        std::int64_t operationLimit);

    struct SequentialPairLoss
    {
        std::int32_t firstRow{NO_STOCK_ROW};
        std::int32_t secondRow{NO_STOCK_ROW};
        std::int32_t firstOptionIndex{NO_SEQUENTIAL_OPTION};
        std::int32_t secondOptionIndex{NO_SEQUENTIAL_OPTION};
        MilliFunds firstSingle{0};
        MilliFunds secondSingle{0};
        MilliFunds pairOptimum{0};
        MilliFunds loss{0};
    };

    struct SequentialPairPartitionResult
    {
        MilliFunds currentUpper{0};
        MilliFunds rowSumUpper{0};
        MilliFunds pairPartitionUpper{0};
        MilliFunds certifiedUpper{0};
        MilliFunds matchingLoss{0};
        SequentialNodeMask usedNodes;
        std::vector<std::int32_t> singleRows;
        std::vector<std::int32_t> singleOptionIndices;
        std::vector<SequentialPairLoss> losses;
        std::vector<std::pair<std::int32_t, std::int32_t>>
            matching;
        std::int64_t singleCompatibilityChecks{0};
        std::int64_t pairCompatibilityChecks{0};
        std::int64_t matchingTransitions{0};
        std::int64_t deterministicOperationCost{0};
        bool checkedArithmetic{true};
        bool completed{false};
        bool valid{false};
    };

    SequentialPairPartitionResult sequentialPairPartitionUpper(
        const SequentialPackingCatalog & catalog,
        std::span<const std::int32_t> remainingRows,
        const SequentialNodeMask & used,
        MilliFunds fixedValue,
        MilliFunds currentUpper,
        std::int64_t operationLimit);

    struct SequentialNodePriceVerification
    {
        MilliFunds totalPriceSum{0};
        MilliFunds dualObjective{0};
        std::vector<MilliFunds> computedRowReducedMaxima;
        std::vector<std::int32_t> rowOptionIndices;
        std::int64_t nodePricesChecked{0};
        std::int64_t optionRecordsScanned{0};
        std::int64_t optionIncidencesScanned{0};
        std::int64_t deterministicOperationCost{0};
        bool pricesNonnegative{false};
        bool checkedArithmetic{true};
        bool completed{false};
        bool valid{false};
    };

    SequentialNodePriceVerification verifySequentialNodePriceDual(
        const SequentialPackingCatalog & catalog,
        std::span<const std::int32_t> remainingRows,
        const SequentialNodeMask & used,
        MilliFunds fixedValue,
        std::span<const MilliFunds> nodePrices,
        std::int64_t operationLimit,
        std::span<const MilliFunds> claimedRowReducedMaxima = {},
        const MilliFunds* pClaimedDualObjective = nullptr);

    struct SequentialNodePriceDualResult
    {
        MilliFunds currentUpper{0};
        MilliFunds initialDualUpper{0};
        MilliFunds finalDualUpper{0};
        MilliFunds certifiedUpper{0};
        MilliFunds priceStep{0};
        MilliFunds totalPriceSum{0};
        SequentialNodeMask usedNodes;
        std::vector<std::int32_t> rows;
        std::vector<std::int32_t> rowOptionIndices;
        std::vector<MilliFunds> nodePrices;
        std::vector<MilliFunds> rowReducedMaxima;
        std::int32_t dualIterations{0};
        std::int64_t priceUpdates{0};
        std::int64_t optimizerOptionRecordsScanned{0};
        std::int64_t optimizerOptionIncidencesScanned{0};
        std::int64_t priceCoordinateWork{0};
        std::int64_t averagingWork{0};
        std::int64_t verificationOptionRecordsScanned{0};
        std::int64_t verificationOptionIncidencesScanned{0};
        std::int64_t optimizerWork{0};
        std::int64_t verificationWork{0};
        std::int64_t deterministicOperationCost{0};
        bool checkedArithmetic{true};
        bool optimizerCompleted{false};
        bool verificationCompleted{false};
        bool dualCertificateValid{false};
        bool completed{false};
        bool valid{false};
    };

    SequentialNodePriceDualResult sequentialNodePriceDualUpper(
        const SequentialPackingCatalog & catalog,
        std::span<const std::int32_t> remainingRows,
        const SequentialNodeMask & used,
        MilliFunds fixedValue,
        MilliFunds currentUpper,
        std::int64_t operationLimit);
}
