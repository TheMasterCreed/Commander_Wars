#include "ai/coordinator/bundleassignment.h"

namespace Coordinator
{
    QString planActionIdFor(const PlanActionIds & actionIds, PlanBundleKind kind)
    {
        switch (kind)
        {
            case PlanBundleKind::Wait:
            case PlanBundleKind::Move:
                return actionIds.wait;
            case PlanBundleKind::Fire:
            case PlanBundleKind::MoveAndFire:
                return actionIds.fire;
            case PlanBundleKind::Capture:
            case PlanBundleKind::MoveAndCapture:
                return actionIds.capture;
            case PlanBundleKind::Service:
            case PlanBundleKind::MoveAndService:
            case PlanBundleKind::Compound:
                break;
        }
        return QString();
    }

    std::size_t todayCandidateCount(const AssignmentActor & actor)
    {
        return std::min(actor.todayCandidates.value_or(actor.candidates.size()), actor.candidates.size());
    }

    bool isFollowCandidate(const AssignmentActor & actor, std::size_t candidateIndex)
    {
        return candidateIndex >= todayCandidateCount(actor);
    }

    std::span<const CandidateBundle> todayCandidateSpan(const AssignmentActor & actor)
    {
        return std::span<const CandidateBundle>(actor.candidates).first(todayCandidateCount(actor));
    }

    MilliFunds planStockDelta(const AssignmentInput & input, const TurnPlan & plan)
    {
        if (input.pStockValuer == nullptr)
        {
            return 0;
        }
        return input.pStockValuer->planStock(plan) - input.pStockValuer->originStock();
    }

    bool hasFollowCandidates(const AssignmentInput & input)
    {
        return std::any_of(input.actors.begin(), input.actors.end(), [](const AssignmentActor & actor)
        {
            return todayCandidateCount(actor) < actor.candidates.size();
        });
    }

    void dropFollowCandidates(AssignmentInput & input)
    {
        for (AssignmentActor & actor : input.actors)
        {
            actor.candidates.resize(todayCandidateCount(actor));
            actor.todayCandidates.reset();
        }
    }

    bool stockCoupled(const AssignmentInput & input, std::int32_t engineUnitId)
    {
        return input.pStockValuer != nullptr && input.pStockValuer->affectsStock(engineUnitId);
    }

    QString traceSelectionPhase(AssignmentResult::SelectionPhase phase)
    {
        switch (phase)
        {
            case AssignmentResult::SelectionPhase::None:
                return QStringLiteral("NONE");
            case AssignmentResult::SelectionPhase::Greedy:
                return QStringLiteral("GREEDY");
            case AssignmentResult::SelectionPhase::Settling:
                return QStringLiteral("SETTLING");
            case AssignmentResult::SelectionPhase::PairRefinement:
                return QStringLiteral("PAIR_REFINEMENT");
            case AssignmentResult::SelectionPhase::Cluster:
                return QStringLiteral("CLUSTER");
            case AssignmentResult::SelectionPhase::Master:
                return QStringLiteral("MASTER");
        }
        return QStringLiteral("UNKNOWN");
    }

    KnownUnitLink linkOf(std::span<const KnownUnitLink> links, std::int32_t knowledgeUnitIndex)
    {
        if (knowledgeUnitIndex < 0 || knowledgeUnitIndex >= static_cast<std::int32_t>(links.size()))
        {
            return KnownUnitLink{};
        }
        return links[static_cast<std::size_t>(knowledgeUnitIndex)];
    }

    const BundleComponent* singleComponentOf(const ActionBundle & bundle)
    {
        if (bundle.components.size() == 1)
        {
            return &bundle.components.front();
        }
        return nullptr;
    }

    QString supportActionIdOf(SupportActionCode code)
    {
        switch (code)
        {
            case SupportActionCode::Ration:
                return QLatin1String(ACTION_ID_SUPPORTALL_RATION);
            case SupportActionCode::RationMoney:
                return QLatin1String(ACTION_ID_SUPPORTALL_RATION_MONEY);
            case SupportActionCode::SingleSupply:
                return QLatin1String(ACTION_ID_SUPPORTSINGLE_SUPPLY);
            case SupportActionCode::SingleRepair:
                return QLatin1String(ACTION_ID_SUPPORTSINGLE_REPAIR);
            case SupportActionCode::SingleFreeRepair:
                return QLatin1String(ACTION_ID_SUPPORTSINGLE_FREEREPAIR);
            case SupportActionCode::None:
                break;
        }
        return {};
    }

    PlannedAction plannedActionFrom(const PlanActionIds & actionIds, std::span<const KnownUnitLink> links,
                                           std::int32_t engineUnitId, const CandidateBundle & candidate)
    {
        PlannedAction action;
        action.unitId = engineUnitId;
        action.kind = planBundleKindOf(candidate.bundle);
        action.actionId = planActionIdFor(actionIds, action.kind);
        action.path = candidate.bundle.path;
        action.destination = candidate.bundle.destination;
        action.armedCombatUnit = candidate.actor.hasNativeWeapon;
        action.marginalValue = candidate.valuation.value();
        if (isTransportUnloadBundle(candidate.bundle))
        {
            action.actionId = QLatin1String(ACTION_ID_UNLOAD);
            action.serviceKind = ServiceActionKind::Unload;
            action.unloadSteps.reserve(candidate.bundle.components.size());
            for (const BundleComponent & comp : candidate.bundle.components)
            {
                std::int32_t cargoUid = NO_UNIT;
                const std::int32_t cargoKi = comp.service.cargoKnowledgeIndex != NO_UNIT
                    ? comp.service.cargoKnowledgeIndex
                    : ((comp.service.partnerUnitId != NO_UNIT && comp.service.partnerUnitId != candidate.bundle.unitId)
                           ? comp.service.partnerUnitId
                           : NO_UNIT);
                if (cargoKi != NO_UNIT)
                {
                    cargoUid = linkOf(links, cargoKi).engineUnitId;
                }
                action.unloadSteps.push_back(PlannedUnloadStep{
                    .cargoSlot = comp.service.cargoSlot,
                    .unloadTile = comp.service.unloadTile,
                    .cargoUnitId = cargoUid,
                });
            }
            if (!action.unloadSteps.empty())
            {
                action.target = action.unloadSteps.front().unloadTile;
                action.cargoSlot = action.unloadSteps.front().cargoSlot;
                if (action.unloadSteps.front().cargoUnitId != NO_UNIT &&
                    action.unloadSteps.front().cargoUnitId != engineUnitId)
                {
                    action.targetUnitId = action.unloadSteps.front().cargoUnitId;
                }
            }
            return action;
        }
        const BundleComponent* pComponent = singleComponentOf(candidate.bundle);
        if (pComponent == nullptr)
        {
            return action;
        }
        switch (pComponent->kind)
        {
            case ComponentKind::Fire:
            {
                if (isTerrainTargetId(pComponent->fire.targetUnitId))
                {
                    action.targetUnitId = pComponent->fire.targetUnitId;
                    action.target = pComponent->fire.targetTile != INVALID_TILE
                        ? pComponent->fire.targetTile
                        : decodeTerrainTargetTile(pComponent->fire.targetUnitId);
                }
                else
                {
                    const KnownUnitLink target = linkOf(links, pComponent->fire.targetUnitId);
                    action.targetUnitId = target.engineUnitId;
                    action.target = target.tile;
                }
                break;
            }
            case ComponentKind::Capture:
                action.target = candidate.bundle.destination;
                break;
            case ComponentKind::Service:
                action.serviceKind = pComponent->service.serviceKind;
                action.supportAction = pComponent->service.supportAction;
                switch (pComponent->service.serviceKind)
                {
                    case ServiceActionKind::Load:
                    {
                        const KnownUnitLink partner = linkOf(links, pComponent->service.partnerUnitId);
                        action.actionId = QLatin1String(ACTION_ID_LOAD);
                        action.targetUnitId = partner.engineUnitId;
                        action.target = candidate.bundle.destination;
                        break;
                    }
                    case ServiceActionKind::Unload:
                        action.actionId = QLatin1String(ACTION_ID_UNLOAD);
                        action.target = pComponent->service.unloadTile;
                        action.cargoSlot = pComponent->service.cargoSlot;
                        break;
                    case ServiceActionKind::SupportAll:
                        action.actionId = supportActionIdOf(pComponent->service.supportAction);
                        action.target = candidate.bundle.destination;
                        break;
                    case ServiceActionKind::SupportSingle:
                    {
                        const KnownUnitLink partner = linkOf(links, pComponent->service.partnerUnitId);
                        action.actionId = supportActionIdOf(pComponent->service.supportAction);
                        action.targetUnitId = partner.engineUnitId;
                        action.target = pComponent->service.supportTargetTile;
                        break;
                    }
                    case ServiceActionKind::Missile:
                        action.actionId = QLatin1String(ACTION_ID_MISSILE);
                        action.target = pComponent->service.missileTargetTile;
                        break;
                    case ServiceActionKind::Repair:
                    case ServiceActionKind::None:
                        break;
                }
                break;
        }
        return action;
    }

    bool isPlannableCandidate(const PlanActionIds & actionIds, std::span<const KnownUnitLink> links,
                                     const CandidateBundle & candidate)
    {
        const PlanBundleKind kind = planBundleKindOf(candidate.bundle);
        if (isTransportUnloadBundle(candidate.bundle))
        {
            for (std::size_t i = 0; i < candidate.bundle.components.size(); ++i)
            {
                const auto & s = candidate.bundle.components[i].service;
                if (s.cargoSlot < 0 || s.unloadTile == INVALID_TILE)
                {
                    return false;
                }
                for (std::size_t j = 0; j < i; ++j)
                {
                    if (candidate.bundle.components[j].service.unloadTile == s.unloadTile)
                    {
                        return false;
                    }
                }
            }
            return true;
        }
        const BundleComponent* pComponent = singleComponentOf(candidate.bundle);
        if (pComponent != nullptr && pComponent->kind == ComponentKind::Service)
        {
            if (pComponent->service.serviceKind == ServiceActionKind::Load)
            {
                const KnownUnitLink partner = linkOf(links, pComponent->service.partnerUnitId);
                return partner.engineUnitId != NO_UNIT && partner.tile != INVALID_TILE;
            }
            if (pComponent->service.serviceKind == ServiceActionKind::Unload)
            {
                return pComponent->service.cargoSlot >= 0 && pComponent->service.unloadTile != INVALID_TILE;
            }
            if (pComponent->service.serviceKind == ServiceActionKind::SupportAll)
            {
                return !supportActionIdOf(pComponent->service.supportAction).isEmpty();
            }
            if (pComponent->service.serviceKind == ServiceActionKind::SupportSingle)
            {
                const KnownUnitLink partner = linkOf(links, pComponent->service.partnerUnitId);
                return !supportActionIdOf(pComponent->service.supportAction).isEmpty() &&
                       partner.engineUnitId != NO_UNIT && pComponent->service.supportTargetTile != INVALID_TILE;
            }
            if (pComponent->service.serviceKind == ServiceActionKind::Missile)
            {
                return pComponent->service.missileTargetTile != INVALID_TILE;
            }
            return false;
        }
        if (planActionIdFor(actionIds, kind).isEmpty())
        {
            return false;
        }
        if (kind != PlanBundleKind::Fire && kind != PlanBundleKind::MoveAndFire)
        {
            return true;
        }
        if (pComponent == nullptr)
        {
            return false;
        }
        if (isTerrainTargetId(pComponent->fire.targetUnitId))
        {
            return pComponent->fire.targetTile != INVALID_TILE ||
                   decodeTerrainTargetTile(pComponent->fire.targetUnitId) != INVALID_TILE;
        }
        const KnownUnitLink target = linkOf(links, pComponent->fire.targetUnitId);
        return target.engineUnitId != NO_UNIT && target.tile != INVALID_TILE;
    }

    ReservationResult claimFor(TurnPlan & plan, std::int32_t actionIndex, const CandidateBundle & candidate,
                                      std::optional<std::int32_t> replayDamage)
    {
        const PlannedAction & action = plan.action(actionIndex);
        const BundleComponent* pComponent = singleComponentOf(candidate.bundle);
        const bool isLoad = pComponent != nullptr && pComponent->kind == ComponentKind::Service &&
            pComponent->service.serviceKind == ServiceActionKind::Load;
        const bool isUnload = isTransportUnloadBundle(candidate.bundle);
        if (!isLoad)
        {
            const ReservationResult destination = plan.claimDestination(actionIndex, action.destination);
            if (destination != ReservationResult::Granted)
            {
                return destination;
            }
        }
        if (isUnload)
        {
            for (const BundleComponent & comp : candidate.bundle.components)
            {
                if (comp.service.unloadTile == INVALID_TILE)
                {
                    return ReservationResult::Invalid;
                }
                const ReservationResult r = plan.claimDestination(actionIndex, comp.service.unloadTile);
                if (r != ReservationResult::Granted)
                {
                    return r;
                }
            }
            return ReservationResult::Granted;
        }
        if (pComponent == nullptr)
        {
            return ReservationResult::Granted;
        }
        switch (pComponent->kind)
        {
            case ComponentKind::Fire:
                if (replayDamage &&
                    (*replayDamage < 0 || *replayDamage > pComponent->fire.damageSteps))
                {
                    return ReservationResult::Invalid;
                }
                return plan
                    .claimAttack(actionIndex, action.targetUnitId, pComponent->fire.targetHpSteps,
                                  replayDamage.value_or(pComponent->fire.damageSteps))
                    .result;
            case ComponentKind::Capture:
                return plan.claimCapture(actionIndex, action.destination);
            case ComponentKind::Service:
                if (isLoad)
                {
                    return plan.claimService(
                        actionIndex, action.targetUnitId, std::max<std::int32_t>(1, pComponent->service.transportSlotsAvailable));
                }
                if (isUnload)
                {
                    if (action.target == INVALID_TILE)
                    {
                        return ReservationResult::Invalid;
                    }
                    return plan.claimDestination(actionIndex, action.target);
                }
                if (pComponent->service.serviceKind == ServiceActionKind::SupportAll ||
                    pComponent->service.serviceKind == ServiceActionKind::Missile)
                {
                    return ReservationResult::Granted;
                }
                if (pComponent->service.serviceKind == ServiceActionKind::SupportSingle)
                {
                    return plan.claimService(actionIndex, action.targetUnitId, 1);
                }
                break;
        }
        return ReservationResult::Invalid;
    }

    ReservationResult claimOrRollback(TurnPlan & plan, std::int32_t actionIndex, const PlannedAction & action,
                                             const CandidateBundle & candidate)
    {
        const ReservationResult result = claimFor(plan, actionIndex, candidate);
        if (result != ReservationResult::Granted)
        {
            plan.replan(actionIndex, action);
        }
        return result;
    }

    ReservationResult installCandidate(TurnPlan & plan, std::int32_t actionIndex, const PlannedAction & action,
                                              const CandidateBundle & candidate)
    {
        if (!plan.replan(actionIndex, action).accepted)
        {
            return ReservationResult::Invalid;
        }
        return claimOrRollback(plan, actionIndex, action, candidate);
    }

    void countRejection(AssignmentStats & stats, ReservationResult result)
    {
        switch (result)
        {
            case ReservationResult::Granted:
                break;
            case ReservationResult::Conflict:
                ++stats.conflicts;
                break;
            case ReservationResult::Overkill:
                ++stats.overkillRejections;
                break;
            case ReservationResult::StaleTarget:
                ++stats.staleRejections;
                break;
            case ReservationResult::Invalid:
                ++stats.invalidActions;
                break;
        }
    }

    std::vector<std::int32_t> plannableCandidateOrder(const PlanActionIds & actionIds,
                                                            std::span<const KnownUnitLink> links,
                                                            const std::vector<CandidateBundle> & candidates,
                                                            AssignmentStats & stats)
    {
        std::vector<std::int32_t> order;
        order.reserve(candidates.size());
        for (std::size_t slot = 0; slot < candidates.size(); ++slot)
        {
            ++stats.candidates;
            if (!isPlannableCandidate(actionIds, links, candidates[slot]))
            {
                ++stats.unsupportedCandidates;
                continue;
            }
            order.push_back(static_cast<std::int32_t>(slot));
        }
        std::stable_sort(order.begin(), order.end(), CandidateValueOrder{&candidates});
        return order;
    }

    bool replanAction(TurnPlan & plan, std::int32_t actionIndex, const PlanActionIds & actionIds,
                             std::span<const KnownUnitLink> links, const std::vector<CandidateBundle> & candidates,
                             AssignmentStats & stats, DecisionTrace* pTrace,
                             std::int32_t* pSelectedCandidate)
    {
        const std::vector<std::int32_t> order = plannableCandidateOrder(actionIds, links, candidates, stats);
        const std::int32_t engineUnitId = plan.action(actionIndex).unitId;
        for (const std::int32_t slot : order)
        {
            const CandidateBundle & candidate = candidates[static_cast<std::size_t>(slot)];
            const PlannedAction action = plannedActionFrom(actionIds, links, engineUnitId, candidate);
            const ReservationResult claim = installCandidate(plan, actionIndex, action, candidate);
            if (pTrace != nullptr)
            {
                pTrace->record(
                    QStringLiteral("REPLAN_CANDIDATE"),
                    QStringLiteral(
                        "actor=%1 actionIndex=%2 candidate=%3 generated=%4 kind=%5 destination=%6 claim=%7 selected=%8")
                        .arg(engineUnitId)
                        .arg(actionIndex)
                        .arg(slot)
                        .arg(candidate.generationIndex)
                        .arg(traceBundleKind(
                            planBundleKindOf(candidate.bundle)))
                        .arg(traceTile(
                            candidate.bundle.destination))
                        .arg(traceReservationResult(claim))
                        .arg(traceBool(
                            claim == ReservationResult::Granted)));
            }
            if (claim == ReservationResult::Granted)
            {
                if (pSelectedCandidate != nullptr)
                {
                    *pSelectedCandidate = slot;
                }
                return true;
            }
            countRejection(stats, claim);
        }
        if (pSelectedCandidate != nullptr)
        {
            *pSelectedCandidate = -1;
        }
        plan.markFailed(actionIndex);
        return false;
    }

    std::vector<OccupancyEntry> planOccupancy(const TurnPlan & plan)
    {
        std::vector<OccupancyEntry> occupancy;
        for (std::int32_t index = 0; index < plan.actionCount(); ++index)
        {
            const PlannedAction & action = plan.action(index);
            if (isLiveState(action.state))
            {
                occupancy.push_back(OccupancyEntry{
                    action.unitId,
                    action.path.empty() ? INVALID_TILE : action.path.front(),
                });
            }
        }
        return occupancy;
    }

}
