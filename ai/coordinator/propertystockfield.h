#pragma once

#include <cstdint>
#include <limits>
#include <map>
#include <span>
#include <unordered_map>
#include <vector>

#include "ai/coordinator/coordinatorcommon.h"
#include "ai/coordinator/mobilityfield.h"
#include "ai/coordinator/propertystock.h"
#include "ai/coordinator/propertystocksequential.h"

class GameMap;

namespace Coordinator
{
    class BattlefieldKnowledge;
    class MobilityFieldCache;

    constexpr std::int32_t NO_PROPERTY_INDEX = -1;

    enum class ActorSurvival : std::int8_t
    {
        Alive,
        Destroyed,
    };

    constexpr std::int32_t replyCaptureRate(std::int32_t originalRate, std::int32_t stepsLost, bool destroyed,
                                            std::int32_t originalHpSteps = 0)
    {
        if (destroyed || originalRate <= 0)
        {
            return 0;
        }
        if (stepsLost <= 0)
        {
            return originalRate;
        }
        const std::int32_t origHp = originalHpSteps > 0
            ? originalHpSteps
            : (originalRate > UNIT_HP_STEPS ? UNIT_HP_STEPS : originalRate);
        const std::int32_t remHp = origHp > stepsLost ? origHp - stepsLost : 0;
        if (remHp <= 0)
        {
            return 0;
        }
        if (originalRate == origHp)
        {
            return remHp;
        }
        // Scale proportionally with remaining HP (matches native hp + CO capture bonus(hp), e.g. Sami 15 -> 9 at 6 HP).
        return static_cast<std::int32_t>((static_cast<std::int64_t>(originalRate) * remHp) / origHp);
    }

    struct PropertyStockActor
    {
        std::int32_t knowledgeIndex{NO_UNIT};
        TilePoint tile{INVALID_TILE};
        std::int32_t movementPoints{0};
        std::int32_t carriedCapturePoints{0};
        ActorSurvival survival{ActorSurvival::Alive};
        std::int32_t stepsLost{0};
        bool destroyed{false};
        bool delayed{false};

        std::int32_t effectiveCaptureRate(std::int32_t originalRate) const
        {
            return replyCaptureRate(originalRate, stepsLost, destroyed);
        }
    };

    struct PropertyStockOutcome
    {
        std::int32_t capturedColumn{NO_STOCK_COLUMN};
        std::int32_t destroyedKnowledgeIndex{NO_UNIT};
    };

    struct PlanRowAction
    {
        std::int32_t row{NO_STOCK_ROW};
        TilePoint destination{INVALID_TILE};
        bool captures{false};
        std::int32_t stepsLost{0};
        bool destroyed{false};
        bool delayed{false};
    };

    inline constexpr std::int32_t UNREACHABLE_ARRIVAL_ACTIVATIONS = std::numeric_limits<std::int32_t>::max();

    inline ArrivalFacts planRowArrival(const PropertyStockActor & mover, std::int32_t originalRate,
                                       const TilePoint & columnTile, std::int32_t arrivalActivations)
    {
        const std::int32_t effectiveActivations =
            (mover.delayed && arrivalActivations >= 0 && arrivalActivations < UNREACHABLE_ARRIVAL_ACTIVATIONS)
                ? (arrivalActivations + 1)
                : arrivalActivations;
        return ArrivalFacts{
            .arrivalActivations = effectiveActivations,
            .carriedPoints = columnTile == mover.tile ? mover.carriedCapturePoints : 0,
            .ratePerTurn = mover.effectiveCaptureRate(originalRate),
        };
    }

    inline PropertyStockActor planRowMover(const PropertyStockRow & row, const PlanRowAction & action,
                                           std::int32_t carried, bool onColumn)
    {
        return PropertyStockActor{
            .knowledgeIndex = row.knowledgeIndex,
            .tile = action.destination,
            .movementPoints = row.movementPoints,
            .carriedCapturePoints = onColumn ? carried + (action.captures ? row.captureRate : 0) : 0,
            .survival = action.destroyed ? ActorSurvival::Destroyed : ActorSurvival::Alive,
            .stepsLost = action.stepsLost,
            .destroyed = action.destroyed,
            .delayed = action.delayed,
        };
    }

    // Only rows of candidate actions in a retained future catalog prepare a later list.
    enum class LaterListPreparation : std::int8_t
    {
        Skip,
        Prepare,
    };

    struct JointStockDecomposition
    {
        std::vector<std::int32_t> capturedColumns;
        MilliFunds ownedBaseline{0};
        MilliFunds ownershipFlipSwingTotal{0};
        MilliFunds ourOpenOptimum{0};
        MilliFunds jointEnemyOptimum{0};
        MilliFunds stockAbsolute{0};
    };

    class PropertyStockField
    {
    public:
        MilliFunds originStock() const
        {
            return m_originStock;
        }

        MilliFunds ourOptimum() const
        {
            return m_ourOptimum;
        }

        MilliFunds enemyOptimum() const
        {
            return m_enemyOptimum;
        }

        bool actionCompletesCapture(const PlanRowAction & action) const
        {
            std::int32_t capturedColumn = NO_STOCK_COLUMN;
            actionMover(action, capturedColumn);
            return capturedColumn != NO_STOCK_COLUMN;
        }

        MilliFunds destinationStock(const PropertyStockActor & actor, const PropertyStockOutcome & outcome);
        MilliFunds jointStock(std::span<const PlanRowAction> actions);
        JointStockDecomposition jointStockDecomposition(
            std::span<const PlanRowAction> actions);
        MilliFunds enemyStockLoss(std::span<const std::int32_t> removedEnemyKnowledgeIndices);
        MilliFunds enemyStockValue(std::span<const std::int32_t> removedEnemyKnowledgeIndices,
                                   std::span<const std::uint8_t> enemyBlockedCols,
                                   bool excludeOurOwnedCols) const;
        std::size_t columnCount() const
        {
            return m_ours.columns.size();
        }
        MilliFunds stockCeiling() const;

        std::int32_t propertyIndexAt(const TilePoint & tile) const;
        std::int32_t columnSlotAt(const TilePoint & tile) const;
        std::int32_t ourRowOf(std::int32_t knowledgeIndex) const;
        std::int32_t enemyRowOf(std::int32_t knowledgeIndex) const;

        std::int32_t horizonTurns() const
        {
            return m_horizonTurns;
        }

        std::int32_t capturePointsToCapture() const
        {
            return m_capturePointsToCapture;
        }

        // The observer instance's column at a slot from columnSlotAt.
        const PropertyStockColumn & ourColumn(std::int32_t slot) const
        {
            return m_ours.columns[static_cast<std::size_t>(slot)];
        }

        // The enemy instance's mirrored column at a slot from columnSlotAt.
        const PropertyStockColumn & enemyColumn(std::int32_t slot) const
        {
            return m_theirs.columns[static_cast<std::size_t>(slot)];
        }

        MilliFunds enemyWeight(std::int32_t row, std::int32_t slot) const
        {
            return m_theirs.weights[static_cast<std::size_t>(row) * m_theirs.columns.size() + static_cast<std::size_t>(slot)];
        }

        MilliFunds diagnosticOpenOptimum(std::span<const PlanRowAction> actions, std::vector<std::int32_t>* pColumnOfRow)
        {
            return ourOpenOptimum(jointActionFacts(actions), pColumnOfRow);
        }

        friend PropertyStockField buildPropertyStockField(GameMap & map, const BattlefieldKnowledge & knowledge,
                                                          std::span<const PropertyFacts> properties,
                                                          MobilityFieldCache & mobility, std::int32_t horizonTurns);
        friend struct PropertyStockDiagnosticFixture;
        friend struct CaptureDangerAuditView;
        friend class JointPlanStockValuer;
        friend class MasterAssignmentStockContext;
        friend class ReplyStockContext;

    private:
        static std::int32_t tileSlot(std::int32_t width, std::int32_t height, std::int32_t x, std::int32_t y);

        struct JointActionFacts
        {
            std::vector<std::int32_t> capturedColumns;
            std::vector<std::int32_t> moverRows;
            std::vector<PropertyStockActor> movers;
        };

        struct ArrivalVectors
        {
            std::vector<std::int32_t> activations;
            std::vector<std::int32_t> spent;
        };

        struct ArrivalKey
        {
            std::int32_t gridIdentity{NO_STOCK_ROW};
            std::int32_t movementPoints{0};
            std::int32_t x{0};
            std::int32_t y{0};

            friend constexpr auto operator<=>(const ArrivalKey &, const ArrivalKey &) = default;
        };

        struct ArrivalKeyHash
        {
            std::size_t operator()(const ArrivalKey & k) const noexcept
            {
                std::size_t h = hashCombine(0, static_cast<std::size_t>(k.gridIdentity));
                h = hashCombine(h, static_cast<std::size_t>(k.movementPoints));
                h = hashCombine(h, static_cast<std::size_t>(k.x));
                return hashCombine(h, static_cast<std::size_t>(k.y));
            }
        };

        struct MarginalKey
        {
            std::int32_t row{NO_STOCK_ROW};
            std::int32_t excludedColumn{NO_STOCK_COLUMN};

            friend constexpr auto operator<=>(const MarginalKey &, const MarginalKey &) = default;
        };

        struct MarginalKeyHash
        {
            std::size_t operator()(const MarginalKey & k) const noexcept
            {
                const std::size_t h = hashCombine(0, static_cast<std::size_t>(k.row));
                return hashCombine(h, static_cast<std::size_t>(k.excludedColumn));
            }
        };

        struct RemovedRowsHash
        {
            std::size_t operator()(const std::vector<std::int32_t> & rows) const noexcept
            {
                std::size_t h = hashCombine(0, rows.size());
                for (const std::int32_t r : rows)
                {
                    h = hashCombine(h, static_cast<std::size_t>(r));
                }
                return h;
            }
        };

        const ArrivalVectors & arrivalsFrom(std::int32_t gridIdentity, std::int32_t movementPoints,
                                            const TilePoint & tile);
        const ArrivalVectors & rawArrivalsFrom(std::int32_t gridIdentity, std::int32_t movementPoints,
                                               const TilePoint & tile);
        static ArrivalVectors readArrivalsFrom(const ActivationField & reach,
                                               std::span<const TilePoint> columnTiles,
                                               std::int32_t readLimit);
        ArrivalVectors readArrivals(std::int32_t readLimit) const;
        void prepareLaterList(const PropertyStockRow & row, const PropertyStockActor & mover,
                              std::span<const std::int32_t> nodeSlots, SequentialLaterList & later);
        PropertyStockActor actionMover(const PlanRowAction & action, std::int32_t & capturedColumn) const;
        JointActionFacts jointActionFacts(std::span<const PlanRowAction> actions) const;
        MilliFunds ourOpenOptimum(const JointActionFacts & facts, std::vector<std::int32_t>* pColumnOfRow = nullptr);
        const MarginalTable & marginalFor(std::int32_t row, std::int32_t excludedColumn);
        MilliFunds enemyOptimumWithout(std::int32_t removedRow);
        MilliFunds ourPositionalStock(const PropertyStockActor & actor, const PropertyStockOutcome & outcome);
        std::vector<MilliFunds> actingWeights(std::int32_t row, const PropertyStockActor & actor);
        std::vector<MilliFunds> rowWeights(const PropertyStockInstance & instance,
                                           std::span<const std::int32_t> arrivals,
                                           const PropertyStockRow & row) const;
        std::int32_t carriedFor(const PropertyStockRow & row, std::int32_t slot) const;
        void buildRowKnowledgeIndices();

        std::int32_t m_horizonTurns{0};
        std::int32_t m_width{0};
        std::int32_t m_height{0};
        std::int32_t m_capturePointsToCapture{0};
        MilliFunds m_ownedBaseline{0};
        MilliFunds m_originStock{0};
        MilliFunds m_ourOptimum{0};
        MilliFunds m_enemyOptimum{0};
        PropertyStockInstance m_ours;
        PropertyStockInstance m_theirs;
        std::vector<std::int32_t> m_columnAtTile;
        std::vector<std::int32_t> m_propertyAtTile;
        std::vector<TilePoint> m_columnTiles;
        std::vector<std::int32_t> m_columnCapturer;
        std::vector<std::int32_t> m_columnCapturePoints;
        std::vector<std::int32_t> m_enemyArrivals;
        std::vector<MobilityCostGrid> m_grids;
        ActivationField m_reach;
        AssignmentSolver m_scratchSolver;
        AssignmentSolver m_enemyScratchSolver;
        std::vector<std::int32_t> m_ourRowByKnowledge;
        std::size_t m_ourRowIndexCount{0};
        std::vector<std::int32_t> m_enemyRowByKnowledge;
        std::size_t m_enemyRowIndexCount{0};
        std::unordered_map<ArrivalKey, ArrivalVectors, ArrivalKeyHash> m_arrivals;
        // Kept apart from m_arrivals so a raw request never answers a clipped one, nor the reverse.
        std::unordered_map<ArrivalKey, ArrivalVectors, ArrivalKeyHash> m_rawArrivals;
        std::unordered_map<MarginalKey, MarginalTable, MarginalKeyHash> m_marginals;
        std::unordered_map<std::int32_t, MilliFunds> m_enemyOptimaWithoutRow;
        std::unordered_map<std::uint64_t, MilliFunds> m_enemyLossByMask;
        std::unordered_map<std::vector<std::int32_t>, MilliFunds, RemovedRowsHash> m_enemyLossByRows;
    };
}
