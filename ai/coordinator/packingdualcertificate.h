#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <numeric>
#include <span>
#include <utility>
#include <vector>

#include "ai/coordinator/continuationinterval.h"
#include "ai/coordinator/propertystocksequential.h"

namespace Coordinator
{
    constexpr std::int32_t NO_PACKING_DUAL_OPTION = -1;

    class PackingDualWorkBudget
    {
    public:
        explicit PackingDualWorkBudget(std::int64_t limit)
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

        bool exhausted() const
        {
            return m_exhausted;
        }

    private:
        std::int64_t m_limit{0};
        std::int64_t m_used{0};
        bool m_exhausted{false};
    };

    class PackingDualNodeMask
    {
    public:
        explicit PackingDualNodeMask(std::int32_t nodeCount = 0)
            : m_nodeCount(nodeCount),
              m_words(
                  nodeCount >= 0
                      ? (static_cast<std::size_t>(nodeCount) + 63U) / 64U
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

        bool disjoint(const PackingDualNodeMask & other) const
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

        friend bool operator==(const PackingDualNodeMask &,
                               const PackingDualNodeMask &) = default;

    private:
        std::int32_t m_nodeCount{0};
        std::vector<std::uint64_t> m_words;
    };

    struct PackingDualFieldIdentity
    {
        std::int32_t horizonTurns{0};
        std::int32_t width{0};
        std::int32_t height{0};
        std::int32_t capturePointsToCapture{0};
        MilliFunds ownedBaseline{0};
        std::vector<PropertyStockRow> ourRows;
        std::vector<PropertyStockColumn> ourColumns;
        std::vector<MilliFunds> ourWeights;
        std::vector<PropertyStockRow> enemyRows;
        std::vector<PropertyStockColumn> enemyColumns;
        std::vector<MilliFunds> enemyWeights;
        std::vector<TilePoint> columnTiles;
        std::vector<std::int32_t> columnCapturers;
        std::vector<std::int32_t> columnCapturePoints;
        std::vector<std::int32_t> enemyArrivals;
        std::vector<MobilityCostGrid> mobilityGrids;

        friend bool operator==(const PackingDualFieldIdentity &,
                               const PackingDualFieldIdentity &) = default;
    };

    struct PackingDualProblemIdentity
    {
        std::uint64_t session{0};
        PackingDualFieldIdentity immutableField;
        ContinuationKey key;
        std::vector<std::int32_t> capturedColumns;
        std::vector<std::vector<std::int64_t>> rowDomains;
        std::vector<PropertyStockColumn> nodeColumns;
        PackingDualNodeMask usedNodes;
        MilliFunds economic{0};
        MilliFunds owned{0};
        MilliFunds incumbentFloor{0};
        MilliFunds fixedValue{0};

        friend bool operator==(const PackingDualProblemIdentity &,
                               const PackingDualProblemIdentity &) = default;
    };

    struct PackingDualRowSource
    {
        std::int32_t row{NO_STOCK_ROW};
        std::span<const std::int64_t> domain;
        std::span<const SequentialDetail::RowOption> options;
    };

    struct PackingDualOption
    {
        std::int32_t index{NO_PACKING_DUAL_OPTION};
        MilliFunds value{0};
        std::vector<std::int32_t> nodes;
        PackingDualNodeMask nodeMask;

        friend bool operator==(const PackingDualOption &,
                               const PackingDualOption &) = default;
    };

    struct PackingDualRow
    {
        std::int32_t row{NO_STOCK_ROW};
        std::vector<std::int64_t> domain;
        std::vector<PackingDualOption> options;

        friend bool operator==(const PackingDualRow &,
                               const PackingDualRow &) = default;
    };

    struct PackingDualCatalog
    {
        PackingDualProblemIdentity identity;
        std::int64_t constructionWork{0};
        std::int64_t optionRecords{0};
        std::int64_t nodeIncidences{0};
        std::vector<PackingDualRow> rows;
        bool complete{false};

        const PackingDualRow* find(std::int32_t row) const
        {
            const auto found = std::lower_bound(
                rows.begin(),
                rows.end(),
                row,
                [](const PackingDualRow & entry,
                   std::int32_t key)
            {
                return entry.row < key;
            });
            return found != rows.end() && found->row == row
                ? &*found
                : nullptr;
        }
    };

    PackingDualCatalog buildPackingDualCatalog(
        std::span<const PackingDualRowSource> source,
        PackingDualProblemIdentity identity,
        std::int64_t operationLimit);

    std::int64_t packingDualVerifierWork(
        const PackingDualCatalog & catalog);

    struct PackingDualCertificate
    {
        PackingDualProblemIdentity identity;
        std::vector<std::int32_t> rows;
        std::vector<MilliFunds> nodePrices;
        std::vector<MilliFunds> rowReducedMaxima;
        MilliFunds dualObjective{0};

        friend bool operator==(const PackingDualCertificate &,
                               const PackingDualCertificate &) = default;
    };

    struct PackingDualVerification
    {
        PackingDualCertificate certificate;
        MilliFunds totalPriceSum{0};
        std::int64_t nodePricesChecked{0};
        std::int64_t optionRecordsScanned{0};
        std::int64_t optionIncidencesScanned{0};
        std::int64_t workUsed{0};
        bool catalogIdentityMatches{false};
        bool pricesNonnegative{false};
        bool exactRowMaxima{false};
        bool objectiveMatches{false};
        bool checkedArithmetic{true};
        bool completed{false};
        bool valid{false};
    };

    PackingDualVerification verifyPackingDualCertificate(
        const PackingDualCatalog & catalog,
        std::span<const PackingDualRowSource> source,
        const PackingDualProblemIdentity & expectedIdentity,
        std::span<const MilliFunds> nodePrices,
        std::int64_t operationLimit,
        const PackingDualCertificate* pClaimed = nullptr);

    struct PackingDualOptimizerResult
    {
        std::vector<MilliFunds> nodePrices;
        MilliFunds priceStep{0};
        std::int32_t iterations{0};
        std::int64_t priceUpdates{0};
        std::int64_t optionRecordsScanned{0};
        std::int64_t optionIncidencesScanned{0};
        std::int64_t coordinateWork{0};
        std::int64_t averagingWork{0};
        std::int64_t workUsed{0};
        bool checkedArithmetic{true};
        bool completed{false};
    };

    PackingDualOptimizerResult optimizePackingDualPrices(
        const PackingDualCatalog & catalog,
        const PackingDualProblemIdentity & expectedIdentity,
        std::int64_t operationLimit);
}
