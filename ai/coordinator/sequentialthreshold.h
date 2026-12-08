#pragma once

#ifndef COW_COORDINATED_REFINEMENT_TESTING
#error "Sequential threshold search is diagnostic-only."
#endif

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <queue>
#include <span>
#include <utility>
#include <vector>

#include "ai/coordinator/sequentialpackingcertificate.h"
#include "ai/coordinator/propertystocksequential.h"

namespace Coordinator
{
    enum class SequentialThresholdStatus : std::int8_t
    {
        ProvenBelowThreshold,
        CounterexampleWitness,
        UnresolvedAtBudget,
        Invalid,
    };

    enum class SequentialThresholdStop : std::int8_t
    {
        Proven,
        Counterexample,
        WorkBudget,
        RowOptionResidualBoundMissing,
        InvalidInput,
        InvalidCacheAccounting,
        InvalidWitness,
    };

    enum class SequentialCacheAccounting : std::int8_t
    {
        RechargeEveryLookup,
        OncePerIdentity,
    };

    struct SequentialThresholdOptions
    {
        bool pairPartitionUpper{false};
        bool nodePriceDual{false};
        bool captureResidualNodes{false};
    };

    struct SequentialOptimisticOptionAudit
    {
        std::int32_t row{NO_STOCK_ROW};
        std::int32_t optionIndex{NO_SEQUENTIAL_OPTION};
        MilliFunds value{0};
        std::vector<std::int32_t> nodes;
    };

    struct SequentialThresholdOpenNodeAudit
    {
        std::size_t depth{0};
        MilliFunds fixedValue{0};
        MilliFunds upper{0};
        MilliFunds rowSumUpper{0};
        std::vector<std::int32_t> usedNodes;
        std::vector<std::int32_t> remainingRows;
        std::vector<std::int32_t> branches;
        std::vector<SequentialOptimisticOptionAudit>
            optimisticOptions;
        std::vector<std::int32_t> overlappingNodes;
        std::int32_t overlapCount{0};
        bool optimisticOptionsCompatible{false};
    };

    struct SequentialThresholdResult
    {
        SequentialThresholdStatus status{
            SequentialThresholdStatus::Invalid
        };
        SequentialThresholdStop stop{
            SequentialThresholdStop::InvalidInput
        };
        MilliFunds threshold{0};
        MilliFunds feasibleLower{0};
        MilliFunds residualUpper{0};
        MilliFunds originalRelaxedUpper{0};
        std::int64_t statesUsed{0};
        std::int64_t workUsed{0};
        std::int64_t rowConstructionStates{0};
        std::int64_t cacheQuotedStates{0};
        std::int64_t cacheChargedStates{0};
        std::int64_t packingStates{0};
        std::int64_t packingLeaves{0};
        std::int64_t packingPrunes{0};
        std::int64_t openNodesAtStop{0};
        std::int64_t packingCatalogWork{0};
        std::int64_t packingCatalogOptionRecords{0};
        std::int64_t packingCatalogNodeIncidences{0};
        std::int64_t pairBoundWork{0};
        std::int64_t pairBoundCalls{0};
        std::int64_t pairBoundCompleted{0};
        std::int64_t pairBoundTightenings{0};
        std::int64_t pairBoundPrunes{0};
        std::int64_t dualWork{0};
        std::int64_t dualCalls{0};
        std::int64_t dualCompleted{0};
        std::int64_t dualTightenings{0};
        std::uint64_t expansionOrderHash{1469598103934665603ULL};
        MilliFunds rootPairUpper{0};
        MilliFunds rootDualUpper{0};
        bool rowOptionDomainsComplete{false};
        bool searchCompleted{false};
        bool thresholdProven{false};
        bool witnessReplays{false};
        bool packingCatalogComplete{false};
        std::vector<SequentialRowPhaseAudit> rowPhases;
        std::vector<PropertyStockColumn> nodeColumns;
        std::vector<SequentialRowCatalogAudit> rowCatalogs;
        std::vector<SequentialRowWitness> witness;
        SequentialPairPartitionResult rootPairCertificate;
        SequentialNodePriceDualResult rootDualCertificate;
        std::vector<SequentialThresholdOpenNodeAudit>
            residualNodes;
    };

    SequentialThresholdResult proveSequentialBelow(
        const SequentialInstance & instance,
        MilliFunds floorValue,
        MilliFunds threshold,
        std::int64_t workLimit,
        SequentialDetail::SequentialRowOptionSource* pRowSource =
            nullptr,
        SequentialCacheAccounting cacheAccounting =
            SequentialCacheAccounting::RechargeEveryLookup,
        SequentialThresholdOptions options = {});
}
