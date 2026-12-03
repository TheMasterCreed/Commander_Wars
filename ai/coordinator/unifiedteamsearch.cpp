#include "ai/coordinator/unifiedteamsearch.h"
#include "game/GameEnums.h"

#include <cmath>
#include <queue>
#include <unordered_map>
#include <unordered_set>

namespace Coordinator
{
    namespace
    {
        constexpr std::uint64_t TEAM_HASH_OFFSET_BASIS = 14695981039346656037ULL;
        constexpr std::uint64_t TEAM_HASH_PRIME = 1099511628211ULL;
        constexpr std::uint64_t NOOP_MEMO_TILE_BITS = 16U;
        constexpr std::uint64_t NOOP_MEMO_COORD_MASK = 0xFFFFULL;
        constexpr int FACTORY_BLOCKER_PRIORITY_TIER = 0;
        constexpr int POSITIVE_FIRE_PRIORITY_TIER = 1;
        constexpr int EXPOSED_COMBAT_PRIORITY_TIER = 2;
        constexpr int SAFE_COMBAT_PRIORITY_TIER = 3;
        constexpr int ACTIVE_CAPPER_PRIORITY_TIER = 4;
        constexpr int SURPLUS_CAPPER_PRIORITY_TIER = 5;
        constexpr unsigned REGIME_SHIFT_OFF_PROP = 3U;
        constexpr unsigned REGIME_SHIFT_OFF_FAC = 4U;
        constexpr unsigned REGIME_SHIFT_IN_RING = 5U;
        constexpr unsigned REGIME_SHIFT_ORIGIN = 6U;
        constexpr unsigned REGIME_SHIFT_STARS = 7U;
        constexpr unsigned REGIME_SHIFT_SAFE = 12U;
        constexpr unsigned REGIME_SHIFT_DEF_STARS = 8U;
        constexpr unsigned BLOCKED_FIRE_KEY_SHIFT = 32U;
        constexpr std::size_t REGIME_HASH_TARGET_PRIME = 83492791U;

        bool isMultiOrSingleUnloadBundle(const ActionBundle & b)
        {
            if (b.components.empty())
                return false;
            for (const auto & comp : b.components)
            {
                if (comp.kind != ComponentKind::Service ||
                    comp.service.serviceKind != ServiceActionKind::Unload)
                    return false;
            }
            return true;
        }

        template <typename Fn>
        void forEachUnloadTile(const MasterCandidate & c, Fn && fn)
        {
            if (!isMultiOrSingleUnloadBundle(c.source.bundle))
                return;
            bool emittedAny = false;
            const auto & comps = c.source.bundle.components;
            for (std::size_t i = 0; i < comps.size(); ++i)
            {
                TilePoint uTile = comps[i].service.unloadTile;
                if (uTile == INVALID_TILE && comps.size() == 1)
                    uTile = c.target;
                if (uTile == INVALID_TILE)
                    continue;
                bool dup = false;
                for (std::size_t j = 0; j < i; ++j)
                {
                    TilePoint prev = comps[j].service.unloadTile;
                    if (prev == INVALID_TILE && comps.size() == 1)
                        prev = c.target;
                    if (prev == uTile)
                    {
                        dup = true;
                        break;
                    }
                }
                if (dup)
                    continue;
                emittedAny = true;
                fn(uTile);
            }
            if (!emittedAny && c.target != INVALID_TILE)
                fn(c.target);
        }

        template <typename Fn>
        void forEachConditionalUnloadPassKi(const MasterActor & trAct, const MasterCandidate & c, Fn && fn)
        {
            if (!isMultiOrSingleUnloadBundle(c.source.bundle))
                return;
            const auto & comps = c.source.bundle.components;
            for (const auto & comp : comps)
            {
                if (comp.service.partnerUnitId != NO_UNIT &&
                    comp.service.partnerUnitId != trAct.knowledgeUnitIndex)
                {
                    TilePoint uTile = comp.service.unloadTile;
                    if (uTile == INVALID_TILE && comps.size() == 1)
                        uTile = c.target;
                    fn(comp.service.partnerUnitId, uTile);
                }
            }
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

        bool tileInVec(const std::vector<TilePoint> & vec, TilePoint t)
        {
            return std::ranges::find(vec, t) != vec.end();
        }

        auto captureSeedRank(const MasterCandidate & c,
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
                    continue;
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
            return std::tuple{readyNow, isEnemyHq, canProduce, isEnemyProp, isStrategic,
                              income, -turnsUntil, c.immediateValue.economicValue};
        }

        struct TeamVectorHash
        {
            std::size_t operator()(const std::vector<int> & v) const noexcept
            {
                std::uint64_t h = TEAM_HASH_OFFSET_BASIS;
                for (const int x : v)
                {
                    h ^= static_cast<std::uint64_t>(static_cast<std::uint32_t>(x));
                    h *= TEAM_HASH_PRIME;
                }
                return static_cast<std::size_t>(h);
            }
        };
        struct IncrementalTeamIndex
        {
            const MasterAssignmentProblem & problem;
            const CombatTerrain & local;
            int width{0};
            int height{0};
            std::size_t cellCount{0};
            std::vector<int> occCount;
            std::vector<int> occSlotSum;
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

            void rebuild(std::span<const int> team)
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
                    if (s == skipSlot) continue;
                    const int opt = team[static_cast<std::size_t>(s)];
                    const auto & c = other.candidates[static_cast<std::size_t>(opt)];
                    if (isTransportLoadBundle(c.source.bundle)) continue;
                    if (c.destination == tile)
                        return s;
                    if (isMultiOrSingleUnloadBundle(c.source.bundle))
                    {
                        bool dropHit = false;
                        forEachUnloadTile(c, [&](TilePoint uTile) {
                            if (uTile == tile)
                                dropHit = true;
                        });
                        if (dropHit)
                            return s;
                    }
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
            int bestCapOpt = NO_CANDIDATE;
            auto bestCapRank = captureSeedRank(member.candidates.front(), properties, knowledge);
            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
            {
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (c.plannable && c.capture.has_value() && c.capture->turnsUntilOwned <= 0 &&
                    !openRefinementDestinationTaken(problem, seed, slot, c.destination))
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
                seed[static_cast<std::size_t>(slot)] = bestCapOpt;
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
            int bestCapOpt = NO_CANDIDATE;
            bool bestCapStrategic = false;
            bool bestCapReady = false;
            auto bestCapRank = captureSeedRank(member.candidates.front(), properties, knowledge);
            int bestOpt = NO_CANDIDATE;
            std::pair<int, int> bestDist{std::numeric_limits<int>::max(), std::numeric_limits<int>::max()};
            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
            {
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (!c.plannable || c.targetUnitId != NO_UNIT) continue;
                if (std::ranges::find(friendlyFactories, c.destination) != friendlyFactories.end()) continue;
                if (openRefinementDestinationTaken(problem, seed, slot, c.destination)) continue;
                if (!isSafeCandidate(c)) continue;
                if (c.capture.has_value())
                {
                    const auto rk = captureSeedRank(c, properties, knowledge);
                    if (bestCapOpt == NO_CANDIDATE || rk > bestCapRank)
                    {
                        bestCapOpt = opt;
                        bestCapRank = rk;
                        bestCapReady = c.capture->turnsUntilOwned <= 0;
                        bestCapStrategic = false;
                        for (const auto & prop : properties)
                        {
                            if (TilePoint{prop.x, prop.y} == c.destination)
                            {
                                bestCapStrategic = prop.canProduce || prop.objective != ObjectiveKind::None ||
                                    prop.rawIncomePerTurn == 0;
                                break;
                            }
                        }
                    }
                    continue;
                }
                const int d = (member.stockRow != NO_STOCK_ROW && evaluator.testUnownedPropertyCount() > 0)
                    ? evaluator.unownedPropertyPathDistance(ki, c.destination)
                    : (hasEnemies ? evaluator.enemyPathDistance(ki, c.destination)
                                  : evaluator.combatObjectivePathDistance(ki, c.destination));
                const int ufD = (member.stockRow != NO_STOCK_ROW)
                    ? evaluator.unownedFactoryPathDistance(ki, c.destination)
                    : UNIFIED_UNREACHABLE_COST;
                const std::pair<int, int> distKey{ufD < UNIFIED_UNREACHABLE_COST ? ufD : d, d};
                if (bestOpt == NO_CANDIDATE || distKey < bestDist)
                {
                    bestOpt = opt;
                    bestDist = distKey;
                }
            }
            const bool preferFactoryAdvance = bestOpt != NO_CANDIDATE && !bestCapReady && !bestCapStrategic &&
                member.stockRow != NO_STOCK_ROW && bestDist.first < UNIFIED_UNREACHABLE_COST &&
                evaluator.unownedFactoryPathDistance(ki, curDest) < UNIFIED_UNREACHABLE_COST &&
                bestDist.first < evaluator.unownedFactoryPathDistance(ki, curDest);
            if (bestCapOpt != NO_CANDIDATE && !preferFactoryAdvance)
                seed[static_cast<std::size_t>(slot)] = bestCapOpt;
            else if (bestOpt != NO_CANDIDATE)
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
                int bestCapOpt = NO_CANDIDATE;
                auto bestCapRank = captureSeedRank(member.candidates.front(), properties, knowledge);
                for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                {
                    const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                    if (!c.plannable || !c.capture.has_value()) continue;
                    if (readyOnly && c.capture->turnsUntilOwned > 0) continue;
                    if (safeOnly && !isSafeCandidate(c)) continue;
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
                    seed[static_cast<std::size_t>(slot)] = bestCapOpt;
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
            std::pair<int, int> bestDist{std::numeric_limits<int>::max(), std::numeric_limits<int>::max()};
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
                const int ufD = (member.stockRow != NO_STOCK_ROW)
                    ? evaluator.unownedFactoryPathDistance(ki, c.destination)
                    : UNIFIED_UNREACHABLE_COST;
                const std::pair<int, int> distKey{ufD < UNIFIED_UNREACHABLE_COST ? ufD : d, d};
                if (bestOpt == NO_CANDIDATE || distKey < bestDist)
                {
                    bestOpt = opt;
                    bestDist = distKey;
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
        const UnifiedProductionModel * productionModel,
        UnifiedHqRankWorkerFactory hqRankWorkerFactory)
    {
        UnifiedTeamSearchResult out;
        out.bestTeam.assign(startingTeam.begin(), startingTeam.end());
        if (out.bestTeam.size() != problem.actors().size()) return out;

        std::vector<int> slotByKi(local.units.size(), -1);
        std::unordered_map<std::int32_t, int> slotByEngineId;
        slotByEngineId.reserve(problem.actors().size());
        std::vector<int> conditionalUnloadActors;
        std::vector<int> supportServiceActors;
        for (const auto & act : problem.actors())
        {
            if (act.knowledgeUnitIndex >= 0 && act.knowledgeUnitIndex < static_cast<int>(slotByKi.size()) &&
                slotByKi[static_cast<std::size_t>(act.knowledgeUnitIndex)] < 0)
            {
                slotByKi[static_cast<std::size_t>(act.knowledgeUnitIndex)] = act.canonicalSlot;
            }
            slotByEngineId.emplace(act.engineUnitId, act.canonicalSlot);
            bool hasCondUnload = false;
            bool hasSupportSvc = false;
            for (const auto & c : act.candidates)
            {
                if (!hasCondUnload && hasAnyConditionalUnload(act, c))
                {
                    conditionalUnloadActors.push_back(act.canonicalSlot);
                    hasCondUnload = true;
                }
                if (!hasSupportSvc && isRepairOrSupportBundle(c.source.bundle))
                {
                    supportServiceActors.push_back(act.canonicalSlot);
                    hasSupportSvc = true;
                }
                if (hasCondUnload && hasSupportSvc)
                    break;
            }
        }
        const auto findActorSlotByEngineId = [&](std::int32_t engineId) -> int {
            const auto it = slotByEngineId.find(engineId);
            return it != slotByEngineId.end() ? it->second : -1;
        };
        std::vector<TilePoint> friendlyFactories;
        std::vector<TilePoint> enemyFactories;
        std::vector<TilePoint> unownedProps;
        std::vector<TilePoint> unownedFactories;
        std::vector<TilePoint> unownedStrategicProps;
        std::vector<TilePoint> friendlyRepairSites;
        std::vector<TilePoint> enemyHqs;
        std::vector<TilePoint> ownHqs;
        for (const auto & prop : properties)
        {
            const Relation rel = knowledge.relation(prop.ownerId);
            const bool isEnemyProp = prop.ownerId != NO_OWNER &&
                (knowledge.observerId() == NO_OWNER ? true : rel == Relation::Enemy);
            if (prop.canProduce && prop.ownerId == knowledge.observerId())
                friendlyFactories.push_back({prop.x, prop.y});
            if (prop.canProduce && isEnemyProp)
                enemyFactories.push_back({prop.x, prop.y});
            if (prop.objective == ObjectiveKind::Headquarters && isEnemyProp)
                enemyHqs.push_back({prop.x, prop.y});
            if (prop.objective == ObjectiveKind::Headquarters && prop.ownerId == knowledge.observerId())
                ownHqs.push_back({prop.x, prop.y});
            if (prop.capturable && (prop.ownerId == NO_OWNER || isEnemyProp))
            {
                const TilePoint pt{prop.x, prop.y};
                unownedProps.push_back(pt);
                if (prop.canProduce)
                    unownedFactories.push_back(pt);
                if (prop.canProduce || prop.objective != ObjectiveKind::None || prop.rawIncomePerTurn == 0)
                    unownedStrategicProps.push_back(pt);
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
        for (const auto & member : problem.actors())
        {
            for (const auto & c : member.candidates)
            {
                if (c.plannable && isMissileLaunchBundle(c.source.bundle) &&
                    !tileInVec(unownedStrategicProps, c.destination))
                {
                    unownedStrategicProps.push_back(c.destination);
                }
            }
        }
        std::vector<TilePoint> enemyPositions;
        for (const auto & pawn : local.units)
        {
            if (pawn.present && pawn.enemy && pawn.tile != INVALID_TILE)
                enemyPositions.push_back(pawn.tile);
        }
        std::vector<TilePoint> allObjectiveTiles = unownedProps;
        const auto appendUniqueTile = [&](TilePoint pt) {
            if (pt != INVALID_TILE && std::ranges::find(allObjectiveTiles, pt) == allObjectiveTiles.end())
                allObjectiveTiles.push_back(pt);
        };
        for (const TilePoint ep : enemyPositions)
            appendUniqueTile(ep);
        for (const TilePoint sp : unownedStrategicProps)
            appendUniqueTile(sp);
        for (const TilePoint hq : ownHqs)
            appendUniqueTile(hq);
        for (const TilePoint rs : friendlyRepairSites)
            appendUniqueTile(rs);
        const auto isEnemyHqTile = [&](TilePoint t) -> bool {
            return std::ranges::find(enemyHqs, t) != enemyHqs.end();
        };

        UnifiedTeamEvaluator evaluator(problem, knowledge, field, properties, local, actingBoard,
                                       replayTariff, work, std::move(hqRankFn), std::move(buildSlotsFn),
                                       productionModel, std::move(hqRankWorkerFactory));

        // Reuse evaluator's shared Dial-bucketed & maxStep<=1 turn-stepped path cache directly.
        const auto turnSteppedState = [&](int unitKi, TilePoint from, TilePoint goal, bool allowAdjacent) -> int {
            if (unitKi < 0 || static_cast<std::size_t>(unitKi) >= local.units.size() ||
                from == INVALID_TILE || goal == INVALID_TILE)
                return UNIFIED_UNREACHABLE_COST;
            const int mp = std::max(1, local.units[static_cast<std::size_t>(unitKi)].movement);
            return evaluator.unitTurnSteppedState(unitKi, from, goal, mp, allowAdjacent);
        };
        const auto turnSteppedRingState = [&](int unitKi, TilePoint from, TilePoint target, int minR, int maxR) -> int {
            if (unitKi < 0 || static_cast<std::size_t>(unitKi) >= local.units.size() ||
                from == INVALID_TILE || target == INVALID_TILE || maxR < minR)
                return UNIFIED_UNREACHABLE_COST;
            const int mp = std::max(1, local.units[static_cast<std::size_t>(unitKi)].movement);
            return evaluator.unitAttackRingTurnSteppedState(unitKi, from, target, mp, minR, maxR);
        };
        const auto stateToTurns = [](int state, int mp) noexcept -> int {
            if (state <= 0)
                return 0;
            const int step = std::max(1, mp);
            return state / step + ((state % step) > 0 ? 1 : 0);
        };

        std::vector<std::uint8_t> staticProtectedPartialCapSlots(problem.actors().size(), 0);
        for (const auto & act : problem.actors())
        {
            if (act.canonicalSlot >= 0 &&
                static_cast<std::size_t>(act.canonicalSlot) < staticProtectedPartialCapSlots.size() &&
                isProtectedActivePartialCapture(act, knowledge, properties))
            {
                staticProtectedPartialCapSlots[static_cast<std::size_t>(act.canonicalSlot)] = 1;
            }
        }
        // Gate own-HQ threat strictly on capture-before-interception within horizon (zero arbitrary turn cap).
        std::vector<TilePoint> threatenedOwnHqs;
        if (!ownHqs.empty())
        {
            const int hqThreatHorizon = std::max(1, field.horizonTurns());
            const int hqCapReq = std::max(1, field.capturePointsToCapture() > 0
                                              ? field.capturePointsToCapture() : (UNIT_HP_STEPS * 2));
            std::vector<int> minEnemyFinish(ownHqs.size(), hqThreatHorizon + 1);
            std::vector<int> minEnemyArrive(ownHqs.size(), hqThreatHorizon + 1);
            ActivationField hqThreatAf;
            for (int eKi = 0; eKi < static_cast<int>(local.units.size()); ++eKi)
            {
                const auto & ep = local.units[static_cast<std::size_t>(eKi)];
                if (!ep.present || !ep.enemy || ep.tile == INVALID_TILE)
                    continue;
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
                    continue;
                const int eMove = std::max(1, ep.movement);
                const int eGrid = (ep.travelGrid >= 0 && ep.travelGrid < static_cast<int>(local.grids.size()))
                    ? ep.travelGrid : ep.grid;
                if (eGrid < 0 || static_cast<std::size_t>(eGrid) >= local.grids.size())
                    continue;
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
                            continue;
                        const int curCp = (ep.tile == hq && static_cast<std::size_t>(eKi) < knowledge.units().size())
                            ? std::max(0, static_cast<int>(knowledge.units()[static_cast<std::size_t>(eKi)].capturePoints))
                            : 0;
                        const int remCp = std::max(1, hqCapReq - curCp);
                        const int capTurns = remCp / eRate + ((remCp % eRate) > 0 ? 1 : 0);
                        const int eFinish = act + capTurns;
                        if (eFinish <= hqThreatHorizon && eFinish < minEnemyFinish[hi])
                            minEnemyFinish[hi] = eFinish;
                        if (act < minEnemyArrive[hi])
                            minEnemyArrive[hi] = act;
                    }
                }
                else
                {
                    std::vector<TilePoint> hqDropGoals;
                    hqDropGoals.reserve(ownHqs.size() * (ENTRY_DIRECTIONS.size() + 1));
                    for (const TilePoint hq : ownHqs)
                    {
                        hqDropGoals.push_back(hq);
                        for (const EntryDirection dir : ENTRY_DIRECTIONS)
                        {
                            const StepVector step = entryStep(dir);
                            const TilePoint adj{hq.x + step.dx, hq.y + step.dy};
                            if (adj.x >= 0 && adj.y >= 0 && adj.x < local.width && adj.y < local.height)
                                hqDropGoals.push_back(adj);
                        }
                    }
                    hqThreatAf.build(local.grids[static_cast<std::size_t>(eGrid)], ep.tile, eMove,
                                     hqThreatHorizon, hqDropGoals);
                    const int capTurns = hqCapReq / cargoCapRate + ((hqCapReq % cargoCapRate) > 0 ? 1 : 0);
                    for (std::size_t hi = 0; hi < ownHqs.size(); ++hi)
                    {
                        const TilePoint hq = ownHqs[hi];
                        int bestArr = hqThreatHorizon + 1;
                        const std::int32_t directAct = hqThreatAf.activations(hq.x, hq.y);
                        if (directAct != UNREACHABLE && directAct < bestArr)
                            bestArr = directAct;
                        for (const EntryDirection dir : ENTRY_DIRECTIONS)
                        {
                            const StepVector step = entryStep(dir);
                            const TilePoint adj{hq.x + step.dx, hq.y + step.dy};
                            if (adj.x >= 0 && adj.y >= 0 && adj.x < local.width && adj.y < local.height)
                            {
                                const std::int32_t act = hqThreatAf.activations(adj.x, adj.y);
                                if (act != UNREACHABLE && act + 1 < bestArr)
                                    bestArr = act + 1;
                            }
                        }
                        if (bestArr <= hqThreatHorizon)
                        {
                            const int eFinish = bestArr + capTurns;
                            if (eFinish <= hqThreatHorizon && eFinish < minEnemyFinish[hi])
                                minEnemyFinish[hi] = eFinish;
                            if (bestArr < minEnemyArrive[hi])
                                minEnemyArrive[hi] = bestArr;
                        }
                    }
                }
            }
            for (std::size_t hi = 0; hi < ownHqs.size(); ++hi)
            {
                if (minEnemyFinish[hi] > hqThreatHorizon)
                    continue;
                const TilePoint hq = ownHqs[hi];
                bool interceptedBeforeCapture = false;
                if (minEnemyArrive[hi] > 1)
                {
                    for (int fKi = 0; fKi < static_cast<int>(local.units.size()); ++fKi)
                    {
                        const auto & fp = local.units[static_cast<std::size_t>(fKi)];
                        if (!fp.present || fp.enemy || !fp.hasNativeWeapon || fp.tile == INVALID_TILE)
                            continue;
                        if (static_cast<std::size_t>(fKi) < slotByKi.size())
                        {
                            const int fSlot = slotByKi[static_cast<std::size_t>(fKi)];
                            if (fSlot >= 0 && static_cast<std::size_t>(fSlot) < staticProtectedPartialCapSlots.size() &&
                                staticProtectedPartialCapSlots[static_cast<std::size_t>(fSlot)] != 0)
                                continue;
                        }
                        const auto [fMinR, fMaxR] = evaluator.unitRangePublic(fKi);
                        const int fState = turnSteppedRingState(fKi, fp.tile, hq, fMinR, fMaxR);
                        if (fState < UNIFIED_UNREACHABLE_COST &&
                            stateToTurns(fState, fp.movement) < minEnemyFinish[hi])
                        {
                            interceptedBeforeCapture = true;
                            break;
                        }
                    }
                }
                if (!interceptedBeforeCapture)
                    threatenedOwnHqs.push_back(hq);
            }
        }
        const auto isThreatenedOwnHqTile = [&](TilePoint t) -> bool {
            return tileInVec(threatenedOwnHqs, t);
        };
        const auto isStaticPartialCapAbandon = [&](const MasterActor & act, const MasterCandidate & c) -> bool {
            if (act.canonicalSlot < 0 ||
                static_cast<std::size_t>(act.canonicalSlot) >= staticProtectedPartialCapSlots.size() ||
                staticProtectedPartialCapSlots[static_cast<std::size_t>(act.canonicalSlot)] == 0)
                return false;
            if (isTransportLoadBundle(c.source.bundle))
                return true;
            if (c.capture.has_value() && c.destination != c.origin && !isEnemyHqTile(c.destination))
                return true;
            // Disallow canceling a surviving active partial capture via in-place or moving ACTION_WAIT unless defending a threatened own HQ.
            const bool isPureWait = !c.capture.has_value() && c.targetUnitId == NO_UNIT &&
                !isMultiOrSingleUnloadBundle(c.source.bundle) &&
                !isRepairOrSupportBundle(c.source.bundle) &&
                !isMissileLaunchBundle(c.source.bundle);
            if (!isPureWait)
                return false;
            if (c.destination == c.origin)
                return true;
            return !isThreatenedOwnHqTile(c.destination) && !isEnemyHqTile(c.destination);
        };

        std::unordered_map<int, ActivationField> originActivationByKi;
        ActivationField dropActivationScratch;
        std::unordered_map<std::uint64_t, bool> noopSameTurnMemo;
        const auto isNoopSameTurnUnload = [&](int trKi, int passKi, TilePoint unloadTile) -> bool {
            (void)trKi;
            if (passKi < 0 || static_cast<std::size_t>(passKi) >= local.units.size() ||
                unloadTile == INVALID_TILE)
                return false;
            const auto & pp = local.units[static_cast<std::size_t>(passKi)];
            if (!pp.present || pp.tile == INVALID_TILE)
                return false;
            if (unloadTile == pp.tile)
                return true;
            const std::uint64_t memoKey =
                (static_cast<std::uint64_t>(static_cast<std::uint32_t>(passKi)) << (NOOP_MEMO_TILE_BITS * 2)) |
                ((static_cast<std::uint64_t>(static_cast<std::uint32_t>(unloadTile.x)) & NOOP_MEMO_COORD_MASK)
                 << NOOP_MEMO_TILE_BITS) |
                (static_cast<std::uint64_t>(static_cast<std::uint32_t>(unloadTile.y)) & NOOP_MEMO_COORD_MASK);
            if (const auto it = noopSameTurnMemo.find(memoKey); it != noopSameTurnMemo.end())
                return it->second;
            const auto memoize = [&](bool res) {
                noopSameTurnMemo.emplace(memoKey, res);
                return res;
            };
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
                        return memoize(true);
                }
            }
            const int passMove = std::max(1, pp.movement);
            const int footDist = turnSteppedState(passKi, pp.tile, unloadTile, false);
            if (footDist <= passMove)
                return memoize(true);
            // Armed combat drops beyond 1-turn walk reach onto an active E0 combat/screen tile immediately alter Day-1 night defense.
            if (pp.hasNativeWeapon)
            {
                for (int eKi = 0; eKi < static_cast<int>(local.units.size()); ++eKi)
                {
                    const auto & ep = local.units[static_cast<std::size_t>(eKi)];
                    if (!ep.present || !ep.enemy || !ep.hasNativeWeapon || ep.tile == INVALID_TILE)
                        continue;
                    const auto [eMinR, eMaxR] = evaluator.unitRangePublic(eKi);
                    if (eMinR > 1)
                    {
                        const int md = manhattanDistance(ep.tile, unloadTile);
                        if (md >= eMinR && md <= eMaxR)
                            return memoize(false);
                    }
                    else if (turnSteppedRingState(eKi, ep.tile, unloadTile, eMinR, eMaxR) <= std::max(1, ep.movement))
                    {
                        return memoize(false);
                    }
                }
            }
            // Same-island physical no-op: drop (+1 turn spent acting) never beats walking directly to any objective.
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
                            continue;
                        const std::int32_t walkAct = origIt->second.activations(goal.x, goal.y);
                        if (walkAct == UNREACHABLE || dropAct + 1 < walkAct)
                        {
                            strictlyFasterAny = true;
                            break;
                        }
                    }
                    if (!strictlyFasterAny)
                        return memoize(true);
                }
            }
            return memoize(false);
        };
        const auto isDisallowedNoopCondUnload = [&](const MasterActor & trAct, const MasterCandidate & c) -> bool {
            bool noop = false;
            forEachConditionalUnloadPassKi(trAct, c, [&](int reqPassKi, TilePoint uTile) {
                if (!noop && isNoopSameTurnUnload(trAct.knowledgeUnitIndex, reqPassKi, uTile))
                    noop = true;
            });
            return noop;
        };
        const auto isSupportServiceCandidateLegal = [&](const std::vector<int> & team, int svcSlot) -> bool {
            const auto & svcAct = problem.actors()[static_cast<std::size_t>(svcSlot)];
            const int ch = team[static_cast<std::size_t>(svcSlot)];
            if (ch < 0 || ch >= static_cast<int>(svcAct.candidates.size()))
                return true;
            const auto & svcCand = svcAct.candidates[static_cast<std::size_t>(ch)];
            const auto * comp = singleComponentOf(svcCand.source.bundle);
            if (comp == nullptr || comp->kind != ComponentKind::Service)
                return true;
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
                    pSlot = findActorSlotByEngineId(svcCand.targetUnitId);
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
                            continue;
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
                        return true;
                    if (pCh < 0 || pCh >= static_cast<int>(pAct.candidates.size()))
                        return false;
                    const auto & pCand = pAct.candidates[static_cast<std::size_t>(pCh)];
                    if (isTransportLoadBundle(pCand.source.bundle))
                        return false;
                    if (tgtTile != INVALID_TILE && pCand.destination != tgtTile)
                        return false;
                    if (tgtTile == INVALID_TILE &&
                        manhattanDistance(pCand.destination, svcCand.destination) != 1)
                        return false;
                }
            }
            else if (comp->service.serviceKind == ServiceActionKind::SupportAll)
            {
                bool anyAdjPartnerStays = false;
                bool anyAdjActorChanged = false;
                for (int uKi = 0; uKi < static_cast<int>(local.units.size()); ++uKi)
                {
                    if (uKi == svcAct.knowledgeUnitIndex)
                        continue;
                    const auto & up = local.units[static_cast<std::size_t>(uKi)];
                    if (!up.present || up.enemy || up.tile == INVALID_TILE)
                        continue;
                    if (manhattanDistance(up.tile, svcCand.destination) != 1)
                        continue;
                    const int oSlot = static_cast<std::size_t>(uKi) < slotByKi.size()
                        ? slotByKi[static_cast<std::size_t>(uKi)] : -1;
                    if (oSlot < 0)
                    {
                        anyAdjPartnerStays = true;
                        break;
                    }
                    const auto & oAct = problem.actors()[static_cast<std::size_t>(oSlot)];
                    const int oCh = team[static_cast<std::size_t>(oSlot)];
                    if (static_cast<std::size_t>(oSlot) < startingTeam.size() &&
                        oCh != startingTeam[static_cast<std::size_t>(oSlot)])
                        anyAdjActorChanged = true;
                    if (oCh >= 0 && oCh < static_cast<int>(oAct.candidates.size()))
                    {
                        const auto & oCand = oAct.candidates[static_cast<std::size_t>(oCh)];
                        if (!isTransportLoadBundle(oCand.source.bundle) &&
                            manhattanDistance(oCand.destination, svcCand.destination) == 1)
                        {
                            anyAdjPartnerStays = true;
                            break;
                        }
                    }
                }
                if (!anyAdjPartnerStays && !(svcFixedAtStart && !anyAdjActorChanged))
                    return false;
            }
            return true;
        };
        const auto actorOriginOf = [](const MasterActor & a) -> TilePoint {
            return a.candidates.empty() ? INVALID_TILE : a.candidates.front().origin;
        };
        const auto transportOriginByEngineId = [&](std::int32_t engineUnitId) -> TilePoint {
            const int trSlot = findActorSlotByEngineId(engineUnitId);
            if (trSlot >= 0)
            {
                return actorOriginOf(problem.actors()[static_cast<std::size_t>(trSlot)]);
            }
            for (const auto & up : local.units)
            {
                if (up.present && !up.enemy && up.engineUnitId == engineUnitId)
                {
                    return up.tile;
                }
            }
            return INVALID_TILE;
        };
        const auto isForwardRendezvousLoad = [&](const MasterCandidate & c) -> bool {
            if (!isTransportLoadBundle(c.source.bundle))
                return false;
            const TilePoint trOrig = transportOriginByEngineId(c.targetUnitId);
            return trOrig == INVALID_TILE || c.destination != trOrig;
        };
        const auto isForwardRendezvousTransportAt = [&](const std::vector<int> & team, TilePoint passOrigin,
                                                        const MasterCandidate & loadCand) -> bool {
            if (loadCand.destination == passOrigin)
                return false;
            const int trSlot = findActorSlotByEngineId(loadCand.targetUnitId);
            if (trSlot < 0 || static_cast<std::size_t>(trSlot) >= team.size())
                return false;
            const auto & trAct = problem.actors()[static_cast<std::size_t>(trSlot)];
            const int trCh = team[static_cast<std::size_t>(trSlot)];
            if (trCh < 0 || trCh >= static_cast<int>(trAct.candidates.size()))
                return false;
            const auto & trCand = trAct.candidates[static_cast<std::size_t>(trCh)];
            if (!trCand.source.bundle.components.empty() || trCand.destination != loadCand.destination)
                return false;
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
                    continue;
                const auto & c = a.candidates[static_cast<std::size_t>(ch)];
                if (isTransportLoadBundle(c.source.bundle) && c.targetUnitId == loadCand.targetUnitId)
                    ++totalLoadsIntoTr;
            }
            return totalLoadsIntoTr <= trSlots;
        };
        std::vector<int> forwardLoadActors;
        for (const auto & act : problem.actors())
        {
            for (const auto & c : act.candidates)
            {
                if (c.plannable && isForwardRendezvousLoad(c))
                {
                    forwardLoadActors.push_back(act.canonicalSlot);
                    break;
                }
            }
        }
        const auto rawAllowedByPrior = std::move(allowedByPrior);
        allowedByPrior = [&](const std::vector<int> & team) -> bool {
            for (const auto & act : problem.actors())
            {
                const int s = act.canonicalSlot;
                if (s < 0 || static_cast<std::size_t>(s) >= team.size() ||
                    static_cast<std::size_t>(s) >= staticProtectedPartialCapSlots.size() ||
                    staticProtectedPartialCapSlots[static_cast<std::size_t>(s)] == 0)
                    continue;
                const int ch = team[static_cast<std::size_t>(s)];
                if (ch < 0 || ch >= static_cast<int>(act.candidates.size()))
                    continue;
                const auto & chCand = act.candidates[static_cast<std::size_t>(ch)];
                const bool isInPlaceWait = chCand.destination == chCand.origin &&
                    !chCand.capture.has_value() && chCand.targetUnitId == NO_UNIT &&
                    !isMultiOrSingleUnloadBundle(chCand.source.bundle) &&
                    !isRepairOrSupportBundle(chCand.source.bundle) &&
                    !isMissileLaunchBundle(chCand.source.bundle);
                // Never allow reverting to startingTeam's in-place WAIT or re-entering a baseline abandon after stayCapture is held.
                if (!isInPlaceWait && static_cast<std::size_t>(s) < startingTeam.size() &&
                    ch == startingTeam[static_cast<std::size_t>(s)] &&
                    out.bestTeam[static_cast<std::size_t>(s)] == startingTeam[static_cast<std::size_t>(s)])
                    continue;
                if (isStaticPartialCapAbandon(act, chCand))
                    return false;
            }
            for (const int trSlot : conditionalUnloadActors)
            {
                const auto & trAct = problem.actors()[static_cast<std::size_t>(trSlot)];
                const int ch = team[static_cast<std::size_t>(trSlot)];
                if (ch < 0 || ch >= static_cast<int>(trAct.candidates.size())) continue;
                const auto & trCand = trAct.candidates[static_cast<std::size_t>(ch)];
                if (!isMultiOrSingleUnloadBundle(trCand.source.bundle)) continue;
                bool condValid = true;
                forEachConditionalUnloadPassKi(trAct, trCand, [&](int reqPassKi, TilePoint uTile) {
                    if (!condValid)
                        return;
                    if (isNoopSameTurnUnload(trAct.knowledgeUnitIndex, reqPassKi, uTile))
                    {
                        condValid = false;
                        return;
                    }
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
                                if (isTransportLoadBundle(pCand.source.bundle) &&
                                    pCand.targetUnitId == trAct.engineUnitId &&
                                    pCand.destination == trCand.origin)
                                    passLoaded = true;
                            }
                        }
                    }
                    if (!passLoaded)
                        condValid = false;
                });
                if (!condValid)
                    return false;
                if (trCand.source.bundle.components.size() > 1)
                {
                    const auto & comps = trCand.source.bundle.components;
                    for (std::size_t i = 0; i < comps.size(); ++i)
                    {
                        const TilePoint ti = comps[i].service.unloadTile;
                        if (ti == INVALID_TILE || ti == trCand.destination)
                            return false;
                        for (std::size_t j = 0; j < i; ++j)
                        {
                            if (comps[j].service.unloadTile == ti)
                                return false;
                        }
                    }
                }
            }
            for (const int flSlot : forwardLoadActors)
            {
                const auto & flAct = problem.actors()[static_cast<std::size_t>(flSlot)];
                const int flCh = team[static_cast<std::size_t>(flSlot)];
                if (flCh < 0 || flCh >= static_cast<int>(flAct.candidates.size()))
                    continue;
                const auto & flCand = flAct.candidates[static_cast<std::size_t>(flCh)];
                if (isForwardRendezvousLoad(flCand) && !isForwardRendezvousTransportAt(team, flCand.origin, flCand))
                    return false;
            }
            // Reject SupportAll / SupportSingle / Repair whenever the targeted partner moved away or loaded.
            for (const int svcSlot : supportServiceActors)
            {
                if (!isSupportServiceCandidateLegal(team, svcSlot))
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
        // Sanitize baseline if it left a protected partial capper on in-place WAIT or paired a support service with a moving partner.
        {
            bool sanitizedAny = false;
            std::vector<int> sanitizedStart = out.bestTeam;
            for (const auto & act : problem.actors())
            {
                const int s = act.canonicalSlot;
                if (s < 0 || static_cast<std::size_t>(s) >= sanitizedStart.size() ||
                    static_cast<std::size_t>(s) >= staticProtectedPartialCapSlots.size() ||
                    staticProtectedPartialCapSlots[static_cast<std::size_t>(s)] == 0 ||
                    !unifiedCanChangeSlot(problem, act))
                    continue;
                const int ch = sanitizedStart[static_cast<std::size_t>(s)];
                if (ch < 0 || ch >= static_cast<int>(act.candidates.size()))
                    continue;
                const auto & chCand = act.candidates[static_cast<std::size_t>(ch)];
                if (chCand.destination == chCand.origin && isStaticPartialCapAbandon(act, chCand))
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
                    continue;
                const int ch = sanitizedStart[static_cast<std::size_t>(svcSlot)];
                if (ch < 0 || ch >= static_cast<int>(svcAct.candidates.size()))
                    continue;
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
                out.winningSeed = QStringLiteral("STARTING_TEAM_SANITIZED");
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

        std::unordered_set<std::vector<int>, TeamVectorHash> evaluatedLosingTeams;
        bool trackLosingTeams = false;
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
                std::unordered_set<std::vector<int>, TeamVectorHash> batchSeen;
                for (std::size_t i = 0; i < itemCount; ++i)
                {
                    trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                    applyItem(trialBuf, i);
                    if (trackLosingTeams && evaluatedLosingTeams.contains(trialBuf))
                        continue;
                    if (trackLosingTeams && !batchSeen.insert(trialBuf).second)
                        continue;
                    if (allowedByPrior(trialBuf))
                        validIndices.push_back(i);
                }
                if (canParallelBatch(validIndices.size()))
                {
                    // Chunk large parallel batches so improved floors propagate between chunks without changing order.
                    const std::size_t chunkSize = std::max<std::size_t>(
                        UNIFIED_MIN_PARALLEL_BATCH, static_cast<std::size_t>(std::max(1, searchThreads)) * 2U);
                    const std::vector<int> baseSnapshot = out.bestTeam;
                    bool stopEarly = false;
                    for (std::size_t chunkStart = 0; chunkStart < validIndices.size() && !stopEarly; chunkStart += chunkSize)
                    {
                        if (!checkBudget())
                            break;
                        const std::size_t chunkLen = std::min(chunkSize, validIndices.size() - chunkStart);
                        if (canParallelBatch(chunkLen))
                        {
                            const UnifiedTeamScore batchFloor = floorScore;
                            const UnifiedTeamScore * batchFloorPtr = batchFloor.valid ? &batchFloor : nullptr;
                            const std::int64_t batchStartWork = work;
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
                                if (!allowedByPrior(trialBuf))
                                    continue;
                                ReplyPassEvaluation econEval;
                                bool usedWorker = false;
                                const UnifiedTeamScore * curFloor = floorScore.valid ? &floorScore : nullptr;
                                const auto score = resolveBatchItem(
                                    batchResults[ci], trialBuf, curFloor, batchFloorPtr, batchStartWork, econEval, &usedWorker);
                                if (score.strictlyBetterThan(floorScore))
                                {
                                    if (usedWorker)
                                        evaluator.commitWorkerTransportTargets(batchResults[ci]);
                                    else
                                        evaluator.commitLastEvalTransportTargets();
                                    if (!onBetter(origIdx, trialBuf, score, std::move(econEval)))
                                    {
                                        stopEarly = true;
                                        break;
                                    }
                                }
                                else if (trackLosingTeams)
                                {
                                    evaluatedLosingTeams.insert(trialBuf);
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
                                if (!allowedByPrior(trialBuf))
                                    continue;
                                ReplyPassEvaluation econEval;
                                const UnifiedTeamScore * curFloor = floorScore.valid ? &floorScore : nullptr;
                                const auto score = evaluator.evaluate(trialBuf, curFloor, &econEval);
                                if (score.strictlyBetterThan(floorScore))
                                {
                                    evaluator.commitLastEvalTransportTargets();
                                    if (!onBetter(origIdx, trialBuf, score, std::move(econEval)))
                                    {
                                        stopEarly = true;
                                        break;
                                    }
                                }
                                else if (trackLosingTeams)
                                {
                                    evaluatedLosingTeams.insert(trialBuf);
                                }
                            }
                        }
                    }
                    return;
                }
            }
            const std::vector<int> baseSnapshot = out.bestTeam;
            std::unordered_set<std::vector<int>, TeamVectorHash> batchSeen;
            for (std::size_t i = 0; i < itemCount; ++i)
            {
                if (!checkBudget())
                    break;
                trialBuf.assign(baseSnapshot.begin(), baseSnapshot.end());
                applyItem(trialBuf, i);
                if (trackLosingTeams && evaluatedLosingTeams.contains(trialBuf))
                    continue;
                if (trackLosingTeams && !batchSeen.insert(trialBuf).second)
                    continue;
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
                else if (trackLosingTeams)
                {
                    evaluatedLosingTeams.insert(trialBuf);
                }
            }
        };

        struct SeedEntry
        {
            std::vector<int> team;
            const char * label;
        };
        static constexpr std::size_t UNIFIED_INITIAL_SEED_COUNT = 5;
        std::vector<SeedEntry> seedEntries;
        seedEntries.reserve(UNIFIED_INITIAL_SEED_COUNT);
        const auto addSeedEntry = [&](std::vector<int> candidate, const char * label) {
            if (candidate == out.bestTeam || !allowedByPrior(candidate)) return;
            seedEntries.push_back({std::move(candidate), label});
        };
        addSeedEntry(buildSafeStockAndClearFactoriesSeed(problem, knowledge, properties, startingTeam, stockProposed, evaluator),
                     "SAFE_STOCK_AND_CLEAR_FACTORIES");
        addSeedEntry(buildDirectUnifiedSeed(problem, knowledge, properties, startingTeam, evaluator), "DIRECT_UNIFIED_SEED");
        // Non-greedy strategic-priority seed: advance free cappers toward unclaimed unowned production/Com-Tower/HQ/Silo sites before plain cities.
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
                        continue;
                    const auto & curC = member.candidates[static_cast<std::size_t>(facSeed[static_cast<std::size_t>(slot)])];
                    if (curC.capture.has_value())
                    {
                        if (tileInVec(unownedStrategicProps, curC.destination))
                            claimedStrat.push_back(curC.destination);
                        continue;
                    }
                    const int ki = member.knowledgeUnitIndex;
                    // First take any ready completion, missile launch, or unowned strategic/HQ capture.
                    int bestHighCap = NO_CANDIDATE;
                    auto bestHighRank = captureSeedRank(member.candidates.front(), properties, knowledge);
                    for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                    {
                        const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                        const bool isLaunch = isMissileLaunchBundle(c.source.bundle);
                        if (!c.plannable || (!c.capture.has_value() && !isLaunch) ||
                            openRefinementDestinationTaken(problem, facSeed, slot, c.destination))
                            continue;
                        const bool isSafe = !c.source.replyFacts || !c.source.replyFacts->tile ||
                            c.source.replyFacts->tile->shooters.empty();
                        const bool isReady = (c.capture.has_value() && c.capture->turnsUntilOwned <= 0) || isLaunch;
                        const bool isHighSite = tileInVec(unownedStrategicProps, c.destination) || isEnemyHqTile(c.destination);
                        if (!isReady && (!isHighSite || !isSafe))
                            continue;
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
                            claimedStrat.push_back(dTile);
                        continue;
                    }
                    // Otherwise advance strictly closer toward the nearest unclaimed unowned strategic site.
                    TilePoint bestStrat = INVALID_TILE;
                    int bestOrigSt = UNIFIED_UNREACHABLE_COST;
                    for (const TilePoint sp : unownedStrategicProps)
                    {
                        if (tileInVec(claimedStrat, sp))
                            continue;
                        const int st = turnSteppedState(ki, curC.origin, sp, false);
                        if (st < bestOrigSt)
                        {
                            bestOrigSt = st;
                            bestStrat = sp;
                        }
                    }
                    if (bestStrat != INVALID_TILE && bestOrigSt < UNIFIED_UNREACHABLE_COST)
                    {
                        int bestStepOpt = NO_CANDIDATE;
                        int bestStepSt = bestOrigSt;
                        for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                        {
                            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                            if (!c.plannable || c.targetUnitId != NO_UNIT || c.capture.has_value() ||
                                isTransportLoadBundle(c.source.bundle) ||
                                tileInVec(friendlyFactories, c.destination) ||
                                openRefinementDestinationTaken(problem, facSeed, slot, c.destination))
                                continue;
                            const bool isSafe = !c.source.replyFacts || !c.source.replyFacts->tile ||
                                c.source.replyFacts->tile->shooters.empty();
                            if (!isSafe)
                                continue;
                            const int st = turnSteppedState(ki, c.destination, bestStrat, false);
                            if (st < bestStepSt)
                            {
                                bestStepSt = st;
                                bestStepOpt = opt;
                            }
                        }
                        if (bestStepOpt != NO_CANDIDATE)
                        {
                            facSeed[static_cast<std::size_t>(slot)] = bestStepOpt;
                            claimedStrat.push_back(bestStrat);
                            continue;
                        }
                    }
                    // Fallback: safe plain capture or objective clear off a friendly factory pad.
                    int bestPlainCap = NO_CANDIDATE;
                    auto bestPlainRank = captureSeedRank(member.candidates.front(), properties, knowledge);
                    for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                    {
                        const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                        const bool isSafe = !c.source.replyFacts || !c.source.replyFacts->tile ||
                            c.source.replyFacts->tile->shooters.empty();
                        if (!c.plannable || !c.capture.has_value() || !isSafe ||
                            openRefinementDestinationTaken(problem, facSeed, slot, c.destination))
                            continue;
                        const auto rk = captureSeedRank(c, properties, knowledge);
                        if (bestPlainCap == NO_CANDIDATE || rk > bestPlainRank)
                        {
                            bestPlainCap = opt;
                            bestPlainRank = rk;
                        }
                    }
                    if (bestPlainCap != NO_CANDIDATE)
                        facSeed[static_cast<std::size_t>(slot)] = bestPlainCap;
                }
                // Clear any remaining actor sitting on a friendly production pad toward the objective.
                for (const auto & member : problem.actors())
                {
                    const int slot = member.canonicalSlot;
                    if (!unifiedCanChangeSlot(problem, member))
                        continue;
                    const TilePoint curDest = member.candidates[static_cast<std::size_t>(facSeed[static_cast<std::size_t>(slot)])].destination;
                    if (!tileInVec(friendlyFactories, curDest))
                        continue;
                    const int ki = member.knowledgeUnitIndex;
                    const bool hasEnemies = !evaluator.enemyPositionsFor(ki).empty();
                    int bestClearOpt = NO_CANDIDATE;
                    int bestClearDist = std::numeric_limits<int>::max();
                    for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                    {
                        const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                        if (!c.plannable || c.targetUnitId != NO_UNIT ||
                            tileInVec(friendlyFactories, c.destination) ||
                            openRefinementDestinationTaken(problem, facSeed, slot, c.destination))
                            continue;
                        const bool isSafe = !c.source.replyFacts || !c.source.replyFacts->tile ||
                            c.source.replyFacts->tile->shooters.empty();
                        if (!isSafe)
                            continue;
                        const int d = (member.stockRow != NO_STOCK_ROW && evaluator.testUnownedPropertyCount() > 0)
                            ? evaluator.unownedPropertyPathDistance(ki, c.destination)
                            : (hasEnemies ? evaluator.enemyPathDistance(ki, c.destination)
                                          : evaluator.combatObjectivePathDistance(ki, c.destination));
                        if (bestClearOpt == NO_CANDIDATE || d < bestClearDist)
                        {
                            bestClearOpt = opt;
                            bestClearDist = d;
                        }
                    }
                    if (bestClearOpt != NO_CANDIDATE)
                        facSeed[static_cast<std::size_t>(slot)] = bestClearOpt;
                }
                addSeedEntry(std::move(facSeed), "FACTORY_PRIORITY_SEED");
            }
        }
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
        trackLosingTeams = true;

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

        // Order slots: factory blockers, positive-value fire killers, exposed combat, safe combat, active cappers, surplus cappers.
        std::vector<int> order;
        order.reserve(problem.actors().size());
        for (const auto & member : problem.actors())
            if (unifiedCanChangeSlot(problem, member)) order.push_back(member.canonicalSlot);
        using SlotPrioKey = std::tuple<int, MilliFunds, int, MilliFunds>;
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
            MilliFunds bestPosFireEcon = 0;
            for (const MasterCandidate & c : member.candidates)
            {
                if (c.plannable && c.targetUnitId != NO_UNIT && c.immediateValue.economicValue > bestPosFireEcon)
                    bestPosFireEcon = c.immediateValue.economicValue;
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

        const int actorCount = static_cast<int>(order.size());
        const int maxEvals = unifiedDynamicEvalBudget(actorCount);
        const int pairEvalReserve = std::max(UNIFIED_PAIR_PASS_EVAL_RESERVE, maxEvals / UNIFIED_PAIR_PASS_RESERVE_DIVISOR);
        const std::int64_t seedEvals = std::max(1, evaluator.evalCount());
        const std::int64_t perEvalWork = std::max<std::int64_t>(replayTariff, (workBeforeSeeds - work) / seedEvals);
        const std::int64_t pairWorkReserve = std::min(work / UNIFIED_WORK_RESERVE_DIVISOR, perEvalWork * pairEvalReserve);
        const int sweepEvalCap = std::max(1, maxEvals - pairEvalReserve);
        const std::int64_t sweepWorkFloor = replayTariff + pairWorkReserve;

        IncrementalTeamIndex teamIndex(problem, knowledge, local, out.bestTeam);
        std::uint64_t bestTeamVersion = 1;
        std::uint64_t lastDescentVersion = 0;
        std::uint64_t lastVacateVersion = 0;
        std::uint64_t lastCoupledVersion = 0;
        const auto setBestTeam = [&](std::span<const int> nextTeam) {
            out.bestTeam.assign(nextTeam.begin(), nextTeam.end());
            teamIndex.syncTeam(out.bestTeam);
            ++bestTeamVersion;
        };
        const auto setBestTeamSlot = [&](int slot, int opt) {
            out.bestTeam[static_cast<std::size_t>(slot)] = opt;
            teamIndex.updateSlot(slot, opt);
            ++bestTeamVersion;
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
        // Precompute per-slot stay-capture option and unowned-property eligibility once (avoids O(C^2) scans).
        std::vector<int> partialCapStayOptBySlot(problem.actors().size(), NO_CANDIDATE);
        std::vector<TilePoint> partialCapOriginBySlot(problem.actors().size(), INVALID_TILE);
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
                continue;
            const TilePoint originTile = member.candidates[static_cast<std::size_t>(stayCapOpt)].origin;
            const bool onUnownedProp = std::ranges::any_of(properties, [&](const PropertyFacts & p) {
                const Relation rel = knowledge.relation(p.ownerId);
                return p.capturable && TilePoint{p.x, p.y} == originTile &&
                    p.ownerId != knowledge.observerId() && rel != Relation::Allied;
            });
            if (!onUnownedProp)
                continue;
            partialCapStayOptBySlot[static_cast<std::size_t>(slot)] = stayCapOpt;
            partialCapOriginBySlot[static_cast<std::size_t>(slot)] = originTile;
        }
        const auto isProtectedPartialCapperAt = [&](const MasterActor & member, TilePoint targetTile) -> bool {
            const int slot = member.canonicalSlot;
            if (slot < 0 || static_cast<std::size_t>(slot) >= partialCapStayOptBySlot.size())
                return false;
            const int stayCapOpt = partialCapStayOptBySlot[static_cast<std::size_t>(slot)];
            if (stayCapOpt == NO_CANDIDATE || partialCapOriginBySlot[static_cast<std::size_t>(slot)] != targetTile)
                return false;
            if (bestEconEval.valued() && slot < static_cast<int>(out.bestTeam.size()) &&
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
        const auto isDisallowedPartialCapAbandonAt = [&](const MasterActor & member, const MasterCandidate & c) -> bool {
            if (!isProtectedPartialCapperAt(member, c.origin))
                return false;
            if (isTransportLoadBundle(c.source.bundle))
                return true;
            if (c.capture.has_value() && c.destination != c.origin && !isEnemyHqTile(c.destination))
                return true;
            const bool isPureWait = !c.capture.has_value() && c.targetUnitId == NO_UNIT &&
                !isMultiOrSingleUnloadBundle(c.source.bundle) &&
                !isRepairOrSupportBundle(c.source.bundle) &&
                !isMissileLaunchBundle(c.source.bundle);
            if (!isPureWait)
                return false;
            if (c.destination == c.origin)
                return true;
            return !isThreatenedOwnHqTile(c.destination) && !isEnemyHqTile(c.destination);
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

        const auto shortlistForActor = [&](const MasterActor & member, int slot, int currentOpt) {
            std::vector<int> picked;
            slSeen.assign(member.candidates.size(), 0);
            const auto addOpt = [&](int opt) {
                if (opt < 0 || opt >= static_cast<int>(member.candidates.size()) || opt == currentOpt ||
                    slSeen[static_cast<std::size_t>(opt)] != 0)
                    return;
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (!c.plannable || !breakthroughDepsMetBest(slot, c) ||
                    isDisallowedPartialCapAbandonAt(member, c) ||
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
            // Always test legal ACTION_FIRE from the actor's currently selected ACTION_WAIT destination (bypassing maxFires cap).
            if (currentOpt >= 0 && currentOpt < static_cast<int>(member.candidates.size()))
            {
                const auto & curCand = member.candidates[static_cast<std::size_t>(currentOpt)];
                if (curCand.targetUnitId == NO_UNIT && !curCand.capture.has_value())
                {
                    for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                    {
                        const auto & fc = member.candidates[static_cast<std::size_t>(opt)];
                        if (fc.plannable && fc.destination == curCand.destination && fc.targetUnitId != NO_UNIT)
                            addOpt(opt);
                    }
                }
            }
            slFires.clear();
            slPositionals.clear();
            slOffGridCapturableDests.clear();
            auto & fires = slFires;
            auto & positionals = slPositionals;
            auto & offGridCapturableDests = slOffGridCapturableDests;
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
            std::vector<int> capAndFacOpts;
            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
            {
                if (opt == currentOpt || slSeen[static_cast<std::size_t>(opt)] != 0) continue;
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (!c.plannable || !breakthroughDepsMetBest(slot, c))
                    continue;
                if (isTransportLoadBundle(c.source.bundle))
                {
                    if (!isForwardRendezvousLoad(c) || isForwardRendezvousTransportAt(out.bestTeam, c.origin, c))
                        addOpt(opt);
                    continue;
                }
                if (isRepairOrSupportBundle(c.source.bundle) || isMissileLaunchBundle(c.source.bundle))
                {
                    addOpt(opt);
                    continue;
                }
                if (isMultiOrSingleUnloadBundle(c.source.bundle))
                {
                    bool allCondOk = true;
                    forEachConditionalUnloadPassKi(member, c, [&](int reqPassKi, TilePoint uTile) {
                        if (!allCondOk)
                            return;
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
                                    if (isTransportLoadBundle(pCand.source.bundle) &&
                                        pCand.targetUnitId == member.engineUnitId &&
                                        pCand.destination == c.origin)
                                        passLoaded = true;
                                }
                            }
                        }
                        if (!passLoaded || isNoopSameTurnUnload(member.knowledgeUnitIndex, reqPassKi, uTile))
                            allCondOk = false;
                    });
                    if (!allCondOk)
                        continue;
                    bool allTilesFree = !teamIndex.destinationTaken(out.bestTeam, slot, c.destination);
                    if (allTilesFree)
                    {
                        forEachUnloadTile(c, [&](TilePoint uTile) {
                            if (uTile != c.destination && teamIndex.destinationTaken(out.bestTeam, slot, uTile))
                                allTilesFree = false;
                        });
                    }
                    if (allTilesFree)
                    {
                        addOpt(opt);
                    }
                    continue;
                }
                if (teamIndex.destinationTaken(out.bestTeam, slot, c.destination))
                    continue;
                if (c.capture.has_value() || isEnemyFactoryTile(c.destination))
                    capAndFacOpts.push_back(opt);
                else if (c.targetUnitId != NO_UNIT)
                    fires.push_back(opt);
                else if (!isCapturableDest(c.destination))
                    positionals.push_back(opt);
            }
            if (capAndFacOpts.size() > 1)
            {
                std::stable_sort(capAndFacOpts.begin(), capAndFacOpts.end(), [&](int a, int b) {
                    return captureSeedRank(member.candidates[static_cast<std::size_t>(a)], properties, knowledge) >
                           captureSeedRank(member.candidates[static_cast<std::size_t>(b)], properties, knowledge);
                });
            }
            for (const int opt : capAndFacOpts)
                addOpt(opt);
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
            for (const int opt : fires)
            {
                const int tid = member.candidates[static_cast<std::size_t>(opt)].targetUnitId;
                if (std::ranges::find(slSeenFireTargets, tid) != slSeenFireTargets.end()) continue;
                slSeenFireTargets.push_back(tid);
                addOpt(opt);
            }
            for (const int opt : fires)
                addOpt(opt);

            const int ki = member.knowledgeUnitIndex;
            const auto [uMinR, uMaxR] = evaluator.unitRangePublic(ki);
            const bool indirectActor = member.stockRow == NO_STOCK_ROW && uMinR > 1;
            const auto & actorEnemies = evaluator.enemyPositionsFor(ki);
            const std::vector<TilePoint> liveActorEnemies = indirectActor
                ? evaluator.liveEnemyPositionsFor(ki, out.bestTeam)
                : std::vector<TilePoint>{};
            const bool hasDeadF0Enemies = indirectActor && !liveActorEnemies.empty() && liveActorEnemies.size() < actorEnemies.size();
            bool isTransportActor = false;
            TilePoint trWinningTarget = INVALID_TILE;
            if (ki >= 0 && ki < static_cast<int>(local.units.size()) &&
                local.units[static_cast<std::size_t>(ki)].transportCapacity &&
                local.units[static_cast<std::size_t>(ki)].loadingPlace > 0 &&
                evaluator.hasFriendlyTransports())
            {
                const auto & trP = local.units[static_cast<std::size_t>(ki)];
                bool hasLiveCompatibleCargo = false;
                for (const std::int32_t cKi : trP.compatiblePassengerKis)
                {
                    if (cKi >= 0 && static_cast<std::size_t>(cKi) < local.units.size() &&
                        local.units[static_cast<std::size_t>(cKi)].present &&
                        !local.units[static_cast<std::size_t>(cKi)].enemy)
                    {
                        hasLiveCompatibleCargo = true;
                        break;
                    }
                }
                const TilePoint candTrTarget = evaluator.transportWinningTarget(ki);
                // Hybrid combat carriers stay combat-ranked unless loaded or actively tasked with live compatible cargo.
                isTransportActor = !trP.hasNativeWeapon || trP.loadedUnitCount > 0 ||
                    (hasLiveCompatibleCargo && candTrTarget != INVALID_TILE);
                if (isTransportActor)
                    trWinningTarget = candTrTarget;
            }
            std::vector<TilePoint> stealthHunterBeliefTiles;
            if (!local.rememberedStealthEnemies.empty() && !indirectActor &&
                member.stockRow == NO_STOCK_ROW && !isTransportActor && ki >= 0)
            {
                for (const auto & re : local.rememberedStealthEnemies)
                {
                    if (re.beliefTiles.empty() ||
                        static_cast<std::size_t>(ki) >= re.friendlyBaseDamage.size() ||
                        re.friendlyBaseDamage[static_cast<std::size_t>(ki)] <= 0.0)
                        continue;
                    for (const TilePoint bt : re.beliefTiles)
                    {
                        if (std::ranges::find(stealthHunterBeliefTiles, bt) == stealthHunterBeliefTiles.end())
                            stealthHunterBeliefTiles.push_back(bt);
                    }
                }
            }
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
                                liveMin = std::min(liveMin, turnSteppedRingState(ki, c.destination, e, uMinR, uMaxR));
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
                if (!stealthHunterBeliefTiles.empty())
                {
                    int stealthMin = UNIFIED_UNREACHABLE_COST;
                    for (const TilePoint bt : stealthHunterBeliefTiles)
                        stealthMin = std::min(stealthMin, turnSteppedState(ki, c.destination, bt, true));
                    if (stealthMin < UNIFIED_UNREACHABLE_COST &&
                        (actorEnemies.empty() || minDist >= UNIFIED_UNREACHABLE_COST || stealthMin < minDist))
                    {
                        minDist = stealthMin;
                    }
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
                    int bestRepState = UNIFIED_UNREACHABLE_COST;
                    for (const TilePoint site : friendlyRepairSites)
                    {
                        const int st = turnSteppedState(ki, up.tile, site, false);
                        if (st < bestRepState)
                            bestRepState = st;
                    }
                    const int moveStep = std::max(1, up.movement);
                    const int fuelMargin = (moveStep + up.dailyFuelCost) * 2;
                    const int returnNeed = bestRepState < UNIFIED_UNREACHABLE_COST
                        ? (bestRepState + stateToTurns(bestRepState, moveStep) * up.dailyFuelCost)
                        : up.maxFuel;
                    needsFuelReturn = up.fuel <= returnNeed + fuelMargin;
                }
            }
            if (!friendlyRepairSites.empty() && (isDamaged || needsFuelReturn))
            {
                const auto pickBestRepairFrom = [&](const std::vector<int> & pool) {
                    // Retain the best reachable candidate per distinct friendly repair site so an occupied pad never hides an alternate pad.
                    for (const TilePoint site : friendlyRepairSites)
                    {
                        if (local.canRepairOnTerrain && !local.canRepairOnTerrain(ki, site))
                            continue;
                        int bestSiteOpt = NO_CANDIDATE;
                        auto bestSiteKey = std::tuple{std::numeric_limits<int>::max(), std::numeric_limits<int>::min(),
                                                      std::numeric_limits<int>::max()};
                        for (const int opt : pool)
                        {
                            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                            const int d = turnSteppedState(ki, c.destination, site, false);
                            if (d >= UNIFIED_UNREACHABLE_COST)
                                continue;
                            const int stars = (local.defense && ki >= 0 && ki < static_cast<int>(local.units.size()))
                                ? local.defense(ki, c.destination).stars : 0;
                            const int eDist = !actorEnemies.empty() ? evaluator.enemyPathDistance(ki, c.destination) : 0;
                            const auto key = std::tuple{d, -stars, eDist};
                            if (key < bestSiteKey)
                            {
                                bestSiteKey = key;
                                bestSiteOpt = opt;
                            }
                        }
                        if (bestSiteOpt != NO_CANDIDATE)
                            addOpt(bestSiteOpt);
                    }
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
                        const int d = turnSteppedState(ki, c.destination, sp.tile, true);
                        if (d < UNIFIED_UNREACHABLE_COST && d < bestSupDist)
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
                            const int d = turnSteppedState(ki, c.destination, aPos, true);
                            if (d >= UNIFIED_UNREACHABLE_COST)
                                continue;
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
                            const int d = turnSteppedState(ki, c.destination, aPos, true);
                            if (d >= UNIFIED_UNREACHABLE_COST)
                                continue;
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
                        std::vector<TilePoint> uniqueThreats;
                        uniqueThreats.reserve(cachedThreatEntries.size());
                        for (const auto & entry : cachedThreatEntries)
                        {
                            if (entry.ownerSlot == slot)
                                continue;
                            if (std::ranges::find(uniqueThreats, entry.tile) == uniqueThreats.end())
                                uniqueThreats.push_back(entry.tile);
                        }
                        for (const TilePoint t : uniqueThreats)
                        {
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
                                const int tDist = turnSteppedRingState(ki, c.destination, t, uMinR, uMaxR);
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
            // Retain every reachable F1 stationary firing-band tile for move-or-fire indirects covering live enemies or unowned/enemy factories.
            const bool isMoveOrFireIndirect = (uMaxR > 1) &&
                (uMinR > 1 || (ki >= 0 && static_cast<std::size_t>(ki) < knowledge.units().size() &&
                               !knowledge.units()[static_cast<std::size_t>(ki)].canMoveAndFire));
            if (isMoveOrFireIndirect && !positionals.empty())
            {
                const std::vector<TilePoint> f1Enemies = indirectActor
                    ? liveActorEnemies
                    : evaluator.liveEnemyPositionsFor(ki, out.bestTeam);
                const auto inF1FiringBand = [&](TilePoint dest) -> bool {
                    for (const TilePoint e : f1Enemies)
                    {
                        const int d = manhattanDistance(dest, e);
                        if (d >= uMinR && d <= uMaxR)
                            return true;
                    }
                    for (const TilePoint uf : unownedFactories)
                    {
                        const int d = manhattanDistance(dest, uf);
                        if (d >= uMinR && d <= uMaxR)
                            return true;
                    }
                    for (const TilePoint ef : enemyFactories)
                    {
                        const int d = manhattanDistance(dest, ef);
                        if (d >= uMinR && d <= uMaxR)
                            return true;
                    }
                    return false;
                };
                for (const int opt : safePositionals)
                {
                    if (inF1FiringBand(member.candidates[static_cast<std::size_t>(opt)].destination))
                        addOpt(opt);
                }
                for (const int opt : exposedPositionals)
                {
                    if (inF1FiringBand(member.candidates[static_cast<std::size_t>(opt)].destination))
                        addOpt(opt);
                }
            }
            // Keep top approach tiles toward distinct secondary enemy fronts so multi-front units are never truncated to one front.
            if (member.stockRow == NO_STOCK_ROW || evaluator.isUnitConceded(ki))
            {
                for (const TilePoint anchor : evaluator.alternateFrontAnchorsFor(ki))
                {
                    using FrontKey = std::tuple<int, int, int>;
                    const auto addTopForAnchor = [&](const std::vector<int> & pool) {
                        struct FrontRec { FrontKey key; int opt; int off; int negD; int stars; };
                        std::vector<FrontRec> recs;
                        recs.reserve(pool.size());
                        for (const int opt : pool)
                        {
                            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                            const int d = turnSteppedRingState(ki, c.destination, anchor, uMinR, uMaxR);
                            if (d >= UNIFIED_UNREACHABLE_COST)
                                continue;
                            const int offFactory = isFriendlyFactoryTile(c.destination) ? 0 : 1;
                            const int stars = (local.defense && ki >= 0 && ki < static_cast<int>(local.units.size()))
                                ? local.defense(ki, c.destination).stars : 0;
                            recs.push_back({FrontKey{offFactory, -d, stars}, opt, offFactory, -d, stars});
                        }
                        std::stable_sort(recs.begin(), recs.end(), [](const FrontRec & a, const FrontRec & b) {
                            return a.key > b.key;
                        });
                        for (const auto & rec : recs)
                        {
                            bool dominated = false;
                            for (const auto & other : recs)
                            {
                                if (other.opt == rec.opt)
                                    continue;
                                if (other.off >= rec.off && other.negD >= rec.negD && other.stars >= rec.stars &&
                                    (other.off > rec.off || other.negD > rec.negD || other.stars > rec.stars))
                                {
                                    dominated = true;
                                    break;
                                }
                            }
                            if (!dominated)
                                addOpt(rec.opt);
                        }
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
                // Keep forward-staging tiles within 1-turn compatible-capper load reach of friendly factories and live cappers.
                if (ki >= 0 && ki < static_cast<int>(local.units.size()) &&
                    local.units[static_cast<std::size_t>(ki)].loadedUnitCount == 0 &&
                    !unownedProps.empty() && !safePositionals.empty())
                {
                    const auto & trPawn = local.units[static_cast<std::size_t>(ki)];
                    int sampleCapKi = NO_UNIT;
                    int sampleCapMove = 0;
                    for (const int pKi : trPawn.compatiblePassengerKis)
                    {
                        if (pKi >= 0 && pKi < static_cast<int>(local.units.size()) &&
                            local.units[static_cast<std::size_t>(pKi)].capper &&
                            local.units[static_cast<std::size_t>(pKi)].movement > sampleCapMove)
                        {
                            sampleCapKi = pKi;
                            sampleCapMove = local.units[static_cast<std::size_t>(pKi)].movement;
                        }
                    }
                    if (sampleCapKi == NO_UNIT)
                    {
                        for (int uKi = 0; uKi < static_cast<int>(local.units.size()); ++uKi)
                        {
                            if (local.units[static_cast<std::size_t>(uKi)].capper &&
                                local.units[static_cast<std::size_t>(uKi)].movement > sampleCapMove)
                            {
                                sampleCapKi = uKi;
                                sampleCapMove = local.units[static_cast<std::size_t>(uKi)].movement;
                            }
                        }
                    }
                    std::vector<std::tuple<TilePoint, int, int>> stageAnchors;
                    for (const TilePoint ff : friendlyFactories)
                    {
                        if (sampleCapKi != NO_UNIT && sampleCapMove > 0)
                            stageAnchors.emplace_back(ff, sampleCapKi, sampleCapMove);
                    }
                    for (const int pKi : trPawn.compatiblePassengerKis)
                    {
                        if (pKi < 0 || pKi >= static_cast<int>(local.units.size()))
                            continue;
                        const auto & pp = local.units[static_cast<std::size_t>(pKi)];
                        if (!pp.present || pp.enemy || !pp.capper || pp.carrying || pp.movement <= 0)
                            continue;
                        TilePoint pPos = pp.tile;
                        if (static_cast<std::size_t>(pKi) < slotByKi.size() && slotByKi[static_cast<std::size_t>(pKi)] >= 0)
                        {
                            const int pSlot = slotByKi[static_cast<std::size_t>(pKi)];
                            const auto & pAct = problem.actors()[static_cast<std::size_t>(pSlot)];
                            const int pCh = out.bestTeam[static_cast<std::size_t>(pSlot)];
                            if (pCh >= 0 && pCh < static_cast<int>(pAct.candidates.size()))
                            {
                                const auto & pCand = pAct.candidates[static_cast<std::size_t>(pCh)];
                                if (isTransportLoadBundle(pCand.source.bundle))
                                    continue;
                                pPos = pCand.destination;
                            }
                        }
                        if (pPos != INVALID_TILE)
                            stageAnchors.emplace_back(pPos, pKi, pp.movement);
                    }
                    // Retain Pareto-undominated (pT, sailState) forward-staging tiles across all pT < H where ferry beats walking.
                    const int stageHorizon = field.horizonTurns() > 0
                        ? field.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
                    const int trMove = std::max(1, trPawn.movement);
                    const auto addParetoStagingForGoal = [&](TilePoint anchor, int capKi, int capMove,
                                                             TilePoint goal, bool useGenericObj) {
                        const int walkGoalState = useGenericObj
                            ? UNIFIED_UNREACHABLE_COST
                            : turnSteppedState(capKi, anchor, goal, false);
                        const int walkGoalTurns = walkGoalState < UNIFIED_UNREACHABLE_COST
                            ? stateToTurns(walkGoalState, capMove) : UNIFIED_UNREACHABLE_COST;
                        struct StageRec
                        {
                            int totalTurn{UNIFIED_UNREACHABLE_COST};
                            int pT{UNIFIED_UNREACHABLE_COST};
                            int sailState{UNIFIED_UNREACHABLE_COST};
                            int stars{0};
                            int loadWalk{UNIFIED_UNREACHABLE_COST};
                            int opt{NO_CANDIDATE};
                        };
                        std::vector<StageRec> recs;
                        for (const int opt : safePositionals)
                        {
                            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                            if (c.destination == anchor || isFriendlyFactoryTile(c.destination))
                                continue;
                            const int loadWalk = turnSteppedState(capKi, anchor, c.destination, false);
                            if (loadWalk >= UNIFIED_UNREACHABLE_COST)
                                continue;
                            const int pT = stateToTurns(loadWalk, capMove);
                            if (pT >= stageHorizon)
                                continue;
                            const int sailState = useGenericObj
                                ? evaluator.transportObjectivePathDistance(ki, c.destination, true)
                                : evaluator.transportPathDistanceToTarget(ki, c.destination, goal);
                            if (sailState >= UNIFIED_UNREACHABLE_COST)
                                continue;
                            const int sailStartTurn = std::max(1, pT);
                            const int totalTurn = sailStartTurn + stateToTurns(sailState, trMove);
                            if (totalTurn >= stageHorizon)
                                continue;
                            if (!useGenericObj && walkGoalTurns < UNIFIED_UNREACHABLE_COST && totalTurn >= walkGoalTurns)
                                continue;
                            const int stars = local.defense ? local.defense(ki, c.destination).stars : 0;
                            recs.push_back({totalTurn, pT, sailState, stars, loadWalk, opt});
                        }
                        if (recs.empty())
                            return;
                        std::stable_sort(recs.begin(), recs.end(), [](const StageRec & a, const StageRec & b) {
                            return std::tuple{a.pT, a.sailState, -a.stars, a.loadWalk} <
                                   std::tuple{b.pT, b.sailState, -b.stars, b.loadWalk};
                        });
                        int bestSailSoFar = UNIFIED_UNREACHABLE_COST;
                        for (const auto & r : recs)
                        {
                            if (r.sailState < bestSailSoFar)
                            {
                                bestSailSoFar = r.sailState;
                                addOpt(r.opt);
                            }
                        }
                    };
                    for (const auto & [anchor, capKi, capMove] : stageAnchors)
                    {
                        addParetoStagingForGoal(anchor, capKi, capMove, INVALID_TILE, true);
                        for (const TilePoint sp : unownedStrategicProps)
                            addParetoStagingForGoal(anchor, capKi, capMove, sp, false);
                    }
                }
            }
            if (!local.rememberedStealthEnemies.empty() && !positionals.empty())
            {
                for (const auto & re : local.rememberedStealthEnemies)
                {
                    if (re.beliefTiles.empty())
                        continue;
                    const bool isStealthHunter = !indirectActor && member.stockRow == NO_STOCK_ROW &&
                        !isTransportActor && ki >= 0 &&
                        static_cast<std::size_t>(ki) < re.friendlyBaseDamage.size() &&
                        re.friendlyBaseDamage[static_cast<std::size_t>(ki)] > 0.0;
                    const auto addBestRevealAndApproach = [&](const std::vector<int> & pool) -> std::pair<int, int> {
                        int bestRevealOpt = NO_CANDIDATE;
                        int bestRevealCovered = 0;
                        std::tuple<int, int, int, int> bestRevealKey{
                            std::numeric_limits<int>::min(),
                            std::numeric_limits<int>::min(),
                            std::numeric_limits<int>::min(),
                            std::numeric_limits<int>::min()};
                        int bestApproachOpt = NO_CANDIDATE;
                        int bestApproachPath = UNIFIED_UNREACHABLE_COST;
                        std::tuple<int, int, int, int> bestApproachKey{
                            std::numeric_limits<int>::min(),
                            std::numeric_limits<int>::min(),
                            std::numeric_limits<int>::min(),
                            std::numeric_limits<int>::min()};
                        for (const int opt : pool)
                        {
                            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                            int covered = 0;
                            int minPath = UNIFIED_UNREACHABLE_COST;
                            for (const TilePoint bt : re.beliefTiles)
                            {
                                if (manhattanDistance(c.destination, bt) <= 1)
                                    ++covered;
                                if (ki >= 0)
                                {
                                    const int pd = turnSteppedState(ki, c.destination, bt, true);
                                    if (pd < minPath)
                                        minPath = pd;
                                }
                            }
                            const int offFactory = isFriendlyFactoryTile(c.destination) ? 0 : 1;
                            const int stars = (local.defense && ki >= 0 && ki < static_cast<int>(local.units.size()))
                                ? local.defense(ki, c.destination).stars : 0;
                            const std::tuple<int, int, int, int> revealKey{
                                covered, offFactory, -minPath, stars};
                            if (revealKey > bestRevealKey)
                            {
                                bestRevealKey = revealKey;
                                bestRevealOpt = opt;
                                bestRevealCovered = covered;
                            }
                            if (minPath < UNIFIED_UNREACHABLE_COST)
                            {
                                const std::tuple<int, int, int, int> approachKey{
                                    -minPath, offFactory, covered, stars};
                                if (approachKey > bestApproachKey)
                                {
                                    bestApproachKey = approachKey;
                                    bestApproachOpt = opt;
                                    bestApproachPath = minPath;
                                }
                            }
                        }
                        if (bestRevealOpt != NO_CANDIDATE)
                            addOpt(bestRevealOpt);
                        if (bestApproachOpt != NO_CANDIDATE && bestApproachOpt != bestRevealOpt)
                            addOpt(bestApproachOpt);
                        return {bestRevealCovered, bestApproachPath};
                    };
                    if (!safePositionals.empty())
                    {
                        const auto [safeCovered, safePath] = addBestRevealAndApproach(safePositionals);
                        if (isStealthHunter && !exposedPositionals.empty() &&
                            (safeCovered == 0 || safePath >= UNIFIED_UNREACHABLE_COST))
                        {
                            addBestRevealAndApproach(exposedPositionals);
                        }
                    }
                    else
                    {
                        addBestRevealAndApproach(exposedPositionals);
                    }
                }
            }
            // Keep closest safe advance toward each reachable unowned strategic site (production, Com Tower, HQ, Silo).
            if (member.stockRow != NO_STOCK_ROW && !unownedStrategicProps.empty() && !member.candidates.empty())
            {
                for (const TilePoint sp : unownedStrategicProps)
                {
                    const int originDist = turnSteppedState(ki, member.candidates.front().origin, sp, false);
                    if (originDist >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    int bestStratOpt = NO_CANDIDATE;
                    std::tuple<int, int, int> bestKey{std::numeric_limits<int>::min(),
                                                      std::numeric_limits<int>::min(),
                                                      std::numeric_limits<int>::min()};
                    for (const int opt : safePositionals)
                    {
                        const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                        const int d = turnSteppedState(ki, c.destination, sp, false);
                        if (d >= originDist)
                            continue;
                        const int offFac = isFriendlyFactoryTile(c.destination) ? 0 : 1;
                        const int stars = (local.defense && ki >= 0 && ki < static_cast<int>(local.units.size()))
                            ? local.defense(ki, c.destination).stars : 0;
                        const std::tuple<int, int, int> key{offFac, -d, stars};
                        if (key > bestKey)
                        {
                            bestKey = key;
                            bestStratOpt = opt;
                        }
                    }
                    if (bestStratOpt != NO_CANDIDATE)
                        addOpt(bestStratOpt);
                }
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
            // Keep all safe and exposed positionals in best-first priority order; eval/work budget bounds total search.
            for (const int opt : safePositionals)
                addOpt(opt);
            if (!exposedPositionals.empty())
            {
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
                for (const auto & [sKey, sOpt] : slStagingRanked)
                {
                    (void)sKey;
                    addOpt(sOpt);
                }
            }
            return picked;
        };

        const auto runCoordinateDescent = [&](bool enforceSweepCap) {
            if (!enforceSweepCap && bestTeamVersion == lastDescentVersion)
                return;
            std::size_t consecutiveUnchanged = 0;
            bool stoppedEarly = false;
            const std::size_t parallelChunkSize = std::max<std::size_t>(
                UNIFIED_MIN_PARALLEL_BATCH, static_cast<std::size_t>(std::max(1, searchThreads)) * 2U);
            for (int sweep = 0; ; ++sweep)
            {
                if (work < replayTariff)
                {
                    stoppedEarly = true;
                    break;
                }
                const int evalLimit = enforceSweepCap ? sweepEvalCap : maxEvals;
                if ((enforceSweepCap ? (sweep > 0) : true) &&
                    (evaluator.evalCount() >= evalLimit || (enforceSweepCap && work < sweepWorkFloor)))
                {
                    stoppedEarly = true;
                    break;
                }
                if (sweep > 0 && consecutiveUnchanged >= order.size())
                    break;
                bool sweepChanged = false;
                ++out.sweeps;
                for (std::size_t idx = 0; idx < order.size(); ++idx)
                {
                    if (sweep > 0 && consecutiveUnchanged >= order.size())
                        break;
                    if (work < replayTariff)
                    {
                        stoppedEarly = true;
                        break;
                    }
                    if ((enforceSweepCap ? (sweep > 0) : true) &&
                        (evaluator.evalCount() >= evalLimit || (enforceSweepCap && work < sweepWorkFloor)))
                    {
                        stoppedEarly = true;
                        break;
                    }
                    const int slot = order[idx];
                    const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
                    const int currentOpt = out.bestTeam[static_cast<std::size_t>(slot)];
                    const int remainingEvals = std::max(0, evalLimit - evaluator.evalCount());
                    std::vector<int> candidates = shortlistForActor(member, slot, currentOpt);
                    bool slotTruncated = false;
                    if (enforceSweepCap && sweep == 0 && remainingEvals <= 0 && candidates.size() > 1)
                    {
                        candidates.resize(1);
                        slotTruncated = true;
                    }
                    else if (remainingEvals > 0 && static_cast<int>(candidates.size()) > remainingEvals)
                    {
                        candidates.resize(static_cast<std::size_t>(remainingEvals));
                        slotTruncated = true;
                    }
                    trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                    int chosenOpt = currentOpt;
                    std::vector<int> validOpts;
                    std::vector<int> candBatchIdx;
                    UnifiedTeamScore batchFloor;
                    const UnifiedTeamScore * batchFloorPtr = nullptr;
                    std::int64_t batchStartWork = 0;
                    bool ranParallel = false;
                    std::size_t curChunkStart = 0;
                    std::size_t curChunkEnd = 0;
                    if (canParallelBatch(candidates.size()))
                    {
                        validOpts.reserve(candidates.size());
                        candBatchIdx.assign(candidates.size(), -1);
                        for (std::size_t ci = 0; ci < candidates.size(); ++ci)
                        {
                            trialBuf[static_cast<std::size_t>(slot)] = candidates[ci];
                            if (trackLosingTeams && evaluatedLosingTeams.contains(trialBuf))
                                continue;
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
                            curChunkStart = validOpts.size();
                            curChunkEnd = 0;
                        }
                    }
                    bool baseMutatedByDrop = false;
                    bool brokeCandidateLoop = false;
                    for (std::size_t ci = 0; ci < candidates.size(); ++ci)
                    {
                        if (work < replayTariff)
                        {
                            stoppedEarly = true;
                            brokeCandidateLoop = true;
                            break;
                        }
                        if ((enforceSweepCap ? (sweep > 0) : true) &&
                            (evaluator.evalCount() >= evalLimit || (enforceSweepCap && work < sweepWorkFloor)))
                        {
                            stoppedEarly = true;
                            brokeCandidateLoop = true;
                            break;
                        }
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
                            const std::size_t bIdxSz = static_cast<std::size_t>(bIdx);
                            if (bIdxSz >= curChunkEnd)
                            {
                                const std::size_t remValid = validOpts.size() - bIdxSz;
                                const std::size_t chunkLen = std::min(parallelChunkSize, remValid);
                                if (canParallelBatch(chunkLen))
                                {
                                    curChunkStart = bIdxSz;
                                    curChunkEnd = bIdxSz + chunkLen;
                                    batchFloor = out.bestScore;
                                    batchFloorPtr = batchFloor.valid ? &batchFloor : nullptr;
                                    batchStartWork = work;
                                    evaluateBatchOnPool(chunkLen, batchFloorPtr, batchStartWork,
                                                        [&](std::vector<int> & wTrial, std::size_t chunkOffset) {
                                                            wTrial.assign(out.bestTeam.begin(), out.bestTeam.end());
                                                            wTrial[static_cast<std::size_t>(slot)] =
                                                                validOpts[curChunkStart + chunkOffset];
                                                        });
                                }
                                else
                                {
                                    ranParallel = false;
                                }
                            }
                            if (ranParallel)
                            {
                                winnerBatchIdx = static_cast<int>(bIdxSz - curChunkStart);
                                score = resolveBatchItem(
                                    batchResults[static_cast<std::size_t>(winnerBatchIdx)], trialBuf,
                                    &out.bestScore, batchFloorPtr, batchStartWork, econEval, &usedWorker);
                            }
                            else
                            {
                                score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval);
                            }
                        }
                        else
                        {
                            if (trackLosingTeams && evaluatedLosingTeams.contains(trialBuf))
                                continue;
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
                        else if (trackLosingTeams)
                        {
                            evaluatedLosingTeams.insert(trialBuf);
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
                    if (slotTruncated)
                        stoppedEarly = true;
                    if (chosenOpt != currentOpt)
                    {
                        setBestTeamSlot(slot, chosenOpt);
                        sweepChanged = true;
                        consecutiveUnchanged = 0;
                    }
                    else if (baseMutatedByDrop)
                    {
                        consecutiveUnchanged = 0;
                    }
                    else if (!slotTruncated && !brokeCandidateLoop)
                    {
                        ++consecutiveUnchanged;
                    }
                    else
                    {
                        consecutiveUnchanged = 0;
                    }
                }
                if (!sweepChanged || consecutiveUnchanged >= order.size()) break;
            }
            if (!stoppedEarly)
                lastDescentVersion = bestTeamVersion;
        };
        runCoordinateDescent(true);

        // General K-unit augmenting-path & cycle tile-displacement engine (k = 1..actorCount, zero 2-unit cap).
        const auto occupantSlotAt = [&](TilePoint tile, int skipSlot) -> int {
            return teamIndex.occupantSlotAt(out.bestTeam, tile, skipSlot);
        };
        const auto isUnownedPropTile = [&](TilePoint t) -> bool {
            return std::ranges::find(unownedProps, t) != unownedProps.end();
        };
        const auto rankVacateCandidateWithEnemies = [&](int uSlot, const MasterCandidate & c,
                                                        std::span<const TilePoint> enemiesU) {
            const auto & uActor = problem.actors()[static_cast<std::size_t>(uSlot)];
            const int kiU = uActor.knowledgeUnitIndex;
            const auto [minRU, maxRU] = evaluator.unitRangePublic(kiU);
            const int isCap = c.capture.has_value() ? 1 : 0;
            const int isFire = (c.targetUnitId != NO_UNIT || isMissileLaunchBundle(c.source.bundle)) ? 1 : 0;
            const int safe = isSafeForBestTeam(c, uSlot) ? 1 : 0;
            const int offFac = isFriendlyFactoryTile(c.destination) ? 0 : 1;
            const int offProp = isUnownedPropTile(c.destination) ? 0 : 1;
            int inRing = 0;
            if (minRU > 1 && !enemiesU.empty())
            {
                const bool ring = std::ranges::any_of(enemiesU, [&](TilePoint e) {
                    const int d = manhattanDistance(c.destination, e);
                    return d >= minRU && d <= maxRU;
                });
                const bool jammed = evaluator.isJammedInReachableBlindSpot(kiU, c.destination, minRU, out.bestTeam);
                inRing = (ring && !jammed) ? 1 : 0;
            }
            const int defStars = (local.defense && kiU >= 0 && kiU < static_cast<int>(local.units.size()))
                ? local.defense(kiU, c.destination).stars : 0;
            int objDist = 0;
            if (uActor.stockRow == NO_STOCK_ROW && !enemiesU.empty())
            {
                int bestEnemyState = UNIFIED_UNREACHABLE_COST;
                for (const TilePoint e : enemiesU)
                    bestEnemyState = std::min(bestEnemyState, turnSteppedState(kiU, c.destination, e, false));
                objDist = bestEnemyState < UNIFIED_UNREACHABLE_COST ? bestEnemyState : UNIFIED_UNREACHABLE_COST;
            }
            else if (!unownedStrategicProps.empty() || !unownedProps.empty())
            {
                int bestPropState = UNIFIED_UNREACHABLE_COST;
                for (const TilePoint sp : unownedStrategicProps)
                    bestPropState = std::min(bestPropState, turnSteppedState(kiU, c.destination, sp, false));
                if (bestPropState >= UNIFIED_UNREACHABLE_COST)
                {
                    for (const TilePoint up : unownedProps)
                        bestPropState = std::min(bestPropState, turnSteppedState(kiU, c.destination, up, false));
                }
                objDist = bestPropState < UNIFIED_UNREACHABLE_COST ? bestPropState : 0;
            }
            return std::tuple{isCap, isFire, safe, offProp, offFac, inRing, defStars, -objDist};
        };
        const auto rankVacateCandidate = [&](int uSlot, const MasterCandidate & c) {
            const auto & uActor = problem.actors()[static_cast<std::size_t>(uSlot)];
            const std::vector<TilePoint> enemiesU = evaluator.liveEnemyPositionsFor(uActor.knowledgeUnitIndex, out.bestTeam);
            return rankVacateCandidateWithEnemies(uSlot, c, enemiesU);
        };
        const auto resolveDisplacementsForLockedTeam = [&](const std::vector<int> & baseTeam,
                                                           std::span<const std::pair<int, int>> lockedMoves,
                                                           std::vector<int> & outTeam) -> bool {
            const std::size_t nActors = problem.actors().size();
            outTeam = baseTeam;
            std::vector<std::uint8_t> locked(nActors, 0);
            std::vector<TilePoint> claimedTiles;
            claimedTiles.reserve(lockedMoves.size() * 2);
            bool lockedHasHqCap = false;
            for (const auto & [s, opt] : lockedMoves)
            {
                if (s < 0 || static_cast<std::size_t>(s) >= nActors)
                    return false;
                const auto & act = problem.actors()[static_cast<std::size_t>(s)];
                if (opt < 0 || opt >= static_cast<int>(act.candidates.size()))
                    return false;
                const auto & c = act.candidates[static_cast<std::size_t>(opt)];
                if (!c.plannable || isDisallowedNoopCondUnload(act, c) || isDisallowedPartialCapAbandonAt(act, c))
                    return false;
                if (c.capture.has_value() && isEnemyHqTile(c.destination))
                    lockedHasHqCap = true;
                outTeam[static_cast<std::size_t>(s)] = opt;
                locked[static_cast<std::size_t>(s)] = 1;
                if (!isTransportLoadBundle(c.source.bundle))
                {
                    if (tileInVec(claimedTiles, c.destination))
                        return false;
                    claimedTiles.push_back(c.destination);
                    if (isMultiOrSingleUnloadBundle(c.source.bundle))
                    {
                        bool dropConflict = false;
                        forEachUnloadTile(c, [&](TilePoint uTile) {
                            if (dropConflict || uTile == c.destination)
                                return;
                            if (tileInVec(claimedTiles, uTile))
                            {
                                dropConflict = true;
                                return;
                            }
                            claimedTiles.push_back(uTile);
                        });
                        if (dropConflict)
                            return false;
                    }
                }
            }
            const auto unlockedOccupantOf = [&](TilePoint t, int skipSlot) -> int {
                for (std::size_t s = 0; s < nActors; ++s)
                {
                    if (static_cast<int>(s) == skipSlot || locked[s] != 0)
                        continue;
                    const auto & act = problem.actors()[s];
                    const int ch = outTeam[s];
                    if (ch < 0 || ch >= static_cast<int>(act.candidates.size()))
                        continue;
                    const auto & c = act.candidates[static_cast<std::size_t>(ch)];
                    if (isTransportLoadBundle(c.source.bundle))
                        continue;
                    if (c.destination == t)
                        return static_cast<int>(s);
                    if (isMultiOrSingleUnloadBundle(c.source.bundle))
                    {
                        bool dropHit = false;
                        forEachUnloadTile(c, [&](TilePoint uTile) {
                            if (uTile == t)
                                dropHit = true;
                        });
                        if (dropHit)
                            return static_cast<int>(s);
                    }
                }
                return -1;
            };
            std::vector<int> displacedSlots;
            for (std::size_t s = 0; s < nActors; ++s)
            {
                if (locked[s] != 0)
                    continue;
                const auto & act = problem.actors()[s];
                const int ch = outTeam[s];
                if (ch < 0 || ch >= static_cast<int>(act.candidates.size()))
                    continue;
                const auto & c = act.candidates[static_cast<std::size_t>(ch)];
                if (isTransportLoadBundle(c.source.bundle))
                    continue;
                bool displaced = tileInVec(claimedTiles, c.destination);
                if (!displaced && isMultiOrSingleUnloadBundle(c.source.bundle))
                {
                    forEachUnloadTile(c, [&](TilePoint uTile) {
                        if (tileInVec(claimedTiles, uTile))
                            displaced = true;
                    });
                }
                if (displaced)
                {
                    displacedSlots.push_back(static_cast<int>(s));
                }
            }
            for (const int startSlot : displacedSlots)
            {
                if (locked[static_cast<std::size_t>(startSlot)] != 0)
                    continue;
                const auto & startAct = problem.actors()[static_cast<std::size_t>(startSlot)];
                if (!unifiedCanChangeSlot(problem, startAct))
                    return false;
                const int startCh = outTeam[static_cast<std::size_t>(startSlot)];
                if (!lockedHasHqCap && startCh >= 0 && startCh < static_cast<int>(startAct.candidates.size()) &&
                    isProtectedPartialCapperAt(startAct, startAct.candidates[static_cast<std::size_t>(startCh)].destination))
                    return false;
                std::vector<std::uint8_t> visited(nActors, 0);
                std::vector<int> parentSlot(nActors, -1);
                std::vector<int> parentOpt(nActors, NO_CANDIDATE);
                std::queue<int> bfs;
                visited[static_cast<std::size_t>(startSlot)] = 1;
                bfs.push(startSlot);
                int termSlot = -1;
                int termOpt = NO_CANDIDATE;
                auto bestTermKey = std::tuple{-1, -1, -1, -1, -1, -1, -1, std::numeric_limits<int>::min()};
                while (!bfs.empty() && termSlot < 0)
                {
                    const std::size_t layerSize = bfs.size();
                    for (std::size_t li = 0; li < layerSize; ++li)
                    {
                        const int u = bfs.front();
                        bfs.pop();
                        const auto & uAct = problem.actors()[static_cast<std::size_t>(u)];
                        const int curUOpt = outTeam[static_cast<std::size_t>(u)];
                        std::vector<TilePoint> ancestorVacated;
                        for (int anc = parentSlot[static_cast<std::size_t>(u)]; anc >= 0;
                             anc = parentSlot[static_cast<std::size_t>(anc)])
                        {
                            const auto & ancAct = problem.actors()[static_cast<std::size_t>(anc)];
                            const int ancCh = outTeam[static_cast<std::size_t>(anc)];
                            if (ancCh >= 0 && ancCh < static_cast<int>(ancAct.candidates.size()))
                                ancestorVacated.push_back(ancAct.candidates[static_cast<std::size_t>(ancCh)].destination);
                        }
                        std::unordered_map<int, std::pair<decltype(bestTermKey), int>> bestEdgeToNext;
                        for (int opt = 0; opt < static_cast<int>(uAct.candidates.size()); ++opt)
                        {
                            if (opt == curUOpt) continue;
                            const auto & c = uAct.candidates[static_cast<std::size_t>(opt)];
                            if (!c.plannable || isDisallowedNoopCondUnload(uAct, c) ||
                                isDisallowedPartialCapAbandonAt(uAct, c) ||
                                !breakthroughDepsMetBest(u, c))
                                continue;
                            if (hasAnyConditionalUnload(uAct, c))
                                continue;
                            const bool isLoad = isTransportLoadBundle(c.source.bundle);
                            const bool isUnload = isMultiOrSingleUnloadBundle(c.source.bundle);
                            if (isLoad)
                            {
                                if (isForwardRendezvousLoad(c) && !isForwardRendezvousTransportAt(outTeam, c.origin, c))
                                    continue;
                                const auto key = rankVacateCandidate(u, c);
                                if (termSlot < 0 || key > bestTermKey ||
                                    (key == bestTermKey && (u < termSlot || (u == termSlot && opt < termOpt))))
                                {
                                    termSlot = u;
                                    termOpt = opt;
                                    bestTermKey = key;
                                }
                                continue;
                            }
                            if (tileInVec(claimedTiles, c.destination))
                                continue;
                            bool claimedDropConflict = false;
                            int nextV = -1;
                            TilePoint vTile = INVALID_TILE;
                            bool multiOccConflict = false;
                            const auto checkTileOcc = [&](TilePoint checkT) {
                                const int occ = unlockedOccupantOf(checkT, u);
                                if (occ < 0 || tileInVec(ancestorVacated, checkT))
                                    return;
                                if (nextV < 0)
                                {
                                    nextV = occ;
                                    vTile = checkT;
                                }
                                else if (nextV != occ)
                                {
                                    multiOccConflict = true;
                                }
                            };
                            checkTileOcc(c.destination);
                            if (isUnload)
                            {
                                forEachUnloadTile(c, [&](TilePoint uTile) {
                                    if (uTile == c.destination)
                                        return;
                                    if (tileInVec(claimedTiles, uTile))
                                    {
                                        claimedDropConflict = true;
                                        return;
                                    }
                                    checkTileOcc(uTile);
                                });
                            }
                            if (claimedDropConflict)
                                continue;
                            if (nextV < 0 && !multiOccConflict)
                            {
                                const auto key = rankVacateCandidate(u, c);
                                if (termSlot < 0 || key > bestTermKey ||
                                    (key == bestTermKey && (u < termSlot || (u == termSlot && opt < termOpt))))
                                {
                                    termSlot = u;
                                    termOpt = opt;
                                    bestTermKey = key;
                                }
                                continue;
                            }
                            if (termSlot >= 0 || multiOccConflict)
                                continue;
                            if (nextV < 0 || visited[static_cast<std::size_t>(nextV)] != 0)
                                continue;
                            const auto & vAct = problem.actors()[static_cast<std::size_t>(nextV)];
                            if (!unifiedCanChangeSlot(problem, vAct))
                                continue;
                            if (!lockedHasHqCap && isProtectedPartialCapperAt(vAct, vTile))
                                continue;
                            const auto key = rankVacateCandidate(u, c);
                            auto it = bestEdgeToNext.find(nextV);
                            if (it == bestEdgeToNext.end() || key > it->second.first ||
                                (key == it->second.first && opt < it->second.second))
                                bestEdgeToNext[nextV] = {key, opt};
                        }
                        if (termSlot < 0)
                        {
                            for (const int candV : order)
                            {
                                const auto it = bestEdgeToNext.find(candV);
                                if (it == bestEdgeToNext.end() || visited[static_cast<std::size_t>(candV)] != 0)
                                    continue;
                                visited[static_cast<std::size_t>(candV)] = 1;
                                parentSlot[static_cast<std::size_t>(candV)] = u;
                                parentOpt[static_cast<std::size_t>(candV)] = it->second.second;
                                bfs.push(candV);
                            }
                        }
                    }
                }
                if (termSlot < 0)
                    return false;
                // Apply the entire augmenting path/cycle startSlot -> ... -> termSlot atomically.
                std::vector<std::pair<int, int>> chainMoves;
                chainMoves.emplace_back(termSlot, termOpt);
                for (int cur = termSlot; cur != startSlot; cur = parentSlot[static_cast<std::size_t>(cur)])
                    chainMoves.emplace_back(parentSlot[static_cast<std::size_t>(cur)], parentOpt[static_cast<std::size_t>(cur)]);
                for (const auto & [cSlot, cOpt] : chainMoves)
                {
                    outTeam[static_cast<std::size_t>(cSlot)] = cOpt;
                    locked[static_cast<std::size_t>(cSlot)] = 1;
                    const auto & c = problem.actors()[static_cast<std::size_t>(cSlot)]
                        .candidates[static_cast<std::size_t>(cOpt)];
                    if (!isTransportLoadBundle(c.source.bundle))
                    {
                        if (!tileInVec(claimedTiles, c.destination))
                            claimedTiles.push_back(c.destination);
                        if (isMultiOrSingleUnloadBundle(c.source.bundle))
                        {
                            forEachUnloadTile(c, [&](TilePoint uTile) {
                                if (uTile != c.destination && !tileInVec(claimedTiles, uTile))
                                    claimedTiles.push_back(uTile);
                            });
                        }
                    }
                }
            }
            // Final exact collision verification across all actors.
            std::vector<TilePoint> finalOccupied;
            finalOccupied.reserve(nActors);
            for (std::size_t s = 0; s < nActors; ++s)
            {
                const auto & act = problem.actors()[s];
                const int ch = outTeam[s];
                if (ch < 0 || ch >= static_cast<int>(act.candidates.size()))
                    return false;
                const auto & c = act.candidates[static_cast<std::size_t>(ch)];
                if (isTransportLoadBundle(c.source.bundle))
                    continue;
                if (tileInVec(finalOccupied, c.destination))
                    return false;
                finalOccupied.push_back(c.destination);
                if (isMultiOrSingleUnloadBundle(c.source.bundle))
                {
                    bool dropOverlap = false;
                    forEachUnloadTile(c, [&](TilePoint uTile) {
                        if (dropOverlap || uTile == c.destination)
                            return;
                        if (tileInVec(finalOccupied, uTile))
                        {
                            dropOverlap = true;
                            return;
                        }
                        finalOccupied.push_back(uTile);
                    });
                    if (dropOverlap)
                        return false;
                }
            }
            return allowedByPrior(outTeam);
        };

        const auto collectAugmentingVacateTrials = [&](int slotA, int optA, int slotB,
                                                       std::vector<std::vector<int>> & outTrials) {
            outTrials.clear();
            const auto & actorA = problem.actors()[static_cast<std::size_t>(slotA)];
            const auto & actorB = problem.actors()[static_cast<std::size_t>(slotB)];
            const auto & candA = actorA.candidates[static_cast<std::size_t>(optA)];
            const bool isUnloadA = isMultiOrSingleUnloadBundle(candA.source.bundle);
            std::vector<TilePoint> unloadTilesA;
            if (isUnloadA)
            {
                forEachUnloadTile(candA, [&](TilePoint uTile) {
                    unloadTilesA.push_back(uTile);
                });
            }
            const TilePoint curDestA =
                actorA.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotA)])].destination;
            std::unordered_set<std::vector<int>, TeamVectorHash> seenLocal;
            const auto addTrial = [&](std::vector<int> && trial) {
                if (trackLosingTeams && evaluatedLosingTeams.contains(trial))
                    return;
                if (seenLocal.insert(trial).second)
                    outTrials.push_back(std::move(trial));
            };
            const std::vector<TilePoint> enemiesB =
                evaluator.liveEnemyPositionsFor(actorB.knowledgeUnitIndex, out.bestTeam);
            using KeyT = decltype(rankVacateCandidateWithEnemies(slotB, candA, enemiesB));
            struct DirectRegimeKey
            {
                std::int32_t targetId{NO_UNIT};
                std::uint8_t isCap{0};
                std::uint8_t isLoad{0};
                std::uint8_t isUnload{0};
                std::uint8_t safe{0};
                std::uint8_t offProp{0};
                std::uint8_t offFac{0};
                std::uint8_t inRing{0};
                std::uint8_t isOrigin{0};
                std::int8_t defStars{0};
                bool operator==(const DirectRegimeKey &) const = default;
            };
            struct DirectRegimeKeyHash
            {
                std::size_t operator()(const DirectRegimeKey & k) const noexcept
                {
                    std::size_t h = static_cast<std::size_t>(k.targetId) * REGIME_HASH_TARGET_PRIME;
                    h ^= (static_cast<std::size_t>(k.isCap) << 1) ^
                        (static_cast<std::size_t>(k.isLoad) << 2) ^
                        (static_cast<std::size_t>(k.isUnload) << REGIME_SHIFT_OFF_PROP) ^
                        (static_cast<std::size_t>(k.offProp) << REGIME_SHIFT_OFF_FAC) ^
                        (static_cast<std::size_t>(k.offFac) << REGIME_SHIFT_IN_RING) ^
                        (static_cast<std::size_t>(k.inRing) << REGIME_SHIFT_ORIGIN) ^
                        (static_cast<std::size_t>(k.isOrigin) << REGIME_SHIFT_STARS) ^
                        (static_cast<std::size_t>(static_cast<std::uint8_t>(k.defStars)) << REGIME_SHIFT_DEF_STARS) ^
                        (static_cast<std::size_t>(k.safe) << REGIME_SHIFT_SAFE);
                    return h;
                }
            };
            std::unordered_map<DirectRegimeKey, std::pair<KeyT, int>, DirectRegimeKeyHash> bestDirectByKey;
            std::unordered_map<int, std::pair<KeyT, int>> bestPushPerOcc;
            std::vector<int> directSpecialOpts;
            int bestSwapOpt = NO_CANDIDATE;
            KeyT bestSwapKey{};
            for (int optB = 0; optB < static_cast<int>(actorB.candidates.size()); ++optB)
            {
                if (optB == out.bestTeam[static_cast<std::size_t>(slotB)]) continue;
                const auto & cB = actorB.candidates[static_cast<std::size_t>(optB)];
                if (!cB.plannable || cB.destination == candA.destination ||
                    isDisallowedNoopCondUnload(actorB, cB) ||
                    isDisallowedPartialCapAbandonAt(actorB, cB) ||
                    !breakthroughDepsMetBest(slotB, cB))
                    continue;
                if (hasAnyConditionalUnload(actorB, cB))
                {
                    bool allAlreadyLoaded = true;
                    forEachConditionalUnloadPassKi(actorB, cB, [&](int reqPassKi, TilePoint uTile) {
                        if (!allAlreadyLoaded)
                            return;
                        bool passLoaded = false;
                        if (reqPassKi >= 0 && reqPassKi < static_cast<int>(slotByKi.size()))
                        {
                            const int pSlot = slotByKi[static_cast<std::size_t>(reqPassKi)];
                            if (pSlot >= 0 && pSlot != slotA)
                            {
                                const auto & pAct = problem.actors()[static_cast<std::size_t>(pSlot)];
                                const int pCh = out.bestTeam[static_cast<std::size_t>(pSlot)];
                                if (pCh >= 0 && pCh < static_cast<int>(pAct.candidates.size()))
                                {
                                    const auto & pCand = pAct.candidates[static_cast<std::size_t>(pCh)];
                                    if (isTransportLoadBundle(pCand.source.bundle) &&
                                        pCand.targetUnitId == actorB.engineUnitId &&
                                        pCand.destination == cB.origin)
                                        passLoaded = true;
                                }
                            }
                        }
                        if (!passLoaded || isNoopSameTurnUnload(actorB.knowledgeUnitIndex, reqPassKi, uTile))
                            allAlreadyLoaded = false;
                    });
                    if (!allAlreadyLoaded)
                        continue;
                }
                if (!unloadTilesA.empty() && tileInVec(unloadTilesA, cB.destination))
                    continue;
                const bool isLoadB = isTransportLoadBundle(cB.source.bundle);
                if (isLoadB && isForwardRendezvousLoad(cB) && !isForwardRendezvousTransportAt(out.bestTeam, cB.origin, cB))
                    continue;
                const bool isUnloadB = isMultiOrSingleUnloadBundle(cB.source.bundle);
                bool dropCollidesA = false;
                bool allDropsFreeB = true;
                if (isUnloadB)
                {
                    forEachUnloadTile(cB, [&](TilePoint uTileB) {
                        if (uTileB == cB.destination)
                            return;
                        if (uTileB == candA.destination ||
                            (!unloadTilesA.empty() && tileInVec(unloadTilesA, uTileB)))
                            dropCollidesA = true;
                        if (teamIndex.destinationTaken(out.bestTeam, slotB, uTileB))
                            allDropsFreeB = false;
                    });
                }
                if (dropCollidesA)
                    continue;
                const auto key = rankVacateCandidateWithEnemies(slotB, cB, enemiesB);
                const bool directFree = isLoadB ||
                    (!teamIndex.destinationTaken(out.bestTeam, slotB, cB.destination) && allDropsFreeB);
                const bool swapsWithA = !isLoadB && cB.destination == curDestA && allDropsFreeB;
                if (directFree || swapsWithA)
                {
                    if (cB.capture.has_value() || isEnemyFactoryTile(cB.destination) || isLoadB ||
                        isUnloadB || isRepairOrSupportBundle(cB.source.bundle) ||
                        isMissileLaunchBundle(cB.source.bundle) ||
                        tileInVec(friendlyRepairSites, cB.destination))
                    {
                        directSpecialOpts.push_back(optB);
                    }
                    else if (swapsWithA)
                    {
                        if (bestSwapOpt == NO_CANDIDATE || key > bestSwapKey ||
                            (key == bestSwapKey && optB < bestSwapOpt))
                        {
                            bestSwapOpt = optB;
                            bestSwapKey = key;
                        }
                    }
                    else
                    {
                        const auto [rCap, rFire, rSafe, rOffProp, rOffFac, rInRing, rStars, rNegDist] = key;
                        (void)rCap;
                        (void)rFire;
                        (void)rNegDist;
                        const DirectRegimeKey dk{
                            cB.targetUnitId,
                            static_cast<std::uint8_t>(cB.capture.has_value() ? 1 : 0),
                            static_cast<std::uint8_t>(isLoadB ? 1 : 0),
                            static_cast<std::uint8_t>(isUnloadB ? 1 : 0),
                            static_cast<std::uint8_t>(rSafe),
                            static_cast<std::uint8_t>(rOffProp),
                            static_cast<std::uint8_t>(rOffFac),
                            static_cast<std::uint8_t>(rInRing),
                            static_cast<std::uint8_t>(cB.destination == cB.origin ? 1 : 0),
                            static_cast<std::int8_t>(rStars),
                        };
                        auto it = bestDirectByKey.find(dk);
                        if (it == bestDirectByKey.end() || key > it->second.first ||
                            (key == it->second.first && optB < it->second.second))
                        {
                            bestDirectByKey[dk] = {key, optB};
                        }
                    }
                }
                else if (!isLoadB)
                {
                    const int occC = occupantSlotAt(cB.destination, slotB);
                    if (occC >= 0 && occC != slotA &&
                        unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(occC)]))
                    {
                        if (!cB.capture.has_value() && cB.targetUnitId == NO_UNIT &&
                            isProtectedPartialCapperAt(problem.actors()[static_cast<std::size_t>(occC)], cB.destination))
                            continue;
                        auto it = bestPushPerOcc.find(occC);
                        if (it == bestPushPerOcc.end() || key > it->second.first ||
                            (key == it->second.first && optB < it->second.second))
                            bestPushPerOcc[occC] = {key, optB};
                    }
                }
            }
            struct RankedDirectOpt
            {
                KeyT key{};
                int priorityTier{0};
                int opt{NO_CANDIDATE};
            };
            std::vector<RankedDirectOpt> orderedDirect;
            orderedDirect.reserve(directSpecialOpts.size() + bestDirectByKey.size() + 1);
            for (const int optB : directSpecialOpts)
                orderedDirect.push_back({rankVacateCandidateWithEnemies(slotB, actorB.candidates[static_cast<std::size_t>(optB)], enemiesB), 2, optB});
            if (bestSwapOpt != NO_CANDIDATE)
                orderedDirect.push_back({bestSwapKey, 1, bestSwapOpt});
            for (const auto & [_, entry] : bestDirectByKey)
                orderedDirect.push_back({entry.first, 0, entry.second});
            std::stable_sort(orderedDirect.begin(), orderedDirect.end(), [](const RankedDirectOpt & a, const RankedDirectOpt & b) {
                if (a.priorityTier != b.priorityTier)
                    return a.priorityTier > b.priorityTier;
                if (a.key != b.key)
                    return a.key > b.key;
                return a.opt < b.opt;
            });
            for (const RankedDirectOpt & rd : orderedDirect)
            {
                std::vector<int> trial = out.bestTeam;
                trial[static_cast<std::size_t>(slotA)] = optA;
                trial[static_cast<std::size_t>(slotB)] = rd.opt;
                if (allowedByPrior(trial))
                    addTrial(std::move(trial));
            }
            // Also generate multi-unit augmenting chains/cycles (k = 3..actorCount) with distinct tactical terminal regimes.
            const std::size_t mapCells = (local.width > 0 && local.height > 0)
                ? static_cast<std::size_t>(local.width) * static_cast<std::size_t>(local.height) : 0;
            std::vector<std::uint8_t> chainOccupied;
            for (const int occC : order)
            {
                const auto it = bestPushPerOcc.find(occC);
                if (it == bestPushPerOcc.end())
                    continue;
                const std::array<std::pair<int, int>, 2> lockedPair{{{slotA, optA}, {slotB, it->second.second}}};
                std::vector<int> chainTeam;
                if (!resolveDisplacementsForLockedTeam(out.bestTeam, lockedPair, chainTeam))
                    continue;
                addTrial(std::vector<int>(chainTeam));
                int termSlot = -1;
                for (const int s : order)
                {
                    if (s == slotA || s == slotB)
                        continue;
                    if (chainTeam[static_cast<std::size_t>(s)] != out.bestTeam[static_cast<std::size_t>(s)])
                        termSlot = s;
                }
                if (termSlot >= 0)
                {
                    const auto & tAct = problem.actors()[static_cast<std::size_t>(termSlot)];
                    const int baseTermOpt = chainTeam[static_cast<std::size_t>(termSlot)];
                    const int origTermOpt = out.bestTeam[static_cast<std::size_t>(termSlot)];
                    const std::vector<TilePoint> enemiesT =
                        evaluator.liveEnemyPositionsFor(tAct.knowledgeUnitIndex, out.bestTeam);
                    chainOccupied.assign(mapCells, 0);
                    for (std::size_t s = 0; s < problem.actors().size(); ++s)
                    {
                        if (static_cast<int>(s) == termSlot)
                            continue;
                        const auto & sCand = problem.actors()[s].candidates[static_cast<std::size_t>(chainTeam[s])];
                        if (!isTransportLoadBundle(sCand.source.bundle) &&
                            sCand.destination.x >= 0 && sCand.destination.x < local.width &&
                            sCand.destination.y >= 0 && sCand.destination.y < local.height)
                        {
                            chainOccupied[static_cast<std::size_t>(sCand.destination.y) * static_cast<std::size_t>(local.width) +
                                          static_cast<std::size_t>(sCand.destination.x)] = 1;
                        }
                    }
                    std::unordered_map<DirectRegimeKey, std::pair<KeyT, int>, DirectRegimeKeyHash> bestTermByKey;
                    for (int tOpt = 0; tOpt < static_cast<int>(tAct.candidates.size()); ++tOpt)
                    {
                        if (tOpt == baseTermOpt || tOpt == origTermOpt)
                            continue;
                        const auto & cT = tAct.candidates[static_cast<std::size_t>(tOpt)];
                        if (!cT.plannable || isTransportLoadBundle(cT.source.bundle) ||
                            isMultiOrSingleUnloadBundle(cT.source.bundle) ||
                            isDisallowedNoopCondUnload(tAct, cT) ||
                            isDisallowedPartialCapAbandonAt(tAct, cT) ||
                            !breakthroughDepsMetBest(termSlot, cT))
                            continue;
                        if (cT.destination.x >= 0 && cT.destination.x < local.width &&
                            cT.destination.y >= 0 && cT.destination.y < local.height &&
                            chainOccupied[static_cast<std::size_t>(cT.destination.y) * static_cast<std::size_t>(local.width) +
                                          static_cast<std::size_t>(cT.destination.x)] != 0)
                            continue;
                        const auto tKey = rankVacateCandidateWithEnemies(termSlot, cT, enemiesT);
                        const auto [rCap, rFire, rSafe, rOffProp, rOffFac, rInRing, rStars, rNegDist] = tKey;
                        (void)rCap;
                        (void)rFire;
                        (void)rNegDist;
                        const DirectRegimeKey dk{
                            cT.targetUnitId,
                            static_cast<std::uint8_t>(cT.capture.has_value() ? 1 : 0),
                            0, 0,
                            static_cast<std::uint8_t>(rSafe),
                            static_cast<std::uint8_t>(rOffProp),
                            static_cast<std::uint8_t>(rOffFac),
                            static_cast<std::uint8_t>(rInRing),
                            static_cast<std::uint8_t>(cT.destination == cT.origin ? 1 : 0),
                            static_cast<std::int8_t>(rStars),
                        };
                        auto dIt = bestTermByKey.find(dk);
                        if (dIt == bestTermByKey.end() || tKey > dIt->second.first ||
                            (tKey == dIt->second.first && tOpt < dIt->second.second))
                        {
                            bestTermByKey[dk] = {tKey, tOpt};
                        }
                    }
                    std::vector<std::pair<KeyT, int>> sortedTerms;
                    sortedTerms.reserve(bestTermByKey.size());
                    for (const auto & [_, entry] : bestTermByKey)
                        sortedTerms.push_back(entry);
                    std::stable_sort(sortedTerms.begin(), sortedTerms.end(), [](const auto & a, const auto & b) {
                        if (a.first != b.first)
                            return a.first > b.first;
                        return a.second < b.second;
                    });
                    for (const auto & [_, tOpt] : sortedTerms)
                    {
                        std::vector<int> altChain = chainTeam;
                        altChain[static_cast<std::size_t>(termSlot)] = tOpt;
                        if (allowedByPrior(altChain))
                            addTrial(std::move(altChain));
                    }
                }
            }
        };

        // Priority unowned-property blocker-vacate pass: free capturable properties via arbitrary K-unit augmenting chains.
        if (work >= replayTariff)
        {
            std::vector<std::vector<int>> vacateTrials;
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
                    if (!candCap.plannable || !candCap.capture.has_value() ||
                        isDisallowedPartialCapAbandonAt(capActor, candCap))
                        continue;
                    const int bSlot = occupantSlotAt(candCap.destination, capSlot);
                    if (bSlot < 0) continue;
                    const auto & blocker = problem.actors()[static_cast<std::size_t>(bSlot)];
                    if (!unifiedCanChangeSlot(problem, blocker)) continue;
                    const auto & curBlockerCand =
                        blocker.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(bSlot)])];
                    if (curBlockerCand.capture.has_value() ||
                        isProtectedPartialCapperAt(blocker, candCap.destination))
                        continue;
                    collectAugmentingVacateTrials(capSlot, optCap, bSlot, vacateTrials);
                    bool freedCap = false;
                    runParallelCandidates(
                        vacateTrials.size(), out.bestScore,
                        [&]() { return work >= replayTariff; },
                        [&](std::vector<int> & buf, std::size_t vi) {
                            buf = vacateTrials[vi];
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

        // General K-unit augmenting-path vacate & cycle pass (k = 2..actorCount, zero 2-unit cap).
        const auto runGeneralVacateAndCyclePass = [&]() -> int {
            if (bestTeamVersion == lastVacateVersion)
                return 0;
            const int beforeImp = out.pairImprovements;
            bool hitBudgetStop = false;
            std::vector<std::vector<int>> vacateTrials;
            for (const int slotA : order)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                {
                    hitBudgetStop = true;
                    break;
                }
                const auto & actorA = problem.actors()[static_cast<std::size_t>(slotA)];
                const int curOptA = out.bestTeam[static_cast<std::size_t>(slotA)];
                const auto & curCandA = actorA.candidates[static_cast<std::size_t>(curOptA)];
                const std::vector<TilePoint> enemiesA =
                    evaluator.liveEnemyPositionsFor(actorA.knowledgeUnitIndex, out.bestTeam);
                const auto curRankA = rankVacateCandidateWithEnemies(slotA, curCandA, enemiesA);
                const auto [cCapA, cFireA, cSafeA, cOffPropA, cOffFacA, cInRingA, cStarsA, cNegDistA] = curRankA;
                (void)cCapA;
                (void)cFireA;
                const bool curOnOwnFac = isFriendlyFactoryTile(curCandA.destination);
                using KeyA = std::remove_cv_t<decltype(curRankA)>;
                std::vector<int> pairOptsA;
                pairOptsA.reserve(actorA.candidates.size());
                struct BlockedTileEntry
                {
                    TilePoint tile{INVALID_TILE};
                    KeyA key{};
                    int opt{NO_CANDIDATE};
                };
                std::vector<BlockedTileEntry> bestBlockedByTile;
                for (int optA = 0; optA < static_cast<int>(actorA.candidates.size()); ++optA)
                {
                    if (optA == curOptA) continue;
                    const auto & c = actorA.candidates[static_cast<std::size_t>(optA)];
                    if (!c.plannable || isDisallowedPartialCapAbandonAt(actorA, c) ||
                        isDisallowedNoopCondUnload(actorA, c) || !breakthroughDepsMetBest(slotA, c))
                        continue;
                    const bool isLoadedUnload = isMultiOrSingleUnloadBundle(c.source.bundle) &&
                        !hasAnyConditionalUnload(actorA, c);
                    const bool isEnemyFacTakeover = !isTransportLoadBundle(c.source.bundle) &&
                        isEnemyFactoryTile(c.destination) && occupantSlotAt(c.destination, slotA) >= 0;
                    if (c.capture.has_value() || c.targetUnitId != NO_UNIT || isLoadedUnload ||
                        isEnemyFacTakeover || isMissileLaunchBundle(c.source.bundle))
                    {
                        pairOptsA.push_back(optA);
                        continue;
                    }
                    if (isTransportLoadBundle(c.source.bundle)) continue;
                    if (isFriendlyFactoryTile(c.destination) && !curOnOwnFac)
                        continue;
                    const int occ = occupantSlotAt(c.destination, slotA);
                    if (occ < 0) continue;
                    const auto & occActor = problem.actors()[static_cast<std::size_t>(occ)];
                    if (!unifiedCanChangeSlot(problem, occActor)) continue;
                    const auto & occCand = occActor.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(occ)])];
                    if (occCand.capture.has_value() || isProtectedPartialCapperAt(occActor, c.destination))
                        continue;
                    const auto rk = rankVacateCandidateWithEnemies(slotA, c, enemiesA);
                    const auto [rCap, rFire, rSafe, rOffProp, rOffFac, rInRing, rStars, rNegDist] = rk;
                    (void)rCap;
                    (void)rFire;
                    // Prune pure positional WAIT displacements strictly dominated by actorA's current tile.
                    if (!curOnOwnFac &&
                        rSafe <= cSafeA && rOffProp <= cOffPropA && rOffFac <= cOffFacA &&
                        rInRing <= cInRingA && rStars <= cStarsA && rNegDist <= cNegDistA)
                        continue;
                    if (occCand.targetUnitId != NO_UNIT &&
                        rSafe <= cSafeA && rInRing <= cInRingA && rStars <= cStarsA)
                        continue;
                    auto bIt = std::ranges::find_if(bestBlockedByTile, [&](const BlockedTileEntry & e) {
                        return e.tile == c.destination;
                    });
                    if (bIt == bestBlockedByTile.end())
                        bestBlockedByTile.push_back({c.destination, rk, optA});
                    else if (rk > bIt->key || (rk == bIt->key && optA < bIt->opt))
                    {
                        bIt->key = rk;
                        bIt->opt = optA;
                    }
                }
                std::stable_sort(bestBlockedByTile.begin(), bestBlockedByTile.end(),
                                 [](const BlockedTileEntry & a, const BlockedTileEntry & b) {
                                     if (a.key != b.key)
                                         return a.key > b.key;
                                     return a.opt < b.opt;
                                 });
                for (const BlockedTileEntry & be : bestBlockedByTile)
                {
                    if (std::ranges::find(pairOptsA, be.opt) == pairOptsA.end())
                        pairOptsA.push_back(be.opt);
                }
                for (const int optA : pairOptsA)
                {
                    if (optA == out.bestTeam[static_cast<std::size_t>(slotA)]) continue;
                    if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                    {
                        hitBudgetStop = true;
                        break;
                    }
                    const auto & candA = actorA.candidates[static_cast<std::size_t>(optA)];
                    if (!candA.plannable) continue;
                    const bool isUnloadA = isMultiOrSingleUnloadBundle(candA.source.bundle);
                    int slotB = occupantSlotAt(candA.destination, slotA);
                    bool multiDistinctOcc = false;
                    std::vector<TilePoint> unloadTilesA;
                    if (isUnloadA)
                    {
                        forEachUnloadTile(candA, [&](TilePoint uTile) {
                            unloadTilesA.push_back(uTile);
                            if (uTile == candA.destination)
                                return;
                            const int occD = occupantSlotAt(uTile, slotA);
                            if (occD >= 0)
                            {
                                if (slotB < 0)
                                    slotB = occD;
                                else if (slotB != occD)
                                    multiDistinctOcc = true;
                            }
                        });
                    }
                    if (slotB < 0)
                    {
                        bool allFreeA = !teamIndex.destinationTaken(out.bestTeam, slotA, candA.destination);
                        for (const TilePoint uTile : unloadTilesA)
                        {
                            if (uTile != candA.destination && teamIndex.destinationTaken(out.bestTeam, slotA, uTile))
                                allFreeA = false;
                        }
                        if ((candA.capture.has_value() || candA.targetUnitId != NO_UNIT || isUnloadA ||
                             isMissileLaunchBundle(candA.source.bundle)) && allFreeA)
                        {
                            trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                            trialBuf[static_cast<std::size_t>(slotA)] = optA;
                            if ((!trackLosingTeams || !evaluatedLosingTeams.contains(trialBuf)) &&
                                allowedByPrior(trialBuf))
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
                                else if (trackLosingTeams)
                                {
                                    evaluatedLosingTeams.insert(trialBuf);
                                }
                            }
                        }
                        continue;
                    }
                    // When an unload displaces two or more distinct allies (dest and drops), resolve via K-unit displacement.
                    if (multiDistinctOcc)
                    {
                        const std::array<std::pair<int, int>, 1> lockedA{{{slotA, optA}}};
                        std::vector<int> multiTeam;
                        if (resolveDisplacementsForLockedTeam(out.bestTeam, lockedA, multiTeam) &&
                            (!trackLosingTeams || !evaluatedLosingTeams.contains(multiTeam)))
                        {
                            ReplyPassEvaluation econEval;
                            const auto score = evaluator.evaluate(multiTeam, &out.bestScore, &econEval);
                            if (score.strictlyBetterThan(out.bestScore))
                            {
                                evaluator.commitLastEvalTransportTargets();
                                setBestTeam(multiTeam);
                                out.bestScore = score;
                                setBestEconEval(std::move(econEval));
                                ++out.pairImprovements;
                            }
                            else if (trackLosingTeams)
                            {
                                evaluatedLosingTeams.insert(multiTeam);
                            }
                        }
                        continue;
                    }
                    if (!unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(slotB)]))
                        continue;
                    const auto & actorB = problem.actors()[static_cast<std::size_t>(slotB)];
                    bool hitsProtectedCapper = isProtectedPartialCapperAt(actorB, candA.destination);
                    if (!hitsProtectedCapper)
                    {
                        for (const TilePoint uTile : unloadTilesA)
                        {
                            if (isProtectedPartialCapperAt(actorB, uTile))
                            {
                                hitsProtectedCapper = true;
                                break;
                            }
                        }
                    }
                    if (!candA.capture.has_value() && candA.targetUnitId == NO_UNIT && hitsProtectedCapper)
                        continue;
                    collectAugmentingVacateTrials(slotA, optA, slotB, vacateTrials);
                    bool improvedChain = false;
                    runParallelCandidates(
                        vacateTrials.size(), out.bestScore,
                        [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                        [&](std::vector<int> & buf, std::size_t vi) {
                            buf = vacateTrials[vi];
                        },
                        [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                            ReplyPassEvaluation && econEval) {
                            setBestTeam(trial);
                            out.bestScore = score;
                            setBestEconEval(std::move(econEval));
                            improvedChain = true;
                            return true;
                        });
                    if (improvedChain)
                        ++out.pairImprovements;
                }
            }
            if (out.pairImprovements == beforeImp && !hitBudgetStop)
                lastVacateVersion = bestTeamVersion;
            return out.pairImprovements - beforeImp;
        };
        if (runGeneralVacateAndCyclePass() > 0 && evaluator.evalCount() < maxEvals && work >= replayTariff)
            runCoordinateDescent(false);

        // Generalized enemy-factory & held-tile simultaneous forward + backward refill chain pass (k = 1..actorCount).
        if (!enemyFactories.empty() && evaluator.evalCount() < maxEvals && work >= replayTariff)
        {
            for (const TilePoint efTile : enemyFactories)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                const int holderSlot = occupantSlotAt(efTile, -1);
                if (holderSlot >= 0)
                {
                    const auto & holder = problem.actors()[static_cast<std::size_t>(holderSlot)];
                    if (!unifiedCanChangeSlot(problem, holder)) continue;
                    // Collect non-dominated forward moves for holder (captures, fires, best safe/unsafe free, and occupied pushes).
                    std::vector<int> holderMoveOpts;
                    using KeyH = decltype(rankVacateCandidate(holderSlot, holder.candidates.front()));
                    int bestFreeSafe = NO_CANDIDATE;
                    KeyH bestFreeSafeKey{};
                    int bestFreeUnsafe = NO_CANDIDATE;
                    KeyH bestFreeUnsafeKey{};
                    std::unordered_map<std::int32_t, std::pair<KeyH, int>> bestFireByTgt;
                    std::unordered_map<int, std::pair<KeyH, int>> bestPushByOcc;
                    for (int optH = 0; optH < static_cast<int>(holder.candidates.size()); ++optH)
                    {
                        if (optH == out.bestTeam[static_cast<std::size_t>(holderSlot)]) continue;
                        const auto & cH = holder.candidates[static_cast<std::size_t>(optH)];
                        if (!cH.plannable || cH.destination == efTile ||
                            isDisallowedNoopCondUnload(holder, cH) ||
                            isDisallowedPartialCapAbandonAt(holder, cH) ||
                            !breakthroughDepsMetBest(holderSlot, cH))
                            continue;
                        if (hasAnyConditionalUnload(holder, cH))
                            continue;
                        const auto key = rankVacateCandidate(holderSlot, cH);
                        if (cH.capture.has_value() || isEnemyFactoryTile(cH.destination))
                        {
                            holderMoveOpts.push_back(optH);
                        }
                        else if (cH.targetUnitId != NO_UNIT)
                        {
                            auto it = bestFireByTgt.find(cH.targetUnitId);
                            if (it == bestFireByTgt.end() || key > it->second.first)
                                bestFireByTgt[cH.targetUnitId] = {key, optH};
                        }
                        else if (!teamIndex.destinationTaken(out.bestTeam, holderSlot, cH.destination))
                        {
                            if (isSafeForBestTeam(cH, holderSlot))
                            {
                                if (bestFreeSafe == NO_CANDIDATE || key > bestFreeSafeKey)
                                {
                                    bestFreeSafe = optH;
                                    bestFreeSafeKey = key;
                                }
                            }
                            else if (bestFreeUnsafe == NO_CANDIDATE || key > bestFreeUnsafeKey)
                            {
                                bestFreeUnsafe = optH;
                                bestFreeUnsafeKey = key;
                            }
                        }
                        else
                        {
                            const int occ = occupantSlotAt(cH.destination, holderSlot);
                            if (occ >= 0 && unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(occ)]))
                            {
                                auto it = bestPushByOcc.find(occ);
                                if (it == bestPushByOcc.end() || key > it->second.first)
                                    bestPushByOcc[occ] = {key, optH};
                            }
                        }
                    }
                    for (const auto & [_, entry] : bestFireByTgt)
                        holderMoveOpts.push_back(entry.second);
                    if (bestFreeSafe != NO_CANDIDATE)
                        holderMoveOpts.push_back(bestFreeSafe);
                    else if (bestFreeUnsafe != NO_CANDIDATE)
                        holderMoveOpts.push_back(bestFreeUnsafe);
                    for (const int occ : order)
                    {
                        if (const auto it = bestPushByOcc.find(occ); it != bestPushByOcc.end())
                            holderMoveOpts.push_back(it->second.second);
                    }
                    if (holderMoveOpts.empty()) continue;
                    std::stable_sort(holderMoveOpts.begin(), holderMoveOpts.end(), [&](int a, int b) {
                        return rankVacateCandidate(holderSlot, holder.candidates[static_cast<std::size_t>(a)]) >
                               rankVacateCandidate(holderSlot, holder.candidates[static_cast<std::size_t>(b)]);
                    });
                    // Build recursive backward refill chains r_1 -> efTile, r_2 -> curDest(r_1), ... up to actorCount.
                    std::vector<std::vector<std::pair<int, int>>> refillChains;
                    std::vector<std::pair<int, int>> curRefill;
                    std::vector<std::uint8_t> inRefill(problem.actors().size(), 0);
                    inRefill[static_cast<std::size_t>(holderSlot)] = 1;
                    const auto buildBackwardRefills = [&](auto & self, TilePoint tileToRefill) -> void {
                        for (const int relSlot : order)
                        {
                            if (inRefill[static_cast<std::size_t>(relSlot)] != 0)
                                continue;
                            const auto & relActor = problem.actors()[static_cast<std::size_t>(relSlot)];
                            int bestRelOpt = NO_CANDIDATE;
                            for (int optR = 0; optR < static_cast<int>(relActor.candidates.size()); ++optR)
                            {
                                const auto & cR = relActor.candidates[static_cast<std::size_t>(optR)];
                                if (!cR.plannable || cR.destination != tileToRefill ||
                                    isTransportLoadBundle(cR.source.bundle) ||
                                    isDisallowedNoopCondUnload(relActor, cR) ||
                                    isDisallowedPartialCapAbandonAt(relActor, cR) ||
                                    !breakthroughDepsMetBest(relSlot, cR))
                                    continue;
                                if (hasAnyConditionalUnload(relActor, cR))
                                    continue;
                                if (bestRelOpt == NO_CANDIDATE || cR.capture.has_value() || cR.targetUnitId != NO_UNIT)
                                {
                                    bestRelOpt = optR;
                                    if (cR.capture.has_value())
                                        break;
                                }
                            }
                            if (bestRelOpt == NO_CANDIDATE)
                                continue;
                            const TilePoint vacatedByRel =
                                relActor.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(relSlot)])].destination;
                            curRefill.emplace_back(relSlot, bestRelOpt);
                            inRefill[static_cast<std::size_t>(relSlot)] = 1;
                            refillChains.push_back(curRefill);
                            if (isEnemyFactoryTile(vacatedByRel) && vacatedByRel != efTile)
                                self(self, vacatedByRel);
                            inRefill[static_cast<std::size_t>(relSlot)] = 0;
                            curRefill.pop_back();
                        }
                    };
                    buildBackwardRefills(buildBackwardRefills, efTile);
                    std::vector<std::vector<int>> handoffTrials;
                    std::unordered_set<std::vector<int>, TeamVectorHash> seenHandoffs;
                    for (const auto & rChain : refillChains)
                    {
                        for (const int optH : holderMoveOpts)
                        {
                            std::vector<std::pair<int, int>> lockedAll = rChain;
                            lockedAll.emplace_back(holderSlot, optH);
                            std::vector<int> resolvedTeam;
                            if (resolveDisplacementsForLockedTeam(out.bestTeam, lockedAll, resolvedTeam) &&
                                (!trackLosingTeams || !evaluatedLosingTeams.contains(resolvedTeam)) &&
                                seenHandoffs.insert(resolvedTeam).second)
                            {
                                handoffTrials.push_back(std::move(resolvedTeam));
                            }
                        }
                    }
                    bool handedOff = false;
                    runParallelCandidates(
                        handoffTrials.size(), out.bestScore,
                        [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                        [&](std::vector<int> & buf, std::size_t hi) {
                            buf = handoffTrials[hi];
                        },
                        [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                            ReplyPassEvaluation && econEval) {
                            setBestTeam(trial);
                            out.bestScore = score;
                            setBestEconEval(std::move(econEval));
                            handedOff = true;
                            return true;
                        });
                    if (handedOff)
                        ++out.pairImprovements;
                }
                else
                {
                    std::vector<std::pair<int, int>> occupyOpts;
                    for (const int relSlot : order)
                    {
                        const auto & relActor = problem.actors()[static_cast<std::size_t>(relSlot)];
                        for (int optR = 0; optR < static_cast<int>(relActor.candidates.size()); ++optR)
                        {
                            if (optR == out.bestTeam[static_cast<std::size_t>(relSlot)]) continue;
                            const auto & cR = relActor.candidates[static_cast<std::size_t>(optR)];
                            if (!cR.plannable || cR.destination != efTile ||
                                isTransportLoadBundle(cR.source.bundle) ||
                                isDisallowedNoopCondUnload(relActor, cR) ||
                                isDisallowedPartialCapAbandonAt(relActor, cR) ||
                                !breakthroughDepsMetBest(relSlot, cR))
                                continue;
                            occupyOpts.emplace_back(relSlot, optR);
                            break;
                        }
                    }
                    bool blockedOpenFac = false;
                    runParallelCandidates(
                        occupyOpts.size(), out.bestScore,
                        [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                        [&](std::vector<int> & buf, std::size_t oi) {
                            buf[static_cast<std::size_t>(occupyOpts[oi].first)] = occupyOpts[oi].second;
                        },
                        [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                            ReplyPassEvaluation && econEval) {
                            setBestTeam(trial);
                            out.bestScore = score;
                            setBestEconEval(std::move(econEval));
                            blockedOpenFac = true;
                            return false;
                        });
                    if (blockedOpenFac)
                        ++out.pairImprovements;
                }
            }
        }

        // General recursive transport chain pass: passenger -> tr_1 -> ... -> tr_d (arbitrary depth d, zero count caps).
        const auto runTransportChainPass = [&]() {
            if (!evaluator.hasFriendlyTransports() || evaluator.evalCount() >= maxEvals || work < replayTariff)
                return;
            std::vector<std::pair<int, int>> chainLoads;
            std::vector<std::uint8_t> inChain(problem.actors().size(), 0);
            const auto exploreTransportChain = [&](auto & self, int slotTr, int passKi) -> void {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                    return;
                inChain[static_cast<std::size_t>(slotTr)] = 1;
                const auto & trActor = problem.actors()[static_cast<std::size_t>(slotTr)];
                const int trKi = trActor.knowledgeUnitIndex;
                const TilePoint trWinDrop = evaluator.transportWinningTarget(trKi, true);
                const auto trTopDrops = evaluator.transportTopTargets(trKi, true);
                const bool hasDef = local.defense && trKi >= 0 && trKi < static_cast<int>(local.units.size());
                struct CondUnloadRec
                {
                    int objDist{UNIFIED_UNREACHABLE_COST};
                    int destFree{0};
                    int safe{0};
                    int offFac{0};
                    int stars{0};
                    int opt{NO_CANDIDATE};
                    std::vector<std::pair<int, int>> extraLoads;
                    std::vector<std::pair<std::int32_t, std::int32_t>> dropKey;
                    std::vector<int> passKey;
                };
                struct SailOptRec
                {
                    int dropDist{UNIFIED_UNREACHABLE_COST};
                    int safe{0};
                    int offFac{0};
                    int stars{0};
                    int opt{NO_CANDIDATE};
                    bool hasAction{false};
                };
                std::vector<CondUnloadRec> condUnloadRecs;
                std::vector<SailOptRec> sailRecs;
                std::vector<std::pair<int, int>> nestedLoadOpts;
                const int directLoadedKi = !chainLoads.empty()
                    ? problem.actors()[static_cast<std::size_t>(chainLoads.back().first)].knowledgeUnitIndex
                    : passKi;
                const TilePoint trOrigTile = actorOriginOf(trActor);
                for (int optTr = 0; optTr < static_cast<int>(trActor.candidates.size()); ++optTr)
                {
                    const auto & cTr = trActor.candidates[static_cast<std::size_t>(optTr)];
                    if (!cTr.plannable || isDisallowedPartialCapAbandonAt(trActor, cTr))
                        continue;
                    if (isTransportLoadBundle(cTr.source.bundle))
                    {
                        nestedLoadOpts.emplace_back(optTr, cTr.targetUnitId);
                        continue;
                    }
                    std::vector<std::pair<int, TilePoint>> reqConds;
                    forEachConditionalUnloadPassKi(trActor, cTr, [&](int rKi, TilePoint uTile) {
                        reqConds.emplace_back(rKi, uTile);
                    });
                    const int safe = isSafeForBestTeam(cTr, slotTr) ? 1 : 0;
                    const int offFac = isFriendlyFactoryTile(cTr.destination) ? 0 : 1;
                    const int stars = hasDef ? local.defense(trKi, cTr.destination).stars : 0;
                    if (!reqConds.empty())
                    {
                        if (!breakthroughDepsMetBest(slotTr, cTr))
                            continue;
                        bool includesDirectKi = false;
                        int minMutableReqKi = directLoadedKi;
                        bool anyNoop = false;
                        for (const auto & [rKi, uTile] : reqConds)
                        {
                            if (rKi == directLoadedKi)
                                includesDirectKi = true;
                            if (isNoopSameTurnUnload(trKi, rKi, uTile))
                            {
                                anyNoop = true;
                                break;
                            }
                            if (rKi >= 0 && static_cast<std::size_t>(rKi) < slotByKi.size())
                            {
                                const int rSlot = slotByKi[static_cast<std::size_t>(rKi)];
                                if (rSlot >= 0 &&
                                    unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(rSlot)]) &&
                                    rKi < minMutableReqKi)
                                {
                                    minMutableReqKi = rKi;
                                }
                            }
                        }
                        if (!includesDirectKi || anyNoop || directLoadedKi != minMutableReqKi)
                            continue;
                        // Resolve plannable origin ACTION_LOAD candidates for any co-loading conditional passengers.
                        std::vector<std::pair<int, int>> extraLoads;
                        bool allExtraLoadsFound = true;
                        for (const auto & [rKi, uTile] : reqConds)
                        {
                            (void)uTile;
                            if (rKi == directLoadedKi)
                                continue;
                            if (rKi < 0 || static_cast<std::size_t>(rKi) >= slotByKi.size())
                            {
                                allExtraLoadsFound = false;
                                break;
                            }
                            const int otherSlot = slotByKi[static_cast<std::size_t>(rKi)];
                            if (otherSlot < 0 || otherSlot == slotTr ||
                                inChain[static_cast<std::size_t>(otherSlot)] != 0)
                            {
                                allExtraLoadsFound = false;
                                break;
                            }
                            const bool dupExtra = std::ranges::any_of(extraLoads, [&](const auto & p) {
                                return p.first == otherSlot;
                            });
                            if (dupExtra)
                            {
                                allExtraLoadsFound = false;
                                break;
                            }
                            const auto & otherAct = problem.actors()[static_cast<std::size_t>(otherSlot)];
                            if (!unifiedCanChangeSlot(problem, otherAct))
                            {
                                allExtraLoadsFound = false;
                                break;
                            }
                            int foundLoadOpt = NO_CANDIDATE;
                            const int curOtherOpt = out.bestTeam[static_cast<std::size_t>(otherSlot)];
                            if (curOtherOpt >= 0 && curOtherOpt < static_cast<int>(otherAct.candidates.size()))
                            {
                                const auto & curC = otherAct.candidates[static_cast<std::size_t>(curOtherOpt)];
                                if (curC.plannable && isTransportLoadBundle(curC.source.bundle) &&
                                    curC.targetUnitId == trActor.engineUnitId &&
                                    curC.destination == trOrigTile &&
                                    !isDisallowedPartialCapAbandonAt(otherAct, curC))
                                {
                                    foundLoadOpt = curOtherOpt;
                                }
                            }
                            if (foundLoadOpt == NO_CANDIDATE)
                            {
                                for (int oOpt = 0; oOpt < static_cast<int>(otherAct.candidates.size()); ++oOpt)
                                {
                                    const auto & oC = otherAct.candidates[static_cast<std::size_t>(oOpt)];
                                    if (oC.plannable && isTransportLoadBundle(oC.source.bundle) &&
                                        oC.targetUnitId == trActor.engineUnitId &&
                                        oC.destination == trOrigTile &&
                                        !isDisallowedPartialCapAbandonAt(otherAct, oC))
                                    {
                                        foundLoadOpt = oOpt;
                                        break;
                                    }
                                }
                            }
                            if (foundLoadOpt == NO_CANDIDATE)
                            {
                                allExtraLoadsFound = false;
                                break;
                            }
                            extraLoads.emplace_back(otherSlot, foundLoadOpt);
                        }
                        if (!allExtraLoadsFound)
                            continue;
                        // Never unload a 0-CP acted passenger onto a tile held by a surviving partial capper.
                        bool hitsProtectedCapper = false;
                        std::vector<std::pair<std::int32_t, std::int32_t>> dropKey;
                        forEachUnloadTile(cTr, [&](TilePoint uTile) {
                            dropKey.emplace_back(uTile.x, uTile.y);
                            const int occDrop = occupantSlotAt(uTile, slotTr);
                            if (occDrop >= 0 &&
                                isProtectedPartialCapperAt(problem.actors()[static_cast<std::size_t>(occDrop)], uTile))
                            {
                                hitsProtectedCapper = true;
                            }
                        });
                        if (hitsProtectedCapper || dropKey.empty())
                            continue;
                        std::sort(dropKey.begin(), dropKey.end());
                        std::vector<int> passKey;
                        passKey.reserve(reqConds.size());
                        int objDistSum = 0;
                        int objDistCount = 0;
                        for (const auto & [rKi, uTile] : reqConds)
                        {
                            passKey.push_back(rKi);
                            const int d = (rKi >= 0 && rKi < static_cast<int>(local.units.size()) &&
                                           local.units[static_cast<std::size_t>(rKi)].capper)
                                ? evaluator.unownedPropertyPathDistance(rKi, uTile)
                                : evaluator.enemyPathDistance(rKi, uTile);
                            if (d < UNIFIED_UNREACHABLE_COST)
                            {
                                objDistSum += d;
                                ++objDistCount;
                            }
                        }
                        std::sort(passKey.begin(), passKey.end());
                        const int objDist = objDistCount > 0 ? (objDistSum / objDistCount) : UNIFIED_UNREACHABLE_COST;
                        const int destFree = teamIndex.destinationTaken(out.bestTeam, slotTr, cTr.destination) ? 0 : 1;
                        condUnloadRecs.push_back({objDist, destFree, safe, offFac, stars, optTr,
                                                  std::move(extraLoads), std::move(dropKey), std::move(passKey)});
                        continue;
                    }
                    if (isDisallowedNoopCondUnload(trActor, cTr) || !breakthroughDepsMetBest(slotTr, cTr))
                        continue;
                    const int dropDist = trWinDrop != INVALID_TILE
                        ? evaluator.transportPathDistanceToTarget(trKi, cTr.destination, trWinDrop)
                        : evaluator.transportObjectivePathDistance(trKi, cTr.destination, true);
                    const bool hasAction = cTr.targetUnitId != NO_UNIT || cTr.capture.has_value() ||
                        isMultiOrSingleUnloadBundle(cTr.source.bundle) ||
                        isMissileLaunchBundle(cTr.source.bundle);
                    sailRecs.push_back({dropDist, safe, offFac, stars, optTr, hasAction});
                }

                // Keep best transport staging tile per distinct conditional unload drop tuple, resolving ally blockers via augmenting paths.
                if (!condUnloadRecs.empty())
                {
                    using DropTupleKey = std::pair<std::vector<std::pair<std::int32_t, std::int32_t>>, std::vector<int>>;
                    std::map<DropTupleKey, CondUnloadRec> bestPerTarget;
                    for (const auto & rec : condUnloadRecs)
                    {
                        const DropTupleKey tKey{rec.dropKey, rec.passKey};
                        auto it = bestPerTarget.find(tKey);
                        if (it == bestPerTarget.end() ||
                            std::tuple{rec.destFree, rec.safe, rec.offFac, rec.stars} >
                                std::tuple{it->second.destFree, it->second.safe, it->second.offFac, it->second.stars})
                        {
                            bestPerTarget[tKey] = rec;
                        }
                    }
                    std::vector<CondUnloadRec> condSorted;
                    condSorted.reserve(bestPerTarget.size());
                    for (const auto & [_, rec] : bestPerTarget)
                        condSorted.push_back(rec);
                    std::stable_sort(condSorted.begin(), condSorted.end(), [](const CondUnloadRec & a, const CondUnloadRec & b) {
                        return std::tuple{-static_cast<int>(a.dropKey.size()), a.objDist, -a.destFree, -a.safe, -a.offFac, -a.stars} <
                               std::tuple{-static_cast<int>(b.dropKey.size()), b.objDist, -b.destFree, -b.safe, -b.offFac, -b.stars};
                    });
                    std::vector<std::vector<int>> condTrials;
                    std::unordered_set<std::vector<int>, TeamVectorHash> seenCond;
                    for (const auto & rec : condSorted)
                    {
                        std::vector<std::pair<int, int>> lockedMoves = chainLoads;
                        for (const auto & extra : rec.extraLoads)
                            lockedMoves.push_back(extra);
                        lockedMoves.emplace_back(slotTr, rec.opt);
                        std::vector<int> resolvedTeam;
                        if (resolveDisplacementsForLockedTeam(out.bestTeam, lockedMoves, resolvedTeam) &&
                            (!trackLosingTeams || !evaluatedLosingTeams.contains(resolvedTeam)) &&
                            seenCond.insert(resolvedTeam).second)
                        {
                            condTrials.push_back(std::move(resolvedTeam));
                        }
                    }
                    runParallelCandidates(
                        condTrials.size(), out.bestScore,
                        [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                        [&](std::vector<int> & buf, std::size_t ci) {
                            buf = condTrials[ci];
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

                // Exact Pareto-complete sail / action options for the outermost transport (no arbitrary count cap).
                if (!sailRecs.empty() && evaluator.evalCount() < maxEvals && work >= replayTariff)
                {
                    std::vector<int> sailTryList;
                    const auto addSailOpt = [&](int opt) {
                        if (opt != NO_CANDIDATE && std::ranges::find(sailTryList, opt) == sailTryList.end())
                            sailTryList.push_back(opt);
                    };
                    // Always include current selected order (including ACTION_FIRE) so sheltering passengers pair with it.
                    const int curOptTr = out.bestTeam[static_cast<std::size_t>(slotTr)];
                    if (curOptTr >= 0 && curOptTr < static_cast<int>(trActor.candidates.size()))
                    {
                        const auto & curCTr = trActor.candidates[static_cast<std::size_t>(curOptTr)];
                        if (curCTr.plannable && !isTransportLoadBundle(curCTr.source.bundle) &&
                            !hasAnyConditionalUnload(trActor, curCTr))
                        {
                            addSailOpt(curOptTr);
                        }
                    }
                    for (const TilePoint tDrop : trTopDrops)
                    {
                        int bestOpt = NO_CANDIDATE;
                        int bestD = UNIFIED_UNREACHABLE_COST;
                        for (const auto & rec : sailRecs)
                        {
                            const int d = evaluator.transportPathDistanceToTarget(
                                trKi, trActor.candidates[static_cast<std::size_t>(rec.opt)].destination, tDrop);
                            if (d < bestD)
                            {
                                bestD = d;
                                bestOpt = rec.opt;
                            }
                        }
                        addSailOpt(bestOpt);
                    }
                    // Also include closest safe multi-turn haul tile toward each unowned strategic site.
                    for (const TilePoint sp : unownedStrategicProps)
                    {
                        int bestOpt = NO_CANDIDATE;
                        std::tuple<int, int, int, int> bestKey{std::numeric_limits<int>::max(), 0, 0, 0};
                        for (const auto & rec : sailRecs)
                        {
                            if (rec.hasAction)
                                continue;
                            const int d = evaluator.transportPathDistanceToTarget(
                                trKi, trActor.candidates[static_cast<std::size_t>(rec.opt)].destination, sp);
                            if (d >= UNIFIED_UNREACHABLE_COST)
                                continue;
                            const auto key = std::tuple{d, -rec.safe, -rec.offFac, -rec.stars};
                            if (bestOpt == NO_CANDIDATE || key < bestKey)
                            {
                                bestKey = key;
                                bestOpt = rec.opt;
                            }
                        }
                        addSailOpt(bestOpt);
                    }
                    std::stable_sort(sailRecs.begin(), sailRecs.end(), [](const SailOptRec & a, const SailOptRec & b) {
                        return std::tuple{a.dropDist, -a.safe, -a.offFac, -a.stars} <
                               std::tuple{b.dropDist, -b.safe, -b.offFac, -b.stars};
                    });
                    for (const auto & rec : sailRecs)
                    {
                        if (rec.hasAction)
                        {
                            addSailOpt(rec.opt);
                            continue;
                        }
                        bool dominated = false;
                        for (const auto & other : sailRecs)
                        {
                            if (other.opt == rec.opt || other.hasAction)
                                continue;
                            if (other.dropDist <= rec.dropDist && other.safe >= rec.safe &&
                                other.offFac >= rec.offFac && other.stars >= rec.stars &&
                                (other.dropDist < rec.dropDist || other.safe > rec.safe ||
                                 other.offFac > rec.offFac || other.stars > rec.stars))
                            {
                                dominated = true;
                                break;
                            }
                        }
                        if (!dominated)
                            addSailOpt(rec.opt);
                    }
                    std::vector<std::vector<int>> sailTrials;
                    std::unordered_set<std::vector<int>, TeamVectorHash> seenSail;
                    for (const int optTr : sailTryList)
                    {
                        std::vector<std::pair<int, int>> lockedMoves = chainLoads;
                        lockedMoves.emplace_back(slotTr, optTr);
                        std::vector<int> resolvedTeam;
                        if (resolveDisplacementsForLockedTeam(out.bestTeam, lockedMoves, resolvedTeam) &&
                            (!trackLosingTeams || !evaluatedLosingTeams.contains(resolvedTeam)) &&
                            seenSail.insert(resolvedTeam).second)
                        {
                            sailTrials.push_back(std::move(resolvedTeam));
                        }
                    }
                    runParallelCandidates(
                        sailTrials.size(), out.bestScore,
                        [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                        [&](std::vector<int> & buf, std::size_t si) {
                            buf = sailTrials[si];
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

                // Recurse into arbitrary deeper nested transport chains: tr_1 -> tr_2 -> ... -> tr_d.
                for (const auto & [innerLoadOpt, outerEngineId] : nestedLoadOpts)
                {
                    if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                        break;
                    const int slotOuter = findActorSlotByEngineId(outerEngineId);
                    if (slotOuter < 0 || inChain[static_cast<std::size_t>(slotOuter)] != 0 ||
                        !unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(slotOuter)]))
                        continue;
                    chainLoads.emplace_back(slotTr, innerLoadOpt);
                    self(self, slotOuter, passKi);
                    chainLoads.pop_back();
                }
                inChain[static_cast<std::size_t>(slotTr)] = 0;
            };

            struct FwdRendezvousRec
            {
                int objDist{UNIFIED_UNREACHABLE_COST};
                int safe{0};
                int offFac{0};
                int stars{0};
                int slotTr{NO_UNIT};
                int trWaitOpt{NO_CANDIDATE};
                int slotP{NO_UNIT};
                int loadOpt{NO_CANDIDATE};
            };
            std::vector<FwdRendezvousRec> fwdRecs;
            for (const auto & passenger : problem.actors())
            {
                const int slotP = passenger.canonicalSlot;
                if (!unifiedCanChangeSlot(problem, passenger)) continue;
                if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                const int passKi = passenger.knowledgeUnitIndex;
                for (int loadOpt = 0; loadOpt < static_cast<int>(passenger.candidates.size()); ++loadOpt)
                {
                    const auto & loadCand = passenger.candidates[static_cast<std::size_t>(loadOpt)];
                    if (!loadCand.plannable || !isTransportLoadBundle(loadCand.source.bundle) ||
                        isDisallowedPartialCapAbandonAt(passenger, loadCand))
                        continue;
                    const int slotTr = findActorSlotByEngineId(loadCand.targetUnitId);
                    if (slotTr < 0 || slotTr == slotP ||
                        !unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(slotTr)]))
                        continue;
                    const auto & trActor = problem.actors()[static_cast<std::size_t>(slotTr)];
                    if (loadCand.destination != actorOriginOf(trActor))
                    {
                        if (loadCand.destination == loadCand.origin)
                            continue;
                        const int trKi = trActor.knowledgeUnitIndex;
                        const bool hasDef = local.defense && trKi >= 0 && trKi < static_cast<int>(local.units.size());
                        for (int optTr = 0; optTr < static_cast<int>(trActor.candidates.size()); ++optTr)
                        {
                            const auto & cTr = trActor.candidates[static_cast<std::size_t>(optTr)];
                            if (!cTr.plannable || !cTr.source.bundle.components.empty() ||
                                cTr.destination != loadCand.destination ||
                                isDisallowedPartialCapAbandonAt(trActor, cTr) ||
                                !breakthroughDepsMetBest(slotTr, cTr))
                                continue;
                            int objDist = evaluator.transportObjectivePathDistance(trKi, cTr.destination, true);
                            for (const TilePoint sp : unownedStrategicProps)
                            {
                                objDist = std::min(objDist, evaluator.transportPathDistanceToTarget(trKi, cTr.destination, sp));
                            }
                            const int safe = isSafeForBestTeam(cTr, slotTr) ? 1 : 0;
                            const int offFac = isFriendlyFactoryTile(cTr.destination) ? 0 : 1;
                            const int stars = hasDef ? local.defense(trKi, cTr.destination).stars : 0;
                            fwdRecs.push_back({objDist, safe, offFac, stars, slotTr, optTr, slotP, loadOpt});
                            break;
                        }
                        continue;
                    }
                    inChain[static_cast<std::size_t>(slotP)] = 1;
                    chainLoads.clear();
                    chainLoads.emplace_back(slotP, loadOpt);
                    exploreTransportChain(exploreTransportChain, slotTr, passKi);
                    chainLoads.clear();
                    inChain[static_cast<std::size_t>(slotP)] = 0;
                }
            }
            if (!fwdRecs.empty() && evaluator.evalCount() < maxEvals && work >= replayTariff)
            {
                std::vector<int> fwdTrSlots;
                for (const auto & rec : fwdRecs)
                {
                    if (std::ranges::find(fwdTrSlots, rec.slotTr) == fwdTrSlots.end())
                        fwdTrSlots.push_back(rec.slotTr);
                }
                std::sort(fwdTrSlots.begin(), fwdTrSlots.end());
                for (const int trSlot : fwdTrSlots)
                {
                    if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                        break;
                    std::vector<FwdRendezvousRec> trFwdRecs;
                    for (const auto & rec : fwdRecs)
                    {
                        if (rec.slotTr == trSlot)
                            trFwdRecs.push_back(rec);
                    }
                    std::stable_sort(trFwdRecs.begin(), trFwdRecs.end(), [](const FwdRendezvousRec & a, const FwdRendezvousRec & b) {
                        return std::tuple{a.objDist, -a.safe, -a.offFac, -a.stars} <
                               std::tuple{b.objDist, -b.safe, -b.offFac, -b.stars};
                    });
                    std::vector<std::vector<int>> fwdTrials;
                    std::unordered_set<std::vector<int>, TeamVectorHash> seenFwd;
                    for (const auto & rec : trFwdRecs)
                    {
                        std::vector<std::pair<int, int>> lockedMoves{{rec.slotTr, rec.trWaitOpt}, {rec.slotP, rec.loadOpt}};
                        std::vector<int> resolvedTeam;
                        if (resolveDisplacementsForLockedTeam(out.bestTeam, lockedMoves, resolvedTeam) &&
                            (!trackLosingTeams || !evaluatedLosingTeams.contains(resolvedTeam)) &&
                            seenFwd.insert(resolvedTeam).second)
                        {
                            fwdTrials.push_back(std::move(resolvedTeam));
                        }
                    }
                    runParallelCandidates(
                        fwdTrials.size(), out.bestScore,
                        [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                        [&](std::vector<int> & buf, std::size_t fi) {
                            buf = fwdTrials[fi];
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
            // Follow-up empty-transport relay sweep so a trailing transport steps onto a relay pad vacated by a sailing transport.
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
                const int curOpt = out.bestTeam[static_cast<std::size_t>(slotTr)];
                if (curOpt < 0 || curOpt >= static_cast<int>(trActor.candidates.size()))
                    continue;
                const std::vector<int> candidates = shortlistForActor(trActor, slotTr, curOpt);
                std::vector<int> relayOpts;
                relayOpts.reserve(candidates.size());
                for (const int opt : candidates)
                {
                    if (opt != curOpt &&
                        !teamIndex.destinationTaken(out.bestTeam, slotTr,
                                                    trActor.candidates[static_cast<std::size_t>(opt)].destination))
                        relayOpts.push_back(opt);
                }
                int chosenOpt = curOpt;
                runParallelCandidates(
                    relayOpts.size(), out.bestScore,
                    [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                    [&](std::vector<int> & buf, std::size_t ri) {
                        buf[static_cast<std::size_t>(slotTr)] = relayOpts[ri];
                    },
                    [&](std::size_t ri, const std::vector<int> &, const UnifiedTeamScore & score,
                        ReplyPassEvaluation && econEval) {
                        out.bestScore = score;
                        chosenOpt = relayOpts[ri];
                        setBestEconEval(std::move(econEval));
                        return true;
                    });
                if (chosenOpt != curOpt)
                {
                    setBestTeamSlot(slotTr, chosenOpt);
                    ++out.pairImprovements;
                }
            }
        };
        runTransportChainPass();

        // Embark-vacate-and-dock pass: unblock an empty transport whose winning embark tile is held by ally chain (k = 2..N).
        if (evaluator.hasFriendlyTransports() && evaluator.evalCount() < maxEvals && work >= replayTariff)
        {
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
                        isMultiOrSingleUnloadBundle(cTr.source.bundle) ||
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
                const int slotBlocker = occupantSlotAt(trWinEmbark, slotTr);
                if (slotBlocker < 0)
                    continue;
                const auto & blkActor = problem.actors()[static_cast<std::size_t>(slotBlocker)];
                if (!unifiedCanChangeSlot(problem, blkActor) ||
                    isProtectedPartialCapperAt(blkActor, trWinEmbark))
                    continue;
                const int blkKi = blkActor.knowledgeUnitIndex;
                const int blkMove = (blkKi >= 0 && static_cast<std::size_t>(blkKi) < local.units.size())
                    ? std::max(1, local.units[static_cast<std::size_t>(blkKi)].movement) : 1;
                std::vector<std::tuple<int, int, int, int>> embarkStepOpts;
                for (int optB = 0; optB < static_cast<int>(blkActor.candidates.size()); ++optB)
                {
                    const auto & cB = blkActor.candidates[static_cast<std::size_t>(optB)];
                    if (!cB.plannable || cB.destination == trWinEmbark ||
                        isTransportLoadBundle(cB.source.bundle) || isMultiOrSingleUnloadBundle(cB.source.bundle) ||
                        isDisallowedPartialCapAbandonAt(blkActor, cB) ||
                        !breakthroughDepsMetBest(slotBlocker, cB))
                        continue;
                    if (blkKi < 0)
                        continue;
                    const int distBack = turnSteppedState(blkKi, cB.destination, trWinEmbark, false);
                    if (distBack > blkMove)
                        continue;
                    const int safeRank = isSafeForBestTeam(cB, slotBlocker) ? 0 : 1;
                    const int facRank = isFriendlyFactoryTile(cB.destination) ? 1 : 0;
                    embarkStepOpts.emplace_back(safeRank, facRank, distBack, optB);
                }
                std::stable_sort(embarkStepOpts.begin(), embarkStepOpts.end());
                std::vector<std::vector<int>> vacateTrials;
                std::unordered_set<std::vector<int>, TeamVectorHash> seenEmbark;
                for (const auto & [sRank, fRank, dBack, optB] : embarkStepOpts)
                {
                    (void)sRank;
                    (void)fRank;
                    (void)dBack;
                    const std::array<std::pair<int, int>, 2> lockedMoves{{{slotTr, dockOpt}, {slotBlocker, optB}}};
                    std::vector<int> resolvedTeam;
                    if (resolveDisplacementsForLockedTeam(out.bestTeam, lockedMoves, resolvedTeam) &&
                        (!trackLosingTeams || !evaluatedLosingTeams.contains(resolvedTeam)) &&
                        seenEmbark.insert(resolvedTeam).second)
                    {
                        vacateTrials.push_back(std::move(resolvedTeam));
                    }
                }
                std::vector<std::vector<int>> generalVacateTrials;
                collectAugmentingVacateTrials(slotTr, dockOpt, slotBlocker, generalVacateTrials);
                for (auto & trial : generalVacateTrials)
                {
                    if (seenEmbark.insert(trial).second)
                        vacateTrials.push_back(std::move(trial));
                }
                runParallelCandidates(
                    vacateTrials.size(), out.bestScore,
                    [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                    [&](std::vector<int> & buf, std::size_t vi) {
                        buf = vacateTrials[vi];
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
                    if (!c.plannable || !c.capture.has_value() ||
                        isDisallowedPartialCapAbandonAt(capper, c))
                        return;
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
                                isDisallowedNoopCondUnload(helper, candH) ||
                                isDisallowedPartialCapAbandonAt(helper, candH))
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
                        runParallelCandidates(
                            helperOpts.size(), out.bestScore,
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
                struct SafeRec { RetreatKey key; int opt; int off; int ring; int negDist; int stars; };
                std::vector<SafeRec> allSafe;
                const auto & actor = problem.actors()[static_cast<std::size_t>(slot)];
                const int ki = actor.knowledgeUnitIndex;
                const auto [uMinR, uMaxR] = evaluator.unitRangePublic(ki);
                const auto & enemiesForKi = evaluator.enemyPositionsFor(ki);
                const bool hasDef = local.defense && ki >= 0 && ki < static_cast<int>(local.units.size());
                for (int opt = 0; opt < static_cast<int>(actor.candidates.size()); ++opt)
                {
                    const auto & c = actor.candidates[static_cast<std::size_t>(opt)];
                    if (!c.plannable || !isSafeForBestTeam(c, slot) ||
                        isDisallowedNoopCondUnload(actor, c) ||
                        isDisallowedPartialCapAbandonAt(actor, c))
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
                    allSafe.push_back({RetreatKey{off, ring, -dist, stars}, opt, off, ring, -dist, stars});
                }
                std::stable_sort(allSafe.begin(), allSafe.end(), [](const SafeRec & a, const SafeRec & b) {
                    return a.key > b.key;
                });
                std::vector<int> safeOpts;
                for (const auto & rec : allSafe)
                {
                    bool dominated = false;
                    for (const auto & other : allSafe)
                    {
                        if (other.opt == rec.opt) continue;
                        if (other.off >= rec.off && other.ring >= rec.ring &&
                            other.negDist >= rec.negDist && other.stars >= rec.stars &&
                            (other.off > rec.off || other.ring > rec.ring ||
                             other.negDist > rec.negDist || other.stars > rec.stars))
                        {
                            dominated = true;
                            break;
                        }
                    }
                    if (!dominated)
                        safeOpts.push_back(rec.opt);
                }
                // Keep a second distinct safe tile when only 1 Pareto point exists so two retreating allies do not collide.
                if (safeOpts.size() == 1 && allSafe.size() >= 2)
                {
                    const TilePoint firstDest = actor.candidates[static_cast<std::size_t>(safeOpts[0])].destination;
                    for (const auto & rec : allSafe)
                    {
                        if (rec.opt != safeOpts[0] &&
                            actor.candidates[static_cast<std::size_t>(rec.opt)].destination != firstDest)
                        {
                            safeOpts.push_back(rec.opt);
                            break;
                        }
                    }
                }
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
                for (const int slotB : order)
                {
                    if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                        break;
                    if (slotB == slotA)
                        continue;
                    const auto & actorB = problem.actors()[static_cast<std::size_t>(slotB)];
                    const auto & curCandB = actorB.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotB)])];
                    if (curCandB.capture.has_value() || isSafeForBestTeam(curCandB, slotB))
                        continue;
                    const std::vector<int> safeOptsB = safeRetreatOptsFor(slotB);
                    if (safeOptsB.empty()) continue;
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
                        if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                            break;
                        if (slotB == slotA)
                            continue;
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
                            if (cB.plannable && !cB.capture.has_value() && cB.destination == plugTile &&
                                !isDisallowedPartialCapAbandonAt(actorB, cB))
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

        // Physically-coupled 2-unit escape pass: breaks non-occupancy minimax/deterrence/repair basins on binding pairs.
        const auto runCoupledPairEscapePass = [&]() -> int {
            if (bestTeamVersion == lastCoupledVersion)
                return 0;
            const int beforeImp = out.pairImprovements;
            if (evaluator.evalCount() >= maxEvals || work < replayTariff || order.size() < 2)
                return 0;
            const std::size_t nActors = problem.actors().size();
            std::vector<std::vector<int>> regimeOpts(nActors);
            std::vector<std::vector<std::int32_t>> fireTargets(nActors);
            std::vector<std::vector<TilePoint>> capTiles(nActors);
            std::vector<std::vector<TilePoint>> reachTiles(nActors);
            std::vector<std::vector<std::int32_t>> bindingE0Shooters(nActors);
            std::vector<std::pair<std::int32_t, TilePoint>> activeE0Shots;
            activeE0Shots.reserve(bestEconEval.shots.size());
            for (const auto & s : bestEconEval.shots)
            {
                if (s.shooterIndex >= 0)
                    activeE0Shots.emplace_back(s.shooterIndex, s.firingTile);
            }
            for (const int slot : order)
            {
                const auto & act = problem.actors()[static_cast<std::size_t>(slot)];
                const int curOpt = out.bestTeam[static_cast<std::size_t>(slot)];
                if (curOpt < 0 || curOpt >= static_cast<int>(act.candidates.size()))
                    continue;
                const auto & curCand = act.candidates[static_cast<std::size_t>(curOpt)];
                const int ki = act.knowledgeUnitIndex;
                const std::vector<TilePoint> enemiesA = evaluator.liveEnemyPositionsFor(ki, out.bestTeam);
                using KeyT = decltype(rankVacateCandidateWithEnemies(slot, curCand, enemiesA));
                std::unordered_map<std::int32_t, std::pair<KeyT, int>> bestFireByTgt;
                std::vector<std::pair<TilePoint, std::pair<KeyT, int>>> bestCapByTile;
                int bestSafeOpt = NO_CANDIDATE;
                KeyT bestSafeKey{};
                int bestCoverOpt = NO_CANDIDATE;
                std::tuple<int, int, int> bestCoverKey{-1, -1, std::numeric_limits<int>::min()};
                int bestRingOpt = NO_CANDIDATE;
                KeyT bestRingKey{};
                int bestOriginOpt = NO_CANDIDATE;
                KeyT bestOriginKey{};
                auto & fTgts = fireTargets[static_cast<std::size_t>(slot)];
                auto & cTiles = capTiles[static_cast<std::size_t>(slot)];
                auto & rTiles = reachTiles[static_cast<std::size_t>(slot)];
                auto & e0Set = bindingE0Shooters[static_cast<std::size_t>(slot)];
                for (const auto & s : bestEconEval.shots)
                {
                    if (s.targetKnowledge == ki && s.shooterIndex >= 0 &&
                        std::ranges::find(e0Set, s.shooterIndex) == e0Set.end())
                        e0Set.push_back(s.shooterIndex);
                }
                for (int opt = 0; opt < static_cast<int>(act.candidates.size()); ++opt)
                {
                    const auto & c = act.candidates[static_cast<std::size_t>(opt)];
                    if (!c.plannable || isTransportLoadBundle(c.source.bundle) ||
                        isMultiOrSingleUnloadBundle(c.source.bundle) ||
                        isDisallowedPartialCapAbandonAt(act, c) ||
                        isDisallowedNoopCondUnload(act, c) ||
                        !breakthroughDepsMetBest(slot, c))
                        continue;
                    if (std::ranges::find(rTiles, c.destination) == rTiles.end())
                        rTiles.push_back(c.destination);
                    if (c.targetUnitId != NO_UNIT && std::ranges::find(fTgts, c.targetUnitId) == fTgts.end())
                        fTgts.push_back(c.targetUnitId);
                    if (c.capture.has_value() && std::ranges::find(cTiles, c.destination) == cTiles.end())
                        cTiles.push_back(c.destination);
                    for (const auto & [eShooterIdx, eFiringTile] : activeE0Shots)
                    {
                        const int eEngId = (eShooterIdx >= 0 && static_cast<std::size_t>(eShooterIdx) < local.units.size())
                            ? local.units[static_cast<std::size_t>(eShooterIdx)].engineUnitId : NO_UNIT;
                        if ((c.targetUnitId != NO_UNIT && c.targetUnitId == eEngId) || c.destination == eFiringTile)
                        {
                            if (std::ranges::find(e0Set, eShooterIdx) == e0Set.end())
                                e0Set.push_back(eShooterIdx);
                        }
                    }
                    if (opt == curOpt)
                        continue;
                    const auto rk = rankVacateCandidateWithEnemies(slot, c, enemiesA);
                    const auto [rCap, rFire, rSafe, rOffProp, rOffFac, rInRing, rStars, rNegDist] = rk;
                    (void)rFire;
                    (void)rOffProp;
                    (void)rOffFac;
                    if (c.targetUnitId != NO_UNIT)
                    {
                        auto it = bestFireByTgt.find(c.targetUnitId);
                        if (it == bestFireByTgt.end() || rk > it->second.first ||
                            (rk == it->second.first && opt < it->second.second))
                            bestFireByTgt[c.targetUnitId] = {rk, opt};
                    }
                    else if (rCap != 0)
                    {
                        auto it = std::ranges::find_if(bestCapByTile, [&](const auto & e) { return e.first == c.destination; });
                        if (it == bestCapByTile.end())
                            bestCapByTile.push_back({c.destination, {rk, opt}});
                        else if (rk > it->second.first || (rk == it->second.first && opt < it->second.second))
                            it->second = {rk, opt};
                    }
                    else
                    {
                        if (rSafe != 0 && (bestSafeOpt == NO_CANDIDATE || rk > bestSafeKey ||
                                           (rk == bestSafeKey && opt < bestSafeOpt)))
                        {
                            bestSafeOpt = opt;
                            bestSafeKey = rk;
                        }
                        if (rSafe != 0)
                        {
                            const auto ck = std::tuple{rStars, rInRing, rNegDist};
                            if (bestCoverOpt == NO_CANDIDATE || ck > bestCoverKey ||
                                (ck == bestCoverKey && opt < bestCoverOpt))
                            {
                                bestCoverOpt = opt;
                                bestCoverKey = ck;
                            }
                        }
                        if (rSafe != 0 && rInRing != 0 &&
                            (bestRingOpt == NO_CANDIDATE || rk > bestRingKey ||
                             (rk == bestRingKey && opt < bestRingOpt)))
                        {
                            bestRingOpt = opt;
                            bestRingKey = rk;
                        }
                        if (c.destination == c.origin && curCand.destination != curCand.origin &&
                            (bestOriginOpt == NO_CANDIDATE || rk > bestOriginKey ||
                             (rk == bestOriginKey && opt < bestOriginOpt)))
                        {
                            bestOriginOpt = opt;
                            bestOriginKey = rk;
                        }
                    }
                }
                auto & opts = regimeOpts[static_cast<std::size_t>(slot)];
                const auto pushUnique = [&](int o) {
                    if (o != NO_CANDIDATE && o != curOpt && std::ranges::find(opts, o) == opts.end())
                        opts.push_back(o);
                };
                std::vector<std::pair<KeyT, int>> rankedSpecial;
                rankedSpecial.reserve(bestFireByTgt.size() + bestCapByTile.size());
                for (const auto & [_, entry] : bestFireByTgt)
                    rankedSpecial.push_back(entry);
                for (const auto & [_, entry] : bestCapByTile)
                    rankedSpecial.push_back(entry);
                std::stable_sort(rankedSpecial.begin(), rankedSpecial.end(), [](const auto & a, const auto & b) {
                    if (a.first != b.first)
                        return a.first > b.first;
                    return a.second < b.second;
                });
                for (const auto & [_, o] : rankedSpecial)
                    pushUnique(o);
                pushUnique(bestSafeOpt);
                pushUnique(bestCoverOpt);
                pushUnique(bestRingOpt);
                pushUnique(bestOriginOpt);
            }
            bool hitBudgetStop = false;
            for (std::size_t ia = 0; ia < order.size(); ++ia)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                {
                    hitBudgetStop = true;
                    break;
                }
                const int slotA = order[ia];
                const auto & optsA = regimeOpts[static_cast<std::size_t>(slotA)];
                if (optsA.empty())
                    continue;
                const auto & actA = problem.actors()[static_cast<std::size_t>(slotA)];
                const TilePoint curDestA =
                    actA.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotA)])].destination;
                for (std::size_t ib = ia + 1; ib < order.size(); ++ib)
                {
                    if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                    {
                        hitBudgetStop = true;
                        break;
                    }
                    const int slotB = order[ib];
                    const auto & optsB = regimeOpts[static_cast<std::size_t>(slotB)];
                    if (optsB.empty())
                        continue;
                    const auto & actB = problem.actors()[static_cast<std::size_t>(slotB)];
                    const TilePoint curDestB =
                        actB.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotB)])].destination;
                    // Pair strictly on physically binding interactions (shared active E0 shooter, shared F0 target, or direct tile contention).
                    bool coupled =
                        std::ranges::find(reachTiles[static_cast<std::size_t>(slotA)], curDestB) !=
                            reachTiles[static_cast<std::size_t>(slotA)].end() ||
                        std::ranges::find(reachTiles[static_cast<std::size_t>(slotB)], curDestA) !=
                            reachTiles[static_cast<std::size_t>(slotB)].end();
                    if (!coupled)
                    {
                        for (const std::int32_t e0 : bindingE0Shooters[static_cast<std::size_t>(slotA)])
                        {
                            if (std::ranges::find(bindingE0Shooters[static_cast<std::size_t>(slotB)], e0) !=
                                bindingE0Shooters[static_cast<std::size_t>(slotB)].end())
                            {
                                coupled = true;
                                break;
                            }
                        }
                    }
                    if (!coupled)
                    {
                        for (const std::int32_t tgt : fireTargets[static_cast<std::size_t>(slotA)])
                        {
                            if (std::ranges::find(fireTargets[static_cast<std::size_t>(slotB)], tgt) !=
                                fireTargets[static_cast<std::size_t>(slotB)].end())
                            {
                                coupled = true;
                                break;
                            }
                        }
                    }
                    if (!coupled)
                    {
                        for (const TilePoint ct : capTiles[static_cast<std::size_t>(slotA)])
                        {
                            if (std::ranges::find(capTiles[static_cast<std::size_t>(slotB)], ct) !=
                                capTiles[static_cast<std::size_t>(slotB)].end())
                            {
                                coupled = true;
                                break;
                            }
                        }
                    }
                    if (!coupled)
                        continue;
                    const int curA = out.bestTeam[static_cast<std::size_t>(slotA)];
                    const int curB = out.bestTeam[static_cast<std::size_t>(slotB)];
                    std::vector<std::vector<int>> pairTrials;
                    std::unordered_set<std::vector<int>, TeamVectorHash> seenPair;
                    for (const int optA : optsA)
                    {
                        if (optA == curA)
                            continue;
                        const TilePoint dA = actA.candidates[static_cast<std::size_t>(optA)].destination;
                        const int occA = occupantSlotAt(dA, slotA);
                        if (occA >= 0 && occA != slotB)
                            continue;
                        for (const int optB : optsB)
                        {
                            if (optB == curB)
                                continue;
                            const TilePoint dB = actB.candidates[static_cast<std::size_t>(optB)].destination;
                            if (dA == dB)
                                continue;
                            const int occB = occupantSlotAt(dB, slotB);
                            if (occB >= 0 && occB != slotA)
                                continue;
                            std::vector<int> trial = out.bestTeam;
                            trial[static_cast<std::size_t>(slotA)] = optA;
                            trial[static_cast<std::size_t>(slotB)] = optB;
                            if (trackLosingTeams && evaluatedLosingTeams.contains(trial))
                                continue;
                            if (!allowedByPrior(trial))
                                continue;
                            if (seenPair.insert(trial).second)
                                pairTrials.push_back(std::move(trial));
                        }
                    }
                    if (pairTrials.empty())
                        continue;
                    bool pairWon = false;
                    runParallelCandidates(
                        pairTrials.size(), out.bestScore,
                        [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                        [&](std::vector<int> & buf, std::size_t vi) {
                            buf = pairTrials[vi];
                        },
                        [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                            ReplyPassEvaluation && econEval) {
                            setBestTeam(trial);
                            out.bestScore = score;
                            setBestEconEval(std::move(econEval));
                            pairWon = true;
                            return true;
                        });
                    if (pairWon)
                    {
                        ++out.pairImprovements;
                        return out.pairImprovements - beforeImp;
                    }
                }
            }
            if (out.pairImprovements == beforeImp && !hitBudgetStop)
                lastCoupledVersion = bestTeamVersion;
            return out.pairImprovements - beforeImp;
        };
        if (out.pairImprovements == 0 && evaluator.evalCount() < maxEvals && work >= replayTariff)
        {
            if (runCoupledPairEscapePass() > 0 && evaluator.evalCount() < maxEvals && work >= replayTariff)
                runCoordinateDescent(false);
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
            const std::vector<int> candidates = shortlistForActor(member, slot, currentOpt);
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

        // Linear K-unit focus-fire wave pass: evaluates cumulative k=2..m lethal & crippling waves, tile swaps, and disjoint multi-target unions.
        const int pairImprovementsBeforeWave = out.pairImprovements;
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
                MilliFunds exposure{0};
                int liveShooters{0};
                int stars{0};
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
                const bool hasDef = local.defense && ki >= 0 && ki < static_cast<int>(local.units.size());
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
                    const MilliFunds candExp = c.source.valuation.valid ? c.source.valuation.continuation.exposure : 0;
                    const int candShooters = teamIndex.countLiveShooters(c);
                    const int candStars = hasDef ? local.defense(ki, c.destination).stars : 0;
                    const WaveAttacker cand{slot, opt, c.destination, cCap, comp->fire.damageSteps, dies,
                                            candOffFactory, candSafe, candExp, candShooters, candStars};
                    auto it = bestOptForTarget.find(c.targetUnitId);
                    if (it == bestOptForTarget.end() ||
                        std::tuple{cand.offFactory, cand.safe, cand.dmgSteps, -cand.counterCap,
                                   cand.exposure, -cand.liveShooters, cand.stars} >
                            std::tuple{it->second.offFactory, it->second.safe,
                                       it->second.dmgSteps, -it->second.counterCap,
                                       it->second.exposure, -it->second.liveShooters, it->second.stars})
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
                std::unordered_set<std::vector<int>, TeamVectorHash> seenWaveTrials;
                using WaveAssignment = std::vector<std::pair<int, int>>;
                std::vector<std::vector<WaveAssignment>> perTargetWaveVariants;
                const auto pushWaveTrial = [&](std::vector<int> && trial) {
                    if ((!trackLosingTeams || !evaluatedLosingTeams.contains(trial)) &&
                        seenWaveTrials.insert(trial).second)
                    {
                        waveTrials.push_back(std::move(trial));
                    }
                };
                const auto isFortifiedRetreatTile = [&](int wKi, TilePoint t) -> bool {
                    if (t == INVALID_TILE)
                        return false;
                    for (const auto & prop : properties)
                    {
                        if (prop.x == t.x && prop.y == t.y)
                            return true;
                    }
                    return local.defense && wKi >= 0 && wKi < static_cast<int>(local.units.size()) &&
                        local.defense(wKi, t).stars >= 2;
                };
                // Also test a companion team keeping fortified origin tiles vacated by wave attackers clear of rear cloggers.
                const auto pushWaveTrialWithCompanion = [&](const std::vector<int> & resolved,
                                                            const WaveAssignment & locked) {
                    std::vector<int> primaryCopy = resolved;
                    pushWaveTrial(std::move(primaryCopy));
                    std::vector<std::pair<TilePoint, MilliFunds>> vacatedFortOrigins;
                    std::vector<std::uint8_t> inLocked(problem.actors().size(), 0);
                    for (const auto & [wSlot, wOpt] : locked)
                    {
                        if (wSlot < 0 || static_cast<std::size_t>(wSlot) >= problem.actors().size())
                            continue;
                        inLocked[static_cast<std::size_t>(wSlot)] = 1;
                        const auto & wAct = problem.actors()[static_cast<std::size_t>(wSlot)];
                        const auto & wCand = wAct.candidates[static_cast<std::size_t>(wOpt)];
                        const int wKi = wAct.knowledgeUnitIndex;
                        if (wCand.destination == wCand.origin || !isFortifiedRetreatTile(wKi, wCand.origin))
                            continue;
                        const MilliFunds wCost = (wKi >= 0 && wKi < static_cast<int>(local.units.size()))
                            ? local.units[static_cast<std::size_t>(wKi)].replacementCost : 0;
                        auto it = std::ranges::find_if(vacatedFortOrigins, [&](const auto & p) { return p.first == wCand.origin; });
                        if (it == vacatedFortOrigins.end())
                            vacatedFortOrigins.emplace_back(wCand.origin, wCost);
                        else if (wCost > it->second)
                            it->second = wCost;
                    }
                    if (vacatedFortOrigins.empty())
                        return;
                    const auto vacatedCostAt = [&](TilePoint t) -> MilliFunds {
                        for (const auto & [vt, vc] : vacatedFortOrigins)
                        {
                            if (vt == t)
                                return vc;
                        }
                        return -1;
                    };
                    std::vector<int> clearedTeam = resolved;
                    bool clearedAny = false;
                    for (const int rSlot : order)
                    {
                        if (inLocked[static_cast<std::size_t>(rSlot)] != 0)
                            continue;
                        const auto & rAct = problem.actors()[static_cast<std::size_t>(rSlot)];
                        if (!unifiedCanChangeSlot(problem, rAct))
                            continue;
                        const int rCurOpt = clearedTeam[static_cast<std::size_t>(rSlot)];
                        if (rCurOpt < 0 || rCurOpt >= static_cast<int>(rAct.candidates.size()))
                            continue;
                        const auto & rCur = rAct.candidates[static_cast<std::size_t>(rCurOpt)];
                        if (isTransportLoadBundle(rCur.source.bundle) || rCur.targetUnitId != NO_UNIT ||
                            rCur.capture.has_value())
                            continue;
                        MilliFunds hitVacCost = vacatedCostAt(rCur.destination);
                        const bool curIsUnload = isMultiOrSingleUnloadBundle(rCur.source.bundle);
                        if (curIsUnload)
                        {
                            forEachUnloadTile(rCur, [&](TilePoint uTile) {
                                hitVacCost = std::max(hitVacCost, vacatedCostAt(uTile));
                            });
                        }
                        if (hitVacCost < 0)
                            continue;
                        const int rKi = rAct.knowledgeUnitIndex;
                        if (rKi < 0 || rKi >= static_cast<int>(local.units.size()))
                            continue;
                        const auto & rp = local.units[static_cast<std::size_t>(rKi)];
                        const auto [rMinR, rMaxR] = evaluator.unitRangePublic(rKi);
                        const bool isRearClogger = rMinR > 1 || !rp.hasNativeWeapon || rp.transportCapacity ||
                            rp.replacementCost < hitVacCost;
                        if (!isRearClogger)
                            continue;
                        const bool hasDefR = local.defense != nullptr;
                        int bestAltOpt = NO_CANDIDATE;
                        auto bestAltKey = std::tuple{-1, -1, -1, std::numeric_limits<int>::min(), -1};
                        const auto tileOccupiedInCleared = [&](TilePoint t) -> bool {
                            for (std::size_t s = 0; s < problem.actors().size(); ++s)
                            {
                                if (static_cast<int>(s) == rSlot)
                                    continue;
                                const auto & oAct = problem.actors()[s];
                                const int oCh = clearedTeam[s];
                                if (oCh < 0 || oCh >= static_cast<int>(oAct.candidates.size()))
                                    continue;
                                const auto & oC = oAct.candidates[static_cast<std::size_t>(oCh)];
                                if (isTransportLoadBundle(oC.source.bundle))
                                    continue;
                                if (oC.destination == t)
                                    return true;
                                if (isMultiOrSingleUnloadBundle(oC.source.bundle))
                                {
                                    bool dropHit = false;
                                    forEachUnloadTile(oC, [&](TilePoint uT) {
                                        if (uT == t)
                                            dropHit = true;
                                    });
                                    if (dropHit)
                                        return true;
                                }
                            }
                            return false;
                        };
                        for (int opt = 0; opt < static_cast<int>(rAct.candidates.size()); ++opt)
                        {
                            if (opt == rCurOpt)
                                continue;
                            const auto & c = rAct.candidates[static_cast<std::size_t>(opt)];
                            if (!c.plannable || isTransportLoadBundle(c.source.bundle) ||
                                isDisallowedNoopCondUnload(rAct, c) ||
                                isDisallowedPartialCapAbandonAt(rAct, c) ||
                                !breakthroughDepsMetBest(rSlot, c))
                                continue;
                            if (vacatedCostAt(c.destination) >= 0 || tileOccupiedInCleared(c.destination))
                                continue;
                            const bool optIsUnload = isMultiOrSingleUnloadBundle(c.source.bundle);
                            if (optIsUnload)
                            {
                                bool unloadBad = false;
                                forEachUnloadTile(c, [&](TilePoint uT) {
                                    if (uT != c.destination && (vacatedCostAt(uT) >= 0 || tileOccupiedInCleared(uT)))
                                        unloadBad = true;
                                });
                                if (unloadBad)
                                    continue;
                            }
                            else if (!c.source.bundle.components.empty())
                            {
                                continue;
                            }
                            const int keepUnload = (curIsUnload && optIsUnload) ? 1 : 0;
                            const int safe = isSafeCand(c) ? 1 : 0;
                            const int offFac = isFriendlyFactoryTile(c.destination) ? 0 : 1;
                            const int eDist = evaluator.enemyPathDistance(rKi, c.destination);
                            const int stars = hasDefR ? local.defense(rKi, c.destination).stars : 0;
                            const auto key = std::tuple{keepUnload, safe, offFac, -eDist, stars};
                            if (bestAltOpt == NO_CANDIDATE || key > bestAltKey)
                            {
                                std::vector<int> checkTeam = clearedTeam;
                                checkTeam[static_cast<std::size_t>(rSlot)] = opt;
                                if (!allowedByPrior(checkTeam))
                                    continue;
                                bestAltOpt = opt;
                                bestAltKey = key;
                            }
                        }
                        if (bestAltOpt != NO_CANDIDATE)
                        {
                            clearedTeam[static_cast<std::size_t>(rSlot)] = bestAltOpt;
                            clearedAny = true;
                        }
                    }
                    if (clearedAny && allowedByPrior(clearedTeam))
                        pushWaveTrial(std::move(clearedTeam));
                };
                for (const auto & tp : targets)
                {
                    const auto & list = attackersByTarget[tp.targetUnitId];
                    trialBuf.assign(baseTeam.begin(), baseTeam.end());
                    std::vector<std::pair<int, int>> lockedWave;
                    std::vector<TilePoint> usedWaveDests;
                    std::int32_t cumulativeDmg = 0;
                    bool targetAlreadyFocused = true;
                    for (const auto & att : list)
                    {
                        const auto & member = problem.actors()[static_cast<std::size_t>(att.slot)];
                        const int kiM = member.knowledgeUnitIndex;
                        const bool hasDefM = local.defense && kiM >= 0 && kiM < static_cast<int>(local.units.size());
                        int pickedOpt = NO_CANDIDATE;
                        std::int32_t pickedDmg = att.dmgSteps;
                        TilePoint pickedDest = INVALID_TILE;
                        bool displacedThisStep = false;
                        std::vector<int> displacedTeam;
                        const auto destInWave = [&](TilePoint d) {
                            return std::ranges::find(usedWaveDests, d) != usedWaveDests.end();
                        };
                        const auto destFreeInBuf = [&](TilePoint d) {
                            for (const auto & other : problem.actors())
                            {
                                const int s = other.canonicalSlot;
                                if (s == att.slot) continue;
                                const auto & oC = other.candidates[static_cast<std::size_t>(trialBuf[static_cast<std::size_t>(s)])];
                                if (!isTransportLoadBundle(oC.source.bundle) && oC.destination == d)
                                    return false;
                            }
                            return true;
                        };
                        const auto slotInWave = [&](int s) {
                            return std::ranges::any_of(lockedWave, [&](const auto & p) { return p.first == s; });
                        };
                        const auto & attCand = member.candidates[static_cast<std::size_t>(att.opt)];
                        if (!destInWave(att.dest) && destFreeInBuf(att.dest) &&
                            !isDisallowedPartialCapAbandonAt(member, attCand))
                        {
                            pickedOpt = att.opt;
                            pickedDest = att.dest;
                        }
                        else
                        {
                            auto bestAltKey = std::tuple{-1, -1, std::int32_t{-1},
                                                         std::numeric_limits<MilliFunds>::min(),
                                                         std::numeric_limits<int>::min(), -1};
                            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                            {
                                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                                if (!c.plannable || c.targetUnitId != tp.targetUnitId ||
                                    destInWave(c.destination) || !destFreeInBuf(c.destination) ||
                                    isDisallowedPartialCapAbandonAt(member, c))
                                    continue;
                                const auto * comp = singleComponentOf(c.source.bundle);
                                if (!comp || comp->kind != ComponentKind::Fire || comp->fire.damageSteps <= 0)
                                    continue;
                                const int offFac = isFriendlyFactoryTile(c.destination) ? 0 : 1;
                                const int safe = isSafeCand(c) ? 1 : 0;
                                const MilliFunds cExp = c.source.valuation.valid ? c.source.valuation.continuation.exposure : 0;
                                const int cShooters = teamIndex.countLiveShooters(c);
                                const int cStars = hasDefM ? local.defense(kiM, c.destination).stars : 0;
                                const auto key = std::tuple{offFac, safe, comp->fire.damageSteps, cExp, -cShooters, cStars};
                                if (key > bestAltKey)
                                {
                                    bestAltKey = key;
                                    pickedOpt = opt;
                                    pickedDmg = comp->fire.damageSteps;
                                    pickedDest = c.destination;
                                }
                            }
                        }
                        // When every firing tile is held by a non-wave mutable ally (e.g. Artillery blocking Mech), displace via augmenting path.
                        if (pickedOpt == NO_CANDIDATE && unifiedCanChangeSlot(problem, member))
                        {
                            int bestOccOpt = NO_CANDIDATE;
                            std::int32_t bestOccDmg = 0;
                            TilePoint bestOccDest = INVALID_TILE;
                            auto bestOccKey = std::tuple{-1, -1, std::int32_t{-1},
                                                         std::numeric_limits<MilliFunds>::min(),
                                                         std::numeric_limits<int>::min(), -1};
                            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                            {
                                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                                if (!c.plannable || c.targetUnitId != tp.targetUnitId ||
                                    destInWave(c.destination) || isDisallowedPartialCapAbandonAt(member, c))
                                    continue;
                                const auto * comp = singleComponentOf(c.source.bundle);
                                if (!comp || comp->kind != ComponentKind::Fire || comp->fire.damageSteps <= 0)
                                    continue;
                                bool blockedByWaveOrFixed = false;
                                for (const auto & other : problem.actors())
                                {
                                    const int s = other.canonicalSlot;
                                    if (s == att.slot) continue;
                                    const auto & oC = other.candidates[static_cast<std::size_t>(trialBuf[static_cast<std::size_t>(s)])];
                                    if (!isTransportLoadBundle(oC.source.bundle) && oC.destination == c.destination)
                                    {
                                        if (slotInWave(s) || !unifiedCanChangeSlot(problem, other))
                                        {
                                            blockedByWaveOrFixed = true;
                                            break;
                                        }
                                    }
                                }
                                if (blockedByWaveOrFixed) continue;
                                const int offFac = isFriendlyFactoryTile(c.destination) ? 0 : 1;
                                const int safe = isSafeCand(c) ? 1 : 0;
                                const MilliFunds cExp = c.source.valuation.valid ? c.source.valuation.continuation.exposure : 0;
                                const int cShooters = teamIndex.countLiveShooters(c);
                                const int cStars = hasDefM ? local.defense(kiM, c.destination).stars : 0;
                                const auto key = std::tuple{offFac, safe, comp->fire.damageSteps, cExp, -cShooters, cStars};
                                if (key > bestOccKey)
                                {
                                    bestOccKey = key;
                                    bestOccOpt = opt;
                                    bestOccDmg = comp->fire.damageSteps;
                                    bestOccDest = c.destination;
                                }
                            }
                            if (bestOccOpt != NO_CANDIDATE)
                            {
                                lockedWave.emplace_back(att.slot, bestOccOpt);
                                if (resolveDisplacementsForLockedTeam(baseTeam, lockedWave, displacedTeam))
                                {
                                    pickedOpt = bestOccOpt;
                                    pickedDmg = bestOccDmg;
                                    pickedDest = bestOccDest;
                                    displacedThisStep = true;
                                }
                                else
                                {
                                    lockedWave.pop_back();
                                }
                            }
                        }
                        if (pickedOpt == NO_CANDIDATE) continue;
                        if (displacedThisStep)
                        {
                            trialBuf = std::move(displacedTeam);
                            targetAlreadyFocused = false;
                        }
                        else
                        {
                            if (trialBuf[static_cast<std::size_t>(att.slot)] != pickedOpt)
                                targetAlreadyFocused = false;
                            trialBuf[static_cast<std::size_t>(att.slot)] = pickedOpt;
                            lockedWave.emplace_back(att.slot, pickedOpt);
                        }
                        usedWaveDests.push_back(pickedDest);
                        cumulativeDmg += pickedDmg;
                        if (lockedWave.size() >= 2 && !targetAlreadyFocused)
                        {
                            pushWaveTrialWithCompanion(trialBuf, lockedWave);
                        }
                        if (cumulativeDmg >= tp.hpSteps)
                            break;
                    }
                    // For all K = lockedWave.size() >= 2 attackers, enumerate distinct legal firing-tile assignments recursively.
                    if (lockedWave.size() >= 2)
                    {
                        const std::size_t kCount = lockedWave.size();
                        struct AttackerTileOpt
                        {
                            TilePoint dest{INVALID_TILE};
                            std::int32_t dmgSteps{0};
                            int opt{NO_CANDIDATE};
                            MilliFunds exp{0};
                            int shooters{0};
                            int stars{0};
                        };
                        std::vector<std::vector<AttackerTileOpt>> tilesByMember(kCount);
                        std::vector<MilliFunds> costByMember(kCount, 0);
                        std::vector<std::int32_t> maxDmgByMember(kCount, 0);
                        for (std::size_t m = 0; m < kCount; ++m)
                        {
                            const int sM = lockedWave[m].first;
                            const auto & actM = problem.actors()[static_cast<std::size_t>(sM)];
                            const int kiM = actM.knowledgeUnitIndex;
                            const bool hasDefM = local.defense && kiM >= 0 && kiM < static_cast<int>(local.units.size());
                            costByMember[m] = (kiM >= 0 && kiM < static_cast<int>(local.units.size()))
                                ? local.units[static_cast<std::size_t>(kiM)].replacementCost : 0;
                            auto & perTile = tilesByMember[m];
                            for (int opt = 0; opt < static_cast<int>(actM.candidates.size()); ++opt)
                            {
                                const auto & c = actM.candidates[static_cast<std::size_t>(opt)];
                                if (!c.plannable || c.targetUnitId != tp.targetUnitId ||
                                    isDisallowedPartialCapAbandonAt(actM, c))
                                    continue;
                                const auto * comp = singleComponentOf(c.source.bundle);
                                if (!comp || comp->kind != ComponentKind::Fire || comp->fire.damageSteps <= 0)
                                    continue;
                                const MilliFunds cExp = c.source.valuation.valid ? c.source.valuation.continuation.exposure : 0;
                                const int cSh = teamIndex.countLiveShooters(c);
                                const int cSt = hasDefM ? local.defense(kiM, c.destination).stars : 0;
                                auto it = std::ranges::find_if(perTile, [&](const AttackerTileOpt & e) {
                                    return e.dest == c.destination;
                                });
                                if (it == perTile.end())
                                {
                                    perTile.push_back({c.destination, comp->fire.damageSteps, opt, cExp, cSh, cSt});
                                }
                                else if (std::tuple{comp->fire.damageSteps, cExp, -cSh, cSt} >
                                         std::tuple{it->dmgSteps, it->exp, -it->shooters, it->stars})
                                {
                                    *it = {c.destination, comp->fire.damageSteps, opt, cExp, cSh, cSt};
                                }
                                if (comp->fire.damageSteps > maxDmgByMember[m])
                                    maxDmgByMember[m] = comp->fire.damageSteps;
                            }
                            std::stable_sort(perTile.begin(), perTile.end(),
                                             [](const AttackerTileOpt & a, const AttackerTileOpt & b) {
                                                 return std::tuple{a.dmgSteps, a.exp, -a.shooters, a.stars} >
                                                        std::tuple{b.dmgSteps, b.exp, -b.shooters, b.stars};
                                             });
                        }
                        std::vector<std::int32_t> suffixMaxDmg(kCount + 1, 0);
                        for (std::size_t m = kCount; m > 0; --m)
                            suffixMaxDmg[m - 1] = suffixMaxDmg[m] + maxDmgByMember[m - 1];
                        const std::int32_t minReqDmg = cumulativeDmg >= tp.hpSteps ? tp.hpSteps : cumulativeDmg;
                        const std::size_t remBudgetTrials = static_cast<std::size_t>(std::max<std::int64_t>(
                            0, std::min<std::int64_t>(
                                   static_cast<std::int64_t>(maxEvals) - static_cast<std::int64_t>(evaluator.evalCount()),
                                   work / std::max<std::int64_t>(1, replayTariff))));
                        struct WaveTileVariant
                        {
                            std::int32_t dmgSum{0};
                            MilliFunds expSum{0};
                            int heavyInnerAlign{0};
                            int starsSum{0};
                            WaveAssignment assignment;
                        };
                        std::vector<WaveTileVariant> enumeratedVariants;
                        WaveAssignment curAssign;
                        curAssign.reserve(kCount);
                        std::vector<TilePoint> curDests;
                        curDests.reserve(kCount);
                        std::vector<int> curShooters;
                        curShooters.reserve(kCount);
                        std::vector<int> curStars;
                        curStars.reserve(kCount);
                        std::size_t visitedTileNodes = 0;
                        const auto enumWaveTiles = [&](auto & self, std::size_t idx, std::int32_t dmgSum,
                                                       MilliFunds expSum, int starsSum) -> void {
                            if (++visitedTileNodes > remBudgetTrials || enumeratedVariants.size() >= remBudgetTrials)
                                return;
                            if (dmgSum + suffixMaxDmg[idx] < minReqDmg)
                                return;
                            if (idx == kCount)
                            {
                                int heavyInner = 0;
                                for (std::size_t a = 0; a < kCount; ++a)
                                {
                                    for (std::size_t b = a + 1; b < kCount; ++b)
                                    {
                                        if (costByMember[a] > costByMember[b])
                                        {
                                            if (curShooters[a] > curShooters[b] ||
                                                (curShooters[a] == curShooters[b] && curStars[a] >= curStars[b]))
                                                ++heavyInner;
                                        }
                                        else if (costByMember[b] > costByMember[a])
                                        {
                                            if (curShooters[b] > curShooters[a] ||
                                                (curShooters[b] == curShooters[a] && curStars[b] >= curStars[a]))
                                                ++heavyInner;
                                        }
                                    }
                                }
                                enumeratedVariants.push_back({dmgSum, expSum, heavyInner, starsSum, curAssign});
                                return;
                            }
                            const int sM = lockedWave[idx].first;
                            for (const auto & e : tilesByMember[idx])
                            {
                                if (visitedTileNodes >= remBudgetTrials || enumeratedVariants.size() >= remBudgetTrials)
                                    break;
                                if (tileInVec(curDests, e.dest))
                                    continue;
                                curAssign.emplace_back(sM, e.opt);
                                curDests.push_back(e.dest);
                                curShooters.push_back(e.shooters);
                                curStars.push_back(e.stars);
                                self(self, idx + 1, dmgSum + e.dmgSteps, expSum + e.exp, starsSum + e.stars);
                                curStars.pop_back();
                                curShooters.pop_back();
                                curDests.pop_back();
                                curAssign.pop_back();
                            }
                        };
                        enumWaveTiles(enumWaveTiles, 0, 0, 0, 0);
                        std::stable_sort(enumeratedVariants.begin(), enumeratedVariants.end(),
                                         [](const WaveTileVariant & a, const WaveTileVariant & b) {
                                             return std::tuple{a.dmgSum, a.expSum, a.heavyInnerAlign, a.starsSum} >
                                                    std::tuple{b.dmgSum, b.expSum, b.heavyInnerAlign, b.starsSum};
                                         });
                        struct KeptVariantMeta
                        {
                            std::vector<std::pair<std::int32_t, std::int32_t>> sortedDests;
                            std::int32_t dmgSum{0};
                            MilliFunds expSum{0};
                            int heavyInnerAlign{0};
                            int starsSum{0};
                        };
                        std::vector<KeptVariantMeta> keptMeta;
                        std::vector<WaveAssignment> targetVariants;
                        for (auto & ev : enumeratedVariants)
                        {
                            std::vector<std::pair<std::int32_t, std::int32_t>> destKey;
                            destKey.reserve(ev.assignment.size());
                            for (const auto & [ws, wopt] : ev.assignment)
                            {
                                const TilePoint wd = problem.actors()[static_cast<std::size_t>(ws)]
                                    .candidates[static_cast<std::size_t>(wopt)].destination;
                                destKey.emplace_back(wd.x, wd.y);
                            }
                            std::sort(destKey.begin(), destKey.end());
                            const bool dominated = std::ranges::any_of(keptMeta, [&](const KeptVariantMeta & km) {
                                return km.sortedDests == destKey &&
                                    km.dmgSum >= ev.dmgSum && km.expSum >= ev.expSum &&
                                    km.heavyInnerAlign >= ev.heavyInnerAlign && km.starsSum >= ev.starsSum;
                            });
                            if (dominated)
                                continue;
                            keptMeta.push_back({std::move(destKey), ev.dmgSum, ev.expSum, ev.heavyInnerAlign, ev.starsSum});
                            std::vector<int> resolvedWave;
                            if (resolveDisplacementsForLockedTeam(baseTeam, ev.assignment, resolvedWave))
                                pushWaveTrialWithCompanion(resolvedWave, ev.assignment);
                            targetVariants.push_back(std::move(ev.assignment));
                        }
                        if (targetVariants.empty())
                            targetVariants.push_back(lockedWave);
                        perTargetWaveVariants.push_back(std::move(targetVariants));
                    }
                }
                // Layered iterative-deepening disjoint M-target (M = 2..N) unions bounded strictly by live eval/work budget.
                if (perTargetWaveVariants.size() >= 2)
                {
                    const std::size_t remUnionBudget = static_cast<std::size_t>(std::max<std::int64_t>(
                        0, std::min<std::int64_t>(
                               static_cast<std::int64_t>(maxEvals) - static_cast<std::int64_t>(evaluator.evalCount()),
                               work / std::max<std::int64_t>(1, replayTariff))));
                    std::size_t unionNodes = 0;
                    WaveAssignment curUnion;
                    std::vector<std::uint8_t> usedUnionSlots(problem.actors().size(), 0);
                    std::vector<TilePoint> usedUnionDests;
                    for (std::size_t targetDepth = 2;
                         targetDepth <= perTargetWaveVariants.size() &&
                         unionNodes < remUnionBudget && waveTrials.size() < remUnionBudget;
                         ++targetDepth)
                    {
                        bool anyAtDepth = false;
                        const auto enumDepth = [&](auto & self, std::size_t startTarget,
                                                   std::size_t mergedCount) -> void {
                            if (++unionNodes > remUnionBudget || waveTrials.size() >= remUnionBudget)
                                return;
                            if (mergedCount == targetDepth)
                            {
                                anyAtDepth = true;
                                std::vector<int> resolvedUnion;
                                if (resolveDisplacementsForLockedTeam(baseTeam, curUnion, resolvedUnion))
                                    pushWaveTrialWithCompanion(resolvedUnion, curUnion);
                                return;
                            }
                            const std::size_t needMore = targetDepth - mergedCount;
                            for (std::size_t ti = startTarget;
                                 ti + needMore <= perTargetWaveVariants.size(); ++ti)
                            {
                                if (unionNodes >= remUnionBudget || waveTrials.size() >= remUnionBudget)
                                    break;
                                for (const auto & v : perTargetWaveVariants[ti])
                                {
                                    if (unionNodes >= remUnionBudget || waveTrials.size() >= remUnionBudget)
                                        break;
                                    bool disjoint = true;
                                    for (const auto & [s, opt] : v)
                                    {
                                        if (usedUnionSlots[static_cast<std::size_t>(s)] != 0)
                                        {
                                            disjoint = false;
                                            break;
                                        }
                                        const TilePoint d = problem.actors()[static_cast<std::size_t>(s)]
                                            .candidates[static_cast<std::size_t>(opt)].destination;
                                        if (tileInVec(usedUnionDests, d))
                                        {
                                            disjoint = false;
                                            break;
                                        }
                                    }
                                    if (!disjoint)
                                        continue;
                                    const std::size_t prevUnionSize = curUnion.size();
                                    const std::size_t prevDestSize = usedUnionDests.size();
                                    for (const auto & [s, opt] : v)
                                    {
                                        usedUnionSlots[static_cast<std::size_t>(s)] = 1;
                                        usedUnionDests.push_back(problem.actors()[static_cast<std::size_t>(s)]
                                            .candidates[static_cast<std::size_t>(opt)].destination);
                                        curUnion.emplace_back(s, opt);
                                    }
                                    self(self, ti + 1, mergedCount + 1);
                                    for (std::size_t ui = prevUnionSize; ui < curUnion.size(); ++ui)
                                        usedUnionSlots[static_cast<std::size_t>(curUnion[ui].first)] = 0;
                                    curUnion.resize(prevUnionSize);
                                    usedUnionDests.resize(prevDestSize);
                                }
                            }
                        };
                        enumDepth(enumDepth, 0, 0);
                        if (!anyAtDepth)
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
        // Re-run transport chain pass and rear indirect/transport sweep when focus-fire waves reshaped the front.
        if (out.pairImprovements > pairImprovementsBeforeWave)
        {
            runTransportChainPass();
            for (const int slot : order)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                    break;
                const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
                if (!unifiedCanChangeSlot(problem, member))
                    continue;
                const int currentOpt = out.bestTeam[static_cast<std::size_t>(slot)];
                if (currentOpt < 0 || currentOpt >= static_cast<int>(member.candidates.size()))
                    continue;
                const auto & curCand = member.candidates[static_cast<std::size_t>(currentOpt)];
                if (curCand.targetUnitId != NO_UNIT || curCand.capture.has_value())
                    continue;
                const int ki = member.knowledgeUnitIndex;
                if (ki < 0 || ki >= static_cast<int>(local.units.size()))
                    continue;
                const auto & up = local.units[static_cast<std::size_t>(ki)];
                const auto [uMinR, uMaxR] = evaluator.unitRangePublic(ki);
                (void)uMaxR;
                if (uMinR <= 1 && up.hasNativeWeapon && !up.transportCapacity)
                    continue;
                const std::vector<int> candidates = shortlistForActor(member, slot, currentOpt);
                std::vector<int> rearOpts;
                rearOpts.reserve(candidates.size());
                for (const int opt : candidates)
                {
                    if (opt != currentOpt)
                        rearOpts.push_back(opt);
                }
                int chosenOpt = currentOpt;
                runParallelCandidates(
                    rearOpts.size(), out.bestScore,
                    [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                    [&](std::vector<int> & buf, std::size_t ri) {
                        buf[static_cast<std::size_t>(slot)] = rearOpts[ri];
                    },
                    [&](std::size_t ri, const std::vector<int> &, const UnifiedTeamScore & score,
                        ReplyPassEvaluation && econEval) {
                        out.bestScore = score;
                        chosenOpt = rearOpts[ri];
                        setBestEconEval(std::move(econEval));
                        return true;
                    });
                if (chosenOpt != currentOpt)
                    setBestTeamSlot(slot, chosenOpt);
            }
        }

        // General B-blocker, K-killer, D-displacement post-kill breakthrough & wallbreak solver (zero arbitrary caps).
        if (evaluator.evalCount() < maxEvals && work >= replayTariff)
        {
            const auto canonicalBlockerSet = [](std::span<const std::int32_t> rawIds) {
                std::vector<std::int32_t> ids(rawIds.begin(), rawIds.end());
                std::sort(ids.begin(), ids.end());
                ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
                return ids;
            };
            const auto teamKillsAllBlockers = [&](const std::vector<int> & teamVec, int skipMoverSlot,
                                                  const std::vector<std::int32_t> & blockerSet,
                                                  const std::vector<std::int32_t> & reqHps) -> bool {
                std::vector<std::int32_t> dmg(blockerSet.size(), 0);
                for (std::size_t s = 0; s < problem.actors().size(); ++s)
                {
                    if (static_cast<int>(s) == skipMoverSlot)
                        continue;
                    const auto & act = problem.actors()[s];
                    const int ch = teamVec[s];
                    if (ch < 0 || ch >= static_cast<int>(act.candidates.size()))
                        continue;
                    const auto & c = act.candidates[static_cast<std::size_t>(ch)];
                    if (!c.requiredKilledEnemyIds.empty())
                        continue;
                    const auto * comp = singleComponentOf(c.source.bundle);
                    if (!comp || comp->kind != ComponentKind::Fire || comp->fire.damageSteps <= 0)
                        continue;
                    for (std::size_t b = 0; b < blockerSet.size(); ++b)
                    {
                        if (c.targetUnitId == blockerSet[b])
                        {
                            dmg[b] += comp->fire.damageSteps;
                            break;
                        }
                    }
                }
                for (std::size_t b = 0; b < blockerSet.size(); ++b)
                {
                    if (dmg[b] < reqHps[b])
                        return false;
                }
                return true;
            };

            const auto breakthroughPriority = [&](const MasterCandidate & c) -> int {
                if (c.capture.has_value() || isEnemyFactoryTile(c.destination))
                    return 2;
                return c.targetUnitId != NO_UNIT ? 1 : 0;
            };

            // Case A: movers whose required kills are already satisfied by out.bestTeam (including ally displacement).
            for (const int slot : order)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
                std::vector<int> readyOpts;
                for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                {
                    const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                    if (!c.plannable || c.requiredKilledEnemyIds.empty() ||
                        isDisallowedPartialCapAbandonAt(member, c) ||
                        !breakthroughDepsMetBest(slot, c))
                        continue;
                    readyOpts.push_back(opt);
                }
                if (readyOpts.empty()) continue;
                std::stable_sort(readyOpts.begin(), readyOpts.end(), [&](int a, int b) {
                    const auto & ca = member.candidates[static_cast<std::size_t>(a)];
                    const auto & cb = member.candidates[static_cast<std::size_t>(b)];
                    const int pa = breakthroughPriority(ca);
                    const int pb = breakthroughPriority(cb);
                    if (pa != pb) return pa > pb;
                    return ca.immediateValue.economicValue > cb.immediateValue.economicValue;
                });
                std::vector<std::vector<int>> readyTrials;
                std::unordered_set<std::vector<int>, TeamVectorHash> seenReady;
                for (const int opt : readyOpts)
                {
                    const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                    const std::vector<std::int32_t> bSet = canonicalBlockerSet(c.requiredKilledEnemyIds);
                    std::vector<std::int32_t> reqHps(bSet.size(), 0);
                    for (std::size_t b = 0; b < bSet.size(); ++b)
                        reqHps[b] = targetHpStepsFor(bSet[b]);
                    std::vector<int> resolvedTeam;
                    const std::array<std::pair<int, int>, 1> lockedOne{{{slot, opt}}};
                    if (!teamIndex.destinationTaken(out.bestTeam, slot, c.destination))
                    {
                        resolvedTeam = out.bestTeam;
                        resolvedTeam[static_cast<std::size_t>(slot)] = opt;
                        if (!allowedByPrior(resolvedTeam))
                            continue;
                    }
                    else if (!resolveDisplacementsForLockedTeam(out.bestTeam, lockedOne, resolvedTeam) ||
                             !teamKillsAllBlockers(resolvedTeam, slot, bSet, reqHps))
                    {
                        continue;
                    }
                    if ((!trackLosingTeams || !evaluatedLosingTeams.contains(resolvedTeam)) &&
                        seenReady.insert(resolvedTeam).second)
                    {
                        readyTrials.push_back(std::move(resolvedTeam));
                    }
                }
                runParallelCandidates(
                    readyTrials.size(), out.bestScore,
                    [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                    [&](std::vector<int> & buf, std::size_t bi) {
                        buf = readyTrials[bi];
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

            // Case B: general B >= 1 blockers, K = 1..actorCount killers, D >= 0 ally displacements with exact B&B.
            std::vector<std::vector<std::int32_t>> pendingBlockerSets;
            for (const int slot : order)
            {
                const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
                for (const auto & c : member.candidates)
                {
                    if (!c.plannable || c.requiredKilledEnemyIds.empty()) continue;
                    const std::vector<std::int32_t> bSet = canonicalBlockerSet(c.requiredKilledEnemyIds);
                    const bool anyUnkilled = std::ranges::any_of(bSet, [&](std::int32_t reqId) {
                        return teamIndex.totalDmgOn(reqId) < targetHpStepsFor(reqId);
                    });
                    if (!anyUnkilled) continue;
                    if (std::ranges::find(pendingBlockerSets, bSet) == pendingBlockerSets.end())
                        pendingBlockerSets.push_back(bSet);
                }
            }
            static constexpr std::size_t WALLBREAK_BATCH_STRIDE = static_cast<std::size_t>(UNIFIED_HARD_MAX_THREADS);
            for (const auto & blockerSet : pendingBlockerSets)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                const std::size_t blockerCount = blockerSet.size();
                std::vector<std::int32_t> reqHps(blockerCount, 0);
                bool anyStillUnkilled = false;
                for (std::size_t b = 0; b < blockerCount; ++b)
                {
                    reqHps[b] = targetHpStepsFor(blockerSet[b]);
                    if (teamIndex.totalDmgOn(blockerSet[b]) < reqHps[b])
                        anyStillUnkilled = true;
                }
                if (!anyStillUnkilled) continue;

                struct BreakMover { int slot{0}; int opt{NO_CANDIDATE}; int prio{0}; MilliFunds val{0}; };
                std::vector<BreakMover> movers;
                for (const int slot : order)
                {
                    const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
                    int bestFacOpt = NO_CANDIDATE;
                    int bestFacSub = -1;
                    MilliFunds bestFacVal = std::numeric_limits<MilliFunds>::min();
                    int bestOtherOpt = NO_CANDIDATE;
                    int bestOtherPrio = -1;
                    MilliFunds bestOtherVal = std::numeric_limits<MilliFunds>::min();
                    for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                    {
                        const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                        if (!c.plannable || c.requiredKilledEnemyIds.empty() ||
                            isDisallowedPartialCapAbandonAt(member, c) ||
                            canonicalBlockerSet(c.requiredKilledEnemyIds) != blockerSet)
                            continue;
                        const int occ = occupantSlotAt(c.destination, slot);
                        if (occ >= 0 && !unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(occ)]))
                            continue;
                        if (isEnemyFactoryTile(c.destination))
                        {
                            const int sub = c.capture.has_value() ? 2 : (c.targetUnitId != NO_UNIT ? 1 : 0);
                            if (bestFacOpt == NO_CANDIDATE ||
                                std::tuple{sub, c.immediateValue.economicValue} > std::tuple{bestFacSub, bestFacVal})
                            {
                                bestFacOpt = opt;
                                bestFacSub = sub;
                                bestFacVal = c.immediateValue.economicValue;
                            }
                        }
                        else
                        {
                            const int prio = breakthroughPriority(c);
                            if (bestOtherOpt == NO_CANDIDATE || std::tuple{prio, c.immediateValue.economicValue} >
                                std::tuple{bestOtherPrio, bestOtherVal})
                            {
                                bestOtherOpt = opt;
                                bestOtherPrio = prio;
                                bestOtherVal = c.immediateValue.economicValue;
                            }
                        }
                    }
                    // Retain both enemy-factory base-lock and combat/capture breakthrough so fire never shadows base-lock.
                    if (bestFacOpt != NO_CANDIDATE)
                        movers.push_back({slot, bestFacOpt, 2, bestFacVal});
                    if (bestOtherOpt != NO_CANDIDATE)
                        movers.push_back({slot, bestOtherOpt, bestOtherPrio, bestOtherVal});
                }
                if (movers.empty()) continue;
                std::stable_sort(movers.begin(), movers.end(), [](const BreakMover & a, const BreakMover & b) {
                    return std::tuple{a.prio, a.val} > std::tuple{b.prio, b.val};
                });

                for (const BreakMover & bm : movers)
                {
                    if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                    const auto & breakCand = problem.actors()[static_cast<std::size_t>(bm.slot)].candidates[static_cast<std::size_t>(bm.opt)];
                    struct KillerFireOpt
                    {
                        int opt{NO_CANDIDATE};
                        std::size_t blockerIdx{0};
                        std::int32_t dmgSteps{0};
                        std::int32_t netGain{0};
                        TilePoint dest{INVALID_TILE};
                        int offFactory{0};
                        int safe{0};
                    };
                    struct KillerPoolEntry
                    {
                        int slot{0};
                        std::vector<std::int32_t> prevOn;
                        std::vector<std::int32_t> maxGainPerBlocker;
                        std::int32_t bestGain{0};
                        std::vector<KillerFireOpt> opts;
                    };
                    std::vector<std::int32_t> baseDmg(blockerCount, 0);
                    for (std::size_t b = 0; b < blockerCount; ++b)
                        baseDmg[b] = teamIndex.totalDmgOn(blockerSet[b], bm.slot);

                    std::vector<KillerPoolEntry> pool;
                    for (const int attSlot : order)
                    {
                        if (attSlot == bm.slot) continue;
                        const auto & attMember = problem.actors()[static_cast<std::size_t>(attSlot)];
                        if (!unifiedCanChangeSlot(problem, attMember)) continue;
                        const int curOpt = out.bestTeam[static_cast<std::size_t>(attSlot)];
                        std::vector<std::int32_t> prevOn(blockerCount, 0);
                        if (curOpt >= 0 && curOpt < static_cast<int>(attMember.candidates.size()))
                        {
                            const auto & curC = attMember.candidates[static_cast<std::size_t>(curOpt)];
                            if (curC.capture.has_value()) continue;
                            if (const auto * comp = singleComponentOf(curC.source.bundle);
                                comp && comp->kind == ComponentKind::Fire)
                            {
                                for (std::size_t b = 0; b < blockerCount; ++b)
                                {
                                    if (curC.targetUnitId == blockerSet[b])
                                    {
                                        prevOn[b] = comp->fire.damageSteps;
                                        break;
                                    }
                                }
                            }
                        }
                        // Keep best firing option per (blockerIdx, destTile) across all reachable firing positions.
                        std::map<std::tuple<std::size_t, std::int32_t, std::int32_t>, KillerFireOpt> byBlockerDest;
                        for (int opt = 0; opt < static_cast<int>(attMember.candidates.size()); ++opt)
                        {
                            if (opt == curOpt) continue;
                            const auto & c = attMember.candidates[static_cast<std::size_t>(opt)];
                            if (!c.plannable || !c.requiredKilledEnemyIds.empty() ||
                                isDisallowedPartialCapAbandonAt(attMember, c))
                                continue;
                            if (c.destination == breakCand.destination)
                                continue;
                            std::size_t bIdx = blockerCount;
                            for (std::size_t b = 0; b < blockerCount; ++b)
                            {
                                if (c.targetUnitId == blockerSet[b])
                                {
                                    bIdx = b;
                                    break;
                                }
                            }
                            if (bIdx == blockerCount) continue;
                            const auto * comp = singleComponentOf(c.source.bundle);
                            if (!comp || comp->kind != ComponentKind::Fire || comp->fire.damageSteps <= prevOn[bIdx])
                                continue;
                            const int offFac = isFriendlyFactoryTile(c.destination) ? 0 : 1;
                            const int safe = isSafeCand(c) ? 1 : 0;
                            const std::int32_t gain = comp->fire.damageSteps - prevOn[bIdx];
                            const KillerFireOpt kfo{opt, bIdx, comp->fire.damageSteps, gain, c.destination, offFac, safe};
                            const auto dKey = std::tuple{bIdx, c.destination.x, c.destination.y};
                            auto it = byBlockerDest.find(dKey);
                            if (it == byBlockerDest.end() ||
                                std::tuple{kfo.netGain, kfo.offFactory, kfo.safe} >
                                    std::tuple{it->second.netGain, it->second.offFactory, it->second.safe})
                            {
                                byBlockerDest[dKey] = kfo;
                            }
                        }
                        if (byBlockerDest.empty()) continue;
                        KillerPoolEntry entry;
                        entry.slot = attSlot;
                        entry.prevOn = std::move(prevOn);
                        entry.maxGainPerBlocker.assign(blockerCount, 0);
                        for (const auto & [_, kfo] : byBlockerDest)
                        {
                            entry.opts.push_back(kfo);
                            entry.maxGainPerBlocker[kfo.blockerIdx] =
                                std::max(entry.maxGainPerBlocker[kfo.blockerIdx], kfo.netGain);
                            entry.bestGain = std::max(entry.bestGain, kfo.netGain);
                        }
                        std::stable_sort(entry.opts.begin(), entry.opts.end(), [](const KillerFireOpt & a, const KillerFireOpt & b) {
                            return std::tuple{a.netGain, a.offFactory, a.safe} >
                                   std::tuple{b.netGain, b.offFactory, b.safe};
                        });
                        if (entry.bestGain > 0)
                            pool.push_back(std::move(entry));
                    }
                    if (pool.empty()) continue;
                    std::stable_sort(pool.begin(), pool.end(), [](const KillerPoolEntry & a, const KillerPoolEntry & b) {
                        return a.bestGain > b.bestGain;
                    });

                    // Precompute exact suffix gain sums and per-blocker sorted gain lists for tight branch-and-bound.
                    std::vector<std::vector<std::int32_t>> suffixTotalGain(
                        pool.size() + 1, std::vector<std::int32_t>(blockerCount, 0));
                    for (std::size_t idx = pool.size(); idx-- > 0;)
                    {
                        for (std::size_t b = 0; b < blockerCount; ++b)
                            suffixTotalGain[idx][b] = suffixTotalGain[idx + 1][b] + pool[idx].maxGainPerBlocker[b];
                    }
                    std::vector<std::vector<std::pair<std::int32_t, std::size_t>>> gainsByBlocker(blockerCount);
                    for (std::size_t b = 0; b < blockerCount; ++b)
                    {
                        gainsByBlocker[b].reserve(pool.size());
                        for (std::size_t idx = 0; idx < pool.size(); ++idx)
                        {
                            if (pool[idx].maxGainPerBlocker[b] > 0)
                                gainsByBlocker[b].emplace_back(pool[idx].maxGainPerBlocker[b], idx);
                        }
                        std::stable_sort(gainsByBlocker[b].begin(), gainsByBlocker[b].end(),
                                         [](const auto & a, const auto & bPair) { return a.first > bPair.first; });
                    }

                    std::vector<std::pair<int, int>> chosen;
                    std::vector<TilePoint> usedDests;
                    usedDests.push_back(breakCand.destination);
                    std::vector<std::vector<int>> pendingBatch;
                    pendingBatch.reserve(WALLBREAK_BATCH_STRIDE);
                    std::unordered_set<std::vector<int>, TeamVectorHash> seenWallbreak;
                    bool improvedThisMover = false;

                    const auto flushWallbreakBatch = [&]() {
                        if (pendingBatch.empty() || improvedThisMover ||
                            evaluator.evalCount() >= maxEvals || work < replayTariff)
                        {
                            pendingBatch.clear();
                            return;
                        }
                        runParallelCandidates(
                            pendingBatch.size(), out.bestScore,
                            [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                            [&](std::vector<int> & buf, std::size_t ci) {
                                buf = pendingBatch[ci];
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
                        pendingBatch.clear();
                    };

                    const auto dfsKillers = [&](auto & self, std::size_t startIdx,
                                                const std::vector<std::int32_t> & curDmg,
                                                std::size_t maxKillers) -> void {
                        if (improvedThisMover || evaluator.evalCount() >= maxEvals || work < replayTariff)
                            return;
                        bool allKilled = true;
                        for (std::size_t b = 0; b < blockerCount; ++b)
                        {
                            if (curDmg[b] < reqHps[b])
                            {
                                allKilled = false;
                                break;
                            }
                        }
                        if (allKilled)
                        {
                            std::vector<std::pair<int, int>> lockedMoves;
                            lockedMoves.reserve(chosen.size() + 1);
                            lockedMoves.emplace_back(bm.slot, bm.opt);
                            for (const auto & p : chosen)
                                lockedMoves.push_back(p);
                            std::vector<int> resolvedTeam;
                            if (resolveDisplacementsForLockedTeam(out.bestTeam, lockedMoves, resolvedTeam) &&
                                teamKillsAllBlockers(resolvedTeam, bm.slot, blockerSet, reqHps) &&
                                (!trackLosingTeams || !evaluatedLosingTeams.contains(resolvedTeam)) &&
                                seenWallbreak.insert(resolvedTeam).second)
                            {
                                pendingBatch.push_back(std::move(resolvedTeam));
                                if (pendingBatch.size() >= WALLBREAK_BATCH_STRIDE)
                                    flushWallbreakBatch();
                            }
                            return;
                        }
                        if (chosen.size() >= maxKillers || startIdx >= pool.size())
                            return;
                        const std::size_t slotsLeft = maxKillers - chosen.size();
                        for (std::size_t b = 0; b < blockerCount; ++b)
                        {
                            if (curDmg[b] >= reqHps[b])
                                continue;
                            if (curDmg[b] + suffixTotalGain[startIdx][b] < reqHps[b])
                                return;
                            std::int32_t topAdd = 0;
                            std::size_t pickedCnt = 0;
                            for (const auto & [gVal, pIdx] : gainsByBlocker[b])
                            {
                                if (pIdx < startIdx) continue;
                                topAdd += gVal;
                                if (++pickedCnt >= slotsLeft) break;
                            }
                            if (curDmg[b] + topAdd < reqHps[b])
                                return;
                        }
                        std::vector<std::int32_t> nextDmg(blockerCount, 0);
                        for (std::size_t idx = startIdx; idx < pool.size(); ++idx)
                        {
                            if (improvedThisMover || evaluator.evalCount() >= maxEvals || work < replayTariff)
                                return;
                            const auto & entry = pool[idx];
                            bool helpsAnyUnkilled = false;
                            for (std::size_t b = 0; b < blockerCount; ++b)
                            {
                                if (curDmg[b] < reqHps[b] && entry.maxGainPerBlocker[b] > 0)
                                {
                                    helpsAnyUnkilled = true;
                                    break;
                                }
                            }
                            if (!helpsAnyUnkilled) continue;
                            for (const auto & kfo : entry.opts)
                            {
                                if (curDmg[kfo.blockerIdx] >= reqHps[kfo.blockerIdx])
                                    continue;
                                if (std::ranges::find(usedDests, kfo.dest) != usedDests.end())
                                    continue;
                                for (std::size_t b = 0; b < blockerCount; ++b)
                                    nextDmg[b] = curDmg[b] - entry.prevOn[b];
                                nextDmg[kfo.blockerIdx] += kfo.dmgSteps;
                                chosen.emplace_back(entry.slot, kfo.opt);
                                usedDests.push_back(kfo.dest);
                                self(self, idx + 1, nextDmg, maxKillers);
                                usedDests.pop_back();
                                chosen.pop_back();
                                if (improvedThisMover || evaluator.evalCount() >= maxEvals || work < replayTariff)
                                    return;
                            }
                        }
                    };
                    for (std::size_t kCount = 1;
                         kCount <= pool.size() && !improvedThisMover &&
                         evaluator.evalCount() < maxEvals && work >= replayTariff;
                         ++kCount)
                    {
                        dfsKillers(dfsKillers, 0, baseDmg, kCount);
                        flushWallbreakBatch();
                    }
                    if (improvedThisMover)
                        break;
                }
            }

            // Case C: general wallbreak killer <-> breach-follower role-swap (arbitrary B >= 1 blockers & killer count).
            for (const int slotF : order)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff) break;
                const auto & actorF = problem.actors()[static_cast<std::size_t>(slotF)];
                const int curOptF = out.bestTeam[static_cast<std::size_t>(slotF)];
                const auto & candF = actorF.candidates[static_cast<std::size_t>(curOptF)];
                if (candF.requiredKilledEnemyIds.empty()) continue;
                const std::vector<std::int32_t> sortedReqF = canonicalBlockerSet(candF.requiredKilledEnemyIds);
                std::vector<std::int32_t> reqHpsF(sortedReqF.size(), 0);
                for (std::size_t b = 0; b < sortedReqF.size(); ++b)
                    reqHpsF[b] = targetHpStepsFor(sortedReqF[b]);
                bool swappedF = false;
                for (const std::int32_t reqId : sortedReqF)
                {
                    if (swappedF || evaluator.evalCount() >= maxEvals || work < replayTariff) break;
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
                            if (!cK.plannable || cK.requiredKilledEnemyIds.empty() ||
                                isDisallowedPartialCapAbandonAt(actorK, cK) ||
                                canonicalBlockerSet(cK.requiredKilledEnemyIds) != sortedReqF)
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
                        auto bestKeyF = std::tuple{-1, -1, -1, std::int32_t{-1}, std::numeric_limits<MilliFunds>::min()};
                        for (int optF = 0; optF < static_cast<int>(actorF.candidates.size()); ++optF)
                        {
                            const auto & cF = actorF.candidates[static_cast<std::size_t>(optF)];
                            if (!cF.plannable || cF.targetUnitId != reqId || !cF.requiredKilledEnemyIds.empty() ||
                                isDisallowedPartialCapAbandonAt(actorF, cF))
                                continue;
                            if (cF.destination == candF.destination)
                                continue;
                            const bool onKDest = cF.destination == candK.destination;
                            const bool directFree = onKDest || !teamIndex.destinationTaken(out.bestTeam, slotF, cF.destination);
                            if (!directFree)
                            {
                                const int occF = occupantSlotAt(cF.destination, slotF);
                                if (occF >= 0 && !unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(occF)]))
                                    continue;
                            }
                            const auto * compF = singleComponentOf(cF.source.bundle);
                            if (!compF || compF->kind != ComponentKind::Fire || otherDmgOnReq + compF->fire.damageSteps < reqHp)
                                continue;
                            const int safeF = isSafeForBestTeam(cF, slotF) ? 1 : 0;
                            const auto key = std::tuple{
                                directFree ? 1 : 0, safeF, onKDest ? 1 : 0,
                                compF->fire.damageSteps, cF.immediateValue.economicValue};
                            if (swapOptF == NO_CANDIDATE || key > bestKeyF)
                            {
                                swapOptF = optF;
                                bestKeyF = key;
                            }
                        }
                        if (swapOptF == NO_CANDIDATE) continue;

                        const std::array<std::pair<int, int>, 2> lockedSwap{{{slotK, swapOptK}, {slotF, swapOptF}}};
                        std::vector<int> resolvedTeam;
                        if (!resolveDisplacementsForLockedTeam(out.bestTeam, lockedSwap, resolvedTeam) ||
                            !teamKillsAllBlockers(resolvedTeam, slotK, sortedReqF, reqHpsF))
                            continue;
                        if (trackLosingTeams && evaluatedLosingTeams.contains(resolvedTeam))
                            continue;
                        const std::vector<CombatFireOrder> trialOrders = evaluator.buildDefaultFireOrders(resolvedTeam);
                        ReplyPassEvaluation econEval;
                        const auto score = evaluator.evaluate(resolvedTeam, &out.bestScore, &econEval, trialOrders);
                        if (score.strictlyBetterThan(out.bestScore))
                        {
                            evaluator.commitLastEvalTransportTargets();
                            setBestTeam(resolvedTeam);
                            out.bestScore = score;
                            setBestEconEval(std::move(econEval));
                            ++out.pairImprovements;
                            swappedF = true;
                            break;
                        }
                        if (trackLosingTeams)
                            evaluatedLosingTeams.insert(resolvedTeam);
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

        // Post-pair convergence loop: cascade coordinate descent and vacate/coupled escapes only on changed team versions.
        if (out.pairImprovements > 0 && evaluator.evalCount() < maxEvals && work >= replayTariff)
        {
            while (evaluator.evalCount() < maxEvals && work >= replayTariff)
            {
                const std::uint64_t verBefore = bestTeamVersion;
                const UnifiedTeamScore scoreBefore = out.bestScore;
                if (bestTeamVersion != lastDescentVersion)
                    runCoordinateDescent(false);
                int escImp = 0;
                if (bestTeamVersion != lastVacateVersion && evaluator.evalCount() < maxEvals && work >= replayTariff)
                    escImp += runGeneralVacateAndCyclePass();
                if (escImp == 0 && bestTeamVersion != lastCoupledVersion &&
                    evaluator.evalCount() < maxEvals && work >= replayTariff)
                    escImp += runCoupledPairEscapePass();
                const bool improved = out.bestScore.strictlyBetterThan(scoreBefore) ||
                                      bestTeamVersion != verBefore || escImp > 0;
                if (!improved)
                    break;
            }
        }

        // Relay Capture Preservation Pass: keep an active partial capper on stayCapture while a 0-CP ally executes its move/kill at D_A.
        if (work >= replayTariff)
        {
            for (const int slotA : order)
            {
                if (work < replayTariff) break;
                const auto & actorA = problem.actors()[static_cast<std::size_t>(slotA)];
                const int stayCapOptA = findStayCaptureCandidate(actorA);
                if (stayCapOptA == NO_CANDIDATE) continue;
                const int curOptA = out.bestTeam[static_cast<std::size_t>(slotA)];
                if (curOptA == stayCapOptA || curOptA < 0 || curOptA >= static_cast<int>(actorA.candidates.size()))
                    continue;
                const auto & curCandA = actorA.candidates[static_cast<std::size_t>(curOptA)];
                if (!isProtectedPartialCapperAt(actorA, curCandA.origin))
                    continue;
                const TilePoint originA = curCandA.origin;
                const TilePoint destA = curCandA.destination;
                const std::int32_t tgtA = curCandA.targetUnitId;
                const bool capA = curCandA.capture.has_value();
                std::vector<std::vector<int>> relayTrials;
                std::unordered_set<std::vector<int>, TeamVectorHash> seenRelay;
                for (const int slotB : order)
                {
                    if (slotB == slotA) continue;
                    const auto & actorB = problem.actors()[static_cast<std::size_t>(slotB)];
                    const int curOptB = out.bestTeam[static_cast<std::size_t>(slotB)];
                    if (curOptB < 0 || curOptB >= static_cast<int>(actorB.candidates.size()))
                        continue;
                    const int kiB = actorB.knowledgeUnitIndex;
                    if (kiB >= 0 && static_cast<std::size_t>(kiB) < knowledge.units().size() &&
                        knowledge.units()[static_cast<std::size_t>(kiB)].capturePoints > 0)
                        continue;
                    const auto & curCandB = actorB.candidates[static_cast<std::size_t>(curOptB)];
                    if (isProtectedPartialCapperAt(actorB, curCandB.origin))
                        continue;
                    const auto * curCompB = singleComponentOf(curCandB.source.bundle);
                    const bool bCapturesOriginA = curCandB.capture.has_value() && curCandB.destination == originA;
                    const bool bIsPureWait = !curCandB.capture.has_value() && curCandB.targetUnitId == NO_UNIT &&
                        !isMultiOrSingleUnloadBundle(curCandB.source.bundle) &&
                        (curCompB == nullptr || (curCompB->kind != ComponentKind::Fire && curCompB->kind != ComponentKind::Service));
                    if (!bCapturesOriginA && !bIsPureWait)
                        continue;
                    int bestOptB = NO_CANDIDATE;
                    MilliFunds bestEconB = std::numeric_limits<MilliFunds>::min();
                    for (int optB = 0; optB < static_cast<int>(actorB.candidates.size()); ++optB)
                    {
                        const auto & cB = actorB.candidates[static_cast<std::size_t>(optB)];
                        if (!cB.plannable || cB.destination != destA ||
                            isTransportLoadBundle(cB.source.bundle) ||
                            isDisallowedNoopCondUnload(actorB, cB) ||
                            isDisallowedPartialCapAbandonAt(actorB, cB))
                            continue;
                        if (tgtA != NO_UNIT)
                        {
                            if (cB.targetUnitId != tgtA)
                                continue;
                        }
                        else if (capA)
                        {
                            if (!cB.capture.has_value())
                                continue;
                        }
                        else if (cB.targetUnitId != NO_UNIT || cB.capture.has_value())
                        {
                            continue;
                        }
                        if (bestOptB == NO_CANDIDATE || cB.immediateValue.economicValue > bestEconB)
                        {
                            bestOptB = optB;
                            bestEconB = cB.immediateValue.economicValue;
                        }
                    }
                    if (bestOptB == NO_CANDIDATE)
                        continue;
                    const std::array<std::pair<int, int>, 2> lockedPair{{{slotA, stayCapOptA}, {slotB, bestOptB}}};
                    std::vector<int> resolvedTeam;
                    if (!resolveDisplacementsForLockedTeam(out.bestTeam, lockedPair, resolvedTeam))
                        continue;
                    if (trackLosingTeams && evaluatedLosingTeams.contains(resolvedTeam))
                        continue;
                    if (seenRelay.insert(resolvedTeam).second)
                        relayTrials.push_back(std::move(resolvedTeam));
                }
                bool relayed = false;
                runParallelCandidates(
                    relayTrials.size(), out.bestScore,
                    [&]() { return work >= replayTariff; },
                    [&](std::vector<int> & buf, std::size_t ri) {
                        buf = relayTrials[ri];
                    },
                    [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                        ReplyPassEvaluation && econEval) {
                        setBestTeam(trial);
                        out.bestScore = score;
                        setBestEconEval(std::move(econEval));
                        relayed = true;
                        return true;
                    });
                if (relayed)
                    ++out.pairImprovements;
            }
        }

        // Exact same-tile & open-tile positive fire polish: never leave a unit on ACTION_WAIT when a same-tile action or positive-trade kill scores higher.
        if (work >= replayTariff)
        {
            std::vector<std::vector<int>> vacateTrials;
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
                    isMultiOrSingleUnloadBundle(curCand.source.bundle) ||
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
                    const bool isMissile = isMissileLaunchBundle(cand.source.bundle);
                    bool isLegalUnload = false;
                    if (isMultiOrSingleUnloadBundle(cand.source.bundle))
                    {
                        bool hasAnyDrop = false;
                        bool allFree = true;
                        forEachUnloadTile(cand, [&](TilePoint uTile) {
                            hasAnyDrop = true;
                            if (uTile != cand.destination && teamIndex.destinationTaken(out.bestTeam, slot, uTile))
                                allFree = false;
                        });
                        bool allCondOk = true;
                        forEachConditionalUnloadPassKi(member, cand, [&](int reqPassKi, TilePoint uTile) {
                            if (!allCondOk)
                                return;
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
                                        if (isTransportLoadBundle(pCand.source.bundle) &&
                                            pCand.targetUnitId == member.engineUnitId &&
                                            pCand.destination == cand.origin)
                                            passLoaded = true;
                                    }
                                }
                            }
                            if (!passLoaded || isNoopSameTurnUnload(member.knowledgeUnitIndex, reqPassKi, uTile))
                                allCondOk = false;
                        });
                        isLegalUnload = hasAnyDrop && allFree && allCondOk;
                    }
                    if (!isFire && !cand.capture.has_value() && !isLegalUnload && !isMissile) continue;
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
                {
                    setBestTeamSlot(slot, chosenOpt);
                    continue;
                }
                if (work < replayTariff)
                    break;
                // Test top unblocked positive-trade MOVE_AND_FIRE per target so budget exhaustion cannot starve kills.
                std::unordered_map<std::int32_t, std::pair<MilliFunds, int>> bestOpenFireByTarget;
                std::vector<std::int32_t> openFireTargets;
                std::unordered_map<std::uint64_t, std::pair<MilliFunds, std::pair<int, int>>> bestBlockedFireByKey;
                std::vector<std::uint64_t> blockedFireKeys;
                for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                {
                    if (opt == currentOpt) continue;
                    const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
                    if (!cand.plannable || cand.targetUnitId == NO_UNIT ||
                        cand.immediateValue.economicValue <= 0 ||
                        cand.destination == curCand.destination ||
                        !breakthroughDepsMetBest(slot, cand) ||
                        isDisallowedPartialCapAbandonAt(member, cand))
                        continue;
                    if (!teamIndex.destinationTaken(out.bestTeam, slot, cand.destination))
                    {
                        auto it = bestOpenFireByTarget.find(cand.targetUnitId);
                        if (it == bestOpenFireByTarget.end())
                        {
                            bestOpenFireByTarget.emplace(cand.targetUnitId,
                                                         std::pair{cand.immediateValue.economicValue, opt});
                            openFireTargets.push_back(cand.targetUnitId);
                        }
                        else if (cand.immediateValue.economicValue > it->second.first)
                        {
                            it->second = {cand.immediateValue.economicValue, opt};
                        }
                    }
                    else
                    {
                        const int occSlot = occupantSlotAt(cand.destination, slot);
                        if (occSlot < 0)
                            continue;
                        const auto & occActor = problem.actors()[static_cast<std::size_t>(occSlot)];
                        if (!unifiedCanChangeSlot(problem, occActor))
                            continue;
                        const auto & occCand = occActor.candidates[static_cast<std::size_t>(
                            out.bestTeam[static_cast<std::size_t>(occSlot)])];
                        if (occCand.capture.has_value() || occCand.targetUnitId != NO_UNIT ||
                            isProtectedPartialCapperAt(occActor, cand.destination))
                            continue;
                        const std::uint64_t bKey =
                            (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cand.targetUnitId)) << BLOCKED_FIRE_KEY_SHIFT) |
                            static_cast<std::uint64_t>(static_cast<std::uint32_t>(occSlot));
                        auto it = bestBlockedFireByKey.find(bKey);
                        if (it == bestBlockedFireByKey.end())
                        {
                            bestBlockedFireByKey.emplace(bKey,
                                                         std::pair{cand.immediateValue.economicValue, std::pair{opt, occSlot}});
                            blockedFireKeys.push_back(bKey);
                        }
                        else if (cand.immediateValue.economicValue > it->second.first)
                        {
                            it->second = {cand.immediateValue.economicValue, {opt, occSlot}};
                        }
                    }
                }
                if (!openFireTargets.empty())
                {
                    std::vector<int> openFireOpts;
                    openFireOpts.reserve(openFireTargets.size());
                    for (const std::int32_t tid : openFireTargets)
                        openFireOpts.push_back(bestOpenFireByTarget[tid].second);
                    std::stable_sort(openFireOpts.begin(), openFireOpts.end(), [&](int a, int b) {
                        return member.candidates[static_cast<std::size_t>(a)].immediateValue.economicValue >
                               member.candidates[static_cast<std::size_t>(b)].immediateValue.economicValue;
                    });
                    int openChosen = currentOpt;
                    runParallelCandidates(
                        openFireOpts.size(), out.bestScore,
                        [&]() { return work >= replayTariff; },
                        [&](std::vector<int> & buf, std::size_t oi) {
                            buf[static_cast<std::size_t>(slot)] = openFireOpts[oi];
                        },
                        [&](std::size_t oi, const std::vector<int> &, const UnifiedTeamScore & score,
                            ReplyPassEvaluation && econEval) {
                            out.bestScore = score;
                            openChosen = openFireOpts[oi];
                            setBestEconEval(std::move(econEval));
                            return true;
                        });
                    if (openChosen != currentOpt)
                    {
                        setBestTeamSlot(slot, openChosen);
                        continue;
                    }
                }
                if (!blockedFireKeys.empty() && work >= replayTariff)
                {
                    std::stable_sort(blockedFireKeys.begin(), blockedFireKeys.end(), [&](std::uint64_t a, std::uint64_t b) {
                        return bestBlockedFireByKey[a].first > bestBlockedFireByKey[b].first;
                    });
                    for (const std::uint64_t bKey : blockedFireKeys)
                    {
                        if (work < replayTariff) break;
                        const auto [fireOpt, occSlot] = bestBlockedFireByKey[bKey].second;
                        if (occupantSlotAt(member.candidates[static_cast<std::size_t>(fireOpt)].destination, slot) != occSlot)
                            continue;
                        collectAugmentingVacateTrials(slot, fireOpt, occSlot, vacateTrials);
                        bool vacated = false;
                        runParallelCandidates(
                            vacateTrials.size(), out.bestScore,
                            [&]() { return work >= replayTariff; },
                            [&](std::vector<int> & buf, std::size_t vi) {
                                buf = vacateTrials[vi];
                            },
                            [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                                ReplyPassEvaluation && econEval) {
                                setBestTeam(trial);
                                out.bestScore = score;
                                setBestEconEval(std::move(econEval));
                                vacated = true;
                                return true;
                            });
                        if (vacated)
                        {
                            ++out.pairImprovements;
                            break;
                        }
                    }
                }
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
                    std::vector<CombatFireOrder> preservedOrders;
                    if (!out.bestFireOrders.empty())
                    {
                        preservedOrders = out.bestFireOrders;
                        for (const auto & edge : trialOrders)
                        {
                            if ((edge.first == member.engineUnitId || edge.second == member.engineUnitId) &&
                                std::ranges::find(preservedOrders, edge) == preservedOrders.end())
                            {
                                preservedOrders.push_back(edge);
                            }
                        }
                    }
                    const std::array<const std::vector<CombatFireOrder> *, 2> orderVariants{
                        &trialOrders,
                        (!preservedOrders.empty() && preservedOrders != trialOrders) ? &preservedOrders : nullptr};
                    for (const std::vector<CombatFireOrder> * pOrders : orderVariants)
                    {
                        if (pOrders == nullptr || work < replayTariff)
                            continue;
                        ReplyPassEvaluation econEval;
                        const auto score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval, *pOrders);
                        if (score.strictlyBetterThan(out.bestScore))
                        {
                            evaluator.commitLastEvalTransportTargets();
                            setBestTeam(trialBuf);
                            out.bestFireOrders = *pOrders;
                            out.bestScore = score;
                            setBestEconEval(std::move(econEval));
                        }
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
