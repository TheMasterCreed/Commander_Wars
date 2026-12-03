#include "ai/coordinator/engineactionbuilder.h"

#include <utility>

#include <QPoint>

#include "ai/coordinator/bundlebuilder.h"
#include "ai/coordinator/damageoracle.h"
#include "ai/coreai.h"
#include "coreengine/globalutils.h"
#include "coreengine/memorymanagement.h"
#include "game/gamemap.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"
#include "game/unitpathfindingsystem.h"

namespace
{
constexpr bool EMPTY_FIELD_ACTION = false;

enum class ActionPayloadKind
{
    None,
    Unload,
    TileOnly,
    AlliedUnitTarget,
    Fire,
};

bool isFireAction(Coordinator::PlanBundleKind kind)
{
    return kind == Coordinator::PlanBundleKind::Fire ||
           kind == Coordinator::PlanBundleKind::MoveAndFire;
}

ActionPayloadKind classifyPayloadKind(const Coordinator::PlannedAction & planned)
{
    if (planned.actionId == CoreAI::ACTION_UNLOAD)
    {
        return ActionPayloadKind::Unload;
    }
    if (planned.actionId == CoreAI::ACTION_MISSILE)
    {
        return ActionPayloadKind::TileOnly;
    }
    if (planned.actionId == CoreAI::ACTION_SUPPORTSINGLE_REPAIR ||
        planned.actionId == CoreAI::ACTION_SUPPORTSINGLE_FREEREPAIR ||
        planned.actionId == CoreAI::ACTION_SUPPORTSINGLE_SUPPLY)
    {
        return ActionPayloadKind::AlliedUnitTarget;
    }
    if (isFireAction(planned.kind))
    {
        return ActionPayloadKind::Fire;
    }
    return ActionPayloadKind::None;
}

qint32 liveUnitIdAt(GameMap & map, Coordinator::TilePoint tile)
{
    if (!map.onMap(tile.x, tile.y))
    {
        return Coordinator::NO_UNIT;
    }
    Terrain* pTerrain = map.getTerrain(tile.x, tile.y);
    if (pTerrain == nullptr || pTerrain->getUnit() == nullptr)
    {
        return Coordinator::NO_UNIT;
    }
    return pTerrain->getUnit()->getUniqueID();
}

Unit* resolveActor(GameMap & map, Player & player, qint32 unitId, Coordinator::TilePoint origin)
{
    Unit* pUnit = nullptr;
    if (map.onMap(origin.x, origin.y))
    {
        Terrain * pTerrain = map.getTerrain(origin.x, origin.y);
        Unit * pAtOrigin = pTerrain != nullptr ? pTerrain->getUnit() : nullptr;
        if (pAtOrigin != nullptr && pAtOrigin->getUniqueID() == unitId)
        {
            pUnit = pAtOrigin;
        }
    }
    if (pUnit == nullptr)
    {
        pUnit = map.getUnit(unitId);
    }
    if (pUnit == nullptr || pUnit->getOwner() != &player)
    {
        return nullptr;
    }
    return pUnit;
}

Coordinator::EngineActionBuildResult reject(Coordinator::EngineActionFailure failure)
{
    return Coordinator::EngineActionBuildResult{spGameAction(), failure};
}

Coordinator::EngineActionBuildResult finalizeTargetTileStep(
    spGameAction pAction, Coordinator::TilePoint target)
{
    pAction->writeDataInt32(target.x);
    pAction->writeDataInt32(target.y);
    pAction->setInputStep(pAction->getInputStep() + 1);
    if (!pAction->isFinalStep() || !pAction->canBePerformed())
    {
        return reject(Coordinator::EngineActionFailure::InvalidTargetStep);
    }
    return Coordinator::EngineActionBuildResult{std::move(pAction), Coordinator::EngineActionFailure::None};
}

Coordinator::EngineActionBuildResult buildUnloadPayload(
    GameMap & map, const Unit & unit, const Coordinator::PlannedAction & planned, spGameAction pAction)
{
    std::vector<Coordinator::PlannedUnloadStep> steps = planned.unloadSteps;
    if (steps.empty())
    {
        steps.push_back(Coordinator::PlannedUnloadStep{
            .cargoSlot = planned.cargoSlot,
            .unloadTile = planned.target,
            .cargoUnitId = planned.targetUnitId,
        });
    }
    std::vector<qint32> usedSlots;
    std::vector<Coordinator::TilePoint> usedTiles;
    usedSlots.reserve(steps.size());
    usedTiles.reserve(steps.size());
    for (const Coordinator::PlannedUnloadStep & step : steps)
    {
        qint32 resolvedSlot = step.cargoSlot;
        if (step.cargoUnitId != Coordinator::NO_UNIT && step.cargoUnitId != unit.getUniqueID())
        {
            for (qint32 slot = 0; slot < unit.getLoadedUnitCount(); ++slot)
            {
                if (const Unit* pCargo = unit.getLoadedUnit(slot);
                    pCargo != nullptr && pCargo->getUniqueID() == step.cargoUnitId)
                {
                    resolvedSlot = slot;
                    break;
                }
            }
        }
        if (resolvedSlot < 0 || resolvedSlot >= unit.getLoadedUnitCount() ||
            std::ranges::find(usedSlots, resolvedSlot) != usedSlots.end() ||
            step.unloadTile == Coordinator::INVALID_TILE || !map.onMap(step.unloadTile.x, step.unloadTile.y) ||
            std::ranges::find(usedTiles, step.unloadTile) != usedTiles.end())
        {
            return reject(Coordinator::EngineActionFailure::TargetUnavailable);
        }
        usedSlots.push_back(resolvedSlot);
        usedTiles.push_back(step.unloadTile);
        pAction->writeDataString(QString::number(resolvedSlot));
        pAction->setInputStep(pAction->getInputStep() + 1);
        pAction->writeDataInt32(step.unloadTile.x);
        pAction->writeDataInt32(step.unloadTile.y);
        pAction->setInputStep(pAction->getInputStep() + 1);
    }
    if (!pAction->isFinalStep())
    {
        pAction->writeDataString(QString::fromLatin1(CoreAI::ACTION_WAIT));
        pAction->setInputStep(pAction->getInputStep() + 1);
    }
    if (!pAction->isFinalStep() || !pAction->canBePerformed())
    {
        return reject(Coordinator::EngineActionFailure::InvalidTargetStep);
    }
    return Coordinator::EngineActionBuildResult{std::move(pAction), Coordinator::EngineActionFailure::None};
}

Coordinator::EngineActionBuildResult buildFirePayload(
    GameMap & map, const Unit & unit, const Coordinator::PlannedAction & planned,
    std::optional<quint32> turnLuckNonce, spGameAction pAction)
{
    if (Coordinator::isTerrainTargetId(planned.targetUnitId))
    {
        if (!map.onMap(planned.target.x, planned.target.y))
        {
            return reject(Coordinator::EngineActionFailure::TargetUnavailable);
        }
        Terrain* pTargetTerrain = map.getTerrain(planned.target.x, planned.target.y);
        if (pTargetTerrain == nullptr || pTargetTerrain->getHp() <= 0 || pTargetTerrain->getUnit() != nullptr)
        {
            return reject(Coordinator::EngineActionFailure::TargetUnavailable);
        }
    }
    else if (liveUnitIdAt(map, planned.target) != planned.targetUnitId)
    {
        return reject(Coordinator::EngineActionFailure::TargetUnavailable);
    }
    std::optional<GlobalUtils::ScopedDeterministicSeed> rngScope;
    if (turnLuckNonce.has_value() && !Coordinator::isTerrainTargetId(planned.targetUnitId))
    {
        if (Terrain * pTargetTerrain = map.getTerrain(planned.target.x, planned.target.y);
            pTargetTerrain != nullptr && pTargetTerrain->getUnit() != nullptr)
        {
            const quint32 shotSeed = Coordinator::computePeekedShotSeed(
                *turnLuckNonce, unit.getUniqueID(), planned.destination, planned.target,
                unit.getHp(), pTargetTerrain->getUnit()->getHp());
            pAction->setSeed(shotSeed);
            rngScope.emplace(shotSeed);
        }
    }
    return finalizeTargetTileStep(std::move(pAction), planned.target);
}
}

Coordinator::EngineActionBuildResult Coordinator::buildEngineAction(
    GameMap & map, Player & player, const PlannedAction & planned, std::optional<quint32> turnLuckNonce)
{
    if (planned.actionId.isEmpty() || planned.path.empty())
    {
        return reject(EngineActionFailure::InvalidShape);
    }
    const TilePoint origin = planned.path.front();
    Unit* pUnit = resolveActor(map, player, planned.unitId, origin);
    if (pUnit == nullptr || pUnit->getHasMoved())
    {
        return reject(EngineActionFailure::ActorUnavailable);
    }
    if (pUnit->Unit::getX() != origin.x || pUnit->Unit::getY() != origin.y)
    {
        return reject(EngineActionFailure::OriginMismatch);
    }

    const std::vector<QPoint> enginePath = pathToEngineOrder(planned.path);
    qint32 moveCost = 0;
    if (enginePath.size() > 1)
    {
        UnitPathFindingSystem pfs(&map, pUnit, &player);
        moveCost = pfs.getCosts(enginePath);
    }
    spGameAction pAction = MemoryManagement::create<GameAction>(planned.actionId, &map);
    pAction->setTarget(QPoint(origin.x, origin.y));
    pAction->setMovepath(enginePath, moveCost);
    if (!pAction->canBePerformed(planned.actionId, EMPTY_FIELD_ACTION, &player))
    {
        return reject(EngineActionFailure::IllegalAction);
    }

    switch (classifyPayloadKind(planned))
    {
    case ActionPayloadKind::Unload:
        return buildUnloadPayload(map, *pUnit, planned, std::move(pAction));
    case ActionPayloadKind::TileOnly:
        if (planned.target == INVALID_TILE || !map.onMap(planned.target.x, planned.target.y))
        {
            return reject(EngineActionFailure::TargetUnavailable);
        }
        return finalizeTargetTileStep(std::move(pAction), planned.target);
    case ActionPayloadKind::AlliedUnitTarget:
        if (planned.target == INVALID_TILE || !map.onMap(planned.target.x, planned.target.y) ||
            liveUnitIdAt(map, planned.target) != planned.targetUnitId)
        {
            return reject(EngineActionFailure::TargetUnavailable);
        }
        return finalizeTargetTileStep(std::move(pAction), planned.target);
    case ActionPayloadKind::Fire:
        return buildFirePayload(map, *pUnit, planned, turnLuckNonce, std::move(pAction));
    case ActionPayloadKind::None:
        return EngineActionBuildResult{std::move(pAction), EngineActionFailure::None};
    }
    return EngineActionBuildResult{std::move(pAction), EngineActionFailure::None};
}
