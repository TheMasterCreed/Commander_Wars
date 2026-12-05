#include "ai/coordinator/turnplan.h"

namespace Coordinator
{
    namespace
    {
        constexpr std::size_t LINEAR_OCC_LIMIT = 12;
        constexpr unsigned TILE_KEY_SHIFT = 32;

        std::uint64_t packTileKey(TilePoint tile) noexcept
        {
            return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(tile.x)) << TILE_KEY_SHIFT) |
                   static_cast<std::uint64_t>(static_cast<std::uint32_t>(tile.y));
        }

        template <typename K, typename V>
        bool comparePairKeyLess(const std::pair<K, V> & lhs, const std::pair<K, V> & rhs) noexcept
        {
            return lhs.first < rhs.first;
        }

        template <typename K, typename V>
        bool comparePairEntryKey(const std::pair<K, V> & entry, K target) noexcept
        {
            return entry.first < target;
        }

        std::int32_t lookupTileOccupant(std::span<const OccupancyEntry> occupancy,
                                        const std::vector<std::pair<std::uint64_t, std::int32_t>> & tileIndex,
                                        TilePoint tile)
        {
            if (tileIndex.empty())
            {
                for (const OccupancyEntry & entry : occupancy)
                {
                    if (entry.tile == tile)
                    {
                        return entry.unitId;
                    }
                }
                return NO_UNIT;
            }
            const std::uint64_t key = packTileKey(tile);
            const auto it = std::lower_bound(tileIndex.begin(), tileIndex.end(), key, comparePairEntryKey<std::uint64_t, std::int32_t>);
            return (it != tileIndex.end() && it->first == key) ? it->second : NO_UNIT;
        }

        std::int32_t lookupLiveUnitAction(const TurnPlan & plan,
                                          const std::vector<std::pair<std::int32_t, std::int32_t>> & liveByUnit,
                                          std::int32_t unitId)
        {
            if (liveByUnit.empty())
            {
                const std::int32_t count = plan.actionCount();
                for (std::int32_t index = 0; index < count; ++index)
                {
                    const PlannedAction & candidate = plan.action(index);
                    if (candidate.unitId == unitId && isLiveState(candidate.state))
                    {
                        return index;
                    }
                }
                return NO_ACTION;
            }
            const auto it = std::lower_bound(liveByUnit.begin(), liveByUnit.end(), unitId, comparePairEntryKey<std::int32_t, std::int32_t>);
            return (it != liveByUnit.end() && it->first == unitId) ? it->second : NO_ACTION;
        }

        bool plannedActionVacatesTile(const PlannedAction & occupant, TilePoint occupiedTile)
        {
            return (isMovingBundle(occupant.kind) || occupant.kind == PlanBundleKind::MoveAndService) &&
                   occupant.destination != occupiedTile;
        }

        void checkTileVacateDependency(TurnPlan & plan,
                                       std::span<const OccupancyEntry> occupancy,
                                       const std::vector<std::pair<std::uint64_t, std::int32_t>> & tileIndex,
                                       const std::vector<std::pair<std::int32_t, std::int32_t>> & liveByUnit,
                                       std::vector<VacateConflict> & conflicts,
                                       std::int32_t index,
                                       const PlannedAction & mover,
                                       TilePoint tile)
        {
            if (tile == INVALID_TILE)
            {
                return;
            }
            const std::int32_t occupantUnit = lookupTileOccupant(occupancy, tileIndex, tile);
            if (occupantUnit == NO_UNIT || occupantUnit == mover.unitId)
            {
                return;
            }
            const std::int32_t occupantAction = lookupLiveUnitAction(plan, liveByUnit, occupantUnit);
            if (occupantAction == NO_ACTION)
            {
                const auto killers = plan.lethalContributorsOn(occupantUnit);
                if (!killers.empty())
                {
                    for (const std::int32_t killerAction : killers)
                    {
                        if (killerAction != index && !plan.hasEdge(killerAction, index))
                        {
                            plan.addEdge(killerAction, index, PlanEdgeKind::Wallbreak);
                        }
                    }
                    return;
                }
                conflicts.push_back(VacateConflict{index, occupantUnit, occupantAction});
                return;
            }
            if (!plannedActionVacatesTile(plan.action(occupantAction), tile))
            {
                conflicts.push_back(VacateConflict{index, occupantUnit, occupantAction});
                return;
            }
            if (!plan.hasEdge(occupantAction, index))
            {
                plan.addEdge(occupantAction, index, PlanEdgeKind::Vacate);
            }
        }

        bool isStationaryArmedWait(const PlannedAction & a) noexcept
        {
            return a.armedCombatUnit && a.kind == PlanBundleKind::Wait &&
                   (a.path.empty() || a.path.front() == a.destination);
        }

        bool outranksInExecution(const PlannedAction & lhs, const PlannedAction & rhs)
        {
            const bool lWait = isStationaryArmedWait(lhs);
            const bool rWait = isStationaryArmedWait(rhs);
            if (lWait != rWait)
            {
                return !lWait;
            }
            return outranksInPlan(lhs, rhs);
        }

        struct ExecutionSortOrder
        {
            const TurnPlan & plan;

            bool operator()(std::int32_t lhs, std::int32_t rhs) const
            {
                return outranksInExecution(plan.action(lhs), plan.action(rhs));
            }
        };

        struct ExecutionHeapOrder
        {
            const TurnPlan & plan;

            bool operator()(std::int32_t lhs, std::int32_t rhs) const
            {
                return outranksInExecution(plan.action(rhs), plan.action(lhs));
            }
        };

        bool isSingleRepairAction(const PlannedAction & a)
        {
            switch (a.supportAction)
            {
                case SupportActionCode::SingleRepair:
                case SupportActionCode::SingleFreeRepair:
                    return true;
                case SupportActionCode::None:
                    // WAVE1-TEST-SHIM: manual test fixtures populate actionId directly without supportAction.
                    return a.actionId == QLatin1String(ACTION_ID_SUPPORTSINGLE_REPAIR) ||
                           a.actionId == QLatin1String(ACTION_ID_SUPPORTSINGLE_FREEREPAIR);
                case SupportActionCode::Ration:
                case SupportActionCode::RationMoney:
                case SupportActionCode::SingleSupply:
                    return false;
            }
            return false;
        }

        bool isAreaRationAction(const PlannedAction & a)
        {
            switch (a.supportAction)
            {
                case SupportActionCode::Ration:
                case SupportActionCode::RationMoney:
                    return true;
                case SupportActionCode::None:
                    // WAVE1-TEST-SHIM: manual test fixtures populate actionId directly without supportAction.
                    return a.actionId == QLatin1String(ACTION_ID_SUPPORTALL_RATION) ||
                           a.actionId == QLatin1String(ACTION_ID_SUPPORTALL_RATION_MONEY);
                case SupportActionCode::SingleSupply:
                case SupportActionCode::SingleRepair:
                case SupportActionCode::SingleFreeRepair:
                    return false;
            }
            return false;
        }

        bool isLoadAction(const PlannedAction & a)
        {
            switch (a.serviceKind)
            {
                case ServiceActionKind::Load:
                    return true;
                case ServiceActionKind::None:
                    // WAVE1-TEST-SHIM: manual test fixtures populate actionId directly without serviceKind.
                    return a.actionId == QLatin1String(ACTION_ID_LOAD);
                case ServiceActionKind::Repair:
                case ServiceActionKind::Unload:
                case ServiceActionKind::SupportAll:
                case ServiceActionKind::SupportSingle:
                case ServiceActionKind::Missile:
                    return false;
            }
            return false;
        }

        TilePoint originTileOf(const PlannedAction & a) noexcept
        {
            if (!a.path.empty())
            {
                return a.path.front();
            }
            if (!isMovingBundle(a.kind))
            {
                return a.destination;
            }
            return INVALID_TILE;
        }

        bool tileBlocksRepairPath(const PlannedAction & repairAct, TilePoint allyOrigin) noexcept
        {
            if (allyOrigin == INVALID_TILE || repairAct.destination == allyOrigin)
            {
                return true;
            }
            for (const TilePoint step : repairAct.path)
            {
                if (step == allyOrigin)
                {
                    return true;
                }
            }
            return false;
        }

        bool hasEffectiveEdge(const std::vector<PlanEdge> & effectiveEdges, std::int32_t u, std::int32_t v)
        {
            for (const PlanEdge & e : effectiveEdges)
            {
                if (e.from == u && e.to == v)
                {
                    return true;
                }
            }
            return false;
        }

        bool canReachInEdges(const std::vector<PlanEdge> & effectiveEdges, std::size_t count,
                             std::int32_t src, std::int32_t dst)
        {
            std::vector<std::uint8_t> seen(count, 0);
            std::vector<std::int32_t> stack;
            stack.push_back(src);
            seen[static_cast<std::size_t>(src)] = 1;
            while (!stack.empty())
            {
                const std::int32_t cur = stack.back();
                stack.pop_back();
                if (cur == dst)
                {
                    return true;
                }
                for (const PlanEdge & e : effectiveEdges)
                {
                    if (e.from == cur && seen[static_cast<std::size_t>(e.to)] == 0)
                    {
                        seen[static_cast<std::size_t>(e.to)] = 1;
                        stack.push_back(e.to);
                    }
                }
            }
            return false;
        }
    }

    bool outranksInPlan(const PlannedAction & candidate, const PlannedAction & incumbent)
    {
        if (candidate.marginalValue != incumbent.marginalValue)
        {
            return candidate.marginalValue > incumbent.marginalValue;
        }
        return candidate.unitId < incumbent.unitId;
    }

    bool TurnPlan::equivalentState(const TurnPlan & other) const
    {
        return m_actions == other.m_actions &&
               m_edges == other.m_edges &&
               std::is_permutation(m_destinationClaims.begin(), m_destinationClaims.end(),
                                   other.m_destinationClaims.begin(), other.m_destinationClaims.end()) &&
               std::is_permutation(m_captureClaims.begin(), m_captureClaims.end(),
                                   other.m_captureClaims.begin(), other.m_captureClaims.end()) &&
               std::is_permutation(m_serviceClaims.begin(), m_serviceClaims.end(),
                                   other.m_serviceClaims.begin(), other.m_serviceClaims.end()) &&
               std::is_permutation(m_damageClaims.begin(), m_damageClaims.end(),
                                   other.m_damageClaims.begin(), other.m_damageClaims.end());
    }

    std::int32_t TurnPlan::addAction(PlannedAction action, bool requirePath)
    {
        if (!acceptableShape(action, requirePath) || actionOfUnit(action.unitId) != NO_ACTION)
        {
            return NO_ACTION;
        }
        const std::int32_t index = actionCount();
        action.actionIndex = index;
        m_actions.push_back(std::move(action));
        return index;
    }

    PlanChange TurnPlan::replan(std::int32_t actionIndex, PlannedAction replacement)
    {
        if (!hasAction(actionIndex) || action(actionIndex).state == PlanActionState::Committed)
        {
            return PlanChange{};
        }
        replacement.unitId = action(actionIndex).unitId;
        if (!acceptableShape(replacement))
        {
            return PlanChange{};
        }
        PlanChange change{true, invalidateWallbreaksOnTargets(releaseClaims(actionIndex))};
        replacement.actionIndex = actionIndex;
        replacement.state = PlanActionState::Pending;
        m_actions[static_cast<std::size_t>(actionIndex)] = std::move(replacement);
        return change;
    }

    std::optional<std::int64_t> TurnPlan::copyScanWork() const
    {
        const auto limit = static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max() - 1);
        if (m_actions.size() > limit || m_damageClaims.size() > limit - m_actions.size())
        {
            return std::nullopt;
        }
        return static_cast<std::int64_t>(m_actions.size() + m_damageClaims.size() + 1);
    }

    std::optional<std::int64_t> TurnPlan::copyWorkUnits() const
    {
        std::int64_t work = sizeof(TurnPlan);
        const auto add = [&](std::size_t count, std::size_t bytes)
        {
            const auto remaining = std::numeric_limits<std::int64_t>::max() - work;
            if (bytes == 0 || count > static_cast<std::size_t>(remaining) / bytes)
            {
                return false;
            }
            work += static_cast<std::int64_t>(count * bytes);
            return true;
        };
        if (!add(m_actions.size(), sizeof(PlannedAction)) ||
            !add(m_edges.size(), sizeof(PlanEdge)) ||
            !add(m_destinationClaims.size(), sizeof(TileClaim)) ||
            !add(m_captureClaims.size(), sizeof(TileClaim)) ||
            !add(m_serviceClaims.size(), sizeof(ServiceClaim)) ||
            !add(m_damageClaims.size(), sizeof(DamageClaim)))
        {
            return std::nullopt;
        }
        for (const auto & action : m_actions)
        {
            if (!add(action.path.size(), sizeof(TilePoint)) ||
                !add(action.unloadSteps.size(), sizeof(PlannedUnloadStep)) ||
                !add(static_cast<std::size_t>(action.actionId.size()), sizeof(QChar)))
            {
                return std::nullopt;
            }
        }
        for (const auto & claim : m_damageClaims)
        {
            if (!add(claim.contributions.size(), sizeof(DamageContribution)))
            {
                return std::nullopt;
            }
        }
        return work;
    }

    ActionReservations TurnPlan::actionReservations(std::int32_t index) const
    {
        ActionReservations result;
        if (!hasAction(index))
        {
            return result;
        }
        for (const TileClaim & claim : m_destinationClaims)
        {
            if (claim.actionIndex == index)
            {
                result.destinations.push_back(claim.tile);
            }
        }
        for (const TileClaim & claim : m_captureClaims)
        {
            if (claim.actionIndex == index)
            {
                result.captures.push_back(claim.tile);
            }
        }
        for (const ServiceClaim & claim : m_serviceClaims)
        {
            if (claim.actionIndex == index)
            {
                result.services.push_back(claim.partnerUnitId);
            }
        }
        for (const DamageClaim & claim : m_damageClaims)
        {
            if (holdsContribution(claim, index))
            {
                result.damage.push_back(ActionDamageReservation{
                    claim.targetUnitId, claim.remainingHpSteps, contributionOf(claim, index)});
            }
        }
        const auto tileLess = [](TilePoint left, TilePoint right)
        {
            return left.x < right.x || (left.x == right.x && left.y < right.y);
        };
        std::sort(result.destinations.begin(), result.destinations.end(), tileLess);
        std::sort(result.captures.begin(), result.captures.end(), tileLess);
        std::sort(result.services.begin(), result.services.end());
        std::sort(result.damage.begin(), result.damage.end(),
                  [](const ActionDamageReservation & left, const ActionDamageReservation & right)
        {
            return left.targetUnitId < right.targetUnitId;
        });
        return result;
    }

    bool TurnPlan::commit(std::int32_t index)
    {
        if (!hasAction(index) || action(index).state != PlanActionState::Pending)
        {
            return false;
        }
        m_actions[static_cast<std::size_t>(index)].state = PlanActionState::Committed;
        return true;
    }

    ReservationResult TurnPlan::claimDestination(std::int32_t actionIndex, TilePoint tile)
    {
        return claimTile(m_destinationClaims, actionIndex, tile);
    }

    std::int32_t TurnPlan::destinationClaimant(TilePoint tile) const
    {
        return tileClaimant(m_destinationClaims, tile);
    }

    ReservationResult TurnPlan::claimCapture(std::int32_t actionIndex, TilePoint buildingTile)
    {
        return claimTile(m_captureClaims, actionIndex, buildingTile);
    }

    std::int32_t TurnPlan::captureClaimant(TilePoint buildingTile) const
    {
        return tileClaimant(m_captureClaims, buildingTile);
    }

    ReservationResult TurnPlan::claimService(std::int32_t actionIndex, std::int32_t partnerUnitId, std::int32_t capacity)
    {
        if (!hasAction(actionIndex) || partnerUnitId == NO_UNIT || capacity <= 0)
        {
            return ReservationResult::Invalid;
        }
        std::int32_t used = 0;
        for (const ServiceClaim & claim : m_serviceClaims)
        {
            if (claim.partnerUnitId != partnerUnitId)
            {
                continue;
            }
            if (claim.actionIndex == actionIndex)
            {
                return ReservationResult::Granted;
            }
            ++used;
        }
        if (used >= capacity)
        {
            return ReservationResult::Conflict;
        }
        m_serviceClaims.push_back(ServiceClaim{partnerUnitId, actionIndex});
        return ReservationResult::Granted;
    }

    std::int32_t TurnPlan::serviceClaimant(std::int32_t partnerUnitId) const
    {
        const std::size_t slot = findService(partnerUnitId);
        if (slot < m_serviceClaims.size())
        {
            return m_serviceClaims[slot].actionIndex;
        }
        return NO_ACTION;
    }

    AttackClaim TurnPlan::claimAttack(std::int32_t actionIndex, std::int32_t targetUnitId,
                            std::int32_t remainingHpSteps, std::int32_t damageSteps)
    {
        if (!hasAction(actionIndex) || targetUnitId == NO_UNIT)
        {
            return AttackClaim{};
        }
        const bool validHp = isTerrainTargetId(targetUnitId)
            ? remainingHpSteps > 0 && damageSteps >= 0
            : isHpStepCount(remainingHpSteps) && isHpStepCount(damageSteps);
        if (!validHp)
        {
            return AttackClaim{};
        }
        const std::size_t known = findDamage(targetUnitId);
        std::int32_t otherShares = 0;
        if (known < m_damageClaims.size())
        {
            if (m_damageClaims[known].remainingHpSteps != remainingHpSteps)
            {
                return AttackClaim{ReservationResult::StaleTarget, {}};
            }
            otherShares = m_damageClaims[known].plannedHpSteps - contributionOf(m_damageClaims[known], actionIndex);
        }
        // a refused claim must not leave a booking behind
        if (otherShares >= remainingHpSteps)
        {
            return AttackClaim{ReservationResult::Overkill, {}};
        }
        const std::int32_t granted = std::min(damageSteps, remainingHpSteps - otherShares);
        DamageClaim & claim = damageClaimFor(targetUnitId, remainingHpSteps);
        claim.plannedHpSteps = otherShares + granted;
        setContribution(claim, actionIndex, granted);
        m_actions[static_cast<std::size_t>(actionIndex)].plannedDamageSteps = granted;
        return AttackClaim{ReservationResult::Granted, invalidateWallbreaksOn(targetUnitId)};
    }

    std::int32_t TurnPlan::plannedDamageOn(std::int32_t targetUnitId) const
    {
        const std::size_t slot = findDamage(targetUnitId);
        if (slot < m_damageClaims.size())
        {
            return m_damageClaims[slot].plannedHpSteps;
        }
        return 0;
    }

    std::int32_t TurnPlan::remainingHpStepsOn(std::int32_t targetUnitId) const
    {
        const std::size_t slot = findDamage(targetUnitId);
        if (slot < m_damageClaims.size())
        {
            return m_damageClaims[slot].remainingHpSteps;
        }
        return 0;
    }

    bool TurnPlan::targetIsLethal(std::int32_t targetUnitId) const
    {
        const std::size_t slot = findDamage(targetUnitId);
        if (slot >= m_damageClaims.size())
        {
            return false;
        }
        return m_damageClaims[slot].plannedHpSteps >= m_damageClaims[slot].remainingHpSteps;
    }

    bool TurnPlan::hasEdge(std::int32_t fromActionIndex, std::int32_t toActionIndex) const
    {
        for (const PlanEdge & dependency : m_edges)
        {
            if (dependency.from == fromActionIndex && dependency.to == toActionIndex)
            {
                return true;
            }
        }
        return false;
    }

    bool TurnPlan::hasEdge(std::int32_t fromActionIndex, std::int32_t toActionIndex, PlanEdgeKind kind) const
    {
        for (const PlanEdge & dependency : m_edges)
        {
            if (dependency.from == fromActionIndex && dependency.to == toActionIndex && dependency.kind == kind)
            {
                return true;
            }
        }
        return false;
    }

    std::vector<std::int32_t> TurnPlan::lethalContributorsOn(std::int32_t targetUnitId) const
    {
        std::vector<std::int32_t> killers;
        const std::size_t slot = findDamage(targetUnitId);
        if (slot >= m_damageClaims.size() ||
            m_damageClaims[slot].plannedHpSteps < m_damageClaims[slot].remainingHpSteps)
        {
            return killers;
        }
        for (const DamageContribution & contrib : m_damageClaims[slot].contributions)
        {
            if (contrib.actionIndex != NO_ACTION && contrib.hpSteps > 0 &&
                hasAction(contrib.actionIndex) && isLiveState(action(contrib.actionIndex).state))
            {
                killers.push_back(contrib.actionIndex);
            }
        }
        return killers;
    }

    bool TurnPlan::addEdge(std::int32_t fromActionIndex, std::int32_t toActionIndex, PlanEdgeKind kind)
    {
        if (!hasAction(fromActionIndex) || !hasAction(toActionIndex) || fromActionIndex == toActionIndex)
        {
            return false;
        }
        for (const PlanEdge & dependency : m_edges)
        {
            if (dependency.from == fromActionIndex && dependency.to == toActionIndex)
            {
                return false;
            }
        }
        m_edges.push_back(PlanEdge{fromActionIndex, toActionIndex, kind});
        return true;
    }

    bool TurnPlan::addWallbreakEdge(std::int32_t attackIndex, std::int32_t pushIndex)
    {
        if (!hasAction(attackIndex) || !targetIsLethal(action(attackIndex).targetUnitId))
        {
            return false;
        }
        return addEdge(attackIndex, pushIndex, PlanEdgeKind::Wallbreak);
    }

    void TurnPlan::clearEdgesOfKind(PlanEdgeKind kind)
    {
        std::erase_if(m_edges, [kind](const PlanEdge & edge) { return edge.kind == kind; });
    }

    void TurnPlan::removeCombinedFireEdgesBetween(std::int32_t actionA, std::int32_t actionB)
    {
        std::erase_if(m_edges, [actionA, actionB](const PlanEdge & edge) {
            return edge.kind == PlanEdgeKind::CombinedFire &&
                   ((edge.from == actionA && edge.to == actionB) ||
                    (edge.from == actionB && edge.to == actionA));
        });
    }

    std::vector<VacateConflict> TurnPlan::rebuildVacateEdges(std::span<const OccupancyEntry> occupancy)
    {
        clearEdgesOfKind(PlanEdgeKind::Vacate);
        return addVacateEdges(occupancy);
    }

    std::vector<VacateConflict> TurnPlan::addVacateEdges(std::span<const OccupancyEntry> occupancy)
    {
        std::vector<VacateConflict> conflicts;
        const std::int32_t totalActions = actionCount();
        bool anyMover = false;
        for (std::int32_t index = 0; index < totalActions; ++index)
        {
            const PlannedAction & mover = action(index);
            if (!isLiveState(mover.state))
            {
                continue;
            }
            const bool isUnload = (mover.kind == PlanBundleKind::Service || mover.kind == PlanBundleKind::MoveAndService) &&
                (mover.cargoSlot >= 0 || !mover.unloadSteps.empty());
            if (isMovingBundle(mover.kind) || isUnload)
            {
                anyMover = true;
                break;
            }
        }
        if (!anyMover)
        {
            return conflicts;
        }
        std::vector<std::pair<std::uint64_t, std::int32_t>> tileIndex;
        if (occupancy.size() > LINEAR_OCC_LIMIT)
        {
            tileIndex.reserve(occupancy.size());
            for (const OccupancyEntry & entry : occupancy)
            {
                tileIndex.emplace_back(packTileKey(entry.tile), entry.unitId);
            }
            std::stable_sort(tileIndex.begin(), tileIndex.end(), comparePairKeyLess<std::uint64_t, std::int32_t>);
        }
        std::vector<std::pair<std::int32_t, std::int32_t>> liveByUnit;
        if (static_cast<std::size_t>(totalActions) > LINEAR_OCC_LIMIT)
        {
            liveByUnit.reserve(static_cast<std::size_t>(totalActions));
            for (std::int32_t index = 0; index < totalActions; ++index)
            {
                if (isLiveState(action(index).state))
                {
                    liveByUnit.emplace_back(action(index).unitId, index);
                }
            }
            if (!std::is_sorted(liveByUnit.begin(), liveByUnit.end(), comparePairKeyLess<std::int32_t, std::int32_t>))
            {
                std::sort(liveByUnit.begin(), liveByUnit.end(), comparePairKeyLess<std::int32_t, std::int32_t>);
            }
        }
        for (std::int32_t index = 0; index < totalActions; ++index)
        {
            const PlannedAction & mover = action(index);
            if (!isLiveState(mover.state))
            {
                continue;
            }
            const bool isUnload = (mover.kind == PlanBundleKind::Service || mover.kind == PlanBundleKind::MoveAndService) &&
                (mover.cargoSlot >= 0 || !mover.unloadSteps.empty());
            if (!isMovingBundle(mover.kind) && !isUnload)
            {
                continue;
            }
            if (isMovingBundle(mover.kind) || (isUnload && mover.kind == PlanBundleKind::MoveAndService))
            {
                checkTileVacateDependency(*this, occupancy, tileIndex, liveByUnit, conflicts,
                                          index, mover, mover.destination);
            }
            if (isUnload)
            {
                if (!mover.unloadSteps.empty())
                {
                    for (const PlannedUnloadStep & step : mover.unloadSteps)
                    {
                        if (step.unloadTile != INVALID_TILE && step.unloadTile != mover.destination)
                        {
                            checkTileVacateDependency(*this, occupancy, tileIndex, liveByUnit, conflicts,
                                                      index, mover, step.unloadTile);
                        }
                    }
                }
                else if (mover.target != INVALID_TILE && mover.target != mover.destination)
                {
                    checkTileVacateDependency(*this, occupancy, tileIndex, liveByUnit, conflicts,
                                              index, mover, mover.target);
                }
            }
        }
        return conflicts;
    }

    OrderingResult TurnPlan::executionOrder() const
    {
        const std::size_t count = static_cast<std::size_t>(actionCount());
        OrderingResult result;
        result.order.reserve(count);
        std::vector<bool> live(count, false);
        std::size_t liveCount = 0;
        for (std::int32_t index = 0; index < actionCount(); ++index)
        {
            const bool isLive = isLiveState(action(index).state);
            live[static_cast<std::size_t>(index)] = isLive;
            if (isLive)
            {
                ++liveCount;
            }
        }
        // Order pre-fire repair/ration before allies targeted at their origin so damaged units fire after healing.
        std::vector<std::pair<std::int32_t, std::int32_t>> preFireSupportPairs;
        for (std::int32_t repairIdx = 0; repairIdx < actionCount(); ++repairIdx)
        {
            if (!live[static_cast<std::size_t>(repairIdx)])
            {
                continue;
            }
            const PlannedAction & repairAct = action(repairIdx);
            const bool singleRepair = isSingleRepairAction(repairAct);
            const bool areaRation = !singleRepair && isAreaRationAction(repairAct);
            if (!singleRepair && !areaRation)
            {
                continue;
            }
            for (std::int32_t allyIdx = 0; allyIdx < actionCount(); ++allyIdx)
            {
                if (allyIdx == repairIdx || !live[static_cast<std::size_t>(allyIdx)])
                {
                    continue;
                }
                const PlannedAction & allyAct = action(allyIdx);
                if (isLoadAction(allyAct))
                {
                    continue;
                }
                const TilePoint allyOrigin = originTileOf(allyAct);
                if (allyOrigin == INVALID_TILE || tileBlocksRepairPath(repairAct, allyOrigin))
                {
                    continue;
                }
                bool targetsOrigin = false;
                if (singleRepair)
                {
                    const bool idMatches = (repairAct.targetUnitId == NO_UNIT) ||
                                           (allyAct.unitId == repairAct.targetUnitId);
                    targetsOrigin = idMatches && repairAct.target == allyOrigin;
                }
                else if (repairAct.destination != INVALID_TILE)
                {
                    const int dist = std::abs(allyOrigin.x - repairAct.destination.x) +
                                     std::abs(allyOrigin.y - repairAct.destination.y);
                    targetsOrigin = (dist == 1);
                }
                if (targetsOrigin)
                {
                    preFireSupportPairs.emplace_back(repairIdx, allyIdx);
                }
            }
        }
        if (m_edges.empty() && preFireSupportPairs.empty())
        {
            for (std::int32_t index = 0; index < actionCount(); ++index)
            {
                if (live[static_cast<std::size_t>(index)])
                {
                    result.order.push_back(index);
                }
            }
            std::sort(result.order.begin(), result.order.end(), ExecutionSortOrder{*this});
            return result;
        }
        std::vector<PlanEdge> effectiveEdges;
        effectiveEdges.reserve(m_edges.size() + preFireSupportPairs.size());
        std::vector<PlanEdge> suppressedServiceEdges;
        for (const PlanEdge & dependency : m_edges)
        {
            const std::size_t from = static_cast<std::size_t>(dependency.from);
            const std::size_t to = static_cast<std::size_t>(dependency.to);
            if (!live[from] || !live[to])
            {
                continue;
            }
            bool isReverseOfPreFire = false;
            if (dependency.kind == PlanEdgeKind::Service)
            {
                for (const auto & p : preFireSupportPairs)
                {
                    if (p.first == dependency.to && p.second == dependency.from)
                    {
                        isReverseOfPreFire = true;
                        break;
                    }
                }
            }
            if (isReverseOfPreFire)
            {
                suppressedServiceEdges.push_back(dependency);
                continue;
            }
            effectiveEdges.push_back(dependency);
        }
        if (!preFireSupportPairs.empty())
        {
            for (const auto & [repairIdx, allyIdx] : preFireSupportPairs)
            {
                if (!canReachInEdges(effectiveEdges, count, allyIdx, repairIdx))
                {
                    if (!hasEffectiveEdge(effectiveEdges, repairIdx, allyIdx))
                    {
                        effectiveEdges.push_back(PlanEdge{repairIdx, allyIdx, PlanEdgeKind::Service});
                    }
                }
                else
                {
                    for (const PlanEdge & sup : suppressedServiceEdges)
                    {
                        if (sup.from == allyIdx && sup.to == repairIdx &&
                            !hasEffectiveEdge(effectiveEdges, sup.from, sup.to))
                        {
                            effectiveEdges.push_back(sup);
                        }
                    }
                }
            }
        }
        std::vector<std::int32_t> head(count, NO_ACTION);
        std::vector<std::int32_t> nextEdge;
        std::vector<std::int32_t> edgeTo;
        nextEdge.reserve(effectiveEdges.size());
        edgeTo.reserve(effectiveEdges.size());
        std::vector<std::int32_t> indegree(count, 0);
        for (const PlanEdge & dependency : effectiveEdges)
        {
            const std::size_t from = static_cast<std::size_t>(dependency.from);
            const std::size_t to = static_cast<std::size_t>(dependency.to);
            if (!live[from] || !live[to])
            {
                continue;
            }
            const std::int32_t e = static_cast<std::int32_t>(edgeTo.size());
            edgeTo.push_back(dependency.to);
            nextEdge.push_back(head[from]);
            head[from] = e;
            ++indegree[to];
        }
        const ExecutionHeapOrder heapLess{*this};
        std::vector<std::int32_t> readyHeap;
        readyHeap.reserve(liveCount);
        for (std::int32_t index = 0; index < actionCount(); ++index)
        {
            const std::size_t slot = static_cast<std::size_t>(index);
            if (live[slot] && indegree[slot] == 0)
            {
                readyHeap.push_back(index);
            }
        }
        std::make_heap(readyHeap.begin(), readyHeap.end(), heapLess);
        std::vector<bool> emitted(count, false);
        while (!readyHeap.empty())
        {
            std::pop_heap(readyHeap.begin(), readyHeap.end(), heapLess);
            const std::int32_t next = readyHeap.back();
            readyHeap.pop_back();
            emitted[static_cast<std::size_t>(next)] = true;
            result.order.push_back(next);
            for (std::int32_t e = head[static_cast<std::size_t>(next)]; e != NO_ACTION;
                 e = nextEdge[static_cast<std::size_t>(e)])
            {
                const std::int32_t successor = edgeTo[static_cast<std::size_t>(e)];
                if (--indegree[static_cast<std::size_t>(successor)] == 0)
                {
                    readyHeap.push_back(successor);
                    std::push_heap(readyHeap.begin(), readyHeap.end(), heapLess);
                }
            }
        }
        if (result.order.size() != liveCount)
        {
            Adjacency forward(count);
            Adjacency backward(count);
            for (const PlanEdge & dependency : effectiveEdges)
            {
                const std::size_t from = static_cast<std::size_t>(dependency.from);
                const std::size_t to = static_cast<std::size_t>(dependency.to);
                if (!live[from] || !live[to])
                {
                    continue;
                }
                forward[from].push_back(dependency.to);
                backward[to].push_back(dependency.from);
            }
            splitUnordered(forward, backward, live, emitted, result);
        }
        return result;
    }

    ConflictOutcome TurnPlan::resolveDestinationConflict(std::int32_t leftIndex, std::int32_t rightIndex)
    {
        if (!hasAction(leftIndex) || !hasAction(rightIndex) || leftIndex == rightIndex)
        {
            return ConflictOutcome{};
        }
        std::int32_t loser = rightIndex;
        if (outranksInPlan(action(rightIndex), action(leftIndex)))
        {
            loser = leftIndex;
        }
        const PlanActionState loserState = action(loser).state;
        if (loserState != PlanActionState::Pending && loserState != PlanActionState::Blocked)
        {
            return ConflictOutcome{};
        }
        ConflictOutcome outcome;
        outcome.loser = loser;
        outcome.blocked.push_back(loser);
        mergeBlocked(outcome.blocked, blockAction(loser));
        mergeBlocked(outcome.blocked, blockDependents(loser));
        sortUnique(outcome.blocked);
        return outcome;
    }

    std::vector<std::int32_t> TurnPlan::markFailed(std::int32_t actionIndex)
    {
        if (!hasAction(actionIndex) || action(actionIndex).state == PlanActionState::Committed)
        {
            return std::vector<std::int32_t>();
        }
        m_actions[static_cast<std::size_t>(actionIndex)].state = PlanActionState::Abandoned;
        std::vector<std::int32_t> affected = invalidateWallbreaksOnTargets(releaseClaims(actionIndex));
        mergeBlocked(affected, blockDependents(actionIndex));
        sortUnique(affected);
        return affected;
    }

    bool TurnPlan::acceptableShape(const PlannedAction & candidate, bool requirePath) const
    {
        if (candidate.unitId == NO_UNIT)
        {
            return false;
        }
        if (!requirePath)
        {
            return true;
        }
        if (isMovingBundle(candidate.kind) && candidate.path.empty())
        {
            return false;
        }
        return candidate.path.empty() || candidate.path.back() == candidate.destination;
    }

    bool TurnPlan::vacatesTile(const PlannedAction & occupant, TilePoint occupiedTile)
    {
        return (isMovingBundle(occupant.kind) || occupant.kind == PlanBundleKind::MoveAndService) &&
               occupant.destination != occupiedTile;
    }

    std::size_t TurnPlan::findTile(const std::vector<TileClaim> & claims, TilePoint tile)
    {
        for (std::size_t slot = 0; slot < claims.size(); ++slot)
        {
            if (claims[slot].tile == tile)
            {
                return slot;
            }
        }
        return claims.size();
    }

    std::int32_t TurnPlan::tileClaimant(const std::vector<TileClaim> & claims, TilePoint tile)
    {
        const std::size_t slot = findTile(claims, tile);
        if (slot < claims.size())
        {
            return claims[slot].actionIndex;
        }
        return NO_ACTION;
    }

    ReservationResult TurnPlan::claimTile(std::vector<TileClaim> & claims, std::int32_t actionIndex, TilePoint tile)
    {
        if (!hasAction(actionIndex) || tile == INVALID_TILE)
        {
            return ReservationResult::Invalid;
        }
        const std::size_t slot = findTile(claims, tile);
        if (slot < claims.size())
        {
            if (claims[slot].actionIndex == actionIndex)
            {
                return ReservationResult::Granted;
            }
            return ReservationResult::Conflict;
        }
        claims.push_back(TileClaim{tile, actionIndex});
        return ReservationResult::Granted;
    }

    void TurnPlan::releaseTileClaims(std::vector<TileClaim> & claims, std::int32_t actionIndex)
    {
        std::size_t kept = 0;
        for (std::size_t slot = 0; slot < claims.size(); ++slot)
        {
            if (claims[slot].actionIndex != actionIndex)
            {
                claims[kept] = claims[slot];
                ++kept;
            }
        }
        claims.resize(kept);
    }

    std::size_t TurnPlan::findService(std::int32_t partnerUnitId) const
    {
        for (std::size_t slot = 0; slot < m_serviceClaims.size(); ++slot)
        {
            if (m_serviceClaims[slot].partnerUnitId == partnerUnitId)
            {
                return slot;
            }
        }
        return m_serviceClaims.size();
    }

    std::size_t TurnPlan::findDamage(std::int32_t targetUnitId) const
    {
        for (std::size_t slot = 0; slot < m_damageClaims.size(); ++slot)
        {
            if (m_damageClaims[slot].targetUnitId == targetUnitId)
            {
                return slot;
            }
        }
        return m_damageClaims.size();
    }

    TurnPlan::DamageClaim & TurnPlan::damageClaimFor(std::int32_t targetUnitId, std::int32_t remainingHpSteps)
    {
        const std::size_t slot = findDamage(targetUnitId);
        if (slot < m_damageClaims.size())
        {
            return m_damageClaims[slot];
        }
        DamageClaim fresh;
        fresh.targetUnitId = targetUnitId;
        fresh.remainingHpSteps = remainingHpSteps;
        m_damageClaims.push_back(std::move(fresh));
        return m_damageClaims.back();
    }

    bool TurnPlan::holdsContribution(const DamageClaim & claim, std::int32_t actionIndex)
    {
        for (const DamageContribution & share : claim.contributions)
        {
            if (share.actionIndex == actionIndex)
            {
                return true;
            }
        }
        return false;
    }

    std::int32_t TurnPlan::contributionOf(const DamageClaim & claim, std::int32_t actionIndex)
    {
        for (const DamageContribution & share : claim.contributions)
        {
            if (share.actionIndex == actionIndex)
            {
                return share.hpSteps;
            }
        }
        return 0;
    }

    void TurnPlan::setContribution(DamageClaim & claim, std::int32_t actionIndex, std::int32_t hpSteps)
    {
        for (DamageContribution & share : claim.contributions)
        {
            if (share.actionIndex == actionIndex)
            {
                share.hpSteps = hpSteps;
                return;
            }
        }
        claim.contributions.push_back(DamageContribution{actionIndex, hpSteps});
    }

    void TurnPlan::dropContribution(DamageClaim & claim, std::int32_t actionIndex)
    {
        std::size_t kept = 0;
        for (std::size_t slot = 0; slot < claim.contributions.size(); ++slot)
        {
            if (claim.contributions[slot].actionIndex != actionIndex)
            {
                claim.contributions[kept] = claim.contributions[slot];
                ++kept;
            }
        }
        claim.contributions.resize(kept);
    }

    std::vector<std::int32_t> TurnPlan::releaseClaims(std::int32_t actionIndex)
    {
        std::vector<std::int32_t> touchedTargets;
        releaseTileClaims(m_destinationClaims, actionIndex);
        releaseTileClaims(m_captureClaims, actionIndex);
        std::size_t keptServices = 0;
        for (std::size_t slot = 0; slot < m_serviceClaims.size(); ++slot)
        {
            if (m_serviceClaims[slot].actionIndex != actionIndex)
            {
                m_serviceClaims[keptServices] = m_serviceClaims[slot];
                ++keptServices;
            }
        }
        m_serviceClaims.resize(keptServices);
        std::size_t keptClaims = 0;
        for (std::size_t slot = 0; slot < m_damageClaims.size(); ++slot)
        {
            DamageClaim & claim = m_damageClaims[slot];
            if (holdsContribution(claim, actionIndex))
            {
                touchedTargets.push_back(claim.targetUnitId);
                claim.plannedHpSteps -= contributionOf(claim, actionIndex);
                dropContribution(claim, actionIndex);
            }
            if (claim.contributions.empty())
            {
                continue;
            }
            // self move assignment would empty the contributions
            if (keptClaims != slot)
            {
                m_damageClaims[keptClaims] = std::move(claim);
            }
            ++keptClaims;
        }
        m_damageClaims.resize(keptClaims);
        m_actions[static_cast<std::size_t>(actionIndex)].plannedDamageSteps = 0;
        return touchedTargets;
    }

    void TurnPlan::mergeBlocked(std::vector<std::int32_t> & affected, const std::vector<std::int32_t> & blocked)
    {
        affected.insert(affected.end(), blocked.begin(), blocked.end());
    }

    void TurnPlan::sortUnique(std::vector<std::int32_t> & affected)
    {
        std::sort(affected.begin(), affected.end());
        affected.erase(std::unique(affected.begin(), affected.end()), affected.end());
    }

    std::vector<std::int32_t> TurnPlan::blockAction(std::int32_t actionIndex)
    {
        m_actions[static_cast<std::size_t>(actionIndex)].state = PlanActionState::Blocked;
        return invalidateWallbreaksOnTargets(releaseClaims(actionIndex));
    }

    std::vector<std::int32_t> TurnPlan::dependentsOf(std::int32_t actionIndex) const
    {
        std::vector<std::int32_t> dependents;
        for (const PlanEdge & dependency : m_edges)
        {
            if (dependency.from == actionIndex)
            {
                dependents.push_back(dependency.to);
            }
        }
        return dependents;
    }

    std::vector<std::int32_t> TurnPlan::blockDependents(std::int32_t actionIndex)
    {
        std::vector<std::int32_t> affected;
        std::vector<std::int32_t> frontier;
        frontier.push_back(actionIndex);
        while (!frontier.empty())
        {
            const std::int32_t current = frontier.back();
            frontier.pop_back();
            // copied first, blocking a dependent can remove edges
            for (std::int32_t dependent : dependentsOf(current))
            {
                if (action(dependent).state != PlanActionState::Pending)
                {
                    continue;
                }
                const std::vector<std::int32_t> collateral = blockAction(dependent);
                affected.push_back(dependent);
                mergeBlocked(affected, collateral);
                frontier.push_back(dependent);
            }
        }
        sortUnique(affected);
        return affected;
    }

    std::vector<std::int32_t> TurnPlan::removeEdgesFrom(std::int32_t actionIndex, PlanEdgeKind kind)
    {
        std::vector<std::int32_t> removed;
        std::size_t kept = 0;
        for (std::size_t slot = 0; slot < m_edges.size(); ++slot)
        {
            if (m_edges[slot].from == actionIndex && m_edges[slot].kind == kind)
            {
                removed.push_back(m_edges[slot].to);
                continue;
            }
            m_edges[kept] = m_edges[slot];
            ++kept;
        }
        m_edges.resize(kept);
        return removed;
    }

    std::vector<std::int32_t> TurnPlan::invalidateWallbreaksOn(std::int32_t targetUnitId)
    {
        std::vector<std::int32_t> affected;
        // a kill that still stands invalidates nothing
        if (targetUnitId == NO_UNIT || targetIsLethal(targetUnitId))
        {
            return affected;
        }
        for (std::int32_t index = 0; index < actionCount(); ++index)
        {
            if (action(index).targetUnitId != targetUnitId)
            {
                continue;
            }
            mergeBlocked(affected, invalidateWallbreaks(index));
        }
        sortUnique(affected);
        return affected;
    }

    std::vector<std::int32_t> TurnPlan::invalidateWallbreaksOnTargets(const std::vector<std::int32_t> & targetUnitIds)
    {
        std::vector<std::int32_t> affected;
        for (std::int32_t targetUnitId : targetUnitIds)
        {
            mergeBlocked(affected, invalidateWallbreaksOn(targetUnitId));
        }
        sortUnique(affected);
        return affected;
    }

    std::vector<std::int32_t> TurnPlan::invalidateWallbreaks(std::int32_t attackIndex)
    {
        std::vector<std::int32_t> affected;
        if (targetIsLethal(action(attackIndex).targetUnitId))
        {
            return affected;
        }
        for (std::int32_t push : removeEdgesFrom(attackIndex, PlanEdgeKind::Wallbreak))
        {
            if (action(push).state != PlanActionState::Pending)
            {
                continue;
            }
            const std::vector<std::int32_t> collateral = blockAction(push);
            affected.push_back(push);
            mergeBlocked(affected, collateral);
            mergeBlocked(affected, blockDependents(push));
        }
        sortUnique(affected);
        return affected;
    }

    std::int32_t TurnPlan::occupantAt(std::span<const OccupancyEntry> occupancy, TilePoint tile)
    {
        for (const OccupancyEntry & entry : occupancy)
        {
            if (entry.tile == tile)
            {
                return entry.unitId;
            }
        }
        return NO_UNIT;
    }

    std::int32_t TurnPlan::actionOfUnit(std::int32_t unitId) const
    {
        for (std::int32_t index = 0; index < actionCount(); ++index)
        {
            if (action(index).unitId == unitId)
            {
                return index;
            }
        }
        return NO_ACTION;
    }

    std::int32_t TurnPlan::liveActionOfUnit(std::int32_t unitId) const
    {
        const std::int32_t index = actionOfUnit(unitId);
        if (index == NO_ACTION || !isLiveState(action(index).state))
        {
            return NO_ACTION;
        }
        return index;
    }

    std::int32_t TurnPlan::pickNextReady(const std::vector<std::int32_t> & indegree, const std::vector<bool> & emitted,
                               const std::vector<bool> & live) const
    {
        std::int32_t best = NO_ACTION;
        for (std::int32_t index = 0; index < actionCount(); ++index)
        {
            const std::size_t slot = static_cast<std::size_t>(index);
            if (!live[slot] || emitted[slot] || indegree[slot] > 0)
            {
                continue;
            }
            if (best == NO_ACTION || outranksInPlan(action(index), action(best)))
            {
                best = index;
            }
        }
        return best;
    }

    std::vector<std::int32_t> TurnPlan::stronglyConnectedComponents(const Adjacency & forward, const Adjacency & backward,
                                                                const std::vector<bool> & live)
    {
        const std::size_t count = live.size();
        std::vector<bool> visited(count, false);
        std::vector<std::int32_t> finishOrder;
        finishOrder.reserve(count);
        std::vector<SearchFrame> stack;
        for (std::size_t root = 0; root < count; ++root)
        {
            if (!live[root] || visited[root])
            {
                continue;
            }
            visited[root] = true;
            stack.push_back(SearchFrame{static_cast<std::int32_t>(root), 0});
            while (!stack.empty())
            {
                const std::size_t depth = stack.size() - 1;
                const std::size_t node = static_cast<std::size_t>(stack[depth].node);
                if (stack[depth].next < forward[node].size())
                {
                    const std::int32_t next = forward[node][stack[depth].next];
                    ++stack[depth].next;
                    if (!visited[static_cast<std::size_t>(next)])
                    {
                        visited[static_cast<std::size_t>(next)] = true;
                        stack.push_back(SearchFrame{next, 0});
                    }
                    continue;
                }
                finishOrder.push_back(stack[depth].node);
                stack.pop_back();
            }
        }
        std::vector<std::int32_t> component(count, NO_COMPONENT);
        std::int32_t nextComponent = 0;
        std::vector<std::int32_t> pending;
        for (std::size_t step = finishOrder.size(); step > 0; --step)
        {
            const std::int32_t root = finishOrder[step - 1];
            if (component[static_cast<std::size_t>(root)] != NO_COMPONENT)
            {
                continue;
            }
            component[static_cast<std::size_t>(root)] = nextComponent;
            pending.push_back(root);
            while (!pending.empty())
            {
                const std::int32_t current = pending.back();
                pending.pop_back();
                for (std::int32_t previous : backward[static_cast<std::size_t>(current)])
                {
                    if (component[static_cast<std::size_t>(previous)] == NO_COMPONENT)
                    {
                        component[static_cast<std::size_t>(previous)] = nextComponent;
                        pending.push_back(previous);
                    }
                }
            }
            ++nextComponent;
        }
        return component;
    }

    void TurnPlan::splitUnordered(const Adjacency & forward, const Adjacency & backward, const std::vector<bool> & live,
                               const std::vector<bool> & emitted, OrderingResult & result)
    {
        const std::size_t count = live.size();
        std::size_t liveCount = 0;
        for (std::size_t node = 0; node < count; ++node)
        {
            if (live[node])
            {
                ++liveCount;
            }
        }
        if (result.order.size() == liveCount)
        {
            return;
        }
        const std::vector<std::int32_t> component = stronglyConnectedComponents(forward, backward, live);
        std::vector<std::int32_t> componentSize(count, 0);
        for (std::size_t node = 0; node < count; ++node)
        {
            if (component[node] != NO_COMPONENT)
            {
                ++componentSize[static_cast<std::size_t>(component[node])];
            }
        }
        for (std::size_t node = 0; node < count; ++node)
        {
            if (!live[node] || emitted[node])
            {
                continue;
            }
            const std::int32_t index = static_cast<std::int32_t>(node);
            // pass one visits every live node, so component[node] is set
            if (componentSize[static_cast<std::size_t>(component[node])] > 1)
            {
                result.cycleMembers.push_back(index);
                continue;
            }
            result.blockedByCycle.push_back(index);
        }
    }

}
