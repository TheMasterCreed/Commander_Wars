#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <QString>

#include "ai/coordinator/coordinatorcommon.h"
#include "ai/coordinator/economicledger.h"
#include "ai/coordinator/terminalvalue.h"

class ArenaRelativeStockSupportAudit;

namespace Coordinator
{
    enum class PlanActionState : std::int8_t
    {
        Pending,
        Blocked,
        Committed,
        Abandoned,
    };

    enum class PlanEdgeKind : std::int8_t
    {
        // the destination occupant must act first
        Vacate,
        // the wall unit must die before the route opens
        Wallbreak,
        // the blocking position must exist first
        Screen,
        // the shot resolves before nearby movement
        Coverage,
        // the service tile is claimed before approach
        Service,
        // two legal shots on the same unit are deliberately executed in this order
        CombinedFire,
    };

    enum class ReservationResult : std::int8_t
    {
        Granted,
        Conflict,
        Overkill,
        // a later claim disagrees about remaining hp
        StaleTarget,
        // malformed request, not a battlefield answer
        Invalid,
    };

    constexpr std::int32_t NO_ACTION = -1;

    struct PlannedUnloadStep
    {
        std::int32_t cargoSlot{-1};
        TilePoint unloadTile{INVALID_TILE};
        std::int32_t cargoUnitId{NO_UNIT};

        friend bool operator==(const PlannedUnloadStep &, const PlannedUnloadStep &) = default;
    };

    struct PlannedAction
    {
        std::int32_t actionIndex{NO_ACTION};
        // engine unique unit id, stable across the turn
        std::int32_t unitId{NO_UNIT};
        PlanBundleKind kind{PlanBundleKind::Wait};
        // engine action id, an open set mods extend
        QString actionId;
        std::vector<TilePoint> path;
        // where the unit ends the action
        TilePoint destination{INVALID_TILE};
        // attack target tile or capture building tile
        TilePoint target{INVALID_TILE};
        std::int32_t targetUnitId{NO_UNIT};
        // loaded cargo slot index for ACTION_UNLOAD (-1 otherwise)
        std::int32_t cargoSlot{-1};
        std::vector<PlannedUnloadStep> unloadSteps;
        bool armedCombatUnit{false};
        // section 13.1 lexicographic action value
        TerminalValue marginalValue{};
        std::int32_t plannedDamageSteps{0};
        PlanActionState state{PlanActionState::Pending};
        ServiceActionKind serviceKind{ServiceActionKind::None};
        SupportActionCode supportAction{SupportActionCode::None};

        friend bool operator==(const PlannedAction &, const PlannedAction &) = default;
    };

    struct PlanEdge
    {
        std::int32_t from{NO_ACTION};
        std::int32_t to{NO_ACTION};
        PlanEdgeKind kind{PlanEdgeKind::Vacate};

        friend bool operator==(const PlanEdge &, const PlanEdge &) = default;
    };

    struct OccupancyEntry
    {
        std::int32_t unitId{NO_UNIT};
        TilePoint tile{INVALID_TILE};
    };

    // the occupant stays, so the planner compares values
    struct VacateConflict
    {
        std::int32_t moverAction{NO_ACTION};
        std::int32_t occupantUnit{NO_UNIT};
        std::int32_t occupantAction{NO_ACTION};
    };

    struct OrderingResult
    {
        std::vector<std::int32_t> order;
        // members of a strongly connected component
        std::vector<std::int32_t> cycleMembers;
        // unordered only because a cycle sits upstream
        std::vector<std::int32_t> blockedByCycle;
    };

    // every mutator reports what its cascade blocked, ascending
    struct AttackClaim
    {
        ReservationResult result{ReservationResult::Invalid};
        std::vector<std::int32_t> blocked;
    };

    struct ActionDamageReservation
    {
        std::int32_t targetUnitId{NO_UNIT};
        std::int32_t targetHpSteps{0};
        std::int32_t damageSteps{0};

        friend bool operator==(const ActionDamageReservation &, const ActionDamageReservation &) = default;
    };

    struct ActionReservations
    {
        std::vector<TilePoint> destinations;
        std::vector<TilePoint> captures;
        std::vector<std::int32_t> services;
        std::vector<ActionDamageReservation> damage;

        friend bool operator==(const ActionReservations &, const ActionReservations &) = default;
    };

    struct PlanChange
    {
        bool accepted{false};
        std::vector<std::int32_t> blocked;
    };

    struct ConflictOutcome
    {
        std::int32_t loser{NO_ACTION};
        std::vector<std::int32_t> blocked;
    };

    constexpr bool isMovingBundle(PlanBundleKind kind)
    {
        return kind == PlanBundleKind::Move
               || kind == PlanBundleKind::MoveAndFire
               || kind == PlanBundleKind::MoveAndCapture;
    }

    constexpr bool isLiveState(PlanActionState state)
    {
        return state == PlanActionState::Pending || state == PlanActionState::Committed;
    }

    // higher value first, unit id is the final tie break
    bool outranksInPlan(const PlannedAction & candidate, const PlannedAction & incumbent);

    class TurnPlan
    {
        friend class ::ArenaRelativeStockSupportAudit;

    public:
        TurnPlan() = default;

        void reserveActions(std::size_t count)
        {
            m_actions.reserve(count);
            m_destinationClaims.reserve(count);
        }

        bool equivalentState(const TurnPlan & other) const;

        // NO_ACTION on a duplicate unit or an inconsistent path
        std::int32_t addAction(PlannedAction action, bool requirePath = true);

        // the index and unit id survive, the old claims do not
        PlanChange replan(std::int32_t actionIndex, PlannedAction replacement);

        std::int32_t actionCount() const
        {
            return static_cast<std::int32_t>(m_actions.size());
        }

        std::optional<std::int64_t> copyScanWork() const;

        std::optional<std::int64_t> copyWorkUnits() const;

        bool hasAction(std::int32_t index) const
        {
            return index >= 0 && index < actionCount();
        }

        // precondition: hasAction(index)
        const PlannedAction & action(std::int32_t index) const
        {
            return m_actions[static_cast<std::size_t>(index)];
        }

        ActionReservations actionReservations(std::int32_t index) const;

        // only a pending action can be committed
        bool commit(std::int32_t index);

        ReservationResult claimDestination(std::int32_t actionIndex, TilePoint tile);

        std::int32_t destinationClaimant(TilePoint tile) const;

        ReservationResult claimCapture(std::int32_t actionIndex, TilePoint buildingTile);

        std::int32_t captureClaimant(TilePoint buildingTile) const;

        ReservationResult claimService(std::int32_t actionIndex, std::int32_t partnerUnitId, std::int32_t capacity = 1);

        std::int32_t serviceClaimant(std::int32_t partnerUnitId) const;

        // a repeat claim replaces this action's own share
        AttackClaim claimAttack(std::int32_t actionIndex, std::int32_t targetUnitId,
                                std::int32_t remainingHpSteps, std::int32_t damageSteps);

        // 0 when nothing is booked on the target
        std::int32_t plannedDamageOn(std::int32_t targetUnitId) const;

        // 0 when nothing is booked on the target
        std::int32_t remainingHpStepsOn(std::int32_t targetUnitId) const;

        bool targetIsLethal(std::int32_t targetUnitId) const;

        bool hasEdge(std::int32_t fromActionIndex, std::int32_t toActionIndex) const;

        bool hasEdge(std::int32_t fromActionIndex, std::int32_t toActionIndex, PlanEdgeKind kind) const;

        std::vector<std::int32_t> lethalContributorsOn(std::int32_t targetUnitId) const;

        // false on an unknown index, self loop, or repeated pair
        bool addEdge(std::int32_t fromActionIndex, std::int32_t toActionIndex, PlanEdgeKind kind);

        // the push is legal only once the kill reaches lethal
        bool addWallbreakEdge(std::int32_t attackIndex, std::int32_t pushIndex);

        std::int32_t edgeCount() const
        {
            return static_cast<std::int32_t>(m_edges.size());
        }

        // precondition: 0 <= index < edgeCount()
        const PlanEdge & edge(std::int32_t index) const
        {
            return m_edges[static_cast<std::size_t>(index)];
        }

        void clearEdgesOfKind(PlanEdgeKind kind);

        void removeCombinedFireEdgesBetween(std::int32_t actionA, std::int32_t actionB);

        std::vector<VacateConflict> rebuildVacateEdges(std::span<const OccupancyEntry> occupancy);

        // an occupant that plans to stay is a conflict, not an edge
        std::vector<VacateConflict> addVacateEdges(std::span<const OccupancyEntry> occupancy);

        // only Pending and Committed actions are ordered
        OrderingResult executionOrder() const;

        // no loser when the lower ranked action is committed or already dead
        ConflictOutcome resolveDestinationConflict(std::int32_t leftIndex, std::int32_t rightIndex);

        // dependents and wallbreak victims, a committed action cannot fail
        std::vector<std::int32_t> markFailed(std::int32_t actionIndex);

    private:
        using Adjacency = std::vector<std::vector<std::int32_t>>;

        static constexpr std::int32_t NO_COMPONENT = -1;

        struct TileClaim
        {
            TilePoint tile{INVALID_TILE};
            std::int32_t actionIndex{NO_ACTION};

            friend bool operator==(const TileClaim &, const TileClaim &) = default;
        };

        struct ServiceClaim
        {
            std::int32_t partnerUnitId{NO_UNIT};
            std::int32_t actionIndex{NO_ACTION};

            friend bool operator==(const ServiceClaim &, const ServiceClaim &) = default;
        };

        struct DamageContribution
        {
            std::int32_t actionIndex{NO_ACTION};
            std::int32_t hpSteps{0};

            friend bool operator==(const DamageContribution &, const DamageContribution &) = default;
        };

        struct DamageClaim
        {
            std::int32_t targetUnitId{NO_UNIT};
            std::int32_t remainingHpSteps{0};
            std::int32_t plannedHpSteps{0};
            std::vector<DamageContribution> contributions;

            friend bool operator==(const DamageClaim & left, const DamageClaim & right)
            {
                return left.targetUnitId == right.targetUnitId &&
                       left.remainingHpSteps == right.remainingHpSteps &&
                       left.plannedHpSteps == right.plannedHpSteps &&
                       std::is_permutation(left.contributions.begin(), left.contributions.end(),
                                           right.contributions.begin(), right.contributions.end());
            }
        };

        struct SearchFrame
        {
            std::int32_t node{NO_ACTION};
            std::size_t next{0};
        };

        bool acceptableShape(const PlannedAction & candidate, bool requirePath = true) const;

        static bool vacatesTile(const PlannedAction & occupant, TilePoint occupiedTile);

        static std::size_t findTile(const std::vector<TileClaim> & claims, TilePoint tile);

        static std::int32_t tileClaimant(const std::vector<TileClaim> & claims, TilePoint tile);

        ReservationResult claimTile(std::vector<TileClaim> & claims, std::int32_t actionIndex, TilePoint tile);

        static void releaseTileClaims(std::vector<TileClaim> & claims, std::int32_t actionIndex);

        std::size_t findService(std::int32_t partnerUnitId) const;

        std::size_t findDamage(std::int32_t targetUnitId) const;

        // the first claim fixes the target's remaining hp
        DamageClaim & damageClaimFor(std::int32_t targetUnitId, std::int32_t remainingHpSteps);

        static bool holdsContribution(const DamageClaim & claim, std::int32_t actionIndex);

        static std::int32_t contributionOf(const DamageClaim & claim, std::int32_t actionIndex);

        static void setContribution(DamageClaim & claim, std::int32_t actionIndex, std::int32_t hpSteps);

        static void dropContribution(DamageClaim & claim, std::int32_t actionIndex);

        // a dead action must not keep booking the battlefield
        std::vector<std::int32_t> releaseClaims(std::int32_t actionIndex);

        static void mergeBlocked(std::vector<std::int32_t> & affected, const std::vector<std::int32_t> & blocked);

        static void sortUnique(std::vector<std::int32_t> & affected);

        std::vector<std::int32_t> blockAction(std::int32_t actionIndex);

        std::vector<std::int32_t> dependentsOf(std::int32_t actionIndex) const;

        std::vector<std::int32_t> blockDependents(std::int32_t actionIndex);

        std::vector<std::int32_t> removeEdgesFrom(std::int32_t actionIndex, PlanEdgeKind kind);

        // lethality belongs to the target, so every attacker on it is re-checked
        std::vector<std::int32_t> invalidateWallbreaksOn(std::int32_t targetUnitId);

        std::vector<std::int32_t> invalidateWallbreaksOnTargets(const std::vector<std::int32_t> & targetUnitIds);

        // a push whose kill no longer reaches lethal must be replanned
        std::vector<std::int32_t> invalidateWallbreaks(std::int32_t attackIndex);

        static std::int32_t occupantAt(std::span<const OccupancyEntry> occupancy, TilePoint tile);

        std::int32_t actionOfUnit(std::int32_t unitId) const;

        std::int32_t liveActionOfUnit(std::int32_t unitId) const;

        std::int32_t pickNextReady(const std::vector<std::int32_t> & indegree, const std::vector<bool> & emitted,
                                   const std::vector<bool> & live) const;

        // Kosaraju with explicit stacks, deep chains cannot overflow
        static std::vector<std::int32_t> stronglyConnectedComponents(const Adjacency & forward, const Adjacency & backward,
                                                                    const std::vector<bool> & live);

        static void splitUnordered(const Adjacency & forward, const Adjacency & backward, const std::vector<bool> & live,
                                   const std::vector<bool> & emitted, OrderingResult & result);

        std::vector<PlannedAction> m_actions;
        std::vector<PlanEdge> m_edges;
        std::vector<TileClaim> m_destinationClaims;
        std::vector<TileClaim> m_captureClaims;
        std::vector<ServiceClaim> m_serviceClaims;
        std::vector<DamageClaim> m_damageClaims;
    };
}
