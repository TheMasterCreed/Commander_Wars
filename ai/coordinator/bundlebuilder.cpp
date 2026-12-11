#include "ai/coordinator/bundlebuilder.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <tuple>
#include <utility>

#include <QPoint>
#include <QSet>

#include "ai/coordinator/combatmath.h"
#include "ai/coordinator/mobilityfieldcache.h"
#include "ai/coordinator/propertystockfield.h"
#include "ai/coordinator/decisiontrace.h"
#include "ai/coordinator/replyfactsbuilder.h"
#include "ai/coreai.h"

#include "coreengine/gameconsole.h"
#include "coreengine/interpreter.h"
#include "coreengine/memorymanagement.h"
#include "coreengine/settings.h"

#include "game/building.h"
#include "game/co.h"
#include "game/gameaction.h"
#include "game/gamemap.h"
#include "game/gamerules.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"
#include "game/victoryrule.h"
#include "ai/coordinator/unifiedspecialactions.h"

#include "gameinput/markedfielddata.h"

namespace
{
    using Coordinator::MilliFunds;
    using Coordinator::NO_SHOT_DISTANCE;
    using Coordinator::Side;
    using Coordinator::TilePoint;

    constexpr qint32 NO_MOVEMENT_COST = 0;
    // getAllNodePointsFast wants an exclusive cost bound.
    constexpr qint32 NODE_COST_BOUND_MARGIN = 1;
    // GameAction::canBePerformed asks whether the action targets an empty field.
    constexpr bool EMPTY_FIELD_ACTION = false;

    bool queryActionTerrainFlag(std::map<std::pair<QString, QString>, bool> & cache,
                                const QString & unitId, Unit* pUnit, Terrain* pTerrain,
                                GameMap & map, const char* actionId, const QString & fnName,
                                bool defaultValue)
    {
        if (pUnit == nullptr || pTerrain == nullptr)
        {
            return false;
        }
        const std::pair<QString, QString> key{unitId, pTerrain->getID()};
        if (const auto it = cache.find(key); it != cache.end())
        {
            return it->second;
        }
        Interpreter* pInterp = Interpreter::getInstance();
        bool ok = defaultValue;
        if (pInterp != nullptr)
        {
            QJSValueList args({JsThis::getJsThis(pUnit),
                               JsThis::getJsThis(pTerrain),
                               GameMap::getMapJsThis(&map)});
            const QJSValue ret = pInterp->doFunction(QLatin1String(actionId), fnName, args);
            if (ret.isBool())
            {
                ok = ret.toBool();
            }
        }
        cache.emplace(key, ok);
        return ok;
    }

    bool isUnloadDropBlockedByUnit(Unit* pActorUnit, Player & player, Unit* pAdjUnit,
                                   std::span<Unit* const> ignoredUnits)
    {
        if (pAdjUnit == nullptr || pAdjUnit == pActorUnit || pAdjUnit->isStealthed(&player))
        {
            return false;
        }
        for (Unit* pIgnored : ignoredUnits)
        {
            if (pAdjUnit == pIgnored)
            {
                return false;
            }
        }
        // Movable friendly allies can vacate the drop tile before the transport unloads.
        return !(pAdjUnit->getOwner() == &player && !pAdjUnit->getHasMoved() &&
                 pAdjUnit->getAiMode() == GameEnums::GameAi_Normal);
    }

    bool unitNeedsFuelOrAmmo(const Unit* pU)
    {
        if (pU == nullptr)
        {
            return false;
        }
        if (pU->getMaxFuel() > 0 && pU->getFuel() < pU->getMaxFuel())
        {
            return true;
        }
        if (pU->getMaxAmmo1() > 0 && pU->getAmmo1() < pU->getMaxAmmo1())
        {
            return true;
        }
        return pU->getMaxAmmo2() > 0 && pU->getAmmo2() < pU->getMaxAmmo2();
    }

    bool checkUnitActionLegalAt(GameMap & map, Player & player, const TilePoint & origin,
                                const QString & actionId, const std::vector<QPoint> & enginePath,
                                qint32 costs)
    {
        spGameAction pAction = MemoryManagement::create<GameAction>(actionId, &map);
        pAction->setTarget(QPoint(origin.x, origin.y));
        pAction->setMovepath(enginePath, costs);
        return pAction->canBePerformed(actionId, EMPTY_FIELD_ACTION, &player);
    }

    struct LegalUnloadDrop
    {
        qint32 slot{0};
        std::int32_t cargoKi{Coordinator::NO_UNIT};
        std::int32_t cargoHp{1};
        Coordinator::MilliFunds cargoCost{0};
        TilePoint adj{Coordinator::INVALID_TILE};
    };

    struct ConditionalCargoSpec
    {
        qint32 slot{0};
        std::int32_t cargoKi{Coordinator::NO_UNIT};
        Unit* pUnit{nullptr};
        std::int32_t hpSteps{1};
        Coordinator::MilliFunds cost{0};
        bool newlyLoaded{false};
    };

    struct MissileCenterScore
    {
        TilePoint tile{Coordinator::INVALID_TILE};
        Coordinator::MilliFunds net{0};
        Coordinator::MilliFunds enemyLoss{0};
    };

    bool compareMissileCenterScore(const MissileCenterScore & a, const MissileCenterScore & b)
    {
        if (a.net != b.net)
        {
            return a.net > b.net;
        }
        if (a.enemyLoss != b.enemyLoss)
        {
            return a.enemyLoss > b.enemyLoss;
        }
        if (a.tile.y != b.tile.y)
        {
            return a.tile.y < b.tile.y;
        }
        return a.tile.x < b.tile.x;
    }

    QString candidateActionId(
        Coordinator::PlanBundleKind kind)
    {
        switch (kind)
        {
            case Coordinator::PlanBundleKind::Wait:
            case Coordinator::PlanBundleKind::Move:
                return QString::fromLatin1(
                    CoreAI::ACTION_WAIT);
            case Coordinator::PlanBundleKind::Fire:
            case Coordinator::PlanBundleKind::MoveAndFire:
                return QString::fromLatin1(
                    CoreAI::ACTION_FIRE);
            case Coordinator::PlanBundleKind::Capture:
            case Coordinator::PlanBundleKind::MoveAndCapture:
                return QString::fromLatin1(
                    CoreAI::ACTION_CAPTURE);
            case Coordinator::PlanBundleKind::Service:
            case Coordinator::PlanBundleKind::MoveAndService:
            case Coordinator::PlanBundleKind::Compound:
                break;
        }
        return QStringLiteral("NONE");
    }

    struct ShotSource
    {
        std::int32_t unitIndex{Coordinator::NO_UNIT};
        Unit* pUnit{nullptr};
        TilePoint tile{Coordinator::INVALID_TILE};
        std::int32_t hpSteps{0};
        std::int32_t movementPoints{0};
        std::int32_t minRange{1};
        std::int32_t maxRange{1};
        bool canMoveAndFire{false};
        Side side{Side::Bystander};
    };

    struct VictimOverride
    {
        std::int32_t unitIndex{Coordinator::NO_UNIT};
        // Zero means the unit is gone, so it neither shoots nor can be shot at.
        std::int32_t hpSteps{0};
    };

    struct MoveOption
    {
        TilePoint destination{Coordinator::INVALID_TILE};
        std::vector<TilePoint> path;
        std::vector<QPoint> enginePath;
        qint32 costs{NO_MOVEMENT_COST};
        Unit *vacatingUnit{nullptr};
        Unit *clearingUnit{nullptr};
        std::vector<std::int32_t> requiredKilledEnemyIds;
        std::vector<std::int32_t> requiredKilledKnowledgeIndices;
    };

    // Nothing refuels between now and the shot, so the fuel left after moving caps next turn's reach.
    std::int32_t movedMovementPoints(const Coordinator::KnownUnit & known, qint32 spentCosts)
    {
        if (known.fuel < 0)
        {
            return known.movementPoints;
        }
        return std::min(known.movementPoints, std::max(known.fuel - spentCosts, 0));
    }

    bool mapHasPositionFireRangeModifier(GameMap & map)
    {
        Interpreter* pInterpreter = Interpreter::getInstance();
        if (pInterpreter == nullptr)
        {
            return true;
        }
        static const QString ENEMY_MIN_FIRERANGE_FUNCTION = QStringLiteral("getEnemyMinFirerangeModifier");
        JsCallbackRegistry & registry = pInterpreter->callbackRegistry();
        if (registry.anyTerrainHasCallback(JsCallbackId::GetFirerangeModifier) ||
            registry.anyTerrainHasCallback(JsCallbackId::GetMinFirerangeModifier))
        {
            return true;
        }
        QSet<QString> checkedEnemyMin;
        const qint32 playerCount = map.getPlayerCount();
        for (qint32 player = 0; player < playerCount; ++player)
        {
            Player* pPlayer = map.getPlayer(player);
            if (pPlayer == nullptr)
            {
                continue;
            }
            const qint32 coCount = pPlayer->getMaxCoCount();
            for (qint32 slot = 0; slot < coCount; ++slot)
            {
                CO* pCO = pPlayer->getCO(static_cast<quint8>(slot));
                if (pCO == nullptr)
                {
                    continue;
                }
                if (pCO->hasActivePerkCallback(pInterpreter, JsCallbackId::GetFirerangeModifier) ||
                    pCO->hasActivePerkCallback(pInterpreter, JsCallbackId::GetEnemyFirerangeModifier) ||
                    pCO->hasActivePerkCallback(pInterpreter, JsCallbackId::GetMinFirerangeModifier))
                {
                    return true;
                }
                const QString coId = pCO->getCoID();
                if (!coId.isEmpty() && !checkedEnemyMin.contains(coId))
                {
                    checkedEnemyMin.insert(coId);
                    if (pInterpreter->exists(coId, ENEMY_MIN_FIRERANGE_FUNCTION))
                    {
                        return true;
                    }
                }
                for (const QString & perk : pCO->getPerkList())
                {
                    if (perk.isEmpty() || checkedEnemyMin.contains(perk))
                    {
                        continue;
                    }
                    checkedEnemyMin.insert(perk);
                    if (pInterpreter->exists(perk, ENEMY_MIN_FIRERANGE_FUNCTION))
                    {
                        return true;
                    }
                }
            }
        }
        return false;
    }

    class CandidateBuilder
    {
    public:
        CandidateBuilder(const Coordinator::BundleBuildContext & context, Coordinator::BundleBuildStats & stats)
            : m_context(context),
              m_stats(stats),
              m_pCache(context.pCache != nullptr ? context.pCache : &m_ownedCache)
        {
            ensureCacheInitialized();
        }

        std::vector<Coordinator::CandidateBundle> build(std::int32_t actorUnitIndex,
                                                        std::optional<std::size_t> & todayCount);
        void appendBreakthrough(std::int32_t actorUnitIndex,
                                std::span<const Coordinator::KillableEnemyTarget> killableEnemies,
                                std::vector<Coordinator::CandidateBundle> & result,
                                std::optional<std::size_t> & todayCount);

    private:
        struct CaptureTraceFacts
        {
            std::int32_t propertyIndex{Coordinator::NO_PROPERTY_INDEX};
            std::int32_t stockColumn{Coordinator::NO_STOCK_COLUMN};
            std::int32_t existingPoints{0};
            std::int32_t rate{0};
        };

        void ensureCacheInitialized();
        void syncReachCacheEpoch();
        const std::vector<std::int32_t> & sideUnits(Side side) const;
        Unit* liveUnit(std::int32_t unitIndex);
        MilliFunds replacementCost(std::int32_t unitIndex, Unit & unit);
        bool describeShooter(std::int32_t unitIndex, std::int32_t hpSteps, const TilePoint & tile, ShotSource & shooter);
        const Coordinator::MobilityCostGrid* mobilityGridFor(std::int32_t unitIndex);
        const Coordinator::DistanceField & reachFrom(const ShotSource & shooter,
                                                     const Coordinator::MobilityCostGrid & grid);
        std::int32_t estimatedShotSteps(const ShotSource & shooter, Unit & victim, std::int32_t victimHpSteps,
                                        std::int32_t distance);
        std::vector<MilliFunds> nextShotSpan(const ShotSource & shooter, const VictimOverride & changed,
                                             std::int32_t excludedVictimIndex);
        std::vector<MilliFunds> enemyShotSpan(const ShotSource & actor, const VictimOverride & damaged);
        MilliFunds targetBestShot(std::int32_t targetUnitIndex, std::int32_t hpSteps, std::int32_t excludedVictimIndex);
        std::vector<MoveOption> collectMoveOptions(const ShotSource & actor, const Coordinator::SingleTurnMoveMap & pfs,
                                                   std::vector<MoveOption> & followOptions);
        void addCandidate(Coordinator::CandidateBundle && candidate,
                          std::vector<Coordinator::CandidateBundle> & result,
                          const CaptureTraceFacts* pCapture = nullptr);
        void addPositionalCandidates(const ShotSource & actor, const std::vector<MoveOption> & options,
                                     std::vector<Coordinator::CandidateBundle> & result);
        void addFireCandidates(const ShotSource & actor, const std::vector<MoveOption> & options,
                               std::vector<Coordinator::CandidateBundle> & result);
        void addFireCandidatesFrom(const ShotSource & actor, const MoveOption & option,
                                   std::vector<Coordinator::CandidateBundle> & result);
        void addCaptureCandidates(const ShotSource & actor, const std::vector<MoveOption> & options,
                                  std::vector<Coordinator::CandidateBundle> & result);
        void addTransportUnloadCandidates(const ShotSource & actor, const std::vector<MoveOption> & options,
                                          bool isFollow,
                                          std::vector<Coordinator::CandidateBundle> & result);
        void emitMultiUnloadBundles(const ShotSource & actor, const MoveOption & option,
                                    const std::vector<std::vector<LegalUnloadDrop>> & legalDropsBySlot,
                                    qint32 slotIdx, std::vector<const LegalUnloadDrop*> & chosen,
                                    std::vector<Coordinator::CandidateBundle> & result);
        void emitConditionalDropBundles(const ShotSource & actor, const MoveOption & option,
                                        const std::vector<ConditionalCargoSpec> & cargoSpecs,
                                        const std::vector<std::vector<TilePoint>> & dropsByCargo,
                                        qint32 freeSlots, std::size_t idx, qint32 usedNewSlots,
                                        std::vector<std::pair<std::size_t, TilePoint>> & chosenDrops,
                                        std::vector<Coordinator::CandidateBundle> & result);
        void addMissileCandidates(const ShotSource & actor, const std::vector<MoveOption> & options,
                                  bool isFollow,
                                  std::vector<Coordinator::CandidateBundle> & result);
        void addSupportCandidates(const ShotSource & actor, const std::vector<MoveOption> & options,
                                  bool isFollow,
                                  std::vector<Coordinator::CandidateBundle> & result);
        void addTransportCandidates(const ShotSource & actor, const std::vector<MoveOption> & options,
                                    const Coordinator::SingleTurnMoveMap & pfs,
                                    std::vector<Coordinator::CandidateBundle> & result);
        const std::vector<TilePoint> & transportRendezvousTiles(std::int32_t transportKi, Unit & transport);
        const Coordinator::PropertyFacts* propertyAt(const TilePoint & tile) const;
        Coordinator::CandidateBundle makeCandidate(const ShotSource & actor, const MoveOption & option,
                                                   std::int32_t actorHpStepsAfter, const VictimOverride & damaged);

        const Coordinator::BundleBuildContext & m_context;
        Coordinator::BundleBuildStats & m_stats;
        Coordinator::BundleBuildCache m_ownedCache;
        Coordinator::BundleBuildCache* m_pCache{nullptr};
        std::vector<MilliFunds> m_actorShotsAtOrigin;
        std::vector<MilliFunds> m_enemyShotsAtOrigin;
        std::map<std::tuple<std::int32_t, std::int32_t, std::int32_t, std::int32_t>, std::vector<MilliFunds>> m_destActorShotsCache;
        std::map<std::tuple<std::int32_t, std::int32_t, std::int32_t>, std::vector<MilliFunds>> m_destEnemyShotsCache;
        std::map<std::pair<std::int32_t, std::int32_t>, std::int8_t> m_directBaseDamagePositive;
        std::map<std::int32_t, std::vector<TilePoint>> m_transportRendezvousTilesCache;
        std::int32_t m_generationIndex{0};
        std::int32_t m_actorEngineUnitId{Coordinator::NO_UNIT};
        Unit* m_pActor{nullptr};
        bool m_actorOnActiveFriendlyProduction{false};
        std::int8_t m_actorHasDirectWeapon{-1};
    };

    void CandidateBuilder::ensureCacheInitialized()
    {
        syncReachCacheEpoch();
        if (m_pCache->initialized)
        {
            return;
        }
        const std::vector<Coordinator::KnownUnit> & units = m_context.knowledge.units();
        for (std::size_t i = 0; i < units.size(); ++i)
        {
            const Coordinator::KnownUnit & unit = units[i];
            if (unit.carrier != Coordinator::KnownUnit::NO_CARRIER)
            {
                continue;
            }
            const Side side = Coordinator::sideOf(m_context.knowledge.relation(unit.ownerId));
            if (side == Side::Ours)
            {
                m_pCache->oursUnits.push_back(static_cast<std::int32_t>(i));
            }
            else if (side == Side::Theirs)
            {
                m_pCache->theirsUnits.push_back(static_cast<std::int32_t>(i));
            }
        }
        m_pCache->breakableTerrainTiles.clear();
        for (std::int32_t y = 0; y < m_context.knowledge.height(); ++y)
        {
            for (std::int32_t x = 0; x < m_context.knowledge.width(); ++x)
            {
                Terrain * pTerrain = m_context.map.getTerrain(x, y);
                if (pTerrain == nullptr || pTerrain->getUnit() != nullptr)
                    continue;
                Building * pBld = pTerrain->getBuilding();
                const bool attackableBuilding = pBld != nullptr && pBld->getHp() > 0 &&
                    (pBld->getOwner() == nullptr ||
                     m_context.knowledge.relation(pBld->getOwner()->getPlayerID()) == Coordinator::Relation::Enemy);
                if ((pTerrain->getHp() > 0 && pBld == nullptr) || attackableBuilding)
                    m_pCache->breakableTerrainTiles.push_back(TilePoint{x, y});
            }
        }
        m_pCache->positionFireRangeFixed = !mapHasPositionFireRangeModifier(m_context.map);
        m_pCache->initialized = true;
    }

    void CandidateBuilder::syncReachCacheEpoch()
    {
        const qint32 epochChanges = m_context.mobility.epochChangeCount();
        if (m_pCache->mobilityEpochChanges != epochChanges)
        {
            m_pCache->mobilityGrids.clear();
            m_pCache->reachFields.clear();
            m_pCache->mobilityEpochChanges = epochChanges;
        }
    }

    const std::vector<std::int32_t> & CandidateBuilder::sideUnits(Side side) const
    {
        static const std::vector<std::int32_t> EMPTY;
        if (side == Side::Ours)
        {
            return m_pCache->oursUnits;
        }
        if (side == Side::Theirs)
        {
            return m_pCache->theirsUnits;
        }
        return EMPTY;
    }

    Unit* CandidateBuilder::liveUnit(std::int32_t unitIndex)
    {
        const std::vector<Coordinator::KnownUnit> & units = m_context.knowledge.units();
        if (unitIndex < 0 || unitIndex >= static_cast<std::int32_t>(units.size()))
        {
            return nullptr;
        }
        return Coordinator::liveUnitFor(m_context.map, units[static_cast<std::size_t>(unitIndex)]);
    }

    MilliFunds CandidateBuilder::replacementCost(std::int32_t unitIndex, Unit & unit)
    {
        const auto known = m_pCache->replacementCosts.find(unitIndex);
        if (known != m_pCache->replacementCosts.end())
        {
            return known->second;
        }
        const MilliFunds cost = Coordinator::toMilliFunds(unit.getUnitCosts());
        m_pCache->replacementCosts.emplace(unitIndex, cost);
        return cost;
    }

    bool CandidateBuilder::describeShooter(std::int32_t unitIndex, std::int32_t hpSteps, const TilePoint & tile,
                                           ShotSource & shooter)
    {
        Unit* pUnit = liveUnit(unitIndex);
        if (pUnit == nullptr)
        {
            ++m_stats.missingUnits;
            AI_CONSOLE_PRINT("Coordinator::buildCandidateBundles() no live unit for index " +
                             QString::number(unitIndex), GameConsole::eWARNING);
            return false;
        }
        const Coordinator::KnownUnit & known = m_context.knowledge.units()[static_cast<std::size_t>(unitIndex)];
        shooter = ShotSource{
            .unitIndex = unitIndex,
            .pUnit = pUnit,
            .tile = tile,
            .hpSteps = hpSteps,
            .movementPoints = known.movementPoints,
            .minRange = known.minRange,
            .maxRange = known.maxRange,
            .canMoveAndFire = known.canMoveAndFire,
            .side = Coordinator::sideOf(m_context.knowledge.relation(known.ownerId)),
        };
        return true;
    }

    const Coordinator::MobilityCostGrid* CandidateBuilder::mobilityGridFor(std::int32_t unitIndex)
    {
        const Coordinator::KnownUnit & unit = m_context.knowledge.units()[static_cast<std::size_t>(unitIndex)];
        const std::pair<qint32, QString> key{unit.ownerId, unit.unitId};
        const auto cached = m_pCache->mobilityGrids.find(key);
        if (cached != m_pCache->mobilityGrids.end())
        {
            return cached->second;
        }
        Player* pOwner = m_context.map.getPlayer(unit.ownerId);
        if (pOwner == nullptr)
        {
            AI_CONSOLE_PRINT("Coordinator::buildCandidateBundles() no owner " + QString::number(unit.ownerId),
                             GameConsole::eERROR);
            return nullptr;
        }
        const Coordinator::MobilityCostGrid & grid = m_context.mobility.grid(m_context.map, *pOwner, unit.unitId);
        syncReachCacheEpoch();
        m_pCache->mobilityGrids.emplace(key, &grid);
        return &grid;
    }

    const Coordinator::DistanceField & CandidateBuilder::reachFrom(const ShotSource & shooter,
                                                                   const Coordinator::MobilityCostGrid & grid)
    {
        const std::int32_t maxDistance = std::max(shooter.movementPoints, 0);
        const Coordinator::BundleBuildCache::ReachKey key{&grid, shooter.tile.x, shooter.tile.y, maxDistance};
        const auto known = m_pCache->reachFields.find(key);
        if (known != m_pCache->reachFields.end())
        {
            return known->second;
        }
        ++m_stats.distanceFieldBuilds;
        Coordinator::DistanceField field = Coordinator::DistanceField::build(
            grid, {shooter.tile}, Coordinator::FieldExpansion::FromSources, maxDistance);
        return m_pCache->reachFields.emplace(key, std::move(field)).first->second;
    }

    std::int32_t CandidateBuilder::estimatedShotSteps(const ShotSource & shooter, Unit & victim,
                                                      std::int32_t victimHpSteps, std::int32_t distance)
    {
        return Coordinator::damageStepsFrom(
            victimHpSteps, Coordinator::scaledBaseDamage(m_context.oracle, *shooter.pUnit, shooter.hpSteps,
                                                         shooter.minRange, shooter.maxRange, victim, distance));
    }

    std::vector<MilliFunds> CandidateBuilder::nextShotSpan(const ShotSource & shooter, const VictimOverride & changed,
                                                           std::int32_t excludedVictimIndex)
    {
        std::vector<MilliFunds> span;
        if (shooter.hpSteps <= 0 || shooter.side == Side::Bystander || !shooter.pUnit->hasWeapons())
        {
            return span;
        }
        const Side victimSide = Coordinator::opposingSide(shooter.side);
        const std::vector<std::int32_t> & targets = sideUnits(victimSide);
        if (targets.empty())
        {
            return span;
        }
        const std::vector<Coordinator::KnownUnit> & units = m_context.knowledge.units();
        const Coordinator::MobilityCostGrid* pGrid = nullptr;
        bool gridResolved = false;
        const Coordinator::DistanceField* pReach = nullptr;
        const std::int32_t maxReachDistance =
            std::max(shooter.movementPoints, 0) + std::max(shooter.maxRange, 0);
        for (const std::int32_t targetIndex : targets)
        {
            // The attacker's own safety is already the exposure term, so its shot is not priced here too.
            if (targetIndex == excludedVictimIndex)
            {
                continue;
            }
            const Coordinator::KnownUnit & victim = units[static_cast<std::size_t>(targetIndex)];
            std::int32_t victimHpSteps = victim.hpRounded;
            if (targetIndex == changed.unitIndex)
            {
                victimHpSteps = changed.hpSteps;
            }
            if (victimHpSteps <= 0)
            {
                continue;
            }
            const TilePoint victimTile{victim.x, victim.y};
            std::int32_t distance = NO_SHOT_DISTANCE;
            if (!shooter.canMoveAndFire)
            {
                distance = Coordinator::stationaryShotDistance(shooter.tile, victimTile, shooter.minRange,
                                                               shooter.maxRange);
            }
            else
            {
                if (!gridResolved)
                {
                    pGrid = mobilityGridFor(shooter.unitIndex);
                    gridResolved = true;
                }
                if (pGrid == nullptr)
                {
                    continue;
                }
                if (!pGrid->hasZeroCost() &&
                    Coordinator::manhattanDistance(shooter.tile, victimTile) > maxReachDistance)
                {
                    continue;
                }
                if (shooter.minRange == 1 && shooter.maxRange == 1)
                {
                    const auto dKey = std::pair{shooter.unitIndex, targetIndex};
                    auto [dIt, dFresh] = m_directBaseDamagePositive.try_emplace(dKey, std::int8_t{-1});
                    if (dFresh)
                    {
                        if (Unit* pV = liveUnit(targetIndex); pV != nullptr)
                        {
                            const double baseDmg = m_context.oracle.baseDamageAgainst(
                                *shooter.pUnit, *pV, 1, 1, 1);
                            dIt->second = baseDmg > 0.0 ? std::int8_t{1} : std::int8_t{0};
                        }
                    }
                    if (dIt->second == 0)
                    {
                        continue;
                    }
                }
                if (pReach == nullptr)
                {
                    pReach = &reachFrom(shooter, *pGrid);
                }
                distance = Coordinator::movedShotDistance(*pReach, shooter.movementPoints, shooter.minRange,
                                                          shooter.maxRange, victimTile);
            }
            if (distance == NO_SHOT_DISTANCE)
            {
                continue;
            }
            Unit* pVictim = liveUnit(targetIndex);
            if (pVictim == nullptr)
            {
                ++m_stats.missingUnits;
                continue;
            }
            const std::int32_t steps = estimatedShotSteps(shooter, *pVictim, victimHpSteps, distance);
            if (steps <= 0)
            {
                continue;
            }
            span.push_back(Coordinator::bookDamage(replacementCost(targetIndex, *pVictim), steps));
        }
        return span;
    }

    // Hp lives in whole steps here, so damageStepsFrom already caps a shot at what the actor still has.
    std::vector<MilliFunds> CandidateBuilder::enemyShotSpan(const ShotSource & actor, const VictimOverride & damaged)
    {
        std::vector<MilliFunds> span;
        if (actor.hpSteps <= 0)
        {
            return span;
        }
        const MilliFunds actorCost = replacementCost(actor.unitIndex, *actor.pUnit);
        const Coordinator::TerrainDefenseRule defRule =
            Coordinator::projectedTerrainRule(m_context.map, *actor.pUnit, actor.tile);
        const std::int32_t horizonTurns = m_context.propertyStock.horizonTurns();
        const std::int32_t capPoints = m_context.propertyStock.capturePointsToCapture();
        Coordinator::forEachEnemyShot(
            m_context.knowledge.units(), m_context.enemyReach, actor.tile, damaged.unitIndex, damaged.hpSteps,
            [&](const Coordinator::EnemyShot & shot)
            {
                ShotSource enemy;
                if (!describeShooter(shot.unitIndex, shot.hpSteps, shot.tile, enemy) ||
                    shot.distance == NO_SHOT_DISTANCE)
                {
                    return;
                }
                const double baseDamage = m_context.oracle.baseDamageAgainst(
                    *enemy.pUnit, *actor.pUnit, shot.distance, enemy.minRange, enemy.maxRange);
                const std::int32_t steps = baseDamage > 0.0
                    ? Coordinator::damageStepsFrom(
                          actor.hpSteps,
                          Coordinator::terrainReducedDamage(
                              defRule, baseDamage, static_cast<double>(enemy.hpSteps), actor.hpSteps))
                    : 0;
                if (steps <= 0)
                {
                    return;
                }
                const MilliFunds shotCap = Coordinator::bookDamage(actorCost, steps);
                // Omit shots that force an actively capturing enemy to forfeit more capture stream than the shot deals.
                const std::int32_t propIdx = m_context.propertyStock.propertyIndexAt(enemy.tile);
                const std::int32_t slot = m_context.propertyStock.columnSlotAt(enemy.tile);
                if (propIdx != Coordinator::NO_PROPERTY_INDEX && slot != Coordinator::NO_STOCK_COLUMN &&
                    static_cast<std::size_t>(propIdx) < m_context.properties.size())
                {
                    const Coordinator::PropertyFacts & facts =
                        m_context.properties[static_cast<std::size_t>(propIdx)];
                    const bool capturing = Coordinator::shooterCapturingHere(
                        facts.capturerIndex, facts.capturePoints, shot.unitIndex);
                    if (capturing)
                    {
                        const bool mustMove = Coordinator::shooterMustMove(
                            enemy.tile, actor.tile, enemy.minRange, enemy.maxRange);
                        const Coordinator::CaptureInterruption interruption =
                            Coordinator::captureInterruption(capturing, mustMove);
                        const Coordinator::KnownUnit & enemyKnown =
                            m_context.knowledge.units()[static_cast<std::size_t>(shot.unitIndex)];
                        const MilliFunds capLoss = Coordinator::scalePaybackToRelevanceHorizon(
                            Coordinator::forgoneCaptureStream(
                                m_context.propertyStock.enemyColumn(slot), facts.capturePoints, enemyKnown.captureRate,
                                interruption, capPoints, horizonTurns),
                            horizonTurns);
                        if (capLoss >= shotCap)
                        {
                            return;
                        }
                    }
                }
                span.push_back(shotCap);
            });
        return span;
    }

    MilliFunds CandidateBuilder::targetBestShot(std::int32_t targetUnitIndex, std::int32_t hpSteps,
                                                std::int32_t excludedVictimIndex)
    {
        if (hpSteps <= 0)
        {
            return 0;
        }
        const Coordinator::BundleBuildCache::ShotKey key{targetUnitIndex, hpSteps, excludedVictimIndex};
        const auto known = m_pCache->targetBestShots.find(key);
        if (known != m_pCache->targetBestShots.end())
        {
            return known->second;
        }
        const Coordinator::KnownUnit & target = m_context.knowledge.units()[static_cast<std::size_t>(targetUnitIndex)];
        ShotSource shooter;
        MilliFunds best = 0;
        if (describeShooter(targetUnitIndex, hpSteps, TilePoint{target.x, target.y}, shooter))
        {
            best = Coordinator::bestShot(nextShotSpan(shooter, VictimOverride{}, excludedVictimIndex));
        }
        m_pCache->targetBestShots.emplace(key, best);
        return best;
    }

    std::vector<MoveOption> CandidateBuilder::collectMoveOptions(const ShotSource & actor,
                                                                 const Coordinator::SingleTurnMoveMap & pfs,
                                                                 std::vector<MoveOption> & followOptions)
    {
        std::vector<MoveOption> options;
        MoveOption stay;
        stay.destination = actor.tile;
        stay.path.push_back(actor.tile);
        stay.enginePath.push_back(QPoint(actor.tile.x, actor.tile.y));
        options.push_back(std::move(stay));
        for (const QPoint & node : pfs.getAllNodePointsFast(actor.movementPoints + NODE_COST_BOUND_MARGIN))
        {
            const TilePoint destination{node.x(), node.y()};
            if (destination == actor.tile)
            {
                continue;
            }
            Terrain* pTerrain = m_context.map.getTerrain(destination.x, destination.y);
            if (pTerrain == nullptr)
            {
                continue;
            }
            Unit* pDestUnit = pTerrain->getUnit();
            if (pDestUnit != nullptr && pDestUnit->isStealthed(&m_context.player))
            {
                pDestUnit = nullptr;
            }
            const bool follows = pDestUnit != nullptr;
            if (follows && !Coordinator::followTileOffered(m_context.followTiles, destination, actor.tile))
            {
                continue;
            }
            MoveOption option;
            option.destination = destination;
            option.enginePath = pfs.getPathFast(destination.x, destination.y);
            if (option.enginePath.empty())
            {
                continue;
            }
            option.costs = pfs.getCosts(option.enginePath);
            option.path = Coordinator::pathFromEngineOrder(option.enginePath);
            if (follows)
            {
                option.vacatingUnit = pDestUnit;
                followOptions.push_back(std::move(option));
            }
            else
            {
                options.push_back(std::move(option));
            }
        }
        return options;
    }

    // Ranges stay the origin's, since a destination's own range hooks would need the unit standing there.
    Coordinator::CandidateBundle CandidateBuilder::makeCandidate(const ShotSource & actor, const MoveOption & option,
                                                                 std::int32_t actorHpStepsAfter,
                                                                 const VictimOverride & damaged)
    {
        Coordinator::CandidateBundle candidate;
        candidate.bundle.unitId = actor.unitIndex;
        candidate.bundle.origin = actor.tile;
        candidate.bundle.destination = option.destination;
        candidate.bundle.path = option.path;
        candidate.movementCost = option.costs;
        const qint32 fuelMod = actor.pUnit != nullptr ? actor.pUnit->getMovementFuelCostModifier(option.costs) : 0;
        candidate.movementFuelCost = std::max<std::int32_t>(0, option.costs + fuelMod);
        candidate.vacatesActiveFriendlyProduction =
            m_actorOnActiveFriendlyProduction &&
            option.destination != actor.tile;
        candidate.requiredKilledEnemyIds = option.requiredKilledEnemyIds;
        candidate.requiredKilledKnowledgeIndices = option.requiredKilledKnowledgeIndices;
        candidate.actor = Coordinator::ActorFacts{
            .replacementCost = replacementCost(actor.unitIndex, *actor.pUnit),
            .hpSteps = actor.hpSteps,
            .hasNativeWeapon = actor.pUnit != nullptr && actor.pUnit->hasWeapons(),
        };
        candidate.actorNextShotsAtOrigin = m_actorShotsAtOrigin;
        candidate.enemyShotsOnActorAtOrigin = m_enemyShotsAtOrigin;
        if (actorHpStepsAfter > 0)
        {
            const Coordinator::KnownUnit & known = m_context.knowledge.units()[static_cast<std::size_t>(actor.unitIndex)];
            ShotSource moved = actor;
            moved.tile = option.destination;
            moved.hpSteps = actorHpStepsAfter;
            moved.movementPoints = movedMovementPoints(known, option.costs);
            if (damaged.unitIndex == Coordinator::NO_UNIT)
            {
                const auto aKey = std::tuple{option.destination.x, option.destination.y, moved.movementPoints, actorHpStepsAfter};
                auto [aIt, aFresh] = m_destActorShotsCache.try_emplace(aKey);
                if (aFresh)
                {
                    aIt->second = nextShotSpan(moved, damaged, Coordinator::NO_UNIT);
                }
                candidate.actorNextShotsAtDestination = aIt->second;
                const auto eKey = std::tuple{option.destination.x, option.destination.y, actorHpStepsAfter};
                auto [eIt, eFresh] = m_destEnemyShotsCache.try_emplace(eKey);
                if (eFresh)
                {
                    eIt->second = enemyShotSpan(moved, damaged);
                }
                candidate.enemyShotsOnActorAtDestination = eIt->second;
            }
            else
            {
                candidate.actorNextShotsAtDestination = nextShotSpan(moved, damaged, Coordinator::NO_UNIT);
                candidate.enemyShotsOnActorAtDestination = enemyShotSpan(moved, damaged);
            }
        }
        return candidate;
    }

    void CandidateBuilder::addCandidate(
        Coordinator::CandidateBundle && candidate,
        std::vector<Coordinator::CandidateBundle> & result,
        const CaptureTraceFacts* pCapture)
    {
        if (m_context.pTrace != nullptr)
        {
            candidate.generationIndex = m_generationIndex;
            ++m_generationIndex;
        }
        candidate.valuation = Coordinator::valueBundle(candidate.bundle, candidate.actor,
                                                       Coordinator::positionFacts(candidate), m_context.valuation);
        ++m_stats.candidateCount;
        const bool valid = candidate.valuation.valid;
        if (m_context.pTrace != nullptr &&
            m_context.pTrace->candidateDetailsEnabled())
        {
            Coordinator::TilePoint target = Coordinator::INVALID_TILE;
            std::int32_t targetUnit = Coordinator::NO_UNIT;
            std::int32_t targetEngineUnit =
                Coordinator::NO_UNIT;
            const Coordinator::BundleComponent* pComponent =
                candidate.bundle.components.size() == 1
                    ? &candidate.bundle.components.front()
                    : nullptr;
            if (pComponent != nullptr)
            {
                if (pComponent->kind == Coordinator::ComponentKind::Fire)
                {
                    targetUnit = pComponent->fire.targetUnitId;
                    if (Coordinator::isTerrainTargetId(targetUnit))
                    {
                        target = pComponent->fire.targetTile != Coordinator::INVALID_TILE
                            ? pComponent->fire.targetTile
                            : Coordinator::decodeTerrainTargetTile(targetUnit);
                        targetEngineUnit = targetUnit;
                    }
                    else if (targetUnit >= 0 &&
                             targetUnit < static_cast<std::int32_t>(
                                              m_context.knowledge.units().size()))
                    {
                        const Coordinator::KnownUnit & known =
                            m_context.knowledge.units()[static_cast<std::size_t>(
                                targetUnit)];
                        target = Coordinator::TilePoint{known.x, known.y};
                        Unit* pTarget = liveUnit(targetUnit);
                        if (pTarget != nullptr)
                        {
                            targetEngineUnit =
                                pTarget->getUniqueID();
                        }
                    }
                }
                else if (pComponent->kind ==
                         Coordinator::ComponentKind::Capture)
                {
                    target = candidate.bundle.destination;
                }
            }
            const Coordinator::EconomicDelta & ledger =
                candidate.valuation.ledger;
            const Coordinator::ContinuationDelta & continuation =
                candidate.valuation.continuation;
            const Coordinator::PlanBundleKind kind =
                Coordinator::planBundleKindOf(
                    candidate.bundle);
            QString fields =
                QStringLiteral(
                    "actor=%1 actorKnowledge=%2 generated=%3 returned=%4 kind=%5 actionId=%6 origin=%7 destination=%8 target=%9 targetUnitKnowledge=%10 path=%11 movementCost=%12 validity=%13 ledgerIncome=%14 ledgerEnemyCapital=%15 ledgerFriendlyCapital=%16 ledgerActionCost=%17 ledgerResourceCost=%18 ledgerScriptedCapital=%19 ledgerRevaluation=%20 continuationTargetRemoved=%21 continuationPartner=%22 continuationProperty=%23 continuationRepositioning=%24 continuationExposure=%25 economicValue=%26 targetUnitEngine=%27 plannable=%28 support=%29")
                    .arg(m_actorEngineUnitId)
                    .arg(candidate.bundle.unitId)
                    .arg(candidate.generationIndex)
                    .arg(valid ? static_cast<std::int32_t>(result.size()) : -1)
                    .arg(Coordinator::traceBundleKind(kind))
                    .arg(candidateActionId(kind))
                    .arg(Coordinator::traceTile(candidate.bundle.origin))
                    .arg(Coordinator::traceTile(candidate.bundle.destination))
                    .arg(Coordinator::traceTile(target))
                    .arg(targetUnit)
                    .arg(Coordinator::tracePath(candidate.bundle.path))
                    .arg(candidate.movementCost)
                    .arg(Coordinator::traceBool(valid))
                    .arg(ledger.income)
                    .arg(ledger.enemyCapital)
                    .arg(ledger.friendlyCapital)
                    .arg(ledger.actionCost)
                    .arg(ledger.resourceCost)
                    .arg(ledger.scriptedCapital)
                    .arg(ledger.revaluation)
                    .arg(continuation.targetContinuationRemoved)
                    .arg(continuation.partnerContinuation)
                    .arg(continuation.propertyContinuation)
                    .arg(continuation.repositioning)
                    .arg(continuation.exposure)
                    .arg(candidate.valuation.value().economicValue)
                    .arg(targetEngineUnit)
                    .arg(
                        valid
                            ? QStringLiteral("PENDING")
                            : QStringLiteral("false"))
                    .arg(
                        valid
                            ? QStringLiteral(
                                  "DEFERRED_TO_ASSIGNMENT")
                            : QStringLiteral(
                                  "INVALID_VALUATION"));
            if (pCapture != nullptr && pComponent != nullptr)
            {
                fields +=
                    QStringLiteral(
                        " property=%1 stockColumn=%2 ownerBefore=%3 ownerAfter=%4 incomeOurs=%5 incomeEnemy=%6 existingCapturePoints=%7 captureRate=%8 turnsUntilOwned=%9")
                        .arg(pCapture->propertyIndex)
                        .arg(pCapture->stockColumn)
                        .arg(Coordinator::traceOwnerSign(pComponent->capture.ownerBefore))
                        .arg(Coordinator::traceOwnerSign(pComponent->capture.ownerAfter))
                        .arg(pComponent->capture.income.oursPerTurn)
                        .arg(pComponent->capture.income.enemyPerTurn)
                        .arg(pCapture->existingPoints)
                        .arg(pCapture->rate)
                        .arg(pComponent->capture.turnsUntilOwned);
            }
            if (pComponent != nullptr &&
                pComponent->kind == Coordinator::ComponentKind::Fire)
            {
                fields +=
                    QStringLiteral(
                        " reservationTargetHpSteps=%1 reservationRequestedDamageSteps=%2")
                        .arg(pComponent->fire.targetHpSteps)
                        .arg(pComponent->fire.damageSteps);
            }
            m_context.pTrace->record(
                QStringLiteral("CANDIDATE_GENERATED"), fields);
        }
        if (!candidate.valuation.valid)
        {
            ++m_stats.invalidCount;
            AI_CONSOLE_PRINT("Coordinator::buildCandidateBundles() dropped an invalid candidate for unit " +
                             QString::number(candidate.bundle.unitId), GameConsole::eWARNING);
            return;
        }
        if (m_context.pReplyFacts != nullptr)
        {
            candidate.replyFacts =
                m_context.pReplyFacts->factsFor(candidate.bundle.unitId, *m_pActor, candidate.bundle.destination);
            m_context.pReplyFacts->countCandidate();
        }
        result.push_back(std::move(candidate));
    }

    void CandidateBuilder::addPositionalCandidates(const ShotSource & actor, const std::vector<MoveOption> & options,
                                                   std::vector<Coordinator::CandidateBundle> & result)
    {
        for (const MoveOption & option : options)
        {
            Coordinator::pumpUiEventsIfDue();
            if (option.clearingUnit != nullptr)
            {
                spGameAction pAction = MemoryManagement::create<GameAction>(CoreAI::ACTION_WAIT, &m_context.map);
                pAction->setTarget(QPoint(actor.tile.x, actor.tile.y));
                pAction->setMovepath(option.enginePath, option.costs);
                if (!pAction->canBePerformedAfterClearing(CoreAI::ACTION_WAIT, m_context.player, *option.clearingUnit))
                    continue;
            }
            addCandidate(makeCandidate(actor, option, actor.hpSteps, VictimOverride{}), result);
        }
    }

    // Terrain and building targets are out of scope until a later commit prices structures.
    void CandidateBuilder::addFireCandidatesFrom(const ShotSource & actor, const MoveOption & option,
                                                 std::vector<Coordinator::CandidateBundle> & result)
    {
        if (!actor.pUnit->hasWeapons())
        {
            return;
        }
        {
            const std::vector<std::int32_t> & targets = sideUnits(Coordinator::opposingSide(actor.side));
            const std::vector<Coordinator::KnownUnit> & units = m_context.knowledge.units();
            std::int32_t minBound = 1;
            if (m_pCache->positionFireRangeFixed && actor.minRange > 1)
            {
                if (m_actorHasDirectWeapon < 0)
                {
                    m_actorHasDirectWeapon = actor.pUnit->hasDirectWeapon() ? 1 : 0;
                }
                if (m_actorHasDirectWeapon == 0)
                {
                    minBound = actor.minRange;
                }
            }
            const std::int32_t maxBound = m_pCache->positionFireRangeFixed
                ? std::max(actor.maxRange, 1)
                : std::max<std::int32_t>(actor.pUnit->getMaxRange(QPoint(option.destination.x, option.destination.y)), 1);
            bool anyInRange = false;
            for (const std::int32_t targetIndex : targets)
            {
                const Coordinator::KnownUnit & victim = units[static_cast<std::size_t>(targetIndex)];
                if (victim.hpRounded <= 0)
                    continue;
                const std::int32_t dist =
                    Coordinator::manhattanDistance(option.destination, TilePoint{victim.x, victim.y});
                if (dist < minBound || dist > maxBound)
                    continue;
                if (std::ranges::find(option.requiredKilledKnowledgeIndices, targetIndex) !=
                    option.requiredKilledKnowledgeIndices.end())
                    continue;
                Unit * pTarget = liveUnit(targetIndex);
                if (pTarget == option.clearingUnit)
                    continue;
                // Skip ACTION_FIRE spGameAction + JS when no in-range target takes positive base damage.
                if (pTarget == nullptr ||
                    m_context.oracle.baseDamageAgainst(*actor.pUnit, *pTarget, dist, minBound, maxBound) > 0.0)
                {
                    anyInRange = true;
                    break;
                }
            }
            if (!anyInRange)
            {
                for (const TilePoint terrainTile : m_pCache->breakableTerrainTiles)
                {
                    const std::int32_t dist = Coordinator::manhattanDistance(option.destination, terrainTile);
                    if (dist >= minBound && dist <= maxBound)
                    {
                        anyInRange = true;
                        break;
                    }
                }
            }
            if (!anyInRange)
            {
                return;
            }
        }
        spGameAction pAction = MemoryManagement::create<GameAction>(CoreAI::ACTION_FIRE, &m_context.map);
        pAction->setTarget(QPoint(actor.tile.x, actor.tile.y));
        pAction->setMovepath(option.enginePath, option.costs);
        const bool eligible = option.clearingUnit
            ? pAction->canBePerformedAfterClearing(CoreAI::ACTION_FIRE, m_context.player, *option.clearingUnit)
            : (option.vacatingUnit
                ? pAction->canBePerformedAfterVacating(CoreAI::ACTION_FIRE, m_context.player, *option.vacatingUnit)
                : pAction->canBePerformed(CoreAI::ACTION_FIRE, EMPTY_FIELD_ACTION, &m_context.player));
        if (!eligible)
        {
            return;
        }
        spMarkedFieldData pFields = pAction->getMarkedFieldStepData();
        if (pFields == nullptr)
        {
            return;
        }
        const QVector<QPoint> targets = *pFields->getPoints();
        for (const QPoint & target : targets)
        {
            const Coordinator::KnownUnit* pKnownTarget = m_context.knowledge.unitAt(target.x(), target.y());
            if (pKnownTarget == nullptr)
            {
                Terrain * pTargetTerrain = m_context.map.getTerrain(target.x(), target.y());
                if (pTargetTerrain == nullptr || pTargetTerrain->getUnit() != nullptr)
                {
                    continue;
                }
                Building * pTargetBld = pTargetTerrain->getBuilding();
                const bool attackableBuilding = pTargetBld != nullptr && pTargetBld->getHp() > 0 &&
                    (pTargetBld->getOwner() == nullptr ||
                     m_context.knowledge.relation(pTargetBld->getOwner()->getPlayerID()) == Coordinator::Relation::Enemy);
                const qint32 targetRawHp = attackableBuilding ? pTargetBld->getHp() : pTargetTerrain->getHp();
                if (targetRawHp <= 0 || (!attackableBuilding && pTargetBld != nullptr))
                {
                    continue;
                }
                const QRectF envReport = Interpreter::getInstance()->doFunction(
                    CoreAI::ACTION_FIRE,
                    QStringLiteral("calcBattleDamage"),
                    QJSValueList({
                        GameMap::getMapJsThis(&m_context.map),
                        JsThis::getJsThis(pAction.get()),
                        QJSValue(target.x()),
                        QJSValue(target.y()),
                        QJSValue(static_cast<qint32>(GameEnums::LuckDamageMode_Average)),
                    })).toVariant().toRectF();
                const double damage = Coordinator::engineShotDamage(envReport.x());
                if (!std::isfinite(damage) || damage <= 0.0 || damage > std::numeric_limits<qint32>::max())
                {
                    continue;
                }
                const TilePoint targetTile{target.x(), target.y()};
                const Coordinator::FireFacts fire{
                    .targetUnitId = Coordinator::encodeTerrainTargetId(targetTile),
                    .targetTile = targetTile,
                    .targetReplacementCost = 0,
                    .targetHpSteps = targetRawHp,
                    .damageSteps = static_cast<qint32>(damage),
                    .counterSteps = 0,
                    .targetBestShotBefore = 0,
                    .targetBestShotAfter = 0,
                    .targetRealHp = static_cast<double>(targetRawHp) / Coordinator::TERRAIN_HP_PER_STEP,
                    .targetAmmo = {-1, -1},
                    .isolated = Coordinator::OwnFireReport{envReport.x(), Coordinator::UNSET_REAL_HP, static_cast<int>(envReport.y()), -1},
                    .reservesTerrainHp = true,
                };
                Coordinator::CandidateBundle candidate = makeCandidate(actor, option, actor.hpSteps, VictimOverride{});
                candidate.bundle.components.push_back(Coordinator::fireComponent(fire));
                addCandidate(std::move(candidate), result);
                continue;
            }
            if (Coordinator::sideOf(m_context.knowledge.relation(pKnownTarget->ownerId)) !=
                Coordinator::opposingSide(actor.side))
            {
                continue;
            }
            const std::int32_t targetIndex = static_cast<std::int32_t>(pKnownTarget - m_context.knowledge.units().data());
            if (std::ranges::find(option.requiredKilledKnowledgeIndices, targetIndex) !=
                option.requiredKilledKnowledgeIndices.end())
            {
                continue;
            }
            Unit* pTarget = liveUnit(targetIndex);
            if (pTarget == nullptr || pTarget == option.clearingUnit)
            {
                if (pTarget == nullptr)
                    ++m_stats.missingUnits;
                continue;
            }
            const Coordinator::DamageEstimate estimate =
                m_context.oracle.estimate(actor.unitIndex, *actor.pUnit, option.destination,
                                          targetIndex, *pTarget, TilePoint{target.x(), target.y()});
            if (!estimate.possible)
            {
                continue;
            }
            const std::int32_t targetHpSteps = pTarget->getHpRounded();
            const std::int32_t dealt = std::min(estimate.damageSteps, targetHpSteps);
            std::int32_t taken = 0;
            if (dealt < targetHpSteps)
            {
                taken = std::min(estimate.counterSteps, actor.hpSteps);
            }
            const std::int32_t targetHpStepsAfter = targetHpSteps - dealt;
            const Coordinator::FireFacts fire{
                .targetUnitId = targetIndex,
                .targetReplacementCost = replacementCost(targetIndex, *pTarget),
                .targetHpSteps = targetHpSteps,
                .damageSteps = estimate.damageSteps,
                .counterSteps = estimate.counterSteps,
                .targetBestShotBefore = targetBestShot(targetIndex, targetHpSteps, actor.unitIndex),
                .targetBestShotAfter = targetBestShot(targetIndex, targetHpStepsAfter, actor.unitIndex),
                .targetRealHp = pTarget->getHp(),
                .targetAmmo = {pTarget->getMaxAmmo1() < 0 ? -1 : pTarget->getAmmo1(),
                               pTarget->getMaxAmmo2() < 0 ? -1 : pTarget->getAmmo2()},
                .isolated = estimate.report,
            };
            Coordinator::CandidateBundle candidate = makeCandidate(actor, option, actor.hpSteps - taken,
                                                                   VictimOverride{targetIndex, targetHpStepsAfter});
            candidate.bundle.components.push_back(Coordinator::fireComponent(fire));
            addCandidate(std::move(candidate), result);
        }
    }

    void CandidateBuilder::addFireCandidates(const ShotSource & actor, const std::vector<MoveOption> & options,
                                             std::vector<Coordinator::CandidateBundle> & result)
    {
        for (const MoveOption & option : options)
        {
            Coordinator::pumpUiEventsIfDue();
            if (option.destination != actor.tile && !actor.canMoveAndFire)
            {
                continue;
            }
            addFireCandidatesFrom(actor, option, result);
        }
    }

    const Coordinator::PropertyFacts* CandidateBuilder::propertyAt(const TilePoint & tile) const
    {
        const std::int32_t index = m_context.propertyStock.propertyIndexAt(tile);
        if (index == Coordinator::NO_PROPERTY_INDEX)
        {
            return nullptr;
        }
        return &m_context.properties[static_cast<std::size_t>(index)];
    }

    void CandidateBuilder::addCaptureCandidates(const ShotSource & actor, const std::vector<MoveOption> & options,
                                                std::vector<Coordinator::CandidateBundle> & result)
    {
        if (!actor.pUnit->canCapture())
        {
            return;
        }
        for (const MoveOption & option : options)
        {
            Coordinator::pumpUiEventsIfDue();
            const Coordinator::PropertyFacts* pFacts = propertyAt(option.destination);
            if (pFacts == nullptr || !pFacts->capturable)
            {
                continue;
            }
            spGameAction pAction = MemoryManagement::create<GameAction>(CoreAI::ACTION_CAPTURE, &m_context.map);
            pAction->setTarget(QPoint(actor.tile.x, actor.tile.y));
            pAction->setMovepath(option.enginePath, option.costs);
            const bool eligible = option.clearingUnit
                ? pAction->canBePerformedAfterClearing(CoreAI::ACTION_CAPTURE, m_context.player, *option.clearingUnit)
                : (option.vacatingUnit
                    ? pAction->canBePerformedAfterVacating(CoreAI::ACTION_CAPTURE, m_context.player, *option.vacatingUnit)
                    : pAction->canBePerformed(CoreAI::ACTION_CAPTURE, EMPTY_FIELD_ACTION, &m_context.player));
            if (!eligible)
            {
                continue;
            }
            std::int32_t existingPoints = 0;
            if (pFacts->capturerIndex == actor.unitIndex)
            {
                existingPoints = pFacts->capturePoints;
            }
            const QPoint destPt(option.destination.x, option.destination.y);
            const qint32 rate = std::max<qint32>(1, actor.pUnit->getCaptureRate(destPt));
            // Consumable capture bonuses (e.g. Mary stored bonus) and temporary active powers apply only to the first capture action.
            qint32 followRate = rate;
            Interpreter* pInterp = Interpreter::getInstance();
            for (quint8 coSlot = 0; coSlot < 2; ++coSlot)
            {
                CO* pCO = m_context.player.getCO(coSlot);
                if (pCO == nullptr)
                {
                    continue;
                }
                const qint32 curCoBonus = pCO->getCaptureBonus(actor.pUnit, destPt);
                bool hasConsumeHook = false;
                if (pInterp != nullptr)
                {
                    const QJSValue coObj = pInterp->getGlobal(pCO->getCoID());
                    hasConsumeHook = coObj.isObject() &&
                        coObj.property(QStringLiteral("consumeCaptureBonus")).isCallable();
                }
                if (hasConsumeHook)
                {
                    if (curCoBonus > 0)
                    {
                        followRate = std::max<qint32>(1, followRate - curCoBonus);
                    }
                    continue;
                }
                const GameEnums::PowerMode savedMode = pCO->getPowerMode();
                if (savedMode != GameEnums::PowerMode_Off)
                {
                    pCO->setPowerMode(GameEnums::PowerMode_Off);
                    const qint32 unpoweredBonus = pCO->getCaptureBonus(actor.pUnit, destPt);
                    pCO->setPowerMode(savedMode);
                    followRate = std::max<qint32>(1, followRate - (curCoBonus - unpoweredBonus));
                }
            }
            const Coordinator::CaptureFacts capture{
                .income = Coordinator::captureIncome(*pFacts),
                .ownerBefore = Coordinator::captureOwnerBefore(pFacts->ownerId,
                                                               m_context.knowledge.relation(pFacts->ownerId)),
                .ownerAfter = Coordinator::OwnerSign::Ours,
                // This bundle's own capture action already lands, so its points are spent before the count starts.
                .turnsUntilOwned = Coordinator::captureTurnsFor(existingPoints + rate, followRate, Unit::MAX_CAPTURE_POINTS),
            };
            Coordinator::CandidateBundle candidate = makeCandidate(actor, option, actor.hpSteps, VictimOverride{});
            candidate.bundle.components.push_back(Coordinator::captureComponent(capture));
            const CaptureTraceFacts traceFacts{
                .propertyIndex =
                    m_context.propertyStock.propertyIndexAt(option.destination),
                .stockColumn =
                    m_context.propertyStock.columnSlotAt(option.destination),
                .existingPoints = existingPoints,
                .rate = rate,
            };
            addCandidate(std::move(candidate), result, &traceFacts);
        }
    }

    void CandidateBuilder::emitMultiUnloadBundles(const ShotSource & actor, const MoveOption & option,
                                                  const std::vector<std::vector<LegalUnloadDrop>> & legalDropsBySlot,
                                                  qint32 slotIdx, std::vector<const LegalUnloadDrop*> & chosen,
                                                  std::vector<Coordinator::CandidateBundle> & result)
    {
        const auto totalSlots = static_cast<qint32>(legalDropsBySlot.size());
        if (slotIdx == totalSlots)
        {
            if (chosen.size() < 2)
            {
                return;
            }
            Coordinator::CandidateBundle candidate = makeCandidate(actor, option, actor.hpSteps, VictimOverride{});
            candidate.bundle.components.reserve(chosen.size());
            for (const LegalUnloadDrop* pDrop : chosen)
            {
                const Coordinator::ServiceFacts unloadFacts{
                    .partnerUnitId = actor.unitIndex,
                    .partnerReplacementCost = pDrop->cargoCost,
                    .partnerHpStepsBefore = pDrop->cargoHp,
                    .partnerHpStepsAfter = pDrop->cargoHp,
                    .serviceKind = Coordinator::ServiceActionKind::Unload,
                    .unloadTile = pDrop->adj,
                    .cargoSlot = pDrop->slot,
                    .cargoKnowledgeIndex = pDrop->cargoKi,
                };
                candidate.bundle.components.push_back(Coordinator::serviceComponent(unloadFacts));
            }
            addCandidate(std::move(candidate), result);
            return;
        }
        emitMultiUnloadBundles(actor, option, legalDropsBySlot, slotIdx + 1, chosen, result);
        for (const LegalUnloadDrop & drop : legalDropsBySlot[static_cast<std::size_t>(slotIdx)])
        {
            bool duplicateTile = false;
            for (const LegalUnloadDrop* pPrior : chosen)
            {
                if (pPrior->adj == drop.adj)
                {
                    duplicateTile = true;
                    break;
                }
            }
            if (duplicateTile)
            {
                continue;
            }
            chosen.push_back(&drop);
            emitMultiUnloadBundles(actor, option, legalDropsBySlot, slotIdx + 1, chosen, result);
            chosen.pop_back();
        }
    }

    void CandidateBuilder::emitConditionalDropBundles(const ShotSource & actor, const MoveOption & option,
                                                      const std::vector<ConditionalCargoSpec> & cargoSpecs,
                                                      const std::vector<std::vector<TilePoint>> & dropsByCargo,
                                                      qint32 freeSlots, std::size_t idx, qint32 usedNewSlots,
                                                      std::vector<std::pair<std::size_t, TilePoint>> & chosenDrops,
                                                      std::vector<Coordinator::CandidateBundle> & result)
    {
        if (idx == cargoSpecs.size())
        {
            if (usedNewSlots <= 0 || chosenDrops.empty())
            {
                return;
            }
            Coordinator::CandidateBundle candidate = makeCandidate(actor, option, actor.hpSteps, VictimOverride{});
            candidate.bundle.components.reserve(chosenDrops.size());
            qint32 nextNewSlot = actor.pUnit->getLoadedUnitCount();
            for (const auto & [specIdx, dropTile] : chosenDrops)
            {
                const ConditionalCargoSpec & spec = cargoSpecs[specIdx];
                const qint32 assignedSlot = spec.newlyLoaded ? nextNewSlot++ : spec.slot;
                const std::int32_t partnerId = spec.newlyLoaded ? spec.cargoKi : actor.unitIndex;
                candidate.bundle.components.push_back(Coordinator::serviceComponent(Coordinator::ServiceFacts{
                    .partnerUnitId = partnerId,
                    .partnerReplacementCost = spec.cost,
                    .partnerHpStepsBefore = spec.hpSteps,
                    .partnerHpStepsAfter = spec.hpSteps,
                    .serviceKind = Coordinator::ServiceActionKind::Unload,
                    .unloadTile = dropTile,
                    .cargoSlot = assignedSlot,
                    .cargoKnowledgeIndex = spec.cargoKi,
                }));
            }
            addCandidate(std::move(candidate), result);
            return;
        }
        emitConditionalDropBundles(actor, option, cargoSpecs, dropsByCargo, freeSlots, idx + 1, usedNewSlots,
                                   chosenDrops, result);
        const ConditionalCargoSpec & spec = cargoSpecs[idx];
        if (spec.newlyLoaded && usedNewSlots >= freeSlots)
        {
            return;
        }
        const qint32 nextNewUsed = spec.newlyLoaded ? usedNewSlots + 1 : usedNewSlots;
        for (const TilePoint & adj : dropsByCargo[idx])
        {
            bool tileUsed = false;
            for (const auto & prior : chosenDrops)
            {
                if (prior.second == adj)
                {
                    tileUsed = true;
                    break;
                }
            }
            if (tileUsed)
            {
                continue;
            }
            chosenDrops.emplace_back(idx, adj);
            emitConditionalDropBundles(actor, option, cargoSpecs, dropsByCargo, freeSlots, idx + 1, nextNewUsed,
                                       chosenDrops, result);
            chosenDrops.pop_back();
        }
    }

    void CandidateBuilder::addTransportUnloadCandidates(const ShotSource & actor, const std::vector<MoveOption> & options,
                                                        bool isFollow,
                                                        std::vector<Coordinator::CandidateBundle> & result)
    {
        if (actor.pUnit == nullptr || options.empty())
        {
            return;
        }
        const QStringList actionList = actor.pUnit->getActionList();
        if (!actionList.contains(QLatin1String(CoreAI::ACTION_UNLOAD)))
        {
            return;
        }
        const QString actorUnitId = actor.pUnit->getUnitID();

        const qint32 loadedCount = actor.pUnit->getLoadedUnitCount();
        std::vector<std::int32_t> cargoKnowledgeIndices;
        if (loadedCount > 0)
        {
            const auto & kUnits = m_context.knowledge.units();
            for (std::size_t ki = 0; ki < kUnits.size(); ++ki)
            {
                if (kUnits[ki].carrier == actor.unitIndex)
                {
                    cargoKnowledgeIndices.push_back(static_cast<std::int32_t>(ki));
                }
            }
        }

        // 2. ACTION_UNLOAD for loaded transports reaching legal drop tiles (single and simultaneous multi-drop).
        if (loadedCount > 0)
        {
            std::vector<Coordinator::MobilityFieldCache::UnitGridQuery> loadedQueries(static_cast<std::size_t>(loadedCount));
            for (qint32 slot = 0; slot < loadedCount; ++slot)
            {
                if (Unit* pCargo = actor.pUnit->getLoadedUnit(slot); pCargo != nullptr)
                {
                    loadedQueries[static_cast<std::size_t>(slot)] = m_context.mobility.queryForUnit(m_context.map, *pCargo);
                }
            }
            for (const MoveOption & option : options)
            {
                Coordinator::pumpUiEventsIfDue();
                std::vector<std::vector<LegalUnloadDrop>> legalDropsBySlot(static_cast<std::size_t>(loadedCount));
                bool anyDrop = false;
                bool hasImmediatelyFreeDrop = false;
                for (qint32 slot = 0; slot < loadedCount; ++slot)
                {
                    Unit* pCargo = actor.pUnit->getLoadedUnit(slot);
                    if (pCargo == nullptr)
                    {
                        continue;
                    }
                    const auto & cargoQuery = loadedQueries[static_cast<std::size_t>(slot)];
                    if (!Coordinator::canUnitStandOnBaseTile(cargoQuery, *pCargo, option.destination.x, option.destination.y))
                    {
                        continue;
                    }
                    const std::int32_t cargoKi =
                        static_cast<std::size_t>(slot) < cargoKnowledgeIndices.size()
                            ? cargoKnowledgeIndices[static_cast<std::size_t>(slot)]
                            : Coordinator::NO_UNIT;
                    const std::int32_t cargoHp = std::max<std::int32_t>(1, pCargo->getHpRounded());
                    const Coordinator::MilliFunds cargoCost =
                        Coordinator::toMilliFunds(std::max<qint32>(0, pCargo->getUnitCosts()));
                    for (const Coordinator::EntryDirection dir : Coordinator::ENTRY_DIRECTIONS)
                    {
                        const Coordinator::StepVector step = Coordinator::entryStep(dir);
                        const TilePoint adj{option.destination.x + step.dx, option.destination.y + step.dy};
                        if (!m_context.map.onMap(adj.x, adj.y))
                        {
                            continue;
                        }
                        Terrain* pAdjTerrain = m_context.map.getTerrain(adj.x, adj.y);
                        if (pAdjTerrain == nullptr)
                        {
                            continue;
                        }
                        Unit* pAdjUnit = pAdjTerrain->getUnit();
                        if (isUnloadDropBlockedByUnit(actor.pUnit, m_context.player, pAdjUnit, {}))
                        {
                            continue;
                        }
                        if (!Coordinator::canUnitStepBaseTile(
                                cargoQuery, *pCargo, adj.x, adj.y, option.destination.x, option.destination.y))
                        {
                            continue;
                        }
                        if (pAdjUnit == nullptr || pAdjUnit == actor.pUnit ||
                            pAdjUnit->isStealthed(&m_context.player))
                        {
                            hasImmediatelyFreeDrop = true;
                        }
                        legalDropsBySlot[static_cast<std::size_t>(slot)].push_back(
                            LegalUnloadDrop{slot, cargoKi, cargoHp, cargoCost, adj});
                        anyDrop = true;
                    }
                }
                if (!anyDrop)
                {
                    continue;
                }
                // Follow tiles are still occupied by a vacating ally, so bypass live canBePerformed on them.
                if (!isFollow && hasImmediatelyFreeDrop)
                {
                    spGameAction pUnloadAction =
                        MemoryManagement::create<GameAction>(CoreAI::ACTION_UNLOAD, &m_context.map);
                    pUnloadAction->setTarget(QPoint(actor.tile.x, actor.tile.y));
                    pUnloadAction->setMovepath(option.enginePath, option.costs);
                    if (!pUnloadAction->canBePerformed(CoreAI::ACTION_UNLOAD, EMPTY_FIELD_ACTION, &m_context.player))
                    {
                        continue;
                    }
                }
                else
                {
                    Terrain* pDestTerrain = m_context.map.getTerrain(option.destination.x, option.destination.y);
                    if (!queryActionTerrainFlag(m_pCache->unloadTerrainAllowed, actorUnitId, actor.pUnit,
                                                pDestTerrain, m_context.map, CoreAI::ACTION_UNLOAD,
                                                QStringLiteral("isUnloadTerrain"), true))
                    {
                        continue;
                    }
                }
                for (qint32 slot = 0; slot < loadedCount; ++slot)
                {
                    for (const LegalUnloadDrop & drop : legalDropsBySlot[static_cast<std::size_t>(slot)])
                    {
                        const Coordinator::ServiceFacts unloadFacts{
                            .partnerUnitId = actor.unitIndex,
                            .partnerReplacementCost = drop.cargoCost,
                            .partnerHpStepsBefore = drop.cargoHp,
                            .partnerHpStepsAfter = drop.cargoHp,
                            .serviceKind = Coordinator::ServiceActionKind::Unload,
                            .unloadTile = drop.adj,
                            .cargoSlot = drop.slot,
                            .cargoKnowledgeIndex = drop.cargoKi,
                        };
                        Coordinator::CandidateBundle candidate =
                            makeCandidate(actor, option, actor.hpSteps, VictimOverride{});
                        candidate.bundle.components.push_back(Coordinator::serviceComponent(unloadFacts));
                        addCandidate(std::move(candidate), result);
                    }
                }
                if (loadedCount >= 2)
                {
                    std::vector<const LegalUnloadDrop*> chosen;
                    chosen.reserve(static_cast<std::size_t>(loadedCount));
                    emitMultiUnloadBundles(actor, option, legalDropsBySlot, 0, chosen, result);
                }
            }
        }

        // 2b. Conditional ACTION_UNLOAD for unmoved compatible passengers that can ACTION_LOAD this turn.
        const qint32 loadingPlace = actor.pUnit->getLoadingPlace();
        const qint32 freeSlots = loadingPlace - loadedCount;
        if (freeSlots <= 0)
        {
            return;
        }
        std::vector<ConditionalCargoSpec> cargoSpecs;
        for (qint32 slot = 0; slot < loadedCount; ++slot)
        {
            Unit* pLoaded = actor.pUnit->getLoadedUnit(slot);
            if (pLoaded == nullptr)
            {
                continue;
            }
            const std::int32_t loadedKi =
                static_cast<std::size_t>(slot) < cargoKnowledgeIndices.size()
                    ? cargoKnowledgeIndices[static_cast<std::size_t>(slot)]
                    : Coordinator::NO_UNIT;
            cargoSpecs.push_back(ConditionalCargoSpec{
                .slot = slot,
                .cargoKi = loadedKi,
                .pUnit = pLoaded,
                .hpSteps = std::max<std::int32_t>(1, pLoaded->getHpRounded()),
                .cost = Coordinator::toMilliFunds(std::max<qint32>(0, pLoaded->getUnitCosts())),
                .newlyLoaded = false,
            });
        }
        const QStringList allowedCargo = actor.pUnit->getTransportUnits();
        const auto & kUnits = m_context.knowledge.units();
        const qint32 actorOwnerId = m_context.player.getPlayerID();
        std::vector<Unit*> ignoredPassengers;
        bool anyLoadable = false;
        for (std::size_t pKi = 0; pKi < kUnits.size(); ++pKi)
        {
            const auto & ku = kUnits[pKi];
            if (ku.carrier != Coordinator::KnownUnit::NO_CARRIER || ku.ownerId != actorOwnerId ||
                ku.hasMoved || ku.hpRounded <= 0 || !allowedCargo.contains(ku.unitId))
            {
                continue;
            }
            if (static_cast<std::int32_t>(pKi) == actor.unitIndex)
            {
                continue;
            }
            Terrain* pPassTerrain = m_context.map.onMap(ku.x, ku.y)
                ? m_context.map.getTerrain(ku.x, ku.y) : nullptr;
            Unit* pPass = pPassTerrain != nullptr ? pPassTerrain->getUnit() : nullptr;
            if (pPass == nullptr || pPass == actor.pUnit || pPass->getHasMoved())
            {
                continue;
            }
            if (!pPass->getActionList().contains(QLatin1String(CoreAI::ACTION_LOAD)))
            {
                continue;
            }
            const Coordinator::MobilityCostGrid* pPassGrid = mobilityGridFor(static_cast<std::int32_t>(pKi));
            if (pPassGrid != nullptr && !pPassGrid->hasZeroCost())
            {
                const qint32 manh = Coordinator::manhattanDistance(TilePoint{ku.x, ku.y}, actor.tile);
                if (manh > ku.movementPoints &&
                    manh > std::max<qint32>(ku.movementPoints, pPass->getMovementpoints(QPoint(ku.x, ku.y))))
                {
                    continue;
                }
            }
            Coordinator::SingleTurnMoveMap passPfs(m_context.mobility, m_context.map, *pPass, m_context.player);
            const auto passPath = passPfs.getPathFast(actor.tile.x, actor.tile.y);
            if (passPath.empty())
            {
                continue;
            }
            spGameAction pLoadCheck = MemoryManagement::create<GameAction>(CoreAI::ACTION_LOAD, &m_context.map);
            pLoadCheck->setTarget(QPoint(ku.x, ku.y));
            pLoadCheck->setMovepath(passPath, passPfs.getCosts(passPath));
            if (!pLoadCheck->canBePerformed(CoreAI::ACTION_LOAD, EMPTY_FIELD_ACTION, &m_context.player))
            {
                continue;
            }
            ignoredPassengers.push_back(pPass);
            cargoSpecs.push_back(ConditionalCargoSpec{
                .slot = Coordinator::NO_UNIT,
                .cargoKi = static_cast<std::int32_t>(pKi),
                .pUnit = pPass,
                .hpSteps = std::max<std::int32_t>(1, pPass->getHpRounded()),
                .cost = Coordinator::toMilliFunds(std::max<qint32>(0, pPass->getUnitCosts())),
                .newlyLoaded = true,
            });
            anyLoadable = true;
        }
        if (!anyLoadable)
        {
            return;
        }
        std::vector<Coordinator::MobilityFieldCache::UnitGridQuery> condQueries(cargoSpecs.size());
        for (std::size_t idx = 0; idx < cargoSpecs.size(); ++idx)
        {
            if (cargoSpecs[idx].pUnit != nullptr)
            {
                condQueries[idx] = m_context.mobility.queryForUnit(m_context.map, *cargoSpecs[idx].pUnit);
            }
        }
        for (const MoveOption & option : options)
        {
            Coordinator::pumpUiEventsIfDue();
            Terrain* pDestTerrain = m_context.map.getTerrain(option.destination.x, option.destination.y);
            if (!queryActionTerrainFlag(m_pCache->unloadTerrainAllowed, actorUnitId, actor.pUnit, pDestTerrain,
                                        m_context.map, CoreAI::ACTION_UNLOAD, QStringLiteral("isUnloadTerrain"), true))
            {
                continue;
            }
            std::vector<std::vector<TilePoint>> dropsByCargo(cargoSpecs.size());
            bool anyNewCargoDrop = false;
            for (std::size_t idx = 0; idx < cargoSpecs.size(); ++idx)
            {
                Unit* pCargo = cargoSpecs[idx].pUnit;
                if (!Coordinator::canUnitStandOnBaseTile(condQueries[idx], *pCargo, option.destination.x, option.destination.y))
                {
                    continue;
                }
                for (const Coordinator::EntryDirection dir : Coordinator::ENTRY_DIRECTIONS)
                {
                    const Coordinator::StepVector step = Coordinator::entryStep(dir);
                    const TilePoint adj{option.destination.x + step.dx, option.destination.y + step.dy};
                    if (!m_context.map.onMap(adj.x, adj.y))
                    {
                        continue;
                    }
                    Terrain* pAdjTerrain = m_context.map.getTerrain(adj.x, adj.y);
                    if (pAdjTerrain == nullptr ||
                        isUnloadDropBlockedByUnit(actor.pUnit, m_context.player, pAdjTerrain->getUnit(),
                                                  ignoredPassengers))
                    {
                        continue;
                    }
                    if (Coordinator::canUnitStepBaseTile(
                            condQueries[idx], *pCargo, adj.x, adj.y, option.destination.x, option.destination.y))
                    {
                        dropsByCargo[idx].push_back(adj);
                        if (cargoSpecs[idx].newlyLoaded)
                        {
                            anyNewCargoDrop = true;
                        }
                    }
                }
            }
            if (!anyNewCargoDrop)
            {
                continue;
            }
            std::vector<std::pair<std::size_t, TilePoint>> chosenDrops;
            chosenDrops.reserve(Coordinator::ENTRY_DIRECTIONS.size());
            emitConditionalDropBundles(actor, option, cargoSpecs, dropsByCargo, freeSlots, 0, 0, chosenDrops, result);
        }
    }

    void CandidateBuilder::addMissileCandidates(const ShotSource & actor, const std::vector<MoveOption> & options,
                                                bool isFollow,
                                                std::vector<Coordinator::CandidateBundle> & result)
    {
        if (actor.pUnit == nullptr || options.empty())
        {
            return;
        }
        const QString missileActionId = QLatin1String(CoreAI::ACTION_MISSILE);
        if (!actor.pUnit->getActionList().contains(missileActionId))
        {
            return;
        }
        std::vector<const MoveOption*> siloOptions;
        auto & missileCache = m_pCache->missileBuildingAllowed;
        const QString actorUnitId = actor.pUnit->getUnitID();
        for (const MoveOption & option : options)
        {
            Coordinator::pumpUiEventsIfDue();
            Terrain* pDestTerrain = m_context.map.getTerrain(option.destination.x, option.destination.y);
            Building* pBuilding = pDestTerrain != nullptr ? pDestTerrain->getBuilding() : nullptr;
            if (pBuilding == nullptr)
                continue;
            const QString cacheKey = actorUnitId + QLatin1Char('|') + pBuilding->getBuildingID() +
                QLatin1Char('|') + QString::number(pBuilding->getFireCount());
            const auto cacheIt = missileCache.find(cacheKey);
            if (cacheIt != missileCache.end() && !cacheIt->second)
                continue;
            spGameAction pProbe = MemoryManagement::create<GameAction>(missileActionId, &m_context.map);
            pProbe->setTarget(QPoint(actor.tile.x, actor.tile.y));
            pProbe->setMovepath(option.enginePath, option.costs);
            const bool legalMissile = isFollow
                ? (option.vacatingUnit != nullptr &&
                   pProbe->canBePerformedAfterVacating(missileActionId, m_context.player, *option.vacatingUnit))
                : pProbe->canBePerformed(missileActionId, EMPTY_FIELD_ACTION, &m_context.player);
            if (cacheIt == missileCache.end() && (!isFollow || legalMissile))
                missileCache.emplace(cacheKey, legalMissile);
            if (legalMissile)
            {
                siloOptions.push_back(&option);
            }
        }
        if (siloOptions.empty())
        {
            return;
        }
        const bool specialDestruction =
            m_context.map.getGameRules() != nullptr && m_context.map.getGameRules()->getSpecialDestruction();
        if (!m_pCache->siloRules)
            m_pCache->siloRules = Coordinator::probeSiloParameters(m_context.map);
        const auto & rules = *m_pCache->siloRules;
        if (rules.damageSteps == 0)
            return;
        const auto radius = rules.blastRadius;
        if (!m_pCache->missileCenterLosses)
        {
            auto & losses = m_pCache->missileCenterLosses.emplace();
            const auto & kUnits = m_context.knowledge.units();
            for (const auto side : {Coordinator::Relation::Enemy, Coordinator::Relation::Own})
            {
                if (side == Coordinator::Relation::Own && losses.empty())
                    break;
                for (std::size_t ki = 0; ki < kUnits.size(); ++ki)
                {
                    const auto & ku = kUnits[ki];
                    if (ku.carrier != Coordinator::KnownUnit::NO_CARRIER || ku.hpRounded <= 0)
                    {
                        continue;
                    }
                    const Coordinator::Relation rel = m_context.knowledge.relation(ku.ownerId);
                    if (rel != side)
                    {
                        continue;
                    }
                    Unit* pU = liveUnit(static_cast<std::int32_t>(ki));
                    if (pU == nullptr)
                    {
                        continue;
                    }
                    const Coordinator::MilliFunds loss =
                        Coordinator::specialDamageCapitalDelta(replacementCost(static_cast<std::int32_t>(ki), *pU),
                            ku.hpRounded, rules.damageSteps, specialDestruction, pU->getHp(),
                            specialDestruction ? Coordinator::visibleLoadedCargoCapital(pU, &m_context.player) : 0);
                    if (loss <= 0)
                    {
                        continue;
                    }
                    for (std::int32_t dy = std::max(-radius, -ku.y);
                         dy <= std::min(radius, m_context.map.getMapHeight() - 1 - ku.y); ++dy)
                    {
                        const std::int32_t rem = radius - std::abs(dy);
                        for (std::int32_t dx = std::max(-rem, -ku.x);
                             dx <= std::min(rem, m_context.map.getMapWidth() - 1 - ku.x); ++dx)
                        {
                            const auto coord = std::pair{ku.y + dy, ku.x + dx};
                            if (side == Coordinator::Relation::Enemy)
                                losses[coord].enemy += loss;
                            else if (const auto center = losses.find(coord); center != losses.end())
                                center->second.friendly += loss;
                        }
                    }
                }
            }
        }
        const auto & losses = *m_pCache->missileCenterLosses;
        if (losses.empty())
            return;
        const Coordinator::MilliFunds actorSelfLoss =
            Coordinator::specialDamageCapitalDelta(replacementCost(actor.unitIndex, *actor.pUnit),
                actor.hpSteps, rules.damageSteps, specialDestruction, actor.pUnit->getHp(),
                specialDestruction ? Coordinator::visibleLoadedCargoCapital(actor.pUnit, &m_context.player) : 0);
        std::vector<MissileCenterScore> positiveTargets;
        positiveTargets.reserve(losses.size());
        for (const MoveOption* pOpt : siloOptions)
        {
            if (!isFollow && !checkUnitActionLegalAt(m_context.map, m_context.player, actor.tile, missileActionId,
                                                     pOpt->enginePath, pOpt->costs))
            {
                continue;
            }
            positiveTargets.clear();
            for (const auto & [coordinate, loss] : losses)
            {
                if (loss.enemy <= 0)
                    continue;
                const TilePoint center{coordinate.second, coordinate.first};
                const auto originLoss = Coordinator::manhattanDistance(actor.tile, center) <= radius ? actorSelfLoss : 0;
                const auto destinationLoss = Coordinator::manhattanDistance(pOpt->destination, center) <= radius ? actorSelfLoss : 0;
                const auto net = loss.enemy - loss.friendly + originLoss - destinationLoss;
                if (net > 0)
                    positiveTargets.push_back(MissileCenterScore{center, net, loss.enemy});
            }
            std::sort(positiveTargets.begin(), positiveTargets.end(), compareMissileCenterScore);
            for (const MissileCenterScore & target : positiveTargets)
            {
                const Coordinator::ServiceFacts facts{
                    .serviceKind = Coordinator::ServiceActionKind::Missile,
                    .missileTargetTile = target.tile,
                    .missileRadius = radius,
                    .missileSpecialDestruction = specialDestruction,
                };
                Coordinator::CandidateBundle candidate =
                    makeCandidate(actor, *pOpt, actor.hpSteps, VictimOverride{});
                candidate.bundle.components.push_back(Coordinator::serviceComponent(facts));
                addCandidate(std::move(candidate), result);
            }
        }
    }

    const std::vector<TilePoint> & CandidateBuilder::transportRendezvousTiles(std::int32_t transportKi, Unit & transport)
    {
        auto & rendezvousCache = m_pCache->transportRendezvousTiles;
        auto [it, inserted] = rendezvousCache.try_emplace(transportKi);
        if (!inserted)
        {
            return it->second;
        }
        std::vector<TilePoint> & out = it->second;
        const TilePoint trOrigin{transport.Unit::getX(), transport.Unit::getY()};
        const qint32 trMove = transport.getMovementpoints(QPoint(trOrigin.x, trOrigin.y));
        if (trMove <= 0)
        {
            return out;
        }
        Coordinator::SingleTurnMoveMap trPfs(m_context.mobility, m_context.map, transport, m_context.player);
        const QString transportUnitId = transport.getUnitID();
        for (const QPoint & node : trPfs.getAllNodePointsFast(trMove + NODE_COST_BOUND_MARGIN))
        {
            const TilePoint q{node.x(), node.y()};
            if (q == trOrigin || !m_context.map.onMap(q.x, q.y))
            {
                continue;
            }
            Terrain * pTerrain = m_context.map.getTerrain(q.x, q.y);
            if (pTerrain == nullptr)
            {
                continue;
            }
            Unit * pOcc = pTerrain->getUnit();
            if (pOcc != nullptr && (pOcc->getOwner() != &m_context.player || pOcc->getHasMoved()))
            {
                continue;
            }
            const std::vector<QPoint> trPath = trPfs.getPathFast(q.x, q.y);
            if (trPath.empty())
            {
                continue;
            }
            if (pOcc == nullptr)
            {
                spGameAction pWaitCheck = MemoryManagement::create<GameAction>(CoreAI::ACTION_WAIT, &m_context.map);
                pWaitCheck->setTarget(QPoint(trOrigin.x, trOrigin.y));
                pWaitCheck->setMovepath(trPath, trPfs.getCosts(trPath));
                if (!pWaitCheck->canBePerformed(CoreAI::ACTION_WAIT, EMPTY_FIELD_ACTION, &m_context.player))
                {
                    continue;
                }
            }
            if (!queryActionTerrainFlag(m_pCache->loadingTerrainAllowed, transportUnitId, &transport, pTerrain,
                                        m_context.map, CoreAI::ACTION_LOAD, QStringLiteral("isLoadingTerrain"), true))
            {
                continue;
            }
            out.push_back(q);
        }
        return out;
    }

    void CandidateBuilder::addTransportCandidates(const ShotSource & actor, const std::vector<MoveOption> & options,
                                                  const Coordinator::SingleTurnMoveMap & pfs,
                                                  std::vector<Coordinator::CandidateBundle> & result)
    {
        if (actor.pUnit == nullptr)
        {
            return;
        }
        const QStringList actionList = actor.pUnit->getActionList();
        const QString actorUnitId = actor.pUnit->getUnitID();

        // 1. ACTION_LOAD onto reachable friendly transports with free slots (origin and same-turn forward rendezvous).
        if (actor.pUnit->getLoadedUnitCount() == 0 && actionList.contains(QLatin1String(CoreAI::ACTION_LOAD)))
        {
            bool hasCompatibleTransport = false;
            std::vector<std::pair<std::int32_t, Unit*>> unmovedCompatibleTransports;
            for (const std::int32_t ownIdx : m_pCache->oursUnits)
            {
                if (ownIdx == actor.unitIndex)
                {
                    continue;
                }
                Unit* pCandidateTr = liveUnit(ownIdx);
                if (pCandidateTr != nullptr && pCandidateTr != actor.pUnit &&
                    pCandidateTr->getOwner() == &m_context.player &&
                    pCandidateTr->getLoadingPlace() > pCandidateTr->getLoadedUnitCount() &&
                    pCandidateTr->getTransportUnits().contains(actorUnitId))
                {
                    hasCompatibleTransport = true;
                    if (!pCandidateTr->getHasMoved())
                    {
                        unmovedCompatibleTransports.emplace_back(ownIdx, pCandidateTr);
                    }
                }
            }
            for (const QPoint & node :
                 hasCompatibleTransport
                     ? pfs.getAllNodePointsFast(actor.movementPoints + NODE_COST_BOUND_MARGIN)
                     : std::vector<QPoint>{})
            {
                Coordinator::pumpUiEventsIfDue();
                const TilePoint dest{node.x(), node.y()};
                if (dest == actor.tile || !m_context.map.onMap(dest.x, dest.y))
                {
                    continue;
                }
                Terrain* pTerrain = m_context.map.getTerrain(dest.x, dest.y);
                Unit* pTransport = pTerrain != nullptr ? pTerrain->getUnit() : nullptr;
                if (pTransport == nullptr || pTransport == actor.pUnit ||
                    pTransport->getOwner() != &m_context.player ||
                    pTransport->getLoadingPlace() <= pTransport->getLoadedUnitCount() ||
                    !pTransport->getTransportUnits().contains(actorUnitId))
                {
                    continue;
                }
                const std::int32_t transportKi = m_context.knowledge.unitIndexAt(dest.x, dest.y);
                if (transportKi == Coordinator::NO_UNIT || transportKi == actor.unitIndex)
                {
                    continue;
                }
                const std::vector<QPoint> enginePath = pfs.getPathFast(dest.x, dest.y);
                if (enginePath.empty())
                {
                    continue;
                }
                const qint32 costs = pfs.getCosts(enginePath);
                spGameAction pLoadAction = MemoryManagement::create<GameAction>(CoreAI::ACTION_LOAD, &m_context.map);
                pLoadAction->setTarget(QPoint(actor.tile.x, actor.tile.y));
                pLoadAction->setMovepath(enginePath, costs);
                if (!pLoadAction->canBePerformed(CoreAI::ACTION_LOAD, EMPTY_FIELD_ACTION, &m_context.player))
                {
                    continue;
                }
                MoveOption opt;
                opt.destination = dest;
                opt.path = Coordinator::pathFromEngineOrder(enginePath);
                opt.enginePath = enginePath;
                opt.costs = costs;
                const std::int32_t trHp = std::max<std::int32_t>(1, pTransport->getHpRounded());
                const Coordinator::ServiceFacts loadFacts{
                    .partnerUnitId = transportKi,
                    .partnerReplacementCost = replacementCost(transportKi, *pTransport),
                    .partnerHpStepsBefore = trHp,
                    .partnerHpStepsAfter = trHp,
                    .serviceKind = Coordinator::ServiceActionKind::Load,
                    .transportSlotsAvailable = std::max<std::int32_t>(
                        1, pTransport->getLoadingPlace() - pTransport->getLoadedUnitCount()),
                };
                Coordinator::CandidateBundle candidate = makeCandidate(actor, opt, actor.hpSteps, VictimOverride{});
                candidate.bundle.components.push_back(Coordinator::serviceComponent(loadFacts));
                addCandidate(std::move(candidate), result);
            }
            // 1b. Same-turn forward rendezvous: transport moves via ACTION_WAIT to q first, passenger ACTION_LOADs at q second.
            const auto actorGridQuery = !unmovedCompatibleTransports.empty()
                ? m_context.mobility.queryForUnit(m_context.map, *actor.pUnit)
                : Coordinator::MobilityFieldCache::UnitGridQuery{};
            for (const auto & [transportKi, pTransport] : unmovedCompatibleTransports)
            {
                const TilePoint trOrigin{pTransport->Unit::getX(), pTransport->Unit::getY()};
                const qint32 trMove = pTransport->getMovementpoints(QPoint(trOrigin.x, trOrigin.y));
                if (trMove <= 0)
                {
                    continue;
                }
                const Coordinator::MobilityCostGrid * pTrGrid = mobilityGridFor(transportKi);
                const Coordinator::MobilityCostGrid * pActGrid = mobilityGridFor(actor.unitIndex);
                if (pTrGrid != nullptr && !pTrGrid->hasZeroCost() &&
                    pActGrid != nullptr && !pActGrid->hasZeroCost() &&
                    Coordinator::manhattanDistance(actor.tile, trOrigin) > actor.movementPoints + trMove)
                {
                    continue;
                }
                const std::int32_t trHp = std::max<std::int32_t>(1, pTransport->getHpRounded());
                const MilliFunds trCost = replacementCost(transportKi, *pTransport);
                const std::int32_t trSlots = std::max<std::int32_t>(
                    1, pTransport->getLoadingPlace() - pTransport->getLoadedUnitCount());
                for (const TilePoint q : transportRendezvousTiles(transportKi, *pTransport))
                {
                    Coordinator::pumpUiEventsIfDue();
                    if (q == actor.tile || q == trOrigin)
                    {
                        continue;
                    }
                    if (!Coordinator::canUnitStandOnBaseTile(actorGridQuery, *actor.pUnit, q.x, q.y))
                    {
                        continue;
                    }
                    const std::vector<QPoint> enginePath = pfs.getPathFast(q.x, q.y);
                    if (enginePath.empty())
                    {
                        continue;
                    }
                    const qint32 costs = pfs.getCosts(enginePath);
                    if (costs < 0 || costs > actor.movementPoints)
                    {
                        continue;
                    }
                    MoveOption opt;
                    opt.destination = q;
                    opt.path = Coordinator::pathFromEngineOrder(enginePath);
                    opt.enginePath = enginePath;
                    opt.costs = costs;
                    const Coordinator::ServiceFacts loadFacts{
                        .partnerUnitId = transportKi,
                        .partnerReplacementCost = trCost,
                        .partnerHpStepsBefore = trHp,
                        .partnerHpStepsAfter = trHp,
                        .serviceKind = Coordinator::ServiceActionKind::Load,
                        .transportSlotsAvailable = trSlots,
                    };
                    Coordinator::CandidateBundle candidate = makeCandidate(actor, opt, actor.hpSteps, VictimOverride{});
                    candidate.bundle.components.push_back(Coordinator::serviceComponent(loadFacts));
                    addCandidate(std::move(candidate), result);
                }
            }
        }

        addTransportUnloadCandidates(actor, options, false, result);
        addSupportCandidates(actor, options, false, result);
    }

    void CandidateBuilder::addSupportCandidates(const ShotSource & actor, const std::vector<MoveOption> & options,
                                                bool isFollow,
                                                std::vector<Coordinator::CandidateBundle> & result)
    {
        if (actor.pUnit == nullptr || options.empty())
        {
            return;
        }
        const QStringList actionList = actor.pUnit->getActionList();

        // 3. Generic unit resupply / repair actions discovered strictly via actionList + canBePerformed.
        struct SupportAllSpec
        {
            QString actionId;
            Coordinator::SupportActionCode code;
        };
        std::vector<SupportAllSpec> supportAllSpecs;
        if (actionList.contains(QLatin1String(CoreAI::ACTION_SUPPORTALL_RATION_MONEY)))
            supportAllSpecs.push_back({QLatin1String(CoreAI::ACTION_SUPPORTALL_RATION_MONEY),
                                       Coordinator::SupportActionCode::RationMoney});
        if (actionList.contains(QLatin1String(CoreAI::ACTION_SUPPORTALL_RATION)))
            supportAllSpecs.push_back({QLatin1String(CoreAI::ACTION_SUPPORTALL_RATION),
                                       Coordinator::SupportActionCode::Ration});
        if (!supportAllSpecs.empty())
        {
            const std::int32_t mapW = m_context.map.getMapWidth();
            const std::int32_t mapH = m_context.map.getMapHeight();
            const std::size_t cellCount =
                (mapW > 0 && mapH > 0) ? static_cast<std::size_t>(mapW) * static_cast<std::size_t>(mapH) : 0U;
            std::vector<std::uint8_t> adjReachable(cellCount, 0);
            auto markNeighbors = [&](TilePoint center) {
                for (const Coordinator::EntryDirection dir : Coordinator::ENTRY_DIRECTIONS)
                {
                    const Coordinator::StepVector step = Coordinator::entryStep(dir);
                    const std::int32_t ax = center.x + step.dx;
                    const std::int32_t ay = center.y + step.dy;
                    if (!m_context.map.onMap(ax, ay))
                        continue;
                    adjReachable[static_cast<std::size_t>(ay) * static_cast<std::size_t>(mapW) +
                                 static_cast<std::size_t>(ax)] = 1;
                }
            };
            // Mark every tile orthogonally adjacent to any friendly unit that needs or can consume fuel/ammo this turn.
            for (const std::int32_t ownIdx : m_pCache->oursUnits)
            {
                if (ownIdx == actor.unitIndex)
                    continue;
                Unit * pOther = liveUnit(ownIdx);
                if (pOther == nullptr || pOther == actor.pUnit || pOther->getOwner() != &m_context.player)
                    continue;
                const TilePoint oOrig{pOther->Unit::getX(), pOther->Unit::getY()};
                const bool needsNow = unitNeedsFuelOrAmmo(pOther);
                if (pOther->getHasMoved())
                {
                    if (needsNow)
                        markNeighbors(oOrig);
                    continue;
                }
                const bool usesConsumables = needsNow || pOther->getMaxFuel() > 0 ||
                    pOther->getMaxAmmo1() > 0 || pOther->getMaxAmmo2() > 0;
                if (!usesConsumables)
                    continue;
                const qint32 oMove = pOther->getMovementpoints(QPoint(oOrig.x, oOrig.y));
                if (oMove <= 0)
                {
                    if (needsNow || pOther->getMaxAmmo1() > 0 || pOther->getMaxAmmo2() > 0)
                        markNeighbors(oOrig);
                    continue;
                }
                Coordinator::SingleTurnMoveMap allyPfs(m_context.mobility, m_context.map, *pOther, m_context.player);
                for (const QPoint & node : allyPfs.getAllNodePointsFast(oMove + NODE_COST_BOUND_MARGIN))
                {
                    const TilePoint nt{node.x(), node.y()};
                    if (!m_context.map.onMap(nt.x, nt.y))
                        continue;
                    if (nt == oOrig && !needsNow && pOther->getMaxAmmo1() <= 0 && pOther->getMaxAmmo2() <= 0)
                        continue;
                    Terrain * pNTerr = m_context.map.getTerrain(nt.x, nt.y);
                    Unit * pOcc = pNTerr != nullptr ? pNTerr->getUnit() : nullptr;
                    if (pOcc != nullptr && pOcc != pOther &&
                        (pOcc->getOwner() != &m_context.player || pOcc->getHasMoved()))
                    {
                        continue;
                    }
                    markNeighbors(nt);
                }
            }
            for (const auto & spec : supportAllSpecs)
            {
                for (const MoveOption & option : options)
                {
                    Coordinator::pumpUiEventsIfDue();
                    if (!m_context.map.onMap(option.destination.x, option.destination.y))
                        continue;
                    const std::size_t destIdx =
                        static_cast<std::size_t>(option.destination.y) * static_cast<std::size_t>(mapW) +
                        static_cast<std::size_t>(option.destination.x);
                    if (destIdx >= adjReachable.size() || adjReachable[destIdx] == 0)
                        continue;
                    bool hasStartAdjFriendly = false;
                    for (const Coordinator::EntryDirection dir : Coordinator::ENTRY_DIRECTIONS)
                    {
                        const Coordinator::StepVector step = Coordinator::entryStep(dir);
                        const TilePoint adj{option.destination.x + step.dx, option.destination.y + step.dy};
                        if (!m_context.map.onMap(adj.x, adj.y))
                            continue;
                        Terrain * pAdjTerrain = m_context.map.getTerrain(adj.x, adj.y);
                        Unit * pAdj = pAdjTerrain != nullptr ? pAdjTerrain->getUnit() : nullptr;
                        if (pAdj != nullptr && pAdj != actor.pUnit && pAdj->getOwner() == &m_context.player)
                        {
                            hasStartAdjFriendly = true;
                            break;
                        }
                    }
                    if (!isFollow)
                    {
                        const QString & checkId = hasStartAdjFriendly
                            ? spec.actionId
                            : QString::fromLatin1(CoreAI::ACTION_WAIT);
                        if (!checkUnitActionLegalAt(m_context.map, m_context.player, actor.tile, checkId,
                                                    option.enginePath, option.costs))
                            continue;
                    }
                    const Coordinator::ServiceFacts facts{
                        .serviceKind = Coordinator::ServiceActionKind::SupportAll,
                        .supportAction = spec.code,
                        .refillsFuel = true,
                        .refillsAmmo = true,
                    };
                    Coordinator::CandidateBundle candidate =
                        makeCandidate(actor, option, actor.hpSteps, VictimOverride{});
                    candidate.bundle.components.push_back(Coordinator::serviceComponent(facts));
                    addCandidate(std::move(candidate), result);
                }
            }
        }

        // 3b. Single-target support / repair actions (FREEREPAIR / REPAIR / SUPPLY).
        if (isFollow)
            return;
        struct SupportSingleSpec
        {
            QString actionId;
            Coordinator::SupportActionCode code;
            bool heals;
            bool freeHeal;
        };
        std::vector<SupportSingleSpec> supportSingleSpecs;
        if (actionList.contains(QLatin1String(CoreAI::ACTION_SUPPORTSINGLE_FREEREPAIR)))
            supportSingleSpecs.push_back({QLatin1String(CoreAI::ACTION_SUPPORTSINGLE_FREEREPAIR),
                                          Coordinator::SupportActionCode::SingleFreeRepair, true, true});
        if (actionList.contains(QLatin1String(CoreAI::ACTION_SUPPORTSINGLE_REPAIR)))
            supportSingleSpecs.push_back({QLatin1String(CoreAI::ACTION_SUPPORTSINGLE_REPAIR),
                                          Coordinator::SupportActionCode::SingleRepair, true, false});
        if (actionList.contains(QLatin1String(CoreAI::ACTION_SUPPORTSINGLE_SUPPLY)))
            supportSingleSpecs.push_back({QLatin1String(CoreAI::ACTION_SUPPORTSINGLE_SUPPLY),
                                          Coordinator::SupportActionCode::SingleSupply, false, true});
        if (!supportSingleSpecs.empty())
        {
            const qint32 playerFunds = std::max<qint32>(0, m_context.player.getFunds());
            for (const auto & spec : supportSingleSpecs)
            {
                for (const MoveOption & option : options)
                {
                    Coordinator::pumpUiEventsIfDue();
                    bool checkedLegal = false;
                    bool isLegal = false;
                    for (const Coordinator::EntryDirection dir : Coordinator::ENTRY_DIRECTIONS)
                    {
                        const Coordinator::StepVector step = Coordinator::entryStep(dir);
                        const TilePoint adj{option.destination.x + step.dx, option.destination.y + step.dy};
                        if (!m_context.map.onMap(adj.x, adj.y))
                            continue;
                        Terrain * pAdjTerrain = m_context.map.getTerrain(adj.x, adj.y);
                        Unit * pAdj = pAdjTerrain != nullptr ? pAdjTerrain->getUnit() : nullptr;
                        if (pAdj == nullptr || pAdj == actor.pUnit || pAdj->getOwner() != &m_context.player)
                            continue;
                        const std::int32_t partnerKi = m_context.knowledge.unitIndexAt(adj.x, adj.y);
                        if (partnerKi == Coordinator::NO_UNIT)
                            continue;
                        const std::int32_t hpBefore = std::max<std::int32_t>(1, pAdj->getHpRounded());
                        const bool canHeal = spec.heals && hpBefore < Coordinator::UNIT_HP_STEPS;
                        if (!canHeal && !unitNeedsFuelOrAmmo(pAdj))
                            continue;
                        if (!checkedLegal)
                        {
                            checkedLegal = true;
                            isLegal = checkUnitActionLegalAt(m_context.map, m_context.player, actor.tile,
                                                             spec.actionId, option.enginePath, option.costs);
                        }
                        if (!isLegal)
                            break;
                        std::int32_t healSteps = canHeal ? 1 : 0;
                        Coordinator::MilliFunds fundsCost = 0;
                        if (healSteps > 0 && !spec.freeHeal)
                        {
                            const qint32 rawCost = std::max<qint32>(
                                0, static_cast<qint32>(std::floor(
                                       static_cast<double>(pAdj->getUnitCosts()) *
                                       (static_cast<double>(healSteps) / Coordinator::UNIT_HP_STEPS) *
                                       pAdj->getRepairCostModifier())));
                            if (rawCost <= playerFunds)
                                fundsCost = Coordinator::toMilliFunds(rawCost);
                            else
                                healSteps = 0;
                        }
                        if (healSteps == 0 && !unitNeedsFuelOrAmmo(pAdj))
                            continue;
                        const Coordinator::MilliFunds pCost =
                            Coordinator::toMilliFunds(std::max<qint32>(0, pAdj->getUnitCosts()));
                        const Coordinator::ServiceFacts facts{
                            .partnerUnitId = partnerKi,
                            .partnerReplacementCost = pCost,
                            .partnerHpStepsBefore = hpBefore,
                            .partnerHpStepsAfter = std::min(Coordinator::UNIT_HP_STEPS, hpBefore + healSteps),
                            .serviceKind = Coordinator::ServiceActionKind::SupportSingle,
                            .supportAction = spec.code,
                            .partnerKnowledgeIndex = partnerKi,
                            .supportTargetTile = adj,
                            .repairHealSteps = healSteps,
                            .repairFundsCost = fundsCost,
                            .refillsFuel = true,
                            .refillsAmmo = true,
                        };
                        Coordinator::CandidateBundle candidate =
                            makeCandidate(actor, option, actor.hpSteps, VictimOverride{});
                        candidate.bundle.components.push_back(Coordinator::serviceComponent(facts));
                        addCandidate(std::move(candidate), result);
                    }
                }
            }
        }
    }

    std::vector<Coordinator::CandidateBundle> CandidateBuilder::build(std::int32_t actorUnitIndex,
                                                                      std::optional<std::size_t> & todayCount)
    {
        Coordinator::MobilityFieldCache::ScopedFreeze mobilityFreeze(m_context.mobility, m_context.map);
        std::vector<Coordinator::CandidateBundle> result;
        const std::int64_t oracleCallsBefore = m_context.oracle.callCount();
        const std::int64_t oracleHitsBefore = m_context.oracle.hitCount();
        const std::vector<Coordinator::KnownUnit> & units = m_context.knowledge.units();
        if (actorUnitIndex < 0 || actorUnitIndex >= static_cast<std::int32_t>(units.size()))
        {
            AI_CONSOLE_PRINT("Coordinator::buildCandidateBundles() unknown actor index " +
                             QString::number(actorUnitIndex), GameConsole::eERROR);
            return result;
        }
        const Coordinator::KnownUnit & known = units[static_cast<std::size_t>(actorUnitIndex)];
        if (known.hasMoved || m_context.knowledge.relation(known.ownerId) != Coordinator::Relation::Own)
        {
            AI_CONSOLE_PRINT("Coordinator::buildCandidateBundles() actor " + QString::number(actorUnitIndex) +
                             " is not an unmoved own unit", GameConsole::eERROR);
            return result;
        }
        ShotSource actor;
        if (!describeShooter(actorUnitIndex, known.hpRounded, TilePoint{known.x, known.y}, actor))
        {
            return result;
        }
        m_actorEngineUnitId = actor.pUnit->getUniqueID();
        m_pActor = actor.pUnit;
        const Coordinator::PropertyFacts* pOriginProperty =
            propertyAt(actor.tile);
        m_actorOnActiveFriendlyProduction =
            pOriginProperty != nullptr &&
            pOriginProperty->canProduce &&
            m_context.knowledge.relation(
                pOriginProperty->ownerId) ==
                Coordinator::Relation::Own;
        m_actorShotsAtOrigin = nextShotSpan(actor, VictimOverride{}, Coordinator::NO_UNIT);
        m_enemyShotsAtOrigin = enemyShotSpan(actor, VictimOverride{});
        Coordinator::SingleTurnMoveMap pfs(m_context.mobility, m_context.map, *actor.pUnit, m_context.player);
        std::vector<MoveOption> followOptions;
        const std::vector<MoveOption> options = collectMoveOptions(actor, pfs, followOptions);
        todayCount = Coordinator::appendFollowersBehind(
            result,
            [&](std::vector<Coordinator::CandidateBundle> & candidates)
            {
                addPositionalCandidates(actor, options, candidates);
                addFireCandidates(actor, options, candidates);
                addCaptureCandidates(actor, options, candidates);
                addMissileCandidates(actor, options, false, candidates);
                addTransportCandidates(actor, options, pfs, candidates);
            },
            // The master enforces the prior occupant's departure and the engine revalidates the order live.
            [&](std::vector<Coordinator::CandidateBundle> & candidates)
            {
                addPositionalCandidates(actor, followOptions, candidates);
                addFireCandidates(actor, followOptions, candidates);
                addCaptureCandidates(actor, followOptions, candidates);
                addMissileCandidates(actor, followOptions, true, candidates);
                addTransportUnloadCandidates(actor, followOptions, true, candidates);
                addSupportCandidates(actor, followOptions, true, candidates);
            });
        m_stats.oracleCalls += m_context.oracle.callCount() - oracleCallsBefore;
        m_stats.oracleHits += m_context.oracle.hitCount() - oracleHitsBefore;
        return result;
    }

    void CandidateBuilder::appendBreakthrough(std::int32_t actorUnitIndex,
                                              std::span<const Coordinator::KillableEnemyTarget> killableEnemies,
                                              std::vector<Coordinator::CandidateBundle> & result,
                                              std::optional<std::size_t> & todayCount)
    {
        if (killableEnemies.empty())
            return;
        Coordinator::MobilityFieldCache::ScopedFreeze mobilityFreeze(m_context.mobility, m_context.map);
        m_generationIndex = 0;
        for (const Coordinator::CandidateBundle & existing : result)
        {
            if (existing.generationIndex >= m_generationIndex)
                m_generationIndex = existing.generationIndex + 1;
        }
        const std::vector<Coordinator::KnownUnit> & units = m_context.knowledge.units();
        if (actorUnitIndex < 0 || actorUnitIndex >= static_cast<std::int32_t>(units.size()))
            return;
        const Coordinator::KnownUnit & known = units[static_cast<std::size_t>(actorUnitIndex)];
        if (known.hasMoved || known.movementPoints <= 0 || known.ignoresUnitCollision ||
            m_context.knowledge.relation(known.ownerId) != Coordinator::Relation::Own)
            return;
        ShotSource actor;
        if (!describeShooter(actorUnitIndex, known.hpRounded, TilePoint{known.x, known.y}, actor))
            return;
        const Coordinator::MobilityCostGrid* pGrid = mobilityGridFor(actorUnitIndex);
        if (pGrid == nullptr)
            return;
        const Coordinator::DistanceField & reach = reachFrom(actor, *pGrid);
        std::map<std::pair<std::int32_t, std::int32_t>, Coordinator::KillableEnemyTarget> killableByTile;
        QSet<qint32> ignoredIds;
        bool anyKillableReachable = false;
        for (const auto & k : killableEnemies)
        {
            if (k.engineUnitId == Coordinator::NO_UNIT || k.knowledgeIndex < 0)
                continue;
            killableByTile.emplace(std::pair{k.tile.x, k.tile.y}, k);
            ignoredIds.insert(k.engineUnitId);
            if (!anyKillableReachable && reach.reachable(k.tile.x, k.tile.y, actor.movementPoints))
                anyKillableReachable = true;
        }
        if (!anyKillableReachable || ignoredIds.isEmpty())
            return;

        m_actorEngineUnitId = actor.pUnit->getUniqueID();
        m_pActor = actor.pUnit;
        const Coordinator::PropertyFacts* pOriginProperty = propertyAt(actor.tile);
        m_actorOnActiveFriendlyProduction =
            pOriginProperty != nullptr && pOriginProperty->canProduce &&
            m_context.knowledge.relation(pOriginProperty->ownerId) == Coordinator::Relation::Own;
        m_actorShotsAtOrigin = nextShotSpan(actor, VictimOverride{}, Coordinator::NO_UNIT);
        m_enemyShotsAtOrigin = enemyShotSpan(actor, VictimOverride{});

        Coordinator::SingleTurnMoveMap pfs(
            m_context.mobility, m_context.map, *actor.pUnit, m_context.player, &ignoredIds);
        std::vector<MoveOption> breakthroughOptions;
        for (const QPoint & node : pfs.getAllNodePointsFast(actor.movementPoints + NODE_COST_BOUND_MARGIN))
        {
            const TilePoint destination{node.x(), node.y()};
            if (destination == actor.tile)
                continue;
            Terrain* pTerrain = m_context.map.getTerrain(destination.x, destination.y);
            if (pTerrain == nullptr)
                continue;
            const std::vector<QPoint> enginePath = pfs.getPathFast(destination.x, destination.y);
            if (enginePath.empty())
                continue;
            const std::vector<TilePoint> path = Coordinator::pathFromEngineOrder(enginePath);
            std::vector<std::int32_t> reqIds;
            std::vector<std::int32_t> reqKis;
            for (std::size_t pi = 1; pi < path.size(); ++pi)
            {
                if (const auto ktIt = killableByTile.find(std::pair{path[pi].x, path[pi].y});
                    ktIt != killableByTile.end())
                {
                    if (std::ranges::find(reqIds, ktIt->second.engineUnitId) == reqIds.end())
                    {
                        reqIds.push_back(ktIt->second.engineUnitId);
                        reqKis.push_back(ktIt->second.knowledgeIndex);
                    }
                }
            }
            if (reqIds.empty())
                continue;

            Unit* pOcc = pTerrain->getUnit();
            if (pOcc != nullptr && pOcc->isStealthed(&m_context.player))
                pOcc = nullptr;
            Unit* clearingUnit = nullptr;
            Unit* vacatingUnit = nullptr;
            if (pOcc != nullptr)
            {
                if (killableByTile.contains(std::pair{destination.x, destination.y}))
                    clearingUnit = pOcc;
                else if (pOcc != actor.pUnit && Coordinator::followTileOffered(m_context.followTiles, destination, actor.tile))
                    vacatingUnit = pOcc;
                else
                    continue;
            }
            MoveOption option;
            option.destination = destination;
            option.path = path;
            option.enginePath = enginePath;
            option.costs = pfs.getCosts(option.enginePath);
            option.vacatingUnit = vacatingUnit;
            option.clearingUnit = clearingUnit;
            option.requiredKilledEnemyIds = std::move(reqIds);
            option.requiredKilledKnowledgeIndices = std::move(reqKis);
            breakthroughOptions.push_back(std::move(option));
        }
        if (breakthroughOptions.empty())
            return;

        std::vector<MoveOption> directBreakthrough;
        std::vector<MoveOption> followBreakthrough;
        for (auto & opt : breakthroughOptions)
        {
            if (opt.vacatingUnit != nullptr)
                followBreakthrough.push_back(std::move(opt));
            else
                directBreakthrough.push_back(std::move(opt));
        }
        const std::size_t baseCount = result.size();
        addPositionalCandidates(actor, directBreakthrough, result);
        addFireCandidates(actor, directBreakthrough, result);
        addCaptureCandidates(actor, directBreakthrough, result);
        addPositionalCandidates(actor, followBreakthrough, result);
        addFireCandidates(actor, followBreakthrough, result);
        addCaptureCandidates(actor, followBreakthrough, result);
        if (result.size() > baseCount && !todayCount.has_value())
            todayCount = baseCount;
    }
}

namespace Coordinator
{
    // A tile whose unit no longer matches the snapshot is a stale index, not the unit the caller asked for.
    Unit* liveUnitFor(GameMap & map, const KnownUnit & known)
    {
        if (known.carrier != KnownUnit::NO_CARRIER)
        {
            return nullptr;
        }
        Terrain* pTerrain = map.getTerrain(known.x, known.y);
        if (pTerrain == nullptr)
        {
            return nullptr;
        }
        Unit* pUnit = pTerrain->getUnit();
        if (pUnit == nullptr || pUnit->getUnitID() != known.unitId)
        {
            return nullptr;
        }
        Player* pOwner = pUnit->getOwner();
        if (pOwner == nullptr || pOwner->getPlayerID() != known.ownerId)
        {
            return nullptr;
        }
        return pUnit;
    }

    std::int32_t resolveRemainingTurnLimit(GameMap & map)
    {
        GameRules* pRules = map.getGameRules();
        if (pRules == nullptr)
        {
            return NO_TURN_LIMIT;
        }
        std::int32_t tightest = NO_TURN_LIMIT;
        const std::array<QString, 3> turnRules{
            TURN_LIMIT_VICTORY_RULE,
            QStringLiteral("VICTORYRULE_TURNLIMIT_CAPTURE_RACE"),
            QStringLiteral("VICTORYRULE_TURNLIMIT_SCORE_RACE"),
        };
        for (const QString & ruleId : turnRules)
        {
            VictoryRule* pRule = pRules->getVictoryRule(ruleId);
            if (pRule == nullptr)
                continue;
            const std::int32_t rem = remainingTurnLimit(pRule->getRuleValue(TURN_LIMIT_RULE_ITEM), map.getCurrentDay());
            if (rem != NO_TURN_LIMIT && (tightest == NO_TURN_LIMIT || rem < tightest))
                tightest = rem;
        }
        return tightest;
    }

    ValuationContext makeValuationContext(GameMap & map)
    {
        const Settings * pSettings = Settings::getInstance();
        const std::int32_t configuredHorizon =
            pSettings != nullptr ? pSettings->getCoordinatedHorizon() : COORDINATED_HORIZON_AUTO;
        return ValuationContext{resolveConfiguredHorizon(
            map.getMapWidth(), map.getMapHeight(), resolveRemainingTurnLimit(map), configuredHorizon)};
    }

    std::vector<CandidateBundle> buildCandidateBundles(const BundleBuildContext & context, std::int32_t actorUnitIndex,
                                                       BundleBuildStats & stats,
                                                       std::optional<std::size_t>* pTodayCount)
    {
        CandidateBuilder builder(context, stats);
        std::optional<std::size_t> todayCount;
        std::vector<CandidateBundle> candidates = builder.build(actorUnitIndex, todayCount);
        if (pTodayCount != nullptr)
        {
            *pTodayCount = todayCount;
        }
        return candidates;
    }

    void appendKillBreakthroughCandidates(const BundleBuildContext & context,
                                          std::span<const KillableEnemyTarget> killableEnemies,
                                          std::int32_t actorUnitIndex,
                                          std::vector<CandidateBundle> & candidates,
                                          std::optional<std::size_t>* pTodayCount,
                                          BundleBuildStats & stats)
    {
        if (killableEnemies.empty())
            return;
        CandidateBuilder builder(context, stats);
        std::optional<std::size_t> todayCount = pTodayCount != nullptr ? *pTodayCount : std::nullopt;
        builder.appendBreakthrough(actorUnitIndex, killableEnemies, candidates, todayCount);
        if (pTodayCount != nullptr)
            *pTodayCount = todayCount;
    }
}
