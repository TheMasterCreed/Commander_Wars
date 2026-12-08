#include "ai/coordinator/propertystockbuilder.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <set>

#include "ai/coordinator/masterassignmentfuture.h"
#include "ai/coordinator/masterplanpricing.h"
#include "ai/coordinator/relativestockcomparison.h"
#include "ai/coordinator/replystockcontext.h"

namespace
{
    using namespace Coordinator;

    constexpr RefinementWork REPLY_STOCK_WORK = RefinementWork::MasterDualOptimization;
    constexpr RefinementWork REPLY_FLOOR_WORK = RefinementWork::MasterWitness;
    // Stock keys carry no immediate value, exactly as in the diagnostic dual model.
    constexpr MilliFunds KEY_IMMEDIATE_VALUE = 0;
    // The tuner's price step charges one unit per demand entry and one per price.
    constexpr std::size_t PRICE_STEP_TERMS_PER_NODE = 2;
    // One pick search and then up to the polish passes, each sized as rows times nodes times turns.
    constexpr std::size_t WITNESS_SEARCH_PASSES = 1 + MASTER_PLAN_POLISH_PASSES;
    // The tuner refuses a zero witness budget, which a model without rows or classes would otherwise get.
    constexpr std::int64_t MIN_TUNE_BUILD_WORK = 1;
    // Each consideration makes an enforced build and, until a floor exists, a relaxed one.
    constexpr std::size_t WITNESS_BUILDS_PER_CONSIDERATION = 2;
    constexpr std::size_t STOCK_BITMASK_BITS = 64;

    ReplyStockStatus replyStatusOf(MasterFutureStatus status)
    {
        switch (status)
        {
            case MasterFutureStatus::Valid:
                return ReplyStockStatus::Valid;
            case MasterFutureStatus::ArithmeticFailure:
                return ReplyStockStatus::ArithmeticFailure;
            case MasterFutureStatus::BudgetExhausted:
                return ReplyStockStatus::LimitReached;
            case MasterFutureStatus::Unavailable:
            case MasterFutureStatus::Invalid:
                break;
        }
        return ReplyStockStatus::Invalid;
    }

    ReplyStockStatus replyStatusOf(MasterPlanPricingStatus status)
    {
        switch (status)
        {
            case MasterPlanPricingStatus::Valid:
                return ReplyStockStatus::Valid;
            case MasterPlanPricingStatus::ArithmeticFailure:
                return ReplyStockStatus::ArithmeticFailure;
            case MasterPlanPricingStatus::LimitReached:
                return ReplyStockStatus::LimitReached;
            case MasterPlanPricingStatus::Unavailable:
            case MasterPlanPricingStatus::Invalid:
            case MasterPlanPricingStatus::Inconsistent:
                break;
        }
        return ReplyStockStatus::Invalid;
    }

    bool dualFailure(MasterPlanPricingStatus status)
    {
        return status == MasterPlanPricingStatus::ArithmeticFailure || status == MasterPlanPricingStatus::Invalid ||
            status == MasterPlanPricingStatus::Inconsistent;
    }

    std::int32_t capturedNodeOf(std::span<const PropertyStockColumn> columns, std::int32_t capturedColumn)
    {
        return capturedColumn == NO_STOCK_COLUMN ? NO_SEQUENTIAL_NODE : futureNodeOfColumn(columns, capturedColumn);
    }

    // The ceiling refunds each captured node price once, so a second capturer of it would be unsound.
    bool claimCapturedNode(std::vector<bool> & capturedNodes, std::int32_t node)
    {
        const auto slot = static_cast<std::size_t>(node);
        if (capturedNodes[slot])
        {
            return false;
        }
        capturedNodes[slot] = true;
        return true;
    }

    // A relaxed chain stops at its first blocked node; a reference sequence skips it and keeps its tail.
    enum class BlockedNode : std::int8_t
    {
        Stop,
        Skip,
    };

    struct ForcedAction
    {
        const SequentialRow* pRow{nullptr};
        std::int32_t capturedNode{NO_SEQUENTIAL_NODE};
    };

    // Removing a captured node is idempotent, so a lookup may hand over a row that already lost it.
    template <typename Lookup>
    std::optional<MasterPlanPricingModel> forcedPricingModel(
        std::int32_t horizon, std::span<const PropertyStockColumn> columns,
        std::span<const SequentialClassTable> classes, std::span<const SequentialRow> dayRows,
        const ContinuationKey & key, Lookup && lookup, const std::vector<bool>* pExpectedCaptured)
    {
        MasterPlanPricingModel model;
        model.catalog.horizon = horizon;
        model.catalog.columns.assign(columns.begin(), columns.end());
        model.catalog.classes.assign(classes.begin(), classes.end());
        model.catalog.dayRows.assign(dayRows.begin(), dayRows.end());
        model.catalog.complete = true;
        model.rowActors.assign(dayRows.size(), MASTER_PLAN_NO_ACTOR);
        std::vector<bool> capturedNodes(columns.size(), false);
        for (const CanonicalPlanActionKey & action : key)
        {
            const ForcedAction forced = lookup(action);
            if (forced.pRow == nullptr)
            {
                return std::nullopt;
            }
            MasterPlanPricingCandidate candidate;
            candidate.key = action;
            candidate.row = *forced.pRow;
            candidate.capturedNode = forced.capturedNode;
            if (candidate.capturedNode != NO_SEQUENTIAL_NODE)
            {
                if (!claimCapturedNode(capturedNodes, candidate.capturedNode))
                {
                    return std::nullopt;
                }
                removeCapturedNode(candidate.row, candidate.capturedNode);
            }
            model.rowActors[static_cast<std::size_t>(action.row())] = static_cast<std::int32_t>(model.actors.size());
            model.actors.push_back(MasterPlanPricingActor{action.row(), {std::move(candidate)}});
        }
        if ((pExpectedCaptured != nullptr && capturedNodes != *pExpectedCaptured) || !indexMasterPlanActions(model))
        {
            return std::nullopt;
        }
        return model;
    }

    std::optional<MasterPlanPricingModel> dualModel(const MasterFutureCatalog & catalog,
                                                    const CheapPricingModel & cheap, const ContinuationKey & key,
                                                    const std::vector<bool> & expectedCaptured)
    {
        return forcedPricingModel(catalog.horizon, catalog.columns, catalog.classes, catalog.dayRows, key,
            [&](const CanonicalPlanActionKey & action)
        {
            const MasterFutureAction* pFuture = findMasterFutureAction(catalog, action);
            const CheapActionTerms* pTerms = cheap.actionTerms(action);
            return pFuture == nullptr || pTerms == nullptr ? ForcedAction{} :
                ForcedAction{&pFuture->row, capturedNodeOf(catalog.columns, pTerms->capturedColumn)};
        }, &expectedCaptured);
    }

    bool compactWitness(std::span<const SequentialRowWitness> source, std::vector<SequentialRowWitness> & rows,
                        MilliFunds & value)
    {
        bool summed = true;
        for (const SequentialRowWitness & row : source)
        {
            if (row.steps.empty())
            {
                continue;
            }
            summed = summed && checkedAdd(value, row.value);
            rows.push_back(row);
        }
        return summed;
    }

    std::size_t witnessSteps(std::span<const SequentialRowWitness> rows)
    {
        std::size_t steps = 0;
        for (const SequentialRowWitness & row : rows)
        {
            steps += row.steps.size();
        }
        return steps;
    }

    std::vector<const CanonicalPlanActionKey*> rowVariants(const ContinuationKey & key, std::size_t rowCount)
    {
        std::vector<const CanonicalPlanActionKey*> variants(rowCount, nullptr);
        for (const CanonicalPlanActionKey & action : key)
        {
            variants[static_cast<std::size_t>(action.row())] = &action;
        }
        return variants;
    }

    bool sameVariant(const CanonicalPlanActionKey* pLeft, const CanonicalPlanActionKey* pRight)
    {
        return pLeft == nullptr ? pRight == nullptr : pRight != nullptr && *pLeft == *pRight;
    }

    std::optional<std::int64_t> rowSearchWork(std::size_t rows, std::size_t nodes, std::int32_t horizon)
    {
        const auto cells = masterWorkProduct(nodes, static_cast<std::size_t>(std::max(horizon, 1)));
        return cells ? masterWorkProduct(rows, static_cast<std::size_t>(*cells)) : std::nullopt;
    }

    std::optional<std::int64_t> addWork(std::int64_t left, std::optional<std::int64_t> right)
    {
        if (!right || !checkedAdd(left, *right))
        {
            return std::nullopt;
        }
        return left;
    }

    bool tightenWithDual(const MasterFutureCatalog & catalog, const CheapPricingModel & cheap,
                         const ContinuationKey & key, const SequentialInstance & instance,
                         const DiagnosticRefinementLimits & limits, DiagnosticStockQuote & quote)
    {
        quote.dualStatus = MasterPlanPricingStatus::Invalid;
        const auto model = dualModel(catalog, cheap, key, instance.capturedNodes);
        std::int64_t ledgerTotal = limits.dualWork;
        RefinementLedger ledger;
        // The final evaluation draws on what tuning leaves, so it gets a reserve as large as the tuning budget.
        if (!model || !checkedAdd(ledgerTotal, limits.dualWork) || !ledger.open(ledgerTotal))
        {
            return false;
        }
        const MasterPlanPricingResult tuned = tuneMasterPlanPrices(
            *model, MasterPlanPricingLimits{limits.dualRounds, limits.dualWork, limits.dualWitnessWork}, ledger);
        quote.dualRounds = tuned.rounds;
        quote.dualStatus = tuned.status;
        if (dualFailure(tuned.status))
        {
            return false;
        }
        StockInterval interval = quote.ours;
        if (!tuned.prices.empty())
        {
            const MasterPlanCeiling checked = priceMasterPlan(*model, tuned.prices, ledger);
            quote.dualStatus = checked.status;
            if (dualFailure(checked.status))
            {
                return false;
            }
            if (checked.status == MasterPlanPricingStatus::Valid)
            {
                quote.dualCeiling = checked.ceiling;
                interval.upper = std::min(interval.upper, checked.ceiling);
            }
        }
        if (tuned.witness.valid)
        {
            std::vector<SequentialRowWitness> rows;
            MilliFunds value = 0;
            const bool summed = compactWitness(tuned.witness.rows, rows, value);
            quote.dualWitnessValue = value;
            quote.dualWitnessReplays = summed && replaySequentialWitness(instance, rows, value);
            if (quote.dualWitnessReplays && value > interval.lower)
            {
                interval.lower = value;
            }
        }
        if (interval.upper < interval.lower)
        {
            return false;
        }
        quote.ours = interval;
        return true;
    }
}

namespace Coordinator
{
    std::int32_t PropertyStockField::tileSlot(std::int32_t width, std::int32_t height, std::int32_t x, std::int32_t y)
    {
        if (x < 0 || y < 0 || x >= width || y >= height)
        {
            return NO_STOCK_COLUMN;
        }
        return y * width + x;
    }

    std::int32_t PropertyStockField::columnSlotAt(const TilePoint & tile) const
    {
        const std::int32_t slot = tileSlot(m_width, m_height, tile.x, tile.y);
        if (slot == NO_STOCK_COLUMN)
        {
            return NO_STOCK_COLUMN;
        }
        return m_columnAtTile[static_cast<std::size_t>(slot)];
    }

    std::vector<MilliFunds> PropertyStockField::rowWeights(const PropertyStockInstance & instance,
                                                           std::span<const std::int32_t> arrivals,
                                                           const PropertyStockRow & row) const
    {
        std::vector<MilliFunds> weights(instance.columns.size(), 0);
        for (std::size_t slot = 0; slot < instance.columns.size(); ++slot)
        {
            const ArrivalFacts arrival{
                .arrivalActivations = arrivals[slot],
                .carriedPoints = carriedFor(row, static_cast<std::int32_t>(slot)),
                .ratePerTurn = row.captureRate,
            };
            weights[slot] = columnWeight(instance.columns[slot], arrival, m_capturePointsToCapture, m_horizonTurns);
        }
        return weights;
    }

    std::int32_t PropertyStockField::carriedFor(const PropertyStockRow & row, std::int32_t slot) const
    {
        const std::size_t index = static_cast<std::size_t>(slot);
        if (m_columnCapturer[index] != row.knowledgeIndex || m_columnTiles[index] != row.tile)
        {
            return 0;
        }
        return m_columnCapturePoints[index];
    }

    const PropertyStockField::ArrivalVectors & PropertyStockField::arrivalsFrom(std::int32_t gridIdentity,
                                                                                std::int32_t movementPoints,
                                                                                const TilePoint & tile)
    {
        const ArrivalKey key{gridIdentity, movementPoints, tile.x, tile.y};
        const auto known = m_arrivals.find(key);
        if (known != m_arrivals.end())
        {
            return known->second;
        }
        const MobilityCostGrid & grid = m_grids[static_cast<std::size_t>(gridIdentity)];
        m_reach.build(grid, tile, movementPoints, m_horizonTurns, m_columnTiles);
        return m_arrivals.emplace(key, readArrivals(m_horizonTurns)).first->second;
    }

    // Labels inside the limit never improve through tiles beyond it, so one wide flood serves both caches.
    const PropertyStockField::ArrivalVectors & PropertyStockField::rawArrivalsFrom(std::int32_t gridIdentity,
                                                                                   std::int32_t movementPoints,
                                                                                   const TilePoint & tile)
    {
        const ArrivalKey key{gridIdentity, movementPoints, tile.x, tile.y};
        const auto known = m_rawArrivals.find(key);
        if (known != m_rawArrivals.end())
        {
            return known->second;
        }
        const MobilityCostGrid & grid = m_grids[static_cast<std::size_t>(gridIdentity)];
        m_reach.build(grid, tile, movementPoints, UNBOUNDED_ACTIVATIONS, m_columnTiles);
        if (!m_arrivals.contains(key))
        {
            m_arrivals.emplace(key, readArrivals(m_horizonTurns));
        }
        return m_rawArrivals.emplace(key, readArrivals(UNBOUNDED_ACTIVATIONS)).first->second;
    }

    PropertyStockField::ArrivalVectors PropertyStockField::readArrivalsFrom(
        const ActivationField & reach,
        std::span<const TilePoint> columnTiles,
        std::int32_t readLimit)
    {
        ArrivalVectors arrivals;
        arrivals.activations.reserve(columnTiles.size());
        arrivals.spent.reserve(columnTiles.size());
        for (const TilePoint & column : columnTiles)
        {
            arrivals.activations.push_back(reach.activations(column.x, column.y, readLimit));
            arrivals.spent.push_back(reach.spent(column.x, column.y, readLimit));
        }
        return arrivals;
    }

    PropertyStockField::ArrivalVectors PropertyStockField::readArrivals(std::int32_t readLimit) const
    {
        return readArrivalsFrom(m_reach, m_columnTiles, readLimit);
    }

    void PropertyStockField::prepareLaterList(const PropertyStockRow & row, const PropertyStockActor & mover,
                                              std::span<const std::int32_t> nodeSlots, SequentialLaterList & later)
    {
        const ArrivalVectors & raw = rawArrivalsFrom(row.gridIdentity, mover.movementPoints, mover.tile);
        later = {};
        later.check = SequentialLaterCheck::Passed;
        const auto fail = [&later](SequentialLaterCheck cause)
        {
            if (later.check == SequentialLaterCheck::Passed)
            {
                later.check = cause;
            }
        };
        for (std::size_t node = 0; node < nodeSlots.size(); ++node)
        {
            const auto slot = static_cast<std::size_t>(nodeSlots[node]);
            if (raw.activations[slot] == UNREACHABLE)
            {
                continue;
            }
            const MilliFunds stream = columnStreamValue(m_ours.columns[slot], m_horizonTurns - 1, m_horizonTurns);
            if (stream <= 0)
            {
                if (stream < 0)
                {
                    fail(SequentialLaterCheck::NegativeStream);
                }
                continue;
            }
            const ArrivalFacts arrival = planRowArrival(mover, row.captureRate, m_columnTiles[slot],
                                                         raw.activations[slot]);
            const RawOwnership owned = rawOwnedTurns(arrival.arrivalActivations, arrival.carriedPoints,
                                                     arrival.ratePerTurn, m_capturePointsToCapture);
            const auto nodeIndex = static_cast<std::int32_t>(node);
            if (owned.status == RawOwnershipStatus::Overflow)
            {
                fail(SequentialLaterCheck::Overflow);
            }
            else if (owned.status == RawOwnershipStatus::Owned && owned.turns < 1)
            {
                noteEarlyLaterNode(later, nodeIndex);
            }
            else if (owned.status == RawOwnershipStatus::Owned && owned.turns >= m_horizonTurns)
            {
                offerLaterEntry(later, SequentialLaterEntry{nodeIndex, owned.turns, stream});
            }
        }
        settleLaterState(later);
    }

    std::vector<MilliFunds> PropertyStockField::actingWeights(std::int32_t row, const PropertyStockActor & actor)
    {
        const PropertyStockRow & source = m_ours.rows[static_cast<std::size_t>(row)];
        if (actor.destroyed || (actor.stepsLost > 0 && actor.effectiveCaptureRate(source.captureRate) == 0))
        {
            return std::vector<MilliFunds>(m_ours.columns.size(), 0);
        }
        const ArrivalVectors & arrivals = arrivalsFrom(source.gridIdentity, actor.movementPoints, actor.tile);
        std::vector<MilliFunds> weights(m_ours.columns.size(), 0);
        for (std::size_t slot = 0; slot < m_ours.columns.size(); ++slot)
        {
            const ArrivalFacts arrival = planRowArrival(actor, source.captureRate, m_columnTiles[slot],
                                                         arrivals.activations[slot]);
            weights[slot] = columnWeight(m_ours.columns[slot], arrival, m_capturePointsToCapture, m_horizonTurns);
        }
        return weights;
    }

    PropertyStockActor PropertyStockField::actionMover(
        const PlanRowAction & action, std::int32_t & capturedColumn) const
    {
        const PropertyStockRow & row = m_ours.rows[static_cast<std::size_t>(action.row)];
        const std::int32_t slot = columnSlotAt(action.destination);
        const bool onColumn = slot != NO_STOCK_COLUMN;
        const auto mover = planRowMover(row, action, onColumn ? carriedFor(row, slot) : 0, onColumn);
        capturedColumn = onColumn && action.captures && mover.carriedCapturePoints >= m_capturePointsToCapture
            ? slot : NO_STOCK_COLUMN;
        return mover;
    }

    PropertyStockField::JointActionFacts PropertyStockField::jointActionFacts(
        std::span<const PlanRowAction> actions) const
    {
        JointActionFacts facts;
        for (const PlanRowAction & entry : actions)
        {
            std::int32_t capturedColumn = NO_STOCK_COLUMN;
            facts.movers.push_back(actionMover(entry, capturedColumn));
            facts.moverRows.push_back(entry.row);
            if (capturedColumn != NO_STOCK_COLUMN)
            {
                facts.capturedColumns.push_back(capturedColumn);
            }
        }
        std::sort(facts.capturedColumns.begin(), facts.capturedColumns.end());
        facts.capturedColumns.erase(
            std::unique(facts.capturedColumns.begin(), facts.capturedColumns.end()),
            facts.capturedColumns.end());
        return facts;
    }

    MilliFunds PropertyStockField::ourOpenOptimum(const JointActionFacts & facts, std::vector<std::int32_t>* pColumnOfRow)
    {
        std::vector<std::int32_t> openColumns;
        for (std::int32_t column = 0; column < m_ours.columnCount(); ++column)
        {
            if (std::find(facts.capturedColumns.begin(),
                          facts.capturedColumns.end(),
                          column) == facts.capturedColumns.end())
            {
                openColumns.push_back(column);
            }
        }
        std::vector<MilliFunds> weights;
        weights.reserve(static_cast<std::size_t>(m_ours.rowCount()) * openColumns.size());
        for (std::int32_t row = 0; row < m_ours.rowCount(); ++row)
        {
            const auto mover =
                std::find(facts.moverRows.begin(), facts.moverRows.end(), row);
            if (mover == facts.moverRows.end())
            {
                const std::span<const MilliFunds> source = m_ours.weightRow(row);
                for (const std::int32_t column : openColumns)
                {
                    weights.push_back(source[static_cast<std::size_t>(column)]);
                }
                continue;
            }
            const std::size_t moverSlot =
                static_cast<std::size_t>(mover - facts.moverRows.begin());
            const std::vector<MilliFunds> acting =
                actingWeights(row, facts.movers[moverSlot]);
            for (const std::int32_t column : openColumns)
            {
                weights.push_back(acting[static_cast<std::size_t>(column)]);
            }
        }
        const auto columnCount = static_cast<std::int32_t>(openColumns.size());
        if (pColumnOfRow == nullptr)
            return m_scratchSolver.solveValue(m_ours.rowCount(), columnCount, weights);
        m_scratchSolver.solve(m_ours.rowCount(), columnCount, weights);
        *pColumnOfRow = m_scratchSolver.positiveMatching(openColumns);
        return m_scratchSolver.optimum();
    }

    namespace
    {
        void buildSideKnowledgeIndex(const std::vector<PropertyStockRow> & rows,
                                     std::vector<std::int32_t> & indexByKnowledge,
                                     std::size_t & indexedCount)
        {
            std::int32_t maxKi = -1;
            for (const PropertyStockRow & r : rows)
            {
                if (r.knowledgeIndex > maxKi)
                {
                    maxKi = r.knowledgeIndex;
                }
            }
            indexByKnowledge.assign(static_cast<std::size_t>(maxKi + 1), NO_STOCK_ROW);
            for (std::size_t row = 0; row < rows.size(); ++row)
            {
                const std::int32_t ki = rows[row].knowledgeIndex;
                if (ki >= 0 && indexByKnowledge[static_cast<std::size_t>(ki)] == NO_STOCK_ROW)
                {
                    indexByKnowledge[static_cast<std::size_t>(ki)] = static_cast<std::int32_t>(row);
                }
            }
            indexedCount = rows.size();
        }

        std::int32_t rowByKnowledgeIndex(const std::vector<PropertyStockRow> & rows,
                                         const std::vector<std::int32_t> & indexByKnowledge,
                                         std::size_t indexedCount,
                                         std::int32_t knowledgeIndex)
        {
            if (knowledgeIndex < 0)
            {
                return NO_STOCK_ROW;
            }
            if (indexedCount == rows.size())
            {
                const auto idx = static_cast<std::size_t>(knowledgeIndex);
                return idx < indexByKnowledge.size() ? indexByKnowledge[idx] : NO_STOCK_ROW;
            }
            // Fallback for tests mutating rows directly without calling buildRowKnowledgeIndices().
            for (std::size_t row = 0; row < rows.size(); ++row)
            {
                if (rows[row].knowledgeIndex == knowledgeIndex)
                {
                    return static_cast<std::int32_t>(row);
                }
            }
            return NO_STOCK_ROW;
        }
    }

    void PropertyStockField::buildRowKnowledgeIndices()
    {
        buildSideKnowledgeIndex(m_ours.rows, m_ourRowByKnowledge, m_ourRowIndexCount);
        buildSideKnowledgeIndex(m_theirs.rows, m_enemyRowByKnowledge, m_enemyRowIndexCount);
    }

    std::int32_t PropertyStockField::ourRowOf(std::int32_t knowledgeIndex) const
    {
        return rowByKnowledgeIndex(m_ours.rows, m_ourRowByKnowledge, m_ourRowIndexCount, knowledgeIndex);
    }

    std::int32_t PropertyStockField::enemyRowOf(std::int32_t knowledgeIndex) const
    {
        return rowByKnowledgeIndex(m_theirs.rows, m_enemyRowByKnowledge, m_enemyRowIndexCount, knowledgeIndex);
    }

    MilliFunds PropertyStockField::enemyOptimumWithout(std::int32_t removedRow)
    {
        if (removedRow == NO_STOCK_ROW)
        {
            return m_enemyOptimum;
        }
        const auto known = m_enemyOptimaWithoutRow.find(removedRow);
        if (known != m_enemyOptimaWithoutRow.end())
        {
            return known->second;
        }
        const AssignmentSubInstance sub = subInstanceWithout(m_theirs, removedRow, NO_STOCK_COLUMN);
        const MilliFunds optimum = m_enemyScratchSolver.solveValue(sub.rowCount, sub.columnCount, sub.weights);
        m_enemyOptimaWithoutRow.emplace(removedRow, optimum);
        return optimum;
    }

    JointStockDecomposition PropertyStockField::jointStockDecomposition(
        std::span<const PlanRowAction> actions)
    {
        JointActionFacts facts = jointActionFacts(actions);
        JointStockDecomposition result;
        result.ownedBaseline = m_ownedBaseline;
        for (const std::int32_t column : facts.capturedColumns)
        {
            result.ownershipFlipSwingTotal += ownershipFlipSwing(
                m_ours.columns[static_cast<std::size_t>(column)],
                m_horizonTurns);
        }
        result.ourOpenOptimum = ourOpenOptimum(facts);
        result.jointEnemyOptimum = m_enemyOptimum;
        const std::size_t enemyRows = m_theirs.rows.size();
        const std::size_t enemyCols = m_theirs.columns.size();
        if (!facts.capturedColumns.empty() && enemyRows > 0 && enemyCols > 0 &&
            m_theirs.weights.size() >= enemyRows * enemyCols)
        {
            bool ownershipChanged = false;
            std::vector<MilliFunds> updatedWeights;
            for (const std::int32_t column : facts.capturedColumns)
            {
                if (column < 0 || static_cast<std::size_t>(column) >= enemyCols ||
                    static_cast<std::size_t>(column) >= m_ours.columns.size() ||
                    m_ours.columns[static_cast<std::size_t>(column)].ownerBefore == STOCK_OWNER_AFTER)
                {
                    continue;
                }
                if (!ownershipChanged)
                {
                    updatedWeights = m_theirs.weights;
                    ownershipChanged = true;
                }
                const PropertyStockColumn updatedCol =
                    mirroredColumn(capturedColumn(m_ours.columns[static_cast<std::size_t>(column)]));
                const auto colIdx = static_cast<std::size_t>(column);
                const bool haveArrivals = m_enemyArrivals.size() >= enemyRows * enemyCols;
                for (std::size_t r = 0; r < enemyRows; ++r)
                {
                    const PropertyStockRow & eRow = m_theirs.rows[r];
                    const std::int32_t arrival = haveArrivals
                        ? m_enemyArrivals[r * enemyCols + colIdx]
                        : arrivalsFrom(eRow.gridIdentity, eRow.movementPoints, eRow.tile).activations[colIdx];
                    updatedWeights[r * enemyCols + colIdx] = columnWeight(
                        updatedCol, ArrivalFacts{arrival, carriedFor(eRow, column), eRow.captureRate},
                        m_capturePointsToCapture, m_horizonTurns);
                }
            }
            if (ownershipChanged)
            {
                result.jointEnemyOptimum =
                    m_enemyScratchSolver.solveValue(m_theirs.rowCount(), m_theirs.columnCount(), updatedWeights);
            }
        }
        result.stockAbsolute =
            result.ownedBaseline +
            result.ownershipFlipSwingTotal +
            result.ourOpenOptimum -
            result.jointEnemyOptimum;
        result.capturedColumns =
            std::move(facts.capturedColumns);
        return result;
    }

    MilliFunds PropertyStockField::jointStock(
        std::span<const PlanRowAction> actions)
    {
        return jointStockDecomposition(actions).stockAbsolute;
    }

    MilliFunds PropertyStockField::enemyStockLoss(std::span<const std::int32_t> removedEnemyKnowledgeIndices)
    {
        if (removedEnemyKnowledgeIndices.empty() || m_theirs.rows.empty() || m_theirs.columns.empty())
        {
            return 0;
        }
        std::vector<std::int32_t> removedRows;
        removedRows.reserve(removedEnemyKnowledgeIndices.size());
        for (const std::int32_t knowledgeIndex : removedEnemyKnowledgeIndices)
        {
            const std::int32_t row = enemyRowOf(knowledgeIndex);
            if (row != NO_STOCK_ROW &&
                std::find(removedRows.begin(), removedRows.end(), row) == removedRows.end())
            {
                removedRows.push_back(row);
            }
        }
        if (removedRows.empty())
        {
            return 0;
        }
        if (removedRows.size() == 1)
        {
            const MilliFunds after = enemyOptimumWithout(removedRows.front());
            return m_enemyOptimum > after ? m_enemyOptimum - after : 0;
        }
        std::sort(removedRows.begin(), removedRows.end());
        const std::size_t colCount = m_theirs.columns.size();
        const std::size_t rowCount = m_theirs.rows.size();
        const bool useMask = rowCount <= STOCK_BITMASK_BITS;
        std::uint64_t mask = 0;
        if (useMask)
        {
            for (const std::int32_t r : removedRows)
            {
                mask |= (std::uint64_t{1} << static_cast<std::size_t>(r));
            }
            if (const auto it = m_enemyLossByMask.find(mask); it != m_enemyLossByMask.end())
            {
                return it->second;
            }
        }
        else if (const auto it = m_enemyLossByRows.find(removedRows); it != m_enemyLossByRows.end())
        {
            return it->second;
        }
        std::vector<MilliFunds> subWeights;
        std::size_t keptRows = 0;
        subWeights.reserve((rowCount - removedRows.size()) * colCount);
        std::size_t remPos = 0;
        for (std::size_t r = 0; r < rowCount; ++r)
        {
            if (remPos < removedRows.size() && removedRows[remPos] == static_cast<std::int32_t>(r))
            {
                ++remPos;
                continue;
            }
            const std::size_t rowOffset = r * colCount;
            subWeights.insert(subWeights.end(),
                              m_theirs.weights.begin() + static_cast<std::ptrdiff_t>(rowOffset),
                              m_theirs.weights.begin() + static_cast<std::ptrdiff_t>(rowOffset + colCount));
            ++keptRows;
        }
        MilliFunds loss = 0;
        if (keptRows == 0)
        {
            loss = m_enemyOptimum > 0 ? m_enemyOptimum : 0;
        }
        else
        {
            const MilliFunds after = m_enemyScratchSolver.solveValue(
                static_cast<std::int32_t>(keptRows), static_cast<std::int32_t>(colCount), subWeights);
            loss = m_enemyOptimum > after ? m_enemyOptimum - after : 0;
        }
        if (useMask)
        {
            m_enemyLossByMask.emplace(mask, loss);
        }
        else
        {
            m_enemyLossByRows.emplace(std::move(removedRows), loss);
        }
        return loss;
    }

    MilliFunds PropertyStockField::enemyStockValue(std::span<const std::int32_t> removedEnemyKnowledgeIndices,
                                                   std::span<const std::uint8_t> enemyBlockedCols,
                                                   bool excludeOurOwnedCols) const
    {
        const std::size_t rowCount = m_theirs.rows.size();
        const std::size_t colCount = m_theirs.columns.size();
        if (rowCount == 0 || colCount == 0 || m_theirs.weights.size() < rowCount * colCount)
        {
            return 0;
        }
        std::vector<std::uint8_t> removedRowMask(rowCount, 0);
        std::size_t keptRows = rowCount;
        for (const std::int32_t knowledgeIndex : removedEnemyKnowledgeIndices)
        {
            const std::int32_t row = enemyRowOf(knowledgeIndex);
            if (row != NO_STOCK_ROW && static_cast<std::size_t>(row) < rowCount &&
                removedRowMask[static_cast<std::size_t>(row)] == 0)
            {
                removedRowMask[static_cast<std::size_t>(row)] = 1;
                --keptRows;
            }
        }
        if (keptRows == 0)
        {
            return 0;
        }
        std::vector<std::size_t> keptCols;
        keptCols.reserve(colCount);
        for (std::size_t c = 0; c < colCount; ++c)
        {
            if (excludeOurOwnedCols && c < m_ours.columns.size() && m_ours.columns[c].ownerBefore == OwnerSign::Ours)
            {
                continue;
            }
            if (c < enemyBlockedCols.size() && enemyBlockedCols[c] != 0)
            {
                continue;
            }
            keptCols.push_back(c);
        }
        if (keptCols.empty())
        {
            return 0;
        }
        std::vector<MilliFunds> subWeights;
        subWeights.reserve(keptRows * keptCols.size());
        for (std::size_t r = 0; r < rowCount; ++r)
        {
            if (removedRowMask[r] != 0)
            {
                continue;
            }
            const std::size_t rowOffset = r * colCount;
            for (const std::size_t c : keptCols)
            {
                subWeights.push_back(m_theirs.weights[rowOffset + c]);
            }
        }
        AssignmentSolver localSolver;
        return localSolver.solveValue(static_cast<std::int32_t>(keptRows),
                                      static_cast<std::int32_t>(keptCols.size()), subWeights);
    }

    std::vector<PlanRowAction> JointPlanStockValuer::planActions(
        const ContinuationKey & key)
    {
        std::vector<PlanRowAction> actions;
        actions.reserve(key.size());
        for (const CanonicalPlanActionKey & action : key)
        {
            actions.push_back(PlanRowAction{
                .row = action.row(),
                .destination = TilePoint{action.x(), action.y()},
                .captures = action.captures(),
                .stepsLost = action.stepsLost(),
                .destroyed = action.destroyed(),
                .delayed = action.delayed(),
            });
        }
        return actions;
    }

    CheapRowTerms JointPlanStockValuer::cheapRowTerms(
        const SequentialInstance & instance,
        const SequentialRow & row,
        std::int32_t rowIndex,
        std::span<const std::int32_t> nodeSlots)
    {
        CheapRowTerms terms;
        terms.row = rowIndex;
        for (std::int32_t head = 0;
             head < instance.nodeCount();
             ++head)
        {
            const std::size_t slot = static_cast<std::size_t>(head);
            const MilliFunds enriched =
                row.weight[slot] +
                SequentialDetail::continuationGain(instance, row, head);
            if (enriched <= 0)
            {
                continue;
            }
            const std::vector<SequentialDetail::WitnessStep> realized =
                SequentialDetail::realizeWitness(instance, row, head);
            CheapChain chain;
            chain.steps.reserve(realized.size());
            for (std::size_t step = 0;
                 step < realized.size();
                 ++step)
            {
                const SequentialDetail::WitnessStep & source =
                    realized[step];
                const MilliFunds gain =
                    step == 0
                        ? row.weight[
                              static_cast<std::size_t>(source.node)]
                        : SequentialDetail::chainPrize(
                              instance, source.node, source.turn);
                chain.steps.push_back(CheapChainStep{
                    .column =
                        nodeSlots[static_cast<std::size_t>(source.node)],
                    .turn = source.turn,
                    .gain = gain,
                });
                chain.value += gain;
            }
            if (chain.value != enriched)
            {
                return CheapRowTerms{};
            }
            terms.chains.push_back(std::move(chain));
        }
        return terms;
    }

    DiagnosticStockQuotes JointPlanStockValuer::diagnosticQuotes(
        const PropertyStockField & field, std::span<const ContinuationKey> keys,
        const DiagnosticRefinementLimits & limits)
    {
        const auto started = std::chrono::steady_clock::now();
        DiagnosticStockQuotes result;
        result.limits = limits;
        result.quotes.resize(keys.size());
        const DiagnosticCatalogKeys selected = diagnosticCatalogKeys(field, keys);
        const std::vector<std::size_t> & validIndices = selected.validIndices;
        const std::vector<ContinuationKey> & validKeys = selected.validKeys;
        for (const std::size_t index : validIndices)
        {
            result.quotes[index].status = DiagnosticStockStatus::PreparationFailed;
        }
        result.actions = selected.catalog.size();
        auto scratch = validKeys.empty() ? std::nullopt :
            buildCheapModelFor(field, planActions(selected.catalog), true, &result.classesBuilt, nullptr);
        result.preparationNanos = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - started).count();
        if (scratch)
        {
            auto quotes = diagnosticStockPrices(scratch->model, validKeys);
            for (std::size_t index = 0; index < quotes.size(); ++index)
            {
                auto & quote = quotes[index];
                if (quote.valid)
                {
                    const auto refinementStarted = std::chrono::steady_clock::now();
                    quote.valid = refineDiagnosticQuote(*scratch, validKeys[index], limits, quote);
                    quote.refinementNanos = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - refinementStarted).count();
                    if (!quote.valid)
                    {
                        quote.status = DiagnosticStockStatus::RefinementFailed;
                    }
                }
                result.quotes[validIndices[index]] = std::move(quote);
            }
        }
        result.nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - started).count();
        return result;
    }

    bool JointPlanStockValuer::refineDiagnosticQuote(
        CheapModelBuild & build, const ContinuationKey & key, const DiagnosticRefinementLimits & limits,
        DiagnosticStockQuote & quote)
    {
        const std::int64_t stateCap = limits.stateCap;
        if (!build.future || stateCap <= 0)
        {
            return false;
        }
        const MasterFutureCatalog & catalog = *build.future;
        PropertyStockField & field = *build.field;
        const std::vector<PlanRowAction> actions = planActions(key);
        const PropertyStockField::JointActionFacts facts = field.jointActionFacts(actions);
        if (facts.capturedColumns != quote.capturedColumns)
        {
            return false;
        }
        SequentialInstance instance;
        instance.horizonTurns = catalog.horizon;
        instance.nodeColumns = catalog.columns;
        instance.classes = catalog.classes;
        instance.rows = catalog.dayRows;
        for (const CanonicalPlanActionKey & action : key)
        {
            const MasterFutureAction* pAction = findMasterFutureAction(catalog, action);
            if (pAction == nullptr)
            {
                return false;
            }
            instance.rows[static_cast<std::size_t>(action.row())] = pAction->row;
        }
        instance.capturedNodes = capturedNodesOf(catalog.columns, facts.capturedColumns);
        const SequentialTierResult tier = solveSequentialPacking(
            instance, field.ourOpenOptimum(facts), stateCap, nullptr, true, SequentialWitnessPolicy::BookedValue,
            SequentialTierAuditMode::CountersOnly, nullptr, nullptr, SequentialPackingPolicy::CompatibleRows);
        quote.searchStates = tier.searchStates;
        quote.refinementCompleted = tier.searchCompleted || tier.certificate;
        const SequentialIntervalRefinement refined = refineSequentialInterval(
            quote.ours, tier, replaySequentialWitness(instance, tier.witness, tier.bookedValue), stateCap);
        if (refined.status != SequentialIntervalStatus::Tightened)
        {
            return false;
        }
        quote.ours = refined.interval;
        if (limits.dualRounds <= 0)
        {
            return true;
        }
        const auto dualStarted = std::chrono::steady_clock::now();
        const bool dualSound = tightenWithDual(catalog, build.model, key, instance, limits, quote);
        quote.dualNanos = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - dualStarted).count();
        return dualSound;
    }

    bool JointPlanStockValuer::validDiagnosticKey(const PropertyStockField & field, const ContinuationKey & key)
    {
        std::set<std::int32_t> rows;
        return std::all_of(key.begin(), key.end(), [&](const auto & action)
        {
            return action.row() >= 0 && action.row() < field.m_ours.rowCount() &&
                action.x() >= 0 && action.x() < field.m_width && action.y() >= 0 && action.y() < field.m_height &&
                rows.insert(action.row()).second;
        });
    }

    JointPlanStockValuer::DiagnosticCatalogKeys JointPlanStockValuer::diagnosticCatalogKeys(
        const PropertyStockField & field, std::span<const ContinuationKey> keys)
    {
        DiagnosticCatalogKeys result;
        std::set<CanonicalPlanActionKey> uniqueActions;
        for (std::size_t index = 0; index < keys.size(); ++index)
        {
            if (!validDiagnosticKey(field, keys[index]))
            {
                continue;
            }
            result.validIndices.push_back(index);
            result.validKeys.push_back(keys[index]);
            uniqueActions.insert(keys[index].begin(), keys[index].end());
        }
        result.catalog.assign(uniqueActions.begin(), uniqueActions.end());
        return result;
    }

    std::vector<bool> JointPlanStockValuer::capturedNodesOf(
        std::span<const PropertyStockColumn> nodeColumns, std::span<const std::int32_t> capturedColumns)
    {
        std::vector<bool> captured(nodeColumns.size(), false);
        for (const std::int32_t column : capturedColumns)
        {
            const std::int32_t node = futureNodeOfColumn(nodeColumns, column);
            if (node != NO_SEQUENTIAL_NODE)
            {
                captured[static_cast<std::size_t>(node)] = true;
            }
        }
        return captured;
    }

    void JointPlanStockValuer::ourStockNodes(const PropertyStockField & field, std::vector<std::int32_t> & nodeSlots,
                                             std::vector<PropertyStockColumn> & nodeColumns)
    {
        for (std::size_t slot = 0;
             slot < field.m_ours.columns.size();
             ++slot)
        {
            const PropertyStockColumn & column =
                field.m_ours.columns[slot];
            if (column.ownerBefore == STOCK_OWNER_AFTER)
            {
                continue;
            }
            nodeSlots.push_back(static_cast<std::int32_t>(slot));
            nodeColumns.push_back(column);
        }
    }

    std::vector<std::int32_t> JointPlanStockValuer::dayClassIndices(
        PropertyStockField & field, const std::vector<std::int32_t> & nodeSlots,
        const std::vector<PropertyStockColumn> & nodeColumns, std::vector<SequentialClassKey> & classKeys,
        std::vector<SequentialClassTable> & classTables)
    {
        std::vector<std::int32_t> classOfRow(
            field.m_ours.rows.size(),
            NO_SEQUENTIAL_CLASS);
        for (std::size_t rowIndex = 0; rowIndex < field.m_ours.rows.size(); ++rowIndex)
        {
            classOfRow[rowIndex] = cheapClassIndexFor(field, field.m_ours.rows[rowIndex],
                nodeSlots, nodeColumns, classKeys, classTables);
        }
        return classOfRow;
    }

    SequentialRow JointPlanStockValuer::daySequentialRow(PropertyStockField & field, std::int32_t rowIndex,
                                                         const std::vector<std::int32_t> & nodeSlots,
                                                         std::int32_t classIndex)
    {
        return sequentialRowFor(
            field,
            field.m_ours,
            field.m_ours.rows[static_cast<std::size_t>(rowIndex)],
            rowIndex,
            nullptr,
            nodeSlots,
            classIndex,
            LaterListPreparation::Skip);
    }

    std::int32_t JointPlanStockValuer::actionClassIndexFor(
        PropertyStockField & field, const PlanRowAction & action, std::span<const std::int32_t> classOfRow,
        const std::vector<std::int32_t> & nodeSlots, const std::vector<PropertyStockColumn> & nodeColumns,
        std::vector<SequentialClassKey> & classKeys, std::vector<SequentialClassTable> & classTables)
    {
        if (action.row < 0 || action.row >= field.m_ours.rowCount() ||
            action.stepsLost < 0 || action.stepsLost > CanonicalPlanActionKey::MAX_STEPS_LOST)
        {
            return NO_SEQUENTIAL_CLASS;
        }
        if (action.stepsLost == 0 && !action.destroyed)
        {
            return classOfRow[static_cast<std::size_t>(action.row)];
        }
        PropertyStockRow row = field.m_ours.rows[static_cast<std::size_t>(action.row)];
        row.captureRate = replyCaptureRate(row.captureRate, action.stepsLost, action.destroyed);
        return cheapClassIndexFor(field, row, nodeSlots, nodeColumns, classKeys, classTables);
    }

    SequentialRow JointPlanStockValuer::actionSequentialRow(PropertyStockField & field, const PlanRowAction & action,
                                                            const std::vector<std::int32_t> & nodeSlots,
                                                            std::int32_t classIndex, std::int32_t & capturedColumn,
                                                            LaterListPreparation preparation)
    {
        const PropertyStockRow & source =
            field.m_ours.rows[
                static_cast<std::size_t>(action.row)];
        capturedColumn = NO_STOCK_COLUMN;
        const PropertyStockActor mover = field.actionMover(action, capturedColumn);
        return sequentialRowFor(
            field,
            field.m_ours,
            source,
            action.row,
            &mover,
            nodeSlots,
            classIndex,
            preparation);
    }

    SequentialClassTable JointPlanStockValuer::buildOurClassTable(
        PropertyStockField & field, const PropertyStockRow & row,
        const std::vector<std::int32_t> & nodeSlots, const std::vector<PropertyStockColumn> & nodeColumns)
    {
        const std::vector<std::int32_t> arrivals =
            nodeArrivalsFor(field,
                            row.gridIdentity,
                            row.movementPoints,
                            nodeSlots);
        SequentialClassTable table;
        table.build(
            nodeColumns,
            arrivals,
            captureTurnsFor(
                0,
                row.captureRate,
                field.m_capturePointsToCapture),
            field.m_horizonTurns);
        return table;
    }

    std::int32_t JointPlanStockValuer::cheapClassIndexFor(
        PropertyStockField & field, const PropertyStockRow & row,
        const std::vector<std::int32_t> & nodeSlots, const std::vector<PropertyStockColumn> & nodeColumns,
        std::vector<SequentialClassKey> & classKeys, std::vector<SequentialClassTable> & classTables)
    {
        const SequentialClassKey key{
            row.gridIdentity,
            row.movementPoints,
            row.captureRate,
        };
        const auto known =
            std::find(classKeys.begin(), classKeys.end(), key);
        if (known != classKeys.end())
        {
            return static_cast<std::int32_t>(known - classKeys.begin());
        }
        auto table = buildOurClassTable(field, row, nodeSlots, nodeColumns);
        classKeys.push_back(key);
        classTables.push_back(std::move(table));
        return static_cast<std::int32_t>(classKeys.size()) - 1;
    }

    std::optional<JointPlanStockValuer::CheapModelBuild> JointPlanStockValuer::buildCheapModelFor(
        const PropertyStockField & source, std::span<const PlanRowAction> catalogActions,
        bool retainSequentialRows, std::size_t* classesBuilt, EnemyCeiling priceEnemy)
    {
        std::unique_ptr<PropertyStockField> pricingField =
            std::make_unique<PropertyStockField>(source);
        std::vector<std::int32_t> nodeSlots;
        std::vector<PropertyStockColumn> nodeColumns;
        ourStockNodes(*pricingField, nodeSlots, nodeColumns);

        std::vector<SequentialClassKey> classKeys;
        std::vector<SequentialClassTable> classTables;
        const std::vector<std::int32_t> classOfRow =
            dayClassIndices(*pricingField, nodeSlots, nodeColumns, classKeys, classTables);
        std::vector<std::int32_t> classOfAction;
        classOfAction.reserve(catalogActions.size());
        for (const PlanRowAction & action : catalogActions)
        {
            const std::int32_t classIndex =
                actionClassIndexFor(*pricingField, action, classOfRow, nodeSlots, nodeColumns, classKeys, classTables);
            if (classIndex == NO_SEQUENTIAL_CLASS)
            {
                return std::nullopt;
            }
            classOfAction.push_back(classIndex);
        }
        if (classesBuilt != nullptr)
        {
            *classesBuilt = classTables.size();
        }

        SequentialInstance templateInstance;
        templateInstance.horizonTurns =
            pricingField->m_horizonTurns;
        templateInstance.nodeColumns = nodeColumns;
        templateInstance.classes = classTables;
        templateInstance.capturedNodes.assign(
            nodeSlots.size(), false);
        std::shared_ptr<MasterFutureCatalog> future;
        if (retainSequentialRows)
        {
            future = std::make_shared<MasterFutureCatalog>();
            future->horizon = pricingField->m_horizonTurns;
            future->columns = nodeColumns;
            future->classes = classTables;
        }
        std::vector<CheapRowTerms> dayRows;
        dayRows.reserve(pricingField->m_ours.rows.size());
        for (std::size_t rowIndex = 0;
             rowIndex < pricingField->m_ours.rows.size();
             ++rowIndex)
        {
            const SequentialRow row = daySequentialRow(
                *pricingField, static_cast<std::int32_t>(rowIndex), nodeSlots, classOfRow[rowIndex]);
            if (future)
            {
                future->dayRows.push_back(row);
            }
            CheapRowTerms terms = cheapRowTerms(
                templateInstance,
                row,
                static_cast<std::int32_t>(rowIndex),
                nodeSlots);
            if (terms.row != static_cast<std::int32_t>(rowIndex))
            {
                return std::nullopt;
            }
            dayRows.push_back(std::move(terms));
        }

        std::vector<CheapActionTerms> actions;
        actions.reserve(catalogActions.size());
        std::size_t actionIndex = 0;
        for (const PlanRowAction & action : catalogActions)
        {
            std::int32_t capturedColumn = NO_STOCK_COLUMN;
            const SequentialRow row =
                actionSequentialRow(*pricingField, action, nodeSlots, classOfAction[actionIndex++], capturedColumn,
                                    future ? LaterListPreparation::Prepare : LaterListPreparation::Skip);
            if (future)
            {
                future->actions.push_back({canonicalPlanActionKey(action), row});
            }
            CheapRowTerms terms =
                cheapRowTerms(templateInstance,
                              row,
                              action.row,
                              nodeSlots);
            if (terms.row != action.row)
            {
                return std::nullopt;
            }
            actions.push_back(CheapActionTerms{
                .key = canonicalPlanActionKey(action),
                .row = action.row,
                .capturedColumn = capturedColumn,
                .rowTerms = std::move(terms),
            });
        }
        std::vector<MilliFunds> capturedSwing;
        capturedSwing.reserve(pricingField->m_ours.columns.size());
        for (const PropertyStockColumn & column :
             pricingField->m_ours.columns)
        {
            capturedSwing.push_back(
                ownershipFlipSwing(
                    column,
                    pricingField->m_horizonTurns));
        }
        const MilliFunds enemyCeiling = priceEnemy == nullptr ? 0 : priceEnemy(*pricingField);
        CheapPricingModel model;
        if (!model.install(
                pricingField->m_ours.rowCount(),
                pricingField->m_ours.columnCount(),
                pricingField->m_ownedBaseline,
                std::move(capturedSwing),
                std::move(dayRows),
                std::move(actions),
                enemyCeiling))
        {
            return std::nullopt;
        }
        if (future)
        {
            future->complete = true;
        }
        return CheapModelBuild{std::move(pricingField), std::move(model), std::move(future)};
    }

    std::vector<std::int32_t> JointPlanStockValuer::nodeArrivalsFor(
        PropertyStockField & field,
        std::int32_t gridIdentity,
        std::int32_t movementPoints,
        const std::vector<std::int32_t> & nodeSlots)
    {
        const std::size_t nodeCount = nodeSlots.size();
        std::vector<std::int32_t> arrivals(
            nodeCount * nodeCount,
            UNREACHABLE);
        for (std::size_t from = 0; from < nodeCount; ++from)
        {
            const PropertyStockField::ArrivalVectors & anchored =
                field.arrivalsFrom(
                    gridIdentity,
                    movementPoints,
                    field.m_columnTiles[
                        static_cast<std::size_t>(nodeSlots[from])]);
            for (std::size_t to = 0; to < nodeCount; ++to)
            {
                arrivals[from * nodeCount + to] =
                    anchored.activations[
                        static_cast<std::size_t>(nodeSlots[to])];
            }
        }
        return arrivals;
    }

    SequentialRow JointPlanStockValuer::sequentialRowFor(
        PropertyStockField & field,
        const PropertyStockInstance & instance,
        const PropertyStockRow & row,
        std::int32_t rowIndex,
        const PropertyStockActor* pMover,
        const std::vector<std::int32_t> & nodeSlots,
        std::int32_t classIndex,
        LaterListPreparation preparation)
    {
        SequentialRow result;
        result.classIndex = classIndex;
        const std::size_t nodeCount = nodeSlots.size();
        result.weight.assign(nodeCount, 0);
        result.ownedTurn.assign(nodeCount, NO_CAPTURE_TURNS);
        const auto approachOf = [&result, &nodeSlots, nodeCount, pMover](const PropertyStockField::ArrivalVectors & arrivals)
        {
            const std::int32_t delay = (pMover != nullptr && pMover->delayed) ? 1 : 0;
            result.approach.resize(nodeCount);
            for (std::size_t node = 0; node < nodeCount; ++node)
            {
                const std::size_t slot = static_cast<std::size_t>(nodeSlots[node]);
                const std::int32_t act = arrivals.activations[slot];
                const std::int32_t delayedAct =
                    (delay > 0 && act >= 0 && act < UNREACHABLE) ? (act + delay) : act;
                result.approach[node] = {delayedAct, arrivals.spent[slot]};
            }
        };
        const std::int32_t horizon = field.m_horizonTurns;
        const std::int32_t points = field.m_capturePointsToCapture;
        if (pMover == nullptr)
        {
            const PropertyStockField::ArrivalVectors & arrivals =
                field.arrivalsFrom(row.gridIdentity,
                                     row.movementPoints,
                                     row.tile);
            const std::span<const MilliFunds> weights =
                instance.weightRow(rowIndex);
            for (std::size_t node = 0; node < nodeCount; ++node)
            {
                const std::size_t slot =
                    static_cast<std::size_t>(nodeSlots[node]);
                result.weight[node] = weights[slot];
                const std::int32_t owned = ownedTurnsUntil(
                    arrivals.activations[slot],
                    field.carriedFor(row, nodeSlots[node]),
                    row.captureRate,
                    points,
                    horizon);
                result.ownedTurn[node] =
                    sequentialFirstOwnedTurn(owned, horizon);
            }
            approachOf(arrivals);
            return result;
        }

        if (pMover->destroyed || (pMover->stepsLost > 0 && pMover->effectiveCaptureRate(row.captureRate) == 0))
        {
            return result;
        }

        // Prepared first, so its wide flood also fills the clipped entry the readers below look up.
        if (preparation == LaterListPreparation::Prepare && pMover->effectiveCaptureRate(row.captureRate) > 0)
        {
            field.prepareLaterList(row, *pMover, nodeSlots, result.later);
        }
        const std::vector<MilliFunds> acting =
            field.actingWeights(rowIndex, *pMover);
        const PropertyStockField::ArrivalVectors & arrivals =
            field.arrivalsFrom(row.gridIdentity,
                                 pMover->movementPoints,
                                 pMover->tile);
        for (std::size_t node = 0; node < nodeCount; ++node)
        {
            const std::size_t slot =
                static_cast<std::size_t>(nodeSlots[node]);
            result.weight[node] = acting[slot];
            const ArrivalFacts arrival = planRowArrival(*pMover, row.captureRate, field.m_columnTiles[slot],
                                                         arrivals.activations[slot]);
            const std::int32_t owned = ownedTurnsUntil(
                arrival.arrivalActivations, arrival.carriedPoints, arrival.ratePerTurn, points, horizon);
            result.ownedTurn[node] =
                sequentialFirstOwnedTurn(owned, horizon);
        }
        approachOf(arrivals);
        return result;
    }

    struct ReplyStockContext::ImmutableBase
    {
        PropertyStockField field;
        std::vector<std::int32_t> nodeSlots;
        std::vector<std::int32_t> nodeOfSlot;
        std::vector<PropertyStockColumn> nodeColumns;
        std::vector<SequentialClassKey> initialClassKeys;
        std::vector<SequentialClassTable> initialClassTables;
        std::vector<std::int32_t> classOfRow;
        std::vector<SequentialRow> dayRows;
        std::vector<std::int32_t> minOurDayTurn;
        std::vector<std::int32_t> enemyRowByKnowledge;
        std::vector<EnemyClaim> allEnemyClaims;
        std::vector<std::int32_t> baseClaimedEnemyTurn;
        bool valid{false};
    };

    ReplyStockContext::ReplyStockContext(const PropertyStockField & field, std::int64_t allowance,
        std::span<const MobilityCostGrid> projectedGrids, std::span<const int> gridOfUnit)
    {
        if (!m_meter.open(allowance)) return;
        const std::int32_t safeHorizon = std::max<std::int32_t>(0, field.m_horizonTurns);
        if (!gridOfUnit.empty())
        {
            for (const PropertyStockRow & row : field.m_ours.rows)
            {
                if (row.knowledgeIndex < 0 || static_cast<std::size_t>(row.knowledgeIndex) >= gridOfUnit.size())
                {
                    return;
                }
            }
        }
        if (allowance != std::numeric_limits<std::int64_t>::max())
        {
            std::set<std::tuple<int, int, int>> classes;
            for (const auto & row : field.m_ours.rows)
            {
                if (!gridOfUnit.empty() &&
                    (row.knowledgeIndex < 0 || static_cast<std::size_t>(row.knowledgeIndex) >= gridOfUnit.size()))
                {
                    return;
                }
                classes.emplace(gridOfUnit.empty() ? row.gridIdentity
                                                   : gridOfUnit[static_cast<std::size_t>(row.knowledgeIndex)],
                                row.movementPoints, row.captureRate);
            }
            const std::size_t colCount = field.m_columnTiles.size();
            const std::optional<std::int64_t> area = (field.m_width > 0 && field.m_height > 0)
                ? masterWorkProduct(static_cast<std::size_t>(field.m_width), static_cast<std::size_t>(field.m_height))
                : std::optional<std::int64_t>{0};
            const std::size_t copies = field.m_grids.size() + projectedGrids.size() + field.m_ours.rows.size();
            const std::optional<std::int64_t> floods = masterWorkProduct(classes.size(), colCount + 1);
            const auto maxInt64 = std::numeric_limits<std::int64_t>::max();
            const std::optional<std::int64_t> cellFactor =
                (floods && *floods >= 0 && *floods < maxInt64 &&
                 copies < static_cast<std::size_t>(maxInt64 - *floods))
                    ? std::optional<std::int64_t>{static_cast<std::int64_t>(copies) + *floods + 1}
                    : std::nullopt;
            const std::optional<std::int64_t> cells = (area && cellFactor && *area >= 0 && *cellFactor >= 0)
                ? masterWorkProduct(static_cast<std::size_t>(*area), static_cast<std::size_t>(*cellFactor))
                : std::nullopt;
            const std::optional<std::int64_t> colSq = masterWorkProduct(colCount, colCount);
            const std::optional<std::int64_t> tableLayers =
                masterWorkProduct(classes.size(), static_cast<std::size_t>(safeHorizon));
            const std::optional<std::int64_t> tables = (colSq && tableLayers && *colSq >= 0 && *tableLayers >= 0)
                ? masterWorkProduct(static_cast<std::size_t>(*colSq), static_cast<std::size_t>(*tableLayers))
                : std::nullopt;
            if (!cells || !tables || *cells >= maxInt64 || *tables >= maxInt64 ||
                !chargeMasterWork(m_meter, static_cast<std::size_t>(*cells) + 1, 1, REPLY_STOCK_WORK) ||
                !chargeMasterWork(m_meter, static_cast<std::size_t>(*tables) + 1, 1, REPLY_STOCK_WORK))
            {
                return;
            }
        }
        auto base = std::make_shared<ImmutableBase>();
        base->field = field;
        base->field.buildRowKnowledgeIndices();
        if (!gridOfUnit.empty())
        {
            // Appended slots keep cached terrain-only or day-start arrival keys distinct.
            const auto offset = static_cast<int>(base->field.m_grids.size());
            base->field.m_grids.insert(base->field.m_grids.end(), projectedGrids.begin(), projectedGrids.end());
            base->field.m_ours.weights.clear();
            for (auto & row : base->field.m_ours.rows)
            {
                const int grid = gridOfUnit[static_cast<std::size_t>(row.knowledgeIndex)];
                if (grid < 0 || static_cast<std::size_t>(grid) >= projectedGrids.size()) return;
                row.gridIdentity = offset + grid;
                const auto & arrivals = base->field.arrivalsFrom(row.gridIdentity, row.movementPoints, row.tile);
                const auto weights = base->field.rowWeights(base->field.m_ours, arrivals.activations, row);
                base->field.m_ours.weights.insert(base->field.m_ours.weights.end(), weights.begin(), weights.end());
            }
        }
        JointPlanStockValuer::ourStockNodes(base->field, base->nodeSlots, base->nodeColumns);
        base->nodeOfSlot.assign(base->field.m_columnTiles.size(), NO_SEQUENTIAL_NODE);
        for (std::size_t n = 0; n < base->nodeSlots.size(); ++n)
        {
            const std::int32_t slot = base->nodeSlots[n];
            if (slot >= 0 && static_cast<std::size_t>(slot) < base->nodeOfSlot.size())
            {
                base->nodeOfSlot[static_cast<std::size_t>(slot)] = static_cast<std::int32_t>(n);
            }
        }
        base->classOfRow = JointPlanStockValuer::dayClassIndices(
            base->field, base->nodeSlots, base->nodeColumns, base->initialClassKeys, base->initialClassTables);
        base->dayRows.reserve(base->classOfRow.size());
        for (std::size_t row = 0; row < base->classOfRow.size(); ++row)
        {
            base->dayRows.push_back(JointPlanStockValuer::daySequentialRow(
                base->field, static_cast<std::int32_t>(row), base->nodeSlots, base->classOfRow[row]));
        }
        base->minOurDayTurn.assign(base->nodeColumns.size(), std::numeric_limits<std::int32_t>::max());
        for (const SequentialRow & row : base->dayRows)
        {
            const std::size_t limit = std::min(row.ownedTurn.size(), base->minOurDayTurn.size());
            for (std::size_t n = 0; n < limit; ++n)
            {
                if (row.ownedTurn[n] != NO_CAPTURE_TURNS && row.ownedTurn[n] < base->minOurDayTurn[n])
                {
                    base->minOurDayTurn[n] = row.ownedTurn[n];
                }
            }
        }
        const std::size_t enemyColCount = base->field.m_theirs.columns.size();
        const std::size_t enemyRowCount = base->field.m_theirs.rows.size();
        if (enemyRowCount > 0 && enemyColCount > 0 &&
            base->field.m_enemyArrivals.size() >= enemyRowCount * enemyColCount)
        {
            std::int32_t maxEnemyKi = -1;
            for (const PropertyStockRow & eRow : base->field.m_theirs.rows)
            {
                if (eRow.knowledgeIndex > maxEnemyKi)
                {
                    maxEnemyKi = eRow.knowledgeIndex;
                }
            }
            if (maxEnemyKi >= 0)
            {
                base->enemyRowByKnowledge.assign(static_cast<std::size_t>(maxEnemyKi + 1), NO_STOCK_ROW);
                for (std::size_t r = 0; r < enemyRowCount; ++r)
                {
                    const std::int32_t ki = base->field.m_theirs.rows[r].knowledgeIndex;
                    if (ki >= 0 && base->enemyRowByKnowledge[static_cast<std::size_t>(ki)] == NO_STOCK_ROW)
                    {
                        base->enemyRowByKnowledge[static_cast<std::size_t>(ki)] = static_cast<std::int32_t>(r);
                    }
                }
            }
            base->allEnemyClaims.reserve(enemyRowCount * enemyColCount);
            for (std::size_t r = 0; r < enemyRowCount; ++r)
            {
                const PropertyStockRow & eRow = base->field.m_theirs.rows[r];
                for (std::size_t c = 0; c < enemyColCount; ++c)
                {
                    const std::int32_t arrival = base->field.m_enemyArrivals[r * enemyColCount + c];
                    if (arrival == UNREACHABLE)
                    {
                        continue;
                    }
                    const std::int32_t carried = base->field.carriedFor(eRow, static_cast<std::int32_t>(c));
                    const RawOwnership owned = rawOwnedTurns(arrival, carried, eRow.captureRate,
                                                             base->field.m_capturePointsToCapture);
                    if (owned.status == RawOwnershipStatus::Owned)
                    {
                        base->allEnemyClaims.push_back(EnemyClaim{owned.turns, r, c});
                    }
                }
            }
            std::sort(base->allEnemyClaims.begin(), base->allEnemyClaims.end());
            base->baseClaimedEnemyTurn.assign(enemyColCount, std::numeric_limits<std::int32_t>::max());
            std::vector<std::uint8_t> enemyUsed(enemyRowCount, 0);
            std::size_t matched = 0;
            for (const EnemyClaim & claim : base->allEnemyClaims)
            {
                if (enemyUsed[claim.row] != 0 ||
                    base->baseClaimedEnemyTurn[claim.col] < std::numeric_limits<std::int32_t>::max())
                {
                    continue;
                }
                enemyUsed[claim.row] = 1;
                base->baseClaimedEnemyTurn[claim.col] = claim.turns;
                if (++matched == enemyRowCount)
                {
                    break;
                }
            }
        }
        base->valid = true;
        m_classKeys = base->initialClassKeys;
        m_classTables = base->initialClassTables;
        m_pricedDayRows.resize(base->dayRows.size());
        m_base = std::move(base);
    }

    ReplyStockContext ReplyStockContext::cloneForWorker(std::int64_t allowance) const
    {
        ReplyStockContext cloned = *this;
        cloned.m_workingField.reset();
        cloned.m_meter.open(allowance);
        return cloned;
    }

    bool ReplyStockContext::valid() const
    {
        return m_base != nullptr && m_base->valid;
    }

    std::size_t ReplyStockContext::nodeCount() const
    {
        return m_base ? m_base->nodeSlots.size() : 0;
    }

    std::size_t ReplyStockContext::rowCount() const
    {
        return m_base ? m_base->dayRows.size() : 0;
    }

    MilliFunds ReplyStockContext::enemyOptimum() const
    {
        return m_base ? m_base->field.enemyOptimum() : 0;
    }

    TilePoint ReplyStockContext::nodeTile(std::size_t node) const
    {
        if (!m_base || node >= m_base->nodeSlots.size()) return INVALID_TILE;
        return m_base->field.m_columnTiles[static_cast<std::size_t>(m_base->nodeSlots[node])];
    }

    OwnerSign ReplyStockContext::nodeOwner(std::size_t node) const
    {
        return (m_base && node < m_base->nodeColumns.size()) ? m_base->nodeColumns[node].ownerBefore : OwnerSign::Neutral;
    }

    PropertyStockField & ReplyStockContext::workingField()
    {
        if (!m_workingField)
        {
            m_workingField = m_base->field;
        }
        return *m_workingField;
    }

    ReplyStockPriceInstall ReplyStockContext::installPrices(std::span<const MilliFunds> prices)
    {
        ReplyStockPriceInstall result{ReplyStockStatus::Invalid, m_priceVersion};
        if (!valid() || prices.size() != m_base->nodeColumns.size())
        {
            return result;
        }
        const std::int32_t horizon = m_base->field.m_horizonTurns;
        if (horizon < 0)
        {
            return result;
        }
        if (!chargeMasterWork(m_meter, prices.size() + 1, 1, REPLY_STOCK_WORK))
        {
            result.status = ReplyStockStatus::LimitReached;
            return result;
        }
        if (!MasterFutureDetail::validMasterFuturePrices(m_base->nodeColumns, prices))
        {
            return result;
        }
        if (!masterWorkProduct(prices.size(), static_cast<std::size_t>(horizon)))
        {
            result.status = ReplyStockStatus::ArithmeticFailure;
            return result;
        }
        m_prices.assign(prices.begin(), prices.end());
        m_pricedClasses.assign(m_classTables.size(), {});
        m_classPriced.assign(m_classTables.size(), false);
        m_pricedDayRows.assign(m_base->dayRows.size(), std::nullopt);
        for (auto & [key, entry] : m_actions)
        {
            entry.priced.reset();
        }
        result.version = ++m_priceVersion;
        result.status = ReplyStockStatus::Valid;
        return result;
    }

    ReplyStockCeiling ReplyStockContext::ceiling(const ContinuationKey & key)
    {
        ReplyStockCeiling result;
        const std::int64_t workBefore = work();
        result.priceVersion = m_priceVersion;
        result.status = m_priceVersion == 0 ? ReplyStockStatus::NoPrices : extend(key, result.counters);
        if (result.status == ReplyStockStatus::Valid)
        {
            result.status = composeCeiling(key, result);
        }
        result.work = work() - workBefore;
        return result;
    }

    ReplyStockOwned ReplyStockContext::owned(const ContinuationKey & key)
    {
        ReplyStockOwned result;
        ReplyStockCounters counters;
        result.status = extend(key, counters);
        if (result.status != ReplyStockStatus::Valid)
        {
            return result;
        }
        const std::vector<PropertyStockColumn> & columns = m_base->field.m_ours.columns;
        std::vector<bool> captured(columns.size(), false);
        for (const CanonicalPlanActionKey & action : key)
        {
            const std::int32_t column = m_actions.at(action).capturedColumn;
            if (column != NO_STOCK_COLUMN)
            {
                captured[static_cast<std::size_t>(column)] = true;
            }
        }
        MilliFunds owned = m_base->field.m_ownedBaseline;
        for (std::size_t column = 0; column < columns.size(); ++column)
        {
            if (captured[column] &&
                !checkedAdd(owned, ownershipFlipSwing(columns[column], m_base->field.m_horizonTurns)))
            {
                result.status = ReplyStockStatus::ArithmeticFailure;
                return result;
            }
        }
        result.owned = owned;
        return result;
    }

    ReplyStockStatus ReplyStockContext::extend(const ContinuationKey & key, ReplyStockCounters & counters)
    {
        if (!valid())
        {
            return ReplyStockStatus::PreparationFailed;
        }
        if (!JointPlanStockValuer::validDiagnosticKey(m_base->field, key))
        {
            return ReplyStockStatus::InvalidKey;
        }
        bool addedAnyClass = false;
        for (const CanonicalPlanActionKey & act : key)
        {
            if (m_actions.contains(act))
            {
                continue;
            }
            PropertyStockField & workField = workingField();
            const PlanRowAction action{
                .row = act.row(),
                .destination = TilePoint{act.x(), act.y()},
                .captures = act.captures(),
                .stepsLost = act.stepsLost(),
                .destroyed = act.destroyed(),
                .delayed = act.delayed(),
            };
            const std::size_t classesBefore = m_classTables.size();
            const std::int32_t classIndex = JointPlanStockValuer::actionClassIndexFor(
                workField, action, m_base->classOfRow, m_base->nodeSlots, m_base->nodeColumns, m_classKeys,
                m_classTables);
            if (classIndex == NO_SEQUENTIAL_CLASS)
            {
                return ReplyStockStatus::PreparationFailed;
            }
            const std::size_t added = m_classTables.size() - classesBefore;
            if (added > 0)
            {
                counters.classesAdded += static_cast<std::int64_t>(added);
                addedAnyClass = true;
            }
            ActionEntry entry;
            entry.row = JointPlanStockValuer::actionSequentialRow(
                workField, action, m_base->nodeSlots, classIndex, entry.capturedColumn,
                LaterListPreparation::Skip);
            entry.capturedNode = capturedNodeOf(m_base->nodeColumns, entry.capturedColumn);
            if (entry.capturedNode != NO_SEQUENTIAL_NODE)
            {
                removeCapturedNode(entry.row, entry.capturedNode);
            }
            m_actions.emplace(act, std::move(entry));
            ++counters.actionsAdded;
        }
        if (addedAnyClass || m_pricedClasses.size() != m_classTables.size())
        {
            m_pricedClasses.resize(m_classTables.size());
            m_classPriced.resize(m_classTables.size(), false);
        }
        return ReplyStockStatus::Valid;
    }

    ReplyStockFloor ReplyStockContext::floor(const ContinuationKey & key, const ReplyStockFloor * reference,
                                             std::span<const std::uint8_t> blockedNodes, bool claimPartialCaptures)
    {
        ReplyStockFloor result;
        const std::int64_t workBefore = work();
        result.key = key;
        result.priceVersion = m_priceVersion;
        result.status = m_priceVersion == 0 ? ReplyStockStatus::NoPrices : extend(key, result.pricing);
        if (result.status == ReplyStockStatus::Valid)
        {
            result.status = composeFloor(key, reference, result, blockedNodes, claimPartialCaptures);
        }
        if (result.status != ReplyStockStatus::Valid)
        {
            result.floor = 0;
            result.witness.clear();
        }
        result.work = work() - workBefore;
        return result;
    }

    ReplyStockFloor ReplyStockContext::replayWitness(const ContinuationKey & key,
                                                     std::span<const SequentialRowWitness> witness)
    {
        ReplyStockFloor result;
        const std::int64_t workBefore = work();
        result.key = key;
        result.priceVersion = m_priceVersion;
        result.status = extend(key, result.pricing);
        SequentialInstance instance;
        if (result.status == ReplyStockStatus::Valid)
        {
            result.status = keyInstance(key, instance);
        }
        if (result.status == ReplyStockStatus::Valid)
        {
            result.status = publishFloor(instance, witness, result);
        }
        if (result.status != ReplyStockStatus::Valid)
        {
            result.floor = 0;
            result.witness.clear();
        }
        result.work = work() - workBefore;
        return result;
    }

    ReplyStockTune ReplyStockContext::tune(const ContinuationKey & key, std::int32_t rounds, ReplyStockTuneStart start,
                                           const ReplyStockFloor * reference, MilliFunds targetGap)
    {
        ReplyStockTune result;
        result.start = start;
        result.targetGap = targetGap;
        const std::int64_t workBefore = work();
        result.status = start == ReplyStockTuneStart::InstalledPrices && m_priceVersion == 0 ?
            ReplyStockStatus::NoPrices : tuneKey(key, rounds, reference, result);
        result.work = work() - workBefore;
        return result;
    }

    ReplyStockStatus ReplyStockContext::claimKey(const ContinuationKey & key, std::vector<bool> & capturedNodes,
                                                 std::vector<bool> & acting, std::span<const std::uint8_t> blockedNodes) const
    {
        capturedNodes.assign(m_base->nodeColumns.size(), false);
        acting.assign(m_base->dayRows.size(), false);
        for (const CanonicalPlanActionKey & action : key)
        {
            const ActionEntry & entry = m_actions.at(action);
            if (entry.capturedNode != NO_SEQUENTIAL_NODE && !claimCapturedNode(capturedNodes, entry.capturedNode))
            {
                return ReplyStockStatus::Invalid;
            }
            acting[static_cast<std::size_t>(action.row())] = true;
        }
        for (std::size_t n = 0; n < blockedNodes.size() && n < capturedNodes.size(); ++n)
        {
            if (blockedNodes[n])
            {
                capturedNodes[n] = true;
            }
        }
        return ReplyStockStatus::Valid;
    }

    ReplyStockStatus ReplyStockContext::keyInstance(const ContinuationKey & key, SequentialInstance & instance,
                                                    std::span<const std::uint8_t> blockedNodes) const
    {
        std::vector<bool> acting;
        const ReplyStockStatus status = claimKey(key, instance.capturedNodes, acting, blockedNodes);
        if (status != ReplyStockStatus::Valid)
        {
            return status;
        }
        instance.horizonTurns = m_base->field.m_horizonTurns;
        instance.nodeColumns = m_base->nodeColumns;
        instance.classes = m_classTables;
        instance.rows = m_base->dayRows;
        for (const CanonicalPlanActionKey & action : key)
        {
            instance.rows[static_cast<std::size_t>(action.row())] = m_actions.at(action).row;
        }
        for (std::size_t n = 0; n < blockedNodes.size() && n < m_base->nodeColumns.size(); ++n)
        {
            if (!blockedNodes[n])
            {
                continue;
            }
            for (SequentialRow & row : instance.rows)
            {
                removeCapturedNode(row, static_cast<std::int32_t>(n));
            }
        }
        return ReplyStockStatus::Valid;
    }

    ReplyStockStatus ReplyStockContext::syncScratchInstance(const ContinuationKey & key,
                                                            std::span<const std::uint8_t> blockedNodes)
    {
        std::vector<bool> acting;
        const ReplyStockStatus status = claimKey(key, m_scratchInstance.capturedNodes, acting, blockedNodes);
        if (status != ReplyStockStatus::Valid)
        {
            return status;
        }
        m_scratchInstance.horizonTurns = m_base->field.m_horizonTurns;
        m_scratchInstance.nodeColumns = m_base->nodeColumns;
        m_scratchInstance.classes = m_classTables;
        m_scratchInstance.rows = m_base->dayRows;
        for (const CanonicalPlanActionKey & action : key)
        {
            m_scratchInstance.rows[static_cast<std::size_t>(action.row())] = m_actions.at(action).row;
        }
        for (std::size_t n = 0; n < blockedNodes.size() && n < m_base->nodeColumns.size(); ++n)
        {
            if (!blockedNodes[n])
            {
                continue;
            }
            for (SequentialRow & row : m_scratchInstance.rows)
            {
                removeCapturedNode(row, static_cast<std::int32_t>(n));
            }
        }
        return ReplyStockStatus::Valid;
    }

    bool ReplyStockContext::prepareScratchForcedModel(const ContinuationKey & key,
                                                      std::span<const std::uint8_t> blockedNodes)
    {
        const bool hasBlocked = std::ranges::any_of(blockedNodes, [](std::uint8_t b) { return b != 0; });
        m_scratchForcedModel.catalog.horizon = m_base->field.m_horizonTurns;
        m_scratchForcedModel.catalog.complete = true;
        m_scratchForcedModel.catalog.columns = m_base->nodeColumns;
        for (std::size_t c = m_scratchForcedModel.catalog.classes.size(); c < m_classTables.size(); ++c)
        {
            m_scratchForcedModel.catalog.classes.push_back(m_classTables[c]);
        }
        m_scratchForcedModel.catalog.dayRows = m_base->dayRows;
        if (hasBlocked)
        {
            for (std::size_t n = 0; n < blockedNodes.size() && n < m_scratchForcedModel.catalog.columns.size(); ++n)
            {
                if (blockedNodes[n])
                {
                    m_scratchForcedModel.catalog.columns[n].income = {0, 0};
                }
            }
            for (SequentialRow & row : m_scratchForcedModel.catalog.dayRows)
            {
                for (std::size_t n = 0; n < blockedNodes.size() && n < m_scratchForcedModel.catalog.columns.size(); ++n)
                {
                    if (blockedNodes[n])
                    {
                        removeCapturedNode(row, static_cast<std::int32_t>(n));
                    }
                }
            }
        }
        m_scratchForcedModel.rowActors.assign(m_base->dayRows.size(), MASTER_PLAN_NO_ACTOR);
        m_scratchForcedModel.actors.clear();
        std::vector<bool> capturedNodes(m_base->nodeColumns.size(), false);
        for (const CanonicalPlanActionKey & action : key)
        {
            const auto found = m_actions.find(action);
            if (found == m_actions.end())
            {
                return false;
            }
            MasterPlanPricingCandidate candidate;
            candidate.key = action;
            candidate.row = found->second.row;
            if (hasBlocked)
            {
                for (std::size_t n = 0; n < blockedNodes.size() && n < m_base->nodeColumns.size(); ++n)
                {
                    if (blockedNodes[n])
                    {
                        removeCapturedNode(candidate.row, static_cast<std::int32_t>(n));
                    }
                }
            }
            candidate.capturedNode = found->second.capturedNode;
            if (candidate.capturedNode != NO_SEQUENTIAL_NODE)
            {
                if (!claimCapturedNode(capturedNodes, candidate.capturedNode))
                {
                    return false;
                }
                removeCapturedNode(candidate.row, candidate.capturedNode);
            }
            m_scratchForcedModel.rowActors[static_cast<std::size_t>(action.row())] =
                static_cast<std::int32_t>(m_scratchForcedModel.actors.size());
            m_scratchForcedModel.actors.push_back(MasterPlanPricingActor{action.row(), {std::move(candidate)}});
        }
        return indexMasterPlanActions(m_scratchForcedModel);
    }

    ReplyStockStatus ReplyStockContext::composeCeiling(const ContinuationKey & key, ReplyStockCeiling & result)
    {
        std::vector<bool> capturedNodes;
        std::vector<bool> acting;
        const ReplyStockStatus claimed = claimKey(key, capturedNodes, acting);
        if (claimed != ReplyStockStatus::Valid)
        {
            return claimed;
        }
        for (std::size_t row = 0; row < m_base->dayRows.size(); ++row)
        {
            const ReplyStockStatus status = acting[row] ? ReplyStockStatus::Valid :
                rowUpper(m_base->dayRows[row], m_pricedDayRows[row], result.counters);
            if (status != ReplyStockStatus::Valid)
            {
                return status;
            }
        }
        for (const CanonicalPlanActionKey & action : key)
        {
            ActionEntry & entry = m_actions.at(action);
            if (!chargeMasterWork(m_meter, 1, 1, REPLY_STOCK_WORK))
            {
                return ReplyStockStatus::LimitReached;
            }
            const ReplyStockStatus status = rowUpper(entry.row, entry.priced, result.counters);
            if (status != ReplyStockStatus::Valid)
            {
                return status;
            }
        }
        MilliFunds ceiling = 0;
        if (!MasterPlanPricingDetail::addMasterPlanTerms(ceiling, m_prices))
        {
            return ReplyStockStatus::ArithmeticFailure;
        }
        for (std::size_t row = 0; row < m_base->dayRows.size(); ++row)
        {
            if (!acting[row] && !checkedAdd(ceiling, m_pricedDayRows[row]->upper))
            {
                return ReplyStockStatus::ArithmeticFailure;
            }
        }
        for (const CanonicalPlanActionKey & action : key)
        {
            const ActionEntry & entry = m_actions.at(action);
            const auto value = MasterPlanPricingDetail::masterPlanCandidateValue(
                KEY_IMMEDIATE_VALUE, entry.capturedNode, entry.priced->upper, m_prices);
            if (!value || !checkedAdd(ceiling, *value))
            {
                return ReplyStockStatus::ArithmeticFailure;
            }
        }
        result.ceiling = ceiling;
        return ReplyStockStatus::Valid;
    }

    ReplyStockStatus ReplyStockContext::composeFloor(const ContinuationKey & key, const ReplyStockFloor * reference,
                                                     ReplyStockFloor & result, std::span<const std::uint8_t> blockedNodes,
                                                     bool claimPartialCaptures)
    {
        ReplyStockCeiling priced;
        priced.counters = result.pricing;
        ReplyStockStatus status = composeCeiling(key, priced);
        result.pricing = priced.counters;
        if (status == ReplyStockStatus::Valid)
        {
            status = syncScratchInstance(key, blockedNodes);
        }
        if (status != ReplyStockStatus::Valid)
        {
            return status;
        }
        const SequentialInstance & instance = m_scratchInstance;
        const std::size_t rowCount = instance.rows.size();
        const std::size_t nodeCount = m_base->nodeColumns.size();
        std::vector<bool> used(nodeCount, false);
        const auto freeNode = [&](std::int32_t node)
        {
            return node >= 0 && static_cast<std::size_t>(node) < nodeCount &&
                !instance.capturedNodes[static_cast<std::size_t>(node)] && !used[static_cast<std::size_t>(node)];
        };
        // A prefix worth nothing only blocks nodes, so its row goes on to the relaxed chain and fallback instead.
        const auto releaseWorthless = [&](auto & steps, MilliFunds value)
        {
            if (value > 0)
            {
                return false;
            }
            for (const auto & step : steps)
            {
                used[static_cast<std::size_t>(step.node)] = false;
            }
            steps.clear();
            return true;
        };
        const auto walk = [&](std::span<const std::int32_t> nodes, const SequentialRow & row, BlockedNode blocked,
                              std::vector<SequentialDetail::WitnessStep> & steps)
        {
            const SequentialClassTable & table = m_classTables[static_cast<std::size_t>(row.classIndex)];
            for (const std::int32_t node : nodes)
            {
                if (!chargeFloor(1))
                {
                    return false;
                }
                const bool free = freeNode(node);
                const std::int32_t turn = !free ? NO_CAPTURE_TURNS :
                    steps.empty() ? row.ownedTurn[static_cast<std::size_t>(node)] :
                                    table.continuationOwnedTurn(steps.back().node, steps.back().turn, node);
                // A relaxed chain keeps a free untimed head, a legal one-step witness when its weight is positive.
                if (!free || (turn == NO_CAPTURE_TURNS && (!steps.empty() || blocked == BlockedNode::Skip)))
                {
                    if (blocked == BlockedNode::Stop)
                    {
                        break;
                    }
                    continue;
                }
                used[static_cast<std::size_t>(node)] = true;
                steps.push_back({node, turn});
            }
            return true;
        };
        std::vector<std::optional<SequentialRowWitness>> chosen(rowCount);
        std::vector<bool> reused(rowCount, false);
        std::vector<const SequentialRowWitness*> adapting;
        const std::vector<const CanonicalPlanActionKey*> variants = rowVariants(key, rowCount);
        ReplyStockFloorCounters & counters = result.counters;
        const auto keepChain = [&](std::size_t slot, std::vector<SequentialDetail::WitnessStep> & steps,
                                   std::int64_t & counter)
        {
            SequentialRowWitness witness =
                SequentialDetail::ownedWitness(instance, instance.rows[slot], static_cast<std::int32_t>(slot), steps);
            releaseWorthless(steps, witness.value);
            if (steps.empty())
            {
                return false;
            }
            ++counter;
            chosen[slot] = std::move(witness);
            return true;
        };
        std::vector<std::int32_t> partialCaptureNode(rowCount, NO_SEQUENTIAL_NODE);
        std::vector<std::int32_t> partialOwner(nodeCount, NO_STOCK_ROW);
        if (reference != nullptr && reference->status == ReplyStockStatus::Valid &&
            JointPlanStockValuer::validDiagnosticKey(m_base->field, reference->key))
        {
            const std::vector<const CanonicalPlanActionKey*> referenceVariants =
                rowVariants(reference->key, rowCount);
            // A changed row executing a surviving partial capture owns its target node ahead of stale reference rows.
            for (std::size_t slot = 0; claimPartialCaptures && slot < rowCount; ++slot)
            {
                if (variants[slot] == nullptr || sameVariant(variants[slot], referenceVariants[slot]) ||
                    !variants[slot]->captures() || variants[slot]->destroyed())
                {
                    continue;
                }
                const auto found = m_actions.find(*variants[slot]);
                if (found == m_actions.end() || found->second.capturedNode != NO_SEQUENTIAL_NODE)
                {
                    continue;
                }
                const std::int32_t colSlot = m_base->field.columnSlotAt({variants[slot]->x(), variants[slot]->y()});
                if (colSlot == NO_STOCK_COLUMN || static_cast<std::size_t>(colSlot) >= m_base->nodeOfSlot.size())
                {
                    continue;
                }
                const std::int32_t node = m_base->nodeOfSlot[static_cast<std::size_t>(colSlot)];
                if (node != NO_SEQUENTIAL_NODE)
                {
                    const auto n = static_cast<std::size_t>(node);
                    if (freeNode(node) && instance.rows[slot].ownedTurn[n] != NO_CAPTURE_TURNS &&
                        instance.rows[slot].weight[n] > 0 && partialOwner[n] == NO_STOCK_ROW)
                    {
                        partialCaptureNode[slot] = node;
                        partialOwner[n] = static_cast<std::int32_t>(slot);
                    }
                }
            }
            std::int32_t previousRow = NO_STOCK_ROW;
            for (const SequentialRowWitness & source : reference->witness)
            {
                const auto slot = static_cast<std::size_t>(source.row);
                if (source.row <= previousRow || slot >= rowCount)
                {
                    continue;
                }
                previousRow = source.row;
                if (!sameVariant(variants[slot], referenceVariants[slot]))
                {
                    adapting.push_back(&source);
                    continue;
                }
                SequentialRowWitness kept;
                kept.row = source.row;
                for (const SequentialWitnessStep & step : source.steps)
                {
                    if (!chargeFloor(1))
                    {
                        return ReplyStockStatus::LimitReached;
                    }
                    const std::int32_t claimedBy =
                        step.node >= 0 && static_cast<std::size_t>(step.node) < nodeCount
                            ? partialOwner[static_cast<std::size_t>(step.node)] : NO_STOCK_ROW;
                    if (!freeNode(step.node) || (claimedBy != NO_STOCK_ROW && claimedBy != source.row))
                    {
                        break;
                    }
                    if (!checkedAdd(kept.value, step.gain))
                    {
                        return ReplyStockStatus::ArithmeticFailure;
                    }
                    used[static_cast<std::size_t>(step.node)] = true;
                    kept.steps.push_back(step);
                }
                if (!releaseWorthless(kept.steps, kept.value) && !kept.steps.empty())
                {
                    chosen[slot] = std::move(kept);
                    reused[slot] = true;
                    ++counters.reusedRows;
                }
            }
        }
        // A changed row re-times its own reference nodes, which no other reference row holds.
        for (const SequentialRowWitness* source : adapting)
        {
            const auto slot = static_cast<std::size_t>(source->row);
            std::vector<std::int32_t> nodes;
            if (partialCaptureNode[slot] != NO_SEQUENTIAL_NODE)
            {
                nodes.push_back(partialCaptureNode[slot]);
            }
            for (const SequentialWitnessStep & step : source->steps)
            {
                if (step.node == partialCaptureNode[slot])
                {
                    continue;
                }
                const std::int32_t claimedBy =
                    step.node >= 0 && static_cast<std::size_t>(step.node) < nodeCount
                        ? partialOwner[static_cast<std::size_t>(step.node)] : NO_STOCK_ROW;
                if (claimedBy != NO_STOCK_ROW && claimedBy != source->row)
                {
                    continue;
                }
                nodes.push_back(step.node);
            }
            std::vector<SequentialDetail::WitnessStep> steps;
            if (!walk(nodes, instance.rows[slot], BlockedNode::Skip, steps))
            {
                return ReplyStockStatus::LimitReached;
            }
            keepChain(slot, steps, counters.adaptedRows);
        }
        for (std::size_t slot = 0; slot < rowCount; ++slot)
        {
            if (chosen[slot] || partialCaptureNode[slot] == NO_SEQUENTIAL_NODE)
            {
                continue;
            }
            std::vector<std::int32_t> nodes{partialCaptureNode[slot]};
            const std::optional<PricedRow> & pricedRow =
                variants[slot] == nullptr ? m_pricedDayRows[slot] : m_actions.at(*variants[slot]).priced;
            for (const std::int32_t node : pricedRow->chain)
            {
                if (node != partialCaptureNode[slot])
                {
                    nodes.push_back(node);
                }
            }
            std::vector<SequentialDetail::WitnessStep> steps;
            if (!walk(nodes, instance.rows[slot], BlockedNode::Skip, steps))
            {
                return ReplyStockStatus::LimitReached;
            }
            keepChain(slot, steps, counters.prefixRows);
        }
        for (std::size_t slot = 0; slot < rowCount; ++slot)
        {
            if (chosen[slot])
            {
                continue;
            }
            const SequentialRow & row = instance.rows[slot];
            const std::optional<PricedRow> & pricedRow =
                variants[slot] == nullptr ? m_pricedDayRows[slot] : m_actions.at(*variants[slot]).priced;
            std::vector<SequentialDetail::WitnessStep> steps;
            if (!walk(pricedRow->chain, row, BlockedNode::Stop, steps))
            {
                return ReplyStockStatus::LimitReached;
            }
            if (keepChain(slot, steps, counters.prefixRows))
            {
                continue;
            }
            if (!chargeFloor(nodeCount))
            {
                return ReplyStockStatus::LimitReached;
            }
            std::int32_t best = NO_SEQUENTIAL_NODE;
            for (std::int32_t node = 0; node < static_cast<std::int32_t>(nodeCount); ++node)
            {
                const MilliFunds weight = row.weight[static_cast<std::size_t>(node)];
                if (freeNode(node) && weight > 0 &&
                    (best == NO_SEQUENTIAL_NODE || weight > row.weight[static_cast<std::size_t>(best)]))
                {
                    best = node;
                }
            }
            if (best == NO_SEQUENTIAL_NODE)
            {
                ++counters.emptyRows;
                continue;
            }
            used[static_cast<std::size_t>(best)] = true;
            steps.push_back({best, row.ownedTurn[static_cast<std::size_t>(best)]});
            chosen[slot] = SequentialDetail::ownedWitness(instance, row, static_cast<std::int32_t>(slot), steps);
            ++counters.fallbackRows;
        }
        std::vector<SequentialRowWitness> rows;
        for (std::optional<SequentialRowWitness> & row : chosen)
        {
            if (row)
            {
                rows.push_back(std::move(*row));
            }
        }
        const ReplyStockStatus published = publishFloor(instance, rows, result);
        if (published == ReplyStockStatus::Valid)
        {
            polishFloor(key, instance, reused, result, blockedNodes);
        }
        return published;
    }

    // Changed rows go first so they reclaim their natural nodes before unchanged rows extend onto them.
    void ReplyStockContext::polishFloor(const ContinuationKey & key, const SequentialInstance & instance,
                                        const std::vector<bool> & reused, ReplyStockFloor & result,
                                        std::span<const std::uint8_t> blockedNodes)
    {
        const std::size_t rowCount = instance.rows.size();
        if (!prepareScratchForcedModel(key, blockedNodes) || m_scratchForcedModel.rowActors.size() != rowCount)
        {
            result.polish = ReplyStockFloorPolish::Rejected;
            return;
        }
        const MasterPlanPricingModel & model = m_scratchForcedModel;
        MasterPlanWitness start;
        start.rows.resize(rowCount);
        for (std::size_t slot = 0; slot < rowCount; ++slot)
        {
            start.rows[slot].row = static_cast<std::int32_t>(slot);
        }
        for (const SequentialRowWitness & row : result.witness)
        {
            start.rows[static_cast<std::size_t>(row.row)] = row;
        }
        for (const MasterPlanPricingActor & actor : model.actors)
        {
            start.candidateIndices.push_back(actor.candidates.front().candidateIndex);
        }
        std::vector<std::int32_t> order;
        for (const bool wasReused : {false, true})
        {
            for (std::size_t slot = 0; slot < rowCount; ++slot)
            {
                if (reused[slot] == wasReused)
                {
                    order.push_back(static_cast<std::int32_t>(slot));
                }
            }
        }
        const auto searchPass = rowSearchWork(rowCount, m_base->nodeColumns.size(), m_base->field.m_horizonTurns);
        const auto cap = searchPass ? masterWorkProduct(static_cast<std::size_t>(MASTER_PLAN_POLISH_PASSES),
                                                        static_cast<std::size_t>(*searchPass))
                                    : std::nullopt;
        const std::int64_t allowed = cap ? std::min(std::max(*cap, MIN_TUNE_BUILD_WORK), m_meter.balance()) : 0;
        RefinementLedger scratch;
        if (allowed <= 0 || !scratch.open(allowed))
        {
            result.polish = ReplyStockFloorPolish::LimitReached;
            return;
        }
        const MasterPlanPolishResult polished = polishMasterPlanWitness(model, start, order, allowed, scratch);
        if (!m_meter.consume(scratch.stats().granted, REPLY_FLOOR_WORK) ||
            polished.status == MasterPlanPricingStatus::LimitReached)
        {
            result.polish = ReplyStockFloorPolish::LimitReached;
            return;
        }
        ReplyStockFloor candidate;
        const ReplyStockStatus published = polished.status == MasterPlanPricingStatus::Valid ?
            publishFloor(instance, polished.witness.rows, candidate) : ReplyStockStatus::Invalid;
        if (published != ReplyStockStatus::Valid)
        {
            result.polish = published == ReplyStockStatus::LimitReached ? ReplyStockFloorPolish::LimitReached
                                                                         : ReplyStockFloorPolish::Rejected;
            return;
        }
        if (candidate.floor <= result.floor)
        {
            result.polish = ReplyStockFloorPolish::Unchanged;
            return;
        }
        for (std::size_t slot = 0; slot < rowCount; ++slot)
        {
            if (polished.witness.rows[slot].steps != start.rows[slot].steps)
            {
                ++result.counters.polishedRows;
            }
        }
        result.floor = candidate.floor;
        result.witness = std::move(candidate.witness);
        result.counters.steps = candidate.counters.steps;
        result.polish = ReplyStockFloorPolish::Improved;
    }

    ReplyStockStatus ReplyStockContext::publishFloor(const SequentialInstance & instance,
                                                     std::span<const SequentialRowWitness> source,
                                                     ReplyStockFloor & result)
    {
        std::vector<SequentialRowWitness> rows;
        MilliFunds value = 0;
        if (!compactWitness(source, rows, value))
        {
            return ReplyStockStatus::ArithmeticFailure;
        }
        const std::size_t steps = witnessSteps(rows);
        if (!chargeFloor(rows.size() + m_base->nodeColumns.size() + steps))
        {
            return ReplyStockStatus::LimitReached;
        }
        if (!replaySequentialWitness(instance, rows, value))
        {
            return ReplyStockStatus::ReplayRejected;
        }
        result.floor = value;
        result.witness = std::move(rows);
        result.counters.steps = static_cast<std::int64_t>(steps);
        return ReplyStockStatus::Valid;
    }

    bool ReplyStockContext::chargeFloor(std::size_t work)
    {
        return chargeMasterWork(m_meter, work, 1, REPLY_FLOOR_WORK);
    }

    std::optional<MasterPlanPricingModel> ReplyStockContext::forcedModel(const ContinuationKey & key,
                                                                         std::span<const std::uint8_t> blockedNodes) const
    {
        const bool hasBlocked = std::ranges::any_of(blockedNodes, [](std::uint8_t b) { return b != 0; });
        if (!hasBlocked)
        {
            return forcedPricingModel(m_base->field.m_horizonTurns, m_base->nodeColumns, m_classTables, m_base->dayRows,
                key,
                [&](const CanonicalPlanActionKey & action)
            {
                const auto found = m_actions.find(action);
                return found == m_actions.end() ? ForcedAction{} :
                    ForcedAction{&found->second.row, found->second.capturedNode};
            }, nullptr);
        }
        std::vector<PropertyStockColumn> deliverableColumns = m_base->nodeColumns;
        for (std::size_t n = 0; n < blockedNodes.size() && n < deliverableColumns.size(); ++n)
        {
            if (blockedNodes[n])
            {
                deliverableColumns[n].income = {0, 0};
            }
        }
        std::vector<SequentialRow> deliverableDayRows = m_base->dayRows;
        std::map<CanonicalPlanActionKey, SequentialRow> deliverableActionRows;
        for (const CanonicalPlanActionKey & action : key)
        {
            const auto found = m_actions.find(action);
            if (found != m_actions.end())
            {
                SequentialRow copy = found->second.row;
                for (std::size_t n = 0; n < blockedNodes.size() && n < deliverableColumns.size(); ++n)
                {
                    if (blockedNodes[n]) removeCapturedNode(copy, static_cast<std::int32_t>(n));
                }
                deliverableActionRows.emplace(action, std::move(copy));
            }
        }
        for (SequentialRow & row : deliverableDayRows)
        {
            for (std::size_t n = 0; n < blockedNodes.size() && n < deliverableColumns.size(); ++n)
            {
                if (blockedNodes[n]) removeCapturedNode(row, static_cast<std::int32_t>(n));
            }
        }
        return forcedPricingModel(m_base->field.m_horizonTurns, deliverableColumns, m_classTables, deliverableDayRows,
            key,
            [&](const CanonicalPlanActionKey & action)
        {
            const auto found = m_actions.find(action);
            const auto filtered = deliverableActionRows.find(action);
            return found == m_actions.end() || filtered == deliverableActionRows.end() ? ForcedAction{} :
                ForcedAction{&filtered->second, found->second.capturedNode};
        }, nullptr);
    }

    ReplyStockStatus ReplyStockContext::tuneLimits(const MasterPlanPricingModel & model, std::int32_t rounds,
                                                   ReplyStockTuneLimits & result)
    {
        const MasterFutureCatalog & catalog = model.catalog;
        const std::size_t nodes = catalog.columns.size();
        const auto turns = static_cast<std::size_t>(std::max(catalog.horizon, 1));
        const std::size_t transitionTurns = turns - 1;
        RefinementLedger probe;
        const std::vector<MilliFunds> zeroPrices(nodes, 0);
        if (rounds <= 0 || !probe.open(std::numeric_limits<std::int64_t>::max()))
        {
            return ReplyStockStatus::Invalid;
        }
        const MasterPlanPricingStatus probed = priceMasterPlan(model, zeroPrices, probe).status;
        if (!m_meter.consume(probe.stats().granted, REPLY_STOCK_WORK))
        {
            return ReplyStockStatus::LimitReached;
        }
        if (probed != MasterPlanPricingStatus::Valid)
        {
            return replyStatusOf(probed);
        }
        // The probe ran at one price vector; every row chain may reach the horizon at another.
        const auto chains = masterWorkProduct(catalog.dayRows.size() + catalog.actions.size(), turns);
        const auto evaluation = chains ?
            addWork(probe.stats().granted, addWork(*chains, masterWorkProduct(nodes, PRICE_STEP_TERMS_PER_NODE))) :
            std::nullopt;
        const auto squared = masterWorkProduct(nodes, nodes);
        const auto transitions = squared ? masterWorkProduct(static_cast<std::size_t>(*squared), transitionTurns)
                                         : std::nullopt;
        const auto cells = masterWorkProduct(nodes, turns);
        const auto table = cells ? addWork(*cells + 1, transitions) : std::nullopt;
        const auto tables = table ? masterWorkProduct(catalog.classes.size(), static_cast<std::size_t>(*table))
                                  : std::nullopt;
        const auto searchPass = rowSearchWork(catalog.dayRows.size(), nodes, catalog.horizon);
        const auto search = searchPass ? masterWorkProduct(WITNESS_SEARCH_PASSES, static_cast<std::size_t>(*searchPass))
                                       : std::nullopt;
        const auto summed = tables ? addWork(*tables, search) : std::nullopt;
        const auto build = summed ? std::optional(std::max(*summed, MIN_TUNE_BUILD_WORK)) : std::nullopt;
        const auto interval = static_cast<std::size_t>(MASTER_PLAN_WITNESS_INTERVAL);
        const std::size_t considerations = (static_cast<std::size_t>(rounds) + interval - 1) / interval + 1;
        const auto builds = masterWorkProduct(WITNESS_BUILDS_PER_CONSIDERATION, considerations);
        if (!evaluation || !build || !builds)
        {
            return ReplyStockStatus::ArithmeticFailure;
        }
        const auto pricing =
            masterWorkProduct(static_cast<std::size_t>(*evaluation), static_cast<std::size_t>(rounds) + 1);
        const auto witness = masterWorkProduct(static_cast<std::size_t>(*build), static_cast<std::size_t>(*builds));
        // The tuning prepares its catalog once; a prepared round never costs more than a full evaluation at the same prices.
        const auto preparation = masterFuturePreparationWork(catalog);
        const auto priced = pricing ? addWork(*pricing, witness) : std::nullopt;
        const auto maximum = priced && preparation ? addWork(*preparation, priced) : std::nullopt;
        if (!maximum)
        {
            return ReplyStockStatus::ArithmeticFailure;
        }
        result.preparationWork = *preparation;
        result.evaluationWork = *evaluation;
        result.pricingWork = *pricing;
        result.buildWork = *build;
        result.builds = *builds;
        result.limits = MasterPlanPricingLimits{rounds, *maximum, *build};
        return ReplyStockStatus::Valid;
    }

    ReplyStockStatus ReplyStockContext::tuneKey(const ContinuationKey & key, std::int32_t rounds,
                                                const ReplyStockFloor * reference, ReplyStockTune & result)
    {
        ReplyStockCounters counters;
        const ReplyStockStatus extended =
            rounds <= 0 || result.targetGap < 0 ? ReplyStockStatus::Invalid : extend(key, counters);
        if (extended != ReplyStockStatus::Valid)
        {
            return extended;
        }
        // The key's own floor at the seed prices lets the tuner stop early and, as the reference, bounds the result.
        std::optional<ReplyStockFloor> seeded;
        if (result.targetGap > 0 && result.start == ReplyStockTuneStart::InstalledPrices)
        {
            seeded = floor(key, reference);
            if (seeded->status != ReplyStockStatus::Valid)
            {
                seeded.reset();
            }
        }
        const ReplyStockFloor * verification = seeded ? &*seeded : reference;
        const std::optional<MasterPlanPricingModel> model = forcedModel(key);
        if (!model)
        {
            return ReplyStockStatus::Invalid;
        }
        const ReplyStockStatus limited = tuneLimits(*model, rounds, result.limits);
        if (limited != ReplyStockStatus::Valid)
        {
            return limited;
        }
        result.limits.limits.targetGap = result.targetGap;
        if (seeded)
        {
            result.limits.limits.knownFloor = seeded->floor;
        }
        RefinementLedger ledger;
        if (!ledger.open(result.limits.limits.maximumWork))
        {
            return ReplyStockStatus::ArithmeticFailure;
        }
        const std::span<const MilliFunds> seed =
            result.start == ReplyStockTuneStart::InstalledPrices ? std::span<const MilliFunds>(m_prices) :
                                                                   std::span<const MilliFunds>();
        const MasterPlanPricingResult tuned = tuneMasterPlanPrices(*model, result.limits.limits, ledger, {}, seed);
        result.tunerStatus = tuned.status;
        result.rounds = tuned.rounds;
        result.stoppedOnTarget = tuned.stoppedOnTarget;
        result.tunerWork = ledger.stats().granted;
        result.tunerPricingWork = tuned.pricingWork;
        result.tunerPreparationWork = tuned.preparationWork;
        result.tunerWitnessWork = tuned.witnessWork;
        result.witnessStats = tuned.witnessStats;
        if (!m_meter.consume(result.tunerWork, REPLY_STOCK_WORK))
        {
            return ReplyStockStatus::LimitReached;
        }
        if (dualFailure(tuned.status))
        {
            return replyStatusOf(tuned.status);
        }
        // Only an evaluated round leaves prices, and an empty vector is correct for a field without stock nodes.
        if (tuned.rounds <= 0 || tuned.prices.size() != m_base->nodeColumns.size())
        {
            return ReplyStockStatus::LimitReached;
        }
        const ReplyStockPriceInstall installed = installPrices(tuned.prices);
        if (installed.status != ReplyStockStatus::Valid)
        {
            return installed.status;
        }
        const ReplyStockCeiling checked = ceiling(key);
        if (checked.status != ReplyStockStatus::Valid)
        {
            return checked.status;
        }
        result.ceiling = checked.ceiling;
        result.floor = floor(key, verification);
        if (seeded)
        {
            // The seed floor pins the result from below, but the caller's reference alone can replay higher.
            ReplyStockFloor callers = floor(key, reference);
            if (callers.status == ReplyStockStatus::Valid &&
                (result.floor.status != ReplyStockStatus::Valid || callers.floor > result.floor.floor))
            {
                result.floor = std::move(callers);
            }
        }
        if (result.floor.status != ReplyStockStatus::Valid)
        {
            return result.floor.status;
        }
        result.floorSource = ReplyStockFloorSource::Prefix;
        SequentialInstance instance;
        ReplyStockFloor tunerFloor;
        tunerFloor.key = key;
        tunerFloor.priceVersion = m_priceVersion;
        if (tuned.witness.valid && keyInstance(key, instance) == ReplyStockStatus::Valid &&
            publishFloor(instance, tuned.witness.rows, tunerFloor) == ReplyStockStatus::Valid &&
            tunerFloor.floor >= result.floor.floor)
        {
            tunerFloor.status = ReplyStockStatus::Valid;
            result.floor = std::move(tunerFloor);
            result.floorSource = ReplyStockFloorSource::Tuner;
        }
        return result.floor.floor > result.ceiling ? ReplyStockStatus::Inverted : ReplyStockStatus::Valid;
    }

    ReplyStockStatus ReplyStockContext::rowUpper(const SequentialRow & row, std::optional<PricedRow> & cached,
                                                 ReplyStockCounters & counters)
    {
        if (cached)
        {
            ++counters.rowHits;
            return ReplyStockStatus::Valid;
        }
        const ReplyStockStatus priced = priceClass(row.classIndex, counters);
        if (priced != ReplyStockStatus::Valid)
        {
            return priced;
        }
        MasterFutureRowPrice price;
        const MasterFutureStatus status = MasterFutureDetail::priceMasterFutureRow(row, m_classTables,
            m_pricedClasses, m_base->field.m_horizonTurns, m_prices, m_meter, REPLY_STOCK_WORK, price);
        if (status != MasterFutureStatus::Valid)
        {
            return replyStatusOf(status);
        }
        cached = PricedRow{price.upper, std::move(price.nodes)};
        ++counters.rowScans;
        return ReplyStockStatus::Valid;
    }

    ReplyStockStatus ReplyStockContext::priceClass(std::int32_t classIndex, ReplyStockCounters & counters)
    {
        if (classIndex < 0 || static_cast<std::size_t>(classIndex) >= m_classTables.size())
        {
            return ReplyStockStatus::Invalid;
        }
        const auto slot = static_cast<std::size_t>(classIndex);
        if (m_classPriced[slot])
        {
            ++counters.tableHits;
            return ReplyStockStatus::Valid;
        }
        // The share of priceMasterFuture's per-pricing tariff that each class adds.
        if (!chargeMasterWork(m_meter, 1, 1, REPLY_STOCK_WORK))
        {
            return ReplyStockStatus::LimitReached;
        }
        const MasterFutureStatus status = MasterFutureDetail::priceMasterFutureClass(m_classTables[slot],
            m_base->nodeColumns, m_base->field.m_horizonTurns, m_prices, m_meter, REPLY_STOCK_WORK,
            m_pricedClasses[slot]);
        if (status != MasterFutureStatus::Valid)
        {
            return replyStatusOf(status);
        }
        m_classPriced[slot] = true;
        ++counters.classTablesPriced;
        return ReplyStockStatus::Valid;
    }

    std::int32_t ReplyStockContext::enemyClaimedNeutralTurn(std::size_t node,
                                                            std::span<const std::int32_t> killedEnemyKnowledge) const
    {
        constexpr std::int32_t UNCLAIMED = std::numeric_limits<std::int32_t>::max();
        if (!valid() || node >= m_base->nodeSlots.size() || node >= m_base->nodeColumns.size() ||
            m_base->nodeColumns[node].ownerBefore != OwnerSign::Neutral)
        {
            return UNCLAIMED;
        }
        const std::int32_t slot = m_base->nodeSlots[node];
        const std::size_t colCount = m_base->field.m_theirs.columns.size();
        const std::size_t rowCount = m_base->field.m_theirs.rows.size();
        if (slot < 0 || static_cast<std::size_t>(slot) >= colCount || rowCount == 0 ||
            m_base->baseClaimedEnemyTurn.size() < colCount)
        {
            return UNCLAIMED;
        }
        const auto colSlot = static_cast<std::size_t>(slot);
        std::int32_t enemyTurn = m_base->baseClaimedEnemyTurn[colSlot];
        if (!killedEnemyKnowledge.empty())
        {
            std::vector<std::uint8_t> enemyUsed(rowCount, 0);
            std::size_t aliveRows = rowCount;
            for (const std::int32_t ki : killedEnemyKnowledge)
            {
                if (ki >= 0 && static_cast<std::size_t>(ki) < m_base->enemyRowByKnowledge.size())
                {
                    const std::int32_t r = m_base->enemyRowByKnowledge[static_cast<std::size_t>(ki)];
                    if (r != NO_STOCK_ROW && enemyUsed[static_cast<std::size_t>(r)] == 0)
                    {
                        enemyUsed[static_cast<std::size_t>(r)] = 1;
                        --aliveRows;
                    }
                }
            }
            if (aliveRows < rowCount)
            {
                enemyTurn = UNCLAIMED;
                if (aliveRows > 0)
                {
                    std::vector<std::uint8_t> colClaimed(colCount, 0);
                    std::size_t matched = 0;
                    for (const EnemyClaim & claim : m_base->allEnemyClaims)
                    {
                        if (enemyUsed[claim.row] != 0 || colClaimed[claim.col] != 0)
                        {
                            continue;
                        }
                        enemyUsed[claim.row] = 1;
                        colClaimed[claim.col] = 1;
                        if (claim.col == colSlot)
                        {
                            enemyTurn = claim.turns;
                            break;
                        }
                        if (++matched == aliveRows)
                        {
                            break;
                        }
                    }
                }
            }
        }
        return enemyTurn;
    }

    bool ReplyStockContext::enemyClaimsNeutralBeforeUs(std::size_t node,
                                                       std::span<const std::int32_t> killedEnemyKnowledge) const
    {
        if (!valid() || node >= m_base->minOurDayTurn.size())
        {
            return false;
        }
        const std::int32_t minOurTurn = m_base->minOurDayTurn[node];
        if (minOurTurn <= 1)
        {
            return false;
        }
        const std::int32_t enemyTurn = enemyClaimedNeutralTurn(node, killedEnemyKnowledge);
        return enemyTurn < std::numeric_limits<std::int32_t>::max() && enemyTurn < minOurTurn;
    }

    MilliFunds ReplyStockContext::futureFactorySpawnGain(const ContinuationKey & key, const ReplyStockFloor & floor,
                                                         std::span<const PropertyFacts> properties,
                                                         std::int32_t observerId,
                                                         std::span<const std::uint8_t> blockedNodes) const
    {
        if (!valid() || floor.status != ReplyStockStatus::Valid ||
            m_base->nodeSlots.empty() || m_classTables.empty())
        {
            return 0;
        }
        const std::int32_t horizon = m_base->field.m_horizonTurns;
        if (horizon <= 2)
        {
            return 0;
        }
        const auto isBlocked = [&](std::size_t n) {
            return n < blockedNodes.size() && blockedNodes[n] != 0;
        };
        std::vector<std::int32_t> capturableFactories;
        for (const PropertyFacts & prop : properties)
        {
            if (!prop.capturable || !prop.canProduce || prop.ownerId == observerId || !prop.canProduceCapper)
            {
                continue;
            }
            const std::int32_t slot = m_base->field.columnSlotAt({prop.x, prop.y});
            if (slot == NO_STOCK_COLUMN || static_cast<std::size_t>(slot) >= m_base->nodeOfSlot.size())
            {
                continue;
            }
            const std::int32_t node = m_base->nodeOfSlot[static_cast<std::size_t>(slot)];
            if (node != NO_SEQUENTIAL_NODE)
            {
                const auto n = static_cast<std::size_t>(node);
                if (!isBlocked(n) &&
                    (m_base->nodeColumns[n].ownerBefore == OwnerSign::Neutral ||
                     m_base->nodeColumns[n].ownerBefore == OwnerSign::Enemy))
                {
                    capturableFactories.push_back(node);
                }
            }
        }
        if (capturableFactories.empty())
        {
            return 0;
        }
        std::vector<bool> capturedNodes;
        std::vector<bool> acting;
        if (claimKey(key, capturedNodes, acting, blockedNodes) != ReplyStockStatus::Valid)
        {
            return 0;
        }
        const std::size_t rowCount = m_base->dayRows.size();
        std::vector<const SequentialRow*> rowPtrs(rowCount, nullptr);
        for (std::size_t r = 0; r < rowCount; ++r)
        {
            rowPtrs[r] = &m_base->dayRows[r];
        }
        for (const CanonicalPlanActionKey & action : key)
        {
            rowPtrs[static_cast<std::size_t>(action.row())] = &m_actions.at(action).row;
        }
        // Pick full-rate capper class so wounded slow cappers never poison freshly spawned factory cappers.
        std::int32_t baseClass = NO_SEQUENTIAL_CLASS;
        for (std::size_t c = 0; c < m_classKeys.size(); ++c)
        {
            if (m_classKeys[c].movementPoints <= 0 || m_classKeys[c].ratePerTurn <= 0)
            {
                continue;
            }
            if (baseClass == NO_SEQUENTIAL_CLASS)
            {
                baseClass = static_cast<std::int32_t>(c);
                continue;
            }
            const auto & curBest = m_classKeys[static_cast<std::size_t>(baseClass)];
            if (m_classKeys[c].ratePerTurn > curBest.ratePerTurn ||
                (m_classKeys[c].ratePerTurn == curBest.ratePerTurn &&
                 m_classKeys[c].movementPoints < curBest.movementPoints))
            {
                baseClass = static_cast<std::int32_t>(c);
            }
        }
        if (baseClass == NO_SEQUENTIAL_CLASS)
        {
            return 0;
        }
        const SequentialClassTable & table = m_classTables[static_cast<std::size_t>(baseClass)];
        const std::size_t nodeCount = m_base->nodeColumns.size();
        std::vector<std::int32_t> claimedTurn(nodeCount, horizon);
        for (std::size_t n = 0; n < nodeCount; ++n)
        {
            // Blocked nodes are marked in capturedNodes by claimKey; never treat them as Turn-0 captured.
            if (capturedNodes[n] && !isBlocked(n))
            {
                claimedTurn[n] = 0;
            }
        }
        for (const SequentialRowWitness & row : floor.witness)
        {
            for (const SequentialWitnessStep & step : row.steps)
            {
                if (step.node >= 0 && static_cast<std::size_t>(step.node) < nodeCount &&
                    step.turn >= 0 && step.turn < claimedTurn[static_cast<std::size_t>(step.node)])
                {
                    claimedTurn[static_cast<std::size_t>(step.node)] = step.turn;
                }
            }
        }
        // Track rows committed to a partial capture on another tile so they do not double-count reaching a factory.
        std::vector<std::int32_t> partialCaptureNode(rowCount, NO_SEQUENTIAL_NODE);
        std::vector<std::uint8_t> rowInKey(rowCount, 0);
        for (const CanonicalPlanActionKey & action : key)
        {
            const auto rIdx = static_cast<std::size_t>(action.row());
            if (rIdx < rowCount)
            {
                rowInKey[rIdx] = 1;
            }
            if (!action.captures() || action.destroyed())
            {
                continue;
            }
            const auto it = m_actions.find(action);
            if (it == m_actions.end() || it->second.capturedNode != NO_SEQUENTIAL_NODE)
            {
                continue;
            }
            const std::int32_t slot = m_base->field.columnSlotAt({action.x(), action.y()});
            if (slot == NO_STOCK_COLUMN || static_cast<std::size_t>(slot) >= m_base->nodeOfSlot.size())
            {
                continue;
            }
            const std::int32_t node = m_base->nodeOfSlot[static_cast<std::size_t>(slot)];
            if (node != NO_SEQUENTIAL_NODE)
            {
                partialCaptureNode[rIdx] = node;
            }
        }
        // Preserve already-moved mid-turn cappers' in-progress partial captures absent from key.
        for (std::size_t r = 0; r < rowCount && r < m_base->field.m_ours.rows.size(); ++r)
        {
            if (rowInKey[r] != 0)
            {
                continue;
            }
            const PropertyStockRow & row = m_base->field.m_ours.rows[r];
            const std::int32_t slot = m_base->field.columnSlotAt(row.tile);
            if (slot == NO_STOCK_COLUMN || static_cast<std::size_t>(slot) >= m_base->nodeOfSlot.size())
            {
                continue;
            }
            const std::int32_t node = m_base->nodeOfSlot[static_cast<std::size_t>(slot)];
            if (node != NO_SEQUENTIAL_NODE && !capturedNodes[static_cast<std::size_t>(node)] &&
                m_base->field.carriedFor(row, slot) > 0)
            {
                partialCaptureNode[r] = node;
            }
        }
        std::vector<std::pair<std::int32_t, std::int32_t>> activeFactories;
        for (const std::int32_t fNode : capturableFactories)
        {
            const auto fIdx = static_cast<std::size_t>(fNode);
            std::int32_t tc = claimedTurn[fIdx];
            const bool fBlocked = isBlocked(fIdx);
            for (std::size_t r = 0; r < rowCount; ++r)
            {
                const std::int32_t partial = partialCaptureNode[r];
                std::int32_t direct = fBlocked ? NO_CAPTURE_TURNS : rowPtrs[r]->ownedTurn[fIdx];
                if (partial != NO_SEQUENTIAL_NODE && partial != fNode)
                {
                    const auto pIdx = static_cast<std::size_t>(partial);
                    const std::int32_t finishPartial = isBlocked(pIdx) ? NO_CAPTURE_TURNS : rowPtrs[r]->ownedTurn[pIdx];
                    const auto rClassIdx = static_cast<std::size_t>(rowPtrs[r]->classIndex);
                    const auto & rTable = rClassIdx < m_classTables.size() ? m_classTables[rClassIdx] : table;
                    direct = finishPartial != NO_CAPTURE_TURNS
                        ? rTable.continuationOwnedTurn(partial, finishPartial, fNode)
                        : NO_CAPTURE_TURNS;
                }
                if (direct != NO_CAPTURE_TURNS && direct < tc)
                {
                    tc = direct;
                }
            }
            if (tc < horizon - 1)
            {
                activeFactories.emplace_back(tc, fNode);
            }
        }
        if (activeFactories.empty())
        {
            return 0;
        }
        std::sort(activeFactories.begin(), activeFactories.end());
        MilliFunds totalGain = 0;
        for (const auto & [tc, fNode] : activeFactories)
        {
            for (std::int32_t buildTurn = tc + 1; buildTurn < horizon - 1; ++buildTurn)
            {
                std::int32_t curNode = fNode;
                std::int32_t curTurn = buildTurn;
                bool expanded = false;
                for (;;)
                {
                    std::int32_t bestNode = NO_SEQUENTIAL_NODE;
                    std::int32_t bestTurn = horizon;
                    MilliFunds bestGain = 0;
                    for (std::size_t p = 0; p < nodeCount; ++p)
                    {
                        const std::int32_t pNode = static_cast<std::int32_t>(p);
                        if (pNode == curNode || pNode == fNode || isBlocked(p) ||
                            m_base->nodeColumns[p].ownerBefore == OwnerSign::Ours)
                        {
                            continue;
                        }
                        const std::int32_t nextTurn = table.continuationOwnedTurn(curNode, curTurn, pNode);
                        if (nextTurn == NO_CAPTURE_TURNS || nextTurn >= claimedTurn[p])
                        {
                            continue;
                        }
                        const MilliFunds afterVal = columnStreamValue(m_base->nodeColumns[p], nextTurn, horizon);
                        const MilliFunds beforeVal = claimedTurn[p] < horizon
                            ? columnStreamValue(m_base->nodeColumns[p], claimedTurn[p], horizon)
                            : 0;
                        const MilliFunds gain = afterVal - beforeVal;
                        if (gain > bestGain || (gain == bestGain && gain > 0 && nextTurn < bestTurn))
                        {
                            bestGain = gain;
                            bestNode = pNode;
                            bestTurn = nextTurn;
                        }
                    }
                    if (bestNode == NO_SEQUENTIAL_NODE || bestGain <= 0)
                    {
                        break;
                    }
                    expanded = true;
                    if (!checkedAdd(totalGain, bestGain))
                    {
                        return totalGain;
                    }
                    claimedTurn[static_cast<std::size_t>(bestNode)] = bestTurn;
                    curNode = bestNode;
                    curTurn = bestTurn;
                }
                if (!expanded)
                {
                    break;
                }
            }
        }
        return totalGain;
    }
}
