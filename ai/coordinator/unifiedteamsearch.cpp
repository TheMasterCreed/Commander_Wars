#include "ai/coordinator/unifiedteamsearch_internal.h"

#include <QByteArray>
#include <QDebug>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>

namespace Coordinator
{
    namespace
    {
        constexpr int SURVIVAL_STAY_CAP_MIN_HP = 1;
        constexpr std::size_t UNIFIED_INITIAL_SEED_COUNT = 5U;

        bool isSafeSeedCandidate(const MasterCandidate & c)
        {
            return !c.source.replyFacts || !c.source.replyFacts->tile ||
                   c.source.replyFacts->tile->shooters.empty();
        }
    }

    bool isMultiOrSingleUnloadBundle(const ActionBundle & b)
    {
        if (b.components.empty())
        {
            return false;
        }
        for (const auto & comp : b.components)
        {
            if (comp.kind != ComponentKind::Service ||
                comp.service.serviceKind != ServiceActionKind::Unload)
            {
                return false;
            }
        }
        return true;
    }

    bool hasAnyConditionalUnload(const MasterActor & trAct, const MasterCandidate & c)
    {
        bool found = false;
        forEachConditionalUnloadPassKi(trAct, c, [&](int, TilePoint) { found = true; });
        return found;
    }

    bool isRepairOrSupportServiceKind(ServiceActionKind kind)
    {
        return kind == ServiceActionKind::SupportAll ||
               kind == ServiceActionKind::SupportSingle ||
               kind == ServiceActionKind::Repair;
    }

    bool isRepairOrSupportBundle(const ActionBundle & b)
    {
        const auto * comp = singleComponentOf(b);
        return comp != nullptr && comp->kind == ComponentKind::Service &&
               isRepairOrSupportServiceKind(comp->service.serviceKind);
    }

    bool isPureWaitCandidate(const MasterCandidate & c)
    {
        return !c.capture.has_value() &&
               c.targetUnitId == NO_UNIT &&
               !isTransportLoadBundle(c.source.bundle) &&
               !isMultiOrSingleUnloadBundle(c.source.bundle) &&
               !isRepairOrSupportBundle(c.source.bundle) &&
               !isMissileLaunchBundle(c.source.bundle);
    }

    bool isInPlaceWaitCandidate(const MasterCandidate & c)
    {
        return c.destination == c.origin && isPureWaitCandidate(c);
    }

    bool tileInVec(std::span<const TilePoint> vec, TilePoint t)
    {
        return std::ranges::find(vec, t) != vec.end();
    }

    static int findTeamTileOccupantSlot(
        const MasterAssignmentProblem & problem,
        std::span<const int> team,
        int skipSlot,
        TilePoint tile,
        std::span<const std::uint8_t> lockedMask = {})
    {
        for (const auto & other : problem.actors())
        {
            const int s = other.canonicalSlot;
            if (s == skipSlot || s < 0 || s >= static_cast<int>(team.size()))
            {
                continue;
            }
            if (!lockedMask.empty() &&
                static_cast<std::size_t>(s) < lockedMask.size() &&
                lockedMask[static_cast<std::size_t>(s)] != 0)
            {
                continue;
            }
            const int idx = team[static_cast<std::size_t>(s)];
            if (idx < 0 || idx >= static_cast<int>(other.candidates.size()))
            {
                continue;
            }
            const auto & oc = other.candidates[static_cast<std::size_t>(idx)];
            if (isTransportLoadBundle(oc.source.bundle))
            {
                continue;
            }
            if (oc.destination == tile)
            {
                return s;
            }
            if (isMultiOrSingleUnloadBundle(oc.source.bundle))
            {
                bool dropHit = false;
                forEachUnloadTile(oc, [&](TilePoint uTile) {
                    if (uTile == tile)
                    {
                        dropHit = true;
                    }
                });
                if (dropHit)
                {
                    return s;
                }
            }
        }
        return NO_REPLY_PASS_ACTOR;
    }

    int openRefinementOccupantSlot(
        const MasterAssignmentProblem & problem, std::span<const int> team, int skipSlot, TilePoint tile)
    {
        return findTeamTileOccupantSlot(problem, team, skipSlot, tile);
    }

    QString seedKindName(SeedKind kind)
    {
        switch (kind)
        {
            case SeedKind::StartingTeam:
                return QStringLiteral("STARTING_TEAM");
            case SeedKind::StartingTeamSanitized:
                return QStringLiteral("STARTING_TEAM_SANITIZED");
            case SeedKind::SafeStockClearFactories:
                return QStringLiteral("SAFE_STOCK_AND_CLEAR_FACTORIES");
            case SeedKind::DirectUnified:
                return QStringLiteral("DIRECT_UNIFIED_SEED");
            case SeedKind::FactoryPriority:
                return QStringLiteral("FACTORY_PRIORITY_SEED");
            case SeedKind::CleanStockAndWait:
                return QStringLiteral("CLEAN_STOCK_AND_WAIT");
            case SeedKind::AllWait:
                return QStringLiteral("ALL_WAIT");
        }
        return QStringLiteral("STARTING_TEAM");
    }

    int findInPlaceWaitCandidate(const MasterActor & member)
    {
        for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
        {
            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
            if (c.plannable && c.actionKind == PlanBundleKind::Wait && c.destination == c.origin)
            {
                return opt;
            }
        }
        return NO_CANDIDATE;
    }

    int findInPlaceHoldOrCaptureCandidate(const MasterActor & member)
    {
        for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
        {
            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
            if (c.plannable && c.capture.has_value() && c.destination == c.origin)
            {
                return opt;
            }
        }
        return findInPlaceWaitCandidate(member);
    }

    bool unifiedCanChangeSlot(const MasterAssignmentProblem & problem, const MasterActor & member)
    {
        return problem.canChangeActor(member.canonicalSlot) || problem.canChangeCombatHelper(member);
    }

    CaptureRankTuple captureSeedRank(const MasterCandidate & c,
                                     std::span<const PropertyFacts> properties,
                                     const BattlefieldKnowledge & knowledge)
    {
        const int readyNow = (c.capture.has_value() && c.capture->turnsUntilOwned <= 0) ? 1 : 0;
        const int turnsUntil = c.capture.has_value() ? c.capture->turnsUntilOwned : std::numeric_limits<int>::max();
        int isEnemyHq = 0;
        int canProduce = 0;
        int isEnemyProp = 0;
        int isStrategic = 0;
        qint32 income = 0;
        for (const auto & prop : properties)
        {
            if (TilePoint{prop.x, prop.y} != c.destination)
            {
                continue;
            }
            const Relation rel = knowledge.relation(prop.ownerId);
            const bool enemyProp = prop.ownerId != NO_OWNER &&
                (knowledge.observerId() == NO_OWNER ? true : rel == Relation::Enemy);
            isEnemyHq = (prop.objective == ObjectiveKind::Headquarters && enemyProp) ? 1 : 0;
            canProduce = prop.canProduce ? 1 : 0;
            isEnemyProp = enemyProp ? 1 : 0;
            isStrategic = (prop.objective != ObjectiveKind::None || prop.rawIncomePerTurn == 0) ? 1 : 0;
            income = std::max(prop.incomePerTurn, prop.rawIncomePerTurn);
            break;
        }
        return CaptureRankTuple{readyNow, isEnemyHq, canProduce, isEnemyProp, isStrategic,
                                income, -turnsUntil, c.immediateValue.economicValue};
    }

    IncrementalTeamIndex::IncrementalTeamIndex(
        const MasterAssignmentProblem & prob,
        const BattlefieldKnowledge & knowledge,
        const CombatTerrain & terrain,
        std::span<const int> initialTeam)
        : problem(prob),
          local(terrain),
          width(std::max(0, terrain.width)),
          height(std::max(0, terrain.height)),
          cellCount(static_cast<std::size_t>(width) * static_cast<std::size_t>(height)),
          occCount(cellCount, 0),
          occSlotSum(cellCount, 0),
          targetHpByKi(terrain.units.size(), UNIT_HP_STEPS),
          teamDmgByKi(terrain.units.size(), 0),
          teamNonCyclicDmgByKi(terrain.units.size(), 0),
          slotOpt(prob.actors().size(), NO_CANDIDATE),
          slotTargetKi(prob.actors().size(), NO_UNIT),
          slotTargetEngineId(prob.actors().size(), NO_UNIT),
          slotFireDmg(prob.actors().size(), 0),
          slotSelfReq(prob.actors().size(), 0)
    {
        kiByEngineId.reserve(terrain.units.size());
        targetHpByEngineId.reserve(terrain.units.size());
        for (std::size_t ki = 0; ki < terrain.units.size(); ++ki)
        {
            const auto & pawn = terrain.units[ki];
            if (pawn.engineUnitId != NO_UNIT)
            {
                kiByEngineId.emplace(pawn.engineUnitId, static_cast<int>(ki));
            }
            if (!pawn.present || !pawn.enemy || pawn.engineUnitId == NO_UNIT)
            {
                continue;
            }
            const std::int32_t hpSteps = ki < knowledge.units().size()
                ? knowledge.units()[ki].hpRounded : UNIT_HP_STEPS;
            const std::int32_t clamped = std::max(1, hpSteps);
            targetHpByKi[ki] = clamped;
            targetHpByEngineId[pawn.engineUnitId] = clamped;
        }
        for (const auto & tile : terrain.breakableTerrains)
        {
            const auto hp = tile.rawHp.value_or(tile.hpSteps);
            if (hp > 0)
                targetHpByEngineId.try_emplace(encodeTerrainTargetId(tile.tile), hp);
        }
        rebuild(initialTeam);
    }

    std::int32_t IncrementalTeamIndex::targetHpStepsFor(std::int32_t engineId) const
    {
        const auto it = targetHpByEngineId.find(engineId);
        return it != targetHpByEngineId.end() ? it->second : UNIT_HP_STEPS;
    }

    int IncrementalTeamIndex::findKiByEngineId(std::int32_t engineId) const
    {
        const auto it = kiByEngineId.find(engineId);
        return it != kiByEngineId.end() ? it->second : NO_UNIT;
    }

    void IncrementalTeamIndex::applySlotDelta(int slot, int opt, int sign)
    {
        const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
        if (opt < 0 || opt >= static_cast<int>(member.candidates.size()))
        {
            return;
        }
        const auto & c = member.candidates[static_cast<std::size_t>(opt)];
        if (!isTransportLoadBundle(c.source.bundle))
        {
            if (onGrid(c.destination))
            {
                const std::size_t ci = cellIndex(c.destination);
                occCount[ci] += sign;
                occSlotSum[ci] += sign * slot;
            }
            if (isMultiOrSingleUnloadBundle(c.source.bundle))
            {
                forEachUnloadTile(c, [&](TilePoint uTile) {
                    if (uTile != c.destination && onGrid(uTile))
                    {
                        const std::size_t ci = cellIndex(uTile);
                        occCount[ci] += sign;
                        occSlotSum[ci] += sign * slot;
                    }
                });
            }
        }
        if (c.targetUnitId != NO_UNIT)
        {
            if (const auto * comp = singleComponentOf(c.source.bundle);
                comp && comp->kind == ComponentKind::Fire && comp->fire.damageSteps != 0)
            {
                const std::int32_t dmg = comp->fire.damageSteps;
                const bool selfReq = std::ranges::find(c.requiredKilledEnemyIds, c.targetUnitId) !=
                    c.requiredKilledEnemyIds.end();
                const int tKi = findKiByEngineId(c.targetUnitId);
                if (tKi >= 0 && tKi < static_cast<int>(teamDmgByKi.size()))
                {
                    teamDmgByKi[static_cast<std::size_t>(tKi)] += sign * dmg;
                    if (!selfReq)
                    {
                        teamNonCyclicDmgByKi[static_cast<std::size_t>(tKi)] += sign * dmg;
                    }
                }
                else
                {
                    extraDmgByEngineId[c.targetUnitId] += sign * dmg;
                    if (!selfReq)
                    {
                        extraNonCyclicDmgByEngineId[c.targetUnitId] += sign * dmg;
                    }
                }
                if (sign > 0)
                {
                    slotTargetKi[static_cast<std::size_t>(slot)] = tKi;
                    slotTargetEngineId[static_cast<std::size_t>(slot)] = c.targetUnitId;
                    slotFireDmg[static_cast<std::size_t>(slot)] = dmg;
                    slotSelfReq[static_cast<std::size_t>(slot)] = selfReq ? 1 : 0;
                }
                else
                {
                    slotTargetKi[static_cast<std::size_t>(slot)] = NO_UNIT;
                    slotTargetEngineId[static_cast<std::size_t>(slot)] = NO_UNIT;
                    slotFireDmg[static_cast<std::size_t>(slot)] = 0;
                    slotSelfReq[static_cast<std::size_t>(slot)] = 0;
                }
            }
        }
    }

    void IncrementalTeamIndex::rebuild(std::span<const int> team)
    {
        std::fill(occCount.begin(), occCount.end(), 0);
        std::fill(occSlotSum.begin(), occSlotSum.end(), 0);
        std::fill(teamDmgByKi.begin(), teamDmgByKi.end(), 0);
        std::fill(teamNonCyclicDmgByKi.begin(), teamNonCyclicDmgByKi.end(), 0);
        extraDmgByEngineId.clear();
        extraNonCyclicDmgByEngineId.clear();
        std::fill(slotOpt.begin(), slotOpt.end(), NO_CANDIDATE);
        std::fill(slotTargetKi.begin(), slotTargetKi.end(), NO_UNIT);
        std::fill(slotTargetEngineId.begin(), slotTargetEngineId.end(), NO_UNIT);
        std::fill(slotFireDmg.begin(), slotFireDmg.end(), 0);
        std::fill(slotSelfReq.begin(), slotSelfReq.end(), 0);
        for (std::size_t s = 0; s < team.size() && s < slotOpt.size(); ++s)
        {
            slotOpt[s] = team[s];
            applySlotDelta(static_cast<int>(s), team[s], 1);
        }
    }

    void IncrementalTeamIndex::updateSlot(int slot, int newOpt)
    {
        const int oldOpt = slotOpt[static_cast<std::size_t>(slot)];
        if (oldOpt == newOpt)
        {
            return;
        }
        applySlotDelta(slot, oldOpt, -1);
        slotOpt[static_cast<std::size_t>(slot)] = newOpt;
        applySlotDelta(slot, newOpt, 1);
    }

    void IncrementalTeamIndex::syncTeam(std::span<const int> team)
    {
        for (std::size_t s = 0; s < team.size() && s < slotOpt.size(); ++s)
        {
            if (slotOpt[s] != team[s])
            {
                updateSlot(static_cast<int>(s), team[s]);
            }
        }
    }

    bool IncrementalTeamIndex::destinationTaken(std::span<const int> team, int skipSlot, TilePoint tile) const
    {
        if (!onGrid(tile))
        {
            return openRefinementDestinationTaken(problem, team, skipSlot, tile);
        }
        const std::size_t ci = cellIndex(tile);
        const int cnt = occCount[ci];
        if (cnt == 0)
        {
            return false;
        }
        if (cnt == 1)
        {
            return occSlotSum[ci] != skipSlot;
        }
        return true;
    }

    int IncrementalTeamIndex::occupantSlotAt(std::span<const int> team, TilePoint tile, int skipSlot) const
    {
        if (onGrid(tile))
        {
            const std::size_t ci = cellIndex(tile);
            const int cnt = occCount[ci];
            if (cnt == 0)
            {
                return -1;
            }
            if (cnt == 1)
            {
                return occSlotSum[ci] != skipSlot ? occSlotSum[ci] : -1;
            }
        }
        for (const auto & other : problem.actors())
        {
            const int s = other.canonicalSlot;
            if (s == skipSlot)
            {
                continue;
            }
            const int opt = team[static_cast<std::size_t>(s)];
            const auto & c = other.candidates[static_cast<std::size_t>(opt)];
            if (isTransportLoadBundle(c.source.bundle))
            {
                continue;
            }
            if (c.destination == tile)
            {
                return s;
            }
            if (isMultiOrSingleUnloadBundle(c.source.bundle))
            {
                bool dropHit = false;
                forEachUnloadTile(c, [&](TilePoint uTile) {
                    if (uTile == tile)
                    {
                        dropHit = true;
                    }
                });
                if (dropHit)
                {
                    return s;
                }
            }
        }
        return -1;
    }

    bool IncrementalTeamIndex::isEnemyKilled(int skipSlot, int enemyKi) const
    {
        if (enemyKi < 0 || enemyKi >= static_cast<int>(local.units.size()))
        {
            return false;
        }
        const std::int32_t reqEngineId = local.units[static_cast<std::size_t>(enemyKi)].engineUnitId;
        if (reqEngineId == NO_UNIT)
        {
            return false;
        }
        std::int64_t dmg = teamDmgByKi[static_cast<std::size_t>(enemyKi)];
        if (skipSlot >= 0 && skipSlot < static_cast<int>(slotTargetKi.size()) &&
            slotTargetKi[static_cast<std::size_t>(skipSlot)] == enemyKi)
        {
            dmg -= slotFireDmg[static_cast<std::size_t>(skipSlot)];
        }
        return dmg >= targetHpByKi[static_cast<std::size_t>(enemyKi)];
    }

    bool IncrementalTeamIndex::isSafe(const MasterCandidate & c, int skipSlot) const
    {
        if (!c.source.replyFacts || !c.source.replyFacts->tile)
        {
            return true;
        }
        for (const auto & sh : c.source.replyFacts->tile->shooters)
        {
            if (!isEnemyKilled(skipSlot, sh.shooterIndex))
            {
                return false;
            }
        }
        return true;
    }

    int IncrementalTeamIndex::countLiveShooters(const MasterCandidate & c) const
    {
        if (!c.source.replyFacts || !c.source.replyFacts->tile)
        {
            return 0;
        }
        int live = 0;
        for (const auto & sh : c.source.replyFacts->tile->shooters)
        {
            if (!isEnemyKilled(NO_REPLY_PASS_ACTOR, sh.shooterIndex))
            {
                ++live;
            }
        }
        return live;
    }

    std::int64_t IncrementalTeamIndex::totalDmgOn(std::int32_t engineId, int skipSlot) const
    {
        const int tKi = findKiByEngineId(engineId);
        std::int64_t dmg = 0;
        if (tKi >= 0 && tKi < static_cast<int>(teamDmgByKi.size()))
        {
            dmg = teamDmgByKi[static_cast<std::size_t>(tKi)];
        }
        else if (const auto it = extraDmgByEngineId.find(engineId); it != extraDmgByEngineId.end())
        {
            dmg = it->second;
        }
        if (skipSlot >= 0 && skipSlot < static_cast<int>(slotTargetEngineId.size()) &&
            slotTargetEngineId[static_cast<std::size_t>(skipSlot)] == engineId)
        {
            dmg -= slotFireDmg[static_cast<std::size_t>(skipSlot)];
        }
        return dmg;
    }

    bool IncrementalTeamIndex::breakthroughDepsMet(int skipSlot, const MasterCandidate & c) const
    {
        if (c.requiredKilledEnemyIds.empty())
        {
            return true;
        }
        for (const std::int32_t reqId : c.requiredKilledEnemyIds)
        {
            const int tKi = findKiByEngineId(reqId);
            std::int64_t dmg = 0;
            if (tKi >= 0 && tKi < static_cast<int>(teamNonCyclicDmgByKi.size()))
            {
                dmg = teamNonCyclicDmgByKi[static_cast<std::size_t>(tKi)];
            }
            else if (const auto it = extraNonCyclicDmgByEngineId.find(reqId);
                     it != extraNonCyclicDmgByEngineId.end())
            {
                dmg = it->second;
            }
            if (skipSlot >= 0 && skipSlot < static_cast<int>(slotTargetEngineId.size()) &&
                slotTargetEngineId[static_cast<std::size_t>(skipSlot)] == reqId &&
                slotSelfReq[static_cast<std::size_t>(skipSlot)] == 0)
            {
                dmg -= slotFireDmg[static_cast<std::size_t>(skipSlot)];
            }
            const std::int32_t hp = (tKi >= 0 && tKi < static_cast<int>(targetHpByKi.size()))
                ? targetHpByKi[static_cast<std::size_t>(tKi)]
                : targetHpStepsFor(reqId);
            if (dmg < hp)
            {
                return false;
            }
        }
        return true;
    }

    int findStayCaptureCandidate(const MasterActor & member)
    {
        for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
        {
            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
            if (c.plannable && c.capture.has_value() && c.destination == c.origin)
            {
                return opt;
            }
        }
        return NO_CANDIDATE;
    }

    bool stayCaptureSurvivesE0(const MasterCandidate & stayCap,
                               const IncrementalTeamIndex * indexPtr,
                               int skipSlot)
    {
        if (!stayCap.source.replyFacts || !stayCap.source.replyFacts->tile ||
            stayCap.source.replyFacts->tile->shooters.empty())
        {
            return true;
        }
        const ReplyFacts & rf = *stayCap.source.replyFacts;
        double remHp = rf.actorRealHp > 0.0 ? rf.actorRealHp : static_cast<double>(UNIT_HP_STEPS);
        const auto & shooters = rf.tile->shooters;
        for (std::size_t si = 0; si < shooters.size() && si < rf.shots.size(); ++si)
        {
            const auto & sh = shooters[si];
            if (!sh.live)
            {
                continue;
            }
            if (indexPtr != nullptr && indexPtr->isEnemyKilled(skipSlot, sh.shooterIndex))
            {
                continue;
            }
            const double baseDmg = std::max(rf.shots[si].rawBase, rf.shots[si].withAmmo);
            if (baseDmg <= 0.0)
            {
                continue;
            }
            const std::int32_t defSteps = std::clamp<std::int32_t>(
                static_cast<std::int32_t>(std::ceil(remHp)), 1, UNIT_HP_STEPS);
            const double shotDmg = engineShotDamage(
                terrainReducedDamage(rf.terrain, baseDmg, static_cast<double>(sh.dayStartHpSteps), defSteps));
            remHp -= shotDmg / FastBattleEstimate::HP_SCALE;
            if (remHp <= 0.0)
            {
                return false;
            }
        }
        return remHp > 0.0;
    }

    bool isProtectedActivePartialCapture(const MasterActor & member,
                                         std::span<const PropertyFacts> properties,
                                         const BattlefieldKnowledge & knowledge)
    {
        const int ki = member.knowledgeUnitIndex;
        if (member.stockRow == NO_STOCK_ROW || ki < 0 ||
            static_cast<std::size_t>(ki) >= knowledge.units().size())
        {
            return false;
        }
        if (knowledge.units()[static_cast<std::size_t>(ki)].capturePoints <= 0)
        {
            return false;
        }
        const int stayCapOpt = findStayCaptureCandidate(member);
        if (stayCapOpt == NO_CANDIDATE)
        {
            return false;
        }
        const auto & stayCap = member.candidates[static_cast<std::size_t>(stayCapOpt)];
        const bool onUnownedProp = std::ranges::any_of(properties, [&](const PropertyFacts & p) {
            const Relation rel = knowledge.relation(p.ownerId);
            return p.capturable && TilePoint{p.x, p.y} == stayCap.origin &&
                   p.ownerId != knowledge.observerId() && rel != Relation::Allied;
        });
        return onUnownedProp && stayCaptureSurvivesE0(stayCap);
    }

    void assignProtectedPartialCaptures(const MasterAssignmentProblem & prob,
                                        const BattlefieldKnowledge & knowledge,
                                        std::span<const PropertyFacts> properties,
                                        std::vector<int> & seedVec)
    {
        for (const auto & member : prob.actors())
        {
            const int slot = member.canonicalSlot;
            if (!unifiedCanChangeSlot(prob, member) ||
                !isProtectedActivePartialCapture(member, properties, knowledge))
            {
                continue;
            }
            const int stayCap = findStayCaptureCandidate(member);
            if (stayCap != NO_CANDIDATE &&
                !openRefinementDestinationTaken(prob, seedVec, slot,
                                                member.candidates[static_cast<std::size_t>(stayCap)].destination))
            {
                seedVec[static_cast<std::size_t>(slot)] = stayCap;
            }
        }
    }

    void vacateBlockedCapturableTiles(const MasterAssignmentProblem & prob,
                                      const BattlefieldKnowledge & knowledge,
                                      std::span<const PropertyFacts> properties,
                                      const std::vector<TilePoint> & friendlyFactories,
                                      const UnifiedTeamEvaluator & evaluator,
                                      std::vector<int> & seedVec)
    {
        std::vector<TilePoint> blockedCapTiles;
        for (const auto & capper : prob.actors())
        {
            if (capper.stockRow == NO_STOCK_ROW)
            {
                continue;
            }
            for (const auto & c : capper.candidates)
            {
                if (!c.plannable || !c.capture.has_value())
                {
                    continue;
                }
                const int occ = openRefinementOccupantSlot(prob, seedVec, capper.canonicalSlot, c.destination);
                if (occ >= 0)
                {
                    blockedCapTiles.push_back(c.destination);
                }
            }
        }
        for (const TilePoint capTile : blockedCapTiles)
        {
            const int occ = openRefinementOccupantSlot(prob, seedVec, NO_REPLY_PASS_ACTOR, capTile);
            if (occ < 0)
            {
                continue;
            }
            const auto & blocker = prob.actors()[static_cast<std::size_t>(occ)];
            if (!unifiedCanChangeSlot(prob, blocker) ||
                isProtectedActivePartialCapture(blocker, properties, knowledge))
            {
                continue;
            }
            const int bCurOpt = seedVec[static_cast<std::size_t>(occ)];
            if (bCurOpt >= 0 && bCurOpt < static_cast<int>(blocker.candidates.size()) &&
                blocker.candidates[static_cast<std::size_t>(bCurOpt)].capture.has_value())
            {
                continue;
            }
            const int bKi = blocker.knowledgeUnitIndex;
            const bool hasEnemies = !evaluator.enemyPositionsFor(bKi).empty();
            int bestMove = NO_CANDIDATE;
            std::tuple<int, int, int> bestKey{std::numeric_limits<int>::min(), 0, std::numeric_limits<int>::min()};
            for (int opt = 0; opt < static_cast<int>(blocker.candidates.size()); ++opt)
            {
                const auto & c = blocker.candidates[static_cast<std::size_t>(opt)];
                if (!c.plannable || c.destination == capTile || tileInVec(blockedCapTiles, c.destination))
                {
                    continue;
                }
                if (tileInVec(friendlyFactories, c.destination))
                {
                    continue;
                }
                if (openRefinementDestinationTaken(prob, seedVec, occ, c.destination))
                {
                    continue;
                }
                const int isSafe = (!c.source.replyFacts || !c.source.replyFacts->tile ||
                                    c.source.replyFacts->tile->shooters.empty()) ? 1 : 0;
                const int isAct = (c.capture.has_value() || c.targetUnitId != NO_UNIT) ? 1 : 0;
                const int d = hasEnemies ? evaluator.enemyPathDistance(bKi, c.destination)
                                         : evaluator.combatObjectivePathDistance(bKi, c.destination);
                const std::tuple<int, int, int> key{isSafe, isAct, -d};
                if (key > bestKey)
                {
                    bestKey = key;
                    bestMove = opt;
                }
            }
            if (bestMove != NO_CANDIDATE)
            {
                seedVec[static_cast<std::size_t>(occ)] = bestMove;
            }
        }
    }

    void clearFriendlyFactoriesInSeed(const MasterAssignmentProblem & prob,
                                      const UnifiedTeamEvaluator & evaluator,
                                      const std::vector<TilePoint> & friendlyFactories,
                                      bool preferUnownedFactory,
                                      std::vector<int> & seedVec)
    {
        for (const auto & member : prob.actors())
        {
            const int slot = member.canonicalSlot;
            if (!unifiedCanChangeSlot(prob, member))
            {
                continue;
            }
            const TilePoint curDest = member.candidates[static_cast<std::size_t>(seedVec[static_cast<std::size_t>(slot)])].destination;
            if (!tileInVec(friendlyFactories, curDest))
            {
                continue;
            }
            const int ki = member.knowledgeUnitIndex;
            const bool hasEnemies = !evaluator.enemyPositionsFor(ki).empty();
            int bestOpt = NO_CANDIDATE;
            std::pair<int, int> bestDist{std::numeric_limits<int>::max(), std::numeric_limits<int>::max()};
            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
            {
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (!c.plannable || c.targetUnitId != NO_UNIT)
                {
                    continue;
                }
                if (tileInVec(friendlyFactories, c.destination))
                {
                    continue;
                }
                if (openRefinementDestinationTaken(prob, seedVec, slot, c.destination))
                {
                    continue;
                }
                if (c.source.replyFacts && c.source.replyFacts->tile &&
                    !c.source.replyFacts->tile->shooters.empty())
                {
                    continue;
                }
                const int d = (member.stockRow != NO_STOCK_ROW && evaluator.testUnownedPropertyCount() > 0)
                    ? evaluator.unownedPropertyPathDistance(ki, c.destination)
                    : (hasEnemies ? evaluator.enemyPathDistance(ki, c.destination)
                                  : evaluator.combatObjectivePathDistance(ki, c.destination));
                int primary = d;
                if (preferUnownedFactory)
                {
                    const int ufD = (member.stockRow != NO_STOCK_ROW)
                        ? evaluator.unownedFactoryPathDistance(ki, c.destination)
                        : UNIFIED_UNREACHABLE_COST;
                    primary = ufD < UNIFIED_UNREACHABLE_COST ? ufD : d;
                }
                const std::pair<int, int> distKey{primary, d};
                if (bestOpt == NO_CANDIDATE || distKey < bestDist)
                {
                    bestOpt = opt;
                    bestDist = distKey;
                }
            }
            if (bestOpt != NO_CANDIDATE)
            {
                seedVec[static_cast<std::size_t>(slot)] = bestOpt;
            }
        }
    }

    std::vector<int> buildCleanStockSeed(
        const MasterAssignmentProblem & problem,
        std::span<const int> baseline,
        std::span<const int> stockProposed)
    {
        std::vector<int> seed(baseline.begin(), baseline.end());
        for (const auto & member : problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (!unifiedCanChangeSlot(problem, member))
            {
                continue;
            }
            if (member.stockRow != NO_STOCK_ROW && !stockProposed.empty())
            {
                seed[static_cast<std::size_t>(slot)] = stockProposed[static_cast<std::size_t>(slot)];
                continue;
            }
            const int holdOpt = findInPlaceHoldOrCaptureCandidate(member);
            if (holdOpt != NO_CANDIDATE)
            {
                seed[static_cast<std::size_t>(slot)] = holdOpt;
            }
        }
        for (const auto & member : problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (!unifiedCanChangeSlot(problem, member) || member.stockRow == NO_STOCK_ROW)
            {
                continue;
            }
            const int chosen = seed[static_cast<std::size_t>(slot)];
            const TilePoint dest = member.candidates[static_cast<std::size_t>(chosen)].destination;
            if (!openRefinementDestinationTaken(problem, seed, slot, dest))
            {
                continue;
            }
            const int orig = baseline[static_cast<std::size_t>(slot)];
            if (!openRefinementDestinationTaken(problem, seed, slot,
                                                member.candidates[static_cast<std::size_t>(orig)].destination))
            {
                seed[static_cast<std::size_t>(slot)] = orig;
                continue;
            }
            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
            {
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (c.plannable && c.capture.has_value() &&
                    !openRefinementDestinationTaken(problem, seed, slot, c.destination))
                {
                    seed[static_cast<std::size_t>(slot)] = opt;
                    break;
                }
            }
        }
        return seed;
    }

    std::vector<int> buildAllWaitSeed(
        const MasterAssignmentProblem & problem,
        std::span<const int> baseline)
    {
        std::vector<int> seed(baseline.begin(), baseline.end());
        for (const auto & member : problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (!unifiedCanChangeSlot(problem, member))
            {
                continue;
            }
            const int holdOpt = findInPlaceHoldOrCaptureCandidate(member);
            if (holdOpt != NO_CANDIDATE &&
                !openRefinementDestinationTaken(problem, seed, slot,
                                                member.candidates[static_cast<std::size_t>(holdOpt)].destination))
            {
                seed[static_cast<std::size_t>(slot)] = holdOpt;
            }
        }
        return seed;
    }

    std::vector<int> buildSafeStockAndClearFactoriesSeed(
        const MasterAssignmentProblem & problem,
        const BattlefieldKnowledge & knowledge,
        std::span<const PropertyFacts> properties,
        std::span<const int> baseline,
        std::span<const int> stockProposed,
        const UnifiedTeamEvaluator & evaluator)
    {
        std::vector<int> seed = buildAllWaitSeed(problem, baseline);
        std::vector<TilePoint> friendlyFactories;
        for (const auto & p : properties)
        {
            if (p.canProduce && p.ownerId == knowledge.observerId())
            {
                friendlyFactories.push_back(TilePoint{p.x, p.y});
            }
        }
        const auto isSafeCandidate = [](const MasterCandidate & c) {
            return !c.source.replyFacts || !c.source.replyFacts->tile ||
                   c.source.replyFacts->tile->shooters.empty();
        };
        assignProtectedPartialCaptures(problem, knowledge, properties, seed);
        vacateBlockedCapturableTiles(problem, knowledge, properties, friendlyFactories, evaluator, seed);
        for (const auto & member : problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (!unifiedCanChangeSlot(problem, member) || member.stockRow == NO_STOCK_ROW)
            {
                continue;
            }
            const auto & curCand = member.candidates[static_cast<std::size_t>(seed[static_cast<std::size_t>(slot)])];
            if (curCand.capture.has_value())
            {
                continue;
            }
            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
            {
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (c.plannable && c.capture.has_value() && c.capture->turnsUntilOwned <= 0 &&
                    !openRefinementDestinationTaken(problem, seed, slot, c.destination))
                {
                    seed[static_cast<std::size_t>(slot)] = opt;
                    break;
                }
            }
        }
        if (!stockProposed.empty())
        {
            for (const auto & member : problem.actors())
            {
                const int slot = member.canonicalSlot;
                if (!unifiedCanChangeSlot(problem, member) || member.stockRow == NO_STOCK_ROW)
                {
                    continue;
                }
                const auto & curCand = member.candidates[static_cast<std::size_t>(seed[static_cast<std::size_t>(slot)])];
                if (curCand.capture.has_value())
                {
                    continue;
                }
                const int sp = stockProposed[static_cast<std::size_t>(slot)];
                const auto & c = member.candidates[static_cast<std::size_t>(sp)];
                if (c.plannable && isSafeCandidate(c) &&
                    !openRefinementDestinationTaken(problem, seed, slot, c.destination))
                {
                    seed[static_cast<std::size_t>(slot)] = sp;
                }
            }
        }
        clearFriendlyFactoriesInSeed(problem, evaluator, friendlyFactories, false, seed);
        return seed;
    }

    static void assignSeedCapturePass(
        const MasterAssignmentProblem & problem,
        const BattlefieldKnowledge & knowledge,
        std::span<const PropertyFacts> properties,
        bool readyOnly,
        bool safeOnly,
        std::vector<int> & seed)
    {
        for (const auto & member : problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (!unifiedCanChangeSlot(problem, member) || member.stockRow == NO_STOCK_ROW)
            {
                continue;
            }
            const auto & curCand = member.candidates[static_cast<std::size_t>(seed[static_cast<std::size_t>(slot)])];
            if (curCand.capture.has_value())
            {
                continue;
            }
            int bestCapOpt = NO_CANDIDATE;
            auto bestCapRank = captureSeedRank(member.candidates.front(), properties, knowledge);
            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
            {
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (!c.plannable || !c.capture.has_value())
                {
                    continue;
                }
                if (readyOnly && c.capture->turnsUntilOwned > 0)
                {
                    continue;
                }
                if (safeOnly && !isSafeSeedCandidate(c))
                {
                    continue;
                }
                if (!openRefinementDestinationTaken(problem, seed, slot, c.destination))
                {
                    const auto rk = captureSeedRank(c, properties, knowledge);
                    if (bestCapOpt == NO_CANDIDATE || rk > bestCapRank)
                    {
                        bestCapOpt = opt;
                        bestCapRank = rk;
                    }
                }
            }
            if (bestCapOpt != NO_CANDIDATE)
            {
                seed[static_cast<std::size_t>(slot)] = bestCapOpt;
            }
        }
    }

    std::vector<int> buildDirectUnifiedSeed(
        const MasterAssignmentProblem & problem,
        const BattlefieldKnowledge & knowledge,
        std::span<const PropertyFacts> properties,
        std::span<const int> baseline,
        const UnifiedTeamEvaluator & evaluator)
    {
        std::vector<int> seed = buildAllWaitSeed(problem, baseline);
        std::vector<TilePoint> friendlyFactories;
        for (const auto & p : properties)
        {
            if (p.canProduce && p.ownerId == knowledge.observerId())
            {
                friendlyFactories.push_back(TilePoint{p.x, p.y});
            }
        }
        assignProtectedPartialCaptures(problem, knowledge, properties, seed);
        vacateBlockedCapturableTiles(problem, knowledge, properties, friendlyFactories, evaluator, seed);
        assignSeedCapturePass(problem, knowledge, properties, true, false, seed);
        assignSeedCapturePass(problem, knowledge, properties, false, true, seed);
        clearFriendlyFactoriesInSeed(problem, evaluator, friendlyFactories, true, seed);
        return seed;
    }

    UnifiedSearchContext::UnifiedSearchContext(
        const MasterAssignmentProblem & prob,
        const BattlefieldKnowledge & know,
        const PropertyStockField & fld,
        std::span<const PropertyFacts> props,
        CombatTerrain & loc,
        const ReplyBoard & board,
        std::span<const int> startTeam,
        std::span<const int> stockProp,
        std::int64_t tariff,
        std::int64_t & workRef,
        UnifiedTeamEvaluator & evalRef,
        UnifiedAllowedFn allowFn,
        UnifiedTeamSearchResult & outRef,
        bool disableDirtyParam)
        : problem(prob),
          knowledge(know),
          field(fld),
          properties(props),
          local(loc),
          actingBoard(board),
          startingTeam(startTeam),
          stockProposed(stockProp),
          replayTariff(tariff),
          work(workRef),
          evaluator(evalRef),
          allowedByPriorFn(std::move(allowFn)),
          out(outRef),
          teamIndex(prob, know, loc, startTeam),
          slotByKi(loc.units.size(), -1),
          staticProtectedPartialCapSlots(prob.actors().size(), 0),
          searchThreads(resolvedUnifiedThreadCount()),
          workBeforeSeeds(workRef),
          gridWidth(std::max(0, loc.width)),
          gridHeight(std::max(0, loc.height)),
          gridCells(static_cast<std::size_t>(gridWidth) * static_cast<std::size_t>(gridHeight)),
          friendlyFactoryMask(gridCells, 0),
          enemyFactoryMask(gridCells, 0),
          propIndexByCell(gridCells, -1),
          capturableDestStamp(gridCells, 0),
          prioBySlot(prob.actors().size()),
          partialCapStayOptBySlot(prob.actors().size(), NO_CANDIDATE),
          partialCapOriginBySlot(prob.actors().size(), INVALID_TILE),
          dirtyDescentSlots(prob.actors().size(), 1),
          disableDirtyDescent(disableDirtyParam || qEnvironmentVariableIsSet("COW_DISABLE_DIRTY_DESCENT"))
    {
        trackLosingTeams = !disableDirtyDescent;
        losingTeamsEpoch = evaluator.primaryStateEpoch();
        initializeSearchGeometry();
    }

    void UnifiedSearchContext::initializeSearchGeometry()
    {
        for (const auto & a : problem.actors())
        {
            if (a.knowledgeUnitIndex >= 0 &&
                static_cast<std::size_t>(a.knowledgeUnitIndex) < slotByKi.size())
            {
                slotByKi[static_cast<std::size_t>(a.knowledgeUnitIndex)] = a.canonicalSlot;
            }
            if (a.engineUnitId != NO_UNIT)
            {
                slotByEngineId.emplace(a.engineUnitId, a.canonicalSlot);
            }
            if (std::ranges::any_of(a.candidates, [&](const MasterCandidate & c) {
                    return c.plannable && hasAnyConditionalUnload(a, c);
                }))
            {
                conditionalUnloadActors.push_back(a.canonicalSlot);
            }
            if (std::ranges::any_of(a.candidates, [](const MasterCandidate & c) {
                    return c.plannable && isRepairOrSupportBundle(c.source.bundle);
                }))
            {
                supportServiceActors.push_back(a.canonicalSlot);
            }
            if (std::ranges::any_of(a.candidates, [&](const MasterCandidate & c) {
                    return c.plannable && isForwardRendezvousLoad(c);
                }))
            {
                forwardLoadActors.push_back(a.canonicalSlot);
            }
        }

        const auto appendUniqueObj = [&](TilePoint pt) {
            if (pt != INVALID_TILE && !tileInVec(allObjectiveTiles, pt))
            {
                allObjectiveTiles.push_back(pt);
            }
        };

        for (std::size_t pi = 0; pi < properties.size(); ++pi)
        {
            const auto & p = properties[pi];
            const TilePoint pt{p.x, p.y};
            if (onSearchGrid(pt))
            {
                propIndexByCell[gridCell(pt)] = static_cast<int>(pi);
            }
            const Relation rel = knowledge.relation(p.ownerId);
            const bool isOwn = p.ownerId == knowledge.observerId();
            const bool isFriendly = isOwn || rel == Relation::Allied;
            const bool isEnemy = p.ownerId != NO_OWNER &&
                (knowledge.observerId() == NO_OWNER ? true : rel == Relation::Enemy);
            if (p.canProduce && isOwn)
            {
                friendlyFactories.push_back(pt);
                if (onSearchGrid(pt))
                {
                    friendlyFactoryMask[gridCell(pt)] = 1;
                }
            }
            if (p.canProduce && isEnemy)
            {
                enemyFactories.push_back(pt);
                if (onSearchGrid(pt))
                {
                    enemyFactoryMask[gridCell(pt)] = 1;
                }
            }
            if (p.capturable && !isFriendly)
            {
                unownedProps.push_back(pt);
                appendUniqueObj(pt);
                if (p.canProduce)
                {
                    unownedFactories.push_back(pt);
                }
                if (p.objective != ObjectiveKind::None || p.canProduce || p.rawIncomePerTurn == 0)
                {
                    unownedStrategicProps.push_back(pt);
                }
            }
            if (isFriendly && (p.repairTypeMask != 0 || p.canProduce ||
                               p.objective == ObjectiveKind::Headquarters))
            {
                const bool repairable = local.canRepairOnTerrain
                    ? std::ranges::any_of(problem.actors(), [&](const MasterActor & m) {
                          return local.canRepairOnTerrain(m.knowledgeUnitIndex, pt);
                      })
                    : true;
                if (repairable)
                {
                    friendlyRepairSites.push_back(pt);
                }
            }
            if (p.objective == ObjectiveKind::Headquarters && isEnemy)
            {
                enemyHqs.push_back(pt);
            }
            if (p.objective == ObjectiveKind::Headquarters && isFriendly)
            {
                ownHqs.push_back(pt);
            }
        }
        for (const auto & ep : local.units)
        {
            if (ep.present && ep.enemy && ep.tile != INVALID_TILE)
            {
                enemyPositions.push_back(ep.tile);
                appendUniqueObj(ep.tile);
            }
        }
        for (const TilePoint ef : enemyFactories)
        {
            appendUniqueObj(ef);
        }

        for (const auto & act : problem.actors())
        {
            if (act.canonicalSlot >= 0 &&
                static_cast<std::size_t>(act.canonicalSlot) < staticProtectedPartialCapSlots.size() &&
                isProtectedActivePartialCapture(act, properties, knowledge))
            {
                staticProtectedPartialCapSlots[static_cast<std::size_t>(act.canonicalSlot)] = 1;
            }
        }

        if (!ownHqs.empty())
        {
            const int hqThreatHorizon = std::max(1, field.horizonTurns());
            const int hqCapReq = std::max(1, field.capturePointsToCapture() > 0
                                                 ? field.capturePointsToCapture()
                                                 : (UNIT_HP_STEPS * 2));
            std::vector<int> minEnemyFinish(ownHqs.size(), hqThreatHorizon + 1);
            std::vector<int> minEnemyArrive(ownHqs.size(), hqThreatHorizon + 1);
            ActivationField hqThreatAf;
            for (int eKi = 0; eKi < static_cast<int>(local.units.size()); ++eKi)
            {
                const auto & ep = local.units[static_cast<std::size_t>(eKi)];
                if (!ep.present || !ep.enemy || ep.tile == INVALID_TILE)
                {
                    continue;
                }
                int cargoCapRate = 0;
                if (!ep.capper && ep.loadedUnitCount > 0)
                {
                    for (const std::int32_t cKi : ep.loadedCargoKis)
                    {
                        if (cKi >= 0 && static_cast<std::size_t>(cKi) < local.units.size() &&
                            local.units[static_cast<std::size_t>(cKi)].capper)
                        {
                            const int cRate = static_cast<std::size_t>(cKi) < knowledge.units().size()
                                ? std::max(1, static_cast<int>(knowledge.units()[static_cast<std::size_t>(cKi)].hpRounded))
                                : UNIT_HP_STEPS;
                            cargoCapRate = std::max(cargoCapRate, cRate);
                        }
                    }
                }
                if (!ep.capper && cargoCapRate <= 0)
                {
                    continue;
                }
                const int eMove = std::max(1, ep.movement);
                const int eGrid = (ep.travelGrid >= 0 && ep.travelGrid < static_cast<int>(local.grids.size()))
                    ? ep.travelGrid : ep.grid;
                if (eGrid < 0 || static_cast<std::size_t>(eGrid) >= local.grids.size())
                {
                    continue;
                }
                if (ep.capper)
                {
                    hqThreatAf.build(local.grids[static_cast<std::size_t>(eGrid)], ep.tile, eMove,
                                     hqThreatHorizon, ownHqs);
                    const int eRate = static_cast<std::size_t>(eKi) < knowledge.units().size()
                        ? std::max(1, static_cast<int>(knowledge.units()[static_cast<std::size_t>(eKi)].hpRounded))
                        : UNIT_HP_STEPS;
                    for (std::size_t hi = 0; hi < ownHqs.size(); ++hi)
                    {
                        const TilePoint hq = ownHqs[hi];
                        const std::int32_t act = hqThreatAf.activations(hq.x, hq.y);
                        if (act == UNREACHABLE || act > hqThreatHorizon)
                        {
                            continue;
                        }
                        const int curCp = (ep.tile == hq && static_cast<std::size_t>(eKi) < knowledge.units().size())
                            ? std::max(0, static_cast<int>(knowledge.units()[static_cast<std::size_t>(eKi)].capturePoints))
                            : 0;
                        const int remCp = std::max(1, hqCapReq - curCp);
                        const int capTurns = remCp / eRate + ((remCp % eRate) > 0 ? 1 : 0);
                        const int eFinish = act + capTurns;
                        if (eFinish <= hqThreatHorizon && eFinish < minEnemyFinish[hi])
                        {
                            minEnemyFinish[hi] = eFinish;
                        }
                        if (act < minEnemyArrive[hi])
                        {
                            minEnemyArrive[hi] = act;
                        }
                    }
                }
                else
                {
                    std::vector<TilePoint> dropTiles;
                    dropTiles.reserve(ownHqs.size() * ENTRY_DIRECTION_COUNT);
                    for (const TilePoint hq : ownHqs)
                    {
                        for (const EntryDirection dir : ENTRY_DIRECTIONS)
                        {
                            const StepVector step = entryStep(dir);
                            const TilePoint adj{hq.x + step.dx, hq.y + step.dy};
                            if (adj.x >= 0 && adj.y >= 0 && adj.x < local.width && adj.y < local.height &&
                                !tileInVec(dropTiles, adj))
                            {
                                dropTiles.push_back(adj);
                            }
                        }
                    }
                    hqThreatAf.build(local.grids[static_cast<std::size_t>(eGrid)], ep.tile, eMove,
                                     hqThreatHorizon, dropTiles);
                    const int capTurns = hqCapReq / cargoCapRate + ((hqCapReq % cargoCapRate) > 0 ? 1 : 0);
                    for (std::size_t hi = 0; hi < ownHqs.size(); ++hi)
                    {
                        const TilePoint hq = ownHqs[hi];
                        for (const EntryDirection dir : ENTRY_DIRECTIONS)
                        {
                            const StepVector step = entryStep(dir);
                            const TilePoint adj{hq.x + step.dx, hq.y + step.dy};
                            const std::int32_t trAct = hqThreatAf.activations(adj.x, adj.y);
                            if (trAct == UNREACHABLE)
                            {
                                continue;
                            }
                            const int dropArrive = trAct + 1;
                            const int eFinish = dropArrive + capTurns;
                            if (eFinish <= hqThreatHorizon && eFinish < minEnemyFinish[hi])
                            {
                                minEnemyFinish[hi] = eFinish;
                            }
                            if (dropArrive < minEnemyArrive[hi])
                            {
                                minEnemyArrive[hi] = dropArrive;
                            }
                        }
                    }
                }
            }
            for (std::size_t hi = 0; hi < ownHqs.size(); ++hi)
            {
                if (minEnemyFinish[hi] > hqThreatHorizon)
                {
                    continue;
                }
                const TilePoint hq = ownHqs[hi];
                int minDefenderArrive = hqThreatHorizon + 1;
                for (const auto & member : problem.actors())
                {
                    if (member.knowledgeUnitIndex < 0)
                    {
                        continue;
                    }
                    for (const auto & c : member.candidates)
                    {
                        if (c.plannable && c.destination == hq &&
                            !isStaticPartialCapAbandon(member, c))
                        {
                            minDefenderArrive = 1;
                            break;
                        }
                    }
                    if (minDefenderArrive <= 1)
                    {
                        break;
                    }
                }
                if (minDefenderArrive >= minEnemyArrive[hi])
                {
                    threatenedOwnHqs.push_back(hq);
                }
            }
        }

        if (!local.breakableTerrains.empty() && gridCells > 0)
        {
            for (const auto & bt : local.breakableTerrains)
            {
                if (!bt.hazardActiveE0)
                {
                    continue;
                }
                for (const TilePoint hz : bt.hazardTiles)
                {
                    hasActiveHazard = true;
                    if (onSearchGrid(hz))
                    {
                        if (activeHazardMask.empty())
                        {
                            activeHazardMask.assign(gridCells, 0);
                        }
                        activeHazardMask[gridCell(hz)] = 1;
                    }
                    else
                    {
                        offGridHazards.push_back(hz);
                    }
                }
            }
        }
        buildFactorNeighbors();
    }

    int UnifiedSearchContext::findActorSlotByEngineId(std::int32_t engineId) const
    {
        const auto it = slotByEngineId.find(engineId);
        return it != slotByEngineId.end() ? it->second : -1;
    }

    bool UnifiedSearchContext::isEnemyHqTile(TilePoint t) const
    {
        return tileInVec(enemyHqs, t);
    }

    bool UnifiedSearchContext::isThreatenedOwnHqTile(TilePoint t) const
    {
        return tileInVec(threatenedOwnHqs, t);
    }

    int UnifiedSearchContext::turnSteppedState(int unitKi, TilePoint from, TilePoint goal, bool allowAdjacent) const
    {
        const int mv = (unitKi >= 0 && static_cast<std::size_t>(unitKi) < local.units.size())
            ? std::max(1, local.units[static_cast<std::size_t>(unitKi)].movement)
            : 1;
        return evaluator.unitTurnSteppedState(unitKi, from, goal, mv, allowAdjacent);
    }

    int UnifiedSearchContext::turnSteppedRingState(int unitKi, TilePoint from, TilePoint target, int minR, int maxR) const
    {
        const int mv = (unitKi >= 0 && static_cast<std::size_t>(unitKi) < local.units.size())
            ? std::max(1, local.units[static_cast<std::size_t>(unitKi)].movement)
            : 1;
        return evaluator.unitAttackRingTurnSteppedState(unitKi, from, target, mv, minR, maxR);
    }

    int UnifiedSearchContext::stateToTurns(int state, int mp) noexcept
    {
        return state >= UNIFIED_UNREACHABLE_COST
            ? UNIFIED_UNREACHABLE_COST
            : (state == 0 ? 0 : (state - 1) / std::max(1, mp) + 1);
    }

    bool UnifiedSearchContext::isFriendlyFactoryTile(TilePoint t) const
    {
        return onSearchGrid(t) ? friendlyFactoryMask[gridCell(t)] != 0 : tileInVec(friendlyFactories, t);
    }

    bool UnifiedSearchContext::isEnemyFactoryTile(TilePoint t) const
    {
        return onSearchGrid(t) ? enemyFactoryMask[gridCell(t)] != 0 : tileInVec(enemyFactories, t);
    }

    bool UnifiedSearchContext::isActiveHazardTile(TilePoint t) const
    {
        if (!hasActiveHazard)
        {
            return false;
        }
        return onSearchGrid(t)
            ? (!activeHazardMask.empty() && activeHazardMask[gridCell(t)] != 0)
            : tileInVec(offGridHazards, t);
    }

    const PropertyFacts * UnifiedSearchContext::propertyAt(TilePoint t) const
    {
        if (!onSearchGrid(t))
        {
            for (const auto & prop : properties)
            {
                if (TilePoint{prop.x, prop.y} == t)
                {
                    return &prop;
                }
            }
            return nullptr;
        }
        const int idx = propIndexByCell[gridCell(t)];
        return idx >= 0 ? &properties[static_cast<std::size_t>(idx)] : nullptr;
    }

    // Narrow hard ban to strictly dominated in-place ACTION_WAIT so non-wait rescues and tactical captures remain legal.
    bool UnifiedSearchContext::isStaticPartialCapAbandon(const MasterActor & act, const MasterCandidate & c) const
    {
        if (act.canonicalSlot < 0 ||
            static_cast<std::size_t>(act.canonicalSlot) >= staticProtectedPartialCapSlots.size() ||
            staticProtectedPartialCapSlots[static_cast<std::size_t>(act.canonicalSlot)] == 0)
        {
            return false;
        }
        return isInPlaceWaitCandidate(c);
    }

    bool UnifiedSearchContext::isNoopSameTurnUnload(int trKi, int passKi, TilePoint unloadTile)
    {
        (void)trKi;
        if (passKi < 0 || static_cast<std::size_t>(passKi) >= local.units.size() ||
            unloadTile == INVALID_TILE)
        {
            return false;
        }
        const auto & pp = local.units[static_cast<std::size_t>(passKi)];
        if (!pp.present || pp.tile == INVALID_TILE)
        {
            return false;
        }
        if (unloadTile == pp.tile)
        {
            return true;
        }
        const std::uint64_t memoKey =
            (static_cast<std::uint64_t>(static_cast<std::uint32_t>(passKi)) << (NOOP_MEMO_TILE_BITS * 2U)) |
            ((static_cast<std::uint64_t>(static_cast<std::uint32_t>(unloadTile.x)) & NOOP_MEMO_COORD_MASK)
             << NOOP_MEMO_TILE_BITS) |
            (static_cast<std::uint64_t>(static_cast<std::uint32_t>(unloadTile.y)) & NOOP_MEMO_COORD_MASK);
        if (const auto it = noopSameTurnMemo.find(memoKey); it != noopSameTurnMemo.end())
        {
            return it->second;
        }
        const auto memoize = [&](bool res) {
            noopSameTurnMemo.emplace(memoKey, res);
            return res;
        };
        bool passIsLiveActor = false;
        if (static_cast<std::size_t>(passKi) < slotByKi.size())
        {
            const int pSlot = slotByKi[static_cast<std::size_t>(passKi)];
            if (pSlot >= 0)
            {
                passIsLiveActor = true;
                const auto & pMember = problem.actors()[static_cast<std::size_t>(pSlot)];
                if (std::ranges::any_of(pMember.candidates, [&](const MasterCandidate & c) {
                        return c.plannable && c.destination == unloadTile &&
                               !isTransportLoadBundle(c.source.bundle);
                    }))
                {
                    return memoize(true);
                }
            }
        }
        const int passMove = std::max(1, pp.movement);
        const int footDist = turnSteppedState(passKi, pp.tile, unloadTile, false);
        // If passKi is a live actor whose candidates excluded unloadTile, live enemy blockers prevent walking there this turn.
        if (footDist <= passMove)
        {
            return memoize(!passIsLiveActor);
        }
        if (pp.hasNativeWeapon)
        {
            for (int eKi = 0; eKi < static_cast<int>(local.units.size()); ++eKi)
            {
                const auto & ep = local.units[static_cast<std::size_t>(eKi)];
                if (!ep.present || !ep.enemy || !ep.hasNativeWeapon || ep.tile == INVALID_TILE)
                {
                    continue;
                }
                const auto [eMinR, eMaxR] = evaluator.unitRangePublic(eKi);
                if (eMinR > 1)
                {
                    const int md = manhattanDistance(ep.tile, unloadTile);
                    if (md >= eMinR && md <= eMaxR)
                    {
                        return memoize(false);
                    }
                }
                else if (turnSteppedRingState(eKi, ep.tile, unloadTile, eMinR, eMaxR) <= std::max(1, ep.movement))
                {
                    return memoize(false);
                }
            }
        }
        if (footDist < UNIFIED_UNREACHABLE_COST && !allObjectiveTiles.empty())
        {
            const int passGrid = (pp.travelGrid >= 0 && pp.travelGrid < static_cast<int>(local.grids.size()))
                ? pp.travelGrid : pp.grid;
            if (passGrid >= 0 && static_cast<std::size_t>(passGrid) < local.grids.size())
            {
                const auto & g = local.grids[static_cast<std::size_t>(passGrid)];
                auto origIt = originActivationByKi.find(passKi);
                if (origIt == originActivationByKi.end())
                {
                    auto & af = originActivationByKi[passKi];
                    af.build(g, pp.tile, passMove, UNBOUNDED_ACTIVATIONS, allObjectiveTiles);
                    origIt = originActivationByKi.find(passKi);
                }
                dropActivationScratch.build(g, unloadTile, passMove, UNBOUNDED_ACTIVATIONS, allObjectiveTiles);
                bool strictlyFasterAny = false;
                for (const TilePoint goal : allObjectiveTiles)
                {
                    const std::int32_t dropAct = dropActivationScratch.activations(goal.x, goal.y);
                    if (dropAct == UNREACHABLE)
                    {
                        continue;
                    }
                    const std::int32_t walkAct = origIt->second.activations(goal.x, goal.y);
                    if (walkAct == UNREACHABLE || dropAct + 1 < walkAct)
                    {
                        strictlyFasterAny = true;
                        break;
                    }
                }
                if (!strictlyFasterAny)
                {
                    return memoize(true);
                }
            }
        }
        return memoize(false);
    }

    bool UnifiedSearchContext::isDisallowedNoopCondUnload(const MasterActor & trAct, const MasterCandidate & c)
    {
        bool noop = false;
        forEachConditionalUnloadPassKi(trAct, c, [&](int reqPassKi, TilePoint uTile) {
            if (!noop && isNoopSameTurnUnload(trAct.knowledgeUnitIndex, reqPassKi, uTile))
            {
                noop = true;
            }
        });
        return noop;
    }

    bool UnifiedSearchContext::isSupportServiceCandidateLegal(const std::vector<int> & team, int svcSlot) const
    {
        const auto & svcAct = problem.actors()[static_cast<std::size_t>(svcSlot)];
        const int ch = team[static_cast<std::size_t>(svcSlot)];
        if (ch < 0 || ch >= static_cast<int>(svcAct.candidates.size()))
        {
            return true;
        }
        const auto & svcCand = svcAct.candidates[static_cast<std::size_t>(ch)];
        const auto * comp = singleComponentOf(svcCand.source.bundle);
        if (comp == nullptr || comp->kind != ComponentKind::Service)
        {
            return true;
        }
        const bool svcFixedAtStart = !unifiedCanChangeSlot(problem, svcAct) &&
            static_cast<std::size_t>(svcSlot) < startingTeam.size() &&
            ch == startingTeam[static_cast<std::size_t>(svcSlot)];
        if (comp->service.serviceKind == ServiceActionKind::SupportSingle ||
            comp->service.serviceKind == ServiceActionKind::Repair)
        {
            const TilePoint tgtTile = comp->service.supportTargetTile != INVALID_TILE
                ? comp->service.supportTargetTile : svcCand.target;
            int pSlot = -1;
            if (comp->service.partnerKnowledgeIndex >= 0 &&
                static_cast<std::size_t>(comp->service.partnerKnowledgeIndex) < slotByKi.size())
            {
                pSlot = slotByKi[static_cast<std::size_t>(comp->service.partnerKnowledgeIndex)];
            }
            if (pSlot < 0 && svcCand.targetUnitId != NO_UNIT)
            {
                pSlot = findActorSlotByEngineId(svcCand.targetUnitId);
            }
            if (pSlot < 0 && comp->service.partnerUnitId != NO_UNIT)
            {
                pSlot = findActorSlotByEngineId(comp->service.partnerUnitId);
                if (pSlot < 0 && comp->service.partnerUnitId >= 0 &&
                    static_cast<std::size_t>(comp->service.partnerUnitId) < slotByKi.size())
                {
                    pSlot = slotByKi[static_cast<std::size_t>(comp->service.partnerUnitId)];
                }
            }
            if (pSlot < 0 && tgtTile != INVALID_TILE)
            {
                for (const auto & candAct : problem.actors())
                {
                    if (candAct.canonicalSlot == svcSlot)
                    {
                        continue;
                    }
                    const int cKi = candAct.knowledgeUnitIndex;
                    if (cKi >= 0 && static_cast<std::size_t>(cKi) < local.units.size() &&
                        local.units[static_cast<std::size_t>(cKi)].present &&
                        !local.units[static_cast<std::size_t>(cKi)].enemy &&
                        local.units[static_cast<std::size_t>(cKi)].tile == tgtTile)
                    {
                        pSlot = candAct.canonicalSlot;
                        break;
                    }
                }
            }
            if (pSlot >= 0)
            {
                const auto & pAct = problem.actors()[static_cast<std::size_t>(pSlot)];
                const int pCh = team[static_cast<std::size_t>(pSlot)];
                if (svcFixedAtStart && static_cast<std::size_t>(pSlot) < startingTeam.size() &&
                    pCh == startingTeam[static_cast<std::size_t>(pSlot)])
                {
                    return true;
                }
                if (pCh < 0 || pCh >= static_cast<int>(pAct.candidates.size()))
                {
                    return false;
                }
                const auto & pCand = pAct.candidates[static_cast<std::size_t>(pCh)];
                if (isTransportLoadBundle(pCand.source.bundle))
                {
                    return false;
                }
                if (tgtTile != INVALID_TILE && pCand.destination != tgtTile)
                {
                    return false;
                }
                if (tgtTile == INVALID_TILE &&
                    manhattanDistance(pCand.destination, svcCand.destination) != 1)
                {
                    return false;
                }
            }
        }
        else if (comp->service.serviceKind == ServiceActionKind::SupportAll)
        {
            bool anyAdjPartner = false;
            for (std::size_t ki = 0; ki < local.units.size(); ++ki)
            {
                if (static_cast<int>(ki) == svcAct.knowledgeUnitIndex)
                    continue;
                const auto & u = local.units[ki];
                if (!u.present || u.enemy)
                    continue;
                TilePoint posAfter = u.tile;
                bool loaded = false;
                if (ki < slotByKi.size() && slotByKi[ki] >= 0)
                {
                    const int pSlot = slotByKi[ki];
                    if (pSlot == svcSlot)
                        continue;
                    if (static_cast<std::size_t>(pSlot) < team.size())
                    {
                        const auto & pAct = problem.actors()[static_cast<std::size_t>(pSlot)];
                        const int pCh = team[static_cast<std::size_t>(pSlot)];
                        if (pCh >= 0 && pCh < static_cast<int>(pAct.candidates.size()))
                        {
                            const auto & pCand = pAct.candidates[static_cast<std::size_t>(pCh)];
                            if (isTransportLoadBundle(pCand.source.bundle))
                                loaded = true;
                            else
                                posAfter = pCand.destination;
                        }
                    }
                }
                if (!loaded && posAfter != INVALID_TILE &&
                    manhattanDistance(posAfter, svcCand.destination) == 1)
                {
                    anyAdjPartner = true;
                    break;
                }
            }
            if (!anyAdjPartner)
                return false;
        }
        return true;
    }

    TilePoint UnifiedSearchContext::actorOriginOf(const MasterActor & a)
    {
        return !a.candidates.empty() ? a.candidates.front().origin : INVALID_TILE;
    }

    TilePoint UnifiedSearchContext::transportOriginByEngineId(std::int32_t engineUnitId) const
    {
        if (const int trSlot = findActorSlotByEngineId(engineUnitId); trSlot >= 0)
        {
            return actorOriginOf(problem.actors()[static_cast<std::size_t>(trSlot)]);
        }
        for (const auto & p : local.units)
        {
            if (p.present && !p.enemy && p.engineUnitId == engineUnitId)
            {
                return p.tile;
            }
        }
        return INVALID_TILE;
    }

    bool UnifiedSearchContext::isForwardRendezvousLoad(const MasterCandidate & c) const
    {
        if (!isTransportLoadBundle(c.source.bundle))
        {
            return false;
        }
        const TilePoint trOrigin = transportOriginByEngineId(c.targetUnitId);
        return trOrigin != INVALID_TILE && c.destination != trOrigin;
    }

    bool UnifiedSearchContext::isForwardRendezvousTransportAt(
        const std::vector<int> & team, TilePoint passOrigin, const MasterCandidate & loadCand) const
    {
        if (loadCand.destination == passOrigin)
        {
            return false;
        }
        const int trSlot = findActorSlotByEngineId(loadCand.targetUnitId);
        if (trSlot < 0 || static_cast<std::size_t>(trSlot) >= team.size())
        {
            return false;
        }
        const auto & trAct = problem.actors()[static_cast<std::size_t>(trSlot)];
        const int trCh = team[static_cast<std::size_t>(trSlot)];
        if (trCh < 0 || trCh >= static_cast<int>(trAct.candidates.size()))
        {
            return false;
        }
        const auto & trCand = trAct.candidates[static_cast<std::size_t>(trCh)];
        if (!trCand.source.bundle.components.empty() || trCand.destination != loadCand.destination)
        {
            return false;
        }
        int trSlots = 1;
        if (const auto * comp = singleComponentOf(loadCand.source.bundle);
            comp != nullptr && comp->kind == ComponentKind::Service &&
            comp->service.serviceKind == ServiceActionKind::Load)
        {
            trSlots = std::max(1, static_cast<int>(comp->service.transportSlotsAvailable));
        }
        int totalLoadsIntoTr = 0;
        for (std::size_t s = 0; s < problem.actors().size() && s < team.size(); ++s)
        {
            const int ch = team[s];
            const auto & a = problem.actors()[s];
            if (ch < 0 || ch >= static_cast<int>(a.candidates.size()))
            {
                continue;
            }
            const auto & c = a.candidates[static_cast<std::size_t>(ch)];
            if (isTransportLoadBundle(c.source.bundle) && c.targetUnitId == loadCand.targetUnitId)
            {
                ++totalLoadsIntoTr;
            }
        }
        return totalLoadsIntoTr <= trSlots;
    }

    bool UnifiedSearchContext::canLoadOntoTransportAt(std::span<const int> team, const MasterCandidate & loadCand) const
    {
        if (!isTransportLoadBundle(loadCand.source.bundle))
        {
            return false;
        }
        const int trSlot = findActorSlotByEngineId(loadCand.targetUnitId);
        if (trSlot >= 0 && static_cast<std::size_t>(trSlot) < team.size())
        {
            const auto & trAct = problem.actors()[static_cast<std::size_t>(trSlot)];
            const int trCh = team[static_cast<std::size_t>(trSlot)];
            if (trCh < 0 || trCh >= static_cast<int>(trAct.candidates.size()))
            {
                return false;
            }
            const auto & trCand = trAct.candidates[static_cast<std::size_t>(trCh)];
            if (isTransportLoadBundle(trCand.source.bundle) || trCand.destination != loadCand.destination)
            {
                return false;
            }
        }
        for (const auto & other : problem.actors())
        {
            const int s = other.canonicalSlot;
            if (s < 0 || static_cast<std::size_t>(s) >= team.size() || s == trSlot)
            {
                continue;
            }
            const int ch = team[static_cast<std::size_t>(s)];
            if (ch < 0 || ch >= static_cast<int>(other.candidates.size()))
            {
                continue;
            }
            const auto & oC = other.candidates[static_cast<std::size_t>(ch)];
            if (!isTransportLoadBundle(oC.source.bundle) && oC.destination == loadCand.destination)
            {
                return false;
            }
        }
        return isForwardRendezvousLoad(loadCand)
            ? isForwardRendezvousTransportAt(std::vector<int>(team.begin(), team.end()), loadCand.origin, loadCand)
            : true;
    }

    bool UnifiedSearchContext::enforceTeamActionConstraints(std::vector<int> & team) const
    {
        for (const auto & act : problem.actors())
        {
            const int s = act.canonicalSlot;
            if (s < 0 || static_cast<std::size_t>(s) >= team.size() ||
                static_cast<std::size_t>(s) >= staticProtectedPartialCapSlots.size() ||
                staticProtectedPartialCapSlots[static_cast<std::size_t>(s)] == 0)
            {
                continue;
            }
            const int ch = team[static_cast<std::size_t>(s)];
            if (ch < 0 || ch >= static_cast<int>(act.candidates.size()))
            {
                continue;
            }
            const auto & chCand = act.candidates[static_cast<std::size_t>(ch)];
            if (!isInPlaceWaitCandidate(chCand) && static_cast<std::size_t>(s) < startingTeam.size() &&
                ch == startingTeam[static_cast<std::size_t>(s)] &&
                !out.bestTeam.empty() &&
                out.bestTeam[static_cast<std::size_t>(s)] == startingTeam[static_cast<std::size_t>(s)])
            {
                continue;
            }
            if (isStaticPartialCapAbandon(act, chCand))
            {
                return false;
            }
        }
        for (const int trSlot : conditionalUnloadActors)
        {
            const auto & trAct = problem.actors()[static_cast<std::size_t>(trSlot)];
            const int ch = team[static_cast<std::size_t>(trSlot)];
            if (ch < 0 || ch >= static_cast<int>(trAct.candidates.size()))
            {
                continue;
            }
            const auto & trCand = trAct.candidates[static_cast<std::size_t>(ch)];
            if (!isMultiOrSingleUnloadBundle(trCand.source.bundle))
            {
                continue;
            }
            if (!const_cast<UnifiedSearchContext *>(this)->areConditionalUnloadPassengersLoaded(trAct, trCand, team))
            {
                return false;
            }
            if (trCand.source.bundle.components.size() > 1)
            {
                const auto & comps = trCand.source.bundle.components;
                for (std::size_t i = 0; i < comps.size(); ++i)
                {
                    const TilePoint ti = comps[i].service.unloadTile;
                    if (ti == INVALID_TILE || ti == trCand.destination)
                    {
                        return false;
                    }
                    for (std::size_t j = 0; j < i; ++j)
                    {
                        if (comps[j].service.unloadTile == ti)
                        {
                            return false;
                        }
                    }
                }
            }
        }
        for (const int svcSlot : supportServiceActors)
        {
            if (!isSupportServiceCandidateLegal(team, svcSlot))
            {
                return false;
            }
        }
        for (const int loadSlot : forwardLoadActors)
        {
            const auto & loadAct = problem.actors()[static_cast<std::size_t>(loadSlot)];
            const int ch = team[static_cast<std::size_t>(loadSlot)];
            if (ch < 0 || ch >= static_cast<int>(loadAct.candidates.size()))
            {
                continue;
            }
            const auto & loadCand = loadAct.candidates[static_cast<std::size_t>(ch)];
            if (isForwardRendezvousLoad(loadCand) &&
                !isForwardRendezvousTransportAt(team, loadCand.origin, loadCand))
            {
                return false;
            }
        }
        return true;
    }

    bool UnifiedSearchContext::allowedByPrior(const std::vector<int> & team) const
    {
        if (!enforceTeamActionConstraints(const_cast<std::vector<int> &>(team)))
        {
            return false;
        }
        return !allowedByPriorFn || allowedByPriorFn(team);
    }

    bool UnifiedSearchContext::canParallelBatch(std::size_t itemCount) const
    {
        // Gate batching identically for 1T, 4T, and 8T so chunk boundaries never depend on thread count.
        return itemCount >= UNIFIED_MIN_PARALLEL_BATCH &&
               evaluator.evalCount() > 0 &&
               evaluator.supportsParallelEval();
    }

    int UnifiedSearchContext::ensureWorkerBuffers(std::size_t itemCount)
    {
        const int active = std::min<int>(searchThreads, static_cast<int>(itemCount));
        const int target = std::clamp(active, 1, UNIFIED_HARD_MAX_THREADS);
        if (static_cast<int>(workerScratches.size()) < target)
        {
            const std::size_t prev = workerScratches.size();
            workerScratches.resize(static_cast<std::size_t>(target));
            for (std::size_t t = prev; t < workerScratches.size(); ++t)
            {
                workerScratches[t] = evaluator.createWorkerScratch();
            }
        }
        if (static_cast<int>(workerTrialBufs.size()) < target)
        {
            workerTrialBufs.resize(static_cast<std::size_t>(target));
        }
        return target;
    }

    void UnifiedSearchContext::evaluateBatchOnPool(
        std::size_t itemCount,
        const UnifiedTeamScore * batchFloor,
        std::int64_t & batchStartWork,
        const std::function<void(std::vector<int> &, std::size_t)> & buildTrialAt)
    {
        const int activeThreads = ensureWorkerBuffers(itemCount);
        bool prewarmedTrials = false;
        if (evaluator.hasProductionFactories() && work >= UNIFIED_PREWARM_OPEN_SITE_MIN_WORK)
        {
            batchPrewarmTrialsBuf.resize(itemCount);
            for (std::size_t i = 0; i < itemCount; ++i)
            {
                buildTrialAt(batchPrewarmTrialsBuf[i], i);
            }
            evaluator.prewarmSeedOpenSiteValues(batchPrewarmTrialsBuf, activeThreads);
            batchStartWork = work;
            prewarmedTrials = true;
        }
        batchResults.resize(itemCount);
        evaluator.setBatchFrozen(true);
        const auto unfreezeBatch = qScopeGuard([&] { evaluator.setBatchFrozen(false); });
        UnifiedThreadPool::instance().parallelFor(
            static_cast<int>(itemCount), activeThreads,
            [&](int workerIdx, int itemIdx) {
                const std::size_t idx = static_cast<std::size_t>(itemIdx);
                if (prewarmedTrials)
                {
                    batchResults[idx] = evaluator.evaluateTeamConst(
                        batchPrewarmTrialsBuf[idx], workerScratches[static_cast<std::size_t>(workerIdx)],
                        false, batchFloor, false, {}, true, batchStartWork, true);
                }
                else
                {
                    auto & wTrial = workerTrialBufs[static_cast<std::size_t>(workerIdx)];
                    buildTrialAt(wTrial, idx);
                    batchResults[idx] = evaluator.evaluateTeamConst(
                        wTrial, workerScratches[static_cast<std::size_t>(workerIdx)],
                        false, batchFloor, false, {}, true, batchStartWork, true);
                }
            });
        evaluator.setBatchFrozen(false);
        // Merge new worker cache entries into master in canonical item order at the chunk barrier for 1T/4T/8T parity.
        for (std::size_t i = 0; i < itemCount; ++i)
        {
            evaluator.mergeWorkerMemoDeltas(batchResults[i]);
        }
    }

    UnifiedTeamScore UnifiedSearchContext::resolveBatchItem(
        UnifiedTeamEvaluator::WorkerEvalResult & res,
        std::span<const int> trial,
        const UnifiedTeamScore * currentFloor,
        const UnifiedTeamScore * batchFloor,
        std::int64_t batchStartWork,
        ReplyPassEvaluation & econOut,
        bool * usedWorkerOut,
        bool tieBreakEpochChanged) const
    {
        const std::int64_t collidingOpenSiteWork = evaluator.openSiteMemoCollisionWork(res);
        const bool hasCollision = collidingOpenSiteWork > 0 || evaluator.hasOpenSiteMemoCollision(res);
        const std::int64_t adjustedWorkerWork =
            res.workUsed >= collidingOpenSiteWork ? (res.workUsed - collidingOpenSiteWork) : -1;
        const bool workSafe = adjustedWorkerWork >= 0 &&
                              work >= adjustedWorkerWork + replayTariff &&
                              batchStartWork - res.workUsed >= replayTariff;
        if (workSafe)
        {
            UnifiedTeamScore exactScore;
            std::int64_t exactWork = 0;
            int exactEvals = 0;
            int exactPruned = 0;
            if (evaluator.replayWorkerResultAgainstFloor(
                    res, currentFloor, batchFloor, exactScore, exactWork, exactEvals, exactPruned,
                    tieBreakEpochChanged) &&
                (!res.openSiteMemoDelta || exactEvals == res.evalsUsed) &&
                (!hasCollision || exactWork >= collidingOpenSiteWork))
            {
                if (exactScore.valid && (!currentFloor || exactScore.strictlyBetterThan(*currentFloor)) &&
                    !res.economicEval.valued())
                {
                    if (usedWorkerOut != nullptr)
                        *usedWorkerOut = false;
                    return evaluator.evaluate(trial, currentFloor, &econOut);
                }
                const std::int64_t committedWork = hasCollision ? (exactWork - collidingOpenSiteWork) : exactWork;
                evaluator.commitWorkerMetrics(committedWork, exactEvals, exactPruned);
                evaluator.mergeWorkerOpenSiteMemoDelta(res);
                if (exactScore.valid)
                {
                    econOut = std::move(res.economicEval);
                }
                if (usedWorkerOut != nullptr)
                {
                    *usedWorkerOut = true;
                }
                return exactScore;
            }
        }
        if (usedWorkerOut != nullptr)
        {
            *usedWorkerOut = false;
        }
        return evaluator.evaluate(trial, currentFloor, &econOut);
    }

    void UnifiedSearchContext::runParallelCandidates(
        std::size_t itemCount,
        UnifiedTeamScore & floorScore,
        const std::function<bool()> & checkBudget,
        const std::function<void(std::vector<int> &, std::size_t)> & applyItem,
        const std::function<bool(std::size_t, const std::vector<int> &, const UnifiedTeamScore &,
                                 ReplyPassEvaluation &&)> & onBetter)
    {
        if (itemCount == 0 || !checkBudget())
        {
            return;
        }
        const bool useLosingCache = trackLosingTeams &&
            (&floorScore == &out.bestScore || !out.bestScore.strictlyBetterThan(floorScore));
        if (useLosingCache)
        {
            syncLosingTeamsCache();
        }
        const std::vector<int> baseSnapshot = out.bestTeam;
        std::size_t startSeqIdx = 0;
        if (canParallelBatch(itemCount))
        {
            const std::uint64_t prefilterPrimaryEpoch = evaluator.primaryStateEpoch();
            const std::uint64_t prefilterTieBreakEpoch = evaluator.tieBreakStateEpoch();
            const bool hasPrefilterPrimary = floorScore.valid;
            const auto prefilterPrimaryKey = hasPrefilterPrimary
                ? floorScore.primaryRankingKey() : UnifiedTeamScore::PrimaryRankingKey{};
            bool skippedByLosingCache = false;
            bool skippedTieBreakDependent = false;
            std::vector<std::size_t> validIndices;
            validIndices.reserve(itemCount);
            std::unordered_set<std::vector<int>, TeamVectorHash> batchSeen;
            for (std::size_t i = 0; i < itemCount; ++i)
            {
                trialBuf.assign(baseSnapshot.begin(), baseSnapshot.end());
                applyItem(trialBuf, i);
                bool tbDep = false;
                if (useLosingCache && isKnownLosingTeam(trialBuf, &tbDep))
                {
                    skippedByLosingCache = true;
                    skippedTieBreakDependent = skippedTieBreakDependent || tbDep;
                    continue;
                }
                if (useLosingCache && !batchSeen.insert(trialBuf).second)
                {
                    skippedByLosingCache = true;
                    continue;
                }
                if (allowedByPrior(trialBuf))
                {
                    validIndices.push_back(i);
                }
            }
            const auto prefilterInvalidated = [&]() {
                if (!skippedByLosingCache)
                    return false;
                if (evaluator.primaryStateEpoch() != prefilterPrimaryEpoch)
                    return true;
                if (skippedTieBreakDependent && evaluator.tieBreakStateEpoch() != prefilterTieBreakEpoch &&
                    (!hasPrefilterPrimary || !floorScore.valid ||
                     floorScore.primaryRankingKey() == prefilterPrimaryKey))
                {
                    return true;
                }
                return false;
            };
            if (canParallelBatch(validIndices.size()))
            {
                bool stopEarly = false;
                for (std::size_t chunkStart = 0; chunkStart < validIndices.size() && !stopEarly;
                     chunkStart += UNIFIED_PARALLEL_CHUNK_SIZE)
                {
                    if (!checkBudget())
                    {
                        break;
                    }
                    const std::size_t chunkLen = std::min(UNIFIED_PARALLEL_CHUNK_SIZE, validIndices.size() - chunkStart);
                    if (canParallelBatch(chunkLen))
                    {
                        const UnifiedTeamScore batchFloor = floorScore;
                        const UnifiedTeamScore * batchFloorPtr = batchFloor.valid ? &batchFloor : nullptr;
                        std::int64_t batchStartWork = work;
                        const std::uint64_t batchPrimaryEpoch = evaluator.primaryStateEpoch();
                        const std::uint64_t batchTieBreakEpoch = evaluator.tieBreakStateEpoch();
                        evaluateBatchOnPool(chunkLen, batchFloorPtr, batchStartWork,
                                            [&](std::vector<int> & wTrial, std::size_t ci) {
                                                wTrial.assign(baseSnapshot.begin(), baseSnapshot.end());
                                                applyItem(wTrial, validIndices[chunkStart + ci]);
                                            });
                        for (std::size_t ci = 0; ci < chunkLen; ++ci)
                        {
                            if (!checkBudget())
                            {
                                stopEarly = true;
                                break;
                            }
                            const std::size_t origIdx = validIndices[chunkStart + ci];
                            trialBuf.assign(baseSnapshot.begin(), baseSnapshot.end());
                            applyItem(trialBuf, origIdx);
                            ReplyPassEvaluation econEval;
                            bool usedWorker = false;
                            const UnifiedTeamScore * curFloor = floorScore.valid ? &floorScore : nullptr;
                            const std::uint64_t itemPrimaryEpoch = evaluator.primaryStateEpoch();
                            const std::uint64_t itemTieBreakEpoch = evaluator.tieBreakStateEpoch();
                            const auto score = (itemPrimaryEpoch == batchPrimaryEpoch)
                                ? resolveBatchItem(
                                      batchResults[ci], trialBuf, curFloor, batchFloorPtr, batchStartWork, econEval,
                                      &usedWorker, itemTieBreakEpoch != batchTieBreakEpoch)
                                : evaluator.evaluate(trialBuf, curFloor, &econEval);
                            if (score.strictlyBetterThan(floorScore))
                            {
                                if (usedWorker)
                                {
                                    evaluator.commitWorkerTransportTargets(batchResults[ci]);
                                }
                                else
                                {
                                    evaluator.commitLastEvalTransportTargets();
                                }
                                syncLosingTeamsCache();
                                if (!onBetter(origIdx, trialBuf, score, std::move(econEval)))
                                {
                                    stopEarly = true;
                                    break;
                                }
                                if (prefilterInvalidated())
                                {
                                    startSeqIdx = origIdx + 1;
                                    stopEarly = true;
                                    break;
                                }
                            }
                            else if (useLosingCache)
                            {
                                recordLosingTeam(
                                    trialBuf,
                                    usedWorker ? batchPrimaryEpoch : itemPrimaryEpoch,
                                    usedWorker ? batchTieBreakEpoch : itemTieBreakEpoch,
                                    score, floorScore);
                            }
                        }
                    }
                    else
                    {
                        for (std::size_t ci = 0; ci < chunkLen; ++ci)
                        {
                            if (!checkBudget())
                            {
                                stopEarly = true;
                                break;
                            }
                            const std::size_t origIdx = validIndices[chunkStart + ci];
                            trialBuf.assign(baseSnapshot.begin(), baseSnapshot.end());
                            applyItem(trialBuf, origIdx);
                            ReplyPassEvaluation econEval;
                            const UnifiedTeamScore * curFloor = floorScore.valid ? &floorScore : nullptr;
                            const std::uint64_t itemPrimaryEpoch = evaluator.primaryStateEpoch();
                            const std::uint64_t itemTieBreakEpoch = evaluator.tieBreakStateEpoch();
                            const auto score = evaluator.evaluate(trialBuf, curFloor, &econEval);
                            if (score.strictlyBetterThan(floorScore))
                            {
                                evaluator.commitLastEvalTransportTargets();
                                syncLosingTeamsCache();
                                if (!onBetter(origIdx, trialBuf, score, std::move(econEval)))
                                {
                                    stopEarly = true;
                                    break;
                                }
                                if (prefilterInvalidated())
                                {
                                    startSeqIdx = origIdx + 1;
                                    stopEarly = true;
                                    break;
                                }
                            }
                            else if (useLosingCache)
                            {
                                recordLosingTeam(trialBuf, itemPrimaryEpoch, itemTieBreakEpoch, score, floorScore);
                            }
                        }
                    }
                }
                if (startSeqIdx == 0)
                {
                    return;
                }
            }
        }

        std::unordered_set<std::vector<int>, TeamVectorHash> batchSeen;
        std::uint64_t batchSeenEpoch = evaluator.committedStateEpoch();
        for (std::size_t i = startSeqIdx; i < itemCount; ++i)
        {
            if (!checkBudget())
            {
                break;
            }
            const std::uint64_t curEpoch = evaluator.committedStateEpoch();
            if (batchSeenEpoch != curEpoch)
            {
                batchSeen.clear();
                batchSeenEpoch = curEpoch;
            }
            trialBuf.assign(baseSnapshot.begin(), baseSnapshot.end());
            applyItem(trialBuf, i);
            if (useLosingCache && isKnownLosingTeam(trialBuf))
            {
                continue;
            }
            if (useLosingCache && !batchSeen.insert(trialBuf).second)
            {
                continue;
            }
            if (!allowedByPrior(trialBuf))
            {
                continue;
            }
            ReplyPassEvaluation econEval;
            const UnifiedTeamScore * curFloor = floorScore.valid ? &floorScore : nullptr;
            const std::uint64_t itemPrimaryEpoch = evaluator.primaryStateEpoch();
            const std::uint64_t itemTieBreakEpoch = evaluator.tieBreakStateEpoch();
            const auto score = evaluator.evaluate(trialBuf, curFloor, &econEval);
            if (score.strictlyBetterThan(floorScore))
            {
                evaluator.commitLastEvalTransportTargets();
                syncLosingTeamsCache();
                if (!onBetter(i, trialBuf, score, std::move(econEval)))
                {
                    break;
                }
            }
            else if (useLosingCache)
            {
                recordLosingTeam(trialBuf, itemPrimaryEpoch, itemTieBreakEpoch, score, floorScore);
            }
        }
    }

    static bool isConditionalUnloadPassengerLoaded(
        UnifiedSearchContext & ctx,
        const MasterActor & trAct,
        const MasterCandidate & trCand,
        std::span<const int> team,
        int forbiddenPassSlot,
        int reqPassKi,
        TilePoint uTile)
    {
        if (ctx.isNoopSameTurnUnload(trAct.knowledgeUnitIndex, reqPassKi, uTile))
        {
            return false;
        }
        if (reqPassKi < 0 || reqPassKi >= static_cast<int>(ctx.slotByKi.size()))
        {
            return false;
        }
        const int pSlot = ctx.slotByKi[static_cast<std::size_t>(reqPassKi)];
        if (pSlot < 0 || pSlot == forbiddenPassSlot ||
            static_cast<std::size_t>(pSlot) >= team.size())
        {
            return false;
        }
        const auto & pAct = ctx.problem.actors()[static_cast<std::size_t>(pSlot)];
        const int pCh = team[static_cast<std::size_t>(pSlot)];
        if (pCh < 0 || pCh >= static_cast<int>(pAct.candidates.size()))
        {
            return false;
        }
        const auto & pCand = pAct.candidates[static_cast<std::size_t>(pCh)];
        return isTransportLoadBundle(pCand.source.bundle) &&
               pCand.targetUnitId == trAct.engineUnitId &&
               pCand.destination == trCand.origin;
    }

    bool UnifiedSearchContext::areConditionalUnloadPassengersLoaded(
        const MasterActor & trAct,
        const MasterCandidate & trCand,
        std::span<const int> team,
        int forbiddenPassSlot)
    {
        bool allLoaded = true;
        forEachConditionalUnloadPassKi(trAct, trCand, [&](int reqPassKi, TilePoint uTile) {
            if (allLoaded &&
                !isConditionalUnloadPassengerLoaded(
                    *this, trAct, trCand, team, forbiddenPassSlot, reqPassKi, uTile))
            {
                allLoaded = false;
            }
        });
        return allLoaded;
    }

    int UnifiedSearchContext::occupantSlotInTeam(
        std::span<const int> team,
        TilePoint tile,
        int skipSlot,
        std::span<const std::uint8_t> lockedMask) const
    {
        return findTeamTileOccupantSlot(problem, team, skipSlot, tile, lockedMask);
    }

    int UnifiedSearchContext::actorDefenseStars(int ki, TilePoint tile) const
    {
        if (local.defense && ki >= 0 && ki < static_cast<int>(local.units.size()))
        {
            return local.defense(ki, tile).stars;
        }
        return 0;
    }

    bool UnifiedSearchContext::runBatchFirstImprovement(std::vector<std::vector<int>> & batchTrials)
    {
        if (batchTrials.empty() || evaluator.evalCount() >= maxEvals || work < replayTariff)
        {
            batchTrials.clear();
            return false;
        }
        bool improved = false;
        runParallelCandidates(
            batchTrials.size(), out.bestScore,
            [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
            [&](std::vector<int> & buf, std::size_t vi) { buf = batchTrials[vi]; },
            [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                ReplyPassEvaluation && econEval) {
                setBestTeam(trial);
                out.bestScore = score;
                out.bestFireOrders.clear();
                setBestEconEval(std::move(econEval));
                ++out.pairImprovements;
                improved = true;
                return false;
            });
        batchTrials.clear();
        return improved;
    }

    void UnifiedSearchContext::setBestTeam(std::span<const int> nextTeam)
    {
        out.bestTeam.assign(nextTeam.begin(), nextTeam.end());
        teamIndex.syncTeam(out.bestTeam);
        ++bestTeamVersion;
    }

    void UnifiedSearchContext::setBestTeamSlot(int slot, int opt)
    {
        out.bestTeam[static_cast<std::size_t>(slot)] = opt;
        teamIndex.updateSlot(slot, opt);
        ++bestTeamVersion;
    }

    void UnifiedSearchContext::setBestEconEval(ReplyPassEvaluation nextEval)
    {
        bestEconEval = std::move(nextEval);
        ++econEvalVersion;
    }

    namespace
    {
        std::uint64_t packFactorTile(TilePoint t) noexcept
        {
            return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(t.x)) << BLOCKED_FIRE_KEY_SHIFT) |
                   static_cast<std::uint32_t>(t.y);
        }
    } // namespace

    void UnifiedSearchContext::addDirectPeerEdge(int slotA, int slotB)
    {
        if (slotA < 0 || slotB < 0 || slotA == slotB)
            return;
        const auto n = directPeerSlots.size();
        if (static_cast<std::size_t>(slotA) >= n || static_cast<std::size_t>(slotB) >= n)
            return;
        directPeerSlots[static_cast<std::size_t>(slotA)].push_back(slotB);
        directPeerSlots[static_cast<std::size_t>(slotB)].push_back(slotA);
    }

    void UnifiedSearchContext::buildFactorNeighbors()
    {
        const std::size_t n = problem.actors().size();
        directPeerSlots.assign(n, {});
        factorTileSlots.clear();
        enemyBasins.clear();
        stockActorSlots.clear();
        transportActorSlots.clear();
        repairActorSlots.clear();
        ownFactoryServiceActorSlots.clear();
        enemyFactoryActorSlots.clear();
        ownCaptureRiskActorSlots.clear();
        enemyHqCaptureActorSlots.clear();
        for (const auto & actor : problem.actors())
        {
            const int slot = actor.canonicalSlot;
            if (slot < 0 || static_cast<std::size_t>(slot) >= n)
                continue;
            for (const auto & cand : actor.candidates)
            {
                if (cand.plannable && cand.capture.has_value() && isEnemyHqTile(cand.destination))
                {
                    enemyHqCaptureActorSlots.push_back(slot);
                    break;
                }
            }
        }
        if (n <= 1)
            return;
        auto touchesTileOrAdj = [&](TilePoint t, const auto & pred) {
            if (t == INVALID_TILE)
                return false;
            if (pred(t))
                return true;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                if (pred(TilePoint{t.x + step.dx, t.y + step.dy}))
                    return true;
            }
            return false;
        };
        auto isOwnPropertyTile = [&](TilePoint t) {
            const PropertyFacts * pf = propertyAt(t);
            return pf != nullptr && pf->ownerId != NO_OWNER && knowledge.relation(pf->ownerId) == Relation::Own;
        };
        auto isEnemyFacTile = [&](TilePoint t) { return isEnemyFactoryTile(t); };
        std::vector<std::pair<std::int32_t, int>> enemyIdSlots;
        std::vector<std::pair<std::int32_t, int>> enemyKiSlots;
        std::vector<std::vector<TilePoint>> uniqueDests(n);
        auto pushTileAdj = [&](TilePoint t, int slot) {
            if (t == INVALID_TILE)
                return;
            factorTileSlots.emplace_back(packFactorTile(t), slot);
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                factorTileSlots.emplace_back(packFactorTile({t.x + step.dx, t.y + step.dy}), slot);
            }
        };
        for (const auto & actor : problem.actors())
        {
            const int slot = actor.canonicalSlot;
            if (slot < 0 || static_cast<std::size_t>(slot) >= n)
                continue;
            if (actor.stockRow != NO_STOCK_ROW)
                stockActorSlots.push_back(slot);
            const int ki = actor.knowledgeUnitIndex;
            bool isRepairRelated = false;
            bool isOwnFacOrService = false;
            bool isEnemyFacRelated = false;
            bool isOwnPropRelated = false;
            if (ki >= 0 && static_cast<std::size_t>(ki) < local.units.size())
            {
                const auto & kp = local.units[static_cast<std::size_t>(ki)];
                if (kp.realHp < UNIT_HP_STEPS || (kp.maxFuel > 0 && kp.fuel < kp.maxFuel))
                    isRepairRelated = true;
                if (kp.transportCapacity)
                {
                    transportActorSlots.push_back(slot);
                    for (const std::int32_t cKi : kp.compatiblePassengerKis)
                    {
                        if (cKi >= 0 && static_cast<std::size_t>(cKi) < slotByKi.size())
                        {
                            const int pSlot = slotByKi[static_cast<std::size_t>(cKi)];
                            addDirectPeerEdge(slot, pSlot);
                            if (pSlot >= 0)
                                transportActorSlots.push_back(pSlot);
                        }
                    }
                }
            }
            auto & slotDests = uniqueDests[static_cast<std::size_t>(slot)];
            for (const auto & cand : actor.candidates)
            {
                pushTileAdj(cand.origin, slot);
                pushTileAdj(cand.destination, slot);
                if (cand.destination != INVALID_TILE)
                    slotDests.push_back(cand.destination);
                if (!isRepairRelated &&
                    (tileInVec(friendlyRepairSites, cand.origin) ||
                     tileInVec(friendlyRepairSites, cand.destination)))
                {
                    isRepairRelated = true;
                }
                if (!isOwnFacOrService &&
                    (isFriendlyFactoryTile(cand.origin) || isFriendlyFactoryTile(cand.destination)))
                {
                    isOwnFacOrService = true;
                }
                for (const auto & comp : cand.source.bundle.components)
                {
                    if (comp.kind != ComponentKind::Service)
                        continue;
                    if (comp.service.repairFundsCost != 0)
                        isOwnFacOrService = true;
                    if (comp.service.serviceKind == ServiceActionKind::Unload && comp.service.unloadTile != INVALID_TILE)
                    {
                        if (isFriendlyFactoryTile(comp.service.unloadTile))
                            isOwnFacOrService = true;
                        if (!isEnemyFacRelated && touchesTileOrAdj(comp.service.unloadTile, isEnemyFacTile))
                            isEnemyFacRelated = true;
                        if (!isOwnPropRelated && touchesTileOrAdj(comp.service.unloadTile, isOwnPropertyTile))
                            isOwnPropRelated = true;
                    }
                }
                if (!isEnemyFacRelated &&
                    (touchesTileOrAdj(cand.origin, isEnemyFacTile) ||
                     touchesTileOrAdj(cand.destination, isEnemyFacTile)))
                {
                    isEnemyFacRelated = true;
                }
                if (!isOwnPropRelated &&
                    (touchesTileOrAdj(cand.origin, isOwnPropertyTile) ||
                     touchesTileOrAdj(cand.destination, isOwnPropertyTile)))
                {
                    isOwnPropRelated = true;
                }
                if (cand.target != INVALID_TILE)
                    factorTileSlots.emplace_back(packFactorTile(cand.target), slot);
                if (cand.stockEndpoint != INVALID_TILE)
                    factorTileSlots.emplace_back(packFactorTile(cand.stockEndpoint), slot);
                if (cand.targetUnitId != NO_UNIT)
                {
                    const int tSlot = findActorSlotByEngineId(cand.targetUnitId);
                    if (tSlot >= 0)
                        addDirectPeerEdge(slot, tSlot);
                    else
                        enemyIdSlots.emplace_back(cand.targetUnitId, slot);
                }
                if (cand.source.replyFacts != nullptr && cand.source.replyFacts->tile != nullptr)
                {
                    for (const auto & sh : cand.source.replyFacts->tile->shooters)
                    {
                        if (sh.shooterIndex >= 0)
                            enemyKiSlots.emplace_back(sh.shooterIndex, slot);
                    }
                }
                for (const auto & dep : cand.dependencies)
                    addDirectPeerEdge(slot, findActorSlotByEngineId(dep.occupantUnitId));
                for (const std::int32_t ekId : cand.requiredKilledEnemyIds)
                    enemyIdSlots.emplace_back(ekId, slot);
                for (const std::int32_t ekKi : cand.requiredKilledKnowledgeIndices)
                    enemyKiSlots.emplace_back(ekKi, slot);
            }
            if (isRepairRelated)
            {
                repairActorSlots.push_back(slot);
                isOwnFacOrService = true;
            }
            if (isOwnFacOrService)
                ownFactoryServiceActorSlots.push_back(slot);
            if (isEnemyFacRelated)
                enemyFactoryActorSlots.push_back(slot);
            if (isOwnPropRelated)
                ownCaptureRiskActorSlots.push_back(slot);
            std::ranges::sort(slotDests, {}, packFactorTile);
            slotDests.erase(std::unique(slotDests.begin(), slotDests.end()), slotDests.end());
        }
        std::ranges::sort(factorTileSlots);
        factorTileSlots.erase(std::unique(factorTileSlots.begin(), factorTileSlots.end()), factorTileSlots.end());
        std::ranges::sort(enemyIdSlots);
        enemyIdSlots.erase(std::unique(enemyIdSlots.begin(), enemyIdSlots.end()), enemyIdSlots.end());
        std::ranges::sort(enemyKiSlots);
        enemyKiSlots.erase(std::unique(enemyKiSlots.begin(), enemyKiSlots.end()), enemyKiSlots.end());
        std::ranges::sort(transportActorSlots);
        transportActorSlots.erase(std::unique(transportActorSlots.begin(), transportActorSlots.end()),
                                  transportActorSlots.end());
        std::ranges::sort(repairActorSlots);
        repairActorSlots.erase(std::unique(repairActorSlots.begin(), repairActorSlots.end()), repairActorSlots.end());
        for (std::size_t eKi = 0; eKi < local.units.size(); ++eKi)
        {
            const auto & ep = local.units[eKi];
            if (!ep.present || !ep.enemy)
                continue;
            EnemyBasinEntry basin;
            basin.engineUnitId = ep.engineUnitId;
            basin.enemyKi = static_cast<std::int32_t>(eKi);
            basin.tile = ep.tile;
            const auto [eMinR, eMaxR] = evaluator.unitRangePublic(static_cast<int>(eKi));
            basin.movement = ep.movement;
            basin.minR = eMinR;
            basin.maxR = eMaxR;
            const auto idLo = std::ranges::lower_bound(enemyIdSlots, std::pair{ep.engineUnitId, -1});
            for (auto it = idLo; it != enemyIdSlots.end() && it->first == ep.engineUnitId; ++it)
                basin.actorSlots.push_back(it->second);
            const auto kiLo = std::ranges::lower_bound(enemyKiSlots, std::pair{static_cast<std::int32_t>(eKi), -1});
            for (auto it = kiLo; it != enemyKiSlots.end() && it->first == static_cast<std::int32_t>(eKi); ++it)
                basin.actorSlots.push_back(it->second);
            const int horizon = std::max(1, field.horizonTurns());
            for (std::size_t s = 0; s < n; ++s)
            {
                const int uKi = problem.actors()[s].knowledgeUnitIndex;
                const TilePoint uOrigin = actorOriginOf(problem.actors()[s]);
                if (uKi >= 0 && static_cast<std::size_t>(uKi) < local.units.size() &&
                    local.units[static_cast<std::size_t>(uKi)].hasNativeWeapon &&
                    ep.tile != INVALID_TILE &&
                    evaluator.canUnitStrikePublic(uKi, static_cast<int>(eKi)))
                {
                    const auto [uMinR, uMaxR] = evaluator.unitRangePublic(uKi);
                    const int uHorizonMp = std::max(1, local.units[static_cast<std::size_t>(uKi)].movement) * horizon;
                    bool reaches = uOrigin != INVALID_TILE &&
                        turnSteppedRingState(uKi, uOrigin, ep.tile, uMinR, uMaxR) <= uHorizonMp;
                    if (!reaches)
                    {
                        for (const TilePoint dst : uniqueDests[s])
                        {
                            if (turnSteppedRingState(uKi, dst, ep.tile, uMinR, uMaxR) <= uHorizonMp)
                            {
                                reaches = true;
                                break;
                            }
                        }
                    }
                    if (reaches)
                    {
                        basin.actorSlots.push_back(static_cast<int>(s));
                        continue;
                    }
                }
                const bool enemyThreatens =
                    ep.capper || (ep.hasNativeWeapon && evaluator.canUnitStrikePublic(static_cast<int>(eKi), uKi));
                const bool crossDomainBlocks = !ep.ignoresCollision && uKi >= 0 &&
                    static_cast<std::size_t>(uKi) < local.units.size();
                if ((enemyThreatens || crossDomainBlocks) && ep.tile != INVALID_TILE)
                {
                    const int enemyHorizonMp = std::max(1, ep.movement) * horizon;
                    for (const TilePoint dst : uniqueDests[s])
                    {
                        const bool hitByThreat = enemyThreatens &&
                            turnSteppedRingState(static_cast<int>(eKi), ep.tile, dst, eMinR, eMaxR) <= enemyHorizonMp;
                        const bool hitByBlock = !hitByThreat && crossDomainBlocks &&
                            turnSteppedState(static_cast<int>(eKi), ep.tile, dst, false) <= enemyHorizonMp;
                        if (hitByThreat || hitByBlock)
                        {
                            basin.actorSlots.push_back(static_cast<int>(s));
                            break;
                        }
                    }
                }
            }
            std::ranges::sort(basin.actorSlots);
            basin.actorSlots.erase(std::unique(basin.actorSlots.begin(), basin.actorSlots.end()), basin.actorSlots.end());
            if (!basin.actorSlots.empty())
            {
                if (isEnemyFactoryTile(ep.tile))
                    enemyFactoryActorSlots.insert(enemyFactoryActorSlots.end(), basin.actorSlots.begin(), basin.actorSlots.end());
                if (ep.capper)
                    ownCaptureRiskActorSlots.insert(ownCaptureRiskActorSlots.end(), basin.actorSlots.begin(), basin.actorSlots.end());
                enemyBasins.push_back(std::move(basin));
            }
        }
        auto dedupSlots = [](std::vector<int> & vec) {
            std::ranges::sort(vec);
            vec.erase(std::unique(vec.begin(), vec.end()), vec.end());
        };
        dedupSlots(ownFactoryServiceActorSlots);
        dedupSlots(enemyFactoryActorSlots);
        dedupSlots(ownCaptureRiskActorSlots);
        dedupSlots(enemyHqCaptureActorSlots);
        for (auto & peers : directPeerSlots)
        {
            std::ranges::sort(peers);
            peers.erase(std::unique(peers.begin(), peers.end()), peers.end());
        }
        enemyBasinIndicesBySlot.assign(n, {});
        for (std::size_t bIdx = 0; bIdx < enemyBasins.size(); ++bIdx)
        {
            for (const int s : enemyBasins[bIdx].actorSlots)
            {
                if (s >= 0 && static_cast<std::size_t>(s) < n)
                    enemyBasinIndicesBySlot[static_cast<std::size_t>(s)].push_back(bIdx);
            }
        }
    }

    void UnifiedSearchContext::markTileAdjDirty(TilePoint t, std::vector<std::uint8_t> * targetDirty)
    {
        if (t == INVALID_TILE)
            return;
        auto & dirty = targetDirty != nullptr ? *targetDirty : dirtyDescentSlots;
        auto markCell = [&](TilePoint cell) {
            const std::uint64_t key = packFactorTile(cell);
            for (auto it = std::ranges::lower_bound(factorTileSlots, std::pair{key, -1});
                 it != factorTileSlots.end() && it->first == key; ++it)
            {
                dirty[static_cast<std::size_t>(it->second)] = 1;
            }
        };
        markCell(t);
        for (const EntryDirection dir : ENTRY_DIRECTIONS)
        {
            const StepVector step = entryStep(dir);
            markCell({t.x + step.dx, t.y + step.dy});
        }
    }

    void UnifiedSearchContext::markScoreDeltaDirty(
        const UnifiedTeamScore & prevScore, const UnifiedTeamScore & nextScore,
        std::vector<std::uint8_t> * targetDirty)
    {
        auto & dirty = targetDirty != nullptr ? *targetDirty : dirtyDescentSlots;
        if (prevScore.ownServiceSpend != nextScore.ownServiceSpend ||
            prevScore.affordableBuildSlots != nextScore.affordableBuildSlots ||
            prevScore.ownFactoryValue != nextScore.ownFactoryValue)
        {
            for (const int fSlot : ownFactoryServiceActorSlots)
                dirty[static_cast<std::size_t>(fSlot)] = 1;
        }
        const MilliFunds prevEnemyFac = prevScore.ownFactoryValue - prevScore.factoryValue;
        const MilliFunds nextEnemyFac = nextScore.ownFactoryValue - nextScore.factoryValue;
        if (prevEnemyFac != nextEnemyFac)
        {
            for (const int efSlot : enemyFactoryActorSlots)
                dirty[static_cast<std::size_t>(efSlot)] = 1;
        }
        if (prevScore.ownCaptureRisk != nextScore.ownCaptureRisk)
        {
            for (const int crSlot : ownCaptureRiskActorSlots)
                dirty[static_cast<std::size_t>(crSlot)] = 1;
        }
        if (prevScore.primaryRankingKey() != nextScore.primaryRankingKey())
        {
            for (const int hqSlot : enemyHqCaptureActorSlots)
                dirty[static_cast<std::size_t>(hqSlot)] = 1;
        }
    }

    void UnifiedSearchContext::markTransitionDirty(
        int slot, int prevOpt, int nextOpt,
        const UnifiedTeamScore & prevScore, const UnifiedTeamScore & nextScore,
        std::vector<std::uint8_t> * targetDirty)
    {
        auto & dirty = targetDirty != nullptr ? *targetDirty : dirtyDescentSlots;
        if (isGlobalDescentChange(prevScore, nextScore, slot, prevOpt, nextOpt))
        {
            markAllSlotsDirty(&dirty);
            return;
        }
        markScoreDeltaDirty(prevScore, nextScore, &dirty);
        if (slot < 0 || static_cast<std::size_t>(slot) >= directPeerSlots.size())
            return;
        for (const int peer : directPeerSlots[static_cast<std::size_t>(slot)])
            dirty[static_cast<std::size_t>(peer)] = 1;
        const auto & actor = problem.actors()[static_cast<std::size_t>(slot)];
        const auto & prevC = actor.candidates[static_cast<std::size_t>(prevOpt)];
        const auto & nextC = actor.candidates[static_cast<std::size_t>(nextOpt)];
        markTileAdjDirty(prevC.destination, &dirty);
        markTileAdjDirty(nextC.destination, &dirty);
        markTileAdjDirty(prevC.target, &dirty);
        markTileAdjDirty(nextC.target, &dirty);
        if (prevC.capture != nextC.capture)
        {
            for (const int sSlot : stockActorSlots)
                dirty[static_cast<std::size_t>(sSlot)] = 1;
            for (const int tSlot : transportActorSlots)
                dirty[static_cast<std::size_t>(tSlot)] = 1;
        }
        bool touchesOwnFac = isFriendlyFactoryTile(prevC.destination) || isFriendlyFactoryTile(nextC.destination);
        bool touchesEnemyFac = isEnemyFactoryTile(prevC.destination) || isEnemyFactoryTile(nextC.destination);
        forEachUnloadTile(prevC, [&](TilePoint uTile) {
            touchesOwnFac |= isFriendlyFactoryTile(uTile);
            touchesEnemyFac |= isEnemyFactoryTile(uTile);
        });
        forEachUnloadTile(nextC, [&](TilePoint uTile) {
            touchesOwnFac |= isFriendlyFactoryTile(uTile);
            touchesEnemyFac |= isEnemyFactoryTile(uTile);
        });
        if (touchesOwnFac)
        {
            for (const int fSlot : ownFactoryServiceActorSlots)
                dirty[static_cast<std::size_t>(fSlot)] = 1;
        }
        if (touchesEnemyFac)
        {
            for (const int efSlot : enemyFactoryActorSlots)
                dirty[static_cast<std::size_t>(efSlot)] = 1;
        }
        if (prevC.stockRow != nextC.stockRow || prevC.stockEndpoint != nextC.stockEndpoint ||
            prevScore.postReplyStock != nextScore.postReplyStock)
        {
            for (const int sSlot : stockActorSlots)
                dirty[static_cast<std::size_t>(sSlot)] = 1;
        }
        if (prevScore.transportValue != nextScore.transportValue ||
            prevScore.ledger.transportMarginalPhi != nextScore.ledger.transportMarginalPhi)
        {
            for (const int tSlot : transportActorSlots)
                dirty[static_cast<std::size_t>(tSlot)] = 1;
        }
        if (tileInVec(friendlyRepairSites, prevC.origin) ||
            tileInVec(friendlyRepairSites, prevC.destination) ||
            tileInVec(friendlyRepairSites, nextC.destination))
        {
            for (const int rSlot : repairActorSlots)
                dirty[static_cast<std::size_t>(rSlot)] = 1;
        }
        // buildFactorNeighbors pre-records every enemy basin any candidate of slot can touch or reach.
        if (static_cast<std::size_t>(slot) < enemyBasinIndicesBySlot.size())
        {
            for (const std::size_t bIdx : enemyBasinIndicesBySlot[static_cast<std::size_t>(slot)])
            {
                for (const int s : enemyBasins[bIdx].actorSlots)
                    dirty[static_cast<std::size_t>(s)] = 1;
            }
        }
    }

    void UnifiedSearchContext::markAllSlotsDirty(std::vector<std::uint8_t> * targetDirty)
    {
        auto & dirty = targetDirty != nullptr ? *targetDirty : dirtyDescentSlots;
        std::fill(dirty.begin(), dirty.end(), 1);
    }

    bool UnifiedSearchContext::anyDirtyDescentSlot() const
    {
        return std::ranges::any_of(dirtyDescentSlots, [](std::uint8_t d) { return d != 0; });
    }

    bool UnifiedSearchContext::hasGlobalScoreShift(
        const UnifiedTeamScore & prevScore, const UnifiedTeamScore & nextScore)
    {
        return prevScore.worstHqRank != nextScore.worstHqRank ||
               prevScore.bindingPolicy != nextScore.bindingPolicy ||
               prevScore.bindingTargetUnit != nextScore.bindingTargetUnit ||
               prevScore.ledger.breakableTerrainPhi != nextScore.ledger.breakableTerrainPhi;
    }

    bool UnifiedSearchContext::isGlobalDescentChange(
        const UnifiedTeamScore & prevScore, const UnifiedTeamScore & nextScore,
        int slot, int prevOpt, int nextOpt) const
    {
        if (hasGlobalScoreShift(prevScore, nextScore))
            return true;
        if (slot < 0 || static_cast<std::size_t>(slot) >= problem.actors().size())
            return true;
        const auto & actor = problem.actors()[static_cast<std::size_t>(slot)];
        auto validOpt = [&](int opt) {
            return opt >= 0 && static_cast<std::size_t>(opt) < actor.candidates.size();
        };
        if (!validOpt(prevOpt) || !validOpt(nextOpt))
            return true;
        const auto & prevC = actor.candidates[static_cast<std::size_t>(prevOpt)];
        const auto & nextC = actor.candidates[static_cast<std::size_t>(nextOpt)];
        return isTerrainTargetId(prevC.targetUnitId) ||
               isTerrainTargetId(nextC.targetUnitId);
    }

    void UnifiedSearchContext::syncDirtyDescentFromExternal()
    {
        if (disableDirtyDescent || !hasLastDescentState ||
            lastDescentTeam.size() != out.bestTeam.size() ||
            out.bestFireOrders != lastDescentFireOrders ||
            hasGlobalScoreShift(lastDescentScore, out.bestScore))
        {
            markAllSlotsDirty();
            return;
        }
        markScoreDeltaDirty(lastDescentScore, out.bestScore);
        for (std::size_t s = 0; s < out.bestTeam.size(); ++s)
        {
            if (out.bestTeam[s] == lastDescentTeam[s])
                continue;
            const int slot = static_cast<int>(s);
            dirtyDescentSlots[s] = 1;
            markTransitionDirty(slot, lastDescentTeam[s], out.bestTeam[s], lastDescentScore, out.bestScore);
        }
    }

    void UnifiedSearchContext::syncDirtyCoupledSlots()
    {
        dirtyCoupledSlots.assign(problem.actors().size(), 0);
        if (disableDirtyDescent || !hasLastCoupledState ||
            lastCoupledTeam.size() != out.bestTeam.size() ||
            out.bestFireOrders != lastCoupledFireOrders ||
            hasGlobalScoreShift(lastCoupledScore, out.bestScore))
        {
            markAllSlotsDirty(&dirtyCoupledSlots);
            return;
        }
        markScoreDeltaDirty(lastCoupledScore, out.bestScore, &dirtyCoupledSlots);
        for (std::size_t s = 0; s < out.bestTeam.size(); ++s)
        {
            if (out.bestTeam[s] == lastCoupledTeam[s])
                continue;
            const int slot = static_cast<int>(s);
            dirtyCoupledSlots[s] = 1;
            markTransitionDirty(slot, lastCoupledTeam[s], out.bestTeam[s],
                                lastCoupledScore, out.bestScore, &dirtyCoupledSlots);
        }
    }

    void UnifiedSearchContext::propagateDirtyVacateChains()
    {
        // Reverse-propagate along current occupancy edges so arbitrary-length augmenting vacate chains stay lossless.
        const std::size_t nActors = problem.actors().size();
        bool changed = true;
        while (changed)
        {
            changed = false;
            for (std::size_t s = 0; s < nActors; ++s)
            {
                if (dirtyVacateSlots[s] != 0)
                    continue;
                const int slotA = static_cast<int>(s);
                const auto & actorA = problem.actors()[s];
                for (const auto & c : actorA.candidates)
                {
                    if (!c.plannable)
                        continue;
                    const int occ = occupantSlotAt(c.destination, slotA);
                    if (occ >= 0 && dirtyVacateSlots[static_cast<std::size_t>(occ)] != 0)
                    {
                        dirtyVacateSlots[s] = 1;
                        changed = true;
                        break;
                    }
                    if (isMultiOrSingleUnloadBundle(c.source.bundle))
                    {
                        bool hitsDirty = false;
                        forEachUnloadTile(c, [&](TilePoint uTile) {
                            const int uOcc = occupantSlotAt(uTile, slotA);
                            if (uOcc >= 0 && dirtyVacateSlots[static_cast<std::size_t>(uOcc)] != 0)
                                hitsDirty = true;
                        });
                        if (hitsDirty)
                        {
                            dirtyVacateSlots[s] = 1;
                            changed = true;
                            break;
                        }
                    }
                }
            }
        }
    }

    void UnifiedSearchContext::markVacateDeltaDirty(
        const std::vector<int> & prevTeam, const UnifiedTeamScore & prevScore)
    {
        if (hasGlobalScoreShift(prevScore, out.bestScore))
        {
            markAllSlotsDirty(&dirtyVacateSlots);
            return;
        }
        markScoreDeltaDirty(prevScore, out.bestScore, &dirtyVacateSlots);
        for (std::size_t s = 0; s < out.bestTeam.size() && s < prevTeam.size(); ++s)
        {
            if (out.bestTeam[s] != prevTeam[s])
            {
                dirtyVacateSlots[s] = 1;
                markTransitionDirty(static_cast<int>(s), prevTeam[s], out.bestTeam[s],
                                    prevScore, out.bestScore, &dirtyVacateSlots);
            }
        }
        propagateDirtyVacateChains();
    }

    void UnifiedSearchContext::syncLosingTeamsCache()
    {
        const std::uint64_t curPrimary = evaluator.primaryStateEpoch();
        if (losingTeamsEpoch != curPrimary)
        {
            evaluatedLosingTeams.clear();
            losingTeamsEpoch = curPrimary;
        }
    }

    bool UnifiedSearchContext::isKnownLosingTeam(const std::vector<int> & team, bool * tieBreakDependentOut)
    {
        if (tieBreakDependentOut != nullptr)
        {
            *tieBreakDependentOut = false;
        }
        if (!trackLosingTeams || !out.bestScore.valid)
        {
            return false;
        }
        syncLosingTeamsCache();
        const auto it = evaluatedLosingTeams.find(team);
        if (it == evaluatedLosingTeams.end())
        {
            return false;
        }
        const auto curPrimary = out.bestScore.primaryRankingKey();
        if (it->second.primaryUpperBound < curPrimary)
        {
            return true;
        }
        if (it->second.primaryUpperBound == curPrimary &&
            it->second.tieBreakEpoch == evaluator.tieBreakStateEpoch())
        {
            if (tieBreakDependentOut != nullptr)
            {
                *tieBreakDependentOut = true;
            }
            return true;
        }
        return false;
    }

    void UnifiedSearchContext::recordLosingTeam(
        const std::vector<int> & team, std::uint64_t primaryEpoch, std::uint64_t tieBreakEpoch,
        const UnifiedTeamScore & triedScore, const UnifiedTeamScore & floorScore)
    {
        if (!trackLosingTeams || !floorScore.valid || work < replayTariff || evaluator.evalCount() >= maxEvals)
        {
            return;
        }
        syncLosingTeamsCache();
        if (losingTeamsEpoch != primaryEpoch)
        {
            return;
        }
        const auto floorPrimary = floorScore.primaryRankingKey();
        const bool hasLowerValid = triedScore.valid && triedScore.primaryRankingKey() < floorPrimary;
        const auto boundPrimary = hasLowerValid ? triedScore.primaryRankingKey() : floorPrimary;
        auto [it, inserted] = evaluatedLosingTeams.try_emplace(
            team, LosingTeamEntry{tieBreakEpoch, boundPrimary});
        if (!inserted)
        {
            if (boundPrimary < it->second.primaryUpperBound)
            {
                it->second.primaryUpperBound = boundPrimary;
                it->second.tieBreakEpoch = tieBreakEpoch;
            }
            else if (boundPrimary == it->second.primaryUpperBound)
            {
                it->second.tieBreakEpoch = tieBreakEpoch;
            }
        }
    }

    void UnifiedSearchContext::syncDirtyVacateSlots()
    {
        dirtyVacateSlots.assign(problem.actors().size(), 0);
        if (disableDirtyDescent || !hasLastVacateState ||
            lastVacateTeam.size() != out.bestTeam.size() ||
            out.bestFireOrders != lastVacateFireOrders ||
            hasGlobalScoreShift(lastVacateScore, out.bestScore))
        {
            markAllSlotsDirty(&dirtyVacateSlots);
            return;
        }
        markScoreDeltaDirty(lastVacateScore, out.bestScore, &dirtyVacateSlots);
        for (std::size_t s = 0; s < out.bestTeam.size(); ++s)
        {
            if (out.bestTeam[s] == lastVacateTeam[s])
                continue;
            const int slot = static_cast<int>(s);
            dirtyVacateSlots[s] = 1;
            markTransitionDirty(slot, lastVacateTeam[s], out.bestTeam[s],
                                lastVacateScore, out.bestScore, &dirtyVacateSlots);
        }
        propagateDirtyVacateChains();
    }

    void UnifiedSearchContext::refreshThreatCache()
    {
        if (cachedThreatVersion == econEvalVersion)
        {
            return;
        }
        cachedThreatEntries.clear();
        if (bestEconEval.valued())
        {
            for (const auto & s : bestEconEval.shots)
            {
                const int dmgSteps = std::max(0, s.hpStepsBefore - s.hpStepsAfter);
                const bool targetsUnit = s.targetKnowledge >= 0 &&
                    static_cast<std::size_t>(s.targetKnowledge) < local.units.size();
                if (dmgSteps <= 0 || !targetsUnit)
                {
                    continue;
                }
                const auto & tp = local.units[static_cast<std::size_t>(s.targetKnowledge)];
                const int ownerSlot = s.targetKnowledge < static_cast<int>(slotByKi.size())
                    ? slotByKi[static_cast<std::size_t>(s.targetKnowledge)] : -1;
                TilePoint targetTile = tp.tile;
                if (ownerSlot >= 0 && static_cast<std::size_t>(ownerSlot) < out.bestTeam.size())
                {
                    const auto & oAct = problem.actors()[static_cast<std::size_t>(ownerSlot)];
                    const int oOpt = out.bestTeam[static_cast<std::size_t>(ownerSlot)];
                    if (oOpt >= 0 && oOpt < static_cast<int>(oAct.candidates.size()))
                    {
                        targetTile = oAct.candidates[static_cast<std::size_t>(oOpt)].destination;
                    }
                }
                const int dmg = std::min(dmgSteps, UNIT_HP_STEPS);
                const MilliFunds stake = bookDamage(tp.replacementCost, dmg);
                if (stake > 0)
                {
                    cachedThreatEntries.push_back({stake, targetTile, ownerSlot});
                }
            }
            std::stable_sort(cachedThreatEntries.begin(), cachedThreatEntries.end(),
                             [](const CachedThreatEntry & a, const CachedThreatEntry & b) {
                                 return a.stake > b.stake;
                             });
        }
        cachedThreatVersion = econEvalVersion;
    }

    void UnifiedSearchContext::refreshUniqueFiringTilesCache()
    {
        if (cachedFiringTilesVersion == econEvalVersion)
        {
            return;
        }
        cachedUniqueFiringTiles.clear();
        if (bestEconEval.valued())
        {
            std::vector<std::pair<MilliFunds, TilePoint>> firingTiles;
            for (const auto & s : bestEconEval.shots)
            {
                const int dmgSteps = std::max(0, s.hpStepsBefore - s.hpStepsAfter);
                if (dmgSteps <= 0 || s.firingTile == INVALID_TILE)
                {
                    continue;
                }
                const MilliFunds stake = (s.targetKnowledge >= 0 &&
                                          static_cast<std::size_t>(s.targetKnowledge) < local.units.size())
                    ? local.units[static_cast<std::size_t>(s.targetKnowledge)].replacementCost
                    : 0;
                firingTiles.emplace_back(stake, s.firingTile);
            }
            std::stable_sort(firingTiles.begin(), firingTiles.end(),
                             [](const auto & a, const auto & b) { return a.first > b.first; });
            for (const auto & [_, ft] : firingTiles)
            {
                if (!tileInVec(cachedUniqueFiringTiles, ft))
                {
                    cachedUniqueFiringTiles.push_back(ft);
                }
            }
        }
        cachedFiringTilesVersion = econEvalVersion;
    }

    int UnifiedSearchContext::occupantSlotAt(TilePoint tile, int skipSlot) const
    {
        return teamIndex.occupantSlotAt(out.bestTeam, tile, skipSlot);
    }

    bool UnifiedSearchContext::isUnownedPropTile(TilePoint t) const
    {
        const PropertyFacts * p = propertyAt(t);
        if (p == nullptr || !p->capturable)
        {
            return false;
        }
        const Relation rel = knowledge.relation(p->ownerId);
        return p->ownerId != knowledge.observerId() && rel != Relation::Allied;
    }

    bool UnifiedSearchContext::breakthroughDepsMetBest(int skipSlot, const MasterCandidate & c) const
    {
        if (teamIndex.breakthroughDepsMet(skipSlot, c))
        {
            return true;
        }
        for (const std::int32_t reqId : c.requiredKilledEnemyIds)
        {
            const int tKi = teamIndex.findKiByEngineId(reqId);
            std::int64_t dmg = 0;
            if (tKi >= 0 && tKi < static_cast<int>(teamIndex.teamNonCyclicDmgByKi.size()))
            {
                dmg = teamIndex.teamNonCyclicDmgByKi[static_cast<std::size_t>(tKi)];
            }
            else if (const auto it = teamIndex.extraNonCyclicDmgByEngineId.find(reqId);
                     it != teamIndex.extraNonCyclicDmgByEngineId.end())
            {
                dmg = it->second;
            }
            const bool skipShootsReq = skipSlot >= 0 &&
                skipSlot < static_cast<int>(teamIndex.slotTargetEngineId.size()) &&
                teamIndex.slotTargetEngineId[static_cast<std::size_t>(skipSlot)] == reqId;
            if (skipShootsReq && teamIndex.slotSelfReq[static_cast<std::size_t>(skipSlot)] == 0)
            {
                dmg -= teamIndex.slotFireDmg[static_cast<std::size_t>(skipSlot)];
            }
            const std::int32_t hp = (tKi >= 0 && tKi < static_cast<int>(teamIndex.targetHpByKi.size()))
                ? teamIndex.targetHpByKi[static_cast<std::size_t>(tKi)]
                : targetHpStepsFor(reqId);
            if (dmg >= hp)
            {
                continue;
            }
            if (!skipShootsReq && tKi >= 0)
            {
                if (const auto it = bestEconEval.enemyAfterOwn.find(tKi);
                    it != bestEconEval.enemyAfterOwn.end() && it->second <= 0.0)
                {
                    continue;
                }
            }
            return false;
        }
        return true;
    }

    bool UnifiedSearchContext::isProtectedPartialCapperAt(const MasterActor & member, TilePoint targetTile) const
    {
        const int slot = member.canonicalSlot;
        if (slot < 0 || static_cast<std::size_t>(slot) >= partialCapStayOptBySlot.size())
        {
            return false;
        }
        const int stayCapOpt = partialCapStayOptBySlot[static_cast<std::size_t>(slot)];
        if (stayCapOpt == NO_CANDIDATE || partialCapOriginBySlot[static_cast<std::size_t>(slot)] != targetTile)
        {
            return false;
        }
        if (bestEconEval.valued() && slot < static_cast<int>(out.bestTeam.size()) &&
            out.bestTeam[static_cast<std::size_t>(slot)] == stayCapOpt)
        {
            for (const auto & ae : bestEconEval.actors)
            {
                if (ae.actorSlot == slot)
                {
                    return ae.stepsAfterReply > 0;
                }
            }
        }
        return stayCaptureSurvivesE0(
            member.candidates[static_cast<std::size_t>(stayCapOpt)], &teamIndex, slot);
    }

    bool UnifiedSearchContext::isDisallowedPartialCapAbandonAt(const MasterActor & member, const MasterCandidate & c) const
    {
        if (!isProtectedPartialCapperAt(member, c.origin))
        {
            return false;
        }
        return isInPlaceWaitCandidate(c);
    }

    bool UnifiedSearchContext::polishSingleSlotVariant(
        int slot, int opt, const std::vector<CombatFireOrder> & orders)
    {
        if (work < replayTariff)
        {
            return false;
        }
        trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
        trialBuf[static_cast<std::size_t>(slot)] = opt;
        if (!allowedByPrior(trialBuf))
        {
            return false;
        }
        ReplyPassEvaluation econEval;
        const auto score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval, orders);
        if (score.strictlyBetterThan(out.bestScore))
        {
            evaluator.commitLastEvalTransportTargets();
            setBestTeam(trialBuf);
            out.bestScore = score;
            setBestEconEval(std::move(econEval));
            if (!orders.empty() || !out.bestFireOrders.empty())
            {
                out.bestFireOrders = orders;
            }
            return true;
        }
        return false;
    }

    void UnifiedSearchContext::initializeBaselineAndSeeds()
    {
        out.bestTeam.assign(startingTeam.begin(), startingTeam.end());
        out.baselineScore = evaluator.evaluate(startingTeam, nullptr, &bestEconEval, {}, false);
        evaluator.commitLastEvalTransportTargets();
        out.bestScore = out.baselineScore;
        out.winningSeedKind = SeedKind::StartingTeam;
        out.winningSeed = seedKindName(out.winningSeedKind);
        if (out.baselineScore.valid)
        {
            std::vector<int> sanitizedStart = out.bestTeam;
            bool sanitizedAny = false;
            for (const auto & act : problem.actors())
            {
                const int s = act.canonicalSlot;
                if (s < 0 || static_cast<std::size_t>(s) >= sanitizedStart.size() ||
                    static_cast<std::size_t>(s) >= staticProtectedPartialCapSlots.size() ||
                    staticProtectedPartialCapSlots[static_cast<std::size_t>(s)] == 0 ||
                    !unifiedCanChangeSlot(problem, act))
                {
                    continue;
                }
                const int ch = sanitizedStart[static_cast<std::size_t>(s)];
                if (ch < 0 || ch >= static_cast<int>(act.candidates.size()))
                {
                    continue;
                }
                const auto & chCand = act.candidates[static_cast<std::size_t>(ch)];
                if (isStaticPartialCapAbandon(act, chCand))
                {
                    const int stayCapOpt = findStayCaptureCandidate(act);
                    if (stayCapOpt != NO_CANDIDATE)
                    {
                        sanitizedStart[static_cast<std::size_t>(s)] = stayCapOpt;
                        sanitizedAny = true;
                    }
                }
            }
            for (const int svcSlot : supportServiceActors)
            {
                const auto & svcAct = problem.actors()[static_cast<std::size_t>(svcSlot)];
                if (!unifiedCanChangeSlot(problem, svcAct) ||
                    isSupportServiceCandidateLegal(sanitizedStart, svcSlot))
                {
                    continue;
                }
                const int ch = sanitizedStart[static_cast<std::size_t>(svcSlot)];
                if (ch < 0 || ch >= static_cast<int>(svcAct.candidates.size()))
                {
                    continue;
                }
                const TilePoint curDest = svcAct.candidates[static_cast<std::size_t>(ch)].destination;
                int fallbackOpt = NO_CANDIDATE;
                for (int opt = 0; opt < static_cast<int>(svcAct.candidates.size()); ++opt)
                {
                    const auto & c = svcAct.candidates[static_cast<std::size_t>(opt)];
                    if (c.plannable && c.actionKind == PlanBundleKind::Wait && c.destination == curDest)
                    {
                        fallbackOpt = opt;
                        break;
                    }
                }
                if (fallbackOpt == NO_CANDIDATE)
                {
                    const int originWait = findInPlaceWaitCandidate(svcAct);
                    if (originWait != NO_CANDIDATE &&
                        !openRefinementDestinationTaken(
                            problem, sanitizedStart, svcSlot,
                            svcAct.candidates[static_cast<std::size_t>(originWait)].destination))
                    {
                        fallbackOpt = originWait;
                    }
                }
                if (fallbackOpt != NO_CANDIDATE)
                {
                    sanitizedStart[static_cast<std::size_t>(svcSlot)] = fallbackOpt;
                    sanitizedAny = true;
                }
            }
            if (sanitizedAny)
            {
                ReplyPassEvaluation sanEval;
                const auto sanScore = evaluator.evaluate(sanitizedStart, nullptr, &sanEval, {}, false);
                evaluator.commitLastEvalTransportTargets();
                out.bestTeam = std::move(sanitizedStart);
                out.bestScore = sanScore;
                bestEconEval = std::move(sanEval);
                out.improved = true;
                out.winningSeedKind = SeedKind::StartingTeamSanitized;
                out.winningSeed = seedKindName(out.winningSeedKind);
            }
        }
        {
            const auto startOrders = evaluator.buildDefaultFireOrders(out.bestTeam);
            if (!startOrders.empty())
            {
                ReplyPassEvaluation orderedEval;
                const auto orderedScore = evaluator.evaluate(
                    out.bestTeam, out.bestScore.valid ? &out.bestScore : nullptr, &orderedEval, startOrders);
                if (orderedScore.strictlyBetterThan(out.bestScore))
                {
                    evaluator.commitLastEvalTransportTargets();
                    out.bestScore = orderedScore;
                    bestEconEval = std::move(orderedEval);
                    out.bestFireOrders = startOrders;
                }
            }
        }

        std::vector<SeedEntry> seedEntries;
        seedEntries.reserve(UNIFIED_INITIAL_SEED_COUNT);
        const auto addSeedEntry = [&](std::vector<int> candidate, SeedKind kind) {
            if (candidate == out.bestTeam || !allowedByPrior(candidate))
            {
                return;
            }
            seedEntries.push_back({std::move(candidate), kind});
        };
        addSeedEntry(
            buildSafeStockAndClearFactoriesSeed(problem, knowledge, properties, startingTeam, stockProposed, evaluator),
            SeedKind::SafeStockClearFactories);
        addSeedEntry(
            buildDirectUnifiedSeed(problem, knowledge, properties, startingTeam, evaluator),
            SeedKind::DirectUnified);

        if (!unownedStrategicProps.empty())
        {
            std::vector<int> facSeed = buildAllWaitSeed(problem, startingTeam);
            if (facSeed.size() == problem.actors().size())
            {
                assignProtectedPartialCaptures(problem, knowledge, properties, facSeed);
                vacateBlockedCapturableTiles(problem, knowledge, properties, friendlyFactories, evaluator, facSeed);
                std::vector<TilePoint> claimedStrat;
                for (const auto & member : problem.actors())
                {
                    const int slot = member.canonicalSlot;
                    if (!unifiedCanChangeSlot(problem, member) || member.stockRow == NO_STOCK_ROW)
                    {
                        continue;
                    }
                    const auto & curC = member.candidates[static_cast<std::size_t>(facSeed[static_cast<std::size_t>(slot)])];
                    if (curC.capture.has_value())
                    {
                        if (tileInVec(unownedStrategicProps, curC.destination))
                        {
                            claimedStrat.push_back(curC.destination);
                        }
                        continue;
                    }
                    const int ki = member.knowledgeUnitIndex;
                    int bestHighCap = NO_CANDIDATE;
                    auto bestHighRank = captureSeedRank(member.candidates.front(), properties, knowledge);
                    for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                    {
                        const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                        const bool isLaunch = isMissileLaunchBundle(c.source.bundle);
                        if (!c.plannable || (!c.capture.has_value() && !isLaunch) ||
                            openRefinementDestinationTaken(problem, facSeed, slot, c.destination))
                        {
                            continue;
                        }
                        const bool isSafe = !c.source.replyFacts || !c.source.replyFacts->tile ||
                            c.source.replyFacts->tile->shooters.empty();
                        const bool isReady = (c.capture.has_value() && c.capture->turnsUntilOwned <= 0) || isLaunch;
                        const bool isHighSite = tileInVec(unownedStrategicProps, c.destination) || isEnemyHqTile(c.destination);
                        if (!isReady && (!isHighSite || !isSafe))
                        {
                            continue;
                        }
                        const auto rk = captureSeedRank(c, properties, knowledge);
                        if (bestHighCap == NO_CANDIDATE || rk > bestHighRank)
                        {
                            bestHighCap = opt;
                            bestHighRank = rk;
                        }
                    }
                    if (bestHighCap != NO_CANDIDATE)
                    {
                        facSeed[static_cast<std::size_t>(slot)] = bestHighCap;
                        const TilePoint dTile = member.candidates[static_cast<std::size_t>(bestHighCap)].destination;
                        if (tileInVec(unownedStrategicProps, dTile))
                        {
                            claimedStrat.push_back(dTile);
                        }
                        continue;
                    }
                    TilePoint bestStrat = INVALID_TILE;
                    int bestOrigSt = UNIFIED_UNREACHABLE_COST;
                    for (const TilePoint sp : unownedStrategicProps)
                    {
                        if (tileInVec(claimedStrat, sp))
                        {
                            continue;
                        }
                        const int st = turnSteppedState(ki, curC.origin, sp, false);
                        if (st < bestOrigSt)
                        {
                            bestOrigSt = st;
                            bestStrat = sp;
                        }
                    }
                    if (bestStrat == INVALID_TILE)
                    {
                        for (const TilePoint sp : unownedStrategicProps)
                        {
                            const int st = turnSteppedState(ki, curC.origin, sp, false);
                            if (st < bestOrigSt)
                            {
                                bestOrigSt = st;
                                bestStrat = sp;
                            }
                        }
                    }
                    int bestStep = NO_CANDIDATE;
                    int bestStepSt = bestOrigSt;
                    for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                    {
                        const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                        if (!c.plannable || c.targetUnitId != NO_UNIT ||
                            openRefinementDestinationTaken(problem, facSeed, slot, c.destination))
                        {
                            continue;
                        }
                        const bool isSafe = !c.source.replyFacts || !c.source.replyFacts->tile ||
                            c.source.replyFacts->tile->shooters.empty();
                        if (!isSafe)
                        {
                            continue;
                        }
                        if (bestStrat != INVALID_TILE)
                        {
                            const int st = turnSteppedState(ki, c.destination, bestStrat, false);
                            if (st < bestStepSt)
                            {
                                bestStepSt = st;
                                bestStep = opt;
                            }
                        }
                    }
                    if (bestStep == NO_CANDIDATE)
                    {
                        int bestAnyCap = NO_CANDIDATE;
                        auto bestAnyRank = captureSeedRank(member.candidates.front(), properties, knowledge);
                        for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                        {
                            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                            if (!c.plannable || !c.capture.has_value() ||
                                openRefinementDestinationTaken(problem, facSeed, slot, c.destination))
                            {
                                continue;
                            }
                            const bool isSafe = !c.source.replyFacts || !c.source.replyFacts->tile ||
                                c.source.replyFacts->tile->shooters.empty();
                            if (!isSafe)
                            {
                                continue;
                            }
                            const auto rk = captureSeedRank(c, properties, knowledge);
                            if (bestAnyCap == NO_CANDIDATE || rk > bestAnyRank)
                            {
                                bestAnyCap = opt;
                                bestAnyRank = rk;
                            }
                        }
                        bestStep = bestAnyCap;
                    }
                    if (bestStep == NO_CANDIDATE && !stockProposed.empty())
                    {
                        const int spOpt = stockProposed[static_cast<std::size_t>(slot)];
                        const auto & spC = member.candidates[static_cast<std::size_t>(spOpt)];
                        if (spC.plannable && !openRefinementDestinationTaken(problem, facSeed, slot, spC.destination))
                        {
                            bestStep = spOpt;
                        }
                    }
                    if (bestStep != NO_CANDIDATE)
                    {
                        facSeed[static_cast<std::size_t>(slot)] = bestStep;
                    }
                }
                addSeedEntry(std::move(facSeed), SeedKind::FactoryPriority);
            }
        }
        addSeedEntry(buildCleanStockSeed(problem, startingTeam, stockProposed), SeedKind::CleanStockAndWait);
        addSeedEntry(buildAllWaitSeed(problem, startingTeam), SeedKind::AllWait);

        if (canParallelBatch(seedEntries.size()))
        {
            std::vector<std::vector<int>> seedTeamVecs;
            seedTeamVecs.reserve(seedEntries.size());
            for (const auto & se : seedEntries)
            {
                if (se.team != out.bestTeam)
                    seedTeamVecs.push_back(se.team);
            }
            evaluator.prewarmSeedOpenSiteValues(seedTeamVecs, searchThreads);
            const UnifiedTeamScore batchFloor = out.bestScore;
            const UnifiedTeamScore * batchFloorPtr = batchFloor.valid ? &batchFloor : nullptr;
            std::int64_t batchStartWork = work;
            const std::uint64_t seedBatchPrimaryEpoch = evaluator.primaryStateEpoch();
            const std::uint64_t seedBatchTieBreakEpoch = evaluator.tieBreakStateEpoch();
            evaluateBatchOnPool(seedEntries.size(), batchFloorPtr, batchStartWork,
                                [&](std::vector<int> & wTrial, std::size_t idx) {
                                    wTrial = seedEntries[idx].team;
                                });
            for (std::size_t i = 0; i < seedEntries.size(); ++i)
            {
                if (seedEntries[i].team == out.bestTeam)
                {
                    continue;
                }
                ReplyPassEvaluation econEval;
                bool usedWorker = false;
                const UnifiedTeamScore * curFloor = out.bestScore.valid ? &out.bestScore : nullptr;
                const auto score = (evaluator.primaryStateEpoch() == seedBatchPrimaryEpoch)
                    ? resolveBatchItem(
                          batchResults[i], seedEntries[i].team, curFloor, batchFloorPtr, batchStartWork, econEval,
                          &usedWorker, evaluator.tieBreakStateEpoch() != seedBatchTieBreakEpoch)
                    : evaluator.evaluate(seedEntries[i].team, curFloor, &econEval);
                if (score.strictlyBetterThan(out.bestScore))
                {
                    if (usedWorker)
                    {
                        evaluator.commitWorkerTransportTargets(batchResults[i]);
                    }
                    else
                    {
                        evaluator.commitLastEvalTransportTargets();
                    }
                    out.bestTeam = std::move(seedEntries[i].team);
                    out.bestScore = score;
                    bestEconEval = std::move(econEval);
                    out.winningSeedKind = seedEntries[i].kind;
                    out.winningSeed = seedKindName(out.winningSeedKind);
                }
            }
        }
        else
        {
            for (auto & se : seedEntries)
            {
                if (se.team == out.bestTeam)
                {
                    continue;
                }
                ReplyPassEvaluation econEval;
                const auto score = evaluator.evaluate(
                    se.team, out.bestScore.valid ? &out.bestScore : nullptr, &econEval);
                if (score.strictlyBetterThan(out.bestScore))
                {
                    evaluator.commitLastEvalTransportTargets();
                    out.bestTeam = std::move(se.team);
                    out.bestScore = score;
                    bestEconEval = std::move(econEval);
                    out.winningSeedKind = se.kind;
                    out.winningSeed = seedKindName(out.winningSeedKind);
                }
            }
        }

        if (!out.bestScore.valid)
        {
            return;
        }
        if (out.winningSeedKind != SeedKind::StartingTeam && out.winningSeedKind != SeedKind::AllWait)
        {
            evaluator.refreshStockBaseline(bestEconEval);
            ReplyPassEvaluation refreshedEval;
            const auto refreshedScore = evaluator.evaluate(out.bestTeam, nullptr, &refreshedEval, out.bestFireOrders, false);
            if (refreshedScore.valid)
            {
                evaluator.commitLastEvalTransportTargets();
                out.bestScore = refreshedScore;
                bestEconEval = std::move(refreshedEval);
            }
        }

        order.reserve(problem.actors().size());
        for (const auto & member : problem.actors())
        {
            if (unifiedCanChangeSlot(problem, member))
            {
                order.push_back(member.canonicalSlot);
            }
        }
        for (const int slot : order)
        {
            const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
            const int ki = member.knowledgeUnitIndex;
            const MilliFunds cost = (ki >= 0 && ki < static_cast<int>(local.units.size()))
                ? local.units[static_cast<std::size_t>(ki)].replacementCost : 0;
            const bool armed = ki >= 0 && ki < static_cast<int>(knowledge.units().size())
                ? knowledge.units()[static_cast<std::size_t>(ki)].hasWeapons
                : true;
            const int unarmedOrder = armed ? 0 : 1;
            MilliFunds bestPosFireEcon = 0;
            for (const MasterCandidate & c : member.candidates)
            {
                if (c.plannable && c.targetUnitId != NO_UNIT && c.immediateValue.economicValue > bestPosFireEcon)
                {
                    bestPosFireEcon = c.immediateValue.economicValue;
                }
            }
            const int curOpt = out.bestTeam[static_cast<std::size_t>(slot)];
            const bool onFactory = curOpt >= 0 && curOpt < static_cast<int>(member.candidates.size()) &&
                isFriendlyFactoryTile(member.candidates[static_cast<std::size_t>(curOpt)].origin);
            if (onFactory)
            {
                prioBySlot[static_cast<std::size_t>(slot)] =
                    SlotPrioKey{FACTORY_BLOCKER_PRIORITY_TIER, -bestPosFireEcon, unarmedOrder, -cost};
                continue;
            }
            if (bestPosFireEcon > 0)
            {
                prioBySlot[static_cast<std::size_t>(slot)] =
                    SlotPrioKey{POSITIVE_FIRE_PRIORITY_TIER, -bestPosFireEcon, unarmedOrder, -cost};
                continue;
            }
            if (member.stockRow != NO_STOCK_ROW)
            {
                const bool canCaptureNow = std::ranges::any_of(member.candidates, [&](const MasterCandidate & c) {
                    return c.plannable && c.capture.has_value() &&
                           !openRefinementDestinationTaken(problem, out.bestTeam, slot, c.destination);
                });
                prioBySlot[static_cast<std::size_t>(slot)] =
                    SlotPrioKey{canCaptureNow ? ACTIVE_CAPPER_PRIORITY_TIER : SURPLUS_CAPPER_PRIORITY_TIER,
                                0, unarmedOrder, -cost};
                continue;
            }
            const bool exposedNow = curOpt >= 0 && curOpt < static_cast<int>(member.candidates.size()) &&
                ((member.candidates[static_cast<std::size_t>(curOpt)].source.replyFacts &&
                  member.candidates[static_cast<std::size_t>(curOpt)].source.replyFacts->tile &&
                  !member.candidates[static_cast<std::size_t>(curOpt)].source.replyFacts->tile->shooters.empty()) ||
                 isActiveHazardTile(member.candidates[static_cast<std::size_t>(curOpt)].destination));
            prioBySlot[static_cast<std::size_t>(slot)] =
                SlotPrioKey{exposedNow ? EXPOSED_COMBAT_PRIORITY_TIER : SAFE_COMBAT_PRIORITY_TIER,
                            0, unarmedOrder, -cost};
        }
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
            return prioBySlot[static_cast<std::size_t>(a)] < prioBySlot[static_cast<std::size_t>(b)];
        });

        // Govern search purely by live work budget and convergence (zero actor-count cliff at 50 actors).
        maxEvals = std::numeric_limits<int>::max();
        const std::int64_t seedEvals = std::max(1, evaluator.evalCount());
        const std::int64_t perEvalWork = std::max<std::int64_t>(replayTariff, (workBeforeSeeds - work) / seedEvals);
        const std::int64_t pairWorkReserve = std::min(
            work / UNIFIED_WORK_RESERVE_DIVISOR, perEvalWork * UNIFIED_PAIR_PASS_EVAL_RESERVE);
        sweepWorkFloor = replayTariff + pairWorkReserve;

        teamIndex.syncTeam(out.bestTeam);
        trialBuf.resize(out.bestTeam.size());

        for (const auto & member : problem.actors())
        {
            const int slot = member.canonicalSlot;
            const int ki = member.knowledgeUnitIndex;
            if (slot < 0 || static_cast<std::size_t>(slot) >= partialCapStayOptBySlot.size() ||
                member.stockRow == NO_STOCK_ROW || ki < 0 ||
                static_cast<std::size_t>(ki) >= knowledge.units().size() ||
                knowledge.units()[static_cast<std::size_t>(ki)].capturePoints <= 0)
            {
                continue;
            }
            const int stayCapOpt = findStayCaptureCandidate(member);
            if (stayCapOpt == NO_CANDIDATE)
            {
                continue;
            }
            const TilePoint originTile = member.candidates[static_cast<std::size_t>(stayCapOpt)].origin;
            if (!isUnownedPropTile(originTile))
            {
                continue;
            }
            partialCapStayOptBySlot[static_cast<std::size_t>(slot)] = stayCapOpt;
            partialCapOriginBySlot[static_cast<std::size_t>(slot)] = originTile;
        }
    }

    namespace
    {
        constexpr double SEARCH_PROFILE_NS_TO_MS = 1'000'000.0;
        constexpr int SEARCH_PROFILE_MS_PREC = 3;

        template <typename Fn>
        void runProfiledSearchPass(
            QFile & profile, const std::int64_t & work, const UnifiedTeamEvaluator & evaluator,
            const char * name, Fn && run)
        {
            if (!profile.isOpen())
            {
                run();
                return;
            }
            const auto beforeWork = work;
            const int beforeEvals = evaluator.evalCount();
            const int beforePruned = evaluator.prunedCount();
            QElapsedTimer timer;
            timer.start();
            run();
            const double ms = timer.nsecsElapsed() / SEARCH_PROFILE_NS_TO_MS;
            const QByteArray line = QByteArray(name) + " ms=" + QByteArray::number(ms, 'f', SEARCH_PROFILE_MS_PREC) +
                " evals=" + QByteArray::number(evaluator.evalCount() - beforeEvals) +
                " pruned=" + QByteArray::number(evaluator.prunedCount() - beforePruned) +
                " work_before=" + QByteArray::number(beforeWork) +
                " work_after=" + QByteArray::number(work) + '\n';
            if (profile.write(line) != line.size() || !profile.flush())
            {
                qWarning().noquote() << "Unified search profile" << profile.fileName() << profile.errorString();
                profile.close();
            }
        }

        void runOptimizeUnifiedTeamPasses(
            const MasterAssignmentProblem & problem,
            std::int64_t & work,
            std::int64_t replayTariff,
            UnifiedTeamEvaluator & evaluator,
            UnifiedSearchContext & ctx,
            UnifiedTeamSearchResult & out)
        {
            QFile profile(qEnvironmentVariable("COW_UNIFIED_SEARCH_PROFILE"));
            if (!profile.fileName().isEmpty() && !profile.open(QIODevice::WriteOnly | QIODevice::Append))
                qWarning().noquote() << "Unified search profile" << profile.fileName() << profile.errorString();
            if (profile.isOpen())
            {
                const QByteArray hdr = "search_start actors=" + QByteArray::number(problem.actors().size()) + '\n';
                if (profile.write(hdr) != hdr.size() || !profile.flush())
                    profile.close();
            }
            const auto pass = [&](const char * name, auto && run) {
                runProfiledSearchPass(profile, work, evaluator, name, run);
            };

            pass("seeds", [&] { ctx.initializeBaselineAndSeeds(); });
            if (!out.bestScore.valid)
                return;

            pass("descent", [&] { ctx.runCoordinateDescent(true); });
            pass("unowned_property_vacate", [&] { ctx.runUnownedPropertyBlockerVacatePass(); });
            pass("general_vacate_with_followup_descent", [&] {
                if (ctx.runGeneralVacateAndCyclePass() > 0 && work >= replayTariff)
                    ctx.runCoordinateDescent(false);
            });
            pass("enemy_factory_refill", [&] { ctx.runEnemyFactoryRefillPass(); });
            pass("transport_chain", [&] { ctx.runTransportChainPass(); });
            pass("resupply_rendezvous", [&] { ctx.runResupplyRendezvousPass(); });
            pass("embark_vacate_dock", [&] { ctx.runEmbarkVacateDockPass(); });
            pass("capture_helper", [&] { ctx.runOpenCaptureHelperPass(); });
            pass("retreat_and_plug_swap", [&] { ctx.runE0RetreatAndPlugSwapPass(); });
            pass("fire_handoff", [&] { ctx.runFireHandoffPass(); });
            pass("focus_fire_wave", [&] { ctx.runFocusFireWavePass(); });
            pass("wallbreak", [&] { ctx.runWallbreakPass(); });
            if (out.pairImprovements == 0 && work >= replayTariff)
            {
                pass("coupled_component_escape_with_followup_descent", [&] {
                    if (ctx.runCoupledComponentEscapePass() > 0 && work >= replayTariff)
                        ctx.runCoordinateDescent(false);
                });
            }
            SearchPhaseProfile convergenceProfile;
            if (profile.isOpen())
            {
                convergenceProfile = [&](const char * name, const std::function<void()> & run) {
                    if (profile.isOpen())
                    {
                        const QByteArray hdr = QByteArray("post_pair_phase_start phase=") + name + '\n';
                        if (profile.write(hdr) != hdr.size() || !profile.flush())
                            profile.close();
                    }
                    pass(name, run);
                };
            }
            pass("post_pair_convergence_and_polish_inclusive", [&] {
                ctx.runPostPairConvergenceAndPolish(convergenceProfile ? &convergenceProfile : nullptr);
            });
        }

        QByteArray formatSweepArcsJson(const std::vector<TileSweepForwardArc> & arcs)
        {
            QByteArray out = "[";
            for (std::size_t i = 0; i < arcs.size(); ++i)
            {
                if (i > 0)
                    out += ",";
                out += "[" + QByteArray::number(arcs[i].attackerKi) + "," +
                    QByteArray::number(arcs[i].targetKi) + "," +
                    QByteArray::number(arcs[i].turn) + "," +
                    QByteArray::number(static_cast<qint64>(arcs[i].value)) + "]";
            }
            out += "]";
            return out;
        }

        QByteArray formatSweepE0ShotsJson(const std::vector<TileSweepE0Shot> & shots)
        {
            QByteArray out = "[";
            for (std::size_t i = 0; i < shots.size(); ++i)
            {
                if (i > 0)
                    out += ",";
                out += "{\"s\":" + QByteArray::number(shots[i].shooterKi) +
                    ",\"t\":" + QByteArray::number(shots[i].targetKi) +
                    ",\"xy\":[" + QByteArray::number(shots[i].firingTile.x) + "," +
                    QByteArray::number(shots[i].firingTile.y) + "]" +
                    ",\"hb\":" + QByteArray::number(shots[i].hpBefore) +
                    ",\"ha\":" + QByteArray::number(shots[i].hpAfter) +
                    ",\"tc\":" + QByteArray::number(static_cast<qint64>(shots[i].targetCapital)) +
                    ",\"cc\":" + QByteArray::number(static_cast<qint64>(shots[i].counterCapital)) +
                    ",\"d\":" + QByteArray(shots[i].deterred ? "1" : "0") + "}";
            }
            out += "]";
            return out;
        }

        QByteArray formatSweepVacStrikesJson(const std::vector<TileSweepVacStrike> & strikes)
        {
            QByteArray out = "[";
            for (std::size_t i = 0; i < strikes.size(); ++i)
            {
                if (i > 0)
                    out += ",";
                out += "{\"a\":" + QByteArray::number(strikes[i].attackerKi) +
                    ",\"xy\":[" + QByteArray::number(strikes[i].firingTile.x) + "," +
                    QByteArray::number(strikes[i].firingTile.y) + "]" +
                    ",\"g\":" + QByteArray::number(static_cast<qint64>(strikes[i].netGain)) +
                    ",\"d\":" + QByteArray(strikes[i].deterred ? "1" : "0") + "}";
            }
            out += "]";
            return out;
        }

        QByteArray formatSweepIntListJson(const std::vector<int> & vals)
        {
            QByteArray out = "[";
            for (std::size_t i = 0; i < vals.size(); ++i)
            {
                if (i > 0)
                    out += ",";
                out += QByteArray::number(vals[i]);
            }
            out += "]";
            return out;
        }

        // Single-threaded post-search diagnostic sweep gated on COW_TILE_SWEEP_DUMP.
        void runTileSweepDumpIfEnabled(
            const MasterAssignmentProblem & problem,
            const BattlefieldKnowledge & knowledge,
            std::int64_t & work,
            UnifiedTeamEvaluator & evaluator,
            const UnifiedTeamSearchResult & out)
        {
            const QString sweepPath = qEnvironmentVariable("COW_TILE_SWEEP_DUMP");
            if (sweepPath.isEmpty() || out.bestTeam.empty())
                return;
            static int s_sweepSeq = 0;
            const int curSeq = ++s_sweepSeq;
            const std::int64_t savedWork = work;
            QFile sf(sweepPath);
            if (!sf.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
                return;

            const auto & ku = knowledge.units();
            QByteArray hdr = "{\"type\":\"plan\",\"seq\":" + QByteArray::number(curSeq) +
                ",\"observer\":" + QByteArray::number(knowledge.observerId()) + ",\"units\":[";
            for (std::size_t i = 0; i < ku.size(); ++i)
            {
                if (i > 0)
                    hdr += ",";
                hdr += "{\"ki\":" + QByteArray::number(static_cast<int>(i)) +
                    ",\"id\":\"" + ku[i].unitId.toUtf8() + "\"" +
                    ",\"owner\":" + QByteArray::number(ku[i].ownerId) +
                    ",\"x\":" + QByteArray::number(ku[i].x) +
                    ",\"y\":" + QByteArray::number(ku[i].y) +
                    ",\"hp\":" + QByteArray::number(ku[i].hpRounded) +
                    ",\"val\":" + QByteArray::number(ku[i].unitValue) + "}";
            }
            hdr += "]}\n";
            sf.write(hdr);

            TileSweepForwardCapture capture;
            setTileSweepForwardCapture(&capture);
            std::vector<int> trial = out.bestTeam;
            const auto & actors = problem.actors();
            for (std::size_t ai = 0; ai < actors.size() && ai < trial.size(); ++ai)
            {
                const auto & actor = actors[ai];
                const int chosenCand = out.bestTeam[ai];
                const QByteArray unitType = (actor.knowledgeUnitIndex >= 0 &&
                    static_cast<std::size_t>(actor.knowledgeUnitIndex) < ku.size())
                    ? ku[static_cast<std::size_t>(actor.knowledgeUnitIndex)].unitId.toUtf8()
                    : QByteArray("?");
                for (int ci = 0; ci < static_cast<int>(actor.candidates.size()); ++ci)
                {
                    const auto & cand = actor.candidates[static_cast<std::size_t>(ci)];
                    trial[ai] = ci;
                    work = UNIFIED_FULL_SEARCH_WORK_BUDGET;
                    capture = TileSweepForwardCapture{};
                    const UnifiedTeamScore sc = evaluator.evaluate(
                        trial, nullptr, nullptr, out.bestFireOrders, out.bestFireOrders.empty());
                    if (!sc.valid)
                        continue;
                    const MilliFunds stockOnly = sc.ledger.postReplyPropertyAndStrategicPhi + sc.ownCaptureRisk;
                    QByteArray line = "{\"type\":\"cand\",\"seq\":" + QByteArray::number(curSeq) +
                        ",\"actor\":" + QByteArray::number(static_cast<int>(ai)) +
                        ",\"ki\":" + QByteArray::number(actor.knowledgeUnitIndex) +
                        ",\"uid\":" + QByteArray::number(actor.engineUnitId) +
                        ",\"unit\":\"" + unitType + "\"" +
                        ",\"from\":[" + QByteArray::number(cand.origin.x) + "," + QByteArray::number(cand.origin.y) + "]" +
                        ",\"ci\":" + QByteArray::number(ci) +
                        ",\"chosen\":" + QByteArray(ci == chosenCand ? "1" : "0") +
                        ",\"to\":[" + QByteArray::number(cand.destination.x) + "," + QByteArray::number(cand.destination.y) + "]" +
                        ",\"kind\":" + QByteArray::number(static_cast<int>(cand.actionKind)) +
                        ",\"tgt\":[" + QByteArray::number(cand.target.x) + "," + QByteArray::number(cand.target.y) + "]" +
                        ",\"tc\":" + QByteArray::number(static_cast<int>(std::get<0>(sc.worstHqRank))) +
                        ",\"pace\":" + QByteArray::number(std::get<1>(sc.worstHqRank)) +
                        ",\"abCap\":" + QByteArray::number(sc.abandonedCapturePoints) +
                        ",\"worst\":" + QByteArray::number(static_cast<qint64>(sc.worstEconomicValue)) +
                        ",\"mat\":" + QByteArray::number(static_cast<qint64>(sc.ledger.realizedMaterial)) +
                        ",\"ourF1\":" + QByteArray::number(static_cast<qint64>(capture.ourF1)) +
                        ",\"oppF1\":" + QByteArray::number(static_cast<qint64>(capture.oppF1)) +
                        ",\"dOurs2\":" + QByteArray::number(static_cast<qint64>(capture.dOurs2)) +
                        ",\"dOpps2\":" + QByteArray::number(static_cast<qint64>(capture.dOpps2)) +
                        ",\"fwd\":" + QByteArray::number(static_cast<qint64>(sc.ledger.forwardCombatPhi)) +
                        ",\"stock\":" + QByteArray::number(static_cast<qint64>(stockOnly)) +
                        ",\"stratRisk\":" + QByteArray::number(static_cast<qint64>(sc.ownCaptureRisk)) +
                        ",\"openSites\":" + QByteArray::number(static_cast<qint64>(sc.ledger.productionOpenSitePhi)) +
                        ",\"repFuel\":" + QByteArray::number(static_cast<qint64>(sc.ledger.repairAndFuelPhi)) +
                        ",\"tr\":" + QByteArray::number(static_cast<qint64>(sc.ledger.transportMarginalPhi)) +
                        ",\"geo\":" + QByteArray::number(static_cast<qint64>(sc.geodesicProgress)) +
                        ",\"pol\":" + QByteArray::number(static_cast<int>(sc.bindingPolicy)) +
                        ",\"bTgt\":" + QByteArray::number(sc.bindingTargetUnit) +
                        ",\"ourArcs\":" + formatSweepArcsJson(capture.ourArcs) +
                        ",\"oppArcs\":" + formatSweepArcsJson(capture.oppArcs) +
                        ",\"e0Shots\":" + formatSweepE0ShotsJson(capture.e0Shots) +
                        ",\"vacStrikes\":" + formatSweepVacStrikesJson(capture.vacStrikes) +
                        ",\"f1Det\":" + formatSweepIntListJson(capture.f1DeterredShooters) +
                        ",\"det\":" + formatSweepIntListJson(capture.deterredShooters) + "}\n";
                    sf.write(line);
                }
                trial[ai] = chosenCand;
            }
            setTileSweepForwardCapture(nullptr);
            sf.flush();
            work = savedWork;
        }

        TilePoint parseAuditTile(const QJsonValue & val)
        {
            if (!val.isArray())
                return INVALID_TILE;
            const QJsonArray arr = val.toArray();
            if (arr.size() != 2)
                return INVALID_TILE;
            return TilePoint{arr[0].toInt(-1), arr[1].toInt(-1)};
        }

        QJsonArray formatAuditTile(TilePoint p)
        {
            return QJsonArray{p.x, p.y};
        }

        QJsonArray formatAuditArcsArray(const std::vector<TileSweepForwardArc> & arcs)
        {
            QJsonArray out;
            for (const auto & a : arcs)
            {
                out.append(QJsonArray{a.attackerKi, a.targetKi, a.turn, static_cast<qint64>(a.value)});
            }
            return out;
        }

        QJsonArray formatAuditE0ShotsArray(const std::vector<TileSweepE0Shot> & shots)
        {
            QJsonArray out;
            for (const auto & s : shots)
            {
                out.append(QJsonObject{
                    {"shooter", s.shooterKi},
                    {"target", s.targetKi},
                    {"tile", formatAuditTile(s.firingTile)},
                    {"hpBefore", s.hpBefore},
                    {"hpAfter", s.hpAfter},
                    {"tCap", static_cast<qint64>(s.targetCapital)},
                    {"cCap", static_cast<qint64>(s.counterCapital)},
                    {"det", s.deterred},
                });
            }
            return out;
        }

        QJsonArray formatAuditVacStrikesArray(const std::vector<TileSweepVacStrike> & strikes)
        {
            QJsonArray out;
            for (const auto & v : strikes)
            {
                out.append(QJsonObject{
                    {"attacker", v.attackerKi},
                    {"tile", formatAuditTile(v.firingTile)},
                    {"gain", static_cast<qint64>(v.netGain)},
                    {"det", v.deterred},
                });
            }
            return out;
        }

        QJsonArray formatAuditIntArray(const std::vector<int> & vals)
        {
            QJsonArray out;
            for (const int v : vals)
                out.append(v);
            return out;
        }

        QJsonObject formatAuditScoreJson(const UnifiedTeamScore & sc, const TileSweepForwardCapture & cap)
        {
            const MilliFunds stockOnly = sc.ledger.postReplyPropertyAndStrategicPhi + sc.ownCaptureRisk;
            return QJsonObject{
                {"valid", sc.valid},
                {"tc", static_cast<int>(std::get<0>(sc.worstHqRank))},
                {"pace", std::get<1>(sc.worstHqRank)},
                {"abCap", sc.abandonedCapturePoints},
                {"w", static_cast<qint64>(sc.worstEconomicValue)},
                {"mat", static_cast<qint64>(sc.ledger.realizedMaterial)},
                {"f1Our", static_cast<qint64>(cap.ourF1)},
                {"f1Opp", static_cast<qint64>(cap.oppF1)},
                {"p2Our", static_cast<qint64>(cap.dOurs2)},
                {"p2Opp", static_cast<qint64>(cap.dOpps2)},
                {"fwd", static_cast<qint64>(sc.ledger.forwardCombatPhi)},
                {"stk", static_cast<qint64>(stockOnly)},
                {"sr", static_cast<qint64>(sc.ownCaptureRisk)},
                {"tr", static_cast<qint64>(sc.ledger.transportMarginalPhi)},
                {"fac", static_cast<qint64>(sc.ledger.productionOpenSitePhi)},
                {"rf", static_cast<qint64>(sc.ledger.repairAndFuelPhi)},
                {"brk", static_cast<qint64>(sc.ledger.breakableTerrainPhi)},
                {"stl", static_cast<qint64>(sc.ledger.stealthUncertaintyPhi)},
                {"geo", static_cast<qint64>(sc.geodesicProgress)},
                {"pol", static_cast<int>(sc.bindingPolicy)},
                {"bTgt", sc.bindingTargetUnit},
                {"ourArcs", formatAuditArcsArray(cap.ourArcs)},
                {"oppArcs", formatAuditArcsArray(cap.oppArcs)},
                {"e0Shots", formatAuditE0ShotsArray(cap.e0Shots)},
                {"vacStrikes", formatAuditVacStrikesArray(cap.vacStrikes)},
                {"f1Det", formatAuditIntArray(cap.f1DeterredShooters)},
                {"det", formatAuditIntArray(cap.deterredShooters)},
            };
        }

        std::vector<TilePoint> collectCandidateUnloadDrops(const MasterCandidate & cand)
        {
            std::vector<TilePoint> drops;
            for (const auto & step : cand.plannedAction.unloadSteps)
            {
                if (step.unloadTile != INVALID_TILE)
                    drops.push_back(step.unloadTile);
            }
            if (drops.empty())
            {
                for (const auto & comp : cand.source.bundle.components)
                {
                    if (comp.kind == ComponentKind::Service &&
                        comp.service.serviceKind == ServiceActionKind::Unload &&
                        comp.service.unloadTile != INVALID_TILE)
                    {
                        drops.push_back(comp.service.unloadTile);
                    }
                }
            }
            std::sort(drops.begin(), drops.end(), [](TilePoint a, TilePoint b) {
                return a.y != b.y ? a.y < b.y : a.x < b.x;
            });
            return drops;
        }

        int candidateLoadPartnerKi(const MasterCandidate & cand)
        {
            for (const auto & comp : cand.source.bundle.components)
            {
                if (comp.kind == ComponentKind::Service && comp.service.serviceKind == ServiceActionKind::Load)
                    return comp.service.partnerKnowledgeIndex;
            }
            return NO_UNIT;
        }

        QJsonObject describeAuditCandidate(
            std::size_t actorIdx,
            const MasterActor & actor,
            int candIdx,
            const BattlefieldKnowledge & knowledge)
        {
            const auto & ku = knowledge.units();
            const QString unitType = (actor.knowledgeUnitIndex >= 0 &&
                static_cast<std::size_t>(actor.knowledgeUnitIndex) < ku.size())
                ? ku[static_cast<std::size_t>(actor.knowledgeUnitIndex)].unitId
                : QStringLiteral("?");
            QJsonObject obj{
                {"actor", static_cast<int>(actorIdx)},
                {"ki", actor.knowledgeUnitIndex},
                {"uid", actor.engineUnitId},
                {"unit", unitType},
                {"cand", candIdx},
            };
            if (candIdx >= 0 && static_cast<std::size_t>(candIdx) < actor.candidates.size())
            {
                const auto & c = actor.candidates[static_cast<std::size_t>(candIdx)];
                obj.insert("action", c.plannedAction.actionId);
                obj.insert("kind", static_cast<int>(c.actionKind));
                obj.insert("svc", static_cast<int>(c.plannedAction.serviceKind));
                obj.insert("from", formatAuditTile(c.origin));
                obj.insert("to", formatAuditTile(c.destination));
                if (c.target != INVALID_TILE)
                    obj.insert("target", formatAuditTile(c.target));
                const auto drops = collectCandidateUnloadDrops(c);
                if (!drops.empty())
                {
                    QJsonArray dArr;
                    for (TilePoint d : drops)
                        dArr.append(formatAuditTile(d));
                    obj.insert("drops", dArr);
                }
                const int pKi = candidateLoadPartnerKi(c);
                if (pKi != NO_UNIT)
                    obj.insert("partnerKi", pKi);
            }
            return obj;
        }

        bool candidateMatchesAuditAction(
            const MasterCandidate & cand,
            const QString & actName,
            TilePoint dest,
            TilePoint target,
            const std::vector<TilePoint> & sortedDrops,
            int partnerKi)
        {
            if (cand.destination != dest)
                return false;
            if (actName == QLatin1String("ACTION_WAIT"))
            {
                return cand.plannedAction.actionId == QLatin1String("ACTION_WAIT") ||
                    (cand.plannedAction.actionId.isEmpty() && !cand.capture.has_value() &&
                     cand.plannedAction.serviceKind == ServiceActionKind::None &&
                     cand.actionKind == PlanBundleKind::Wait);
            }
            if (actName == QLatin1String("ACTION_FIRE"))
            {
                const bool isFire = cand.plannedAction.actionId == QLatin1String("ACTION_FIRE") ||
                    cand.actionKind == PlanBundleKind::Fire || cand.actionKind == PlanBundleKind::MoveAndFire;
                return isFire && (target == INVALID_TILE || cand.target == target);
            }
            if (actName == QLatin1String("ACTION_CAPTURE"))
                return cand.plannedAction.actionId == QLatin1String("ACTION_CAPTURE") || cand.capture.has_value();
            if (actName == QLatin1String("ACTION_LOAD"))
            {
                if (cand.plannedAction.serviceKind != ServiceActionKind::Load)
                    return false;
                const int cPartner = candidateLoadPartnerKi(cand);
                return partnerKi == NO_UNIT || cPartner == NO_UNIT || cPartner == partnerKi;
            }
            if (actName == QLatin1String("ACTION_UNLOAD"))
            {
                if (cand.plannedAction.serviceKind != ServiceActionKind::Unload)
                    return false;
                if (sortedDrops.empty())
                    return true;
                return collectCandidateUnloadDrops(cand) == sortedDrops;
            }
            if (actName == QLatin1String("ACTION_MISSILE"))
            {
                if (cand.plannedAction.serviceKind != ServiceActionKind::Missile)
                    return false;
                if (target == INVALID_TILE)
                    return true;
                for (const auto & comp : cand.source.bundle.components)
                {
                    if (comp.kind == ComponentKind::Service && comp.service.missileTargetTile == target)
                        return true;
                }
                return cand.target == target;
            }
            if (cand.plannedAction.actionId != actName)
                return false;
            if (target == INVALID_TILE)
                return true;
            if (cand.target == target)
                return true;
            for (const auto & comp : cand.source.bundle.components)
            {
                if (comp.kind == ComponentKind::Service && comp.service.supportTargetTile == target)
                    return true;
            }
            return false;
        }

        int findAuditCandidate(
            const MasterActor & actor,
            const QString & actName,
            TilePoint dest,
            TilePoint target,
            const std::vector<TilePoint> & sortedDrops,
            int partnerKi)
        {
            int fallback = NO_CANDIDATE;
            for (int ci = 0; ci < static_cast<int>(actor.candidates.size()); ++ci)
            {
                const auto & c = actor.candidates[static_cast<std::size_t>(ci)];
                if (!candidateMatchesAuditAction(c, actName, dest, target, sortedDrops, partnerKi))
                    continue;
                if (partnerKi != NO_UNIT && c.plannedAction.serviceKind == ServiceActionKind::Unload)
                {
                    bool cargoHit = false;
                    for (const auto & comp : c.source.bundle.components)
                    {
                        if (comp.kind == ComponentKind::Service &&
                            comp.service.serviceKind == ServiceActionKind::Unload &&
                            comp.service.cargoKnowledgeIndex == partnerKi)
                        {
                            cargoHit = true;
                            break;
                        }
                    }
                    if (cargoHit && c.requiredKilledEnemyIds.empty())
                        return ci;
                    if (fallback == NO_CANDIDATE)
                        fallback = ci;
                    continue;
                }
                if (c.requiredKilledEnemyIds.empty())
                    return ci;
                if (fallback == NO_CANDIDATE)
                    fallback = ci;
            }
            return fallback;
        }

        QJsonObject evalAuditTeam(
            UnifiedTeamEvaluator & evaluator,
            std::int64_t & work,
            std::span<const int> team,
            std::span<const CombatFireOrder> fireOrders,
            bool useDefaultFireOrders)
        {
            TileSweepForwardCapture cap;
            setTileSweepForwardCapture(&cap);
            work = UNIFIED_FULL_SEARCH_WORK_BUDGET;
            const UnifiedTeamScore sc = evaluator.evaluate(team, nullptr, nullptr, fireOrders, useDefaultFireOrders);
            setTileSweepForwardCapture(nullptr);
            return formatAuditScoreJson(sc, cap);
        }

        std::size_t auditDsuFind(std::vector<std::size_t> & parent, std::size_t x)
        {
            while (parent[x] != x)
            {
                parent[x] = parent[parent[x]];
                x = parent[x];
            }
            return x;
        }

        void auditDsuUnite(std::vector<std::size_t> & parent, std::size_t a, std::size_t b)
        {
            const std::size_t ra = auditDsuFind(parent, a);
            const std::size_t rb = auditDsuFind(parent, b);
            if (ra != rb)
                parent[rb] = ra;
        }

        void linkAuditLoadCandidate(
            std::span<const MasterActor> actors,
            const std::vector<TilePoint> & actorOrigins,
            std::vector<std::size_t> & parent,
            std::size_t ai,
            int candIdx)
        {
            if (candIdx < 0 || static_cast<std::size_t>(candIdx) >= actors[ai].candidates.size())
                return;
            const auto & cand = actors[ai].candidates[static_cast<std::size_t>(candIdx)];
            if (cand.plannedAction.serviceKind != ServiceActionKind::Load)
                return;
            const int pKi = candidateLoadPartnerKi(cand);
            for (std::size_t aj = 0; aj < actors.size(); ++aj)
            {
                if (aj == ai)
                    continue;
                if ((pKi != NO_UNIT && actors[aj].knowledgeUnitIndex == pKi) ||
                    (pKi == NO_UNIT && actorOrigins[aj] == cand.destination))
                {
                    auditDsuUnite(parent, ai, aj);
                    break;
                }
            }
        }

        std::vector<std::vector<std::size_t>> collectAuditLinkedGroups(
            const MasterAssignmentProblem & problem,
            const std::vector<int> & bestTeam,
            const std::vector<int> & humanTeam,
            const QJsonArray & specGroups,
            const std::vector<TilePoint> & actorOrigins)
        {
            const auto & actors = problem.actors();
            const std::size_t n = actors.size();
            std::vector<std::size_t> parent(n);
            for (std::size_t i = 0; i < n; ++i)
                parent[i] = i;
            for (std::size_t ai = 0; ai < n; ++ai)
            {
                if (ai < bestTeam.size())
                    linkAuditLoadCandidate(actors, actorOrigins, parent, ai, bestTeam[ai]);
                if (ai < humanTeam.size())
                    linkAuditLoadCandidate(actors, actorOrigins, parent, ai, humanTeam[ai]);
            }
            for (const QJsonValue & gv : specGroups)
            {
                const QJsonArray gArr = gv.toArray();
                std::vector<std::size_t> members;
                for (const QJsonValue & tv : gArr)
                {
                    const TilePoint orig = parseAuditTile(tv);
                    for (std::size_t ai = 0; ai < n; ++ai)
                    {
                        if (actorOrigins[ai] == orig)
                        {
                            members.push_back(ai);
                            break;
                        }
                    }
                }
                for (std::size_t k = 1; k < members.size(); ++k)
                    auditDsuUnite(parent, members[0], members[k]);
            }
            std::vector<std::vector<std::size_t>> buckets(n);
            for (std::size_t i = 0; i < n; ++i)
                buckets[auditDsuFind(parent, i)].push_back(i);
            std::vector<std::vector<std::size_t>> groups;
            for (auto & b : buckets)
            {
                if (b.size() >= 2)
                    groups.push_back(std::move(b));
            }
            return groups;
        }

        // Single-threaded post-search replay audit gated on COW_HUMAN_AUDIT_DUMP (zero cost when unset).
        void runHumanAuditDumpIfEnabled(
            const MasterAssignmentProblem & problem,
            const BattlefieldKnowledge & knowledge,
            std::int64_t & work,
            UnifiedTeamEvaluator & evaluator,
            const UnifiedTeamSearchResult & out)
        {
            const QString specPath = qEnvironmentVariable("COW_HUMAN_AUDIT_DUMP");
            if (specPath.isEmpty() || out.bestTeam.empty())
                return;
            static int s_auditSeq = 0;
            const int curSeq = ++s_auditSeq;

            QFile specFile(specPath);
            if (!specFile.open(QIODevice::ReadOnly))
                return;
            const QJsonDocument doc = QJsonDocument::fromJson(specFile.readAll());
            if (!doc.isObject())
                return;
            const QJsonObject root = doc.object();
            const QString outPath = root.value("outPath").toString();
            if (outPath.isEmpty())
                return;
            const QJsonArray turns = root.value("turns").toArray();
            QJsonObject turnObj;
            bool foundTurn = false;
            for (const QJsonValue & tv : turns)
            {
                const QJsonObject obj = tv.toObject();
                if (obj.value("seq").toInt(-1) == curSeq)
                {
                    turnObj = obj;
                    foundTurn = true;
                    break;
                }
            }
            if (!foundTurn)
                return;

            const auto & actors = problem.actors();
            const auto & ku = knowledge.units();
            std::vector<TilePoint> actorOrigins(actors.size(), INVALID_TILE);
            for (std::size_t ai = 0; ai < actors.size(); ++ai)
            {
                if (!actors[ai].candidates.empty())
                    actorOrigins[ai] = actors[ai].candidates[0].origin;
                else if (actors[ai].knowledgeUnitIndex >= 0 &&
                         static_cast<std::size_t>(actors[ai].knowledgeUnitIndex) < ku.size())
                {
                    const auto & u = ku[static_cast<std::size_t>(actors[ai].knowledgeUnitIndex)];
                    actorOrigins[ai] = TilePoint{u.x, u.y};
                }
            }

            std::vector<int> humanTeam = out.bestTeam;
            std::vector<std::uint8_t> actorMatched(actors.size(), 0);
            QJsonArray missingArr;
            QJsonArray matchedArr;
            const QJsonArray specActs = turnObj.value("actions").toArray();
            for (const QJsonValue & av : specActs)
            {
                const QJsonObject aObj = av.toObject();
                const TilePoint origin = parseAuditTile(aObj.value("origin"));
                const TilePoint dest = parseAuditTile(aObj.value("dest"));
                const TilePoint target = parseAuditTile(aObj.value("target"));
                const TilePoint partnerOrigin = parseAuditTile(aObj.value("partnerOrigin"));
                const QString actName = aObj.value("action").toString();
                std::vector<TilePoint> drops;
                for (const QJsonValue & dv : aObj.value("drops").toArray())
                {
                    const TilePoint dp = parseAuditTile(dv);
                    if (dp != INVALID_TILE)
                        drops.push_back(dp);
                }
                std::sort(drops.begin(), drops.end(), [](TilePoint a, TilePoint b) {
                    return a.y != b.y ? a.y < b.y : a.x < b.x;
                });

                int partnerKi = NO_UNIT;
                if (partnerOrigin != INVALID_TILE)
                {
                    for (std::size_t ui = 0; ui < ku.size(); ++ui)
                    {
                        if (ku[ui].x == partnerOrigin.x && ku[ui].y == partnerOrigin.y &&
                            ku[ui].ownerId == knowledge.observerId())
                        {
                            partnerKi = static_cast<int>(ui);
                            break;
                        }
                    }
                }

                std::size_t foundActor = actors.size();
                for (std::size_t ai = 0; ai < actors.size(); ++ai)
                {
                    if (actorOrigins[ai] == origin)
                    {
                        foundActor = ai;
                        break;
                    }
                }
                if (foundActor >= actors.size())
                {
                    missingArr.append(QJsonObject{
                        {"reason", QStringLiteral("ACTOR_NOT_FOUND")},
                        {"origin", formatAuditTile(origin)},
                        {"dest", formatAuditTile(dest)},
                        {"action", actName},
                    });
                    continue;
                }
                const int ci = findAuditCandidate(actors[foundActor], actName, dest, target, drops, partnerKi);
                if (ci == NO_CANDIDATE)
                {
                    QJsonArray sameDestActs;
                    for (const auto & c : actors[foundActor].candidates)
                    {
                        if (c.destination == dest)
                            sameDestActs.append(c.plannedAction.actionId);
                    }
                    QJsonObject miss = describeAuditCandidate(foundActor, actors[foundActor], NO_CANDIDATE, knowledge);
                    miss.insert("reason", QStringLiteral("CANDIDATE_MISSING"));
                    miss.insert("origin", formatAuditTile(origin));
                    miss.insert("dest", formatAuditTile(dest));
                    miss.insert("action", actName);
                    if (target != INVALID_TILE)
                        miss.insert("target", formatAuditTile(target));
                    if (partnerKi != NO_UNIT)
                        miss.insert("partnerKi", partnerKi);
                    miss.insert("numCands", static_cast<int>(actors[foundActor].candidates.size()));
                    miss.insert("sameDestActions", sameDestActs);
                    missingArr.append(miss);
                    continue;
                }
                humanTeam[foundActor] = ci;
                actorMatched[foundActor] = 1;
            }

            // Unlisted units stayed put on the recorded turn; map them to WAIT at origin.
            for (std::size_t ai = 0; ai < actors.size(); ++ai)
            {
                if (actorMatched[ai] != 0)
                    continue;
                const int waitCi = findAuditCandidate(
                    actors[ai], QStringLiteral("ACTION_WAIT"), actorOrigins[ai], INVALID_TILE, {}, NO_UNIT);
                if (waitCi != NO_CANDIDATE)
                {
                    humanTeam[ai] = waitCi;
                    actorMatched[ai] = 1;
                }
                else
                {
                    QJsonObject miss = describeAuditCandidate(ai, actors[ai], NO_CANDIDATE, knowledge);
                    miss.insert("reason", QStringLiteral("IMPLICIT_WAIT_MISSING"));
                    miss.insert("origin", formatAuditTile(actorOrigins[ai]));
                    missingArr.append(miss);
                }
            }

            for (std::size_t ai = 0; ai < actors.size(); ++ai)
            {
                matchedArr.append(QJsonObject{
                    {"best", describeAuditCandidate(ai, actors[ai], out.bestTeam[ai], knowledge)},
                    {"human", describeAuditCandidate(ai, actors[ai], humanTeam[ai], knowledge)},
                    {"matched", actorMatched[ai] != 0},
                    {"same", out.bestTeam[ai] == humanTeam[ai]},
                });
            }

            const std::int64_t savedWork = work;
            const QJsonObject bestScoreObj = evalAuditTeam(
                evaluator, work, out.bestTeam, out.bestFireOrders, out.bestFireOrders.empty());
            const QJsonObject humanScoreObj = evalAuditTeam(evaluator, work, humanTeam, {}, true);

            QJsonArray singleSwaps;
            for (std::size_t ai = 0; ai < actors.size(); ++ai)
            {
                if (actorMatched[ai] == 0 || out.bestTeam[ai] == humanTeam[ai])
                    continue;
                std::vector<int> bWithH = out.bestTeam;
                bWithH[ai] = humanTeam[ai];
                std::vector<int> hWithB = humanTeam;
                hWithB[ai] = out.bestTeam[ai];
                singleSwaps.append(QJsonObject{
                    {"actor", static_cast<int>(ai)},
                    {"ki", actors[ai].knowledgeUnitIndex},
                    {"bestWithHuman", evalAuditTeam(evaluator, work, bWithH, {}, true)},
                    {"humanWithBest", evalAuditTeam(evaluator, work, hWithB, {}, true)},
                });
            }

            QJsonArray groupSwaps;
            const auto groups = collectAuditLinkedGroups(
                problem, out.bestTeam, humanTeam, turnObj.value("groups").toArray(), actorOrigins);
            for (const auto & g : groups)
            {
                bool anyDiff = false;
                for (std::size_t ai : g)
                {
                    if (out.bestTeam[ai] != humanTeam[ai])
                        anyDiff = true;
                }
                if (!anyDiff)
                    continue;
                std::vector<int> bWithH = out.bestTeam;
                std::vector<int> hWithB = humanTeam;
                QJsonArray membersArr;
                for (std::size_t ai : g)
                {
                    bWithH[ai] = humanTeam[ai];
                    hWithB[ai] = out.bestTeam[ai];
                    membersArr.append(static_cast<int>(ai));
                }
                groupSwaps.append(QJsonObject{
                    {"actors", membersArr},
                    {"bestWithHuman", evalAuditTeam(evaluator, work, bWithH, {}, true)},
                    {"humanWithBest", evalAuditTeam(evaluator, work, hWithB, {}, true)},
                });
            }
            work = savedWork;

            QJsonArray unitsArr;
            for (std::size_t ui = 0; ui < ku.size(); ++ui)
            {
                unitsArr.append(QJsonObject{
                    {"ki", static_cast<int>(ui)},
                    {"id", ku[ui].unitId},
                    {"owner", ku[ui].ownerId},
                    {"x", ku[ui].x},
                    {"y", ku[ui].y},
                    {"hp", ku[ui].hpRounded},
                    {"val", static_cast<qint64>(ku[ui].unitValue)},
                });
            }
            QJsonObject rec{
                {"type", QStringLiteral("tactical_audit")},
                {"seq", curSeq},
                {"day", turnObj.value("day").toInt(0)},
                {"player", turnObj.value("player").toInt(knowledge.observerId())},
                {"observer", knowledge.observerId()},
                {"humanComplete", missingArr.isEmpty()},
                {"units", unitsArr},
                {"actors", matchedArr},
                {"missing", missingArr},
                {"creedfishBest", bestScoreObj},
                {"humanFull", humanScoreObj},
                {"singleSwaps", singleSwaps},
                {"groupSwaps", groupSwaps},
            };
            QFile outFile(outPath);
            if (outFile.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
            {
                outFile.write(QJsonDocument(rec).toJson(QJsonDocument::Compact));
                outFile.write("\n");
                outFile.flush();
            }
        }
    } // namespace

    UnifiedTeamSearchResult optimizeUnifiedTeam(
        const MasterAssignmentProblem & problem,
        const BattlefieldKnowledge & knowledge,
        const PropertyStockField & field,
        std::span<const PropertyFacts> properties,
        CombatTerrain & local,
        const ReplyBoard & actingBoard,
        std::span<const int> startingTeam,
        std::span<const int> stockProposed,
        std::int64_t replayTariff,
        std::int64_t & work,
        UnifiedHqRankFn hqRankFn,
        UnifiedBuildSlotsFn buildSlotsFn,
        UnifiedAllowedFn allowedByPrior,
        const UnifiedProductionModel * productionModel,
        UnifiedHqRankWorkerFactory hqRankWorkerFactory,
        bool disableDirtyDescent)
    {
        UnifiedTeamSearchResult out;
        // Prewarm combat tables on the Qt main thread before offloading the search loop.
        UnifiedTeamEvaluator evaluator(
            problem, knowledge, field, properties, local, actingBoard, replayTariff, work,
            std::move(hqRankFn), std::move(buildSlotsFn), productionModel, std::move(hqRankWorkerFactory));
        if (evaluator.repairReplacementBudgetExhausted())
        {
            out.repairReplacementBudgetExhausted = true;
            return out;
        }
        UnifiedSearchContext ctx(
            problem, knowledge, field, properties, local, actingBoard,
            startingTeam, stockProposed, replayTariff, work, evaluator,
            std::move(allowedByPrior), out, disableDirtyDescent);

        runOffMainThreadWithUiPump([&]() {
            runOptimizeUnifiedTeamPasses(problem, work, replayTariff, evaluator, ctx, out);
        });

        out.evals = evaluator.evalCount();
        out.pruned = evaluator.prunedCount();
        if (!out.bestScore.valid)
        {
            return out;
        }
        const bool teamOrOrderChanged =
            out.bestTeam != std::vector<int>(startingTeam.begin(), startingTeam.end()) ||
            !out.bestFireOrders.empty();
        out.improved = teamOrOrderChanged && out.bestScore.strictlyBetterThan(out.baselineScore);
        runTileSweepDumpIfEnabled(problem, knowledge, work, evaluator, out);
        runHumanAuditDumpIfEnabled(problem, knowledge, work, evaluator, out);
        return out;
    }
}
