#include "ai/coordinator/unifiedteamsearch.h"

#include <cmath>
#include <unordered_map>

namespace Coordinator
{
    namespace
    {
        struct IncrementalTeamIndex
        {
            const MasterAssignmentProblem & problem;
            const CombatTerrain & local;
            int width{0};
            int height{0};
            std::size_t cellCount{0};
            std::vector<int> occCount;
            std::vector<int> occSlotSum;
            std::vector<int> destCount;
            std::vector<int> destSlotSum;
            std::vector<std::int32_t> targetHpByKi;
            std::vector<std::int32_t> teamDmgByKi;
            std::vector<std::int32_t> teamNonCyclicDmgByKi;
            std::unordered_map<std::int32_t, int> kiByEngineId;
            std::unordered_map<std::int32_t, std::int32_t> targetHpByEngineId;
            std::unordered_map<std::int32_t, std::int32_t> extraDmgByEngineId;
            std::unordered_map<std::int32_t, std::int32_t> extraNonCyclicDmgByEngineId;
            std::vector<int> slotOpt;
            std::vector<int> slotTargetKi;
            std::vector<std::int32_t> slotTargetEngineId;
            std::vector<std::int32_t> slotFireDmg;
            std::vector<std::uint8_t> slotSelfReq;

            IncrementalTeamIndex(const MasterAssignmentProblem & prob,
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
                  destCount(cellCount, 0),
                  destSlotSum(cellCount, 0),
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
                rebuild(initialTeam);
            }

            bool onGrid(TilePoint t) const
            {
                return t.x >= 0 && t.y >= 0 && t.x < width && t.y < height;
            }

            std::size_t cellIndex(TilePoint t) const
            {
                return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(t.x);
            }

            std::int32_t targetHpStepsFor(std::int32_t engineId) const
            {
                const auto it = targetHpByEngineId.find(engineId);
                return it != targetHpByEngineId.end() ? it->second : UNIT_HP_STEPS;
            }

            int findKiByEngineId(std::int32_t engineId) const
            {
                const auto it = kiByEngineId.find(engineId);
                return it != kiByEngineId.end() ? it->second : NO_UNIT;
            }

            void applySlotDelta(int slot, int opt, int sign)
            {
                const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
                if (opt < 0 || opt >= static_cast<int>(member.candidates.size()))
                {
                    return;
                }
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (onGrid(c.destination))
                {
                    const std::size_t ci = cellIndex(c.destination);
                    destCount[ci] += sign;
                    destSlotSum[ci] += sign * slot;
                }
                if (!isTransportLoadBundle(c.source.bundle))
                {
                    if (onGrid(c.destination))
                    {
                        const std::size_t ci = cellIndex(c.destination);
                        occCount[ci] += sign;
                        occSlotSum[ci] += sign * slot;
                    }
                    if (isTransportUnloadBundle(c.source.bundle) && c.target != c.destination && onGrid(c.target))
                    {
                        const std::size_t ci = cellIndex(c.target);
                        occCount[ci] += sign;
                        occSlotSum[ci] += sign * slot;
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

            void rebuild(std::span<const int> team)
            {
                std::fill(occCount.begin(), occCount.end(), 0);
                std::fill(occSlotSum.begin(), occSlotSum.end(), 0);
                std::fill(destCount.begin(), destCount.end(), 0);
                std::fill(destSlotSum.begin(), destSlotSum.end(), 0);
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

            void updateSlot(int slot, int newOpt)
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

            void syncTeam(std::span<const int> team)
            {
                for (std::size_t s = 0; s < team.size() && s < slotOpt.size(); ++s)
                {
                    if (slotOpt[s] != team[s])
                    {
                        updateSlot(static_cast<int>(s), team[s]);
                    }
                }
            }

            bool destinationTaken(std::span<const int> team, int skipSlot, TilePoint tile) const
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

            int occupantSlotAt(std::span<const int> team, TilePoint tile, int skipSlot) const
            {
                if (onGrid(tile))
                {
                    const std::size_t ci = cellIndex(tile);
                    const int cnt = destCount[ci];
                    if (cnt == 0)
                    {
                        return -1;
                    }
                    if (cnt == 1)
                    {
                        return destSlotSum[ci] != skipSlot ? destSlotSum[ci] : -1;
                    }
                }
                for (const auto & other : problem.actors())
                {
                    const int s = other.canonicalSlot;
                    if (s == skipSlot) continue;
                    const int opt = team[static_cast<std::size_t>(s)];
                    if (other.candidates[static_cast<std::size_t>(opt)].destination == tile)
                        return s;
                }
                return -1;
            }

            bool isEnemyKilled(int skipSlot, int enemyKi) const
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
                std::int32_t dmg = teamDmgByKi[static_cast<std::size_t>(enemyKi)];
                if (skipSlot >= 0 && skipSlot < static_cast<int>(slotTargetKi.size()) &&
                    slotTargetKi[static_cast<std::size_t>(skipSlot)] == enemyKi)
                {
                    dmg -= slotFireDmg[static_cast<std::size_t>(skipSlot)];
                }
                return dmg >= targetHpByKi[static_cast<std::size_t>(enemyKi)];
            }

            bool isSafe(const MasterCandidate & c, int skipSlot) const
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

            int countLiveShooters(const MasterCandidate & c) const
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

            std::int32_t totalDmgOn(std::int32_t engineId, int skipSlot = NO_REPLY_PASS_ACTOR) const
            {
                const int tKi = findKiByEngineId(engineId);
                std::int32_t dmg = 0;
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

            bool breakthroughDepsMet(int skipSlot, const MasterCandidate & c) const
            {
                if (c.requiredKilledEnemyIds.empty())
                {
                    return true;
                }
                for (const std::int32_t reqId : c.requiredKilledEnemyIds)
                {
                    const int tKi = findKiByEngineId(reqId);
                    std::int32_t dmg = 0;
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
        };
        int findStayCaptureCandidate(const MasterActor & member)
        {
            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
            {
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (c.plannable && c.capture.has_value() && c.destination == c.origin)
                    return opt;
            }
            return NO_CANDIDATE;
        }

        bool stayCaptureSurvivesE0(const MasterCandidate & stayCap,
                                   const IncrementalTeamIndex * teamIdx = nullptr,
                                   int skipSlot = NO_REPLY_PASS_ACTOR)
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
                if (!sh.live) continue;
                if (teamIdx != nullptr && teamIdx->isEnemyKilled(skipSlot, sh.shooterIndex)) continue;
                const double baseDmg = std::max(rf.shots[si].rawBase, rf.shots[si].withAmmo);
                if (baseDmg <= 0.0) continue;
                const std::int32_t defSteps = std::clamp<std::int32_t>(
                    static_cast<std::int32_t>(std::ceil(remHp)), 1, UNIT_HP_STEPS);
                const double shotDmg = engineShotDamage(
                    terrainReducedDamage(rf.terrain, baseDmg, static_cast<double>(sh.dayStartHpSteps), defSteps));
                remHp -= shotDmg / FastBattleEstimate::HP_SCALE;
                if (remHp <= 0.0)
                    return false;
            }
            return remHp > 0.0;
        }

        bool isProtectedActivePartialCapture(const MasterActor & member,
                                             const BattlefieldKnowledge & know,
                                             std::span<const PropertyFacts> props,
                                             const IncrementalTeamIndex * teamIdx = nullptr,
                                             int skipSlot = NO_REPLY_PASS_ACTOR)
        {
            const int ki = member.knowledgeUnitIndex;
            if (member.stockRow == NO_STOCK_ROW || ki < 0 ||
                static_cast<std::size_t>(ki) >= know.units().size() ||
                know.units()[static_cast<std::size_t>(ki)].capturePoints <= 0)
                return false;
            const int stayCapOpt = findStayCaptureCandidate(member);
            if (stayCapOpt == NO_CANDIDATE)
                return false;
            const auto & stayCap = member.candidates[static_cast<std::size_t>(stayCapOpt)];
            const bool onUnownedProp = std::ranges::any_of(props, [&](const PropertyFacts & p) {
                const Relation rel = know.relation(p.ownerId);
                return p.capturable && TilePoint{p.x, p.y} == stayCap.origin &&
                    p.ownerId != know.observerId() && rel != Relation::Allied;
            });
            if (!onUnownedProp)
                return false;
            return stayCaptureSurvivesE0(stayCap, teamIdx, skipSlot);
        }

        void assignProtectedPartialCaptures(const MasterAssignmentProblem & prob,
                                            const BattlefieldKnowledge & know,
                                            std::span<const PropertyFacts> props,
                                            std::vector<int> & seedVec)
        {
            for (const auto & member : prob.actors())
            {
                const int slot = member.canonicalSlot;
                if (!unifiedCanChangeSlot(prob, member)) continue;
                if (!isProtectedActivePartialCapture(member, know, props)) continue;
                const int stayCapOpt = findStayCaptureCandidate(member);
                if (stayCapOpt != NO_CANDIDATE &&
                    !openRefinementDestinationTaken(prob, seedVec, slot,
                        member.candidates[static_cast<std::size_t>(stayCapOpt)].destination))
                {
                    seedVec[static_cast<std::size_t>(slot)] = stayCapOpt;
                }
            }
        }

        void vacateBlockedCapturableTiles(const MasterAssignmentProblem & prob,
                                          const BattlefieldKnowledge & know,
                                          std::span<const PropertyFacts> props,
                                          const std::vector<TilePoint> & ownFactories,
                                          const UnifiedTeamEvaluator & eval,
                                          std::vector<int> & seedVec)
        {
            const auto isSafeC = [](const MasterCandidate & c) {
                return !c.source.replyFacts || !c.source.replyFacts->tile ||
                    c.source.replyFacts->tile->shooters.empty();
            };
            std::vector<TilePoint> wantedCapTiles;
            for (const auto & prop : props)
            {
                const Relation rel = know.relation(prop.ownerId);
                if (!prop.capturable || prop.ownerId == know.observerId() || rel == Relation::Allied)
                    continue;
                const TilePoint pTile{prop.x, prop.y};
                bool capperWants = false;
                for (const auto & m : prob.actors())
                {
                    if (m.stockRow == NO_STOCK_ROW || !unifiedCanChangeSlot(prob, m)) continue;
                    for (const auto & c : m.candidates)
                    {
                        if (c.plannable && c.capture.has_value() && c.destination == pTile)
                        {
                            capperWants = true;
                            break;
                        }
                    }
                    if (capperWants) break;
                }
                if (capperWants)
                    wantedCapTiles.push_back(pTile);
            }
            if (wantedCapTiles.empty()) return;
            for (const auto & member : prob.actors())
            {
                const int slot = member.canonicalSlot;
                if (!unifiedCanChangeSlot(prob, member) || member.stockRow != NO_STOCK_ROW) continue;
                if (isProtectedActivePartialCapture(member, know, props)) continue;
                const TilePoint curDest =
                    member.candidates[static_cast<std::size_t>(seedVec[static_cast<std::size_t>(slot)])].destination;
                if (std::ranges::find(wantedCapTiles, curDest) == wantedCapTiles.end()) continue;
                const int ki = member.knowledgeUnitIndex;
                const bool hasEnemies = !eval.enemyPositionsFor(ki).empty();
                int bestOpt = NO_CANDIDATE;
                auto bestKey = std::tuple{-1, -1, -1, std::numeric_limits<int>::min()};
                for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                {
                    const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                    if (!c.plannable || c.targetUnitId != NO_UNIT || c.destination == curDest) continue;
                    if (openRefinementDestinationTaken(prob, seedVec, slot, c.destination)) continue;
                    const int safe = isSafeC(c) ? 1 : 0;
                    const int offFac = std::ranges::find(ownFactories, c.destination) == ownFactories.end() ? 1 : 0;
                    const int offCap = std::ranges::find(wantedCapTiles, c.destination) == wantedCapTiles.end() ? 1 : 0;
                    const int d = hasEnemies ? eval.enemyPathDistance(ki, c.destination)
                                             : eval.combatObjectivePathDistance(ki, c.destination);
                    const auto key = std::tuple{safe, offCap, offFac, -d};
                    if (bestOpt == NO_CANDIDATE || key > bestKey)
                    {
                        bestKey = key;
                        bestOpt = opt;
                    }
                }
                if (bestOpt != NO_CANDIDATE)
                    seedVec[static_cast<std::size_t>(slot)] = bestOpt;
            }
        }
    }

    std::vector<int> buildCleanStockSeed(
        const MasterAssignmentProblem & problem, std::span<const int> baseline,
        std::span<const int> stockProposed)
    {
        std::vector<int> seed(baseline.begin(), baseline.end());
        if (seed.size() != problem.actors().size()) return seed;
        for (const auto & member : problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (!unifiedCanChangeSlot(problem, member)) continue;
            if (member.stockRow != NO_STOCK_ROW && !stockProposed.empty() &&
                slot < static_cast<int>(stockProposed.size()))
            {
                const int prop = stockProposed[static_cast<std::size_t>(slot)];
                if (prop >= 0 && prop < static_cast<int>(member.candidates.size()) &&
                    member.candidates[static_cast<std::size_t>(prop)].plannable)
                    seed[static_cast<std::size_t>(slot)] = prop;
            }
            else if (member.stockRow == NO_STOCK_ROW)
            {
                const int waitOpt = findInPlaceWaitCandidate(member);
                if (waitOpt != NO_CANDIDATE)
                    seed[static_cast<std::size_t>(slot)] = waitOpt;
            }
        }
        // Resolve any destination collision between a stationary combat unit and a moving capper.
        for (const auto & member : problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (!unifiedCanChangeSlot(problem, member) || member.stockRow != NO_STOCK_ROW) continue;
            const TilePoint dest = member.candidates[static_cast<std::size_t>(seed[static_cast<std::size_t>(slot)])].destination;
            if (!openRefinementDestinationTaken(problem, seed, slot, dest)) continue;
            const int orig = baseline[static_cast<std::size_t>(slot)];
            if (!openRefinementDestinationTaken(problem, seed, slot, member.candidates[static_cast<std::size_t>(orig)].destination))
                seed[static_cast<std::size_t>(slot)] = orig;
            else
            {
                for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                {
                    const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                    if (c.plannable && c.targetUnitId == NO_UNIT &&
                        !openRefinementDestinationTaken(problem, seed, slot, c.destination))
                    {
                        seed[static_cast<std::size_t>(slot)] = opt;
                        break;
                    }
                }
            }
        }
        return seed;
    }

    std::vector<int> buildAllWaitSeed(
        const MasterAssignmentProblem & problem, std::span<const int> baseline)
    {
        std::vector<int> seed(baseline.begin(), baseline.end());
        for (const auto & member : problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (!unifiedCanChangeSlot(problem, member)) continue;
            const int waitOpt = findInPlaceWaitCandidate(member);
            if (waitOpt != NO_CANDIDATE &&
                !openRefinementDestinationTaken(problem, seed, slot, member.candidates[static_cast<std::size_t>(waitOpt)].destination))
                seed[static_cast<std::size_t>(slot)] = waitOpt;
        }
        return seed;
    }

    std::vector<int> buildSafeStockAndClearFactoriesSeed(
        const MasterAssignmentProblem & problem, const BattlefieldKnowledge & knowledge,
        std::span<const PropertyFacts> properties, std::span<const int> baseline,
        std::span<const int> stockProposed,
        const UnifiedTeamEvaluator & evaluator)
    {
        std::vector<int> seed = buildAllWaitSeed(problem, baseline);
        if (seed.size() != problem.actors().size()) return seed;
        std::vector<TilePoint> friendlyFactories;
        for (const auto & prop : properties)
        {
            if (prop.canProduce && prop.ownerId == knowledge.observerId())
                friendlyFactories.push_back({prop.x, prop.y});
        }
        const auto isSafeCandidate = [](const MasterCandidate & c) {
            return !c.source.replyFacts || !c.source.replyFacts->tile ||
                c.source.replyFacts->tile->shooters.empty();
        };
        assignProtectedPartialCaptures(problem, knowledge, properties, seed);
        vacateBlockedCapturableTiles(problem, knowledge, properties, friendlyFactories, evaluator, seed);
        // Ready captures go first even if stock-control was skipped or proposed something else.
        for (const auto & member : problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (!unifiedCanChangeSlot(problem, member) || member.stockRow == NO_STOCK_ROW) continue;
            if (member.candidates[static_cast<std::size_t>(seed[static_cast<std::size_t>(slot)])].capture.has_value())
                continue;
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
        for (const auto & member : problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (!unifiedCanChangeSlot(problem, member) || member.stockRow == NO_STOCK_ROW) continue;
            if (isProtectedActivePartialCapture(member, knowledge, properties)) continue;
            if (seed[static_cast<std::size_t>(slot)] != baseline[static_cast<std::size_t>(slot)] &&
                member.candidates[static_cast<std::size_t>(seed[static_cast<std::size_t>(slot)])].capture.has_value())
                continue;
            if (stockProposed.empty() || slot >= static_cast<int>(stockProposed.size())) continue;
            const int prop = stockProposed[static_cast<std::size_t>(slot)];
            if (prop < 0 || prop >= static_cast<int>(member.candidates.size())) continue;
            const auto & c = member.candidates[static_cast<std::size_t>(prop)];
            const bool readyCap = c.capture.has_value() && c.capture->turnsUntilOwned <= 0;
            if (c.plannable && (readyCap || isSafeCandidate(c)) &&
                !openRefinementDestinationTaken(problem, seed, slot, c.destination))
                seed[static_cast<std::size_t>(slot)] = prop;
        }
        // Clear any unit still blocking a friendly production building toward the objective rather than opt=1 corner tiles.
        for (const auto & member : problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (!unifiedCanChangeSlot(problem, member)) continue;
            const TilePoint curDest = member.candidates[static_cast<std::size_t>(seed[static_cast<std::size_t>(slot)])].destination;
            if (std::ranges::find(friendlyFactories, curDest) == friendlyFactories.end()) continue;
            const int ki = member.knowledgeUnitIndex;
            const bool hasEnemies = !evaluator.enemyPositionsFor(ki).empty();
            int bestOpt = NO_CANDIDATE;
            int bestDist = std::numeric_limits<int>::max();
            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
            {
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (!c.plannable || c.targetUnitId != NO_UNIT) continue;
                if (std::ranges::find(friendlyFactories, c.destination) != friendlyFactories.end()) continue;
                if (openRefinementDestinationTaken(problem, seed, slot, c.destination)) continue;
                if (!isSafeCandidate(c)) continue;
                if (c.capture.has_value())
                {
                    bestOpt = opt;
                    break;
                }
                const int d = (member.stockRow != NO_STOCK_ROW && evaluator.testUnownedPropertyCount() > 0)
                    ? evaluator.unownedPropertyPathDistance(ki, c.destination)
                    : (hasEnemies ? evaluator.enemyPathDistance(ki, c.destination)
                                  : evaluator.combatObjectivePathDistance(ki, c.destination));
                if (bestOpt == NO_CANDIDATE || d < bestDist)
                {
                    bestOpt = opt;
                    bestDist = d;
                }
            }
            if (bestOpt != NO_CANDIDATE)
                seed[static_cast<std::size_t>(slot)] = bestOpt;
        }
        return seed;
    }

    std::vector<int> buildDirectUnifiedSeed(
        const MasterAssignmentProblem & problem, const BattlefieldKnowledge & knowledge,
        std::span<const PropertyFacts> properties, std::span<const int> baseline,
        const UnifiedTeamEvaluator & evaluator)
    {
        std::vector<int> seed = buildAllWaitSeed(problem, baseline);
        if (seed.size() != problem.actors().size()) return seed;
        std::vector<TilePoint> friendlyFactories;
        for (const auto & prop : properties)
        {
            if (prop.canProduce && prop.ownerId == knowledge.observerId())
                friendlyFactories.push_back({prop.x, prop.y});
        }
        const auto isSafeCandidate = [](const MasterCandidate & c) {
            return !c.source.replyFacts || !c.source.replyFacts->tile ||
                c.source.replyFacts->tile->shooters.empty();
        };
        assignProtectedPartialCaptures(problem, knowledge, properties, seed);
        vacateBlockedCapturableTiles(problem, knowledge, properties, friendlyFactories, evaluator, seed);
        const auto assignCapturePass = [&](bool readyOnly, bool safeOnly) {
            for (const auto & member : problem.actors())
            {
                const int slot = member.canonicalSlot;
                if (!unifiedCanChangeSlot(problem, member) || member.stockRow == NO_STOCK_ROW) continue;
                const auto & curCand = member.candidates[static_cast<std::size_t>(seed[static_cast<std::size_t>(slot)])];
                if (curCand.capture.has_value()) continue;
                for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                {
                    const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                    if (!c.plannable || !c.capture.has_value()) continue;
                    if (readyOnly && c.capture->turnsUntilOwned > 0) continue;
                    if (safeOnly && !isSafeCandidate(c)) continue;
                    if (!openRefinementDestinationTaken(problem, seed, slot, c.destination))
                    {
                        seed[static_cast<std::size_t>(slot)] = opt;
                        break;
                    }
                }
            }
        };
        assignCapturePass(true, false);
        assignCapturePass(false, true);
        // Clear any unit still blocking a friendly production building toward the objective rather than opt=1 corner tiles.
        for (const auto & member : problem.actors())
        {
            const int slot = member.canonicalSlot;
            if (!unifiedCanChangeSlot(problem, member)) continue;
            const TilePoint curDest = member.candidates[static_cast<std::size_t>(seed[static_cast<std::size_t>(slot)])].destination;
            if (std::ranges::find(friendlyFactories, curDest) == friendlyFactories.end()) continue;
            const int ki = member.knowledgeUnitIndex;
            const bool hasEnemies = !evaluator.enemyPositionsFor(ki).empty();
            int bestOpt = NO_CANDIDATE;
            int bestDist = std::numeric_limits<int>::max();
            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
            {
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (!c.plannable || c.targetUnitId != NO_UNIT) continue;
                if (std::ranges::find(friendlyFactories, c.destination) != friendlyFactories.end()) continue;
                if (openRefinementDestinationTaken(problem, seed, slot, c.destination)) continue;
                if (!isSafeCandidate(c)) continue;
                const int d = (member.stockRow != NO_STOCK_ROW && evaluator.testUnownedPropertyCount() > 0)
                    ? evaluator.unownedPropertyPathDistance(ki, c.destination)
                    : (hasEnemies ? evaluator.enemyPathDistance(ki, c.destination)
                                  : evaluator.combatObjectivePathDistance(ki, c.destination));
                if (bestOpt == NO_CANDIDATE || d < bestDist)
                {
                    bestOpt = opt;
                    bestDist = d;
                }
            }
            if (bestOpt != NO_CANDIDATE)
                seed[static_cast<std::size_t>(slot)] = bestOpt;
        }
        return seed;
    }

    UnifiedTeamSearchResult optimizeUnifiedTeam(
        const MasterAssignmentProblem & problem, const BattlefieldKnowledge & knowledge,
        const PropertyStockField & field, std::span<const PropertyFacts> properties,
        CombatTerrain & local, const ReplyBoard & actingBoard,
        std::span<const int> startingTeam, std::span<const int> stockProposed,
        std::int64_t replayTariff, std::int64_t & work,
        UnifiedHqRankFn hqRankFn, UnifiedBuildSlotsFn buildSlotsFn, UnifiedAllowedFn allowedByPrior,
        const UnifiedProductionModel * productionModel)
    {
        UnifiedTeamSearchResult out;
        out.bestTeam.assign(startingTeam.begin(), startingTeam.end());
        if (out.bestTeam.size() != problem.actors().size()) return out;

        const auto conditionalUnloadPassKi = [](const MasterActor & trAct, const MasterCandidate & c) -> int {
            const BundleComponent * comp = singleComponentOf(c.source.bundle);
            if (comp != nullptr && comp->kind == ComponentKind::Service &&
                comp->service.serviceKind == ServiceActionKind::Unload &&
                comp->service.partnerUnitId != NO_UNIT &&
                comp->service.partnerUnitId != trAct.knowledgeUnitIndex)
                return comp->service.partnerUnitId;
            return NO_UNIT;
        };
        std::vector<int> slotByKi(local.units.size(), -1);
        std::unordered_map<std::int32_t, int> slotByEngineId;
        slotByEngineId.reserve(problem.actors().size());
        std::vector<int> conditionalUnloadActors;
        for (const auto & act : problem.actors())
        {
            if (act.knowledgeUnitIndex >= 0 && act.knowledgeUnitIndex < static_cast<int>(slotByKi.size()) &&
                slotByKi[static_cast<std::size_t>(act.knowledgeUnitIndex)] < 0)
            {
                slotByKi[static_cast<std::size_t>(act.knowledgeUnitIndex)] = act.canonicalSlot;
            }
            slotByEngineId.emplace(act.engineUnitId, act.canonicalSlot);
            for (const auto & c : act.candidates)
            {
                if (conditionalUnloadPassKi(act, c) != NO_UNIT)
                {
                    conditionalUnloadActors.push_back(act.canonicalSlot);
                    break;
                }
            }
        }
        const auto findActorSlotByEngineId = [&](std::int32_t engineId) -> int {
            const auto it = slotByEngineId.find(engineId);
            return it != slotByEngineId.end() ? it->second : -1;
        };
        UnifiedTeamEvaluator evaluator(problem, knowledge, field, properties, local, actingBoard,
                                       replayTariff, work, std::move(hqRankFn), std::move(buildSlotsFn),
                                       productionModel);

        const auto isNoopSameTurnUnload = [&](int passKi, TilePoint unloadTile) -> bool {
            if (passKi < 0 || static_cast<std::size_t>(passKi) >= local.units.size() ||
                unloadTile == INVALID_TILE)
                return false;
            const auto & pp = local.units[static_cast<std::size_t>(passKi)];
            if (!pp.present || pp.tile == INVALID_TILE)
                return false;
            if (unloadTile == pp.tile)
                return true;
            if (static_cast<std::size_t>(passKi) < slotByKi.size())
            {
                const int pSlot = slotByKi[static_cast<std::size_t>(passKi)];
                if (pSlot >= 0)
                {
                    const auto & pMember = problem.actors()[static_cast<std::size_t>(pSlot)];
                    if (std::ranges::any_of(pMember.candidates, [&](const MasterCandidate & c) {
                            return c.plannable && c.destination == unloadTile &&
                                !isTransportLoadBundle(c.source.bundle);
                        }))
                        return true;
                }
            }
            return evaluator.tilePathDistancePublic(passKi, pp.tile, unloadTile, false) <= std::max(1, pp.movement);
        };
        const auto isDisallowedNoopCondUnload = [&](const MasterActor & trAct, const MasterCandidate & c) -> bool {
            const int reqPassKi = conditionalUnloadPassKi(trAct, c);
            return reqPassKi != NO_UNIT && isNoopSameTurnUnload(reqPassKi, c.target);
        };
        const auto rawAllowedByPrior = std::move(allowedByPrior);
        allowedByPrior = [&](const std::vector<int> & team) -> bool {
            for (const int trSlot : conditionalUnloadActors)
            {
                const auto & trAct = problem.actors()[static_cast<std::size_t>(trSlot)];
                const int ch = team[static_cast<std::size_t>(trSlot)];
                if (ch < 0 || ch >= static_cast<int>(trAct.candidates.size())) continue;
                const auto & trCand = trAct.candidates[static_cast<std::size_t>(ch)];
                const int reqPassKi = conditionalUnloadPassKi(trAct, trCand);
                if (reqPassKi == NO_UNIT) continue;
                if (isNoopSameTurnUnload(reqPassKi, trCand.target))
                    return false;
                bool passLoaded = false;
                if (reqPassKi >= 0 && reqPassKi < static_cast<int>(slotByKi.size()))
                {
                    const int pSlot = slotByKi[static_cast<std::size_t>(reqPassKi)];
                    if (pSlot >= 0)
                    {
                        const auto & pAct = problem.actors()[static_cast<std::size_t>(pSlot)];
                        const int pCh = team[static_cast<std::size_t>(pSlot)];
                        if (pCh >= 0 && pCh < static_cast<int>(pAct.candidates.size()))
                        {
                            const auto & pCand = pAct.candidates[static_cast<std::size_t>(pCh)];
                            if (isTransportLoadBundle(pCand.source.bundle) && pCand.targetUnitId == trAct.engineUnitId)
                                passLoaded = true;
                        }
                    }
                }
                if (!passLoaded)
                    return false;
            }
            return rawAllowedByPrior(team);
        };

        const std::int64_t workBeforeSeeds = work;
        ReplyPassEvaluation bestEconEval;
        out.baselineScore = evaluator.evaluate(out.bestTeam, nullptr, &bestEconEval, {}, false);
        evaluator.commitLastEvalTransportTargets();
        out.bestScore = out.baselineScore;
        out.winningSeed = QStringLiteral("STARTING_TEAM");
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

        const int searchThreads = resolvedUnifiedThreadCount();
        std::vector<UnifiedTeamEvaluator::WorkerEvalScratch> workerScratches;
        std::vector<std::vector<int>> workerTrialBufs;
        std::vector<UnifiedTeamEvaluator::WorkerEvalResult> batchResults;

        static constexpr std::size_t UNIFIED_MIN_PARALLEL_BATCH = 4;
        const auto canParallelBatch = [&](std::size_t itemCount) -> bool {
            return itemCount >= UNIFIED_MIN_PARALLEL_BATCH && searchThreads > 1 &&
                   evaluator.evalCount() > 0 && evaluator.supportsParallelEval();
        };

        const auto ensureWorkerBuffers = [&](std::size_t itemCount) -> int {
            const int active = std::min<int>(searchThreads, std::max<int>(1, static_cast<int>(itemCount) / 2));
            const int target = std::clamp(active, 1, UNIFIED_HARD_MAX_THREADS);
            if (static_cast<int>(workerScratches.size()) < target)
            {
                const std::size_t prev = workerScratches.size();
                workerScratches.resize(static_cast<std::size_t>(target));
                for (std::size_t t = prev; t < workerScratches.size(); ++t)
                    workerScratches[t] = evaluator.createWorkerScratch();
            }
            if (static_cast<int>(workerTrialBufs.size()) < target)
                workerTrialBufs.resize(static_cast<std::size_t>(target));
            return target;
        };

        const auto evaluateBatchOnPool = [&](std::size_t itemCount,
                                             const UnifiedTeamScore * batchFloor,
                                             std::int64_t batchStartWork,
                                             auto && buildTrialAt) {
            const int activeThreads = ensureWorkerBuffers(itemCount);
            batchResults.resize(itemCount);
            UnifiedThreadPool::instance().parallelFor(
                static_cast<int>(itemCount), activeThreads,
                [&](int workerIdx, int itemIdx) {
                    auto & wTrial = workerTrialBufs[static_cast<std::size_t>(workerIdx)];
                    buildTrialAt(wTrial, static_cast<std::size_t>(itemIdx));
                    batchResults[static_cast<std::size_t>(itemIdx)] = evaluator.evaluateTeamConst(
                        wTrial, workerScratches[static_cast<std::size_t>(workerIdx)],
                        false, batchFloor, true, {}, true, batchStartWork, true);
                });
        };

        const auto resolveBatchItem = [&](UnifiedTeamEvaluator::WorkerEvalResult & res,
                                          std::span<const int> trial,
                                          const UnifiedTeamScore * currentFloor,
                                          const UnifiedTeamScore * batchFloor,
                                          std::int64_t batchStartWork,
                                          ReplyPassEvaluation & econOut,
                                          bool * usedWorkerOut = nullptr) -> UnifiedTeamScore {
            const bool workSafe = work >= res.workUsed + replayTariff &&
                                  batchStartWork - res.workUsed >= replayTariff;
            if (workSafe)
            {
                UnifiedTeamScore exactScore;
                std::int64_t exactWork = 0;
                int exactEvals = 0;
                int exactPruned = 0;
                if (evaluator.replayWorkerResultAgainstFloor(
                        res, currentFloor, batchFloor, exactScore, exactWork, exactEvals, exactPruned))
                {
                    evaluator.commitWorkerMetrics(exactWork, exactEvals, exactPruned);
                    if (exactScore.valid)
                        econOut = std::move(res.economicEval);
                    if (usedWorkerOut != nullptr)
                        *usedWorkerOut = true;
                    return exactScore;
                }
            }
            if (usedWorkerOut != nullptr)
                *usedWorkerOut = false;
            return evaluator.evaluate(trial, currentFloor, &econOut);
        };

        std::vector<int> trialBuf(out.bestTeam.size());
        const auto runParallelCandidates = [&](std::size_t itemCount,
                                               UnifiedTeamScore & floorScore,
                                               auto && checkBudget,
                                               auto && applyItem,
                                               auto && onBetter) {
            if (itemCount == 0 || !checkBudget())
                return;
            if (canParallelBatch(itemCount))
            {
                std::vector<std::size_t> validIndices;
                validIndices.reserve(itemCount);
                for (std::size_t i = 0; i < itemCount; ++i)
                {
                    trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                    applyItem(trialBuf, i);
                    if (allowedByPrior(trialBuf))
                        validIndices.push_back(i);
                }
                if (canParallelBatch(validIndices.size()))
                {
                    const UnifiedTeamScore batchFloor = floorScore;
                    const UnifiedTeamScore * batchFloorPtr = batchFloor.valid ? &batchFloor : nullptr;
                    const std::int64_t batchStartWork = work;
                    const std::vector<int> baseSnapshot = out.bestTeam;
                    evaluateBatchOnPool(validIndices.size(), batchFloorPtr, batchStartWork,
                                        [&](std::vector<int> & wTrial, std::size_t vi) {
                                            wTrial.assign(baseSnapshot.begin(), baseSnapshot.end());
                                            applyItem(wTrial, validIndices[vi]);
                                        });
                    for (std::size_t vi = 0; vi < validIndices.size(); ++vi)
                    {
                        if (!checkBudget())
                            break;
                        trialBuf.assign(baseSnapshot.begin(), baseSnapshot.end());
                        applyItem(trialBuf, validIndices[vi]);
                        ReplyPassEvaluation econEval;
                        bool usedWorker = false;
                        const UnifiedTeamScore * curFloor = floorScore.valid ? &floorScore : nullptr;
                        const auto score = resolveBatchItem(
                            batchResults[vi], trialBuf, curFloor, batchFloorPtr, batchStartWork, econEval, &usedWorker);
                        if (score.strictlyBetterThan(floorScore))
                        {
                            if (usedWorker)
                                evaluator.commitWorkerTransportTargets(batchResults[vi]);
                            else
                                evaluator.commitLastEvalTransportTargets();
                            if (!onBetter(validIndices[vi], trialBuf, score, std::move(econEval)))
                                break;
                        }
                    }
                    return;
                }
            }
            for (std::size_t i = 0; i < itemCount; ++i)
            {
                if (!checkBudget())
                    break;
                trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                applyItem(trialBuf, i);
                if (!allowedByPrior(trialBuf))
                    continue;
                ReplyPassEvaluation econEval;
                const UnifiedTeamScore * curFloor = floorScore.valid ? &floorScore : nullptr;
                const auto score = evaluator.evaluate(trialBuf, curFloor, &econEval);
                if (score.strictlyBetterThan(floorScore))
                {
                    evaluator.commitLastEvalTransportTargets();
                    if (!onBetter(i, trialBuf, score, std::move(econEval)))
                        break;
                }
            }
        };

        struct SeedEntry
        {
            std::vector<int> team;
            const char * label;
        };
        static constexpr std::size_t UNIFIED_INITIAL_SEED_COUNT = 4;
        std::vector<SeedEntry> seedEntries;
        seedEntries.reserve(UNIFIED_INITIAL_SEED_COUNT);
        const auto addSeedEntry = [&](std::vector<int> candidate, const char * label) {
            if (candidate == out.bestTeam || !allowedByPrior(candidate)) return;
            seedEntries.push_back({std::move(candidate), label});
        };
        addSeedEntry(buildSafeStockAndClearFactoriesSeed(problem, knowledge, properties, startingTeam, stockProposed, evaluator),
                     "SAFE_STOCK_AND_CLEAR_FACTORIES");
        addSeedEntry(buildDirectUnifiedSeed(problem, knowledge, properties, startingTeam, evaluator), "DIRECT_UNIFIED_SEED");
        addSeedEntry(buildCleanStockSeed(problem, startingTeam, stockProposed), "CLEAN_STOCK_AND_WAIT");
        addSeedEntry(buildAllWaitSeed(problem, startingTeam), "ALL_WAIT");

        if (canParallelBatch(seedEntries.size()))
        {
            const UnifiedTeamScore batchFloor = out.bestScore;
            const UnifiedTeamScore * batchFloorPtr = batchFloor.valid ? &batchFloor : nullptr;
            const std::int64_t batchStartWork = work;
            evaluateBatchOnPool(seedEntries.size(), batchFloorPtr, batchStartWork,
                                [&](std::vector<int> & wTrial, std::size_t idx) {
                                    wTrial = seedEntries[idx].team;
                                });
            for (std::size_t i = 0; i < seedEntries.size(); ++i)
            {
                if (seedEntries[i].team == out.bestTeam) continue;
                ReplyPassEvaluation econEval;
                bool usedWorker = false;
                const UnifiedTeamScore * curFloor = out.bestScore.valid ? &out.bestScore : nullptr;
                const auto score = resolveBatchItem(
                    batchResults[i], seedEntries[i].team, curFloor, batchFloorPtr, batchStartWork, econEval, &usedWorker);
                if (score.strictlyBetterThan(out.bestScore))
                {
                    if (usedWorker)
                        evaluator.commitWorkerTransportTargets(batchResults[i]);
                    else
                        evaluator.commitLastEvalTransportTargets();
                    out.bestTeam = std::move(seedEntries[i].team);
                    out.bestScore = score;
                    bestEconEval = std::move(econEval);
                    out.winningSeed = QString::fromLatin1(seedEntries[i].label);
                }
            }
        }
        else
        {
            for (auto & se : seedEntries)
            {
                if (se.team == out.bestTeam) continue;
                ReplyPassEvaluation econEval;
                const auto score = evaluator.evaluate(
                    se.team, out.bestScore.valid ? &out.bestScore : nullptr, &econEval);
                if (score.strictlyBetterThan(out.bestScore))
                {
                    evaluator.commitLastEvalTransportTargets();
                    out.bestTeam = std::move(se.team);
                    out.bestScore = score;
                    bestEconEval = std::move(econEval);
                    out.winningSeed = QString::fromLatin1(se.label);
                }
            }
        }
        if (!out.bestScore.valid)
        {
            out.evals = evaluator.evalCount();
            out.pruned = evaluator.prunedCount();
            return out;
        }
        // Re-tune the stock floor on the active winning seed so ALL_WAIT does not retain witness-reuse priority over active captures.
        if (out.winningSeed != QStringLiteral("STARTING_TEAM") && out.winningSeed != QStringLiteral("ALL_WAIT"))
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

        std::vector<TilePoint> friendlyFactories;
        std::vector<TilePoint> enemyFactories;
        std::vector<TilePoint> unownedProps;
        std::vector<TilePoint> unownedFactories;
        std::vector<TilePoint> friendlyRepairSites;
        for (const auto & prop : properties)
        {
            const Relation rel = knowledge.relation(prop.ownerId);
            const bool isEnemyProp = prop.ownerId != NO_OWNER &&
                (knowledge.observerId() == NO_OWNER ? true : rel == Relation::Enemy);
            if (prop.canProduce && prop.ownerId == knowledge.observerId())
                friendlyFactories.push_back({prop.x, prop.y});
            if (prop.canProduce && isEnemyProp)
                enemyFactories.push_back({prop.x, prop.y});
            if (prop.capturable && (prop.ownerId == NO_OWNER || isEnemyProp))
            {
                unownedProps.push_back({prop.x, prop.y});
                if (prop.canProduce)
                    unownedFactories.push_back({prop.x, prop.y});
            }
            if (prop.ownerId == knowledge.observerId())
            {
                const TilePoint site{prop.x, prop.y};
                const bool repairable = local.canRepairOnTerrain
                    ? std::ranges::any_of(problem.actors(), [&](const MasterActor & m) {
                          return local.canRepairOnTerrain(m.knowledgeUnitIndex, site);
                      })
                    : (!prop.canProduce || prop.repairTypeMask != 0);
                if (repairable)
                    friendlyRepairSites.push_back(site);
            }
        }
        std::vector<TilePoint> enemyPositions;
        for (const auto & pawn : local.units)
        {
            if (pawn.present && pawn.enemy && pawn.tile != INVALID_TILE)
                enemyPositions.push_back(pawn.tile);
        }

        const int gridW = std::max(0, local.width);
        const int gridH = std::max(0, local.height);
        const std::size_t gridCells = static_cast<std::size_t>(gridW) * static_cast<std::size_t>(gridH);
        const auto onSearchGrid = [&](TilePoint t) {
            return t.x >= 0 && t.y >= 0 && t.x < gridW && t.y < gridH;
        };
        const auto gridCell = [&](TilePoint t) {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(gridW) + static_cast<std::size_t>(t.x);
        };
        std::vector<std::uint8_t> friendlyFactoryMask(gridCells, 0);
        for (const TilePoint t : friendlyFactories)
        {
            if (onSearchGrid(t))
                friendlyFactoryMask[gridCell(t)] = 1;
        }
        std::vector<std::uint8_t> enemyFactoryMask(gridCells, 0);
        for (const TilePoint t : enemyFactories)
        {
            if (onSearchGrid(t))
                enemyFactoryMask[gridCell(t)] = 1;
        }
        const auto isFriendlyFactoryTile = [&](TilePoint t) -> bool {
            return onSearchGrid(t)
                ? (friendlyFactoryMask[gridCell(t)] != 0)
                : (std::ranges::find(friendlyFactories, t) != friendlyFactories.end());
        };
        const auto isEnemyFactoryTile = [&](TilePoint t) -> bool {
            return onSearchGrid(t)
                ? (enemyFactoryMask[gridCell(t)] != 0)
                : (std::ranges::find(enemyFactories, t) != enemyFactories.end());
        };
        bool hasActiveHazard = false;
        std::vector<std::uint8_t> activeHazardMask;
        std::vector<TilePoint> offGridHazards;
        for (const auto & bt : local.breakableTerrains)
        {
            if (!bt.hazardActiveE0 || bt.hazardDamageSteps <= 0 || bt.hazardTiles.empty())
                continue;
            if (!hasActiveHazard)
            {
                hasActiveHazard = true;
                activeHazardMask.assign(gridCells, 0);
            }
            for (const TilePoint ht : bt.hazardTiles)
            {
                if (onSearchGrid(ht))
                    activeHazardMask[gridCell(ht)] = 1;
                else
                    offGridHazards.push_back(ht);
            }
        }
        const auto isActiveHazardTile = [&](TilePoint t) -> bool {
            if (!hasActiveHazard)
                return false;
            return onSearchGrid(t)
                ? (activeHazardMask[gridCell(t)] != 0)
                : (std::ranges::find(offGridHazards, t) != offGridHazards.end());
        };
        std::vector<std::uint32_t> capturableDestStamp(gridCells, 0);
        std::uint32_t curCapStamp = 0;

        // Order slots: factory blockers & active cappers, exposed combat, capturing cappers & safe combat, surplus cappers.
        std::vector<int> order;
        order.reserve(problem.actors().size());
        for (const auto & member : problem.actors())
            if (unifiedCanChangeSlot(problem, member)) order.push_back(member.canonicalSlot);
        using SlotPrioKey = std::tuple<int, int, MilliFunds>;
        std::vector<SlotPrioKey> prioBySlot(problem.actors().size());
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
            const int curOpt = out.bestTeam[static_cast<std::size_t>(slot)];
            const bool onFactory = curOpt >= 0 && curOpt < static_cast<int>(member.candidates.size()) &&
                isFriendlyFactoryTile(member.candidates[static_cast<std::size_t>(curOpt)].origin);
            if (onFactory)
            {
                prioBySlot[static_cast<std::size_t>(slot)] = SlotPrioKey{0, unarmedOrder, -cost};
                continue;
            }
            if (member.stockRow != NO_STOCK_ROW)
            {
                static constexpr int ACTIVE_CAPPER_PRIORITY_TIER = 3;
                const bool canCaptureNow = std::ranges::any_of(member.candidates, [](const MasterCandidate & c) {
                    return c.plannable && c.capture.has_value();
                });
                prioBySlot[static_cast<std::size_t>(slot)] =
                    SlotPrioKey{canCaptureNow ? ACTIVE_CAPPER_PRIORITY_TIER : UNIFIED_SEARCH_MAX_SWEEPS, unarmedOrder, -cost};
                continue;
            }
            const bool exposedNow = curOpt >= 0 && curOpt < static_cast<int>(member.candidates.size()) &&
                ((member.candidates[static_cast<std::size_t>(curOpt)].source.replyFacts &&
                  member.candidates[static_cast<std::size_t>(curOpt)].source.replyFacts->tile &&
                  !member.candidates[static_cast<std::size_t>(curOpt)].source.replyFacts->tile->shooters.empty()) ||
                 isActiveHazardTile(member.candidates[static_cast<std::size_t>(curOpt)].destination));
            prioBySlot[static_cast<std::size_t>(slot)] = SlotPrioKey{exposedNow ? 1 : 2, unarmedOrder, -cost};
        }
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
            return prioBySlot[static_cast<std::size_t>(a)] < prioBySlot[static_cast<std::size_t>(b)];
        });

        // Generous budget up to 50 own actors; sharp cliff past 50.
        const int actorCount = static_cast<int>(order.size());
        const bool largeArmy = actorCount > UNIFIED_DIMINISHING_ACTOR_PIVOT;
        const int maxEvals = unifiedDynamicEvalBudget(actorCount);
        const int pairEvalReserve = std::max(UNIFIED_PAIR_PASS_EVAL_RESERVE, maxEvals / UNIFIED_PAIR_PASS_RESERVE_DIVISOR);
        const std::int64_t seedEvals = std::max(1, evaluator.evalCount());
        const std::int64_t perEvalWork = std::max<std::int64_t>(replayTariff, (workBeforeSeeds - work) / seedEvals);
        const std::int64_t pairWorkReserve = std::min(work / UNIFIED_WORK_RESERVE_DIVISOR, perEvalWork * pairEvalReserve);
        const int sweepEvalCap = std::max(1, maxEvals - pairEvalReserve);
        const std::int64_t sweepWorkFloor = replayTariff + pairWorkReserve;
        const int maxSweeps = !largeArmy
            ? UNIFIED_SEARCH_MAX_SWEEPS : UNIFIED_SEARCH_LARGE_ARMY_SWEEPS;
        const std::size_t fullFireCap = !largeArmy
            ? UNIFIED_MAX_FIRE_CANDIDATES : UNIFIED_LARGE_ARMY_FIRE_CANDIDATES;
        const std::size_t fullPosCap = !largeArmy
            ? UNIFIED_MAX_POSITIONAL_CANDIDATES : UNIFIED_LARGE_ARMY_POSITIONAL_CANDIDATES;
        const std::size_t vacatePartnerLimit = !largeArmy
            ? UNIFIED_VACATE_PARTNER_LIMIT : UNIFIED_LARGE_ARMY_VACATE_PARTNER_LIMIT;
        const std::size_t screenCandidateLimit = !largeArmy
            ? UNIFIED_SCREEN_CANDIDATE_LIMIT : UNIFIED_LARGE_ARMY_SCREEN_CANDIDATE_LIMIT;

        IncrementalTeamIndex teamIndex(problem, knowledge, local, out.bestTeam);
        const auto setBestTeam = [&](std::span<const int> nextTeam) {
            out.bestTeam.assign(nextTeam.begin(), nextTeam.end());
            teamIndex.syncTeam(out.bestTeam);
        };
        const auto setBestTeamSlot = [&](int slot, int opt) {
            out.bestTeam[static_cast<std::size_t>(slot)] = opt;
            teamIndex.updateSlot(slot, opt);
        };
        std::uint64_t econEvalVersion = 1;
        const auto setBestEconEval = [&](ReplyPassEvaluation nextEval) {
            bestEconEval = std::move(nextEval);
            ++econEvalVersion;
        };
        trialBuf.resize(out.bestTeam.size());

        struct CachedThreatEntry
        {
            MilliFunds stake{0};
            TilePoint tile{INVALID_TILE};
            int ownerSlot{-1};
        };
        std::uint64_t cachedThreatVersion = 0;
        std::vector<CachedThreatEntry> cachedThreatEntries;
        std::uint64_t cachedFiringTilesVersion = 0;
        std::vector<TilePoint> cachedUniqueFiringTiles;

        const auto targetHpStepsFor = [&](std::int32_t engineId) -> std::int32_t {
            return teamIndex.targetHpStepsFor(engineId);
        };
        const auto isSafeForBestTeam = [&](const MasterCandidate & c, int skipSlot) {
            return teamIndex.isSafe(c, skipSlot);
        };
        const auto isSafeCand = [&](const MasterCandidate & c) {
            return teamIndex.isSafe(c, NO_REPLY_PASS_ACTOR);
        };
        const auto breakthroughDepsMetBest = [&](int skipSlot, const MasterCandidate & c) -> bool {
            if (teamIndex.breakthroughDepsMet(skipSlot, c))
                return true;
            // Accept sequential-defense-drop kills confirmed lethal in bestEconEval when skipSlot is not a shooter on reqId.
            for (const std::int32_t reqId : c.requiredKilledEnemyIds)
            {
                const int tKi = teamIndex.findKiByEngineId(reqId);
                std::int32_t dmg = 0;
                if (tKi >= 0 && tKi < static_cast<int>(teamIndex.teamNonCyclicDmgByKi.size()))
                    dmg = teamIndex.teamNonCyclicDmgByKi[static_cast<std::size_t>(tKi)];
                else if (const auto it = teamIndex.extraNonCyclicDmgByEngineId.find(reqId);
                         it != teamIndex.extraNonCyclicDmgByEngineId.end())
                    dmg = it->second;
                const bool skipShootsReq = skipSlot >= 0 &&
                    skipSlot < static_cast<int>(teamIndex.slotTargetEngineId.size()) &&
                    teamIndex.slotTargetEngineId[static_cast<std::size_t>(skipSlot)] == reqId;
                if (skipShootsReq && teamIndex.slotSelfReq[static_cast<std::size_t>(skipSlot)] == 0)
                    dmg -= teamIndex.slotFireDmg[static_cast<std::size_t>(skipSlot)];
                const std::int32_t hp = (tKi >= 0 && tKi < static_cast<int>(teamIndex.targetHpByKi.size()))
                    ? teamIndex.targetHpByKi[static_cast<std::size_t>(tKi)]
                    : targetHpStepsFor(reqId);
                if (dmg >= hp)
                    continue;
                if (!skipShootsReq && tKi >= 0)
                {
                    if (const auto it = bestEconEval.enemyAfterOwn.find(tKi);
                        it != bestEconEval.enemyAfterOwn.end() && it->second <= 0.0)
                        continue;
                }
                return false;
            }
            return true;
        };
        const auto isProtectedPartialCapperAt = [&](const MasterActor & member, TilePoint targetTile) -> bool {
            const int stayCapOpt = findStayCaptureCandidate(member);
            if (stayCapOpt == NO_CANDIDATE)
                return false;
            const TilePoint originTile = member.candidates[static_cast<std::size_t>(stayCapOpt)].origin;
            if (originTile != targetTile)
                return false;
            const int ki = member.knowledgeUnitIndex;
            if (member.stockRow == NO_STOCK_ROW || ki < 0 ||
                static_cast<std::size_t>(ki) >= knowledge.units().size() ||
                knowledge.units()[static_cast<std::size_t>(ki)].capturePoints <= 0)
                return false;
            const bool onUnownedProp = std::ranges::any_of(properties, [&](const PropertyFacts & p) {
                const Relation rel = knowledge.relation(p.ownerId);
                return p.capturable && TilePoint{p.x, p.y} == originTile &&
                    p.ownerId != knowledge.observerId() && rel != Relation::Allied;
            });
            if (!onUnownedProp)
                return false;
            const int slot = member.canonicalSlot;
            if (bestEconEval.valued() && slot >= 0 && slot < static_cast<int>(out.bestTeam.size()) &&
                out.bestTeam[static_cast<std::size_t>(slot)] == stayCapOpt)
            {
                for (const auto & ae : bestEconEval.actors)
                {
                    if (ae.actorSlot == slot)
                        return ae.stepsAfterReply > 0;
                }
            }
            return stayCaptureSurvivesE0(
                member.candidates[static_cast<std::size_t>(stayCapOpt)], &teamIndex, slot);
        };
        struct KeyedFireScratch
        {
            MilliFunds key{0};
            bool safe{false};
            std::size_t origIndex{0};
            int opt{0};
        };
        using PosRankTuple = std::tuple<int, int, int, int, int>;
        using StagingKeyTuple = std::tuple<int, MilliFunds, int, int, int, int, int>;
        std::vector<std::uint8_t> slSeen;
        std::vector<int> slFires;
        std::vector<int> slPositionals;
        std::vector<TilePoint> slOffGridCapturableDests;
        std::vector<KeyedFireScratch> slKeyedFires;
        std::vector<int> slSeenFireTargets;
        std::vector<int> slSafePositionals;
        std::vector<int> slExposedPositionals;
        std::vector<PosRankTuple> slExposedRanks;
        std::vector<std::pair<PosRankTuple, std::size_t>> slPosKeyed;
        std::vector<int> slPosSorted;
        std::vector<std::pair<StagingKeyTuple, int>> slStagingRanked;

        const auto shortlistForActor = [&](const MasterActor & member, int slot, int currentOpt,
                                           std::size_t maxFires, std::size_t maxPositional) {
            std::vector<int> picked;
            slSeen.assign(member.candidates.size(), 0);
            const auto addOpt = [&](int opt) {
                if (opt < 0 || opt >= static_cast<int>(member.candidates.size()) || opt == currentOpt ||
                    slSeen[static_cast<std::size_t>(opt)] != 0)
                    return;
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (!c.plannable || !breakthroughDepsMetBest(slot, c) ||
                    teamIndex.destinationTaken(out.bestTeam, slot, c.destination))
                    return;
                slSeen[static_cast<std::size_t>(opt)] = 1;
                picked.push_back(opt);
            };
            // Always keep stock proposal, active partial stay-capture, in-place capture (or wait), and every capture option.
            if (!stockProposed.empty() && slot < static_cast<int>(stockProposed.size()))
                addOpt(stockProposed[static_cast<std::size_t>(slot)]);
            if (member.stockRow != NO_STOCK_ROW && member.knowledgeUnitIndex >= 0 &&
                static_cast<std::size_t>(member.knowledgeUnitIndex) < knowledge.units().size() &&
                knowledge.units()[static_cast<std::size_t>(member.knowledgeUnitIndex)].capturePoints > 0)
            {
                addOpt(findStayCaptureCandidate(member));
            }
            const int holdOpt = findInPlaceHoldOrCaptureCandidate(member);
            addOpt(holdOpt);
            if (holdOpt == NO_CANDIDATE || !member.candidates[static_cast<std::size_t>(holdOpt)].capture.has_value() ||
                !isSafeCand(member.candidates[static_cast<std::size_t>(holdOpt)]))
                addOpt(findInPlaceWaitCandidate(member));
            slFires.clear();
            slPositionals.clear();
            slOffGridCapturableDests.clear();
            auto & fires = slFires;
            auto & positionals = slPositionals;
            auto & offGridCapturableDests = slOffGridCapturableDests;
            std::size_t servicePicked = 0;
            bool hasCapturableDests = false;
            if (member.stockRow != NO_STOCK_ROW)
            {
                if (++curCapStamp == 0)
                {
                    std::fill(capturableDestStamp.begin(), capturableDestStamp.end(), 0);
                    curCapStamp = 1;
                }
                for (const auto & c : member.candidates)
                {
                    if (c.plannable && c.capture.has_value())
                    {
                        hasCapturableDests = true;
                        if (onSearchGrid(c.destination))
                            capturableDestStamp[gridCell(c.destination)] = curCapStamp;
                        else
                            offGridCapturableDests.push_back(c.destination);
                    }
                }
            }
            const auto isCapturableDest = [&](TilePoint t) -> bool {
                if (!hasCapturableDests) return false;
                if (onSearchGrid(t)) return capturableDestStamp[gridCell(t)] == curCapStamp;
                return std::ranges::find(offGridCapturableDests, t) != offGridCapturableDests.end();
            };
            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
            {
                if (opt == currentOpt || slSeen[static_cast<std::size_t>(opt)] != 0) continue;
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (!c.plannable || !breakthroughDepsMetBest(slot, c))
                    continue;
                if (isTransportLoadBundle(c.source.bundle) || isSupportBundle(c.source.bundle))
                {
                    const std::size_t before = picked.size();
                    addOpt(opt);
                    if (picked.size() > before)
                        ++servicePicked;
                    continue;
                }
                if (isTransportUnloadBundle(c.source.bundle))
                {
                    const int reqPassKi = conditionalUnloadPassKi(member, c);
                    if (reqPassKi != NO_UNIT)
                    {
                        bool passLoaded = false;
                        if (reqPassKi >= 0 && reqPassKi < static_cast<int>(slotByKi.size()))
                        {
                            const int pSlot = slotByKi[static_cast<std::size_t>(reqPassKi)];
                            if (pSlot >= 0)
                            {
                                const auto & pAct = problem.actors()[static_cast<std::size_t>(pSlot)];
                                const int pCh = out.bestTeam[static_cast<std::size_t>(pSlot)];
                                if (pCh >= 0 && pCh < static_cast<int>(pAct.candidates.size()))
                                {
                                    const auto & pCand = pAct.candidates[static_cast<std::size_t>(pCh)];
                                    if (isTransportLoadBundle(pCand.source.bundle) && pCand.targetUnitId == member.engineUnitId)
                                        passLoaded = true;
                                }
                            }
                        }
                        if (!passLoaded || isNoopSameTurnUnload(reqPassKi, c.target)) continue;
                    }
                    if (!teamIndex.destinationTaken(out.bestTeam, slot, c.destination) &&
                        !teamIndex.destinationTaken(out.bestTeam, slot, c.target))
                    {
                        const std::size_t before = picked.size();
                        addOpt(opt);
                        if (picked.size() > before)
                            ++servicePicked;
                    }
                    continue;
                }
                if (teamIndex.destinationTaken(out.bestTeam, slot, c.destination))
                    continue;
                if (c.capture.has_value())
                    addOpt(opt);
                else if (c.targetUnitId != NO_UNIT)
                    fires.push_back(opt);
                else if (isEnemyFactoryTile(c.destination))
                    addOpt(opt);
                else if (!isCapturableDest(c.destination))
                    positionals.push_back(opt);
            }
            const auto fireKey = [&](const MasterCandidate & c) -> MilliFunds {
                if (isTerrainTargetId(c.targetUnitId))
                    return std::max(c.immediateValue.economicValue, evaluator.breakableTerrainStake(c.targetUnitId));
                return c.immediateValue.economicValue;
            };
            if (fires.size() > 1)
            {
                slKeyedFires.clear();
                slKeyedFires.reserve(fires.size());
                for (std::size_t i = 0; i < fires.size(); ++i)
                {
                    const int opt = fires[i];
                    const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                    slKeyedFires.push_back({fireKey(c), isSafeCand(c), i, opt});
                }
                std::sort(slKeyedFires.begin(), slKeyedFires.end(), [](const KeyedFireScratch & a, const KeyedFireScratch & b) {
                    if (a.key != b.key) return a.key > b.key;
                    if (a.safe != b.safe) return a.safe > b.safe;
                    return a.origIndex < b.origIndex;
                });
                for (std::size_t i = 0; i < slKeyedFires.size(); ++i)
                    fires[i] = slKeyedFires[i].opt;
            }
            slSeenFireTargets.clear();
            std::size_t firesPicked = 0;
            for (const int opt : fires)
            {
                if (firesPicked >= maxFires) break;
                const int tid = member.candidates[static_cast<std::size_t>(opt)].targetUnitId;
                if (std::ranges::find(slSeenFireTargets, tid) != slSeenFireTargets.end()) continue;
                slSeenFireTargets.push_back(tid);
                const std::size_t beforeSz = picked.size();
                addOpt(opt);
                if (picked.size() > beforeSz)
                    ++firesPicked;
            }
            for (const int opt : fires)
            {
                if (firesPicked >= maxFires) break;
                const std::size_t beforeSz = picked.size();
                addOpt(opt);
                if (picked.size() > beforeSz)
                    ++firesPicked;
            }

            const int ki = member.knowledgeUnitIndex;
            const auto [uMinR, uMaxR] = evaluator.unitRangePublic(ki);
            const bool indirectActor = member.stockRow == NO_STOCK_ROW && uMinR > 1;
            const auto & actorEnemies = evaluator.enemyPositionsFor(ki);
            const std::vector<TilePoint> liveActorEnemies = indirectActor
                ? evaluator.liveEnemyPositionsFor(ki, out.bestTeam)
                : std::vector<TilePoint>{};
            const bool hasDeadF0Enemies = indirectActor && !liveActorEnemies.empty() && liveActorEnemies.size() < actorEnemies.size();
            const bool isTransportActor = ki >= 0 && ki < static_cast<int>(local.units.size()) &&
                local.units[static_cast<std::size_t>(ki)].transportCapacity &&
                local.units[static_cast<std::size_t>(ki)].loadingPlace > 0 &&
                evaluator.hasFriendlyTransports();
            const TilePoint trWinningTarget = isTransportActor
                ? evaluator.transportWinningTarget(ki)
                : INVALID_TILE;
            const auto posRank = [&](int opt) {
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                const int offFactory = isFriendlyFactoryTile(c.destination) ? 0 : 1;
                int inRing = 0;
                int screenContacts = 0;
                if (indirectActor && !liveActorEnemies.empty())
                {
                    const bool ring = std::ranges::any_of(liveActorEnemies, [&](TilePoint e) {
                        const int d = manhattanDistance(c.destination, e);
                        return d >= uMinR && d <= uMaxR;
                    });
                    const bool jammed = evaluator.isJammedInReachableBlindSpot(ki, c.destination, uMinR, out.bestTeam);
                    inRing = jammed ? -1 : (ring ? 1 : 0);
                    if (!jammed)
                        screenContacts = evaluator.indirectScreenContactCount(ki, c.destination, out.bestTeam);
                }
                int minDist = 0;
                if (member.stockRow == NO_STOCK_ROW)
                {
                    if (!actorEnemies.empty())
                    {
                        minDist = evaluator.enemyPathDistance(ki, c.destination);
                        if (indirectActor && hasDeadF0Enemies && minDist == 0)
                        {
                            int liveMin = UNIFIED_UNREACHABLE_COST;
                            for (const TilePoint e : liveActorEnemies)
                                liveMin = std::min(liveMin, evaluator.attackRingPathCostPublic(ki, c.destination, e, uMinR, uMaxR));
                            if (liveMin < UNIFIED_UNREACHABLE_COST)
                                minDist = liveMin;
                        }
                    }
                    else if (!unownedProps.empty())
                    {
                        minDist = evaluator.combatObjectivePathDistance(ki, c.destination);
                    }
                }
                else if (!unownedProps.empty())
                {
                    minDist = evaluator.unownedPropertyPathDistance(ki, c.destination);
                }
                else if (!actorEnemies.empty())
                {
                    minDist = evaluator.enemyPathDistance(ki, c.destination);
                }
                if (minDist >= UNIFIED_UNREACHABLE_COST && evaluator.hasFriendlyTransports())
                    minDist = evaluator.transportObjectivePathDistance(ki, c.destination);
                if (isTransportActor)
                {
                    const int trDist = trWinningTarget != INVALID_TILE
                        ? evaluator.transportPathDistanceToTarget(ki, c.destination, trWinningTarget)
                        : evaluator.transportObjectivePathDistance(ki, c.destination);
                    if (trDist < UNIFIED_UNREACHABLE_COST)
                        minDist = trDist;
                }
                const int stars = (local.defense && ki >= 0 && ki < static_cast<int>(local.units.size()))
                    ? local.defense(ki, c.destination).stars : 0;
                return PosRankTuple{offFactory, inRing, screenContacts, -minDist, stars};
            };
            slSafePositionals.clear();
            slExposedPositionals.clear();
            auto & safePositionals = slSafePositionals;
            auto & exposedPositionals = slExposedPositionals;
            safePositionals.reserve(positionals.size());
            for (const int opt : positionals)
            {
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (isSafeCand(c) && !isActiveHazardTile(c.destination))
                    safePositionals.push_back(opt);
                else
                    exposedPositionals.push_back(opt);
            }
            const auto sortByPosRank = [&](std::vector<int> & list, std::vector<PosRankTuple> * outRanks) {
                slPosKeyed.clear();
                slPosKeyed.reserve(list.size());
                for (std::size_t i = 0; i < list.size(); ++i)
                    slPosKeyed.emplace_back(posRank(list[i]), i);
                std::sort(slPosKeyed.begin(), slPosKeyed.end(), [](const auto & a, const auto & b) {
                    return a.first != b.first ? (a.first > b.first) : (a.second < b.second);
                });
                slPosSorted.clear();
                slPosSorted.reserve(list.size());
                if (outRanks != nullptr)
                {
                    outRanks->clear();
                    outRanks->reserve(list.size());
                }
                for (const auto & [r, idx] : slPosKeyed)
                {
                    slPosSorted.push_back(list[idx]);
                    if (outRanks != nullptr)
                        outRanks->push_back(r);
                }
                list.assign(slPosSorted.begin(), slPosSorted.end());
            };
            slExposedRanks.clear();
            auto & exposedRanks = slExposedRanks;
            sortByPosRank(safePositionals, nullptr);
            sortByPosRank(exposedPositionals, &exposedRanks);
            // Keep directional diversity (factory approach, repair/fuel-return retreat, support escort, F1 backup staging).
            const bool isDamaged = ki >= 0 && ki < static_cast<int>(knowledge.units().size()) &&
                knowledge.units()[static_cast<std::size_t>(ki)].hpRounded < UNIT_HP_STEPS;
            bool needsFuelReturn = false;
            if (ki >= 0 && ki < static_cast<int>(local.units.size()))
            {
                const auto & up = local.units[static_cast<std::size_t>(ki)];
                if (up.maxFuel > 0 && up.dailyFuelCost > 0)
                {
                    const int originRepDist = !friendlyRepairSites.empty()
                        ? evaluator.repairPathDistance(ki, up.tile) : UNIFIED_UNREACHABLE_COST;
                    const int moveStep = std::max(1, up.movement);
                    const int fuelMargin = (moveStep + up.dailyFuelCost) * 2;
                    const int returnNeed = originRepDist < UNIFIED_UNREACHABLE_COST
                        ? (originRepDist + ((originRepDist + moveStep - 1) / moveStep) * up.dailyFuelCost)
                        : up.maxFuel;
                    needsFuelReturn = up.fuel <= returnNeed + fuelMargin;
                }
            }
            if (!friendlyRepairSites.empty() && (isDamaged || needsFuelReturn))
            {
                const auto pickBestRepairFrom = [&](const std::vector<int> & pool) {
                    int bestRepairOpt = NO_CANDIDATE;
                    auto bestRepairKey = std::tuple{std::numeric_limits<int>::max(), std::numeric_limits<int>::min(),
                                                    std::numeric_limits<int>::max()};
                    for (const int opt : pool)
                    {
                        const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                        const int d = evaluator.repairPathDistance(ki, c.destination);
                        const int stars = (local.defense && ki >= 0 && ki < static_cast<int>(local.units.size()))
                            ? local.defense(ki, c.destination).stars : 0;
                        const int eDist = !actorEnemies.empty() ? evaluator.enemyPathDistance(ki, c.destination) : 0;
                        const auto key = std::tuple{d, -stars, eDist};
                        if (key < bestRepairKey)
                        {
                            bestRepairKey = key;
                            bestRepairOpt = opt;
                        }
                    }
                    if (bestRepairOpt != NO_CANDIDATE)
                        addOpt(bestRepairOpt);
                };
                if (!safePositionals.empty())
                    pickBestRepairFrom(safePositionals);
                if (needsFuelReturn && !exposedPositionals.empty())
                    pickBestRepairFrom(exposedPositionals);
            }
            if (needsFuelReturn && !positionals.empty())
            {
                int bestSupOpt = NO_CANDIDATE;
                int bestSupDist = std::numeric_limits<int>::max();
                for (std::size_t sKi = 0; sKi < local.units.size(); ++sKi)
                {
                    if (static_cast<int>(sKi) == ki)
                        continue;
                    const auto & sp = local.units[sKi];
                    if (!sp.present || sp.enemy || !sp.supportsUnits || sp.tile == INVALID_TILE)
                        continue;
                    for (const int opt : (!safePositionals.empty() ? safePositionals : exposedPositionals))
                    {
                        const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                        const int d = manhattanDistance(c.destination, sp.tile);
                        if (d < bestSupDist)
                        {
                            bestSupDist = d;
                            bestSupOpt = opt;
                        }
                    }
                }
                if (bestSupOpt != NO_CANDIDATE)
                    addOpt(bestSupOpt);
            }
            if (ki >= 0 && ki < static_cast<int>(local.units.size()) &&
                (local.units[static_cast<std::size_t>(ki)].supportsUnits ||
                 local.units[static_cast<std::size_t>(ki)].autoRation) && !safePositionals.empty())
            {
                int bestNeedOpt = NO_CANDIDATE;
                std::tuple<int, int, int, MilliFunds> bestNeedKey{
                    std::numeric_limits<int>::max(), std::numeric_limits<int>::max(),
                    std::numeric_limits<int>::max(), 0};
                int bestFollowOpt = NO_CANDIDATE;
                std::tuple<int, int, MilliFunds> bestFollowKey{
                    std::numeric_limits<int>::max(), std::numeric_limits<int>::max(), 0};
                for (std::size_t aKi = 0; aKi < local.units.size(); ++aKi)
                {
                    if (static_cast<int>(aKi) == ki)
                        continue;
                    const auto & ap = local.units[aKi];
                    if (!ap.present || ap.enemy || ap.carrying || ap.tile == INVALID_TILE)
                        continue;
                    TilePoint aPos = ap.tile;
                    if (aKi < slotByKi.size() && slotByKi[aKi] >= 0)
                    {
                        const int aSlot = slotByKi[aKi];
                        const auto & aAct = problem.actors()[static_cast<std::size_t>(aSlot)];
                        const int aCh = out.bestTeam[static_cast<std::size_t>(aSlot)];
                        if (aCh >= 0 && aCh < static_cast<int>(aAct.candidates.size()))
                        {
                            const auto & aCand = aAct.candidates[static_cast<std::size_t>(aCh)];
                            if (isTransportLoadBundle(aCand.source.bundle))
                                continue;
                            aPos = aCand.destination;
                        }
                    }
                    const int concededRank = evaluator.isUnitConceded(static_cast<int>(aKi)) ? 1 : 0;
                    const bool lowFuel = ap.maxFuel > 0 && ap.dailyFuelCost > 0 && ap.fuel * 2 <= ap.maxFuel;
                    const bool damaged = ap.realHp > 0.0 && ceilHpSteps(ap.realHp) < UNIT_HP_STEPS;
                    if (lowFuel || damaged)
                    {
                        for (const int opt : safePositionals)
                        {
                            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                            const int d = manhattanDistance(c.destination, aPos);
                            const auto key = std::tuple{concededRank, lowFuel ? 0 : 1, d, -ap.replacementCost};
                            if (key < bestNeedKey)
                            {
                                bestNeedKey = key;
                                bestNeedOpt = opt;
                            }
                        }
                    }
                    else if (ap.hasNativeWeapon && (ap.maxFuel > 0 || !ap.maxAmmoByWeapon.empty()))
                    {
                        for (const int opt : safePositionals)
                        {
                            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                            const int d = manhattanDistance(c.destination, aPos);
                            const auto key = std::tuple{concededRank, d, -ap.replacementCost};
                            if (key < bestFollowKey)
                            {
                                bestFollowKey = key;
                                bestFollowOpt = opt;
                            }
                        }
                    }
                }
                if (bestNeedOpt != NO_CANDIDATE)
                    addOpt(bestNeedOpt);
                else if (bestFollowOpt != NO_CANDIDATE)
                    addOpt(bestFollowOpt);
            }
            if (member.stockRow == NO_STOCK_ROW && !bestEconEval.shots.empty() &&
                ki >= 0 && ki < static_cast<int>(local.units.size()))
            {
                if (uMinR <= 1 && !safePositionals.empty())
                {
                    const int uMove = std::max(0, local.units[static_cast<std::size_t>(ki)].movement);
                    if (uMove > 0)
                    {
                        if (cachedThreatVersion != econEvalVersion)
                        {
                            cachedThreatEntries.clear();
                            cachedThreatEntries.reserve(bestEconEval.shots.size() * 2);
                            for (const auto & s : bestEconEval.shots)
                            {
                                const MilliFunds stake = std::max<MilliFunds>(0, s.targetCapital - s.counterCapital);
                                if (s.firingTile != INVALID_TILE)
                                    cachedThreatEntries.push_back({stake, s.firingTile, -1});
                                if (s.target < bestEconEval.actors.size())
                                {
                                    const auto & hitAct = bestEconEval.actors[s.target];
                                    if (hitAct.actorSlot >= 0 &&
                                        hitAct.actorSlot < static_cast<int>(problem.actors().size()))
                                    {
                                        const auto & hitMem = problem.actors()[static_cast<std::size_t>(hitAct.actorSlot)];
                                        if (hitAct.candidateIndex >= 0 &&
                                            hitAct.candidateIndex < static_cast<int>(hitMem.candidates.size()))
                                        {
                                            cachedThreatEntries.push_back(
                                                {stake,
                                                 hitMem.candidates[static_cast<std::size_t>(hitAct.candidateIndex)].destination,
                                                 hitAct.actorSlot});
                                        }
                                    }
                                }
                            }
                            std::stable_sort(cachedThreatEntries.begin(), cachedThreatEntries.end(),
                                             [](const CachedThreatEntry & a, const CachedThreatEntry & b) {
                                                 return a.stake > b.stake;
                                             });
                            cachedThreatVersion = econEvalVersion;
                        }
                        std::array<TilePoint, UNIFIED_F1_BACKUP_THREAT_LIMIT> uniqueThreats{};
                        std::size_t uniqueThreatCount = 0;
                        for (const auto & entry : cachedThreatEntries)
                        {
                            if (entry.ownerSlot == slot)
                                continue;
                            bool dup = false;
                            for (std::size_t ui = 0; ui < uniqueThreatCount; ++ui)
                            {
                                if (uniqueThreats[ui] == entry.tile)
                                {
                                    dup = true;
                                    break;
                                }
                            }
                            if (!dup)
                                uniqueThreats[uniqueThreatCount++] = entry.tile;
                            if (uniqueThreatCount >= UNIFIED_F1_BACKUP_THREAT_LIMIT)
                                break;
                        }
                        for (std::size_t ui = 0; ui < uniqueThreatCount; ++ui)
                        {
                            const TilePoint t = uniqueThreats[ui];
                            int bestCloseOpt = NO_CANDIDATE;
                            auto bestCloseKey = std::tuple{std::numeric_limits<int>::min(),
                                                           std::numeric_limits<int>::min(),
                                                           std::numeric_limits<int>::min()};
                            int bestDefOpt = NO_CANDIDATE;
                            auto bestDefKey = std::tuple{std::numeric_limits<int>::min(),
                                                         std::numeric_limits<int>::min(),
                                                         std::numeric_limits<int>::min()};
                            for (const int opt : safePositionals)
                            {
                                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                                const int tDist = evaluator.attackRingPathCostPublic(ki, c.destination, t, uMinR, uMaxR);
                                if (tDist > uMove)
                                    continue;
                                const int stars = local.defense ? local.defense(ki, c.destination).stars : 0;
                                const int eDist = !actorEnemies.empty() ? evaluator.enemyPathDistance(ki, c.destination) : 0;
                                const auto closeKey = std::tuple{-tDist, stars, -eDist};
                                if (closeKey > bestCloseKey)
                                {
                                    bestCloseKey = closeKey;
                                    bestCloseOpt = opt;
                                }
                                const auto defKey = std::tuple{stars, -tDist, -eDist};
                                if (defKey > bestDefKey)
                                {
                                    bestDefKey = defKey;
                                    bestDefOpt = opt;
                                }
                            }
                            if (bestCloseOpt != NO_CANDIDATE)
                                addOpt(bestCloseOpt);
                            if (bestDefOpt != NO_CANDIDATE)
                                addOpt(bestDefOpt);
                        }
                    }
                }
                else if (uMinR > 1 && !positionals.empty())
                {
                    // Static unblocked isSafeCand marks screened front-line indirect posts exposed, so scan all positionals.
                    if (cachedFiringTilesVersion != econEvalVersion)
                    {
                        std::vector<std::pair<MilliFunds, TilePoint>> firingTiles;
                        firingTiles.reserve(bestEconEval.shots.size());
                        for (const auto & s : bestEconEval.shots)
                        {
                            if (s.firingTile == INVALID_TILE)
                                continue;
                            const MilliFunds stake = std::max<MilliFunds>(0, s.targetCapital - s.counterCapital);
                            firingTiles.emplace_back(stake, s.firingTile);
                        }
                        std::stable_sort(firingTiles.begin(), firingTiles.end(), [](const auto & a, const auto & b) {
                            return a.first > b.first;
                        });
                        cachedUniqueFiringTiles.clear();
                        for (const auto & [stake, ft] : firingTiles)
                        {
                            (void)stake;
                            if (std::ranges::find(cachedUniqueFiringTiles, ft) == cachedUniqueFiringTiles.end())
                                cachedUniqueFiringTiles.push_back(ft);
                            if (cachedUniqueFiringTiles.size() >= UNIFIED_F1_BACKUP_THREAT_LIMIT)
                                break;
                        }
                        cachedFiringTilesVersion = econEvalVersion;
                    }
                    for (const TilePoint ft : cachedUniqueFiringTiles)
                    {
                        int bestCoverOpt = NO_CANDIDATE;
                        auto bestCoverKey = std::tuple{std::numeric_limits<int>::min(), std::numeric_limits<int>::min(),
                                                       std::numeric_limits<int>::min(), std::numeric_limits<int>::min(),
                                                       std::numeric_limits<int>::min()};
                        int bestSafeCoverOpt = NO_CANDIDATE;
                        auto bestSafeCoverKey = std::tuple{std::numeric_limits<int>::min(), std::numeric_limits<int>::min(),
                                                           std::numeric_limits<int>::min(), std::numeric_limits<int>::min()};
                        for (const int opt : positionals)
                        {
                            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                            const int dist = manhattanDistance(c.destination, ft);
                            if (dist < uMinR || dist > uMaxR)
                                continue;
                            if (evaluator.isJammedInReachableBlindSpot(ki, c.destination, uMinR, out.bestTeam))
                                continue;
                            const int offFactory = isFriendlyFactoryTile(c.destination) ? 0 : 1;
                            int coveredCount = 0;
                            for (const TilePoint uft : cachedUniqueFiringTiles)
                            {
                                const int d = manhattanDistance(c.destination, uft);
                                if (d >= uMinR && d <= uMaxR)
                                    ++coveredCount;
                            }
                            const int safe = isSafeCand(c) ? 1 : 0;
                            const int stars = local.defense ? local.defense(ki, c.destination).stars : 0;
                            const int contacts = evaluator.indirectScreenContactCount(ki, c.destination, out.bestTeam);
                            const auto key = std::tuple{offFactory, coveredCount, safe, stars, contacts};
                            if (key > bestCoverKey)
                            {
                                bestCoverKey = key;
                                bestCoverOpt = opt;
                            }
                            if (safe != 0)
                            {
                                const auto safeKey = std::tuple{offFactory, coveredCount, stars, contacts};
                                if (safeKey > bestSafeCoverKey)
                                {
                                    bestSafeCoverKey = safeKey;
                                    bestSafeCoverOpt = opt;
                                }
                            }
                        }
                        if (bestCoverOpt != NO_CANDIDATE)
                            addOpt(bestCoverOpt);
                        if (bestSafeCoverOpt != NO_CANDIDATE)
                            addOpt(bestSafeCoverOpt);
                    }
                }
            }
            // Keep top approach tiles toward distinct secondary enemy fronts so multi-front units are never truncated to one front.
            if (member.stockRow == NO_STOCK_ROW || evaluator.isUnitConceded(ki))
            {
                for (const TilePoint anchor : evaluator.alternateFrontAnchorsFor(ki))
                {
                    using FrontKey = std::tuple<int, int, int>;
                    const auto addTopForAnchor = [&](const std::vector<int> & pool) {
                        std::array<FrontKey, UNIFIED_ALT_FRONT_CANDIDATES> topKeys{};
                        std::array<int, UNIFIED_ALT_FRONT_CANDIDATES> topOpts{};
                        std::size_t topCount = 0;
                        for (const int opt : pool)
                        {
                            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                            const int d = evaluator.attackRingPathCostPublic(ki, c.destination, anchor, uMinR, uMaxR);
                            if (d >= UNIFIED_UNREACHABLE_COST)
                                continue;
                            const int offFactory = isFriendlyFactoryTile(c.destination) ? 0 : 1;
                            const int stars = (local.defense && ki >= 0 && ki < static_cast<int>(local.units.size()))
                                ? local.defense(ki, c.destination).stars : 0;
                            const FrontKey key{offFactory, -d, stars};
                            std::size_t pos = 0;
                            while (pos < topCount && !(key > topKeys[pos]))
                                ++pos;
                            if (pos < UNIFIED_ALT_FRONT_CANDIDATES)
                            {
                                const std::size_t last = std::min(topCount, UNIFIED_ALT_FRONT_CANDIDATES - 1);
                                for (std::size_t s = last; s > pos; --s)
                                {
                                    topKeys[s] = topKeys[s - 1];
                                    topOpts[s] = topOpts[s - 1];
                                }
                                topKeys[pos] = key;
                                topOpts[pos] = opt;
                                if (topCount < UNIFIED_ALT_FRONT_CANDIDATES)
                                    ++topCount;
                            }
                        }
                        for (std::size_t ri = 0; ri < topCount; ++ri)
                            addOpt(topOpts[ri]);
                    };
                    if (!safePositionals.empty())
                        addTopForAnchor(safePositionals);
                    if (!exposedPositionals.empty())
                        addTopForAnchor(exposedPositionals);
                }
            }
            if (isTransportActor)
            {
                for (const TilePoint tTarget : evaluator.transportTopTargets(ki))
                {
                    const auto addBestTowardTarget = [&](const std::vector<int> & pool) {
                        int bestOpt = NO_CANDIDATE;
                        std::tuple<int, int, int> bestKey{std::numeric_limits<int>::min(),
                                                          std::numeric_limits<int>::min(),
                                                          std::numeric_limits<int>::min()};
                        for (const int opt : pool)
                        {
                            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                            const int d = evaluator.transportPathDistanceToTarget(ki, c.destination, tTarget);
                            if (d >= UNIFIED_UNREACHABLE_COST)
                                continue;
                            const int offFactory = isFriendlyFactoryTile(c.destination) ? 0 : 1;
                            const int stars = (local.defense && ki >= 0 && ki < static_cast<int>(local.units.size()))
                                ? local.defense(ki, c.destination).stars : 0;
                            const std::tuple<int, int, int> key{offFactory, -d, stars};
                            if (key > bestKey)
                            {
                                bestKey = key;
                                bestOpt = opt;
                            }
                        }
                        if (bestOpt != NO_CANDIDATE)
                            addOpt(bestOpt);
                    };
                    if (!safePositionals.empty())
                        addBestTowardTarget(safePositionals);
                    if (!exposedPositionals.empty())
                        addBestTowardTarget(exposedPositionals);
                }
            }
            if (!local.rememberedStealthEnemies.empty() && !positionals.empty())
            {
                for (const auto & re : local.rememberedStealthEnemies)
                {
                    if (re.beliefTiles.empty())
                        continue;
                    const auto addBestReveal = [&](const std::vector<int> & pool) {
                        int bestOpt = NO_CANDIDATE;
                        std::tuple<int, int, int, int> bestKey{std::numeric_limits<int>::min(),
                                                               std::numeric_limits<int>::min(),
                                                               std::numeric_limits<int>::min(),
                                                               std::numeric_limits<int>::min()};
                        for (const int opt : pool)
                        {
                            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                            int covered = 0;
                            int minManh = std::numeric_limits<int>::max();
                            for (const TilePoint bt : re.beliefTiles)
                            {
                                const int md = manhattanDistance(c.destination, bt);
                                if (md <= 1)
                                    ++covered;
                                if (md < minManh)
                                    minManh = md;
                            }
                            const int offFactory = isFriendlyFactoryTile(c.destination) ? 0 : 1;
                            const int stars = (local.defense && ki >= 0 && ki < static_cast<int>(local.units.size()))
                                ? local.defense(ki, c.destination).stars : 0;
                            const std::tuple<int, int, int, int> key{covered, offFactory, -minManh, stars};
                            if (key > bestKey)
                            {
                                bestKey = key;
                                bestOpt = opt;
                            }
                        }
                        if (bestOpt != NO_CANDIDATE)
                            addOpt(bestOpt);
                    };
                    if (!safePositionals.empty())
                        addBestReveal(safePositionals);
                    else
                        addBestReveal(exposedPositionals);
                }
            }
            if (member.stockRow != NO_STOCK_ROW && !unownedFactories.empty())
            {
                int bestFactoryOpt = NO_CANDIDATE;
                int bestFactoryDist = std::numeric_limits<int>::max();
                for (const int opt : safePositionals)
                {
                    const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                    const int d = evaluator.unownedFactoryPathDistance(ki, c.destination);
                    if (d < bestFactoryDist)
                    {
                        bestFactoryDist = d;
                        bestFactoryOpt = opt;
                    }
                }
                if (bestFactoryOpt != NO_CANDIDATE)
                    addOpt(bestFactoryOpt);
            }
            if (hasActiveHazard)
            {
                const bool curInHazard = currentOpt >= 0 &&
                    currentOpt < static_cast<int>(member.candidates.size()) &&
                    isActiveHazardTile(member.candidates[static_cast<std::size_t>(currentOpt)].destination);
                if (curInHazard)
                {
                    if (!safePositionals.empty())
                    {
                        addOpt(safePositionals.front());
                    }
                    else
                    {
                        for (const int opt : exposedPositionals)
                        {
                            if (!isActiveHazardTile(member.candidates[static_cast<std::size_t>(opt)].destination))
                            {
                                addOpt(opt);
                                break;
                            }
                        }
                    }
                }
            }
            // Balance safe retreat/staging tiles with low-exposure and forward/firing-ring exposed tiles.
            const std::size_t safeKeep = (member.stockRow == NO_STOCK_ROW && maxPositional > 1 && !exposedPositionals.empty())
                ? (maxPositional + 1) / 2
                : maxPositional;
            const std::size_t exposedKeep = maxPositional / 2;
            for (std::size_t i = 0; i < safePositionals.size() && i < safeKeep; ++i)
                addOpt(safePositionals[i]);
            if (!exposedPositionals.empty() && exposedKeep > 0)
            {
                const std::size_t stagingKeep = std::min(exposedKeep, UNIFIED_EXPOSED_STAGING_SLOTS);
                const std::size_t deepKeep = exposedKeep - stagingKeep;
                slStagingRanked.clear();
                slStagingRanked.reserve(exposedPositionals.size());
                for (std::size_t ei = 0; ei < exposedPositionals.size(); ++ei)
                {
                    const int opt = exposedPositionals[ei];
                    const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                    const auto [offF, inRingR, screenR, negMinDistR, starsR] = exposedRanks[ei];
                    const int liveShooters = teamIndex.countLiveShooters(c);
                    const MilliFunds expVal = c.source.valuation.valid ? c.source.valuation.continuation.exposure : 0;
                    slStagingRanked.emplace_back(
                        StagingKeyTuple{offF, expVal, -liveShooters, inRingR, screenR, negMinDistR, starsR},
                        opt);
                }
                std::stable_sort(slStagingRanked.begin(), slStagingRanked.end(), [](const auto & a, const auto & b) {
                    return a.first > b.first;
                });
                std::size_t exposedAdded = 0;
                for (std::size_t i = 0; i < slStagingRanked.size() && i < stagingKeep; ++i)
                {
                    const std::size_t before = picked.size();
                    addOpt(slStagingRanked[i].second);
                    if (picked.size() > before)
                        ++exposedAdded;
                }
                for (std::size_t i = 0; i < exposedPositionals.size() && exposedAdded < exposedKeep; ++i)
                {
                    if (i >= deepKeep && exposedAdded >= stagingKeep + deepKeep)
                        break;
                    const std::size_t before = picked.size();
                    addOpt(exposedPositionals[i]);
                    if (picked.size() > before)
                        ++exposedAdded;
                }
            }
            for (const int opt : safePositionals)
            {
                if (picked.size() - servicePicked >= maxFires + maxPositional) break;
                addOpt(opt);
            }
            return picked;
        };

        for (int sweep = 0; sweep < maxSweeps; ++sweep)
        {
            if (work < replayTariff) break;
            if (sweep > 0 && (evaluator.evalCount() >= sweepEvalCap || work < sweepWorkFloor)) break;
            bool sweepChanged = false;
            out.sweeps = sweep + 1;
            for (std::size_t idx = 0; idx < order.size(); ++idx)
            {
                if (work < replayTariff) break;
                if (sweep > 0 && (evaluator.evalCount() >= sweepEvalCap || work < sweepWorkFloor)) break;
                const int slot = order[idx];
                const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
                const int currentOpt = out.bestTeam[static_cast<std::size_t>(slot)];
                const int remainingActors = std::max(1, static_cast<int>(order.size() - idx));
                const int remainingEvals = std::max(0, sweepEvalCap - evaluator.evalCount());
                const bool tight = largeArmy &&
                    (remainingEvals < remainingActors * UNIFIED_TIGHT_EVALS_PER_REMAINING ||
                     work < sweepWorkFloor + perEvalWork * static_cast<std::int64_t>(remainingActors) * UNIFIED_TIGHT_WORK_FACTOR);
                const std::size_t maxFires = (sweep == 0 && remainingEvals <= 0)
                    ? 1 : (tight ? UNIFIED_TIGHT_FIRE_CANDIDATES : fullFireCap);
                const std::size_t maxPos = (sweep == 0 && remainingEvals <= 0)
                    ? 1 : (tight ? UNIFIED_TIGHT_POSITIONAL_CANDIDATES : fullPosCap);
                const std::vector<int> candidates = shortlistForActor(member, slot, currentOpt, maxFires, maxPos);
                trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                int chosenOpt = currentOpt;
                std::vector<int> validOpts;
                std::vector<int> candBatchIdx;
                UnifiedTeamScore batchFloor;
                const UnifiedTeamScore * batchFloorPtr = nullptr;
                std::int64_t batchStartWork = 0;
                bool ranParallel = false;
                if (canParallelBatch(candidates.size()))
                {
                    validOpts.reserve(candidates.size());
                    candBatchIdx.assign(candidates.size(), -1);
                    for (std::size_t ci = 0; ci < candidates.size(); ++ci)
                    {
                        trialBuf[static_cast<std::size_t>(slot)] = candidates[ci];
                        if (allowedByPrior(trialBuf))
                        {
                            candBatchIdx[ci] = static_cast<int>(validOpts.size());
                            validOpts.push_back(candidates[ci]);
                        }
                    }
                    trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                    if (canParallelBatch(validOpts.size()))
                    {
                        ranParallel = true;
                        batchFloor = out.bestScore;
                        batchFloorPtr = batchFloor.valid ? &batchFloor : nullptr;
                        batchStartWork = work;
                        evaluateBatchOnPool(validOpts.size(), batchFloorPtr, batchStartWork,
                                            [&](std::vector<int> & wTrial, std::size_t vi) {
                                                wTrial.assign(out.bestTeam.begin(), out.bestTeam.end());
                                                wTrial[static_cast<std::size_t>(slot)] = validOpts[vi];
                                            });
                    }
                }
                bool baseMutatedByDrop = false;
                for (std::size_t ci = 0; ci < candidates.size(); ++ci)
                {
                    if (work < replayTariff) break;
                    if (sweep > 0 && (evaluator.evalCount() >= sweepEvalCap || work < sweepWorkFloor)) break;
                    const int opt = candidates[ci];
                    trialBuf[static_cast<std::size_t>(slot)] = opt;
                    ReplyPassEvaluation econEval;
                    UnifiedTeamScore score;
                    bool usedWorker = false;
                    int winnerBatchIdx = -1;
                    if (ranParallel && !baseMutatedByDrop)
                    {
                        const int bIdx = candBatchIdx[ci];
                        if (bIdx < 0) continue;
                        winnerBatchIdx = bIdx;
                        score = resolveBatchItem(
                            batchResults[static_cast<std::size_t>(bIdx)], trialBuf,
                            &out.bestScore, batchFloorPtr, batchStartWork, econEval, &usedWorker);
                    }
                    else
                    {
                        if (!allowedByPrior(trialBuf)) continue;
                        score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval);
                    }
                    if (score.strictlyBetterThan(out.bestScore))
                    {
                        if (usedWorker && winnerBatchIdx >= 0)
                            evaluator.commitWorkerTransportTargets(batchResults[static_cast<std::size_t>(winnerBatchIdx)]);
                        else
                            evaluator.commitLastEvalTransportTargets();
                        out.bestScore = score;
                        chosenOpt = opt;
                        setBestEconEval(std::move(econEval));
                        continue;
                    }
                    // If a Fire candidate targets an already-targeted enemy, also test placing it as finisher (and vice versa).
                    const auto & triedCand = member.candidates[static_cast<std::size_t>(opt)];
                    if (score.valid && triedCand.targetUnitId != NO_UNIT && work >= replayTariff)
                    {
                        std::vector<CombatFireOrder> revOrders = evaluator.buildDefaultFireOrders(trialBuf);
                        bool hasPartnerEdge = false;
                        for (auto & fo : revOrders)
                        {
                            if (fo.first == member.engineUnitId || fo.second == member.engineUnitId)
                            {
                                std::swap(fo.first, fo.second);
                                hasPartnerEdge = true;
                            }
                        }
                        if (hasPartnerEdge)
                        {
                            ReplyPassEvaluation revEval;
                            const auto revScore = evaluator.evaluate(trialBuf, &out.bestScore, &revEval, revOrders, false);
                            if (revScore.strictlyBetterThan(out.bestScore))
                            {
                                evaluator.commitLastEvalTransportTargets();
                                out.bestScore = revScore;
                                chosenOpt = opt;
                                setBestEconEval(std::move(revEval));
                                out.bestFireOrders = std::move(revOrders);
                                continue;
                            }
                        }
                    }
                    // If a new Fire candidate fails (e.g. TargetAlreadyGone overkill), test dropping an earlier shooter on the same target.
                    if (!score.valid && triedCand.targetUnitId != NO_UNIT && work >= replayTariff)
                    {
                        for (const auto & other : problem.actors())
                        {
                            const int oSlot = other.canonicalSlot;
                            if (oSlot == slot || !unifiedCanChangeSlot(problem, other)) continue;
                            const int oCur = out.bestTeam[static_cast<std::size_t>(oSlot)];
                            if (oCur < 0 || oCur >= static_cast<int>(other.candidates.size())) continue;
                            const auto & oCand = other.candidates[static_cast<std::size_t>(oCur)];
                            if (oCand.targetUnitId != triedCand.targetUnitId) continue;
                            int oNonFireOpt = NO_CANDIDATE;
                            for (int k = 0; k < static_cast<int>(other.candidates.size()); ++k)
                            {
                                const auto & kc = other.candidates[static_cast<std::size_t>(k)];
                                if (kc.plannable && kc.targetUnitId == NO_UNIT && kc.destination == oCand.destination &&
                                    kc.destination != triedCand.destination)
                                {
                                    oNonFireOpt = k;
                                    break;
                                }
                            }
                            if (oNonFireOpt == NO_CANDIDATE)
                            {
                                const int wOpt = findInPlaceHoldOrCaptureCandidate(other);
                                if (wOpt != NO_CANDIDATE &&
                                    other.candidates[static_cast<std::size_t>(wOpt)].destination != triedCand.destination &&
                                    !openRefinementDestinationTaken(problem, trialBuf, oSlot,
                                                                    other.candidates[static_cast<std::size_t>(wOpt)].destination))
                                    oNonFireOpt = wOpt;
                            }
                            if (oNonFireOpt == NO_CANDIDATE) continue;
                            std::vector<int> dropTrial = trialBuf;
                            dropTrial[static_cast<std::size_t>(oSlot)] = oNonFireOpt;
                            if (!allowedByPrior(dropTrial)) continue;
                            ReplyPassEvaluation dropEval;
                            const auto dropScore = evaluator.evaluate(dropTrial, &out.bestScore, &dropEval);
                            if (dropScore.strictlyBetterThan(out.bestScore))
                            {
                                evaluator.commitLastEvalTransportTargets();
                                setBestTeam(dropTrial);
                                out.bestScore = dropScore;
                                setBestEconEval(std::move(dropEval));
                                trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                                chosenOpt = opt;
                                sweepChanged = true;
                                baseMutatedByDrop = true;
                                break;
                            }
                        }
                    }
                }
                if (chosenOpt != currentOpt)
                {
                    setBestTeamSlot(slot, chosenOpt);
                    sweepChanged = true;
                }
            }
            if (!sweepChanged) break;
        }

        // Priority unowned-property blocker-vacate pass: free capturable properties held by non-capturing allies first.
        const auto occupantSlotAt = [&](TilePoint tile, int skipSlot) -> int {
            return teamIndex.occupantSlotAt(out.bestTeam, tile, skipSlot);
        };
        if (work >= replayTariff)
        {
            for (const int capSlot : order)
            {
                if (work < replayTariff) break;
                const auto & capActor = problem.actors()[static_cast<std::size_t>(capSlot)];
                if (capActor.stockRow == NO_STOCK_ROW) continue;
                for (int optCap = 0; optCap < static_cast<int>(capActor.candidates.size()); ++optCap)
                {
                    if (optCap == out.bestTeam[static_cast<std::size_t>(capSlot)]) continue;
                    if (work < replayTariff) break;
                    const auto & candCap = capActor.candidates[static_cast<std::size_t>(optCap)];
                    if (!candCap.plannable || !candCap.capture.has_value()) continue;
                    const int bSlot = occupantSlotAt(candCap.destination, capSlot);
                    if (bSlot < 0) continue;
                    const auto & blocker = problem.actors()[static_cast<std::size_t>(bSlot)];
                    if (!unifiedCanChangeSlot(problem, blocker)) continue;
                    const auto & curBlockerCand =
                        blocker.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(bSlot)])];
                    if (curBlockerCand.capture.has_value() ||
                        isProtectedPartialCapperAt(blocker, candCap.destination))
                        continue;
                    const TilePoint curCapDest =
                        capActor.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(capSlot)])].destination;
                    std::vector<int> vacateOpts;
                    for (int optB = 0; optB < static_cast<int>(blocker.candidates.size()); ++optB)
                    {
                        if (optB == out.bestTeam[static_cast<std::size_t>(bSlot)]) continue;
                        const auto & cB = blocker.candidates[static_cast<std::size_t>(optB)];
                        if (!cB.plannable || cB.destination == candCap.destination ||
                            isDisallowedNoopCondUnload(blocker, cB))
                            continue;
                        if (teamIndex.destinationTaken(out.bestTeam, bSlot, cB.destination) &&
                            cB.destination != curCapDest)
                            continue;
                        vacateOpts.push_back(optB);
                    }
                    if (vacateOpts.size() > 1)
                    {
                        const int kiB = blocker.knowledgeUnitIndex;
                        const std::vector<TilePoint> enemiesB = evaluator.liveEnemyPositionsFor(kiB, out.bestTeam);
                        std::stable_sort(vacateOpts.begin(), vacateOpts.end(), [&](int a, int b) {
                            const auto & ca = blocker.candidates[static_cast<std::size_t>(a)];
                            const auto & cb = blocker.candidates[static_cast<std::size_t>(b)];
                            const int safeA = isSafeForBestTeam(ca, bSlot) ? 1 : 0;
                            const int safeB = isSafeForBestTeam(cb, bSlot) ? 1 : 0;
                            const int offFacA = isFriendlyFactoryTile(ca.destination) ? 0 : 1;
                            const int offFacB = isFriendlyFactoryTile(cb.destination) ? 0 : 1;
                            const int offPropA = std::ranges::find(unownedProps, ca.destination) == unownedProps.end() ? 1 : 0;
                            const int offPropB = std::ranges::find(unownedProps, cb.destination) == unownedProps.end() ? 1 : 0;
                            const int dA = !enemiesB.empty() ? evaluator.enemyPathDistance(kiB, ca.destination) : 0;
                            const int dB = !enemiesB.empty() ? evaluator.enemyPathDistance(kiB, cb.destination) : 0;
                            return std::tuple{safeA, offPropA, offFacA, -dA} > std::tuple{safeB, offPropB, offFacB, -dB};
                        });
                    }
                    bool freedCap = false;
                    const std::size_t vacCount = std::min(vacateOpts.size(), vacatePartnerLimit);
                    runParallelCandidates(
                        vacCount, out.bestScore,
                        [&]() { return work >= replayTariff; },
                        [&](std::vector<int> & buf, std::size_t vi) {
                            buf[static_cast<std::size_t>(capSlot)] = optCap;
                            buf[static_cast<std::size_t>(bSlot)] = vacateOpts[vi];
                        },
                        [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                            ReplyPassEvaluation && econEval) {
                            setBestTeam(trial);
                            out.bestScore = score;
                            setBestEconEval(std::move(econEval));
                            freedCap = true;
                            return true;
                        });
                    if (freedCap)
                        ++out.pairImprovements;
                }
            }
        }

        // Targeted 2-unit pair pass: vacate chains (A wants B's tile) and capper screening.

        for (const int slotA : order)
        {
            if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
            const auto & actorA = problem.actors()[static_cast<std::size_t>(slotA)];
            std::vector<int> blockedAdvanceOpts;
            if (actorA.stockRow == NO_STOCK_ROW && !enemyPositions.empty())
            {
                const int curOptA = out.bestTeam[static_cast<std::size_t>(slotA)];
                const auto & curCandA = actorA.candidates[static_cast<std::size_t>(curOptA)];
                if (curCandA.targetUnitId == NO_UNIT)
                {
                    const auto [uMinRA, uMaxRA] = evaluator.unitRangePublic(actorA.knowledgeUnitIndex);
                    const bool indirectA = uMinRA > 1;
                    const std::vector<TilePoint> liveEnemiesA = indirectA
                        ? evaluator.liveEnemyPositionsFor(actorA.knowledgeUnitIndex, out.bestTeam)
                        : std::vector<TilePoint>{};
                    auto advanceRank = [&](TilePoint dest) {
                        int inRing = 0;
                        if (indirectA)
                        {
                            const bool ring = std::ranges::any_of(liveEnemiesA, [&](TilePoint e) {
                                const int d = manhattanDistance(dest, e);
                                return d >= uMinRA && d <= uMaxRA;
                            });
                            inRing = ring ? 1 : 0;
                        }
                        const int d = evaluator.enemyPathDistance(actorA.knowledgeUnitIndex, dest);
                        return std::pair{inRing, -d};
                    };
                    const auto curRankA = advanceRank(curCandA.destination);
                    std::vector<std::pair<std::pair<int, int>, int>> rankedBlocked;
                    for (int opt = 0; opt < static_cast<int>(actorA.candidates.size()); ++opt)
                    {
                        if (opt == curOptA) continue;
                        const auto & c = actorA.candidates[static_cast<std::size_t>(opt)];
                        if (!c.plannable || c.targetUnitId != NO_UNIT) continue;
                        if (isFriendlyFactoryTile(c.destination)) continue;
                        const int occ = occupantSlotAt(c.destination, slotA);
                        if (occ < 0) continue;
                        const auto & occActor = problem.actors()[static_cast<std::size_t>(occ)];
                        const auto & occCand = occActor.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(occ)])];
                        if (occCand.capture.has_value() || occCand.targetUnitId != NO_UNIT ||
                            isProtectedPartialCapperAt(occActor, c.destination))
                            continue;
                        if (!isSafeForBestTeam(c, slotA)) continue;
                        const auto candRank = advanceRank(c.destination);
                        if (candRank > curRankA)
                            rankedBlocked.emplace_back(candRank, opt);
                    }
                    std::stable_sort(rankedBlocked.begin(), rankedBlocked.end(), [](const auto & a, const auto & b) {
                        return a.first > b.first;
                    });
                    for (std::size_t bi = 0; bi < rankedBlocked.size() && bi < UNIFIED_MAX_BLOCKED_ADVANCE_OPTS; ++bi)
                        blockedAdvanceOpts.push_back(rankedBlocked[bi].second);
                }
            }
            else if (actorA.stockRow != NO_STOCK_ROW && !unownedProps.empty())
            {
                const int curOptA = out.bestTeam[static_cast<std::size_t>(slotA)];
                const auto & curCandA = actorA.candidates[static_cast<std::size_t>(curOptA)];
                if (!curCandA.capture.has_value() && curCandA.targetUnitId == NO_UNIT)
                {
                    const int curDistA = evaluator.unownedPropertyPathDistance(
                        actorA.knowledgeUnitIndex, curCandA.destination);
                    std::vector<std::pair<int, int>> rankedBlocked;
                    for (int opt = 0; opt < static_cast<int>(actorA.candidates.size()); ++opt)
                    {
                        if (opt == curOptA) continue;
                        const auto & c = actorA.candidates[static_cast<std::size_t>(opt)];
                        if (!c.plannable || c.targetUnitId != NO_UNIT) continue;
                        if (isFriendlyFactoryTile(c.destination)) continue;
                        const int occ = occupantSlotAt(c.destination, slotA);
                        if (occ < 0) continue;
                        const auto & occActor = problem.actors()[static_cast<std::size_t>(occ)];
                        const auto & occCand = occActor.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(occ)])];
                        if (occCand.capture.has_value() || occCand.targetUnitId != NO_UNIT ||
                            isProtectedPartialCapperAt(occActor, c.destination))
                            continue;
                        if (!isSafeForBestTeam(c, slotA)) continue;
                        const int candDist = evaluator.unownedPropertyPathDistance(
                            actorA.knowledgeUnitIndex, c.destination);
                        if (candDist < curDistA)
                            rankedBlocked.emplace_back(-candDist, opt);
                    }
                    std::stable_sort(rankedBlocked.begin(), rankedBlocked.end(), [](const auto & a, const auto & b) {
                        return a.first > b.first;
                    });
                    for (std::size_t bi = 0; bi < rankedBlocked.size() && bi < UNIFIED_MAX_BLOCKED_ADVANCE_OPTS; ++bi)
                        blockedAdvanceOpts.push_back(rankedBlocked[bi].second);
                }
            }
            // Test Capture and Fire before blocked WAIT advances so winning a vacated tile does not skip firing from it.
            std::vector<int> pairOptsA;
            pairOptsA.reserve(actorA.candidates.size());
            for (int optA = 0; optA < static_cast<int>(actorA.candidates.size()); ++optA)
            {
                const auto & c = actorA.candidates[static_cast<std::size_t>(optA)];
                const bool isLoadedUnload = isTransportUnloadBundle(c.source.bundle) &&
                    conditionalUnloadPassKi(actorA, c) == NO_UNIT;
                if (c.plannable && (c.capture.has_value() || c.targetUnitId != NO_UNIT || isLoadedUnload))
                    pairOptsA.push_back(optA);
            }
            for (const int optA : blockedAdvanceOpts)
            {
                if (std::ranges::find(pairOptsA, optA) == pairOptsA.end())
                    pairOptsA.push_back(optA);
            }
            for (const int optA : pairOptsA)
            {
                if (optA == out.bestTeam[static_cast<std::size_t>(slotA)]) continue;
                if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                const auto & candA = actorA.candidates[static_cast<std::size_t>(optA)];
                if (!candA.plannable) continue;
                const bool isUnloadA = isTransportUnloadBundle(candA.source.bundle);
                int slotB = occupantSlotAt(candA.destination, slotA);
                if (slotB < 0 && isUnloadA && candA.target != INVALID_TILE && candA.target != candA.destination)
                    slotB = occupantSlotAt(candA.target, slotA);
                if (slotB < 0)
                {
                    if ((candA.capture.has_value() || candA.targetUnitId != NO_UNIT) &&
                        !teamIndex.destinationTaken(out.bestTeam, slotA, candA.destination))
                    {
                        trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                        trialBuf[static_cast<std::size_t>(slotA)] = optA;
                        if (allowedByPrior(trialBuf))
                        {
                            ReplyPassEvaluation econEval;
                            const auto score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval);
                            if (score.strictlyBetterThan(out.bestScore))
                            {
                                evaluator.commitLastEvalTransportTargets();
                                setBestTeam(trialBuf);
                                out.bestScore = score;
                                setBestEconEval(std::move(econEval));
                                ++out.pairImprovements;
                            }
                        }
                    }
                    continue;
                }
                if (!unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(slotB)]))
                    continue;
                if (isUnloadA && candA.target != INVALID_TILE && candA.target != candA.destination)
                {
                    const int otherOccDest = occupantSlotAt(candA.destination, slotA);
                    const int otherOccDrop = occupantSlotAt(candA.target, slotA);
                    if (otherOccDest >= 0 && otherOccDrop >= 0 && otherOccDest != otherOccDrop)
                        continue;
                }
                const auto & actorB = problem.actors()[static_cast<std::size_t>(slotB)];
                if (!candA.capture.has_value() && candA.targetUnitId == NO_UNIT &&
                    (isProtectedPartialCapperAt(actorB, candA.destination) ||
                     (isUnloadA && candA.target != INVALID_TILE &&
                      isProtectedPartialCapperAt(actorB, candA.target))))
                    continue;
                const TilePoint curDestA =
                    actorA.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotA)])].destination;
                std::vector<int> partnerOpts;
                partnerOpts.reserve(actorB.candidates.size());
                for (int optB = 0; optB < static_cast<int>(actorB.candidates.size()); ++optB)
                {
                    if (optB == out.bestTeam[static_cast<std::size_t>(slotB)]) continue;
                    const auto & candB = actorB.candidates[static_cast<std::size_t>(optB)];
                    if (!candB.plannable || candB.destination == candA.destination ||
                        isDisallowedNoopCondUnload(actorB, candB))
                        continue;
                    if (isUnloadA && candA.target != INVALID_TILE && candB.destination == candA.target) continue;
                    if (teamIndex.destinationTaken(out.bestTeam, slotB, candB.destination) &&
                        candB.destination != curDestA)
                        continue;
                    partnerOpts.push_back(optB);
                }
                if (partnerOpts.size() > 1)
                {
                    const int kiB = actorB.knowledgeUnitIndex;
                    const auto [minRB, maxRB] = evaluator.unitRangePublic(kiB);
                    const std::vector<TilePoint> enemiesB = evaluator.liveEnemyPositionsFor(kiB, out.bestTeam);
                    using PartnerRankKey = std::tuple<int, int, int, int, int, int>;
                    std::vector<std::tuple<PartnerRankKey, std::size_t, int>> keyedPartners;
                    keyedPartners.reserve(partnerOpts.size());
                    for (std::size_t pi = 0; pi < partnerOpts.size(); ++pi)
                    {
                        const int optB = partnerOpts[pi];
                        const auto & cb = actorB.candidates[static_cast<std::size_t>(optB)];
                        const int isCaptureB = cb.capture.has_value() ? 1 : 0;
                        const int isFireB = cb.targetUnitId != NO_UNIT ? 1 : 0;
                        const int safe = isSafeForBestTeam(cb, slotB) ? 1 : 0;
                        const int offFactory = isFriendlyFactoryTile(cb.destination) ? 0 : 1;
                        int inRingB = 0;
                        if (minRB > 1 && !enemiesB.empty())
                        {
                            const bool ring = std::ranges::any_of(enemiesB, [&](TilePoint e) {
                                const int d = manhattanDistance(cb.destination, e);
                                return d >= minRB && d <= maxRB;
                            });
                            const bool jammed = evaluator.isJammedInReachableBlindSpot(
                                kiB, cb.destination, minRB, out.bestTeam);
                            inRingB = (ring && !jammed) ? 1 : 0;
                        }
                        int distB = 0;
                        if (actorB.stockRow == NO_STOCK_ROW && !enemiesB.empty())
                            distB = evaluator.enemyPathDistance(kiB, cb.destination);
                        else if (!unownedProps.empty())
                            distB = evaluator.unownedPropertyPathDistance(kiB, cb.destination);
                        keyedPartners.emplace_back(
                            PartnerRankKey{isCaptureB, isFireB, safe, offFactory, inRingB, -distB}, pi, optB);
                    }
                    std::sort(keyedPartners.begin(), keyedPartners.end(), [](const auto & a, const auto & b) {
                        if (std::get<0>(a) != std::get<0>(b)) return std::get<0>(a) > std::get<0>(b);
                        return std::get<1>(a) < std::get<1>(b);
                    });
                    for (std::size_t pi = 0; pi < keyedPartners.size(); ++pi)
                        partnerOpts[pi] = std::get<2>(keyedPartners[pi]);
                }
                bool improvedPair = false;
                const std::size_t partnerCount = std::min(partnerOpts.size(), vacatePartnerLimit);
                runParallelCandidates(
                    partnerCount, out.bestScore,
                    [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                    [&](std::vector<int> & buf, std::size_t pi) {
                        buf[static_cast<std::size_t>(slotA)] = optA;
                        buf[static_cast<std::size_t>(slotB)] = partnerOpts[pi];
                    },
                    [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                        ReplyPassEvaluation && econEval) {
                        setBestTeam(trial);
                        out.bestScore = score;
                        setBestEconEval(std::move(econEval));
                        improvedPair = true;
                        return true;
                    });
                if (improvedPair)
                    ++out.pairImprovements;
            }
        }

        // Coupled same-turn Load-and-Sail pass: pair passenger ACTION_LOAD with transport's best sail move.
        if (evaluator.hasFriendlyTransports() && evaluator.evalCount() < maxEvals && work >= replayTariff)
        {
            static constexpr std::size_t MAX_TRANSPORT_SAIL_PARTNERS = 6;
            for (const auto & passenger : problem.actors())
            {
                const int slotP = passenger.canonicalSlot;
                if (!unifiedCanChangeSlot(problem, passenger)) continue;
                if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                for (int loadOpt = 0; loadOpt < static_cast<int>(passenger.candidates.size()); ++loadOpt)
                {
                    const auto & loadCand = passenger.candidates[static_cast<std::size_t>(loadOpt)];
                    if (!loadCand.plannable || !isTransportLoadBundle(loadCand.source.bundle)) continue;
                    const int trEngineId = loadCand.targetUnitId;
                    int slotTr = findActorSlotByEngineId(trEngineId);
                    if (slotTr >= 0 && !unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(slotTr)]))
                        slotTr = -1;
                    if (slotTr < 0) continue;
                    const auto & trActor = problem.actors()[static_cast<std::size_t>(slotTr)];
                    const int trKi = trActor.knowledgeUnitIndex;
                    const TilePoint trWinDrop = evaluator.transportWinningTarget(trKi, true);
                    const auto trTopDrops = evaluator.transportTopTargets(trKi, true);
                    std::vector<std::pair<int, int>> sailOpts;
                    std::vector<std::pair<int, int>> condUnloadOpts;
                    std::vector<std::tuple<int, int, int>> blockedCondUnloadOpts;
                    std::vector<std::pair<int, int>> nestedLoadOpts;
                    const int passKi = passenger.knowledgeUnitIndex;
                    for (int optTr = 0; optTr < static_cast<int>(trActor.candidates.size()); ++optTr)
                    {
                        const auto & cTr = trActor.candidates[static_cast<std::size_t>(optTr)];
                        if (!cTr.plannable) continue;
                        if (isTransportLoadBundle(cTr.source.bundle))
                        {
                            nestedLoadOpts.emplace_back(optTr, cTr.targetUnitId);
                            continue;
                        }
                        const int reqPassKi = conditionalUnloadPassKi(trActor, cTr);
                        const bool destTaken = teamIndex.destinationTaken(out.bestTeam, slotTr, cTr.destination);
                        if (reqPassKi != NO_UNIT)
                        {
                            if (reqPassKi != passKi || isNoopSameTurnUnload(passKi, cTr.target)) continue;
                            bool unloadTileTaken = false;
                            if (!onSearchGrid(cTr.target) || teamIndex.destCount[gridCell(cTr.target)] > 0)
                            {
                                for (const auto & other : problem.actors())
                                {
                                    if (other.canonicalSlot == slotTr || other.canonicalSlot == slotP) continue;
                                    const int oCh = out.bestTeam[static_cast<std::size_t>(other.canonicalSlot)];
                                    if (oCh >= 0 && oCh < static_cast<int>(other.candidates.size()) &&
                                        other.candidates[static_cast<std::size_t>(oCh)].destination == cTr.target)
                                    {
                                        unloadTileTaken = true;
                                        break;
                                    }
                                }
                            }
                            if (unloadTileTaken) continue;
                            const int objDist = (passKi >= 0 && passKi < static_cast<int>(local.units.size()) &&
                                                 local.units[static_cast<std::size_t>(passKi)].capper)
                                ? evaluator.unownedPropertyPathDistance(passKi, cTr.target)
                                : evaluator.enemyPathDistance(passKi, cTr.target);
                            if (!destTaken)
                            {
                                condUnloadOpts.emplace_back(objDist, optTr);
                            }
                            else
                            {
                                const int slotBlk = occupantSlotAt(cTr.destination, slotTr);
                                if (slotBlk >= 0 && slotBlk != slotP &&
                                    unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(slotBlk)]) &&
                                    !isProtectedPartialCapperAt(problem.actors()[static_cast<std::size_t>(slotBlk)],
                                                                cTr.destination))
                                {
                                    blockedCondUnloadOpts.emplace_back(objDist, optTr, slotBlk);
                                }
                            }
                            continue;
                        }
                        if (destTaken) continue;
                        const int dropDist = trWinDrop != INVALID_TILE
                            ? evaluator.transportPathDistanceToTarget(trKi, cTr.destination, trWinDrop)
                            : evaluator.transportObjectivePathDistance(trKi, cTr.destination, true);
                        sailOpts.emplace_back(dropDist, optTr);
                    }
                    std::stable_sort(condUnloadOpts.begin(), condUnloadOpts.end(), [](const auto & a, const auto & b) {
                        return a.first < b.first;
                    });
                    std::stable_sort(sailOpts.begin(), sailOpts.end(), [](const auto & a, const auto & b) {
                        return a.first < b.first;
                    });
                    std::vector<int> sailTryList;
                    sailTryList.reserve(MAX_TRANSPORT_SAIL_PARTNERS + trTopDrops.size() + 1);
                    // Always include the transport's current selected order (including ACTION_FIRE) so sheltering passengers pair with it.
                    const int curOptTr = out.bestTeam[static_cast<std::size_t>(slotTr)];
                    if (curOptTr >= 0 && curOptTr < static_cast<int>(trActor.candidates.size()))
                    {
                        const auto & curCTr = trActor.candidates[static_cast<std::size_t>(curOptTr)];
                        if (curCTr.plannable && !isTransportLoadBundle(curCTr.source.bundle) &&
                            conditionalUnloadPassKi(trActor, curCTr) == NO_UNIT &&
                            !teamIndex.destinationTaken(out.bestTeam, slotTr, curCTr.destination))
                        {
                            sailTryList.push_back(curOptTr);
                        }
                    }
                    for (const TilePoint tDrop : trTopDrops)
                    {
                        int bestOpt = NO_CANDIDATE;
                        int bestD = UNIFIED_UNREACHABLE_COST;
                        for (const auto & [dUnused, optTr] : sailOpts)
                        {
                            (void)dUnused;
                            const int d = evaluator.transportPathDistanceToTarget(
                                trKi, trActor.candidates[static_cast<std::size_t>(optTr)].destination, tDrop);
                            if (d < bestD)
                            {
                                bestD = d;
                                bestOpt = optTr;
                            }
                        }
                        if (bestOpt != NO_CANDIDATE &&
                            std::ranges::find(sailTryList, bestOpt) == sailTryList.end())
                            sailTryList.push_back(bestOpt);
                    }
                    for (const auto & [distVal, optTr] : sailOpts)
                    {
                        (void)distVal;
                        if (sailTryList.size() >= MAX_TRANSPORT_SAIL_PARTNERS)
                            break;
                        if (std::ranges::find(sailTryList, optTr) == sailTryList.end())
                            sailTryList.push_back(optTr);
                    }
                    const std::size_t condUnloadCount = std::min(condUnloadOpts.size(), MAX_TRANSPORT_SAIL_PARTNERS);
                    runParallelCandidates(
                        condUnloadCount, out.bestScore,
                        [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                        [&](std::vector<int> & buf, std::size_t ci) {
                            buf[static_cast<std::size_t>(slotP)] = loadOpt;
                            buf[static_cast<std::size_t>(slotTr)] = condUnloadOpts[ci].second;
                        },
                        [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                            ReplyPassEvaluation && econEval) {
                            setBestTeam(trial);
                            out.bestScore = score;
                            setBestEconEval(std::move(econEval));
                            ++out.pairImprovements;
                            return true;
                        });
                    if (!blockedCondUnloadOpts.empty() && evaluator.evalCount() < maxEvals && work >= replayTariff)
                    {
                        static constexpr std::size_t MAX_BLOCKED_COND_UNLOAD_DESTS = 2;
                        static constexpr std::size_t MAX_BLOCKED_COND_VACATE_OPTS = 4;
                        std::stable_sort(blockedCondUnloadOpts.begin(), blockedCondUnloadOpts.end(),
                                         [](const auto & a, const auto & b) {
                                             return std::get<0>(a) < std::get<0>(b);
                                         });
                        const std::size_t blkCap = std::min(blockedCondUnloadOpts.size(), MAX_BLOCKED_COND_UNLOAD_DESTS);
                        for (std::size_t bi = 0; bi < blkCap; ++bi)
                        {
                            if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                            const auto & [uDistB, optTrB, slotBlk] = blockedCondUnloadOpts[bi];
                            (void)uDistB;
                            const auto & cTrB = trActor.candidates[static_cast<std::size_t>(optTrB)];
                            const auto & blkActor = problem.actors()[static_cast<std::size_t>(slotBlk)];
                            std::vector<int> blkVacateOpts;
                            for (int optB = 0; optB < static_cast<int>(blkActor.candidates.size()); ++optB)
                            {
                                if (optB == out.bestTeam[static_cast<std::size_t>(slotBlk)]) continue;
                                const auto & cB = blkActor.candidates[static_cast<std::size_t>(optB)];
                                if (!cB.plannable || cB.destination == cTrB.destination ||
                                    cB.destination == cTrB.target ||
                                    isDisallowedNoopCondUnload(blkActor, cB))
                                    continue;
                                if (teamIndex.destinationTaken(out.bestTeam, slotBlk, cB.destination))
                                    continue;
                                blkVacateOpts.push_back(optB);
                                if (blkVacateOpts.size() >= MAX_BLOCKED_COND_VACATE_OPTS)
                                    break;
                            }
                            runParallelCandidates(
                                blkVacateOpts.size(), out.bestScore,
                                [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                                [&](std::vector<int> & buf, std::size_t vi) {
                                    buf[static_cast<std::size_t>(slotP)] = loadOpt;
                                    buf[static_cast<std::size_t>(slotTr)] = optTrB;
                                    buf[static_cast<std::size_t>(slotBlk)] = blkVacateOpts[vi];
                                },
                                [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                                    ReplyPassEvaluation && econEval) {
                                    setBestTeam(trial);
                                    out.bestScore = score;
                                    setBestEconEval(std::move(econEval));
                                    ++out.pairImprovements;
                                    return true;
                                });
                        }
                    }
                    runParallelCandidates(
                        sailTryList.size(), out.bestScore,
                        [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                        [&](std::vector<int> & buf, std::size_t si) {
                            buf[static_cast<std::size_t>(slotP)] = loadOpt;
                            buf[static_cast<std::size_t>(slotTr)] = sailTryList[si];
                        },
                        [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                            ReplyPassEvaluation && econEval) {
                            setBestTeam(trial);
                            out.bestScore = score;
                            setBestEconEval(std::move(econEval));
                            ++out.pairImprovements;
                            return true;
                        });
                    // 3-unit nested chain: passenger -> inner transport -> outer transport -> sail.
                    for (const auto & [innerLoadOpt, outerEngineId] : nestedLoadOpts)
                    {
                        if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                        int slotOuter = findActorSlotByEngineId(outerEngineId);
                        if (slotOuter >= 0 &&
                            (slotOuter == slotP || slotOuter == slotTr ||
                             !unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(slotOuter)])))
                            slotOuter = -1;
                        if (slotOuter < 0) continue;
                        const auto & outerActor = problem.actors()[static_cast<std::size_t>(slotOuter)];
                        const int outerKi = outerActor.knowledgeUnitIndex;
                        const TilePoint outerWinDrop = evaluator.transportWinningTarget(outerKi, true);
                        std::vector<std::pair<int, int>> outerSailOpts;
                        for (int optOut = 0; optOut < static_cast<int>(outerActor.candidates.size()); ++optOut)
                        {
                            const auto & cOut = outerActor.candidates[static_cast<std::size_t>(optOut)];
                            if (!cOut.plannable || isTransportLoadBundle(cOut.source.bundle)) continue;
                            if (teamIndex.destinationTaken(out.bestTeam, slotOuter, cOut.destination)) continue;
                            const int dropDist = outerWinDrop != INVALID_TILE
                                ? evaluator.transportPathDistanceToTarget(outerKi, cOut.destination, outerWinDrop)
                                : evaluator.transportObjectivePathDistance(outerKi, cOut.destination, true);
                            outerSailOpts.emplace_back(dropDist, optOut);
                        }
                        std::stable_sort(outerSailOpts.begin(), outerSailOpts.end(), [](const auto & a, const auto & b) {
                            return a.first < b.first;
                        });
                        static constexpr std::size_t MAX_NESTED_OUTER_SAIL = 4;
                        const std::size_t outerCount = std::min(outerSailOpts.size(), MAX_NESTED_OUTER_SAIL);
                        runParallelCandidates(
                            outerCount, out.bestScore,
                            [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                            [&](std::vector<int> & buf, std::size_t oi) {
                                buf[static_cast<std::size_t>(slotP)] = loadOpt;
                                buf[static_cast<std::size_t>(slotTr)] = innerLoadOpt;
                                buf[static_cast<std::size_t>(slotOuter)] = outerSailOpts[oi].second;
                            },
                            [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                                ReplyPassEvaluation && econEval) {
                                setBestTeam(trial);
                                out.bestScore = score;
                                setBestEconEval(std::move(econEval));
                                ++out.pairImprovements;
                                return true;
                            });
                    }
                }
            }
        }

        // Embark-vacate-and-dock pair pass: unblock an empty transport whose winning embark tile is held by an ally.
        if (evaluator.hasFriendlyTransports() && evaluator.evalCount() < maxEvals && work >= replayTariff)
        {
            static constexpr std::size_t MAX_EMBARK_VACATE_PARTNERS = 4;
            for (const auto & trActor : problem.actors())
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                    break;
                const int slotTr = trActor.canonicalSlot;
                const int trKi = trActor.knowledgeUnitIndex;
                if (!unifiedCanChangeSlot(problem, trActor) ||
                    trKi < 0 || static_cast<std::size_t>(trKi) >= local.units.size())
                    continue;
                const auto & trPawn = local.units[static_cast<std::size_t>(trKi)];
                if (!trPawn.transportCapacity || trPawn.loadingPlace <= 0 || trPawn.loadedUnitCount > 0)
                    continue;
                const TilePoint trWinEmbark = evaluator.transportWinningTarget(trKi, false);
                if (trWinEmbark == INVALID_TILE)
                    continue;
                const int curTrOpt = out.bestTeam[static_cast<std::size_t>(slotTr)];
                if (curTrOpt >= 0 && curTrOpt < static_cast<int>(trActor.candidates.size()) &&
                    trActor.candidates[static_cast<std::size_t>(curTrOpt)].destination == trWinEmbark)
                    continue;
                int dockOpt = NO_CANDIDATE;
                for (int optTr = 0; optTr < static_cast<int>(trActor.candidates.size()); ++optTr)
                {
                    const auto & cTr = trActor.candidates[static_cast<std::size_t>(optTr)];
                    if (!cTr.plannable || isTransportLoadBundle(cTr.source.bundle) ||
                        isTransportUnloadBundle(cTr.source.bundle) ||
                        !breakthroughDepsMetBest(slotTr, cTr))
                        continue;
                    if (cTr.destination == trWinEmbark)
                    {
                        dockOpt = optTr;
                        break;
                    }
                }
                if (dockOpt == NO_CANDIDATE)
                    continue;
                int slotBlocker = -1;
                for (const auto & other : problem.actors())
                {
                    if (other.canonicalSlot == slotTr)
                        continue;
                    const int oCh = out.bestTeam[static_cast<std::size_t>(other.canonicalSlot)];
                    if (oCh >= 0 && oCh < static_cast<int>(other.candidates.size()) &&
                        other.candidates[static_cast<std::size_t>(oCh)].destination == trWinEmbark)
                    {
                        slotBlocker = other.canonicalSlot;
                        break;
                    }
                }
                if (slotBlocker < 0)
                    continue;
                const auto & blkActor = problem.actors()[static_cast<std::size_t>(slotBlocker)];
                if (!unifiedCanChangeSlot(problem, blkActor) ||
                    isProtectedPartialCapperAt(blkActor, trWinEmbark))
                    continue;
                const int blkKi = blkActor.knowledgeUnitIndex;
                const int blkMove = (blkKi >= 0 && static_cast<std::size_t>(blkKi) < local.units.size())
                    ? std::max(1, local.units[static_cast<std::size_t>(blkKi)].movement) : 1;
                std::vector<std::tuple<int, int, int, int>> vacateOpts;
                for (int optB = 0; optB < static_cast<int>(blkActor.candidates.size()); ++optB)
                {
                    const auto & cB = blkActor.candidates[static_cast<std::size_t>(optB)];
                    if (!cB.plannable || cB.destination == trWinEmbark ||
                        isTransportLoadBundle(cB.source.bundle) || isTransportUnloadBundle(cB.source.bundle) ||
                        !breakthroughDepsMetBest(slotBlocker, cB))
                        continue;
                    if (teamIndex.destinationTaken(out.bestTeam, slotBlocker, cB.destination))
                        continue;
                    const int distBack = blkKi >= 0
                        ? evaluator.tilePathDistancePublic(blkKi, cB.destination, trWinEmbark, false)
                        : manhattanDistance(cB.destination, trWinEmbark);
                    if (distBack > blkMove)
                        continue;
                    const int safeRank = isSafeForBestTeam(cB, slotBlocker) ? 0 : 1;
                    const int facRank = isFriendlyFactoryTile(cB.destination) ? 1 : 0;
                    vacateOpts.emplace_back(safeRank, facRank, distBack, optB);
                }
                std::stable_sort(vacateOpts.begin(), vacateOpts.end());
                const std::size_t vacateCount = std::min(vacateOpts.size(), MAX_EMBARK_VACATE_PARTNERS);
                runParallelCandidates(
                    vacateCount, out.bestScore,
                    [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                    [&](std::vector<int> & buf, std::size_t vi) {
                        const auto & [sRank, fRank, dBack, optB] = vacateOpts[vi];
                        (void)sRank;
                        (void)fRank;
                        (void)dBack;
                        buf[static_cast<std::size_t>(slotTr)] = dockOpt;
                        buf[static_cast<std::size_t>(slotBlocker)] = optB;
                    },
                    [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                        ReplyPassEvaluation && econEval) {
                        setBestTeam(trial);
                        out.bestScore = score;
                        setBestEconEval(std::move(econEval));
                        ++out.pairImprovements;
                        return true;
                    });
            }
        }

        // Screen/support and vacated-tile swap pair pass for unchosen open captures.
        if (evaluator.evalCount() < maxEvals && work >= replayTariff)
        {
            for (const int capSlot : order)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                const auto & capper = problem.actors()[static_cast<std::size_t>(capSlot)];
                if (capper.stockRow == NO_STOCK_ROW) continue;
                std::vector<int> desiredOpts;
                const auto addDesired = [&](int opt) {
                    if (opt < 0 || opt >= static_cast<int>(capper.candidates.size())) return;
                    if (opt == out.bestTeam[static_cast<std::size_t>(capSlot)]) return;
                    const auto & c = capper.candidates[static_cast<std::size_t>(opt)];
                    if (!c.plannable || !c.capture.has_value()) return;
                    if (teamIndex.destinationTaken(out.bestTeam, capSlot, c.destination)) return;
                    if (std::ranges::find(desiredOpts, opt) == desiredOpts.end())
                        desiredOpts.push_back(opt);
                };
                if (!stockProposed.empty() && capSlot < static_cast<int>(stockProposed.size()))
                    addDesired(stockProposed[static_cast<std::size_t>(capSlot)]);
                for (int opt = 0; opt < static_cast<int>(capper.candidates.size()); ++opt)
                    addDesired(opt);
                if (desiredOpts.empty()) continue;
                for (const int desiredOpt : desiredOpts)
                {
                    if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                    if (desiredOpt == out.bestTeam[static_cast<std::size_t>(capSlot)]) continue;
                    const TilePoint capDest = capper.candidates[static_cast<std::size_t>(desiredOpt)].destination;
                    if (teamIndex.destinationTaken(out.bestTeam, capSlot, capDest)) continue;
                    const TilePoint curCapDest =
                        capper.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(capSlot)])].destination;
                    bool capImproved = false;
                    for (const int helperSlot : order)
                    {
                        if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                        const auto & helper = problem.actors()[static_cast<std::size_t>(helperSlot)];
                        if (helperSlot == capSlot) continue;
                        std::vector<int> helperOpts;
                        for (int optH = 0; optH < static_cast<int>(helper.candidates.size()); ++optH)
                        {
                            if (optH == out.bestTeam[static_cast<std::size_t>(helperSlot)]) continue;
                            const auto & candH = helper.candidates[static_cast<std::size_t>(optH)];
                            if (!candH.plannable || candH.destination == capDest ||
                                isDisallowedNoopCondUnload(helper, candH))
                                continue;
                            const bool takesVacatedCapTile = candH.destination == curCapDest && curCapDest != capDest;
                            if (!takesVacatedCapTile &&
                                teamIndex.destinationTaken(out.bestTeam, helperSlot, candH.destination))
                                continue;
                            if (!takesVacatedCapTile && candH.targetUnitId == NO_UNIT &&
                                !evaluator.canScreenCaptureTile(helper.knowledgeUnitIndex, candH.destination, capDest))
                                continue;
                            helperOpts.push_back(optH);
                        }
                        std::stable_sort(helperOpts.begin(), helperOpts.end(), [&](int a, int b) {
                            const bool vacA = helper.candidates[static_cast<std::size_t>(a)].destination == curCapDest;
                            const bool vacB = helper.candidates[static_cast<std::size_t>(b)].destination == curCapDest;
                            return vacA > vacB;
                        });
                        const std::size_t helperCount = std::min(helperOpts.size(), screenCandidateLimit);
                        runParallelCandidates(
                            helperCount, out.bestScore,
                            [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                            [&](std::vector<int> & buf, std::size_t hi) {
                                buf[static_cast<std::size_t>(capSlot)] = desiredOpt;
                                buf[static_cast<std::size_t>(helperSlot)] = helperOpts[hi];
                            },
                            [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                                ReplyPassEvaluation && econEval) {
                                setBestTeam(trial);
                                out.bestScore = score;
                                setBestEconEval(std::move(econEval));
                                ++out.pairImprovements;
                                capImproved = true;
                                return false;
                            });
                        if (capImproved) break;
                    }
                    if (capImproved) break;
                }
            }
        }

        // Coordinated 2-unit E0 evacuation & cheaper-screen plug swap to break meatshield local minima.
        if (evaluator.evalCount() < maxEvals && work >= replayTariff && bestEconEval.valued())
        {
            const auto actorTakesE0Damage = [&](int slot) {
                for (const auto & ae : bestEconEval.actors)
                {
                    if (ae.actorSlot == slot)
                        return ae.stepsAfterReply < ae.stepsAfterOwnActions;
                }
                return false;
            };
            const auto safeRetreatOptsFor = [&](int slot) {
                using RetreatKey = std::tuple<int, int, int, int>;
                static constexpr std::size_t MAX_SAFE_RETREAT_OPTS = 2;
                std::array<RetreatKey, MAX_SAFE_RETREAT_OPTS> topKeys{};
                std::array<int, MAX_SAFE_RETREAT_OPTS> topOpts{};
                std::size_t topCount = 0;
                const auto & actor = problem.actors()[static_cast<std::size_t>(slot)];
                const int ki = actor.knowledgeUnitIndex;
                const auto [uMinR, uMaxR] = evaluator.unitRangePublic(ki);
                const auto & enemiesForKi = evaluator.enemyPositionsFor(ki);
                const bool hasDef = local.defense && ki >= 0 && ki < static_cast<int>(local.units.size());
                for (int opt = 0; opt < static_cast<int>(actor.candidates.size()); ++opt)
                {
                    const auto & c = actor.candidates[static_cast<std::size_t>(opt)];
                    if (!c.plannable || !isSafeForBestTeam(c, slot) ||
                        isDisallowedNoopCondUnload(actor, c))
                        continue;
                    if (teamIndex.destinationTaken(out.bestTeam, slot, c.destination)) continue;
                    const int off = isFriendlyFactoryTile(c.destination) ? 0 : 1;
                    const int stars = hasDef ? local.defense(ki, c.destination).stars : 0;
                    int ring = 0;
                    if (uMinR > 1 && !enemiesForKi.empty())
                    {
                        ring = std::ranges::any_of(enemiesForKi, [&](TilePoint e) {
                            const int d = manhattanDistance(c.destination, e);
                            return d >= uMinR && d <= uMaxR;
                        }) ? 1 : 0;
                    }
                    const int dist = !enemiesForKi.empty() ? evaluator.enemyPathDistance(ki, c.destination) : 0;
                    const RetreatKey key{off, ring, -dist, stars};
                    std::size_t pos = 0;
                    while (pos < topCount && !(key > topKeys[pos]))
                        ++pos;
                    if (pos < MAX_SAFE_RETREAT_OPTS)
                    {
                        const std::size_t last = std::min(topCount, MAX_SAFE_RETREAT_OPTS - 1);
                        for (std::size_t s = last; s > pos; --s)
                        {
                            topKeys[s] = topKeys[s - 1];
                            topOpts[s] = topOpts[s - 1];
                        }
                        topKeys[pos] = key;
                        topOpts[pos] = opt;
                        if (topCount < MAX_SAFE_RETREAT_OPTS)
                            ++topCount;
                    }
                }
                std::vector<int> safeOpts;
                safeOpts.reserve(topCount);
                for (std::size_t i = 0; i < topCount; ++i)
                    safeOpts.push_back(topOpts[i]);
                return safeOpts;
            };

            for (const int slotA : order)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                const auto & actorA = problem.actors()[static_cast<std::size_t>(slotA)];
                const auto & curCandA = actorA.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotA)])];
                if (curCandA.capture.has_value() || !actorTakesE0Damage(slotA))
                    continue;
                const std::vector<int> safeOptsA = safeRetreatOptsFor(slotA);
                if (safeOptsA.empty()) continue;

                // Pass A: simultaneous 2-unit retreat when A's solo retreat exposed B (or B shielded behind A).
                std::size_t triedPartners = 0;
                for (const int slotB : order)
                {
                    if (slotB == slotA || triedPartners >= UNIFIED_VACATE_PARTNER_LIMIT ||
                        evaluator.evalCount() >= maxEvals || work < replayTariff)
                        break;
                    const auto & actorB = problem.actors()[static_cast<std::size_t>(slotB)];
                    const auto & curCandB = actorB.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotB)])];
                    if (curCandB.capture.has_value() || isSafeForBestTeam(curCandB, slotB))
                        continue;
                    const std::vector<int> safeOptsB = safeRetreatOptsFor(slotB);
                    if (safeOptsB.empty()) continue;
                    ++triedPartners;
                    bool improved = false;
                    for (const int optA : safeOptsA)
                    {
                        const TilePoint destA = actorA.candidates[static_cast<std::size_t>(optA)].destination;
                        for (const int optB : safeOptsB)
                        {
                            if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                            const TilePoint destB = actorB.candidates[static_cast<std::size_t>(optB)].destination;
                            if (destA == destB) continue;
                            trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                            trialBuf[static_cast<std::size_t>(slotA)] = optA;
                            trialBuf[static_cast<std::size_t>(slotB)] = optB;
                            if (!allowedByPrior(trialBuf)) continue;
                            ReplyPassEvaluation econEval;
                            const auto score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval);
                            if (score.strictlyBetterThan(out.bestScore))
                            {
                                evaluator.commitLastEvalTransportTargets();
                                setBestTeam(trialBuf);
                                out.bestScore = score;
                                setBestEconEval(std::move(econEval));
                                ++out.pairImprovements;
                                improved = true;
                                break;
                            }
                        }
                        if (improved) break;
                    }
                    if (improved) break;
                }

                // Pass B: if slotA is still taking E0 damage on plugTile, swap a cheaper direct teammate into plugTile.
                const auto & latestCurA = actorA.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotA)])];
                const int kiA = actorA.knowledgeUnitIndex;
                const MilliFunds costA = (kiA >= 0 && kiA < static_cast<int>(local.units.size()))
                    ? local.units[static_cast<std::size_t>(kiA)].replacementCost : 0;
                if (!latestCurA.capture.has_value() && actorTakesE0Damage(slotA) && costA > 0)
                {
                    const TilePoint plugTile = latestCurA.destination;
                    std::vector<int> safeForA;
                    bool safeForAValid = false;
                    for (const int slotB : order)
                    {
                        if (slotB == slotA || evaluator.evalCount() >= maxEvals || work < replayTariff)
                            break;
                        const auto & actorB = problem.actors()[static_cast<std::size_t>(slotB)];
                        if (isProtectedPartialCapperAt(
                                actorB,
                                actorB.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotB)])].destination))
                            continue;
                        const int kiB = actorB.knowledgeUnitIndex;
                        const MilliFunds costB = (kiB >= 0 && kiB < static_cast<int>(local.units.size()))
                            ? local.units[static_cast<std::size_t>(kiB)].replacementCost : 0;
                        const auto [uMinRB, uMaxRB] = evaluator.unitRangePublic(kiB);
                        (void)uMaxRB;
                        if (costB <= 0 || costB > costA || uMinRB > 1)
                            continue;
                        int swapOptB = NO_CANDIDATE;
                        for (int optB = 0; optB < static_cast<int>(actorB.candidates.size()); ++optB)
                        {
                            const auto & cB = actorB.candidates[static_cast<std::size_t>(optB)];
                            if (cB.plannable && !cB.capture.has_value() && cB.destination == plugTile)
                            {
                                swapOptB = optB;
                                break;
                            }
                        }
                        if (swapOptB == NO_CANDIDATE)
                            continue;
                        if (!safeForAValid)
                        {
                            safeForA = safeRetreatOptsFor(slotA);
                            safeForAValid = true;
                        }
                        for (const int optA : safeForA)
                        {
                            if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                            const TilePoint destA = actorA.candidates[static_cast<std::size_t>(optA)].destination;
                            if (destA == plugTile) continue;
                            trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                            trialBuf[static_cast<std::size_t>(slotA)] = optA;
                            trialBuf[static_cast<std::size_t>(slotB)] = swapOptB;
                            if (!allowedByPrior(trialBuf)) continue;
                            ReplyPassEvaluation econEval;
                            const auto score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval);
                            if (score.strictlyBetterThan(out.bestScore))
                            {
                                evaluator.commitLastEvalTransportTargets();
                                setBestTeam(trialBuf);
                                out.bestScore = score;
                                setBestEconEval(std::move(econEval));
                                ++out.pairImprovements;
                                safeForAValid = false;
                                break;
                            }
                        }
                    }
                }
            }
        }

        // Fire-handoff pair pass: let a stronger finisher replace weaker shooter(s) holding target damage capacity.
        std::vector<int> releasedByHandoff;
        if (evaluator.evalCount() < maxEvals && work >= replayTariff)
        {
            for (const int slotA : order)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                const auto & actorA = problem.actors()[static_cast<std::size_t>(slotA)];
                const int curA = out.bestTeam[static_cast<std::size_t>(slotA)];
                if (actorA.candidates[static_cast<std::size_t>(curA)].targetUnitId != NO_UNIT) continue;
                for (int optA = 0; optA < static_cast<int>(actorA.candidates.size()); ++optA)
                {
                    if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                    const auto & candA = actorA.candidates[static_cast<std::size_t>(optA)];
                    if (!candA.plannable || candA.targetUnitId == NO_UNIT) continue;
                    const int blocker = occupantSlotAt(candA.destination, slotA);
                    std::vector<int> sameTargetShooters;
                    int weakestShooterSlot = -1;
                    std::int32_t weakestDmg = std::numeric_limits<std::int32_t>::max();
                    for (const int slotB : order)
                    {
                        if (slotB == slotA) continue;
                        const auto & actorB = problem.actors()[static_cast<std::size_t>(slotB)];
                        const auto & candB = actorB.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotB)])];
                        if (candB.targetUnitId != candA.targetUnitId) continue;
                        sameTargetShooters.push_back(slotB);
                        const auto * compB = singleComponentOf(candB.source.bundle);
                        const std::int32_t dmgB = (compB && compB->kind == ComponentKind::Fire)
                            ? compB->fire.damageSteps : 0;
                        if (dmgB < weakestDmg)
                        {
                            weakestDmg = dmgB;
                            weakestShooterSlot = slotB;
                        }
                    }
                    if (weakestShooterSlot < 0) continue;
                    // Skip if a non-shooter occupies candA.destination; shooter blockers vacate with the handoff.
                    if (blocker >= 0 &&
                        std::ranges::find(sameTargetShooters, blocker) == sameTargetShooters.end())
                        continue;

                    const auto tryReleaseSet = [&](std::span<const int> releaseSlots) -> bool {
                        trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                        trialBuf[static_cast<std::size_t>(slotA)] = optA;
                        for (const int s : releaseSlots)
                        {
                            const auto & actorB = problem.actors()[static_cast<std::size_t>(s)];
                            const int waitB = findInPlaceHoldOrCaptureCandidate(actorB);
                            if (waitB == NO_CANDIDATE)
                                return false;
                            trialBuf[static_cast<std::size_t>(s)] = waitB;
                        }
                        for (const int s : releaseSlots)
                        {
                            const auto & actorB = problem.actors()[static_cast<std::size_t>(s)];
                            const TilePoint dB = actorB.candidates[static_cast<std::size_t>(trialBuf[static_cast<std::size_t>(s)])].destination;
                            if (openRefinementDestinationTaken(problem, trialBuf, s, dB))
                                return false;
                        }
                        if (openRefinementDestinationTaken(problem, trialBuf, slotA, candA.destination))
                            return false;
                        if (!allowedByPrior(trialBuf))
                            return false;
                        ReplyPassEvaluation econEval;
                        const auto score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval);
                        if (score.strictlyBetterThan(out.bestScore))
                        {
                            evaluator.commitLastEvalTransportTargets();
                            setBestTeam(trialBuf);
                            out.bestScore = score;
                            setBestEconEval(std::move(econEval));
                            ++out.pairImprovements;
                            for (const int s : releaseSlots)
                            {
                                if (std::ranges::find(releasedByHandoff, s) == releasedByHandoff.end())
                                    releasedByHandoff.push_back(s);
                            }
                            return true;
                        }
                        return false;
                    };

                    bool handedOff = false;
                    if (sameTargetShooters.size() >= 2 && evaluator.evalCount() < maxEvals && work >= replayTariff)
                        handedOff = tryReleaseSet(sameTargetShooters);
                    if (!handedOff && evaluator.evalCount() < maxEvals && work >= replayTariff)
                    {
                        const std::array<int, 1> single{blocker >= 0 ? blocker : weakestShooterSlot};
                        handedOff = tryReleaseSet(single);
                    }
                    if (handedOff)
                        break;
                }
            }
        }

        // Re-optimize any unit released to WAIT by a fire-handoff so it picks its best remaining attack or move.
        for (const int slot : releasedByHandoff)
        {
            if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
            const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
            const int currentOpt = out.bestTeam[static_cast<std::size_t>(slot)];
            const std::vector<int> candidates = shortlistForActor(member, slot, currentOpt, fullFireCap, fullPosCap);
            int chosenOpt = currentOpt;
            runParallelCandidates(
                candidates.size(), out.bestScore,
                [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                [&](std::vector<int> & buf, std::size_t ci) {
                    buf[static_cast<std::size_t>(slot)] = candidates[ci];
                },
                [&](std::size_t ci, const std::vector<int> &, const UnifiedTeamScore & score,
                    ReplyPassEvaluation && econEval) {
                    out.bestScore = score;
                    chosenOpt = candidates[ci];
                    setBestEconEval(std::move(econEval));
                    return true;
                });
            if (chosenOpt != currentOpt)
            {
                setBestTeamSlot(slot, chosenOpt);
                ++out.pairImprovements;
            }
        }

        // Linear K-unit focus-fire wave pass: evaluates cumulative k=2..m attacker waves per enemy target (no cap of 2).
        if (evaluator.evalCount() < maxEvals && work >= replayTariff)
        {
            struct WaveAttacker
            {
                int slot{0};
                int opt{NO_CANDIDATE};
                TilePoint dest{INVALID_TILE};
                MilliFunds counterCap{0};
                std::int32_t dmgSteps{0};
                bool diesToCounter{false};
                bool offFactory{false};
                bool safe{false};
            };
            std::map<int, std::vector<WaveAttacker>> attackersByTarget;
            for (const int slot : order)
            {
                const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
                const int ki = member.knowledgeUnitIndex;
                const bool hasKnown = ki >= 0 && ki < static_cast<int>(knowledge.units().size());
                const bool indirect = hasKnown && knowledge.units()[static_cast<std::size_t>(ki)].minRange > 1;
                const int actorHp = hasKnown ? knowledge.units()[static_cast<std::size_t>(ki)].hpRounded : UNIT_HP_STEPS;
                const MilliFunds actorCost = ki >= 0 && ki < static_cast<int>(local.units.size())
                    ? local.units[static_cast<std::size_t>(ki)].replacementCost : 0;
                std::map<int, WaveAttacker> bestOptForTarget;
                for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                {
                    const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                    if (!c.plannable || c.targetUnitId == NO_UNIT) continue;
                    const auto * comp = singleComponentOf(c.source.bundle);
                    if (!comp || comp->kind != ComponentKind::Fire) continue;
                    const MilliFunds cCap = (!indirect && comp->fire.counterSteps > 0)
                        ? bookDamage(actorCost > 0 ? actorCost : c.source.actor.replacementCost, comp->fire.counterSteps)
                        : 0;
                    const bool dies = !indirect && actorHp > 0 && comp->fire.counterSteps >= actorHp;
                    const bool candOffFactory = !isFriendlyFactoryTile(c.destination);
                    const bool candSafe = isSafeCand(c);
                    const WaveAttacker cand{slot, opt, c.destination, cCap, comp->fire.damageSteps, dies, candOffFactory, candSafe};
                    auto it = bestOptForTarget.find(c.targetUnitId);
                    if (it == bestOptForTarget.end() ||
                        std::tuple{cand.offFactory, cand.safe, cand.dmgSteps, -cand.counterCap} >
                            std::tuple{it->second.offFactory, it->second.safe,
                                       it->second.dmgSteps, -it->second.counterCap})
                    {
                        bestOptForTarget[c.targetUnitId] = cand;
                    }
                }
                for (const auto & [tgtId, att] : bestOptForTarget)
                    attackersByTarget[tgtId].push_back(att);
            }
            struct TargetPriority
            {
                int targetUnitId{NO_UNIT};
                bool capturingOurHq{false};
                MilliFunds stake{0};
                std::int32_t hpSteps{UNIT_HP_STEPS};
            };
            const int waveHorizon = std::max(1, field.horizonTurns());
            std::vector<TargetPriority> targets;
            for (const auto & [tgtId, list] : attackersByTarget)
            {
                if (list.size() < 2) continue;
                bool capturingOurHq = false;
                MilliFunds stake = 0;
                std::int32_t hp = UNIT_HP_STEPS;
                if (isTerrainTargetId(tgtId))
                {
                    stake = evaluator.breakableTerrainStake(tgtId);
                    hp = evaluator.breakableTerrainHpSteps(tgtId);
                    if (stake <= 0) continue;
                }
                else
                {
                    const int ki = teamIndex.findKiByEngineId(tgtId);
                    if (ki >= 0 && ki < static_cast<int>(local.units.size()) &&
                        ki < static_cast<int>(knowledge.units().size()))
                    {
                        stake = local.units[static_cast<std::size_t>(ki)].replacementCost;
                        hp = knowledge.units()[static_cast<std::size_t>(ki)].hpRounded;
                        if (knowledge.units()[static_cast<std::size_t>(ki)].capturePoints > 0)
                        {
                            for (const auto & prop : properties)
                            {
                                if (prop.capturable && prop.capturerIndex == ki && prop.capturePoints > 0)
                                {
                                    const Relation ownerRel = knowledge.relation(prop.ownerId);
                                    if (prop.objective == ObjectiveKind::Headquarters &&
                                        (prop.ownerId == knowledge.observerId() || ownerRel == Relation::Allied))
                                        capturingOurHq = true;
                                    const int colSlot = field.columnSlotAt({prop.x, prop.y});
                                    if (colSlot != NO_STOCK_COLUMN)
                                    {
                                        const auto col = mirroredColumn(field.enemyColumn(colSlot));
                                        const MilliFunds swing = incomeSwing(
                                            col.income, waveHorizon, col.ownerBefore, OwnerSign::Enemy);
                                        RelativeStockDetail::checkedAdd(stake, swing < 0 ? -swing : swing);
                                    }
                                    break;
                                }
                            }
                        }
                    }
                }
                targets.push_back({tgtId, capturingOurHq, stake, hp});
            }
            std::stable_sort(targets.begin(), targets.end(), [](const TargetPriority & a, const TargetPriority & b) {
                return std::tuple{a.capturingOurHq, a.stake, -a.targetUnitId} >
                       std::tuple{b.capturingOurHq, b.stake, -b.targetUnitId};
            });
            for (auto & [tgtId, list] : attackersByTarget)
            {
                std::stable_sort(list.begin(), list.end(), [](const WaveAttacker & a, const WaveAttacker & b) {
                    const bool aDraws = a.counterCap > 0;
                    const bool bDraws = b.counterCap > 0;
                    if (aDraws != bDraws) return !aDraws;
                    if (a.diesToCounter != b.diesToCounter) return !a.diesToCounter;
                    if (aDraws && bDraws)
                    {
                        const std::int64_t aEff = static_cast<std::int64_t>(a.dmgSteps) * b.counterCap;
                        const std::int64_t bEff = static_cast<std::int64_t>(b.dmgSteps) * a.counterCap;
                        if (aEff != bEff) return aEff > bEff;
                    }
                    if (a.dmgSteps != b.dmgSteps) return a.dmgSteps > b.dmgSteps;
                    if (a.counterCap != b.counterCap) return a.counterCap < b.counterCap;
                    return a.slot < b.slot;
                });
            }
            // Best-first wave rounds: every target competes head-to-head against the same clean baseline by UnifiedTeamScore.
            while (evaluator.evalCount() < maxEvals && work >= replayTariff)
            {
                const std::vector<int> baseTeam = out.bestTeam;
                UnifiedTeamScore roundBestScore = out.bestScore;
                std::vector<int> roundBestTeam;
                ReplyPassEvaluation roundBestEconEval;
                bool roundImproved = false;
                std::vector<std::vector<int>> waveTrials;
                for (const auto & tp : targets)
                {
                    const auto & list = attackersByTarget[tp.targetUnitId];
                    trialBuf.assign(baseTeam.begin(), baseTeam.end());
                    std::vector<int> waveSlots;
                    std::int32_t cumulativeDmg = 0;
                    bool targetAlreadyFocused = true;
                    for (const auto & att : list)
                    {
                        const auto & member = problem.actors()[static_cast<std::size_t>(att.slot)];
                        int pickedOpt = NO_CANDIDATE;
                        const auto destFree = [&](TilePoint d) {
                            for (const auto & other : problem.actors())
                            {
                                const int s = other.canonicalSlot;
                                if (s == att.slot) continue;
                                if (other.candidates[static_cast<std::size_t>(trialBuf[static_cast<std::size_t>(s)])].destination == d)
                                    return false;
                            }
                            return true;
                        };
                        if (destFree(att.dest))
                            pickedOpt = att.opt;
                        else
                        {
                            auto bestAltKey = std::tuple{-1, -1, std::int32_t{-1}};
                            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                            {
                                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                                if (!c.plannable || c.targetUnitId != tp.targetUnitId || !destFree(c.destination))
                                    continue;
                                const auto * comp = singleComponentOf(c.source.bundle);
                                if (!comp || comp->kind != ComponentKind::Fire || comp->fire.damageSteps <= 0)
                                    continue;
                                const int offFac = isFriendlyFactoryTile(c.destination) ? 0 : 1;
                                const int safe = isSafeCand(c) ? 1 : 0;
                                const auto key = std::tuple{offFac, safe, comp->fire.damageSteps};
                                if (key > bestAltKey)
                                {
                                    bestAltKey = key;
                                    pickedOpt = opt;
                                }
                            }
                        }
                        if (pickedOpt == NO_CANDIDATE) continue;
                        if (trialBuf[static_cast<std::size_t>(att.slot)] != pickedOpt)
                            targetAlreadyFocused = false;
                        trialBuf[static_cast<std::size_t>(att.slot)] = pickedOpt;
                        waveSlots.push_back(att.slot);
                        cumulativeDmg += att.dmgSteps;
                        if (waveSlots.size() >= 2 && !targetAlreadyFocused)
                            waveTrials.push_back(trialBuf);
                        if (cumulativeDmg >= tp.hpSteps)
                            break;
                    }
                }
                runParallelCandidates(
                    waveTrials.size(), roundBestScore,
                    [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                    [&](std::vector<int> & buf, std::size_t wi) {
                        buf = waveTrials[wi];
                    },
                    [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                        ReplyPassEvaluation && econEval) {
                        roundBestScore = score;
                        roundBestTeam = trial;
                        roundBestEconEval = std::move(econEval);
                        roundImproved = true;
                        return true;
                    });
                if (!roundImproved)
                    break;
                setBestTeam(roundBestTeam);
                out.bestScore = roundBestScore;
                setBestEconEval(std::move(roundBestEconEval));
                ++out.pairImprovements;
            }
        }

        // Post-kill breakthrough pass: test blocked movers through enemies killed this turn (or with joint killers).
        if (evaluator.evalCount() < maxEvals && work >= replayTariff)
        {
            // Case A: movers whose required kills are already satisfied by out.bestTeam.
            for (const int slot : order)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
                std::vector<int> readyOpts;
                for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                {
                    const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                    if (!c.plannable || c.requiredKilledEnemyIds.empty()) continue;
                    if (!breakthroughDepsMetBest(slot, c) ||
                        teamIndex.destinationTaken(out.bestTeam, slot, c.destination))
                        continue;
                    readyOpts.push_back(opt);
                }
                if (readyOpts.empty()) continue;
                std::stable_sort(readyOpts.begin(), readyOpts.end(), [&](int a, int b) {
                    const auto & ca = member.candidates[static_cast<std::size_t>(a)];
                    const auto & cb = member.candidates[static_cast<std::size_t>(b)];
                    const int pa = ca.capture.has_value() ? 2 : (ca.targetUnitId != NO_UNIT ? 1 : 0);
                    const int pb = cb.capture.has_value() ? 2 : (cb.targetUnitId != NO_UNIT ? 1 : 0);
                    if (pa != pb) return pa > pb;
                    return ca.immediateValue.economicValue > cb.immediateValue.economicValue;
                });
                const std::size_t cap = std::min(readyOpts.size(), UNIFIED_MAX_BREAKTHROUGH_TRIALS_PER_ACTOR);
                runParallelCandidates(
                    cap, out.bestScore,
                    [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                    [&](std::vector<int> & buf, std::size_t bi) {
                        buf[static_cast<std::size_t>(slot)] = readyOpts[bi];
                    },
                    [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                        ReplyPassEvaluation && econEval) {
                        setBestTeam(trial);
                        out.bestScore = score;
                        setBestEconEval(std::move(econEval));
                        ++out.pairImprovements;
                        return false;
                    });
            }
            // Case B: pair unkilled blocking enemies with available killers to unlock single-target breakthroughs.
            std::vector<std::int32_t> pendingTargets;
            for (const int slot : order)
            {
                const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
                for (const auto & c : member.candidates)
                {
                    if (!c.plannable || c.requiredKilledEnemyIds.size() != 1) continue;
                    const std::int32_t reqId = c.requiredKilledEnemyIds.front();
                    if (teamIndex.totalDmgOn(reqId) >= targetHpStepsFor(reqId)) continue;
                    if (std::ranges::find(pendingTargets, reqId) == pendingTargets.end())
                    {
                        pendingTargets.push_back(reqId);
                        if (pendingTargets.size() >= UNIFIED_MAX_JOINT_BREAKTHROUGH_TARGETS) break;
                    }
                }
                if (pendingTargets.size() >= UNIFIED_MAX_JOINT_BREAKTHROUGH_TARGETS) break;
            }
            for (const std::int32_t reqId : pendingTargets)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                const std::int32_t reqHp = targetHpStepsFor(reqId);
                if (teamIndex.totalDmgOn(reqId) >= reqHp) continue;
                struct BreakMover { int slot{0}; int opt{NO_CANDIDATE}; int prio{0}; MilliFunds val{0}; };
                std::vector<BreakMover> movers;
                for (const int slot : order)
                {
                    const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
                    int bestOpt = NO_CANDIDATE;
                    int bestPrio = -1;
                    MilliFunds bestVal = std::numeric_limits<MilliFunds>::min();
                    for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                    {
                        const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                        if (!c.plannable || c.requiredKilledEnemyIds.size() != 1 ||
                            c.requiredKilledEnemyIds.front() != reqId)
                            continue;
                        if (teamIndex.destinationTaken(out.bestTeam, slot, c.destination))
                            continue;
                        const int prio = c.capture.has_value() ? 2 : (c.targetUnitId != NO_UNIT ? 1 : 0);
                        if (bestOpt == NO_CANDIDATE || std::tuple{prio, c.immediateValue.economicValue} >
                            std::tuple{bestPrio, bestVal})
                        {
                            bestOpt = opt;
                            bestPrio = prio;
                            bestVal = c.immediateValue.economicValue;
                        }
                    }
                    if (bestOpt != NO_CANDIDATE)
                        movers.push_back({slot, bestOpt, bestPrio, bestVal});
                }
                if (movers.empty()) continue;
                std::stable_sort(movers.begin(), movers.end(), [](const BreakMover & a, const BreakMover & b) {
                    return std::tuple{a.prio, a.val} > std::tuple{b.prio, b.val};
                });
                const std::size_t moverCap = std::min(movers.size(), UNIFIED_MAX_MOVERS_PER_BREAKTHROUGH_TARGET);
                for (std::size_t mi = 0; mi < moverCap; ++mi)
                {
                    if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                    const BreakMover & bm = movers[mi];
                    const auto & breakCand = problem.actors()[static_cast<std::size_t>(bm.slot)].candidates[static_cast<std::size_t>(bm.opt)];
                    struct KillerFireOpt
                    {
                        int opt{NO_CANDIDATE};
                        std::int32_t dmgSteps{0};
                        TilePoint dest{INVALID_TILE};
                        int offFactory{0};
                        int safe{0};
                    };
                    struct KillerPoolEntry
                    {
                        int slot{0};
                        std::int32_t prevOnReq{0};
                        std::int32_t maxGain{0};
                        std::vector<KillerFireOpt> opts;
                    };
                    const std::int32_t baseDmg = teamIndex.totalDmgOn(reqId, bm.slot);
                    std::vector<KillerPoolEntry> pool;
                    for (const int attSlot : order)
                    {
                        if (attSlot == bm.slot) continue;
                        const auto & attMember = problem.actors()[static_cast<std::size_t>(attSlot)];
                        const int curOpt = out.bestTeam[static_cast<std::size_t>(attSlot)];
                        std::int32_t prevOnReq = 0;
                        if (curOpt >= 0 && curOpt < static_cast<int>(attMember.candidates.size()))
                        {
                            const auto & curC = attMember.candidates[static_cast<std::size_t>(curOpt)];
                            if (curC.capture.has_value()) continue;
                            if (curC.targetUnitId == reqId)
                            {
                                if (const auto * comp = singleComponentOf(curC.source.bundle);
                                    comp && comp->kind == ComponentKind::Fire)
                                    prevOnReq = comp->fire.damageSteps;
                            }
                        }
                        // Keep best firing option per distinct tile so 2-3 wallbreak killers can occupy separate clear spaces.
                        std::map<std::pair<std::int32_t, std::int32_t>, KillerFireOpt> byDest;
                        for (int opt = 0; opt < static_cast<int>(attMember.candidates.size()); ++opt)
                        {
                            if (opt == curOpt) continue;
                            const auto & c = attMember.candidates[static_cast<std::size_t>(opt)];
                            if (!c.plannable || c.targetUnitId != reqId || !c.requiredKilledEnemyIds.empty())
                                continue;
                            if (c.destination == breakCand.destination)
                                continue;
                            const auto * comp = singleComponentOf(c.source.bundle);
                            if (!comp || comp->kind != ComponentKind::Fire || comp->fire.damageSteps <= prevOnReq)
                                continue;
                            const int offFac = isFriendlyFactoryTile(c.destination) ? 0 : 1;
                            const int safe = isSafeCand(c) ? 1 : 0;
                            const KillerFireOpt kfo{opt, comp->fire.damageSteps, c.destination, offFac, safe};
                            const auto dKey = std::pair{c.destination.x, c.destination.y};
                            auto it = byDest.find(dKey);
                            if (it == byDest.end() ||
                                std::tuple{kfo.dmgSteps, kfo.offFactory, kfo.safe} >
                                    std::tuple{it->second.dmgSteps, it->second.offFactory, it->second.safe})
                                byDest[dKey] = kfo;
                        }
                        if (byDest.empty()) continue;
                        KillerPoolEntry entry;
                        entry.slot = attSlot;
                        entry.prevOnReq = prevOnReq;
                        for (const auto & [_, kfo] : byDest)
                            entry.opts.push_back(kfo);
                        std::stable_sort(entry.opts.begin(), entry.opts.end(), [](const KillerFireOpt & a, const KillerFireOpt & b) {
                            return std::tuple{a.dmgSteps, a.offFactory, a.safe} >
                                   std::tuple{b.dmgSteps, b.offFactory, b.safe};
                        });
                        if (entry.opts.size() > UNIFIED_MAX_WALLBREAK_OPTS_PER_KILLER)
                            entry.opts.resize(UNIFIED_MAX_WALLBREAK_OPTS_PER_KILLER);
                        entry.maxGain = entry.opts.front().dmgSteps - prevOnReq;
                        if (entry.maxGain > 0)
                            pool.push_back(std::move(entry));
                    }
                    if (pool.empty()) continue;
                    std::stable_sort(pool.begin(), pool.end(), [](const KillerPoolEntry & a, const KillerPoolEntry & b) {
                        return a.maxGain > b.maxGain;
                    });
                    if (pool.size() > UNIFIED_MAX_WALLBREAK_KILLER_POOL)
                        pool.resize(UNIFIED_MAX_WALLBREAK_KILLER_POOL);

                    // Assign 1..3 killers onto distinct free clear spaces around the blocker for 2-to-3 unit wallbreaks.
                    std::vector<int> baseMoverTrial = out.bestTeam;
                    baseMoverTrial[static_cast<std::size_t>(bm.slot)] = bm.opt;
                    std::vector<std::vector<std::pair<int, int>>> lethalCombos;
                    std::vector<std::pair<int, int>> chosen;
                    std::vector<TilePoint> usedDests;
                    usedDests.push_back(breakCand.destination);
                    const auto destBlockedByFixedActor = [&](TilePoint dest, const std::vector<std::pair<int, int>> & curChosen) {
                        if (onSearchGrid(dest))
                        {
                            const std::size_t ci = gridCell(dest);
                            const int cnt = teamIndex.destCount[ci];
                            if (cnt == 0)
                                return false;
                            if (cnt == 1)
                            {
                                const int s = teamIndex.destSlotSum[ci];
                                if (s == bm.slot)
                                    return false;
                                return !std::ranges::any_of(curChosen, [&](const auto & p) { return p.first == s; });
                            }
                        }
                        for (const auto & other : problem.actors())
                        {
                            const int s = other.canonicalSlot;
                            if (s == bm.slot) continue;
                            if (std::ranges::any_of(curChosen, [&](const auto & p) { return p.first == s; }))
                                continue;
                            if (other.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(s)])].destination == dest)
                                return true;
                        }
                        return false;
                    };
                    const auto dfsKillers = [&](auto & self, std::size_t startIdx, std::int32_t curDmg,
                                                std::size_t maxKillers) -> void {
                        if (lethalCombos.size() >= UNIFIED_MAX_WALLBREAK_COMBOS_PER_MOVER) return;
                        if (curDmg >= reqHp)
                        {
                            bool valid = true;
                            for (const auto & [kSlot, kOpt] : chosen)
                            {
                                const TilePoint kDest = problem.actors()[static_cast<std::size_t>(kSlot)]
                                    .candidates[static_cast<std::size_t>(kOpt)].destination;
                                if (destBlockedByFixedActor(kDest, chosen))
                                {
                                    valid = false;
                                    break;
                                }
                            }
                            if (valid)
                                lethalCombos.push_back(chosen);
                            return;
                        }
                        if (chosen.size() >= maxKillers || startIdx >= pool.size()) return;
                        std::int32_t optimistic = curDmg;
                        const std::size_t slotsLeft = maxKillers - chosen.size();
                        for (std::size_t k = 0; k < slotsLeft && startIdx + k < pool.size(); ++k)
                            optimistic += pool[startIdx + k].maxGain;
                        if (optimistic < reqHp) return;
                        for (std::size_t idx = startIdx; idx < pool.size(); ++idx)
                        {
                            if (lethalCombos.size() >= UNIFIED_MAX_WALLBREAK_COMBOS_PER_MOVER) return;
                            const auto & entry = pool[idx];
                            for (const auto & kfo : entry.opts)
                            {
                                if (std::ranges::find(usedDests, kfo.dest) != usedDests.end())
                                    continue;
                                chosen.emplace_back(entry.slot, kfo.opt);
                                usedDests.push_back(kfo.dest);
                                self(self, idx + 1, curDmg + (kfo.dmgSteps - entry.prevOnReq), maxKillers);
                                usedDests.pop_back();
                                chosen.pop_back();
                                if (lethalCombos.size() >= UNIFIED_MAX_WALLBREAK_COMBOS_PER_MOVER) return;
                            }
                        }
                    };
                    for (std::size_t kCount = 1;
                         kCount <= UNIFIED_MAX_ADDITIONAL_WALLBREAK_KILLERS &&
                         lethalCombos.size() < UNIFIED_MAX_WALLBREAK_COMBOS_PER_MOVER;
                         ++kCount)
                    {
                        dfsKillers(dfsKillers, 0, baseDmg, kCount);
                    }
                    bool improvedThisMover = false;
                    runParallelCandidates(
                        lethalCombos.size(), out.bestScore,
                        [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                        [&](std::vector<int> & buf, std::size_t ci) {
                            buf.assign(baseMoverTrial.begin(), baseMoverTrial.end());
                            for (const auto & [kSlot, kOpt] : lethalCombos[ci])
                                buf[static_cast<std::size_t>(kSlot)] = kOpt;
                        },
                        [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                            ReplyPassEvaluation && econEval) {
                            setBestTeam(trial);
                            out.bestScore = score;
                            setBestEconEval(std::move(econEval));
                            ++out.pairImprovements;
                            improvedThisMover = true;
                            return false;
                        });
                    if (improvedThisMover)
                        break;
                }
            }
            // Case C: wallbreak killer <-> breach-follower role-swap (e.g. weaker killer finishes blocker while stronger killer enters breach).
            for (const int slotF : order)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                const auto & actorF = problem.actors()[static_cast<std::size_t>(slotF)];
                const int curOptF = out.bestTeam[static_cast<std::size_t>(slotF)];
                const auto & candF = actorF.candidates[static_cast<std::size_t>(curOptF)];
                if (candF.requiredKilledEnemyIds.size() != 1) continue;
                const std::int32_t reqId = candF.requiredKilledEnemyIds.front();
                const std::int32_t reqHp = targetHpStepsFor(reqId);
                std::vector<int> killerSlots;
                std::int32_t totalDmgOnReq = 0;
                for (const int s : order)
                {
                    if (s == slotF) continue;
                    const auto & a = problem.actors()[static_cast<std::size_t>(s)];
                    const auto & c = a.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(s)])];
                    if (c.targetUnitId != reqId || !c.requiredKilledEnemyIds.empty()) continue;
                    if (const auto * comp = singleComponentOf(c.source.bundle);
                        comp && comp->kind == ComponentKind::Fire && comp->fire.damageSteps > 0)
                    {
                        killerSlots.push_back(s);
                        totalDmgOnReq += comp->fire.damageSteps;
                    }
                }
                for (const int slotK : killerSlots)
                {
                    if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                    const auto & actorK = problem.actors()[static_cast<std::size_t>(slotK)];
                    const int curOptK = out.bestTeam[static_cast<std::size_t>(slotK)];
                    const auto & candK = actorK.candidates[static_cast<std::size_t>(curOptK)];
                    const auto * compK = singleComponentOf(candK.source.bundle);
                    const std::int32_t dmgK = (compK && compK->kind == ComponentKind::Fire) ? compK->fire.damageSteps : 0;
                    const std::int32_t otherDmgOnReq = totalDmgOnReq - dmgK;

                    int swapOptK = NO_CANDIDATE;
                    MilliFunds bestValK = std::numeric_limits<MilliFunds>::min();
                    for (int optK = 0; optK < static_cast<int>(actorK.candidates.size()); ++optK)
                    {
                        const auto & cK = actorK.candidates[static_cast<std::size_t>(optK)];
                        if (!cK.plannable || cK.requiredKilledEnemyIds.size() != 1 ||
                            cK.requiredKilledEnemyIds.front() != reqId)
                            continue;
                        if (cK.destination != candF.destination)
                            continue;
                        if (candF.targetUnitId != NO_UNIT && cK.targetUnitId != candF.targetUnitId)
                            continue;
                        if (candF.capture.has_value() != cK.capture.has_value())
                            continue;
                        if (swapOptK == NO_CANDIDATE || cK.immediateValue.economicValue > bestValK)
                        {
                            swapOptK = optK;
                            bestValK = cK.immediateValue.economicValue;
                        }
                    }
                    if (swapOptK == NO_CANDIDATE) continue;

                    int swapOptF = NO_CANDIDATE;
                    auto bestKeyF = std::tuple{-1, -1, std::int32_t{-1}, std::numeric_limits<MilliFunds>::min()};
                    for (int optF = 0; optF < static_cast<int>(actorF.candidates.size()); ++optF)
                    {
                        const auto & cF = actorF.candidates[static_cast<std::size_t>(optF)];
                        if (!cF.plannable || cF.targetUnitId != reqId || !cF.requiredKilledEnemyIds.empty())
                            continue;
                        if (cF.destination == candF.destination)
                            continue;
                        if (cF.destination != candK.destination &&
                            teamIndex.destinationTaken(out.bestTeam, slotF, cF.destination))
                            continue;
                        const auto * compF = singleComponentOf(cF.source.bundle);
                        if (!compF || compF->kind != ComponentKind::Fire || otherDmgOnReq + compF->fire.damageSteps < reqHp)
                            continue;
                        const int onKDest = cF.destination == candK.destination ? 1 : 0;
                        const int safeF = isSafeForBestTeam(cF, slotF) ? 1 : 0;
                        const auto key = std::tuple{safeF, onKDest, compF->fire.damageSteps, cF.immediateValue.economicValue};
                        if (swapOptF == NO_CANDIDATE || key > bestKeyF)
                        {
                            swapOptF = optF;
                            bestKeyF = key;
                        }
                    }
                    if (swapOptF == NO_CANDIDATE) continue;

                    trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                    trialBuf[static_cast<std::size_t>(slotK)] = swapOptK;
                    trialBuf[static_cast<std::size_t>(slotF)] = swapOptF;
                    if (!allowedByPrior(trialBuf)) continue;
                    const std::vector<CombatFireOrder> trialOrders = evaluator.buildDefaultFireOrders(trialBuf);
                    ReplyPassEvaluation econEval;
                    const auto score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval, trialOrders);
                    if (score.strictlyBetterThan(out.bestScore))
                    {
                        evaluator.commitLastEvalTransportTargets();
                        setBestTeam(trialBuf);
                        out.bestScore = score;
                        setBestEconEval(std::move(econEval));
                        ++out.pairImprovements;
                        break;
                    }
                }
            }
        }

        // Evaluate in-place captures strictly under the Section 13 ranking key.
        for (const int slot : order)
        {
            if (work < replayTariff) break;
            const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
            if (member.stockRow == NO_STOCK_ROW) continue;
            const int curOpt = out.bestTeam[static_cast<std::size_t>(slot)];
            const auto & curCand = member.candidates[static_cast<std::size_t>(curOpt)];
            if (curCand.capture.has_value() || curCand.targetUnitId != NO_UNIT) continue;
            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
            {
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (!c.plannable || !c.capture.has_value() || c.destination != curCand.destination) continue;
                trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                trialBuf[static_cast<std::size_t>(slot)] = opt;
                if (!allowedByPrior(trialBuf)) break;
                ReplyPassEvaluation econEval;
                const auto score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval);
                if (score.strictlyBetterThan(out.bestScore))
                {
                    evaluator.commitLastEvalTransportTargets();
                    setBestTeam(trialBuf);
                    out.bestScore = score;
                    setBestEconEval(std::move(econEval));
                }
                break;
            }
        }

        // Evaluate same-tile zero-counter shots strictly under the Section 13 ranking key.
        for (const int slot : order)
        {
            if (work < replayTariff) break;
            const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
            const int curOpt = out.bestTeam[static_cast<std::size_t>(slot)];
            const auto & curCand = member.candidates[static_cast<std::size_t>(curOpt)];
            if (curCand.targetUnitId != NO_UNIT || curCand.capture.has_value()) continue;
            const int actorKi = member.knowledgeUnitIndex;
            const bool indirect = actorKi >= 0 && actorKi < static_cast<int>(knowledge.units().size()) &&
                knowledge.units()[static_cast<std::size_t>(actorKi)].minRange > 1;
            int bestFreeOpt = NO_CANDIDATE;
            std::int32_t bestFreeDmg = 0;
            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
            {
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (!c.plannable || c.destination != curCand.destination || c.targetUnitId == NO_UNIT) continue;
                const auto * comp = singleComponentOf(c.source.bundle);
                if (!comp || comp->kind != ComponentKind::Fire || comp->fire.damageSteps <= 0) continue;
                if (!indirect && comp->fire.counterSteps > 0) continue;
                if (!isTerrainTargetId(c.targetUnitId))
                {
                    const int targetKi = teamIndex.findKiByEngineId(c.targetUnitId);
                    if (targetKi != NO_UNIT)
                    {
                        if (const auto it = bestEconEval.enemyAfterOwn.find(targetKi);
                            it != bestEconEval.enemyAfterOwn.end() && it->second <= 0.0)
                            continue;
                    }
                }
                if (bestFreeOpt == NO_CANDIDATE || comp->fire.damageSteps > bestFreeDmg)
                {
                    bestFreeOpt = opt;
                    bestFreeDmg = comp->fire.damageSteps;
                }
            }
            if (bestFreeOpt == NO_CANDIDATE) continue;
            trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
            trialBuf[static_cast<std::size_t>(slot)] = bestFreeOpt;
            if (!allowedByPrior(trialBuf)) continue;
            ReplyPassEvaluation econEval;
            const auto score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval);
            if (score.strictlyBetterThan(out.bestScore))
            {
                evaluator.commitLastEvalTransportTargets();
                setBestTeam(trialBuf);
                out.bestScore = score;
                setBestEconEval(std::move(econEval));
            }
        }

        // Same-target firing-tile swap pass: let focus-fire partners trade tiles (e.g. put first shooter on a city).
        if (work >= replayTariff)
        {
            std::map<int, std::vector<int>> shootersByTarget;
            for (const int slot : order)
            {
                const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
                const int curOpt = out.bestTeam[static_cast<std::size_t>(slot)];
                const auto & curCand = member.candidates[static_cast<std::size_t>(curOpt)];
                if (curCand.targetUnitId != NO_UNIT)
                    shootersByTarget[curCand.targetUnitId].push_back(slot);
            }
            for (const auto & [tgtId, shooterSlots] : shootersByTarget)
            {
                if (shooterSlots.size() < 2) continue;
                for (std::size_t i = 0; i < shooterSlots.size() && work >= replayTariff; ++i)
                {
                    for (std::size_t j = i + 1; j < shooterSlots.size() && work >= replayTariff; ++j)
                    {
                        const int slotA = shooterSlots[i];
                        const int slotB = shooterSlots[j];
                        const auto & actorA = problem.actors()[static_cast<std::size_t>(slotA)];
                        const auto & actorB = problem.actors()[static_cast<std::size_t>(slotB)];
                        const TilePoint destA = actorA.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotA)])].destination;
                        const TilePoint destB = actorB.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotB)])].destination;
                        if (destA == destB) continue;
                        int swapOptA = NO_CANDIDATE;
                        int swapOptB = NO_CANDIDATE;
                        for (int opt = 0; opt < static_cast<int>(actorA.candidates.size()); ++opt)
                        {
                            const auto & c = actorA.candidates[static_cast<std::size_t>(opt)];
                            if (c.plannable && c.targetUnitId == tgtId && c.destination == destB)
                            {
                                swapOptA = opt;
                                break;
                            }
                        }
                        for (int opt = 0; opt < static_cast<int>(actorB.candidates.size()); ++opt)
                        {
                            const auto & c = actorB.candidates[static_cast<std::size_t>(opt)];
                            if (c.plannable && c.targetUnitId == tgtId && c.destination == destA)
                            {
                                swapOptB = opt;
                                break;
                            }
                        }
                        if (swapOptA == NO_CANDIDATE || swapOptB == NO_CANDIDATE) continue;
                        trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                        trialBuf[static_cast<std::size_t>(slotA)] = swapOptA;
                        trialBuf[static_cast<std::size_t>(slotB)] = swapOptB;
                        if (!allowedByPrior(trialBuf)) continue;
                        const std::vector<CombatFireOrder> trialDefOrders = evaluator.buildDefaultFireOrders(trialBuf);
                        const std::vector<CombatFireOrder> altOrders{
                            CombatFireOrder{actorA.engineUnitId, actorB.engineUnitId}};
                        const std::array<std::vector<CombatFireOrder>, 2> orderChoices{trialDefOrders, altOrders};
                        for (const std::size_t k : {std::size_t{0}, std::size_t{1}})
                        {
                            if (k == 1 && orderChoices[1] == orderChoices[0]) break;
                            if (work < replayTariff) break;
                            ReplyPassEvaluation econEval;
                            const auto score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval, orderChoices[k]);
                            if (score.strictlyBetterThan(out.bestScore))
                            {
                                evaluator.commitLastEvalTransportTargets();
                                setBestTeam(trialBuf);
                                out.bestScore = score;
                                setBestEconEval(std::move(econEval));
                                ++out.pairImprovements;
                            }
                        }
                    }
                }
            }
        }

        // Post-pair polish sweep: let units that moved onto vacated or cleared tiles upgrade WAIT to Fire/Capture.
        if (out.pairImprovements > 0 && evaluator.evalCount() < maxEvals && work >= replayTariff)
        {
            for (const int slot : order)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
                const int currentOpt = out.bestTeam[static_cast<std::size_t>(slot)];
                const std::vector<int> candidates = shortlistForActor(member, slot, currentOpt, fullFireCap, fullPosCap);
                std::vector<int> polishOpts;
                polishOpts.reserve(candidates.size());
                for (const int opt : candidates)
                {
                    if (opt != currentOpt)
                        polishOpts.push_back(opt);
                }
                int chosenOpt = currentOpt;
                runParallelCandidates(
                    polishOpts.size(), out.bestScore,
                    [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                    [&](std::vector<int> & buf, std::size_t pi) {
                        buf[static_cast<std::size_t>(slot)] = polishOpts[pi];
                    },
                    [&](std::size_t pi, const std::vector<int> &, const UnifiedTeamScore & score,
                        ReplyPassEvaluation && econEval) {
                        out.bestScore = score;
                        chosenOpt = polishOpts[pi];
                        setBestEconEval(std::move(econEval));
                        return true;
                    });
                if (chosenOpt != currentOpt)
                    setBestTeamSlot(slot, chosenOpt);
            }
        }

        // Exact same-tile dominance polish: never leave a unit on ACTION_WAIT when ACTION_FIRE/CAPTURE from the exact same tile scores higher.
        if (work >= replayTariff)
        {
            for (const int slot : order)
            {
                if (work < replayTariff) break;
                const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
                const int currentOpt = out.bestTeam[static_cast<std::size_t>(slot)];
                if (currentOpt < 0 || currentOpt >= static_cast<int>(member.candidates.size()))
                    continue;
                const auto & curCand = member.candidates[static_cast<std::size_t>(currentOpt)];
                const auto * curComp = singleComponentOf(curCand.source.bundle);
                if (curCand.capture.has_value() ||
                    (curComp != nullptr && (curComp->kind == ComponentKind::Fire || curComp->kind == ComponentKind::Service)))
                    continue;
                std::vector<int> sameTileOpts;
                for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                {
                    if (opt == currentOpt) continue;
                    const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
                    if (!cand.plannable || cand.destination != curCand.destination) continue;
                    const auto * comp = singleComponentOf(cand.source.bundle);
                    const bool isFire = comp != nullptr && comp->kind == ComponentKind::Fire;
                    bool isLegalUnload = false;
                    if (isTransportUnloadBundle(cand.source.bundle) &&
                        cand.target != INVALID_TILE &&
                        !teamIndex.destinationTaken(out.bestTeam, slot, cand.target))
                    {
                        const int reqPassKi = conditionalUnloadPassKi(member, cand);
                        isLegalUnload = reqPassKi == NO_UNIT || !isNoopSameTurnUnload(reqPassKi, cand.target);
                    }
                    if (!isFire && !cand.capture.has_value() && !isLegalUnload) continue;
                    sameTileOpts.push_back(opt);
                }
                int chosenOpt = currentOpt;
                runParallelCandidates(
                    sameTileOpts.size(), out.bestScore,
                    [&]() { return work >= replayTariff; },
                    [&](std::vector<int> & buf, std::size_t si) {
                        buf[static_cast<std::size_t>(slot)] = sameTileOpts[si];
                    },
                    [&](std::size_t si, const std::vector<int> &, const UnifiedTeamScore & score,
                        ReplyPassEvaluation && econEval) {
                        out.bestScore = score;
                        chosenOpt = sameTileOpts[si];
                        setBestEconEval(std::move(econEval));
                        return true;
                    });
                if (chosenOpt != currentOpt)
                    setBestTeamSlot(slot, chosenOpt);
            }
        }

        // Value-kept multi-attacker fire-order pass: test every focus-fire sequence and redundant-shooter drop under Section 13.
        const std::vector<CombatFireOrder> defaultFinalOrders = evaluator.buildDefaultFireOrders(out.bestTeam);
        if (out.bestFireOrders.empty())
        {
            out.bestFireOrders = defaultFinalOrders;
        }
        else if (out.bestFireOrders != defaultFinalOrders && work >= replayTariff)
        {
            ReplyPassEvaluation customEval;
            const auto customScore = evaluator.evaluate(out.bestTeam, nullptr, &customEval, out.bestFireOrders, false);
            ReplyPassEvaluation defEval;
            const auto defScore = evaluator.evaluate(out.bestTeam, nullptr, &defEval, defaultFinalOrders, false);
            if (!customScore.valid || (defScore.valid && !customScore.strictlyBetterThan(defScore)))
            {
                out.bestFireOrders = defaultFinalOrders;
                if (defScore.valid)
                {
                    out.bestScore = defScore;
                    setBestEconEval(std::move(defEval));
                }
            }
            else
            {
                out.bestScore = customScore;
                setBestEconEval(std::move(customEval));
            }
        }
        if (!out.bestFireOrders.empty() && work >= replayTariff)
        {
            bool droppedRedundant = true;
            while (droppedRedundant && !out.bestFireOrders.empty() && work >= replayTariff)
            {
                droppedRedundant = false;
                for (const auto & fo : out.bestFireOrders)
                {
                    for (const int dropId : {fo.first, fo.second})
                    {
                        if (work < replayTariff) break;
                        const int dropSlot = findActorSlotByEngineId(dropId);
                        if (dropSlot < 0 || !unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(dropSlot)]))
                            continue;
                        const auto & member = problem.actors()[static_cast<std::size_t>(dropSlot)];
                        const int curOpt = out.bestTeam[static_cast<std::size_t>(dropSlot)];
                        const auto & curCand = member.candidates[static_cast<std::size_t>(curOpt)];
                        int nonFireOpt = NO_CANDIDATE;
                        for (int k = 0; k < static_cast<int>(member.candidates.size()); ++k)
                        {
                            const auto & kc = member.candidates[static_cast<std::size_t>(k)];
                            if (kc.plannable && kc.targetUnitId == NO_UNIT && kc.destination == curCand.destination)
                            {
                                nonFireOpt = k;
                                break;
                            }
                        }
                        if (nonFireOpt == NO_CANDIDATE)
                            nonFireOpt = findInPlaceHoldOrCaptureCandidate(member);
                        if (nonFireOpt == NO_CANDIDATE || nonFireOpt == curOpt)
                            continue;
                        trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                        trialBuf[static_cast<std::size_t>(dropSlot)] = nonFireOpt;
                        if (!allowedByPrior(trialBuf)) continue;
                        const auto trialOrders = evaluator.buildDefaultFireOrders(trialBuf);
                        ReplyPassEvaluation econEval;
                        const auto score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval, trialOrders);
                        if (score.strictlyBetterThan(out.bestScore))
                        {
                            evaluator.commitLastEvalTransportTargets();
                            setBestTeam(trialBuf);
                            out.bestFireOrders = trialOrders;
                            out.bestScore = score;
                            setBestEconEval(std::move(econEval));
                            droppedRedundant = true;
                            break;
                        }
                    }
                    if (droppedRedundant) break;
                }
            }
            for (std::size_t i = 0; i < out.bestFireOrders.size(); ++i)
            {
                if (work < replayTariff) break;
                std::vector<CombatFireOrder> trialOrders = out.bestFireOrders;
                std::swap(trialOrders[i].first, trialOrders[i].second);
                ReplyPassEvaluation econEval;
                const auto score = evaluator.evaluate(out.bestTeam, &out.bestScore, &econEval, trialOrders);
                if (score.strictlyBetterThan(out.bestScore))
                {
                    evaluator.commitLastEvalTransportTargets();
                    out.bestFireOrders = std::move(trialOrders);
                    out.bestScore = score;
                    setBestEconEval(std::move(econEval));
                }
            }
        }

        // Upgrade any post-pair WAIT destination that has a strictly better Fire or Capture on that exact tile.
        if (work >= replayTariff)
        {
            for (const int slot : order)
            {
                if (work < replayTariff)
                    break;
                const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
                const int curOpt = out.bestTeam[static_cast<std::size_t>(slot)];
                if (curOpt < 0 || curOpt >= static_cast<int>(member.candidates.size()))
                    continue;
                const auto & curCand = member.candidates[static_cast<std::size_t>(curOpt)];
                if (curCand.targetUnitId != NO_UNIT || curCand.capture.has_value())
                    continue;
                for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                {
                    if (opt == curOpt || work < replayTariff)
                        continue;
                    const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                    if (!c.plannable || c.destination != curCand.destination)
                        continue;
                    if (c.targetUnitId == NO_UNIT && !c.capture.has_value())
                        continue;
                    if (!breakthroughDepsMetBest(slot, c))
                        continue;
                    trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                    trialBuf[static_cast<std::size_t>(slot)] = opt;
                    if (!allowedByPrior(trialBuf))
                        continue;
                    const auto trialOrders = evaluator.buildDefaultFireOrders(trialBuf);
                    ReplyPassEvaluation econEval;
                    const auto score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval, trialOrders);
                    if (score.strictlyBetterThan(out.bestScore))
                    {
                        evaluator.commitLastEvalTransportTargets();
                        setBestTeam(trialBuf);
                        out.bestFireOrders = trialOrders;
                        out.bestScore = score;
                        setBestEconEval(std::move(econEval));
                    }
                }
            }
        }

        out.evals = evaluator.evalCount();
        out.pruned = evaluator.prunedCount();
        const bool teamOrOrderChanged = out.bestTeam != std::vector<int>(startingTeam.begin(), startingTeam.end()) ||
                                        !out.bestFireOrders.empty();
        out.improved = teamOrOrderChanged && out.bestScore.strictlyBetterThan(out.baselineScore);
        return out;
    }

} // namespace Coordinator
