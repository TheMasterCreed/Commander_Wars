#include "ai/coordinator/unifiedteamvalue.h"
#include "ai/coordinator/unifiedspecialactions.h"
#include "ai/coordinator/coordinatorcommon.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>

namespace Coordinator
{
    namespace
    {
        constexpr double UNCACHED_BASE_DAMAGE = -1.0;
        constexpr int WEAPON_SLOT_COUNT = 2;
        constexpr int TRAP_ESCAPE_DEFAULT_MOVE = 1;

        struct VacateFriendlyVictim
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            MilliFunds cost{0};
            MilliFunds loadedCargoCost{0};
            bool directCounter{false};
        };

        struct VacateEnemyUnit
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            int move{0};
            int grid{-1};
            int minRange{1};
            MilliFunds cost{0};
            bool canMoveAndFire{true};
            bool firedInE0{false};
            bool deterred{false};
            MilliFunds e0ShotNet{0};
        };

        struct ScreenKillerOpt
        {
            std::size_t enemyIdx{0};
            std::uint8_t adjBit{0};
            std::size_t occIdx{std::numeric_limits<std::size_t>::max()};
            MilliFunds forgoCost{0};
            double baseDmg{0.0};
            double maxHitHp{0.0};
            double counterBase{0.0};
            TerrainDefenseRule attDef{};
        };

        struct VacateStrikeCandidate
        {
            std::size_t attackerIdx{0};
            std::vector<std::size_t> killerEnemyIndices;
            std::vector<std::size_t> occEnemyIndices;
            TilePoint openedTile{INVALID_TILE};
            std::size_t screenFriendlyIdx{std::numeric_limits<std::size_t>::max()};
            std::size_t victimIdx{0};
            MilliFunds netGain{0};
            MilliFunds killerCostOffset{0};
            double victimAfterHp{0.0};
            std::vector<CombatBlockOrder> vacates{};
        };

        struct ReadyRetaliator
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            int move{0};
            int minR{1};
            int maxR{1};
            MilliFunds cost{0};
            bool canMoveAndFire{true};
            bool used{false};
        };

        struct LiveEnemyE1
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            double hp{0.0};
            int grid{-1};
            int move{0};
            int minR{1};
            int maxR{1};
            bool canMoveAndFire{true};
            bool firedE0{false};
            MilliFunds cost{0};
        };

        struct E1Strike
        {
            int enemyKi{NO_UNIT};
            double hit{0.0};
            double rawHit{0.0};
            double counterBase{0.0};
            MilliFunds enemyCost{0};
            double enemyHp{0.0};
            std::uint8_t adjMask{0};
            std::array<TilePoint, ENTRY_DIRECTIONS.size()> sqByDir{};
            TilePoint enemyPos{INVALID_TILE};
            MilliFunds approxNet{0};
        };

        struct WaveRetShot
        {
            int retKi{NO_UNIT};
            TilePoint retDest{INVALID_TILE};
            double afterE{0.0};
            double afterCounter{0.0};
            MilliFunds net{0};
            bool ambush{false};
        };

        void insertSortedAdjIndices(std::array<std::size_t, ENTRY_DIRECTIONS.size()> & outFis, std::size_t cnt)
        {
            std::stable_sort(outFis.begin(), outFis.begin() + static_cast<std::ptrdiff_t>(cnt));
        }

    } // namespace

    struct CombatHelper
    {
        static std::size_t collectAdjVictims(
            const UnifiedTeamEvaluator & self, std::uint32_t vacIdxGen, TilePoint center,
            std::array<std::size_t, ENTRY_DIRECTIONS.size()> & outFis)
        {
            std::size_t cnt = 0;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const int nx = center.x + step.dx;
                const int ny = center.y + step.dy;
                if (nx < 0 || nx >= self.m_local.width || ny < 0 || ny >= self.m_local.height)
                    continue;
                const std::size_t nIdx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(self.m_local.width) +
                    static_cast<std::size_t>(nx);
                if (self.m_fast->vacFriendlyIdxGen[nIdx] == vacIdxGen)
                    outFis[cnt++] = self.m_fast->vacFriendlyIdx[nIdx];
            }
            insertSortedAdjIndices(outFis, cnt);
            return cnt;
        }

        static bool attackerCanReachTile(
            const UnifiedTeamEvaluator & self, const VacateEnemyUnit & att,
            TilePoint goal, TilePoint ignoredVictim, std::uint32_t occVictimGen,
            const std::vector<std::uint32_t> & occVGenGrid, const std::vector<int> & occVKiGrid)
        {
            if (att.pos == goal)
                return true;
            if (att.move <= 0)
                return false;
            const int effGrid = self.effectiveGridId(att.grid);
            if (effGrid < 0)
                return false;
            const int minStep = self.gridMinStepCost(effGrid);
            if (minStep >= 1 &&
                static_cast<std::int64_t>(manhattanDistance(att.pos, goal)) * static_cast<std::int64_t>(minStep) > att.move)
                return false;
            return self.boundedCanReachGoalOnOcc(
                att.ki, effGrid, att.pos, goal, att.move, occVictimGen, ignoredVictim, occVGenGrid, occVKiGrid);
        }

        static std::pair<MilliFunds, double> directTradeFrom(
            const UnifiedTeamEvaluator & self, const VacateEnemyUnit & att, TilePoint fromTile,
            const VacateFriendlyVictim & victim, double victimHp, double *attackerAfter = nullptr)
        {
            if (attackerAfter != nullptr)
                *attackerAfter = att.hp;
            const double baseDmg = self.maxWeaponBaseDamage(att.ki, victim.ki, 1);
            if (baseDmg <= 0.0)
                return {0, victimHp};
            const TerrainDefenseRule vDef = self.m_local.defense
                ? self.m_local.defense(victim.ki, victim.pos) : TerrainDefenseRule{};
            const double rawHit = terrainReducedDamage(vDef, baseDmg, att.hp, ceilHpSteps(victimHp));
            const double hit = engineShotDamage(rawHit);
            if (hit <= 0.0)
                return {0, victimHp};
            const double afterV = engineHpAfterReply(victimHp, hit);
            MilliFunds vLoss = combatCapitalLoss(victim.cost, victimHp, afterV);
            if (afterV <= 0.0)
                vLoss += victim.loadedCargoCost;
            MilliFunds eCounterLoss = 0;
            if (victim.directCounter && afterV > 0.0)
            {
                const double cBase = self.maxWeaponBaseDamage(victim.ki, att.ki, 1);
                if (cBase > 0.0)
                {
                    const TerrainDefenseRule aDef = self.m_local.defense
                        ? self.m_local.defense(att.ki, fromTile) : TerrainDefenseRule{};
                    const double rawC = sameActionCounterDamage(aDef, cBase, victimHp, rawHit, ceilHpSteps(att.hp));
                    const double hpAfterCounter = engineHpAfterReply(att.hp, engineShotDamage(rawC));
                    eCounterLoss = combatCapitalLoss(att.cost, att.hp, hpAfterCounter);
                    if (attackerAfter != nullptr)
                        *attackerAfter = hpAfterCounter;
                }
            }
            return {vLoss - eCounterLoss, afterV};
        }

        static void pushCase1For(
            const UnifiedTeamEvaluator & self, CombatReplyPosition &position,
            const std::vector<bool> &unavailable, std::span<const VacateEnemyUnit> attackers,
            std::span<const VacateFriendlyVictim> victims, std::size_t bi, std::size_t fi,
            std::vector<VacateStrikeCandidate> & strikes)
        {
            const auto & blocker = attackers[bi];
            const auto & victim = victims[fi];
            for (std::size_t ei = 0; ei < attackers.size(); ++ei)
            {
                if (ei == bi)
                    continue;
                const auto & att = attackers[ei];
                if (att.firedInE0 || att.deterred || !att.canMoveAndFire || att.minRange > 1 ||
                    att.move <= 0 || att.pos == blocker.pos)
                    continue;
                const auto [net, afterV] = directTradeFrom(self, att, blocker.pos, victim, victim.hp);
                if (net <= 0)
                    continue;
                const auto &vacates = position.vacateForShot(att.ki, blocker.pos, unavailable);
                if (vacates.empty())
                    continue;
                VacateStrikeCandidate st;
                st.attackerIdx = ei;
                st.openedTile = blocker.pos;
                st.victimIdx = fi;
                st.killerCostOffset = att.e0ShotNet;
                for (const auto &order : vacates)
                {
                    const auto vacater = std::ranges::find(attackers, order.unitIndex, &VacateEnemyUnit::ki);
                    if (vacater != attackers.end())
                        checkedAdd(st.killerCostOffset, vacater->e0ShotNet);
                }
                st.netGain = net - st.killerCostOffset;
                if (st.netGain <= 0)
                    continue;
                st.victimAfterHp = afterV;
                st.vacates = vacates;
                strikes.push_back(std::move(st));
            }
        }

        static void pushCase2aFor(
            const UnifiedTeamEvaluator & self,
            const ReplyPassEvaluation & eval, bool forEnemy,
            std::span<const VacateEnemyUnit> attackers,
            std::span<const VacateFriendlyVictim> victims,
            TilePoint deadTile, int deadKi, std::size_t fi, std::uint32_t occVictimGen,
            const std::vector<std::uint32_t> & occVGenGrid, const std::vector<int> & occVKiGrid,
            std::vector<VacateStrikeCandidate> & strikes)
        {
            const auto & victim = victims[fi];
            for (std::size_t ei = 0; ei < attackers.size(); ++ei)
            {
                const auto & att = attackers[ei];
                if (att.deterred || !att.canMoveAndFire || att.minRange > 1 || att.move <= 0)
                    continue;
                if (!forEnemy && att.firedInE0 && deadKi != NO_UNIT)
                {
                    const bool shotDeadTile = std::ranges::any_of(eval.shots, [&](const ReplyPassShot & s) {
                        return s.shooterIndex == att.ki && s.targetKnowledge == deadKi;
                    });
                    if (shotDeadTile)
                        continue;
                }
                if (!attackerCanReachTile(self, att, deadTile, INVALID_TILE, occVictimGen, occVGenGrid, occVKiGrid))
                    continue;
                const auto [net, afterV] = directTradeFrom(self, att, deadTile, victim, victim.hp);
                const MilliFunds forgoNet = att.firedInE0 ? att.e0ShotNet : 0;
                if (net - forgoNet > 0)
                {
                    VacateStrikeCandidate st;
                    st.attackerIdx = ei;
                    st.openedTile = deadTile;
                    st.victimIdx = fi;
                    st.netGain = net - forgoNet;
                    st.killerCostOffset = forgoNet;
                    st.victimAfterHp = afterV;
                    strikes.push_back(std::move(st));
                }
            }
        }

        struct WallbreakSearchCtx
        {
            std::span<const VacateEnemyUnit> attackers;
            std::span<const std::size_t> uniqueKillers;
            std::span<const std::size_t> optBegin;
            std::span<const std::size_t> optEnd;
            std::span<const ScreenKillerOpt> groupedOpts;
            std::span<const double> rangedSuffixUpper;
            std::span<const double> upperHitByUi;
            std::span<const std::uint8_t> killerAdjMask;
            std::span<const std::uint8_t> isMeleeKiller;
            std::uint8_t allAvailAdjMask{0};
            TerrainDefenseRule sDef{};
            std::size_t excludeAttIdx{0};
            MilliFunds bestCost{0};
            bool found{false};
            std::vector<std::size_t> bestIds;
            std::vector<std::size_t> * bestAllOccs{nullptr};
            std::size_t bestOccOut{std::numeric_limits<std::size_t>::max()};
            std::vector<std::size_t> curKillers;
            std::vector<std::size_t> curAllOccs;
            std::vector<std::uint8_t> inCurKillers;
            std::vector<std::uint16_t> inCurOccs;
        };

        static bool canKillFrom(
            const WallbreakSearchCtx & ctx, std::size_t fromUi, std::uint8_t curAdjMask,
            double remHp, std::size_t curOcc)
        {
            const std::size_t uCount = ctx.uniqueKillers.size();
            const double avail = ctx.rangedSuffixUpper[fromUi];
            if (avail >= remHp)
                return true;
            const std::uint8_t freeMask = static_cast<std::uint8_t>(
                ctx.allAvailAdjMask & static_cast<std::uint8_t>(~curAdjMask));
            const std::size_t freeSlots = static_cast<std::size_t>(std::popcount(freeMask));
            if (freeSlots == 0)
                return false;
            std::array<double, ENTRY_DIRECTIONS.size()> topMelee{};
            std::size_t topCount = 0;
            double topSum = 0.0;
            for (std::size_t j = fromUi; j < uCount; ++j)
            {
                if (ctx.isMeleeKiller[j] == 0 || (ctx.killerAdjMask[j] & freeMask) == 0)
                    continue;
                const std::size_t eIdx = ctx.uniqueKillers[j];
                if (eIdx == ctx.excludeAttIdx || eIdx == curOcc)
                    continue;
                const double h = ctx.upperHitByUi[j];
                if (topCount < freeSlots)
                {
                    topMelee[topCount++] = h;
                    topSum += h;
                    if (avail + topSum >= remHp)
                        return true;
                }
                else
                {
                    std::size_t minIdx = 0;
                    for (std::size_t k = 1; k < freeSlots; ++k)
                    {
                        if (topMelee[k] < topMelee[minIdx])
                            minIdx = k;
                    }
                    if (h > topMelee[minIdx])
                    {
                        topSum += h - topMelee[minIdx];
                        topMelee[minIdx] = h;
                        if (avail + topSum >= remHp)
                            return true;
                    }
                }
            }
            return avail + topSum >= remHp;
        }

        static void wallbreakDfs(
            WallbreakSearchCtx & ctx, std::size_t ui, double remHp, MilliFunds curCost,
            std::size_t curOcc, std::uint8_t curAdjMask)
        {
            if (remHp <= 0.0)
            {
                if (curCost < ctx.bestCost)
                {
                    ctx.bestCost = curCost;
                    ctx.bestIds = ctx.curKillers;
                    if (ctx.bestAllOccs != nullptr)
                        *ctx.bestAllOccs = ctx.curAllOccs;
                    ctx.bestOccOut = curOcc;
                    ctx.found = true;
                }
                return;
            }
            if (ui >= ctx.uniqueKillers.size() || curCost >= ctx.bestCost)
                return;
            if (!canKillFrom(ctx, ui, curAdjMask, remHp, curOcc))
                return;
            wallbreakDfs(ctx, ui + 1, remHp, curCost, curOcc, curAdjMask);
            const std::size_t eIdx = ctx.uniqueKillers[ui];
            if (eIdx == ctx.excludeAttIdx || ctx.inCurOccs[eIdx] != 0)
                return;
            const auto & kAtt = ctx.attackers[eIdx];
            const std::int32_t kSteps = ceilHpSteps(kAtt.hp);
            const std::int32_t curSteps = ceilHpSteps(remHp);
            for (std::size_t oi = ctx.optBegin[ui]; oi < ctx.optEnd[ui]; ++oi)
            {
                const auto & ko = ctx.groupedOpts[oi];
                if (ko.occIdx != std::numeric_limits<std::size_t>::max() &&
                    (ko.occIdx == ctx.excludeAttIdx || ctx.inCurKillers[ko.occIdx] != 0))
                    continue;
                if (ko.adjBit != 0 && (curAdjMask & ko.adjBit) != 0)
                    continue;
                const double rawHit = terrainReducedDamage(ctx.sDef, ko.baseDmg, kAtt.hp, curSteps);
                const double hit = engineShotDamage(rawHit);
                if (hit <= 0.0)
                    continue;
                const double afterS = engineHpAfterReply(remHp, hit);
                MilliFunds ctrLoss = 0;
                if (ko.counterBase > 0.0 && afterS > 0.0)
                {
                    const double rawC = sameActionCounterDamage(ko.attDef, ko.counterBase, remHp, rawHit, kSteps);
                    ctrLoss = combatCapitalLoss(
                        kAtt.cost, kAtt.hp, engineHpAfterReply(kAtt.hp, engineShotDamage(rawC)));
                }
                const MilliFunds nextCost = curCost + ko.forgoCost + ctrLoss;
                if (nextCost >= ctx.bestCost)
                    continue;
                ctx.curKillers.push_back(eIdx);
                ctx.inCurKillers[eIdx] = 1;
                ctx.curAllOccs.push_back(ko.occIdx);
                if (ko.occIdx != std::numeric_limits<std::size_t>::max())
                    ++ctx.inCurOccs[ko.occIdx];
                const std::size_t nextOcc = curOcc != std::numeric_limits<std::size_t>::max() ? curOcc : ko.occIdx;
                wallbreakDfs(ctx, ui + 1, afterS, nextCost, nextOcc,
                             static_cast<std::uint8_t>(curAdjMask | ko.adjBit));
                ctx.curKillers.pop_back();
                ctx.inCurKillers[eIdx] = 0;
                ctx.curAllOccs.pop_back();
                if (ko.occIdx != std::numeric_limits<std::size_t>::max())
                    --ctx.inCurOccs[ko.occIdx];
            }
        }

        static std::vector<MilliFunds> computeResidualCargoCosts(
            const UnifiedTeamEvaluator & self,
            const ReplyPassEvaluation & eval)
        {
            const std::size_t n = self.m_local.units.size();
            std::vector<MilliFunds> residual(n, 0);
            for (std::size_t u = 0; u < n; ++u)
                residual[u] = self.m_local.units[u].loadedCargoCost;
            std::vector<std::uint8_t> unloaded(n, 0);
            for (const auto & actor : eval.actors)
            {
                const auto & member = self.m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const int hostKi = member.knowledgeUnitIndex;
                if (hostKi < 0 || static_cast<std::size_t>(hostKi) >= n)
                    continue;
                const auto & hostPawn = self.m_local.units[static_cast<std::size_t>(hostKi)];
                if (hostPawn.loadedCargoKis.empty())
                    continue;
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                for (const auto & comp : cand.source.bundle.components)
                {
                    if (comp.kind != ComponentKind::Service || comp.service.serviceKind != ServiceActionKind::Unload)
                        continue;
                    const int cKi = comp.service.cargoKnowledgeIndex;
                    if (cKi < 0 || static_cast<std::size_t>(cKi) >= n || unloaded[static_cast<std::size_t>(cKi)] != 0)
                        continue;
                    if (std::ranges::find(hostPawn.loadedCargoKis, cKi) == hostPawn.loadedCargoKis.end())
                        continue;
                    unloaded[static_cast<std::size_t>(cKi)] = 1;
                    const auto & cp = self.m_local.units[static_cast<std::size_t>(cKi)];
                    double cHp = UNIFIED_HP_STEPS_DOUBLE;
                    if (cp.realHp >= 0.0)
                        cHp = cp.realHp;
                    else if (static_cast<std::size_t>(cKi) < self.m_knowledge.units().size())
                        cHp = static_cast<double>(self.m_knowledge.units()[static_cast<std::size_t>(cKi)].hpRounded);
                    const MilliFunds cLoss = combatCapitalLoss(cp.replacementCost, cHp, 0.0) + cp.loadedCargoCost;
                    residual[static_cast<std::size_t>(hostKi)] =
                        std::max<MilliFunds>(0, residual[static_cast<std::size_t>(hostKi)] - cLoss);
                }
            }
            return residual;
        }

        static MilliFunds computeMissileServiceValueImpl(
            const UnifiedTeamEvaluator & self,
            const ReplyPassEvaluation & eval,
            const std::vector<MilliFunds> * residualCargoPtr,
            std::vector<std::uint8_t> * cargoCreditedOut,
            std::vector<std::uint8_t> * carrierDiedOut)
        {
            bool anyMissile = false;
            for (const auto & actor : eval.actors)
            {
                const auto & member = self.m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                for (const auto & comp : cand.source.bundle.components)
                {
                    if (comp.kind == ComponentKind::Service &&
                        comp.service.serviceKind == ServiceActionKind::Missile &&
                        comp.service.missileTargetTile != INVALID_TILE)
                    {
                        anyMissile = true;
                        break;
                    }
                }
                if (anyMissile)
                    break;
            }
            if (!anyMissile)
                return 0;

            const auto getStartHp = [&](std::size_t ki) -> double {
                const auto & u = self.m_local.units[ki];
                if (u.realHp >= 0.0)
                    return u.realHp;
                if (ki < self.m_knowledge.units().size())
                    return static_cast<double>(self.m_knowledge.units()[ki].hpRounded);
                return UNIFIED_HP_STEPS_DOUBLE;
            };
            std::vector<double> curHp(self.m_local.units.size(), 0.0);
            std::vector<TilePoint> curPos(self.m_local.units.size(), INVALID_TILE);
            std::vector<std::uint8_t> seenActor(self.m_local.units.size(), 0);
            // Start from pre-missile post-ownShot HP so missile splash is never double-counted with ownShot or eval.shots.
            for (const auto & actor : eval.actors)
            {
                const auto & member = self.m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const int ki = member.knowledgeUnitIndex;
                if (ki < 0 || static_cast<std::size_t>(ki) >= self.m_local.units.size())
                    continue;
                const std::size_t u = static_cast<std::size_t>(ki);
                seenActor[u] = 1;
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                if (isTransportLoadBundle(cand.source.bundle))
                    continue;
                double hpAfterOwnShot = getStartHp(u);
                if (actor.ownShot.target != NO_UNIT)
                    hpAfterOwnShot = std::max(0.0, actor.ownShot.attackerAfter);
                if (hpAfterOwnShot <= 0.0)
                    continue;
                curPos[u] = cand.destination;
                curHp[u] = hpAfterOwnShot;
            }
            for (std::size_t u = 0; u < self.m_local.units.size(); ++u)
            {
                const auto & up = self.m_local.units[u];
                if (!up.present || up.tile == INVALID_TILE)
                    continue;
                if (!up.enemy)
                {
                    if (seenActor[u] != 0)
                        continue;
                    curPos[u] = up.tile;
                    curHp[u] = getStartHp(u);
                    continue;
                }
                curPos[u] = up.tile;
                curHp[u] = getStartHp(u);
            }
            for (const auto & actor : eval.actors)
            {
                if (actor.ownShot.target >= 0 &&
                    static_cast<std::size_t>(actor.ownShot.target) < curHp.size())
                {
                    curHp[static_cast<std::size_t>(actor.ownShot.target)] =
                        std::min(curHp[static_cast<std::size_t>(actor.ownShot.target)], std::max(0.0, actor.ownShot.targetAfter));
                }
            }

            std::vector<MilliFunds> ownedResidualCargo;
            const std::vector<MilliFunds> & residualCargo = residualCargoPtr != nullptr
                ? *residualCargoPtr : (ownedResidualCargo = computeResidualCargoCosts(self, eval));
            MilliFunds totalSwing = 0;
            for (const auto & actor : eval.actors)
            {
                const auto & member = self.m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const int actorKi = member.knowledgeUnitIndex;
                if (actorKi >= 0 && static_cast<std::size_t>(actorKi) < curHp.size() &&
                    curHp[static_cast<std::size_t>(actorKi)] <= 0.0)
                {
                    continue;
                }
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                for (const auto & comp : cand.source.bundle.components)
                {
                    if (comp.kind != ComponentKind::Service ||
                        comp.service.serviceKind != ServiceActionKind::Missile ||
                        comp.service.missileTargetTile == INVALID_TILE)
                        continue;
                    const TilePoint center = comp.service.missileTargetTile;
                    const double minHp = comp.service.missileSpecialDestruction ? 0.0 : UNIFIED_NONLETHAL_MIN_REAL_HP;
                    const int radius = comp.service.missileRadius >= 0 ? comp.service.missileRadius : self.m_local.siloRules.blastRadius;
                    const int damage = self.m_local.siloRules.damageSteps;
                    if (damage == 0)
                        continue;
                    for (std::size_t u = 0; u < self.m_local.units.size(); ++u)
                    {
                        if (curHp[u] <= 0.0 || curPos[u] == INVALID_TILE)
                            continue;
                        if (manhattanDistance(curPos[u], center) > radius)
                            continue;
                        const double nextHp = std::max(minHp, curHp[u] - static_cast<double>(damage));
                        const auto & up = self.m_local.units[u];
                        const MilliFunds loss = combatCapitalLoss(up.replacementCost, curHp[u], nextHp);
                        curHp[u] = nextHp;
                        if (up.enemy)
                            checkedAdd(totalSwing, loss);
                        else
                            checkedSubtract(totalSwing, loss);
                        if (nextHp <= 0.0)
                        {
                            if (cargoCreditedOut != nullptr && u < cargoCreditedOut->size())
                                (*cargoCreditedOut)[u] = 1;
                            if (!up.enemy && carrierDiedOut != nullptr && u < carrierDiedOut->size())
                                (*carrierDiedOut)[u] = 1;
                            if (residualCargo[u] > 0)
                            {
                                if (up.enemy)
                                    checkedAdd(totalSwing, residualCargo[u]);
                                else
                                    checkedSubtract(totalSwing, residualCargo[u]);
                            }
                        }
                    }
                }
            }
            return totalSwing;
        }

        static bool tryAssignE1MeleeSlot(
            std::uint8_t candMask,
            std::array<std::uint8_t, ENTRY_DIRECTIONS.size()> & slotOwnerMask,
            std::uint8_t visitedSlots,
            std::size_t & assignedBitOut)
        {
            for (std::size_t bit = 0; bit < ENTRY_DIRECTIONS.size(); ++bit)
            {
                const std::uint8_t flag = static_cast<std::uint8_t>(1u << bit);
                if ((candMask & flag) == 0 || (visitedSlots & flag) != 0)
                    continue;
                visitedSlots |= flag;
                std::size_t ignoredBit = 0;
                if (slotOwnerMask[bit] == 0 ||
                    tryAssignE1MeleeSlot(slotOwnerMask[bit], slotOwnerMask, visitedSlots, ignoredBit))
                {
                    slotOwnerMask[bit] = candMask;
                    assignedBitOut = bit;
                    return true;
                }
            }
            return false;
        }

        static MilliFunds computeE1CounterExposure(
            const UnifiedTeamEvaluator & self,
            std::span<const LiveEnemyE1> liveOpponents,
            std::span<const std::uint8_t> shooterRemHpSet,
            std::span<const double> shooterRemHpVal,
            std::uint32_t occRetGen,
            const std::vector<std::uint32_t> & occRetGenGrid,
            const std::vector<int> & occRetKiGrid,
            int retKi, TilePoint adj, double rHpAfter, MilliFunds rCost,
            int targetEnemyKi, double targetEnemyHpAfter, TilePoint targetEnemyPos,
            MilliFunds abortThreshold)
        {
            if (rHpAfter <= 0.0 || rCost <= 0 || liveOpponents.empty())
                return 0;
            const bool retIsStealthed = retKi >= 0 && static_cast<std::size_t>(retKi) < self.m_local.units.size() &&
                self.m_local.units[static_cast<std::size_t>(retKi)].isStealthed;
            bool retSpottedAtAdj = !retIsStealthed;
            if (retIsStealthed)
            {
                for (const auto & oe : liveOpponents)
                {
                    TilePoint oPos = oe.pos;
                    double oHp = oe.hp;
                    if (oe.ki == targetEnemyKi)
                    {
                        oHp = targetEnemyHpAfter;
                        if (targetEnemyPos != INVALID_TILE)
                            oPos = targetEnemyPos;
                    }
                    else if (shooterRemHpSet[static_cast<std::size_t>(oe.ki)] != 0)
                    {
                        oHp = std::min(oHp, shooterRemHpVal[static_cast<std::size_t>(oe.ki)]);
                    }
                    if (oHp > 0.0 && manhattanDistance(oPos, adj) == 1)
                    {
                        retSpottedAtAdj = true;
                        break;
                    }
                }
            }
            const TerrainDefenseRule rDef = self.m_local.defense ? self.m_local.defense(retKi, adj) : TerrainDefenseRule{};
            std::vector<E1Strike> strikes;
            for (const auto & oe : liveOpponents)
            {
                if (oe.cost <= 0)
                    continue;
                TilePoint oePos = oe.pos;
                double oeHp = oe.hp;
                if (oe.ki == targetEnemyKi)
                {
                    oeHp = targetEnemyHpAfter;
                    if (targetEnemyPos != INVALID_TILE)
                        oePos = targetEnemyPos;
                    if (oeHp > 0.0 && self.m_local.repairStepsOnTerrain && self.m_local.repairStepsOnTerrain(oe.ki, oePos) > 0)
                        oeHp = std::min(UNIFIED_HP_STEPS_DOUBLE, oeHp + static_cast<double>(BUILDING_REPAIR_STEPS));
                }
                else if (shooterRemHpSet[static_cast<std::size_t>(oe.ki)] != 0)
                {
                    oeHp = std::min(oeHp, shooterRemHpVal[static_cast<std::size_t>(oe.ki)]);
                }
                if (oeHp <= 0.0)
                    continue;
                TilePoint bestSq = INVALID_TILE;
                double baseD = 0.0;
                int fireDist = 1;
                std::uint8_t adjMask = 0;
                std::array<TilePoint, ENTRY_DIRECTIONS.size()> sqByDir{};
                sqByDir.fill(INVALID_TILE);
                const int maxE1Turns = (oe.ki == targetEnemyKi || oe.firedE0) ? 1 : 2;
                if (!oe.canMoveAndFire)
                {
                    if (!retSpottedAtAdj)
                        continue;
                    const int d = manhattanDistance(oePos, adj);
                    const bool inRangeNow = (d >= oe.minR && d <= oe.maxR);
                    const bool canDeployOnE0 = !inRangeNow && maxE1Turns >= 2 && oe.move > 0 &&
                        self.unitThreatensInOneTurn(oe.ki, oePos, adj, oe.move, oe.minR, oe.maxR);
                    if (!inRangeNow && !canDeployOnE0)
                        continue;
                    fireDist = inRangeNow ? d : oe.maxR;
                    baseD = self.maxWeaponBaseDamage(oe.ki, retKi, fireDist);
                    if (baseD <= 0.0)
                        continue;
                    bestSq = oePos;
                }
                else if (oe.maxR > 1)
                {
                    if (!retSpottedAtAdj)
                        continue;
                    if (self.unitAttackRingTurnSteppedTurns(oe.ki, oePos, adj, oe.move, oe.minR, oe.maxR) > maxE1Turns)
                        continue;
                    fireDist = std::clamp(manhattanDistance(oePos, adj), oe.minR, oe.maxR);
                    baseD = self.maxWeaponBaseDamage(oe.ki, retKi, fireDist);
                    if (baseD <= 0.0)
                        continue;
                    bestSq = oePos;
                }
                else if (oe.ki == targetEnemyKi && manhattanDistance(oePos, adj) == 1)
                {
                    baseD = self.maxWeaponBaseDamage(oe.ki, retKi, 1);
                    if (baseD <= 0.0)
                        continue;
                    bestSq = oePos;
                    for (std::size_t dirIdx = 0; dirIdx < ENTRY_DIRECTIONS.size(); ++dirIdx)
                    {
                        const StepVector sv = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                        if (oePos.x == adj.x + sv.dx && oePos.y == adj.y + sv.dy)
                        {
                            adjMask = static_cast<std::uint8_t>(1u << dirIdx);
                            sqByDir[dirIdx] = oePos;
                            break;
                        }
                    }
                }
                else
                {
                    if (oe.grid < 0 || static_cast<std::size_t>(oe.grid) >= self.m_local.grids.size())
                        continue;
                    const int minStep = self.gridMinStepCost(oe.grid);
                    if (minStep >= 1 && std::max(0, manhattanDistance(oePos, adj) - 1) * minStep > oe.move * maxE1Turns)
                        continue;
                    baseD = self.maxWeaponBaseDamage(oe.ki, retKi, 1);
                    if (baseD <= 0.0)
                        continue;
                    int bestCost = UNIFIED_UNREACHABLE_COST;
                    const bool eIgnoresCol = (oe.ki >= 0 && static_cast<std::size_t>(oe.ki) < self.m_local.units.size())
                        ? self.m_local.units[static_cast<std::size_t>(oe.ki)].ignoresCollision : false;
                    const auto canOppReachSq = [&](TilePoint targetSq) -> bool {
                        if (oePos == targetSq)
                            return true;
                        if (eIgnoresCol || self.m_cellCount == 0 || oe.move <= 0)
                            return true;
                        const std::size_t sqIdx = static_cast<std::size_t>(targetSq.y) * static_cast<std::size_t>(self.m_local.width) +
                            static_cast<std::size_t>(targetSq.x);
                        if (occRetGenGrid[sqIdx] == occRetGen && occRetKiGrid[sqIdx] != retKi)
                            return false;
                        return self.boundedCanReachGoalOnOcc(
                            oe.ki, oe.grid, oePos, targetSq, oe.move * maxE1Turns, occRetGen,
                            self.m_local.units[static_cast<std::size_t>(retKi)].tile, occRetGenGrid, occRetKiGrid);
                    };
                    for (std::size_t dirIdx = 0; dirIdx < ENTRY_DIRECTIONS.size(); ++dirIdx)
                    {
                        const StepVector sv = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                        const TilePoint sq{adj.x + sv.dx, adj.y + sv.dy};
                        if (sq.x < 0 || sq.x >= self.m_local.width || sq.y < 0 || sq.y >= self.m_local.height)
                            continue;
                        int reachCost = UNIFIED_UNREACHABLE_COST;
                        if (maxE1Turns == 1)
                        {
                            const int mc = self.gridTileDistance(oe.grid, oePos, sq, false);
                            if (mc <= oe.move && canOppReachSq(sq))
                                reachCost = mc;
                        }
                        else
                        {
                            const int stCost = self.unitTurnSteppedState(oe.ki, oePos, sq, oe.move, false);
                            if (stCost < UNIFIED_UNREACHABLE_COST &&
                                TeamValueDetail::turnSteppedTurns(stCost, oe.move) <= maxE1Turns &&
                                canOppReachSq(sq))
                            {
                                reachCost = stCost;
                            }
                        }
                        if (reachCost < UNIFIED_UNREACHABLE_COST)
                        {
                            adjMask |= static_cast<std::uint8_t>(1u << dirIdx);
                            sqByDir[dirIdx] = sq;
                            if (reachCost < bestCost)
                            {
                                bestCost = reachCost;
                                bestSq = sq;
                            }
                        }
                    }
                    if (adjMask == 0 || bestSq == INVALID_TILE)
                        continue;
                }
                const double rawH = terrainReducedDamage(rDef, baseD, oeHp, ceilHpSteps(rHpAfter));
                const double hit = engineShotDamage(rawH);
                if (hit <= 0.0)
                    continue;
                const double rNext = engineHpAfterReply(rHpAfter, hit);
                const MilliFunds rLossE1 = combatCapitalLoss(rCost, rHpAfter, rNext);
                const double ctrBase = (rNext > 0.0 && self.unitCanCounterAtDistance(retKi, fireDist))
                    ? self.maxWeaponBaseDamage(retKi, oe.ki, fireDist) : 0.0;
                MilliFunds ctrLoss = 0;
                if (ctrBase > 0.0)
                {
                    const TerrainDefenseRule oDef = self.m_local.defense ? self.m_local.defense(oe.ki, bestSq) : TerrainDefenseRule{};
                    const double rawC = sameActionCounterDamage(oDef, ctrBase, rHpAfter, rawH, ceilHpSteps(oeHp));
                    ctrLoss = combatCapitalLoss(oe.cost, oeHp, engineHpAfterReply(oeHp, engineShotDamage(rawC)));
                }
                if (rLossE1 > ctrLoss)
                {
                    strikes.push_back(E1Strike{
                        .enemyKi = oe.ki, .hit = hit, .rawHit = rawH, .counterBase = ctrBase,
                        .enemyCost = oe.cost, .enemyHp = oeHp,
                        .adjMask = adjMask, .sqByDir = sqByDir,
                        .enemyPos = bestSq, .approxNet = rLossE1 - ctrLoss,
                    });
                }
            }
            if (strikes.empty())
                return 0;
            std::stable_sort(strikes.begin(), strikes.end(), [](const E1Strike & a, const E1Strike & b) {
                if (a.approxNet != b.approxNet)
                    return a.approxNet > b.approxNet;
                return a.enemyKi < b.enemyKi;
            });
            MilliFunds totalE1Loss = 0;
            double remHp = rHpAfter;
            std::array<std::uint8_t, ENTRY_DIRECTIONS.size()> slotOwnerMask{};
            for (const auto & st : strikes)
            {
                if (remHp <= 0.0)
                    break;
                TilePoint assignedDefTile = st.enemyPos != INVALID_TILE ? st.enemyPos : adj;
                std::array<std::uint8_t, ENTRY_DIRECTIONS.size()> nextSlotOwner = slotOwnerMask;
                if (st.adjMask != 0)
                {
                    std::size_t assignedBit = 0;
                    if (!tryAssignE1MeleeSlot(st.adjMask, nextSlotOwner, 0, assignedBit))
                        continue;
                    if (assignedBit < st.sqByDir.size() && st.sqByDir[assignedBit] != INVALID_TILE)
                        assignedDefTile = st.sqByDir[assignedBit];
                }
                const double rNext = engineHpAfterReply(remHp, st.hit);
                const MilliFunds rLossE1 = combatCapitalLoss(rCost, remHp, rNext);
                MilliFunds ctrLoss = 0;
                if (st.counterBase > 0.0 && rNext > 0.0)
                {
                    const TerrainDefenseRule oDef = self.m_local.defense ? self.m_local.defense(st.enemyKi, assignedDefTile) : TerrainDefenseRule{};
                    const double rawC = sameActionCounterDamage(
                        oDef, st.counterBase, remHp, st.rawHit, ceilHpSteps(st.enemyHp));
                    ctrLoss = combatCapitalLoss(st.enemyCost, st.enemyHp, engineHpAfterReply(st.enemyHp, engineShotDamage(rawC)));
                }
                if (rLossE1 > ctrLoss)
                {
                    checkedAdd(totalE1Loss, rLossE1 - ctrLoss);
                    if (totalE1Loss >= abortThreshold)
                        return totalE1Loss;
                    remHp = rNext;
                    slotOwnerMask = nextSlotOwner;
                }
            }
            return totalE1Loss;
        }

        struct F1RetaliationCtx
        {
            const UnifiedTeamEvaluator & self;
            const ReplyPassEvaluation & eval;
            const UnifiedTeamEvaluator::PostReplyBoardState & state;
            bool forEnemy{false};
            std::span<const int> capperShooters;
            std::span<const LiveEnemyE1> liveOpponents;
            std::uint32_t occRetGen{0};
            const std::vector<std::uint32_t> & occRetGenGrid;
            const std::vector<int> & occRetKiGrid;
            std::uint32_t occOppGen{0};
            const std::vector<std::uint32_t> & occOppGenGrid;
            const std::vector<int> & occOppKiGrid;
            std::span<ReadyRetaliator> readyUnits;
            std::span<double> shooterRemHpVal;
            std::span<std::uint8_t> shooterRemHpSet;
            std::vector<TilePoint> & claimedF1Squares;
            F1RetaliationResult & res;
        };

        static bool isFriendlyVacatable(const F1RetaliationCtx & ctx, int occKi)
        {
            const auto & self = ctx.self;
            if (occKi < 0 || static_cast<std::size_t>(occKi) >= self.m_local.units.size())
                return false;
            const auto & occPawn = self.m_local.units[static_cast<std::size_t>(occKi)];
            if (occPawn.movement <= 0)
                return false;
            for (const auto & ru : ctx.readyUnits)
            {
                if (ru.ki == occKi && ru.used)
                    return false;
            }
            if (occPawn.capper && static_cast<std::size_t>(occKi) < self.m_knowledge.units().size() &&
                self.m_knowledge.units()[static_cast<std::size_t>(occKi)].capturePoints > 0)
            {
                return false;
            }
            if (!ctx.forEnemy && static_cast<std::size_t>(occKi) < ctx.state.actorSlotForKi.size())
            {
                const int slot = ctx.state.actorSlotForKi[static_cast<std::size_t>(occKi)];
                if (slot != NO_UNIT && static_cast<std::size_t>(slot) < ctx.eval.actors.size())
                {
                    const auto & act = ctx.eval.actors[static_cast<std::size_t>(slot)];
                    const auto & mem = self.m_problem.actors()[static_cast<std::size_t>(act.actorSlot)];
                    const auto & cand = mem.candidates[static_cast<std::size_t>(act.candidateIndex)];
                    if (mem.stockRow != NO_STOCK_ROW && cand.capture.has_value() && cand.capture->turnsUntilOwned > 0)
                        return false;
                }
            }
            return true;
        }

        // Match ourF1 by allowing uncommitted, non-capturing mobile friendlies to vacate via 1-turn reach or arbitrary-length displacement chains.
        static bool canFriendlyVacateF1Square(
            const F1RetaliationCtx & ctx, TilePoint sq, int moverKi)
        {
            const auto & self = ctx.self;
            const int w = self.m_local.width;
            const int h = self.m_local.height;
            if (sq.x < 0 || sq.x >= w || sq.y < 0 || sq.y >= h)
                return false;
            const std::size_t idx =
                static_cast<std::size_t>(sq.y) * static_cast<std::size_t>(w) +
                static_cast<std::size_t>(sq.x);
            if (ctx.occRetGenGrid[idx] != ctx.occRetGen)
                return true;
            const int occKi = ctx.occRetKiGrid[idx];
            if (occKi == moverKi)
                return true;
            if (!isFriendlyVacatable(ctx, occKi))
                return false;
            const auto & occPawn = self.m_local.units[static_cast<std::size_t>(occKi)];
            const int occGrid = self.effectiveGridId(self.pawnTravelGrid(occPawn));
            if (occGrid < 0 || static_cast<std::size_t>(occGrid) >= self.m_local.grids.size())
                return false;
            const auto & grid0 = self.m_local.grids[static_cast<std::size_t>(occGrid)];
            // Fast O(4) open-neighbor check resolves the vast majority of calls without Dijkstra overhead.
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const TilePoint nb{sq.x + step.dx, sq.y + step.dy};
                if (!grid0.onGrid(nb.x, nb.y))
                    continue;
                const std::size_t nbIdx =
                    static_cast<std::size_t>(nb.y) * static_cast<std::size_t>(w) +
                    static_cast<std::size_t>(nb.x);
                if (ctx.occOppGenGrid[nbIdx] == ctx.occOppGen)
                    continue;
                if (ctx.occRetGenGrid[nbIdx] == ctx.occRetGen && ctx.occRetKiGrid[nbIdx] != moverKi)
                    continue;
                if (std::ranges::find(ctx.claimedF1Squares, nb) != ctx.claimedF1Squares.end())
                    continue;
                const std::int32_t stepCost = grid0.uncheckedCost(nbIdx, dir);
                if (stepCost >= 0 && stepCost <= occPawn.movement)
                    return true;
            }
            // Full 1-turn movement reachability + single BFS over vacatable friendlies (exact for arbitrary chain depth).
            const std::size_t unitCount = self.m_local.units.size();
            const std::size_t cellCount = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
            std::vector<std::uint8_t> visitedKi(unitCount, 0);
            visitedKi[static_cast<std::size_t>(occKi)] = 1;
            std::vector<std::pair<TilePoint, int>> vacateQueue;
            vacateQueue.emplace_back(sq, occKi);
            std::vector<std::int32_t> distGrid(cellCount, UNIFIED_UNREACHABLE_COST);
            std::vector<std::uint32_t> distGen(cellCount, 0);
            std::uint32_t curGen = 0;
            using HeapEntry = std::pair<std::int32_t, TilePoint>;
            std::vector<HeapEntry> heap;
            for (std::size_t qHead = 0; qHead < vacateQueue.size(); ++qHead)
            {
                const auto [curSq, curKi] = vacateQueue[qHead];
                const auto & curPawn = self.m_local.units[static_cast<std::size_t>(curKi)];
                const int curGridId = self.effectiveGridId(self.pawnTravelGrid(curPawn));
                if (curGridId < 0 || static_cast<std::size_t>(curGridId) >= self.m_local.grids.size())
                    continue;
                const auto & curGrid = self.m_local.grids[static_cast<std::size_t>(curGridId)];
                ++curGen;
                heap.clear();
                const std::size_t startIdx =
                    static_cast<std::size_t>(curSq.y) * static_cast<std::size_t>(w) +
                    static_cast<std::size_t>(curSq.x);
                distGen[startIdx] = curGen;
                distGrid[startIdx] = 0;
                heap.emplace_back(0, curSq);
                while (!heap.empty())
                {
                    std::size_t bestPos = 0;
                    for (std::size_t i = 1; i < heap.size(); ++i)
                    {
                        if (heap[i].first < heap[bestPos].first)
                            bestPos = i;
                    }
                    const auto [curD, u] = heap[bestPos];
                    heap[bestPos] = heap.back();
                    heap.pop_back();
                    const std::size_t uIdx =
                        static_cast<std::size_t>(u.y) * static_cast<std::size_t>(w) +
                        static_cast<std::size_t>(u.x);
                    if (distGen[uIdx] == curGen && curD > distGrid[uIdx])
                        continue;
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const StepVector step = entryStep(dir);
                        const TilePoint nb{u.x + step.dx, u.y + step.dy};
                        if (!curGrid.onGrid(nb.x, nb.y))
                            continue;
                        const std::size_t nbIdx =
                            static_cast<std::size_t>(nb.y) * static_cast<std::size_t>(w) +
                            static_cast<std::size_t>(nb.x);
                        const std::int32_t stepCost = curGrid.uncheckedCost(nbIdx, dir);
                        if (stepCost < 0)
                            continue;
                        const std::int32_t nextD = curD + stepCost;
                        if (nextD > curPawn.movement)
                            continue;
                        const bool isHostile = (ctx.occOppGenGrid[nbIdx] == ctx.occOppGen);
                        if (isHostile && !curPawn.ignoresCollision)
                            continue;
                        if (distGen[nbIdx] == curGen && nextD >= distGrid[nbIdx])
                            continue;
                        distGen[nbIdx] = curGen;
                        distGrid[nbIdx] = nextD;
                        heap.emplace_back(nextD, nb);
                        if (isHostile || nb == curSq || nb == sq)
                            continue;
                        if (std::ranges::find(ctx.claimedF1Squares, nb) != ctx.claimedF1Squares.end())
                            continue;
                        const bool isFriendlyOcc =
                            (ctx.occRetGenGrid[nbIdx] == ctx.occRetGen && ctx.occRetKiGrid[nbIdx] != moverKi);
                        if (!isFriendlyOcc)
                            return true;
                        const int nbKi = ctx.occRetKiGrid[nbIdx];
                        if (nbKi >= 0 && static_cast<std::size_t>(nbKi) < unitCount &&
                            visitedKi[static_cast<std::size_t>(nbKi)] == 0 && isFriendlyVacatable(ctx, nbKi))
                        {
                            visitedKi[static_cast<std::size_t>(nbKi)] = 1;
                            vacateQueue.emplace_back(nb, nbKi);
                        }
                    }
                }
            }
            return false;
        }

        static void evalRangedSquare(
            const F1RetaliationCtx & ctx, int e, const CombatPawn & ep, TilePoint firingTile,
            const TerrainDefenseRule & eDef, double simShooterHp, std::size_t ri, const ReadyRetaliator & r,
            double baseDmg, TilePoint sq, int dist,
            MilliFunds & bestNet, int & bestIdx, double & bestAfterE, double & bestAfterCounter,
            TilePoint & bestFireSq)
        {
            const double rawHit = terrainReducedDamage(eDef, baseDmg, r.hp, ceilHpSteps(simShooterHp));
            const double hit = engineShotDamage(rawHit);
            if (hit <= 0.0)
                return;
            const double eAfter = engineHpAfterReply(simShooterHp, hit);
            const MilliFunds eLoss = combatCapitalLoss(ep.replacementCost, simShooterHp, eAfter);
            if (r.cost >= 0 && eLoss <= bestNet)
                return;
            MilliFunds rLoss = 0;
            double rAfterCtr = r.hp;
            if (eAfter > 0.0 && ctx.self.unitCanCounterAtDistance(e, dist))
            {
                const double cBase = ctx.self.maxWeaponBaseDamage(e, r.ki, dist);
                if (cBase > 0.0)
                {
                    const TerrainDefenseRule rDef = ctx.self.m_local.defense
                        ? ctx.self.m_local.defense(r.ki, sq) : TerrainDefenseRule{};
                    const double rawC = sameActionCounterDamage(
                        rDef, cBase, simShooterHp, rawHit, ceilHpSteps(r.hp));
                    rAfterCtr = engineHpAfterReply(r.hp, engineShotDamage(rawC));
                    rLoss = combatCapitalLoss(r.cost, r.hp, rAfterCtr);
                }
            }
            const MilliFunds margin = eLoss - rLoss - bestNet;
            if (margin <= 0)
                return;
            const MilliFunds e1Exp = computeE1CounterExposure(
                ctx.self, ctx.liveOpponents, ctx.shooterRemHpSet, ctx.shooterRemHpVal,
                ctx.occRetGen, ctx.occRetGenGrid, ctx.occRetKiGrid,
                r.ki, sq, rAfterCtr, r.cost, e, eAfter, firingTile, margin);
            if (eLoss - rLoss - e1Exp > bestNet)
            {
                bestNet = eLoss - rLoss - e1Exp;
                bestIdx = static_cast<int>(ri);
                bestAfterE = eAfter;
                bestAfterCounter = rAfterCtr;
                bestFireSq = (sq == r.pos) ? INVALID_TILE : sq;
            }
        }

        struct RetaliatorShotCandidate
        {
            MilliFunds net{0};
            MilliFunds eLoss{0};
            double afterE{0.0};
            double afterCounter{0.0};
            TilePoint fireSq{INVALID_TILE};
            bool valid{false};
        };

        struct RetaliationTargetSpec
        {
            int ki{NO_UNIT};
            TilePoint firingTile{INVALID_TILE};
            MilliFunds * remRealizedPtr{nullptr};
            MilliFunds localRealized{0};
            bool isVacateStrike{false};
        };

        static bool isRetaliationTargetSpotted(
            const F1RetaliationCtx & ctx, const CombatPawn & ep, TilePoint firingTile)
        {
            if (!ep.isStealthed)
                return true;
            const auto & self = ctx.self;
            for (std::size_t uKi = 0; uKi < self.m_local.units.size(); ++uKi)
            {
                const auto & up = self.m_local.units[uKi];
                if (!up.present || up.enemy != ctx.forEnemy || ctx.state.aliveAfterReply[uKi] == 0)
                    continue;
                if (ctx.state.isLoadBundled[uKi] != 0)
                    continue;
                if (manhattanDistance(ctx.state.posAfterReply[uKi], firingTile) == 1)
                    return true;
            }
            return false;
        }

        static RetaliatorShotCandidate scoreRetaliatorOnTarget(
            const F1RetaliationCtx & ctx,
            int e,
            const CombatPawn & ep,
            TilePoint firingTile,
            const TerrainDefenseRule & eDef,
            bool shooterSpotted,
            double simShooterHp,
            MilliFunds remForBlindSpot,
            std::size_t ri,
            MilliFunds minNetFloor = 0)
        {
            RetaliatorShotCandidate out;
            const auto & self = ctx.self;
            const auto & r = ctx.readyUnits[ri];
            if (r.used || simShooterHp <= 0.0)
                return out;
            if (!shooterSpotted && (r.minR > 1 || !r.canMoveAndFire))
                return out;
            const std::size_t eIdx = static_cast<std::size_t>(e);
            int bestIdx = -1;
            MilliFunds bestNet = minNetFloor;
            double bestAfterE = simShooterHp;
            double bestAfterCounter = 0.0;
            TilePoint bestFireSq = INVALID_TILE;

            if (!r.canMoveAndFire)
            {
                const int dist = manhattanDistance(r.pos, firingTile);
                if (dist < r.minR || dist > r.maxR)
                    return out;
                const double baseDmg = self.maxWeaponBaseDamage(r.ki, e, dist);
                if (baseDmg <= 0.0)
                    return out;
                if (r.minR > 1)
                {
                    const auto [eMinR, eMaxR] = self.unitAttackRange(e);
                    (void)eMaxR;
                    if (eMinR <= 1 && self.unitCanMoveAndFire(e) && ep.movement > 0)
                    {
                        const double eOnRBase = self.maxWeaponBaseDamage(e, r.ki, 1);
                        if (eOnRBase > 0.0 &&
                            self.canMoverReachAttackOccupied(
                                e, ep.tile, r.pos, ep.movement, 1, 1,
                                ctx.occRetGen, INVALID_TILE, ctx.occRetGenGrid, ctx.occRetKiGrid))
                        {
                            double ePreReplyHp = ctx.state.hpAfterOwn[eIdx];
                            if (ctx.forEnemy)
                            {
                                if (ep.realHp >= 0.0)
                                    ePreReplyHp = ep.realHp;
                                else if (eIdx < self.m_knowledge.units().size())
                                    ePreReplyHp = static_cast<double>(self.m_knowledge.units()[eIdx].hpRounded);
                                else
                                    ePreReplyHp = UNIFIED_HP_STEPS_DOUBLE;
                            }
                            if (ePreReplyHp > 0.0)
                            {
                                const TerrainDefenseRule rDef = self.m_local.defense
                                    ? self.m_local.defense(r.ki, r.pos) : TerrainDefenseRule{};
                                const double rawOnR = terrainReducedDamage(rDef, eOnRBase, ePreReplyHp, ceilHpSteps(r.hp));
                                const double rAfterE = engineHpAfterReply(r.hp, engineShotDamage(rawOnR));
                                if (combatCapitalLoss(r.cost, r.hp, rAfterE) > remForBlindSpot)
                                    return out;
                            }
                        }
                    }
                }
                const double rawHit = terrainReducedDamage(eDef, baseDmg, r.hp, ceilHpSteps(simShooterHp));
                const double hit = engineShotDamage(rawHit);
                if (hit <= 0.0)
                    return out;
                const double eAfter = engineHpAfterReply(simShooterHp, hit);
                const MilliFunds eLoss = combatCapitalLoss(ep.replacementCost, simShooterHp, eAfter);
                MilliFunds rLoss = 0;
                double rAfterCounter = r.hp;
                if (eAfter > 0.0 && self.unitCanCounterAtDistance(e, dist))
                {
                    const double cBase = self.maxWeaponBaseDamage(e, r.ki, dist);
                    if (cBase > 0.0)
                    {
                        const TerrainDefenseRule rDef = self.m_local.defense
                            ? self.m_local.defense(r.ki, r.pos) : TerrainDefenseRule{};
                        const double rawC = sameActionCounterDamage(
                            rDef, cBase, simShooterHp, rawHit, ceilHpSteps(r.hp));
                        rAfterCounter = engineHpAfterReply(r.hp, engineShotDamage(rawC));
                        rLoss = combatCapitalLoss(r.cost, r.hp, rAfterCounter);
                    }
                }
                const MilliFunds preExpMargin = eLoss - rLoss - bestNet;
                if (preExpMargin <= 0)
                    return out;
                const MilliFunds e1Exp = computeE1CounterExposure(
                    ctx.self, ctx.liveOpponents, ctx.shooterRemHpSet, ctx.shooterRemHpVal,
                    ctx.occRetGen, ctx.occRetGenGrid, ctx.occRetKiGrid,
                    r.ki, r.pos, rAfterCounter, r.cost, e, eAfter, firingTile, preExpMargin);
                if (eLoss - rLoss - e1Exp > bestNet)
                {
                    out.net = eLoss - rLoss - e1Exp;
                    out.eLoss = eLoss;
                    out.afterE = eAfter;
                    out.afterCounter = rAfterCounter;
                    out.fireSq = INVALID_TILE;
                    out.valid = true;
                }
                return out;
            }
            if (r.maxR > 1)
            {
                const int curDist = manhattanDistance(r.pos, firingTile);
                const int x0 = std::max(0, firingTile.x - r.maxR);
                const int x1 = std::min(self.m_local.width - 1, firingTile.x + r.maxR);
                const int y0 = std::max(0, firingTile.y - r.maxR);
                const int y1 = std::min(self.m_local.height - 1, firingTile.y + r.maxR);
                if (curDist >= r.minR && curDist <= r.maxR)
                {
                    const double baseDmgAtDist = self.maxWeaponBaseDamage(r.ki, e, curDist);
                    if (baseDmgAtDist > 0.0)
                    {
                        evalRangedSquare(ctx, e, ep, firingTile, eDef, simShooterHp, ri, r, baseDmgAtDist,
                                         r.pos, curDist, bestNet, bestIdx, bestAfterE, bestAfterCounter, bestFireSq);
                    }
                }
                else if (r.move > 0)
                {
                    for (int sy = y0; sy <= y1; ++sy)
                    {
                        for (int sx = x0; sx <= x1; ++sx)
                        {
                            const TilePoint sq{sx, sy};
                            const int d = manhattanDistance(sq, firingTile);
                            if (d < r.minR || d > r.maxR)
                                continue;
                            const double baseDmgAtDist = self.maxWeaponBaseDamage(r.ki, e, d);
                            if (baseDmgAtDist <= 0.0)
                                continue;
                            if (std::ranges::find(ctx.claimedF1Squares, sq) != ctx.claimedF1Squares.end())
                                continue;
                            if (!canFriendlyVacateF1Square(ctx, sq, r.ki))
                                continue;
                            if (self.canMoverReachFiringSquare(r.ki, r.pos, sq, r.move, ctx.occOppGen, INVALID_TILE,
                                                               ctx.occOppGenGrid, ctx.occOppKiGrid))
                            {
                                evalRangedSquare(ctx, e, ep, firingTile, eDef, simShooterHp, ri, r, baseDmgAtDist,
                                                 sq, d, bestNet, bestIdx, bestAfterE, bestAfterCounter, bestFireSq);
                            }
                        }
                    }
                }
                if (bestIdx >= 0 && bestNet > minNetFloor)
                {
                    out.net = bestNet;
                    out.eLoss = combatCapitalLoss(ep.replacementCost, simShooterHp, bestAfterE);
                    out.afterE = bestAfterE;
                    out.afterCounter = bestAfterCounter;
                    out.fireSq = bestFireSq;
                    out.valid = true;
                }
                return out;
            }
            const double baseDmg = self.maxWeaponBaseDamage(r.ki, e, 1);
            if (baseDmg <= 0.0)
                return out;
            const double rawHit = terrainReducedDamage(eDef, baseDmg, r.hp, ceilHpSteps(simShooterHp));
            const double hit = engineShotDamage(rawHit);
            if (hit <= 0.0)
                return out;
            const double eAfter = engineHpAfterReply(simShooterHp, hit);
            const MilliFunds eLoss = combatCapitalLoss(ep.replacementCost, simShooterHp, eAfter);
            if (r.cost >= 0 && eLoss <= bestNet)
                return out;
            const double cBase = (eAfter > 0.0 && self.unitCanCounterAtDistance(e, 1))
                ? self.maxWeaponBaseDamage(e, r.ki, 1) : 0.0;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const TilePoint adj{firingTile.x + step.dx, firingTile.y + step.dy};
                if (adj.x < 0 || adj.x >= self.m_local.width || adj.y < 0 || adj.y >= self.m_local.height)
                    continue;
                if (std::ranges::find(ctx.claimedF1Squares, adj) != ctx.claimedF1Squares.end())
                    continue;
                if (!canFriendlyVacateF1Square(ctx, adj, r.ki))
                    continue;
                if (!self.canMoverReachFiringSquare(r.ki, r.pos, adj, r.move, ctx.occOppGen, INVALID_TILE,
                                                    ctx.occOppGenGrid, ctx.occOppKiGrid))
                    continue;
                MilliFunds rLoss = 0;
                double rAfterCtr = r.hp;
                if (cBase > 0.0)
                {
                    const TerrainDefenseRule rDef = self.m_local.defense ? self.m_local.defense(r.ki, adj) : TerrainDefenseRule{};
                    const double rawC = sameActionCounterDamage(
                        rDef, cBase, simShooterHp, rawHit, ceilHpSteps(r.hp));
                    rAfterCtr = engineHpAfterReply(r.hp, engineShotDamage(rawC));
                    rLoss = combatCapitalLoss(r.cost, r.hp, rAfterCtr);
                }
                MilliFunds facBlockCost = 0;
                if (adj != r.pos && self.m_productionModel != nullptr && self.m_productionModel->valid() &&
                    self.m_static)
                {
                    const auto & sideFactories = ctx.forEnemy
                        ? self.m_static->enemyFactories : self.m_static->friendlyFactories;
                    if (std::ranges::find(sideFactories, adj) != sideFactories.end())
                    {
                        const std::int32_t prodH = self.m_productionModel->input().horizonTurns > 0
                            ? self.m_productionModel->input().horizonTurns : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
                        const MilliFunds loss1 = ctx.forEnemy
                            ? self.m_productionModel->enemySiteProductionLoss(adj, 1, prodH)
                            : self.m_productionModel->ownSiteProductionLoss(adj, 1, prodH);
                        const MilliFunds loss2 = ctx.forEnemy
                            ? self.m_productionModel->enemySiteProductionLoss(adj, 2, prodH)
                            : self.m_productionModel->ownSiteProductionLoss(adj, 2, prodH);
                        facBlockCost = std::max<MilliFunds>(0, loss1 - loss2);
                    }
                }
                const MilliFunds preExposureMargin = eLoss - rLoss - facBlockCost - bestNet;
                if (preExposureMargin <= 0)
                    continue;
                const MilliFunds e1Exposure = computeE1CounterExposure(
                    ctx.self, ctx.liveOpponents, ctx.shooterRemHpSet, ctx.shooterRemHpVal,
                    ctx.occRetGen, ctx.occRetGenGrid, ctx.occRetKiGrid,
                    r.ki, adj, rAfterCtr, r.cost, e, eAfter, firingTile, preExposureMargin);
                if (eLoss - rLoss - facBlockCost - e1Exposure > bestNet)
                {
                    bestNet = eLoss - rLoss - facBlockCost - e1Exposure;
                    bestIdx = static_cast<int>(ri);
                    bestAfterE = eAfter;
                    bestAfterCounter = rAfterCtr;
                    bestFireSq = adj;
                }
            }
            if (bestIdx >= 0 && bestNet > minNetFloor)
            {
                out.net = bestNet;
                out.eLoss = eLoss;
                out.afterE = bestAfterE;
                out.afterCounter = bestAfterCounter;
                out.fireSq = bestFireSq;
                out.valid = true;
            }
            return out;
        }

        static void commitRetaliationShot(
            F1RetaliationCtx & ctx,
            int e,
            std::size_t ri,
            const RetaliatorShotCandidate & shot,
            std::vector<WaveRetShot> & waveShots,
            MilliFunds & waveTotalNet,
            MilliFunds & waveVisibleNet,
            double & simShooterHp)
        {
            const auto & self = ctx.self;
            const int retKi = ctx.readyUnits[ri].ki;
            const TilePoint retDest = shot.fireSq != INVALID_TILE ? shot.fireSq : ctx.readyUnits[ri].pos;
            ctx.readyUnits[ri].used = true;
            if (shot.fireSq != INVALID_TILE)
                ctx.claimedF1Squares.push_back(shot.fireSq);
            checkedAdd(ctx.res.total, shot.net);
            ctx.res.executedEnemyAfterF1[e] = shot.afterE;
            ctx.res.executedUsedFriendlies.push_back(retKi);
            ctx.res.executedFriendlyNextPos[retKi] = retDest;

            bool hiddenUnspottedAmbush = false;
            if (retKi >= 0 && static_cast<std::size_t>(retKi) < self.m_local.units.size() &&
                self.m_local.units[static_cast<std::size_t>(retKi)].isStealthed)
            {
                const TilePoint retOriginPos = ctx.readyUnits[ri].pos;
                bool spottedAtF0 = false;
                for (std::size_t oKi = 0; oKi < self.m_local.units.size(); ++oKi)
                {
                    const auto & op2 = self.m_local.units[oKi];
                    if (!op2.present || op2.enemy == ctx.forEnemy || ctx.state.hpAfterOwn[oKi] <= 0.0 ||
                        ctx.state.posAfterOwn[oKi] == INVALID_TILE)
                    {
                        continue;
                    }
                    if (manhattanDistance(ctx.state.posAfterOwn[oKi], retOriginPos) == 1)
                    {
                        spottedAtF0 = true;
                        break;
                    }
                }
                hiddenUnspottedAmbush = !spottedAtF0;
            }
            waveShots.push_back(WaveRetShot{retKi, retDest, shot.afterE, shot.afterCounter, shot.net, hiddenUnspottedAmbush});
            checkedAdd(waveTotalNet, shot.net);
            if (!hiddenUnspottedAmbush)
                checkedAdd(waveVisibleNet, shot.net);
            simShooterHp = shot.afterE;
        }

        static void finalizeRetaliationWave(
            F1RetaliationCtx & ctx,
            int e,
            MilliFunds initialRemRealized,
            MilliFunds & remRealized,
            bool isVacateStrike,
            double simShooterHp,
            MilliFunds waveTotalNet,
            MilliFunds waveVisibleNet,
            const std::vector<WaveRetShot> & waveShots)
        {
            if (waveShots.empty())
                return;
            if (waveVisibleNet > initialRemRealized)
            {
                if (std::ranges::find(ctx.res.deterredShooters, e) == ctx.res.deterredShooters.end())
                    ctx.res.deterredShooters.push_back(e);
                if (std::ranges::find(ctx.capperShooters, e) != ctx.capperShooters.end() &&
                    std::ranges::find(ctx.res.deterredCapShooters, e) == ctx.res.deterredCapShooters.end())
                    ctx.res.deterredCapShooters.push_back(e);
                checkedAdd(ctx.res.deterredF1NetByShooter[e], waveTotalNet);
                if (initialRemRealized > 0)
                {
                    if (isVacateStrike)
                        checkedAdd(ctx.res.deterredVacateRealizedByShooter[e], initialRemRealized);
                    else
                        checkedAdd(ctx.res.deterredE0RealizedByShooter[e], initialRemRealized);
                    checkedAdd(ctx.res.minimaxTotal, initialRemRealized);
                }
                auto & detRets = ctx.res.deterredRetaliatorsByShooter[e];
                auto & detDetails = ctx.res.deterredRetaliatorsDetailByShooter[e];
                for (const auto & ws : waveShots)
                {
                    detRets.emplace_back(ws.retKi, ws.retDest);
                    detDetails.emplace_back(ws.retKi, ws.retDest, ws.afterCounter);
                }
                ctx.res.deterredEnemyAfterF1ByShooter[e] = simShooterHp;
                remRealized = 0;
            }
            else
            {
                remRealized = std::max<MilliFunds>(0, initialRemRealized - waveVisibleNet);
                ctx.shooterRemHpVal[static_cast<std::size_t>(e)] = simShooterHp;
                ctx.res.enemyAfterF1[e] = simShooterHp;
                for (const auto & ws : waveShots)
                {
                    ctx.res.usedFriendlies.push_back(ws.retKi);
                    ctx.res.friendlyNextPos[ws.retKi] = ws.retDest;
                    ctx.res.friendlyAfterF1[ws.retKi] = ws.afterCounter;
                }
                checkedAdd(ctx.res.executedF1NetByShooter[e], waveTotalNet);
                checkedAdd(ctx.res.minimaxTotal, waveTotalNet);
            }
        }

        static void retaliateAgainst(
            F1RetaliationCtx & ctx, int e, TilePoint firingTile, MilliFunds & remRealized, bool isVacateStrike)
        {
            const auto & self = ctx.self;
            if (e < 0 || static_cast<std::size_t>(e) >= self.m_local.units.size() || firingTile == INVALID_TILE)
                return;
            const auto & ep = self.m_local.units[static_cast<std::size_t>(e)];
            if (!ep.present || (ep.enemy == ctx.forEnemy) || ep.replacementCost <= 0)
                return;
            const std::size_t eIdx = static_cast<std::size_t>(e);
            if (ctx.shooterRemHpSet[eIdx] == 0)
            {
                ctx.shooterRemHpSet[eIdx] = 1;
                ctx.shooterRemHpVal[eIdx] = ctx.state.hpAfterReply[eIdx];
            }
            if (ctx.shooterRemHpVal[eIdx] <= 0.0)
                return;

            const bool shooterSpotted = isRetaliationTargetSpotted(ctx, ep, firingTile);
            const TerrainDefenseRule eDef = self.m_local.defense ? self.m_local.defense(e, firingTile) : TerrainDefenseRule{};
            const MilliFunds initialRemRealized = remRealized;
            MilliFunds waveVisibleNet = 0;
            MilliFunds waveTotalNet = 0;
            std::vector<WaveRetShot> waveShots;
            double simShooterHp = ctx.shooterRemHpVal[eIdx];
            while (simShooterHp > 0.0)
            {
                int bestIdx = -1;
                RetaliatorShotCandidate bestShot;
                const MilliFunds remForBlindSpot = std::max<MilliFunds>(0, initialRemRealized - waveVisibleNet);
                for (std::size_t ri = 0; ri < ctx.readyUnits.size(); ++ri)
                {
                    const RetaliatorShotCandidate cand = scoreRetaliatorOnTarget(
                        ctx, e, ep, firingTile, eDef, shooterSpotted, simShooterHp, remForBlindSpot, ri, bestShot.net);
                    if (cand.valid)
                    {
                        bestIdx = static_cast<int>(ri);
                        bestShot = cand;
                    }
                }
                if (bestIdx < 0 || !bestShot.valid)
                    break;
                commitRetaliationShot(
                    ctx, e, static_cast<std::size_t>(bestIdx), bestShot,
                    waveShots, waveTotalNet, waveVisibleNet, simShooterHp);
                if (waveVisibleNet > initialRemRealized)
                    break;
            }
            finalizeRetaliationWave(
                ctx, e, initialRemRealized, remRealized, isVacateStrike,
                simShooterHp, waveTotalNet, waveVisibleNet, waveShots);
        }

        static std::size_t f1DsuFind(std::vector<std::size_t> & parent, std::size_t x)
        {
            while (parent[x] != x)
            {
                parent[x] = parent[parent[x]];
                x = parent[x];
            }
            return x;
        }

        static void f1DsuUnite(std::vector<std::size_t> & parent, std::size_t a, std::size_t b)
        {
            const std::size_t ra = f1DsuFind(parent, a);
            const std::size_t rb = f1DsuFind(parent, b);
            if (ra != rb)
                parent[rb] = ra;
        }

        struct CoupledRetArc
        {
            std::size_t ri{0};
            std::size_t ai{0};
            std::int64_t cap{0};
            MilliFunds unitProfitFull{0};
            bool consumesMelee{false};
        };

        static bool coupledArcHigherProfit(
            std::span<const CoupledRetArc> arcs, std::size_t a, std::size_t b)
        {
            if (arcs[a].unitProfitFull != arcs[b].unitProfitFull)
                return arcs[a].unitProfitFull > arcs[b].unitProfitFull;
            return arcs[a].ri < arcs[b].ri;
        }

        static MilliFunds evalCoupledTargetProfit(
            std::span<const CoupledRetArc> arcs,
            std::span<const std::size_t> sortedCurArcs,
            std::size_t excludeArc,
            std::size_t includeArc)
        {
            const bool hasIncl = includeArc < arcs.size();
            bool inclConsumed = !hasIncl;
            std::int64_t remCap = TeamValueDetail::BIPARTITE_FLOW_SCALE;
            MilliFunds sum = 0;
            for (const std::size_t idx : sortedCurArcs)
            {
                if (remCap <= 0)
                    break;
                if (idx == excludeArc)
                    continue;
                if (!inclConsumed && coupledArcHigherProfit(arcs, includeArc, idx))
                {
                    const std::int64_t usedIncl = std::min(remCap, arcs[includeArc].cap);
                    if (usedIncl > 0)
                    {
                        checkedAdd(sum, (arcs[includeArc].unitProfitFull * usedIncl) / TeamValueDetail::BIPARTITE_FLOW_SCALE);
                        remCap -= usedIncl;
                    }
                    inclConsumed = true;
                    if (remCap <= 0)
                        break;
                }
                const std::int64_t used = std::min(remCap, arcs[idx].cap);
                if (used <= 0)
                    continue;
                checkedAdd(sum, (arcs[idx].unitProfitFull * used) / TeamValueDetail::BIPARTITE_FLOW_SCALE);
                remCap -= used;
            }
            if (!inclConsumed && remCap > 0)
            {
                const std::int64_t usedIncl = std::min(remCap, arcs[includeArc].cap);
                if (usedIncl > 0)
                    checkedAdd(sum, (arcs[includeArc].unitProfitFull * usedIncl) / TeamValueDetail::BIPARTITE_FLOW_SCALE);
            }
            return sum;
        }

        static void insertCoupledArcSorted(
            std::span<const CoupledRetArc> arcs, std::vector<std::size_t> & list, std::size_t arcIdx)
        {
            auto it = list.begin();
            while (it != list.end() && coupledArcHigherProfit(arcs, *it, arcIdx))
                ++it;
            list.insert(it, arcIdx);
        }

        struct CoupledResidualEdge
        {
            std::size_t u{0};
            std::size_t v{0};
            MilliFunds cost{0};
            std::size_t arcIdx{0};
            std::size_t subR{0};
        };

        static bool tryApplyCoupledTrial(
            std::size_t rCount,
            std::size_t aCount,
            std::span<const CoupledRetArc> arcs,
            std::span<const int> rightMaxMelee,
            std::span<const std::size_t> trialAssigned,
            MilliFunds curTotal,
            std::vector<std::size_t> & assignedArc,
            std::vector<std::vector<std::size_t>> & rightArcs,
            std::vector<int> & rightMeleeUsed,
            std::vector<MilliFunds> & rightVal,
            MilliFunds & totalOut)
        {
            constexpr std::size_t NO_ARC = std::numeric_limits<std::size_t>::max();
            std::vector<std::vector<std::size_t>> nextRightArcs(aCount);
            std::vector<int> nextMelee(aCount, 0);
            for (std::size_t ri = 0; ri < rCount; ++ri)
            {
                const std::size_t idx = trialAssigned[ri];
                if (idx == NO_ARC)
                    continue;
                const auto & a = arcs[idx];
                if (a.consumesMelee)
                {
                    ++nextMelee[a.ai];
                    if (nextMelee[a.ai] > rightMaxMelee[a.ai])
                        return false;
                }
                insertCoupledArcSorted(arcs, nextRightArcs[a.ai], idx);
            }
            std::vector<MilliFunds> nextRightVal(aCount, 0);
            MilliFunds nextTotal = 0;
            for (std::size_t ai = 0; ai < aCount; ++ai)
            {
                if (!nextRightArcs[ai].empty())
                    nextRightVal[ai] = evalCoupledTargetProfit(arcs, nextRightArcs[ai], NO_ARC, NO_ARC);
                nextTotal += nextRightVal[ai];
            }
            if (nextTotal <= curTotal)
                return false;
            assignedArc.assign(trialAssigned.begin(), trialAssigned.end());
            rightArcs = std::move(nextRightArcs);
            rightMeleeUsed = std::move(nextMelee);
            rightVal = std::move(nextRightVal);
            totalOut = nextTotal;
            return true;
        }

        // Exact 1-shot-per-retaliator submodular greedy + zero-cap Bellman-Ford arbitrary K-hop path and K-cycle polish.
        static void assignCoupledRetaliators(
            std::size_t rCount,
            std::size_t aCount,
            std::span<const CoupledRetArc> arcs,
            std::span<const int> rightMaxMelee,
            std::vector<int> & bestAiForR)
        {
            constexpr std::size_t NO_ARC = std::numeric_limits<std::size_t>::max();
            constexpr MilliFunds INF_COST_DIV = 4;
            constexpr MilliFunds INF_COST = std::numeric_limits<MilliFunds>::max() / INF_COST_DIV;
            bestAiForR.assign(rCount, -1);
            if (rCount == 0 || aCount == 0 || arcs.empty())
                return;

            std::vector<std::vector<std::size_t>> leftAdj(rCount);
            std::vector<std::vector<std::size_t>> rightCandArcs(aCount);
            for (std::size_t idx = 0; idx < arcs.size(); ++idx)
            {
                const auto & a = arcs[idx];
                if (a.ri >= rCount || a.ai >= aCount || a.cap <= 0 || a.unitProfitFull <= 0)
                    continue;
                if (a.consumesMelee && rightMaxMelee[a.ai] <= 0)
                    continue;
                leftAdj[a.ri].push_back(idx);
                rightCandArcs[a.ai].push_back(idx);
            }
            std::vector<std::size_t> assignedArc(rCount, NO_ARC);
            std::vector<std::vector<std::size_t>> rightArcs(aCount);
            std::vector<int> rightMeleeUsed(aCount, 0);
            std::vector<MilliFunds> rightVal(aCount, 0);
            MilliFunds curTotal = 0;

            for (;;)
            {
                MilliFunds bestGain = 0;
                std::size_t bestR = NO_ARC;
                std::size_t bestIdx = NO_ARC;
                MilliFunds bestNewVal = 0;
                for (std::size_t ri = 0; ri < rCount; ++ri)
                {
                    if (assignedArc[ri] != NO_ARC)
                        continue;
                    for (const std::size_t idx : leftAdj[ri])
                    {
                        const auto & a = arcs[idx];
                        if (a.consumesMelee && rightMeleeUsed[a.ai] >= rightMaxMelee[a.ai])
                            continue;
                        const MilliFunds nv = evalCoupledTargetProfit(arcs, rightArcs[a.ai], NO_ARC, idx);
                        const MilliFunds gain = nv - rightVal[a.ai];
                        if (gain > bestGain)
                        {
                            bestGain = gain;
                            bestR = ri;
                            bestIdx = idx;
                            bestNewVal = nv;
                        }
                    }
                }
                if (bestGain <= 0 || bestR == NO_ARC)
                    break;
                assignedArc[bestR] = bestIdx;
                const auto & chosen = arcs[bestIdx];
                insertCoupledArcSorted(arcs, rightArcs[chosen.ai], bestIdx);
                if (chosen.consumesMelee)
                    ++rightMeleeUsed[chosen.ai];
                curTotal += bestNewVal - rightVal[chosen.ai];
                rightVal[chosen.ai] = bestNewVal;
            }

            std::vector<std::size_t> assignedList;
            std::vector<CoupledResidualEdge> edges;
            std::vector<MilliFunds> dist;
            std::vector<std::size_t> parentNode;
            std::vector<std::size_t> parentEdge;
            std::vector<MilliFunds> distPrev;
            std::vector<std::size_t> parentNodePrev;
            std::vector<std::size_t> parentEdgePrev;
            std::vector<std::size_t> trialAssigned;
            std::vector<std::uint8_t> seenNode;
            std::vector<std::pair<MilliFunds, std::size_t>> improvingSinks;

            for (;;)
            {
                assignedList.clear();
                for (std::size_t ri = 0; ri < rCount; ++ri)
                {
                    if (assignedArc[ri] != NO_ARC)
                        assignedList.push_back(ri);
                }
                const std::size_t mCount = assignedList.size();
                const std::size_t vCount = 1 + mCount + aCount;
                edges.clear();
                // 1. SRC -> node(i): vacate r_i from a(r_i), optionally backfilling with best unassigned retaliator.
                for (std::size_t i = 0; i < mCount; ++i)
                {
                    const std::size_t ri = assignedList[i];
                    const std::size_t oldIdx = assignedArc[ri];
                    const std::size_t oldAi = arcs[oldIdx].ai;
                    const int oldMelee = static_cast<int>(arcs[oldIdx].consumesMelee);
                    MilliFunds bestGain = evalCoupledTargetProfit(arcs, rightArcs[oldAi], oldIdx, NO_ARC) - rightVal[oldAi];
                    std::size_t bestSubR = NO_ARC;
                    std::size_t bestSubIdx = NO_ARC;
                    for (const std::size_t subIdx : rightCandArcs[oldAi])
                    {
                        const std::size_t subR = arcs[subIdx].ri;
                        if (subR == ri || assignedArc[subR] != NO_ARC)
                            continue;
                        const int meleeAfter = rightMeleeUsed[oldAi] - oldMelee + static_cast<int>(arcs[subIdx].consumesMelee);
                        if (meleeAfter > rightMaxMelee[oldAi])
                            continue;
                        const MilliFunds gain = evalCoupledTargetProfit(arcs, rightArcs[oldAi], oldIdx, subIdx) - rightVal[oldAi];
                        if (gain > bestGain)
                        {
                            bestGain = gain;
                            bestSubR = subR;
                            bestSubIdx = subIdx;
                        }
                    }
                    edges.push_back({0, 1 + i, -bestGain, bestSubIdx, bestSubR});
                }
                // 2. SRC -> snk(t): direct fill by best unassigned retaliator onto a target with free capacity.
                for (std::size_t t = 0; t < aCount; ++t)
                {
                    MilliFunds bestGain = 0;
                    std::size_t bestSubR = NO_ARC;
                    std::size_t bestSubIdx = NO_ARC;
                    for (const std::size_t subIdx : rightCandArcs[t])
                    {
                        const std::size_t subR = arcs[subIdx].ri;
                        if (assignedArc[subR] != NO_ARC)
                            continue;
                        if (arcs[subIdx].consumesMelee && rightMeleeUsed[t] >= rightMaxMelee[t])
                            continue;
                        const MilliFunds gain = evalCoupledTargetProfit(arcs, rightArcs[t], NO_ARC, subIdx) - rightVal[t];
                        if (gain > bestGain)
                        {
                            bestGain = gain;
                            bestSubR = subR;
                            bestSubIdx = subIdx;
                        }
                    }
                    if (bestGain > 0 && bestSubR != NO_ARC)
                        edges.push_back({0, 1 + mCount + t, -bestGain, bestSubIdx, bestSubR});
                }
                // 3. node(i) -> node(j) (a_i != a_j) and node(i) -> snk(t) (t != a_i).
                for (std::size_t i = 0; i < mCount; ++i)
                {
                    const std::size_t ri = assignedList[i];
                    const std::size_t ai = arcs[assignedArc[ri]].ai;
                    for (std::size_t j = 0; j < mCount; ++j)
                    {
                        if (i == j)
                            continue;
                        const std::size_t rj = assignedList[j];
                        const std::size_t oldJ = assignedArc[rj];
                        const std::size_t aj = arcs[oldJ].ai;
                        if (aj == ai)
                            continue;
                        const int oldJMelee = static_cast<int>(arcs[oldJ].consumesMelee);
                        bool hasCand = false;
                        MilliFunds bestGain = std::numeric_limits<MilliFunds>::min();
                        std::size_t bestCand = NO_ARC;
                        for (const std::size_t candIdx : leftAdj[ri])
                        {
                            if (arcs[candIdx].ai != aj)
                                continue;
                            const int meleeAfter = rightMeleeUsed[aj] - oldJMelee + static_cast<int>(arcs[candIdx].consumesMelee);
                            if (meleeAfter > rightMaxMelee[aj])
                                continue;
                            const MilliFunds gain = evalCoupledTargetProfit(arcs, rightArcs[aj], oldJ, candIdx) - rightVal[aj];
                            if (!hasCand || gain > bestGain)
                            {
                                hasCand = true;
                                bestGain = gain;
                                bestCand = candIdx;
                            }
                        }
                        if (hasCand)
                            edges.push_back({1 + i, 1 + j, -bestGain, bestCand, NO_ARC});
                    }
                    for (const std::size_t candIdx : leftAdj[ri])
                    {
                        const std::size_t t = arcs[candIdx].ai;
                        if (t == ai)
                            continue;
                        if (arcs[candIdx].consumesMelee && rightMeleeUsed[t] >= rightMaxMelee[t])
                            continue;
                        const MilliFunds gain = evalCoupledTargetProfit(arcs, rightArcs[t], NO_ARC, candIdx) - rightVal[t];
                        edges.push_back({1 + i, 1 + mCount + t, -gain, candIdx, NO_ARC});
                    }
                }

                dist.assign(vCount, INF_COST);
                parentNode.assign(vCount, NO_ARC);
                parentEdge.assign(vCount, NO_ARC);
                dist[0] = 0;
                for (std::size_t pass = 0; pass + 1 < vCount; ++pass)
                {
                    bool anyRelax = false;
                    for (std::size_t ei = 0; ei < edges.size(); ++ei)
                    {
                        const auto & e = edges[ei];
                        if (dist[e.u] >= INF_COST)
                            continue;
                        const MilliFunds nd = dist[e.u] + e.cost;
                        if (nd < dist[e.v])
                        {
                            dist[e.v] = nd;
                            parentNode[e.v] = e.u;
                            parentEdge[e.v] = ei;
                            anyRelax = true;
                        }
                    }
                    if (!anyRelax)
                        break;
                }
                distPrev = dist;
                parentNodePrev = parentNode;
                parentEdgePrev = parentEdge;

                bool improved = false;
                // Detect and apply any positive-gain K-cycle (negative-cost cycle on the V-th Bellman-Ford pass).
                for (std::size_t ei = 0; ei < edges.size() && !improved; ++ei)
                {
                    const auto & e = edges[ei];
                    if (dist[e.u] >= INF_COST || dist[e.u] + e.cost >= dist[e.v])
                        continue;
                    dist[e.v] = dist[e.u] + e.cost;
                    parentNode[e.v] = e.u;
                    parentEdge[e.v] = ei;
                    std::size_t cur = e.v;
                    for (std::size_t step = 0; step < vCount && cur != NO_ARC; ++step)
                        cur = parentNode[cur];
                    if (cur == NO_ARC || cur == 0 || cur > mCount)
                        continue;
                    trialAssigned = assignedArc;
                    std::size_t walk = cur;
                    bool validCyc = true;
                    seenNode.assign(vCount, 0);
                    do
                    {
                        if (walk == NO_ARC || walk == 0 || walk > mCount || seenNode[walk] != 0)
                        {
                            validCyc = false;
                            break;
                        }
                        seenNode[walk] = 1;
                        const std::size_t pe = parentEdge[walk];
                        if (pe == NO_ARC)
                        {
                            validCyc = false;
                            break;
                        }
                        const auto & ce = edges[pe];
                        if (ce.u == 0 || ce.u > mCount || ce.arcIdx == NO_ARC)
                        {
                            validCyc = false;
                            break;
                        }
                        trialAssigned[assignedList[ce.u - 1]] = ce.arcIdx;
                        walk = ce.u;
                    } while (walk != cur);
                    if (validCyc &&
                        tryApplyCoupledTrial(rCount, aCount, arcs, rightMaxMelee, trialAssigned, curTotal,
                                             assignedArc, rightArcs, rightMeleeUsed, rightVal, curTotal))
                    {
                        improved = true;
                    }
                }
                if (improved)
                    continue;

                // Apply best positive-gain K-hop augmenting path SRC -> ... -> snk(t).
                improvingSinks.clear();
                for (std::size_t t = 0; t < aCount; ++t)
                {
                    const std::size_t snk = 1 + mCount + t;
                    if (distPrev[snk] < 0)
                        improvingSinks.emplace_back(distPrev[snk], snk);
                }
                std::ranges::sort(improvingSinks);
                for (const auto & [snkCost, snk] : improvingSinks)
                {
                    (void)snkCost;
                    trialAssigned = assignedArc;
                    seenNode.assign(vCount, 0);
                    std::size_t walk = snk;
                    bool validPath = true;
                    while (walk != 0)
                    {
                        if (walk == NO_ARC || seenNode[walk] != 0)
                        {
                            validPath = false;
                            break;
                        }
                        seenNode[walk] = 1;
                        const std::size_t pe = parentEdgePrev[walk];
                        if (pe == NO_ARC)
                        {
                            validPath = false;
                            break;
                        }
                        const auto & peEdge = edges[pe];
                        if (peEdge.u == 0)
                        {
                            if (peEdge.subR != NO_ARC && peEdge.arcIdx != NO_ARC)
                                trialAssigned[peEdge.subR] = peEdge.arcIdx;
                        }
                        else if (peEdge.u <= mCount && peEdge.arcIdx != NO_ARC)
                        {
                            trialAssigned[assignedList[peEdge.u - 1]] = peEdge.arcIdx;
                        }
                        else
                        {
                            validPath = false;
                            break;
                        }
                        walk = peEdge.u;
                    }
                    if (validPath &&
                        tryApplyCoupledTrial(rCount, aCount, arcs, rightMaxMelee, trialAssigned, curTotal,
                                             assignedArc, rightArcs, rightMeleeUsed, rightVal, curTotal))
                    {
                        improved = true;
                        break;
                    }
                }
                if (!improved)
                    break;
            }

            for (std::size_t ri = 0; ri < rCount; ++ri)
            {
                if (assignedArc[ri] != NO_ARC)
                    bestAiForR[ri] = static_cast<int>(arcs[assignedArc[ri]].ai);
            }
        }

        static int countOpenF1MeleeSquares(const F1RetaliationCtx & ctx, TilePoint firingTile)
        {
            int openCount = 0;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const TilePoint adj{firingTile.x + step.dx, firingTile.y + step.dy};
                if (adj.x < 0 || adj.x >= ctx.self.m_local.width || adj.y < 0 || adj.y >= ctx.self.m_local.height)
                    continue;
                if (std::ranges::find(ctx.claimedF1Squares, adj) != ctx.claimedF1Squares.end())
                    continue;
                bool open = canFriendlyVacateF1Square(ctx, adj, NO_UNIT);
                if (!open)
                {
                    for (const auto & r : ctx.readyUnits)
                    {
                        if (!r.used && r.canMoveAndFire && r.maxR == 1 && r.pos == adj)
                        {
                            open = true;
                            break;
                        }
                    }
                }
                if (open)
                    ++openCount;
            }
            return openCount;
        }

        // Order-independent capacity-aware retaliation assignment for coupled target components.
        static void retaliateCoupledComponent(
            F1RetaliationCtx & ctx,
            std::span<RetaliationTargetSpec> targets,
            const std::vector<std::size_t> & compIndices)
        {
            const auto & self = ctx.self;
            const std::size_t k = compIndices.size();
            const std::size_t rCount = ctx.readyUnits.size();
            struct TargetWaveState
            {
                std::size_t targetIdx{0};
                int e{NO_UNIT};
                TilePoint firingTile{INVALID_TILE};
                TerrainDefenseRule eDef{};
                bool spotted{false};
                bool isVacate{false};
                MilliFunds initialRem{0};
                double simHp{0.0};
                MilliFunds waveTotalNet{0};
                MilliFunds waveVisibleNet{0};
                std::vector<WaveRetShot> shots;
            };
            std::vector<TargetWaveState> states;
            states.reserve(k);
            for (const std::size_t ti : compIndices)
            {
                const auto & spec = targets[ti];
                const std::size_t eIdx = static_cast<std::size_t>(spec.ki);
                const auto & ep = self.m_local.units[eIdx];
                if (ctx.shooterRemHpSet[eIdx] == 0)
                {
                    ctx.shooterRemHpSet[eIdx] = 1;
                    ctx.shooterRemHpVal[eIdx] = ctx.state.hpAfterReply[eIdx];
                }
                const MilliFunds remVal = spec.remRealizedPtr != nullptr ? *spec.remRealizedPtr : spec.localRealized;
                states.push_back(TargetWaveState{
                    ti, spec.ki, spec.firingTile,
                    self.m_local.defense ? self.m_local.defense(spec.ki, spec.firingTile) : TerrainDefenseRule{},
                    isRetaliationTargetSpotted(ctx, ep, spec.firingTile),
                    spec.isVacateStrike, remVal, ctx.shooterRemHpVal[eIdx], 0, 0, {}});
            }

            std::vector<CoupledRetArc> coupledArcs;
            std::vector<int> rightMaxMelee;
            std::vector<int> bestAiForR;
            std::vector<std::size_t> activeLocal;
            std::vector<std::vector<RetaliatorShotCandidate>> shotTable;
            for (std::size_t pass = 0; pass < rCount; ++pass)
            {
                activeLocal.clear();
                for (std::size_t li = 0; li < states.size(); ++li)
                {
                    if (states[li].simHp > 0.0 && states[li].waveVisibleNet <= states[li].initialRem)
                        activeLocal.push_back(li);
                }
                if (activeLocal.empty())
                    break;
                const std::size_t aCount = activeLocal.size();
                coupledArcs.clear();
                rightMaxMelee.assign(aCount, 0);
                shotTable.assign(aCount, std::vector<RetaliatorShotCandidate>(rCount));
                for (std::size_t ai = 0; ai < aCount; ++ai)
                {
                    const auto & st = states[activeLocal[ai]];
                    const auto & ep = self.m_local.units[static_cast<std::size_t>(st.e)];
                    const MilliFunds liveCap = combatCapitalLoss(ep.replacementCost, st.simHp, 0.0);
                    if (liveCap <= 0)
                        continue;
                    rightMaxMelee[ai] = countOpenF1MeleeSquares(ctx, st.firingTile);
                    const MilliFunds remBlind = std::max<MilliFunds>(0, st.initialRem - st.waveVisibleNet);
                    for (std::size_t ri = 0; ri < rCount; ++ri)
                    {
                        if (ctx.readyUnits[ri].used)
                            continue;
                        const RetaliatorShotCandidate cand = scoreRetaliatorOnTarget(
                            ctx, st.e, ep, st.firingTile, st.eDef, st.spotted, st.simHp, remBlind, ri, 0);
                        if (!cand.valid)
                            continue;
                        shotTable[ai][ri] = cand;
                        const double frac = std::min(1.0, static_cast<double>(cand.eLoss) / static_cast<double>(liveCap));
                        const std::int64_t cap = std::clamp<std::int64_t>(
                            std::llround(frac * static_cast<double>(TeamValueDetail::BIPARTITE_FLOW_SCALE)),
                            1, TeamValueDetail::BIPARTITE_FLOW_SCALE);
                        const MilliFunds unitProf = static_cast<MilliFunds>(
                            (static_cast<__int128>(cand.net) *
                             static_cast<__int128>(TeamValueDetail::BIPARTITE_FLOW_SCALE)) /
                            static_cast<__int128>(cap));
                        if (unitProf > 0)
                            coupledArcs.push_back({ri, ai, cap, unitProf, ctx.readyUnits[ri].canMoveAndFire && ctx.readyUnits[ri].maxR == 1});
                    }
                }
                if (coupledArcs.empty())
                    break;
                assignCoupledRetaliators(rCount, aCount, coupledArcs, rightMaxMelee, bestAiForR);
                struct AssignedShot
                {
                    std::size_t ri{0};
                    std::size_t localIdx{0};
                    MilliFunds net{0};
                };
                std::vector<AssignedShot> assigned;
                for (std::size_t ri = 0; ri < rCount; ++ri)
                {
                    if (bestAiForR[ri] < 0)
                        continue;
                    const std::size_t ai = static_cast<std::size_t>(bestAiForR[ri]);
                    assigned.push_back({ri, activeLocal[ai], shotTable[ai][ri].net});
                }
                if (assigned.empty())
                    break;
                std::sort(assigned.begin(), assigned.end(), [&](const AssignedShot & a, const AssignedShot & b) {
                    if (a.net != b.net)
                        return a.net > b.net;
                    if (states[a.localIdx].e != states[b.localIdx].e)
                        return states[a.localIdx].e < states[b.localIdx].e;
                    return ctx.readyUnits[a.ri].ki < ctx.readyUnits[b.ri].ki;
                });
                int committed = 0;
                for (const auto & asg : assigned)
                {
                    auto & st = states[asg.localIdx];
                    if (ctx.readyUnits[asg.ri].used || st.simHp <= 0.0 || st.waveVisibleNet > st.initialRem)
                        continue;
                    const auto & ep = self.m_local.units[static_cast<std::size_t>(st.e)];
                    const MilliFunds remBlind = std::max<MilliFunds>(0, st.initialRem - st.waveVisibleNet);
                    const RetaliatorShotCandidate liveCand = scoreRetaliatorOnTarget(
                        ctx, st.e, ep, st.firingTile, st.eDef, st.spotted, st.simHp, remBlind, asg.ri, 0);
                    if (!liveCand.valid)
                        continue;
                    commitRetaliationShot(
                        ctx, st.e, asg.ri, liveCand,
                        st.shots, st.waveTotalNet, st.waveVisibleNet, st.simHp);
                    ++committed;
                }
                if (committed == 0)
                    break;
            }
            for (auto & st : states)
            {
                auto & spec = targets[st.targetIdx];
                MilliFunds & remRef = spec.remRealizedPtr != nullptr ? *spec.remRealizedPtr : spec.localRealized;
                finalizeRetaliationWave(
                    ctx, st.e, st.initialRem, remRef, st.isVacate,
                    st.simHp, st.waveTotalNet, st.waveVisibleNet, st.shots);
            }
        }

        static void retaliateAgainstBatch(
            F1RetaliationCtx & ctx, std::span<RetaliationTargetSpec> targets)
        {
            if (targets.empty())
                return;
            std::sort(targets.begin(), targets.end(), [](const RetaliationTargetSpec & a, const RetaliationTargetSpec & b) {
                if (a.ki != b.ki)
                    return a.ki < b.ki;
                if (a.firingTile.y != b.firingTile.y)
                    return a.firingTile.y < b.firingTile.y;
                if (a.firingTile.x != b.firingTile.x)
                    return a.firingTile.x < b.firingTile.x;
                return static_cast<int>(a.isVacateStrike) < static_cast<int>(b.isVacateStrike);
            });
            if (targets.size() == 1)
            {
                MilliFunds & remRef = targets[0].remRealizedPtr != nullptr
                    ? *targets[0].remRealizedPtr : targets[0].localRealized;
                retaliateAgainst(ctx, targets[0].ki, targets[0].firingTile, remRef, targets[0].isVacateStrike);
                return;
            }

            const auto & self = ctx.self;
            const std::size_t n = targets.size();
            const std::size_t rCount = ctx.readyUnits.size();
            std::vector<std::size_t> parent(n);
            for (std::size_t i = 0; i < n; ++i)
                parent[i] = i;
            std::vector<std::size_t> firstTargetForR(rCount, n);
            std::vector<std::pair<TilePoint, std::size_t>> claimedSqOwner;
            for (std::size_t ti = 0; ti < n; ++ti)
            {
                const auto & spec = targets[ti];
                if (spec.ki < 0 || static_cast<std::size_t>(spec.ki) >= self.m_local.units.size() ||
                    spec.firingTile == INVALID_TILE)
                {
                    continue;
                }
                const std::size_t eIdx = static_cast<std::size_t>(spec.ki);
                const auto & ep = self.m_local.units[eIdx];
                if (!ep.present || ep.enemy == ctx.forEnemy || ep.replacementCost <= 0)
                    continue;
                const double simHp = (ctx.shooterRemHpSet[eIdx] != 0)
                    ? ctx.shooterRemHpVal[eIdx] : ctx.state.hpAfterReply[eIdx];
                if (simHp <= 0.0)
                    continue;
                const bool spotted = isRetaliationTargetSpotted(ctx, ep, spec.firingTile);
                const TerrainDefenseRule eDef = self.m_local.defense
                    ? self.m_local.defense(spec.ki, spec.firingTile) : TerrainDefenseRule{};
                const MilliFunds remVal = spec.remRealizedPtr != nullptr ? *spec.remRealizedPtr : spec.localRealized;
                for (std::size_t ri = 0; ri < rCount; ++ri)
                {
                    if (ctx.readyUnits[ri].used)
                        continue;
                    const RetaliatorShotCandidate cand = scoreRetaliatorOnTarget(
                        ctx, spec.ki, ep, spec.firingTile, eDef, spotted, simHp, remVal, ri, 0);
                    if (!cand.valid)
                        continue;
                    if (firstTargetForR[ri] < n)
                        f1DsuUnite(parent, firstTargetForR[ri], ti);
                    else
                        firstTargetForR[ri] = ti;
                    if (cand.fireSq != INVALID_TILE)
                    {
                        bool seenSq = false;
                        for (const auto & [sq, ownerTi] : claimedSqOwner)
                        {
                            if (sq == cand.fireSq)
                            {
                                f1DsuUnite(parent, ownerTi, ti);
                                seenSq = true;
                                break;
                            }
                        }
                        if (!seenSq)
                            claimedSqOwner.emplace_back(cand.fireSq, ti);
                    }
                }
            }

            std::vector<std::vector<std::size_t>> comps(n);
            for (std::size_t ti = 0; ti < n; ++ti)
                comps[f1DsuFind(parent, ti)].push_back(ti);
            for (const auto & comp : comps)
            {
                if (comp.empty())
                    continue;
                if (comp.size() == 1)
                {
                    auto & spec = targets[comp[0]];
                    MilliFunds & remRef = spec.remRealizedPtr != nullptr ? *spec.remRealizedPtr : spec.localRealized;
                    retaliateAgainst(ctx, spec.ki, spec.firingTile, remRef, spec.isVacateStrike);
                }
                else
                {
                    retaliateCoupledComponent(ctx, targets, comp);
                }
            }
        }

        static std::tuple<std::uint32_t, bool, bool> collectVacateUnitsAndOcc(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & localState,
            bool forEnemy,
            std::uint32_t occVictimGen, std::uint32_t occAttackerGen,
            std::vector<std::uint32_t> & occVGenGrid, std::vector<int> & occVKiGrid,
            std::vector<std::uint32_t> & occAGenGrid, std::vector<int> & occAKiGrid,
            std::vector<VacateFriendlyVictim> & victims,
            std::vector<TilePoint> & deadVictimTiles,
            std::vector<int> & deadVictimKis,
            std::vector<VacateEnemyUnit> & attackers)
        {
            for (std::size_t ki = 0; ki < self.m_local.units.size(); ++ki)
            {
                const auto & up = self.m_local.units[ki];
                const TilePoint pos = localState.posAfterReply[ki];
                const double hp = localState.hpAfterReply[ki];
                if (up.enemy == forEnemy)
                {
                    if (!up.present && localState.actorSlotForKi[ki] == NO_UNIT)
                        continue;
                    if (pos == INVALID_TILE)
                        continue;
                    if (hp <= 0.0)
                    {
                        deadVictimTiles.push_back(pos);
                        deadVictimKis.push_back(static_cast<int>(ki));
                        continue;
                    }
                    if (localState.isLoadBundled[ki] != 0)
                        continue;
                    bool directCounter = up.movement > 0;
                    if (ki < self.m_knowledge.units().size())
                        directCounter = self.m_knowledge.units()[ki].hasWeapons && self.m_knowledge.units()[ki].minRange <= 1;
                    victims.push_back({static_cast<int>(ki), pos, hp, up.replacementCost, up.loadedCargoCost, directCounter});
                }
                else
                {
                    if (!up.present || hp <= 0.0 || pos == INVALID_TILE)
                        continue;
                    const int minR = ki < self.m_knowledge.units().size()
                        ? std::max(1, self.m_knowledge.units()[ki].minRange) : 1;
                    const bool det = localState.isDeterredShooter[ki] != 0;
                    attackers.push_back({
                        static_cast<int>(ki), pos, hp, std::max(0, up.movement), UnifiedTeamEvaluator::pawnTravelGrid(up), minR,
                        up.replacementCost, self.unitCanMoveAndFire(static_cast<int>(ki)),
                        !det && localState.e0FiringTile[ki] != INVALID_TILE, det,
                        !det ? localState.e0ShotNet[ki] : 0});
                }
            }
            if (victims.empty() || attackers.empty())
                return {0, false, false};

            std::uint32_t vacIdxGen = 0;
            bool dupV = false;
            bool dupA = false;
            if (self.m_fast && self.m_cellCount > 0)
            {
                if (++self.m_fast->curVacIdxGen == 0)
                {
                    std::fill(self.m_fast->vacFriendlyIdxGen.begin(), self.m_fast->vacFriendlyIdxGen.end(), 0);
                    std::fill(self.m_fast->vacEnemyIdxGen.begin(), self.m_fast->vacEnemyIdxGen.end(), 0);
                    self.m_fast->curVacIdxGen = 1;
                }
                vacIdxGen = self.m_fast->curVacIdxGen;
            }
            for (std::size_t fi = 0; fi < victims.size(); ++fi)
            {
                const TilePoint p = victims[fi].pos;
                if (p.x >= 0 && p.x < self.m_local.width && p.y >= 0 && p.y < self.m_local.height)
                {
                    const std::size_t c = static_cast<std::size_t>(p.y) * static_cast<std::size_t>(self.m_local.width) +
                        static_cast<std::size_t>(p.x);
                    occVGenGrid[c] = occVictimGen;
                    occVKiGrid[c] = victims[fi].ki;
                    if (vacIdxGen != 0)
                    {
                        if (self.m_fast->vacFriendlyIdxGen[c] == vacIdxGen)
                            dupV = true;
                        self.m_fast->vacFriendlyIdxGen[c] = vacIdxGen;
                        self.m_fast->vacFriendlyIdx[c] = fi;
                    }
                }
            }
            for (std::size_t ei = 0; ei < attackers.size(); ++ei)
            {
                const TilePoint p = attackers[ei].pos;
                if (p.x >= 0 && p.x < self.m_local.width && p.y >= 0 && p.y < self.m_local.height)
                {
                    const std::size_t c = static_cast<std::size_t>(p.y) * static_cast<std::size_t>(self.m_local.width) +
                        static_cast<std::size_t>(p.x);
                    occAGenGrid[c] = occAttackerGen;
                    occAKiGrid[c] = attackers[ei].ki;
                    if (vacIdxGen != 0)
                    {
                        if (self.m_fast->vacEnemyIdxGen[c] == vacIdxGen)
                            dupA = true;
                        self.m_fast->vacEnemyIdxGen[c] = vacIdxGen;
                        self.m_fast->vacEnemyIdx[c] = ei;
                    }
                }
            }
            return {vacIdxGen, vacIdxGen != 0 && !dupV, vacIdxGen != 0 && !dupA};
        }

        static void selectVacateStrikes(
            const UnifiedTeamEvaluator & self,
            std::span<const VacateEnemyUnit> attackers,
            std::span<const VacateFriendlyVictim> victims,
            std::vector<VacateStrikeCandidate> & strikes,
            VacateRetaliationResult & out)
        {
            std::stable_sort(strikes.begin(), strikes.end(), [&](const VacateStrikeCandidate & a, const VacateStrikeCandidate & b) {
                if (a.netGain != b.netGain)
                    return a.netGain > b.netGain;
                return std::tuple{a.openedTile.y, a.openedTile.x, attackers[a.attackerIdx].ki, victims[a.victimIdx].ki} <
                    std::tuple{b.openedTile.y, b.openedTile.x, attackers[b.attackerIdx].ki, victims[b.victimIdx].ki};
            });
            std::vector<std::uint8_t> attUsed(attackers.size(), 0);
            std::vector<TilePoint> openedUsed;
            FlatIntMap<std::size_t> attackerIndex;
            for (std::size_t i = 0; i < attackers.size(); ++i)
                attackerIndex[attackers[i].ki] = i;
            std::vector<double> victimRemHp(victims.size(), 0.0);
            for (std::size_t i = 0; i < victims.size(); ++i)
                victimRemHp[i] = victims[i].hp;

            for (auto & st : strikes)
            {
                if (attUsed[st.attackerIdx] != 0 || victimRemHp[st.victimIdx] <= 0.0)
                    continue;
                bool killerBusy = false;
                for (const std::size_t kIdx : st.killerEnemyIndices)
                {
                    if (kIdx < attackers.size() && attUsed[kIdx] != 0)
                    {
                        killerBusy = true;
                        break;
                    }
                }
                for (const std::size_t oIdx : st.occEnemyIndices)
                {
                    if (killerBusy)
                        break;
                    if (oIdx < attackers.size() && attUsed[oIdx] != 0)
                        killerBusy = true;
                }
                if (killerBusy || std::ranges::any_of(st.vacates, [&](const auto &order) {
                        return attUsed[attackerIndex.at(order.unitIndex)] != 0 ||
                            std::ranges::find(openedUsed, order.destination) != openedUsed.end();
                    }))
                    continue;
                if (st.screenFriendlyIdx < victims.size() && victimRemHp[st.screenFriendlyIdx] <= 0.0)
                    continue;
                if (std::ranges::find(openedUsed, st.openedTile) != openedUsed.end())
                    continue;
                MilliFunds gain = st.netGain;
                double nextHp = st.victimAfterHp;
                const bool screenDamaged = st.screenFriendlyIdx < victims.size() &&
                    victimRemHp[st.screenFriendlyIdx] < victims[st.screenFriendlyIdx].hp;
                double shooterAfter = attackers[st.attackerIdx].hp;
                if (!st.vacates.empty() || victimRemHp[st.victimIdx] < victims[st.victimIdx].hp || screenDamaged)
                {
                    const auto [reNet, reAfter] = directTradeFrom(self, attackers[st.attackerIdx], st.openedTile,
                        victims[st.victimIdx], victimRemHp[st.victimIdx], &shooterAfter);
                    const MilliFunds sLoss = st.screenFriendlyIdx < victims.size()
                        ? (combatCapitalLoss(victims[st.screenFriendlyIdx].cost, victimRemHp[st.screenFriendlyIdx], 0.0) +
                           victims[st.screenFriendlyIdx].loadedCargoCost)
                        : 0;
                    if (sLoss + reNet - st.killerCostOffset <= 0)
                        continue;
                    gain = sLoss + reNet - st.killerCostOffset;
                    nextHp = reAfter;
                }
                attUsed[st.attackerIdx] = 1;
                for (const std::size_t kIdx : st.killerEnemyIndices)
                {
                    if (kIdx < attackers.size())
                        attUsed[kIdx] = 1;
                }
                for (const std::size_t oIdx : st.occEnemyIndices)
                {
                    if (oIdx < attackers.size())
                        attUsed[oIdx] = 1;
                }
                if (st.screenFriendlyIdx < victims.size())
                {
                    victimRemHp[st.screenFriendlyIdx] = 0.0;
                    out.kills.push_back(victims[st.screenFriendlyIdx].ki);
                }
                for (const auto &order : st.vacates)
                {
                    attUsed[attackerIndex.at(order.unitIndex)] = 1;
                    openedUsed.push_back(order.destination);
                }
                openedUsed.push_back(st.openedTile);
                victimRemHp[st.victimIdx] = nextHp;
                if (nextHp <= 0.0)
                    out.kills.push_back(victims[st.victimIdx].ki);
                auto &strike = out.strikes.emplace_back(attackers[st.attackerIdx].ki, st.openedTile, gain);
                if (!st.vacates.empty())
                {
                    strike.vacates = std::move(st.vacates);
                    strike.targetKi = victims[st.victimIdx].ki;
                    strike.targetHp = nextHp;
                    strike.attackerHp = shooterAfter;
                }
                checkedAdd(out.totalLoss, gain);
            }
        }
    };

    std::optional<double> UnifiedTeamEvaluator::queryEnvWeaponByTerrainIdx(int attackerKi, int terrainIdx) const
    {
        if (m_prewarmed && terrainIdx >= 0 &&
            static_cast<std::size_t>(terrainIdx) < m_prewarmed->breakableTerrainCount &&
            attackerKi >= 0 && static_cast<std::size_t>(attackerKi) < m_unitCount)
        {
            const std::size_t slot = static_cast<std::size_t>(attackerKi) * m_prewarmed->breakableTerrainCount +
                static_cast<std::size_t>(terrainIdx);
            if (slot < m_prewarmed->envWeaponByAttackerTerrain.size())
                return m_prewarmed->envWeaponByAttackerTerrain[slot];
        }
        return std::nullopt;
    }

    double UnifiedTeamEvaluator::queryEnvWeaponDamage(int attackerKi, TilePoint tile) const
    {
        if (m_prewarmed && m_local.width > 0 && tile.x >= 0 && tile.x < m_local.width &&
            tile.y >= 0 && tile.y < m_local.height)
        {
            const std::size_t cell = static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(tile.x);
            if (cell < m_prewarmed->terrainIdxByCell.size())
            {
                const int tIdx = m_prewarmed->terrainIdxByCell[cell];
                if (tIdx >= 0)
                {
                    const std::optional<double> cached = queryEnvWeaponByTerrainIdx(attackerKi, tIdx);
                    if (cached.has_value())
                        return *cached;
                }
            }
        }
        if (m_local.envWeapon)
            return m_local.envWeapon(attackerKi, tile);
        return 0.0;
    }

    std::pair<int, int> UnifiedTeamEvaluator::unitAttackRangeUncached(int ki) const
    {
        if (ki >= 0 && ki < static_cast<int>(m_knowledge.units().size()))
        {
            const auto & known = m_knowledge.units()[static_cast<std::size_t>(ki)];
            return {std::max(1, known.minRange), std::max(1, known.maxRange)};
        }
        return {1, 1};
    }

    std::pair<int, int> UnifiedTeamEvaluator::unitAttackRange(int ki) const
    {
        if (m_static && ki >= 0 && static_cast<std::size_t>(ki) < m_static->unitRanges.size())
            return m_static->unitRanges[static_cast<std::size_t>(ki)];
        return unitAttackRangeUncached(ki);
    }

    bool UnifiedTeamEvaluator::unitHasNativeWeapon(int unitKi) const
    {
        if (unitKi < 0 || unitKi >= static_cast<int>(m_local.units.size()))
            return false;
        if (m_local.units[static_cast<std::size_t>(unitKi)].hasNativeWeapon)
            return true;
        return unitKi < static_cast<int>(m_knowledge.units().size()) &&
            m_knowledge.units()[static_cast<std::size_t>(unitKi)].hasWeapons;
    }

    bool UnifiedTeamEvaluator::unitCanMoveAndFire(int ki) const
    {
        if (ki >= 0 && ki < static_cast<int>(m_knowledge.units().size()))
        {
            const auto & ku = m_knowledge.units()[static_cast<std::size_t>(ki)];
            if (ku.minRange <= 1 && ku.maxRange <= 1)
                return true;
            return ku.canMoveAndFire;
        }
        return unitAttackRange(ki).first <= 1;
    }

    bool UnifiedTeamEvaluator::unitCanCounterOnRangeAttacks(int ki) const
    {
        if (ki >= 0 && ki < static_cast<int>(m_knowledge.units().size()))
            return m_knowledge.units()[static_cast<std::size_t>(ki)].canCounterOnRangeAttacks;
        return false;
    }

    bool UnifiedTeamEvaluator::unitCanCounterAtDistance(int defenderKi, int fireDist) const
    {
        if (fireDist <= 0)
            return false;
        const auto [dMinR, dMaxR] = unitAttackRange(defenderKi);
        if (fireDist == 1)
            return dMinR <= 1;
        return unitCanCounterOnRangeAttacks(defenderKi) && fireDist >= dMinR && fireDist <= dMaxR;
    }

    double UnifiedTeamEvaluator::maxWeaponBaseDamageUncached(int attackerKi, int defenderKi, int range,
                                                             bool ignoreZeroAmmo) const
    {
        if (attackerKi < 0 || attackerKi >= static_cast<int>(m_local.units.size()) ||
            defenderKi < 0 || defenderKi >= static_cast<int>(m_local.units.size()))
            return 0.0;
        const auto & pawn = m_local.units[static_cast<std::size_t>(attackerKi)];
        if (m_local.weaponSlots)
        {
            const auto weaponDamages = m_local.weaponSlots(attackerKi, defenderKi, range);
            double best = 0.0;
            for (int n = 0; n < WEAPON_SLOT_COUNT; ++n)
            {
                const bool slotLoaded = pawn.ammoByWeapon[static_cast<std::size_t>(n)] != 0 ||
                    (ignoreZeroAmmo && pawn.maxAmmoByWeapon[static_cast<std::size_t>(n)] > 0);
                if (slotLoaded && weaponDamages[static_cast<std::size_t>(n)] > best)
                {
                    best = weaponDamages[static_cast<std::size_t>(n)];
                }
            }
            return best;
        }
        return m_local.weapon ? std::max(0.0, m_local.weapon(attackerKi, defenderKi, range)) : 0.0;
    }

    double UnifiedTeamEvaluator::maxWeaponBaseDamage(int attackerKi, int defenderKi, int range) const
    {
        if (m_fast && m_fast->hasRefilledAmmo && attackerKi >= 0 &&
            static_cast<std::size_t>(attackerKi) < m_fast->ammoRefilledMask.size() &&
            m_fast->ammoRefilledMask[static_cast<std::size_t>(attackerKi)] != 0)
        {
            return maxWeaponBaseDamageUncached(attackerKi, defenderKi, range, true);
        }
        if (m_static && attackerKi >= 0 && static_cast<std::size_t>(attackerKi) < m_unitCount &&
            defenderKi >= 0 && static_cast<std::size_t>(defenderKi) < m_unitCount)
        {
            const std::size_t flat = static_cast<std::size_t>(attackerKi) * m_unitCount +
                static_cast<std::size_t>(defenderKi);
            if (range == 1 && flat < m_static->baseDmgRange1.size() && m_static->baseDmgRange1[flat] >= 0.0)
                return m_static->baseDmgRange1[flat];
            if (flat < m_static->baseDmgMinRange.size() &&
                static_cast<std::size_t>(attackerKi) < m_static->unitRanges.size() &&
                range == m_static->unitRanges[static_cast<std::size_t>(attackerKi)].first &&
                m_static->baseDmgMinRange[flat] >= 0.0)
            {
                return m_static->baseDmgMinRange[flat];
            }
        }
        return maxWeaponBaseDamageUncached(attackerKi, defenderKi, range);
    }

    void UnifiedTeamEvaluator::precomputeWeaponTables(StaticCache & cache)
    {
        if ((!m_local.weapon && !m_local.weaponSlots) || m_unitCount == 0)
            return;
        cache.baseDmgRange1.assign(m_unitCount * m_unitCount, UNCACHED_BASE_DAMAGE);
        cache.baseDmgMinRange.assign(m_unitCount * m_unitCount, UNCACHED_BASE_DAMAGE);
        const auto unitHasLiveHandle = [&](std::size_t ki) -> bool {
            const auto & p = m_local.units[ki];
            return p.present ||
                (p.carrierKnowledgeIndex != KnownUnit::NO_CARRIER &&
                 (p.engineUnitId != NO_UNIT || p.realHp > 0.0));
        };
        const auto unitOwnerId = [&](std::size_t ki) -> std::int32_t {
            return ki < m_knowledge.units().size() ? m_knowledge.units()[ki].ownerId : NO_OWNER;
        };
        for (std::size_t a = 0; a < m_unitCount; ++a)
        {
            if (!unitHasLiveHandle(a))
                continue;
            const auto & pa = m_local.units[a];
            const std::int32_t oa = unitOwnerId(a);
            const int minR = cache.unitRanges[a].first;
            for (std::size_t b = 0; b < m_unitCount; ++b)
            {
                if (a == b || !unitHasLiveHandle(b))
                    continue;
                const auto & pb = m_local.units[b];
                if (pa.enemy == pb.enemy)
                {
                    // Include 3+ player FFA rival enemy pairs queried by transport guard checks.
                    const std::int32_t ob = unitOwnerId(b);
                    if (!pa.enemy || oa == NO_OWNER || ob == NO_OWNER || oa == ob)
                        continue;
                }
                const std::size_t flat = a * m_unitCount + b;
                const double d1 = maxWeaponBaseDamageUncached(static_cast<int>(a), static_cast<int>(b), 1);
                cache.baseDmgRange1[flat] = d1;
                cache.baseDmgMinRange[flat] = minR == 1
                    ? d1
                    : maxWeaponBaseDamageUncached(static_cast<int>(a), static_cast<int>(b), minR);
            }
        }
    }

    namespace
    {
        constexpr std::size_t THREAT_WORD_BITS = std::numeric_limits<std::uint64_t>::digits;

        void markThreatTile(std::uint64_t * mask, int w, int x, int y)
        {
            const std::size_t cell = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                static_cast<std::size_t>(x);
            mask[cell / THREAT_WORD_BITS] |= (std::uint64_t{1} << (cell % THREAT_WORD_BITS));
        }

        void markThreatRing(std::uint64_t * mask, int w, int h, int cx, int cy, int effMin, int effMax)
        {
            if (effMin == 1 && effMax == 1)
            {
                markThreatTile(mask, w, cx, cy);
                if (cx > 0)
                    markThreatTile(mask, w, cx - 1, cy);
                if (cx + 1 < w)
                    markThreatTile(mask, w, cx + 1, cy);
                if (cy > 0)
                    markThreatTile(mask, w, cx, cy - 1);
                if (cy + 1 < h)
                    markThreatTile(mask, w, cx, cy + 1);
                return;
            }
            const int x0 = std::max(0, cx - effMax);
            const int x1 = std::min(w - 1, cx + effMax);
            const int y0 = std::max(0, cy - effMax);
            const int y1 = std::min(h - 1, cy + effMax);
            for (int y = y0; y <= y1; ++y)
            {
                for (int x = x0; x <= x1; ++x)
                {
                    const int d = std::abs(x - cx) + std::abs(y - cy);
                    if (d >= effMin && d <= effMax)
                        markThreatTile(mask, w, x, y);
                }
            }
        }
    } // namespace

    void UnifiedTeamEvaluator::precomputeUnitThreatMasks(StaticCache & cache)
    {
        cache.threatBitWords = (m_cellCount + THREAT_WORD_BITS - 1) / THREAT_WORD_BITS;
        cache.unitThreat1TValid.assign(m_unitCount, 0);
        cache.unitThreat1TMove.assign(m_unitCount, 0);
        if (m_unitCount == 0 || m_cellCount == 0 || m_local.width <= 0 || m_local.height <= 0)
            return;
        cache.unitThreat1T.assign(m_unitCount * cache.threatBitWords, 0);
        const int w = m_local.width;
        const int h = m_local.height;
        for (std::size_t ki = 0; ki < m_unitCount; ++ki)
        {
            const auto & up = m_local.units[ki];
            if (!up.present || !up.hasNativeWeapon || up.tile == INVALID_TILE ||
                up.tile.x < 0 || up.tile.x >= w || up.tile.y < 0 || up.tile.y >= h)
                continue;
            const int move = std::max(0, up.movement);
            if (move <= 0)
                continue;
            const int effGrid = effectiveGridId(pawnTravelGrid(up));
            if (effGrid < 0 || static_cast<std::size_t>(effGrid) >= m_local.grids.size())
                continue;
            const auto & grid = m_local.grids[static_cast<std::size_t>(effGrid)];
            if (grid.width() != w || grid.height() != h)
                continue;
            const int effMin = std::max(1, cache.unitRanges[ki].first);
            const int effMax = std::max(effMin, cache.unitRanges[ki].second);
            const DistanceField reach = DistanceField::build(grid, {up.tile}, FieldExpansion::FromSources, move);
            std::uint64_t * mask = cache.unitThreat1T.data() + ki * cache.threatBitWords;
            markThreatRing(mask, w, h, up.tile.x, up.tile.y, effMin, effMax);
            const int rx0 = grid.hasZeroCost() ? 0 : std::max(0, up.tile.x - move);
            const int rx1 = grid.hasZeroCost() ? (w - 1) : std::min(w - 1, up.tile.x + move);
            const int ry0 = grid.hasZeroCost() ? 0 : std::max(0, up.tile.y - move);
            const int ry1 = grid.hasZeroCost() ? (h - 1) : std::min(h - 1, up.tile.y + move);
            for (int py = ry0; py <= ry1; ++py)
            {
                for (int px = rx0; px <= rx1; ++px)
                {
                    if ((px != up.tile.x || py != up.tile.y) && reach.reachable(px, py, move))
                        markThreatRing(mask, w, h, px, py, effMin, effMax);
                }
            }
            cache.unitThreat1TMove[ki] = move;
            cache.unitThreat1TValid[ki] = 1;
        }
    }

    bool UnifiedTeamEvaluator::unitThreatensInOneTurn(
        int ki, TilePoint from, TilePoint target, int movePoints, int minRange, int maxRange) const
    {
        if (m_static != nullptr && ki >= 0 && static_cast<std::size_t>(ki) < m_unitCount &&
            m_static->unitThreat1TValid[static_cast<std::size_t>(ki)] != 0 &&
            from == m_local.units[static_cast<std::size_t>(ki)].tile &&
            movePoints == m_static->unitThreat1TMove[static_cast<std::size_t>(ki)] &&
            minRange == m_static->unitRanges[static_cast<std::size_t>(ki)].first &&
            maxRange == m_static->unitRanges[static_cast<std::size_t>(ki)].second)
        {
            if (target.x < 0 || target.x >= m_local.width || target.y < 0 || target.y >= m_local.height)
                return false;
            const std::size_t cell = static_cast<std::size_t>(target.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(target.x);
            const std::uint64_t word = m_static->unitThreat1T[
                static_cast<std::size_t>(ki) * m_static->threatBitWords + cell / THREAT_WORD_BITS];
            return ((word >> (cell % THREAT_WORD_BITS)) & std::uint64_t{1}) != 0;
        }
        return unitAttackRingTurnSteppedTurns(ki, from, target, movePoints, minRange, maxRange) <= 1;
    }

    MilliFunds UnifiedTeamEvaluator::computeMissileServiceValue(const ReplyPassEvaluation & eval) const
    {
        return CombatHelper::computeMissileServiceValueImpl(*this, eval, nullptr, nullptr, nullptr);
    }

    std::optional<MilliFunds> UnifiedTeamEvaluator::computeUnifiedRealizedMaterial(
        const ReplyPassEvaluation & eval, std::span<const int> deterredShooters) const
    {
        MilliFunds net = 0;
        std::vector<std::uint8_t> cargoCredited(m_local.units.size(), 0);
        std::vector<std::uint8_t> carrierDied(m_local.units.size(), 0);
        const auto getUnitHp = [&](int ki) -> double {
            if (ki < 0 || static_cast<std::size_t>(ki) >= m_local.units.size())
                return UNIFIED_HP_STEPS_DOUBLE;
            const auto & u = m_local.units[static_cast<std::size_t>(ki)];
            if (u.realHp >= 0.0)
                return u.realHp;
            if (static_cast<std::size_t>(ki) < m_knowledge.units().size())
                return static_cast<double>(m_knowledge.units()[static_cast<std::size_t>(ki)].hpRounded);
            return UNIFIED_HP_STEPS_DOUBLE;
        };

        const std::vector<MilliFunds> residualCargoCost = CombatHelper::computeResidualCargoCosts(*this, eval);

        const MilliFunds missileSwing = CombatHelper::computeMissileServiceValueImpl(
            *this, eval, &residualCargoCost, &cargoCredited, &carrierDied);
        if (missileSwing != 0 && !checkedAdd(net, missileSwing))
            return std::nullopt;

        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int actorKi = member.knowledgeUnitIndex;
            const MilliFunds ownShotTarget = actor.ownShot.targetCapital;
            const MilliFunds ownShotCounter = actor.ownShot.counterCapital;
            if (!checkedAdd(net, ownShotTarget) ||
                !checkedSubtract(net, ownShotCounter))
                return std::nullopt;
            if (actor.ownShot.target >= 0 &&
                static_cast<std::size_t>(actor.ownShot.target) < m_local.units.size() &&
                actor.ownShot.targetAfter <= 0.0 &&
                cargoCredited[static_cast<std::size_t>(actor.ownShot.target)] == 0)
            {
                cargoCredited[static_cast<std::size_t>(actor.ownShot.target)] = 1;
                const MilliFunds eCargo = residualCargoCost[static_cast<std::size_t>(actor.ownShot.target)];
                if (eCargo > 0 && !checkedAdd(net, eCargo))
                    return std::nullopt;
            }
            if (actor.stepsAfterOwnActions <= 0 &&
                actorKi >= 0 && static_cast<std::size_t>(actorKi) < m_local.units.size() &&
                cargoCredited[static_cast<std::size_t>(actorKi)] == 0)
            {
                cargoCredited[static_cast<std::size_t>(actorKi)] = 1;
                carrierDied[static_cast<std::size_t>(actorKi)] = 1;
                const MilliFunds cargo = residualCargoCost[static_cast<std::size_t>(actorKi)];
                if (cargo > 0 && !checkedSubtract(net, cargo))
                    return std::nullopt;
            }
        }
        for (const auto & shot : eval.shots)
        {
            if (!deterredShooters.empty() &&
                std::ranges::find(deterredShooters, shot.shooterIndex) != deterredShooters.end())
                continue;
            MilliFunds targetCap = shot.targetCapital;
            if (!m_local.ownFire && targetCap == 0 && shot.hpStepsAfter < shot.hpStepsBefore &&
                shot.targetKnowledge >= 0 && static_cast<std::size_t>(shot.targetKnowledge) < m_local.units.size())
            {
                const MilliFunds tCost = m_local.units[static_cast<std::size_t>(shot.targetKnowledge)].replacementCost;
                if (tCost > 0)
                {
                    targetCap = combatCapitalLoss(
                        tCost, static_cast<double>(shot.hpStepsBefore), static_cast<double>(shot.hpStepsAfter));
                }
            }
            if (!checkedAdd(net, shot.counterCapital) ||
                !checkedSubtract(net, targetCap))
                return std::nullopt;
            if (shot.hpStepsAfter <= 0 &&
                shot.targetKnowledge >= 0 && static_cast<std::size_t>(shot.targetKnowledge) < m_local.units.size())
            {
                carrierDied[static_cast<std::size_t>(shot.targetKnowledge)] = 1;
                if (cargoCredited[static_cast<std::size_t>(shot.targetKnowledge)] == 0)
                {
                    cargoCredited[static_cast<std::size_t>(shot.targetKnowledge)] = 1;
                    const MilliFunds cargo = residualCargoCost[static_cast<std::size_t>(shot.targetKnowledge)];
                    if (cargo > 0 && !checkedSubtract(net, cargo))
                        return std::nullopt;
                }
            }
            if (shot.shooterIndex >= 0 && static_cast<std::size_t>(shot.shooterIndex) < m_local.units.size() &&
                cargoCredited[static_cast<std::size_t>(shot.shooterIndex)] == 0)
            {
                const auto it = eval.enemyReplyHp.find(shot.shooterIndex);
                if (it != eval.enemyReplyHp.end() && it->second <= 0)
                {
                    cargoCredited[static_cast<std::size_t>(shot.shooterIndex)] = 1;
                    const MilliFunds cargo = residualCargoCost[static_cast<std::size_t>(shot.shooterIndex)];
                    if (cargo > 0 && !checkedAdd(net, cargo))
                        return std::nullopt;
                }
            }
        }
        // Account for realized F0/E0 deaths of passengers that loaded into a doomed carrier on this turn.
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int actorKi = member.knowledgeUnitIndex;
            if (actorKi < 0 || static_cast<std::size_t>(actorKi) >= m_local.units.size())
                continue;
            const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
            if (!isTransportLoadBundle(cand.source.bundle))
                continue;
            int hostKi = NO_UNIT;
            for (const auto & comp : cand.source.bundle.components)
            {
                if (comp.kind == ComponentKind::Service && comp.service.serviceKind == ServiceActionKind::Load)
                {
                    hostKi = comp.service.partnerUnitId;
                    break;
                }
            }
            if (hostKi < 0 || static_cast<std::size_t>(hostKi) >= m_local.units.size())
                continue;
            if (carrierDied[static_cast<std::size_t>(hostKi)] == 0)
                continue;
            const auto & passenger = m_local.units[static_cast<std::size_t>(actorKi)];
            const double pHp = getUnitHp(actorKi);
            const MilliFunds pLoss = combatCapitalLoss(passenger.replacementCost, pHp, 0.0) +
                passenger.loadedCargoCost;
            if (pLoss > 0 && !checkedSubtract(net, pLoss))
                return std::nullopt;
        }
        if (!m_local.ownFire)
        {
            for (const auto & actor : eval.actors)
            {
                if (actor.grantedDamage <= 0 || actor.ownShot.target != NO_UNIT)
                    continue;
                if (actor.actorSlot < 0 || static_cast<std::size_t>(actor.actorSlot) >= m_problem.actors().size())
                    continue;
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                if (actor.candidateIndex < 0 ||
                    static_cast<std::size_t>(actor.candidateIndex) >= member.candidates.size())
                    continue;
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                for (const auto & comp : cand.source.bundle.components)
                {
                    if (comp.kind == ComponentKind::Fire && !isTerrainTargetId(comp.fire.targetUnitId))
                    {
                        const MilliFunds cap = (comp.fire.targetReplacementCost * actor.grantedDamage) / UNIT_HP_STEPS;
                        if (cap > 0 && !checkedAdd(net, cap))
                            return std::nullopt;
                        break;
                    }
                }
            }
        }
        return net;
    }

    bool UnifiedTeamEvaluator::canMoverReachFiringSquare(
        int moverKi, TilePoint from, TilePoint sq, int moveBudget,
        std::uint32_t occGen, TilePoint ignoredTile,
        const std::vector<std::uint32_t> & genGrid,
        const std::vector<int> & kiGrid) const
    {
        if (m_local.width <= 0 || m_local.height <= 0 ||
            from.x < 0 || from.x >= m_local.width || from.y < 0 || from.y >= m_local.height ||
            sq.x < 0 || sq.x >= m_local.width || sq.y < 0 || sq.y >= m_local.height)
            return false;
        if (from == sq)
            return true;
        const std::size_t sqIdx = static_cast<std::size_t>(sq.y) * static_cast<std::size_t>(m_local.width) +
            static_cast<std::size_t>(sq.x);
        if (occGen != 0 && genGrid[sqIdx] == occGen && sq != ignoredTile)
            return false;
        if (moveBudget <= 0)
            return false;
        const int gridId = (moverKi >= 0 && moverKi < static_cast<int>(m_local.units.size()))
            ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(moverKi)]) : -1;
        const int effGrid = effectiveGridId(gridId);
        if (effGrid < 0)
            return false;
        const int minStep = gridMinStepCost(effGrid);
        if (minStep >= 1 &&
            static_cast<std::int64_t>(manhattanDistance(from, sq)) * static_cast<std::int64_t>(minStep) > moveBudget)
            return false;
        if (occGen == 0)
            return gridTileDistance(effGrid, from, sq, false) <= moveBudget;
        const int dBound = gridTileDistance(effGrid, from, sq, false);
        if (dBound > moveBudget)
            return false;
        return boundedCanReachGoalOnOcc(moverKi, effGrid, from, sq, moveBudget, occGen, ignoredTile, genGrid, kiGrid);
    }

    bool UnifiedTeamEvaluator::canFriendlyReachFiringSquare(
        int ki, TilePoint from, TilePoint sq, int moveBudget, std::uint32_t occEnemyGen) const
    {
        return canMoverReachFiringSquare(
            ki, from, sq, moveBudget, occEnemyGen, INVALID_TILE, m_occEnemyGen, m_occEnemyKi);
    }

    bool UnifiedTeamEvaluator::canEnemyReachFiringSquare(
        int eKi, TilePoint from, TilePoint sq, int moveBudget,
        std::uint32_t occFriendlyGen, TilePoint ignoredFriendlyTile) const
    {
        return canMoverReachFiringSquare(
            eKi, from, sq, moveBudget, occFriendlyGen, ignoredFriendlyTile, m_occFriendlyGen, m_occFriendlyKi);
    }

    bool UnifiedTeamEvaluator::canMoverReachAttackOccupied(
        int moverKi, TilePoint from, TilePoint target, int moveBudget,
        int minRange, int maxRange, std::uint32_t occGen, TilePoint ignoredTile,
        const std::vector<std::uint32_t> & genGrid,
        const std::vector<int> & kiGrid) const
    {
        const int effMin = std::max(1, minRange);
        const int effMax = std::max(effMin, maxRange);
        const int manh = manhattanDistance(from, target);
        if (manh >= effMin && manh <= effMax)
            return true;
        if (moveBudget <= 0)
            return false;
        if (occGen == 0)
            return canUnitReachAttack(moverKi, from, target, moveBudget, effMin, effMax);
        const int gridId = (moverKi >= 0 && moverKi < static_cast<int>(m_local.units.size()))
            ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(moverKi)]) : -1;
        const int effGrid = effectiveGridId(gridId);
        if (effGrid < 0)
            return false;
        const int minStep = gridMinStepCost(effGrid);
        if (minStep >= 1)
        {
            const int ringDelta = std::max(0, std::max(manh - effMax, effMin - manh));
            if (static_cast<std::int64_t>(ringDelta) * static_cast<std::int64_t>(minStep) > moveBudget)
                return false;
        }
        const int x0 = std::max(0, target.x - effMax);
        const int x1 = std::min(m_local.width - 1, target.x + effMax);
        const int y0 = std::max(0, target.y - effMax);
        const int y1 = std::min(m_local.height - 1, target.y + effMax);
        for (int y = y0; y <= y1; ++y)
        {
            for (int x = x0; x <= x1; ++x)
            {
                const TilePoint sq{x, y};
                const int d = manhattanDistance(sq, target);
                if (d < effMin || d > effMax)
                    continue;
                if (canMoverReachFiringSquare(moverKi, from, sq, moveBudget, occGen, ignoredTile, genGrid, kiGrid))
                    return true;
            }
        }
        return false;
    }

    bool UnifiedTeamEvaluator::canFriendlyReachAttackOccupied(
        int ki, TilePoint from, TilePoint target, int moveBudget,
        int minRange, int maxRange, std::uint32_t occEnemyGen) const
    {
        return canMoverReachAttackOccupied(
            ki, from, target, moveBudget, minRange, maxRange, occEnemyGen, INVALID_TILE,
            m_occEnemyGen, m_occEnemyKi);
    }

    bool UnifiedTeamEvaluator::canEnemyReachAttackOccupied(
        int eKi, TilePoint from, TilePoint target, int moveBudget,
        int minRange, int maxRange, std::uint32_t occFriendlyGen, TilePoint ignoredFriendlyTile) const
    {
        return canMoverReachAttackOccupied(
            eKi, from, target, moveBudget, minRange, maxRange, occFriendlyGen, ignoredFriendlyTile,
            m_occFriendlyGen, m_occFriendlyKi);
    }

    bool UnifiedTeamEvaluator::indirectCoversMeleeSquares(
        int fcKi, TilePoint indirectPos, int moveBudget, int minR, int maxR,
        TilePoint defendedTile, std::uint8_t adjMask, std::uint32_t occEnemyGen) const
    {
        if (adjMask == 0 || minR <= 1 || maxR < minR)
            return false;
        for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
        {
            if ((adjMask & static_cast<std::uint8_t>(1u << dirIdx)) == 0)
                continue;
            const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
            const TilePoint adj{defendedTile.x + step.dx, defendedTile.y + step.dy};
            if (adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                return false;
            if (moveBudget <= 0)
            {
                const int dist = manhattanDistance(indirectPos, adj);
                if (dist < minR || dist > maxR)
                    return false;
            }
            else if (!canFriendlyReachAttackOccupied(fcKi, indirectPos, adj, moveBudget, minR, maxR, occEnemyGen))
            {
                return false;
            }
        }
        return true;
    }

    bool UnifiedTeamEvaluator::canScreenCaptureTile(
        int helperKi, TilePoint pos, TilePoint capDest, std::span<const TilePoint> firingTiles) const
    {
        const auto [minR, maxR] = unitAttackRange(helperKi);
        int sampleCapperKi = NO_UNIT;
        for (int ki = 0; ki < static_cast<int>(m_local.units.size()); ++ki)
        {
            const auto & up = m_local.units[static_cast<std::size_t>(ki)];
            if (up.present && !up.enemy && up.capper)
            {
                sampleCapperKi = ki;
                break;
            }
        }
        if (minR > 1)
        {
            if (pos == capDest)
                return false;
            if (!firingTiles.empty())
            {
                for (const TilePoint ft : firingTiles)
                {
                    const int d = manhattanDistance(pos, ft);
                    if (d >= minR && d <= maxR)
                        return true;
                }
                return false;
            }
            const int capGrid = (sampleCapperKi >= 0)
                ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(sampleCapperKi)]) : -1;
            const MobilityCostGrid * gridPtr = (capGrid >= 0 && capGrid < static_cast<int>(m_local.grids.size()))
                ? &m_local.grids[static_cast<std::size_t>(capGrid)] : nullptr;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const TilePoint adj{capDest.x + step.dx, capDest.y + step.dy};
                if (adj == pos || adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                    continue;
                if (gridPtr != nullptr && !tileEnterable(*gridPtr, adj))
                    continue;
                const int d = manhattanDistance(pos, adj);
                if (d >= minR && d <= maxR)
                    return true;
            }
            return false;
        }
        for (const TilePoint ft : firingTiles)
        {
            if (pos == ft)
                return true;
        }
        if (helperKi < 0 || static_cast<std::size_t>(helperKi) >= m_local.units.size())
            return false;
        const int movement = m_local.units[static_cast<std::size_t>(helperKi)].movement;
        return unitTurnSteppedTurns(helperKi, pos, capDest, movement, true) <= 1;
    }

    std::vector<TilePoint> UnifiedTeamEvaluator::screenFootprint(
        std::span<const int> choices, const ReplyPassEvaluation * replay) const
    {
        std::vector<TilePoint> tiles(m_unitCount, INVALID_TILE);
        for (std::size_t ki = 0; ki < m_unitCount; ++ki)
        {
            const auto & unit = m_local.units[ki];
            if (unit.present && !unit.enemy)
                tiles[ki] = unit.tile;
        }
        const auto setActorTile = [&](const MasterActor & actor, const MasterCandidate & candidate, bool alive) {
            if (actor.knowledgeUnitIndex < 0 || static_cast<std::size_t>(actor.knowledgeUnitIndex) >= tiles.size())
                return;
            tiles[static_cast<std::size_t>(actor.knowledgeUnitIndex)] = alive && !isTransportLoadBundle(candidate.source.bundle)
                ? candidate.destination : INVALID_TILE;
            if (!alive)
                return;
            for (const auto & component : candidate.source.bundle.components)
            {
                if (component.kind != ComponentKind::Service || component.service.serviceKind != ServiceActionKind::Unload)
                    continue;
                const auto & service = component.service;
                if (service.cargoKnowledgeIndex >= 0 && static_cast<std::size_t>(service.cargoKnowledgeIndex) < tiles.size())
                    tiles[static_cast<std::size_t>(service.cargoKnowledgeIndex)] = service.unloadTile;
            }
        };
        if (replay != nullptr)
        {
            // The replay supplies execution order, including unloads followed by a passenger action.
            for (const auto & action : replay->actors)
            {
                const auto & actor = m_problem.actors()[static_cast<std::size_t>(action.actorSlot)];
                setActorTile(actor, actor.candidates[static_cast<std::size_t>(action.candidateIndex)], action.stepsAfterOwnActions > 0);
            }
        }
        else
        {
            for (const auto & actor : m_problem.actors())
            {
                if (actor.canonicalSlot < 0 || static_cast<std::size_t>(actor.canonicalSlot) >= choices.size())
                    continue;
                const int pick = choices[static_cast<std::size_t>(actor.canonicalSlot)];
                if (pick >= 0 && static_cast<std::size_t>(pick) < actor.candidates.size())
                    setActorTile(actor, actor.candidates[static_cast<std::size_t>(pick)], true);
            }
        }
        return tiles;
    }

    std::optional<int> UnifiedTeamEvaluator::indirectScreenContactCountWithKilled(
        int ownKi, TilePoint ownPos, std::span<const TilePoint> placement,
        std::span<const std::uint8_t> killed, bool anyKilled) const
    {
        if (!m_static || ownKi < 0 || static_cast<std::size_t>(ownKi) >= m_unitCount ||
            ownPos.x < 0 || ownPos.x >= m_local.width || ownPos.y < 0 || ownPos.y >= m_local.height ||
            unitAttackRange(ownKi).first <= 1 || m_static->enemyUnits.empty())
            return 0;
        if (m_work <= 0)
            return std::nullopt;
        const auto onBoard = [&](TilePoint tile) {
            return tile.x >= 0 && tile.x < m_local.width && tile.y >= 0 && tile.y < m_local.height;
        };
        const auto cell = [&](TilePoint tile) {
            return static_cast<std::size_t>(tile.y) * m_local.width + tile.x;
        };
        const auto friendlyGen = nextOccFriendlyGen();
        const auto enemyGen = nextOccEnemyGen();
        m_occFriendlyGen[cell(ownPos)] = friendlyGen;
        bool hasScreen = false;
        for (std::size_t ki = 0; ki < placement.size(); ++ki)
        {
            const TilePoint pos = placement[ki];
            if (ki != static_cast<std::size_t>(ownKi) && onBoard(pos) && pos != ownPos)
            {
                m_occFriendlyGen[cell(pos)] = friendlyGen;
                hasScreen = true;
            }
        }
        if (!hasScreen)
            return 0;

        const auto killedInPlan = [&](int ki) {
            return anyKilled && static_cast<std::size_t>(ki) < killed.size() && killed[static_cast<std::size_t>(ki)] != 0;
        };
        for (const auto & [ki, position] : m_static->enemyUnits)
            if (!killedInPlan(ki) && onBoard(position))
                m_occEnemyGen[cell(position)] = enemyGen;
        const int horizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
        std::vector<std::uint32_t> localUnscreened;
        auto & unscreened = m_fast ? m_fast->unscreenedApproachOccupancy : localUnscreened;
        if (unscreened.size() != m_cellCount || friendlyGen == 1)
            unscreened.assign(m_cellCount, 0);
        unscreened[cell(ownPos)] = friendlyGen;
        ActivationField localArrival;
        auto & arrival = m_fast ? m_fast->strategicTravel : localArrival;
        std::vector<TilePoint> firingTiles;
        FlatIntMap<bool> canDamage;
        int delayedShooters = 0;
        for (const auto & [ki, position] : m_static->enemyUnits)
        {
            if (killedInPlan(ki) || !onBoard(position) || !unitHasNativeWeapon(ki))
                continue;
            const auto & enemy = m_local.units[static_cast<std::size_t>(ki)];
            const auto [minRange, maxRange] = unitAttackRange(ki);
            const int standingRange = manhattanDistance(position, ownPos);
            if (standingRange >= minRange && standingRange <= maxRange && maxWeaponBaseDamage(ki, ownKi, standingRange) > 0.0)
                continue;
            const int gridIndex = effectiveGridId(pawnTravelGrid(enemy));
            if (enemy.movement <= 0 || gridIndex < 0)
                continue;
            const bool moveAndFire = static_cast<std::size_t>(ki) < m_knowledge.units().size() &&
                m_knowledge.units()[static_cast<std::size_t>(ki)].canMoveAndFire;
            const int activationLimit = moveAndFire ? horizon : horizon - 1;
            if (activationLimit <= 0)
                continue;
            const auto & grid = m_local.grids[static_cast<std::size_t>(gridIndex)];
            if (grid.width() != m_local.width || grid.height() != m_local.height)
                continue;
            firingTiles.clear();
            canDamage.clear();
            const int xLo = std::max(0, ownPos.x - maxRange);
            const int yLo = std::max(0, ownPos.y - maxRange);
            const int xHi = ownPos.x + std::min(maxRange, m_local.width - 1 - ownPos.x);
            const int yHi = ownPos.y + std::min(maxRange, m_local.height - 1 - ownPos.y);
            for (int y = yLo; y <= yHi; ++y)
            {
                for (int x = xLo; x <= xHi; ++x)
                {
                    if (m_work <= 0)
                        return std::nullopt;
                    --m_work;
                    const TilePoint tile{x, y};
                    const int range = manhattanDistance(tile, ownPos);
                    if (range < minRange || range > maxRange || !tileEnterable(grid, tile) ||
                        (tile != position && m_occEnemyGen[cell(tile)] == enemyGen))
                        continue;
                    const auto [damage, inserted] = canDamage.try_emplace(range);
                    if (inserted)
                        damage->second = maxWeaponBaseDamage(ki, ownKi, range) > 0.0;
                    if (damage->second)
                        firingTiles.push_back(tile);
                }
            }
            if (firingTiles.empty())
                continue;
            const auto earliest = [&](std::span<const std::uint32_t> blockers, int limit) -> std::optional<int> {
                ActivationField::Limits limits{
                    .occupancy = enemy.ignoresCollision ? std::span<const std::uint32_t>{} : blockers,
                    .generation = friendlyGen,
                    .workLeft = &m_work,
                    .occupiedStops = m_occEnemyGen,
                    .stopGeneration = enemyGen,
                    .moverSnapshotTile = position,
                    .transitOnlyOpponents = enemy.ignoresCollision ? blockers : std::span<const std::uint32_t>{},
                    .trackRouteCost = false,
                };
                if (!arrival.build(grid, position, enemy.movement, limit, firingTiles, limits))
                    return std::nullopt;
                int best = UNIFIED_UNREACHABLE_COST;
                for (TilePoint tile : firingTiles)
                {
                    if (blockers[cell(tile)] == friendlyGen)
                        continue;
                    const int activations = arrival.activations(tile.x, tile.y, limit);
                    if (activations != UNREACHABLE)
                        best = std::min(best, activations);
                }
                return best < UNIFIED_UNREACHABLE_COST ? best : UNREACHABLE;
            };
            const auto withoutScreen = earliest(unscreened, activationLimit);
            if (!withoutScreen)
                return std::nullopt;
            if (*withoutScreen == UNREACHABLE)
                continue;
            const auto withScreen = earliest(m_occFriendlyGen, *withoutScreen);
            if (!withScreen)
                return std::nullopt;
            if (*withScreen == UNREACHABLE)
                ++delayedShooters;
        }
        return delayedShooters;
    }

    int UnifiedTeamEvaluator::indirectScreenContactCount(
        int ownKi, TilePoint ownPos, std::span<const int> choices) const
    {
        const auto placement = screenFootprint(choices, nullptr);
        if (choices.empty())
            return indirectScreenContactCountWithKilled(ownKi, ownPos, placement, {}, false).value_or(0);
        std::vector<std::uint8_t> killed;
        bool anyKilled = false;
        fillKilledEnemiesInChoices(choices, killed, anyKilled);
        return indirectScreenContactCountWithKilled(ownKi, ownPos, placement, killed, anyKilled).value_or(0);
    }

    bool UnifiedTeamEvaluator::isJammedInReachableBlindSpot(
        int ownKi, TilePoint ownPos, int minR, std::span<const int> choices) const
    {
        if (minR <= 1 || !m_static)
            return false;
        std::vector<std::uint8_t> killed;
        if (!choices.empty())
            killed = killedEnemiesInChoices(choices);
        const bool hasWeapons = static_cast<bool>(m_local.weapon || m_local.weaponSlots);
        for (const auto & [eKi, eTile] : m_static->enemyUnits)
        {
            if (eKi >= 0 && static_cast<std::size_t>(eKi) < killed.size() &&
                killed[static_cast<std::size_t>(eKi)] != 0)
                continue;
            if (manhattanDistance(ownPos, eTile) >= minR)
                continue;
            const auto & ep = m_local.units[static_cast<std::size_t>(eKi)];
            const auto [eMinR, eMaxR] = unitAttackRange(eKi);
            const int eMove = unitCanMoveAndFire(eKi) ? std::max(0, ep.movement) : 0;
            if ((!hasWeapons || maxWeaponBaseDamage(eKi, ownKi, eMinR) > 0.0) &&
                canUnitReachAttack(eKi, eTile, ownPos, eMove, eMinR, eMaxR))
                return true;
        }
        return false;
    }

    std::optional<double> UnifiedTeamEvaluator::defenderHpAfterCover(
        const CaptureCoverActor & fc, const CaptureCoverActor & d,
        TilePoint tile, std::uint32_t occEnemyGen, std::uint32_t occFriendlyGen,
        MilliFunds savedStake) const
    {
        const double coverBase = maxWeaponBaseDamage(fc.ki, d.ki, fc.strikeRange);
        if (coverBase <= 0.0)
            return std::nullopt;
        const bool fcIsEnemy = fc.ki >= 0 && static_cast<std::size_t>(fc.ki) < m_local.units.size() &&
            m_local.units[static_cast<std::size_t>(fc.ki)].enemy;
        if (fc.strikeRange > 1 && d.ki >= 0 && static_cast<std::size_t>(d.ki) < m_local.units.size() &&
            m_local.units[static_cast<std::size_t>(d.ki)].isStealthed && d.pos != INVALID_TILE)
        {
            bool dSpotted = false;
            const std::uint32_t spotGen = fcIsEnemy ? occEnemyGen : occFriendlyGen;
            if (spotGen != 0)
            {
                const auto & spotGrid = fcIsEnemy ? m_occEnemyGen : m_occFriendlyGen;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector step = entryStep(dir);
                    const int sx = d.pos.x + step.dx;
                    const int sy = d.pos.y + step.dy;
                    if (sx < 0 || sx >= m_local.width || sy < 0 || sy >= m_local.height)
                        continue;
                    const std::size_t sCell = static_cast<std::size_t>(sy) * static_cast<std::size_t>(m_local.width) +
                        static_cast<std::size_t>(sx);
                    if (spotGrid[sCell] == spotGen)
                    {
                        dSpotted = true;
                        break;
                    }
                }
            }
            else
            {
                for (const auto & up : m_local.units)
                {
                    if (up.present && up.enemy == fcIsEnemy && up.tile != INVALID_TILE &&
                        manhattanDistance(up.tile, d.pos) == 1)
                    {
                        dSpotted = true;
                        break;
                    }
                }
            }
            if (!dSpotted)
                return std::nullopt;
        }
        const bool defenderHitsCover = fcIsEnemy
            ? canFriendlyReachAttackOccupied(d.ki, d.pos, fc.pos, d.moveBudget, d.strikeRange, d.maxRange, occEnemyGen)
            : canEnemyReachAttackOccupied(d.ki, d.pos, fc.pos, d.moveBudget, d.strikeRange, d.maxRange, occFriendlyGen);
        const auto coverCanReachTarget = [&](TilePoint tgt) -> bool {
            return fcIsEnemy
                ? canEnemyReachAttackOccupied(fc.ki, fc.pos, tgt, fc.moveBudget, fc.strikeRange, fc.maxRange, occFriendlyGen)
                : canFriendlyReachAttackOccupied(fc.ki, fc.pos, tgt, fc.moveBudget, fc.strikeRange, fc.maxRange, occEnemyGen);
        };
        const auto defReachesSq = [&](TilePoint sq) -> bool {
            return fcIsEnemy
                ? canFriendlyReachFiringSquare(d.ki, d.pos, sq, d.moveBudget, occEnemyGen)
                : canEnemyReachFiringSquare(d.ki, d.pos, sq, d.moveBudget, occFriendlyGen);
        };
        bool coverReaches = false;
        if (fc.strikeRange > 1)
        {
            if (d.strikeRange == 1)
            {
                std::uint8_t adjMask = 0;
                for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                {
                    const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                    const TilePoint adj{tile.x + step.dx, tile.y + step.dy};
                    if (adj == fc.pos || adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                        continue;
                    if (defReachesSq(adj))
                        adjMask |= static_cast<std::uint8_t>(1u << dirIdx);
                }
                if (adjMask != 0)
                {
                    if (fcIsEnemy)
                    {
                        coverReaches = true;
                        for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                        {
                            if ((adjMask & static_cast<std::uint8_t>(1u << dirIdx)) == 0)
                                continue;
                            const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                            const TilePoint adj{tile.x + step.dx, tile.y + step.dy};
                            if (!canEnemyReachAttackOccupied(
                                    fc.ki, fc.pos, adj, fc.moveBudget, fc.strikeRange, fc.maxRange, occFriendlyGen))
                            {
                                coverReaches = false;
                                break;
                            }
                        }
                    }
                    else
                    {
                        coverReaches = indirectCoversMeleeSquares(
                            fc.ki, fc.pos, fc.moveBudget, fc.strikeRange, fc.maxRange, tile, adjMask, occEnemyGen);
                    }
                }
                else
                {
                    coverReaches = d.pos != INVALID_TILE && coverCanReachTarget(d.pos);
                }
            }
            else
            {
                coverReaches = d.pos != INVALID_TILE && coverCanReachTarget(d.pos);
            }
        }
        else
        {
            coverReaches = coverCanReachTarget(tile) || (d.pos != INVALID_TILE && coverCanReachTarget(d.pos));
        }
        if (!coverReaches)
            return std::nullopt;
        const TerrainDefenseRule dDef = m_local.defense ? m_local.defense(d.ki, d.pos) : TerrainDefenseRule{};
        const double rawHit = terrainReducedDamage(dDef, coverBase, fc.hp, ceilHpSteps(d.hp));
        const double hit = engineShotDamage(rawHit);
        if (hit <= 0.0)
            return std::nullopt;
        const double afterD = engineHpAfterReply(d.hp, hit);
        if (afterD <= 0.0)
            return 0.0;
        const MilliFunds capLoss = combatCapitalLoss(d.cost, d.hp, afterD);
        MilliFunds counterLoss = 0;
        const int fcFireDist = (fc.strikeRange == 1 && fc.maxRange == 1)
            ? 1 : std::clamp(manhattanDistance(fc.pos, d.pos), fc.strikeRange, fc.maxRange);
        if (unitCanCounterAtDistance(d.ki, fcFireDist))
        {
            const double cBase = maxWeaponBaseDamage(d.ki, fc.ki, fcFireDist);
            if (cBase > 0.0)
            {
                const TerrainDefenseRule fDef = m_local.defense ? m_local.defense(fc.ki, fc.pos) : TerrainDefenseRule{};
                const double rawC = sameActionCounterDamage(fDef, cBase, d.hp, rawHit, ceilHpSteps(fc.hp));
                const double afterF = engineHpAfterReply(fc.hp, engineShotDamage(rawC));
                counterLoss = combatCapitalLoss(fc.cost, fc.hp, afterF);
            }
        }
        const MilliFunds coverNet = capLoss + savedStake - counterLoss;
        if ((d.cost != 0 || fc.cost != 0 || savedStake != 0) && coverNet <= 0)
            return std::nullopt;
        if (defenderHitsCover)
        {
            const double dStrike = maxWeaponBaseDamage(d.ki, fc.ki, d.strikeRange);
            if (dStrike > 0.0)
            {
                const TerrainDefenseRule fDef = m_local.defense ? m_local.defense(fc.ki, fc.pos) : TerrainDefenseRule{};
                const double rawStrike = terrainReducedDamage(fDef, dStrike, d.hp, ceilHpSteps(fc.hp));
                const double fcAfter = engineHpAfterReply(fc.hp, engineShotDamage(rawStrike));
                const MilliFunds fcLoss = combatCapitalLoss(fc.cost, fc.hp, fcAfter);
                MilliFunds dCounterLoss = 0;
                const int dFireDist = (d.strikeRange == 1 && d.maxRange == 1)
                    ? 1 : std::clamp(manhattanDistance(d.pos, fc.pos), d.strikeRange, d.maxRange);
                if (fcAfter > 0.0 && unitCanCounterAtDistance(fc.ki, dFireDist))
                {
                    const double fcRet = maxWeaponBaseDamage(fc.ki, d.ki, dFireDist);
                    if (fcRet > 0.0)
                    {
                        const double rawRet = sameActionCounterDamage(
                            dDef, fcRet, fc.hp, rawStrike, ceilHpSteps(d.hp));
                        dCounterLoss = combatCapitalLoss(d.cost, d.hp, engineHpAfterReply(d.hp, engineShotDamage(rawRet)));
                    }
                }
                if (coverNet < (fcLoss - dCounterLoss))
                    return std::nullopt;
            }
        }
        return afterD;
    }

    bool UnifiedTeamEvaluator::isCaptureTileCovered(
        const CaptureCoverActor & fc, const CaptureCoverActor & d, TilePoint tile,
        std::uint32_t occEnemyGen, std::uint32_t occFriendlyGen) const
    {
        return defenderHpAfterCover(fc, d, tile, occEnemyGen, occFriendlyGen).has_value();
    }

    VacateRetaliationResult UnifiedTeamEvaluator::computeVacateRetaliationLoss(
        const ReplyPassEvaluation & eval, std::span<const int> deterredShooters, bool forEnemy) const
    {
        VacateRetaliationResult out;
        if (m_local.width <= 0 || m_local.height <= 0 || (!m_local.weapon && !m_local.weaponSlots))
            return out;
        const PostReplyBoardState localState =
            (m_fast && m_fast->postReplyState.sourceEval == &eval && deterredShooters.empty())
            ? m_fast->postReplyState
            : buildPostReplyBoardState(eval, {}, deterredShooters);

        std::vector<VacateFriendlyVictim> victims;
        std::vector<TilePoint> deadVictimTiles;
        std::vector<int> deadVictimKis;
        std::vector<VacateEnemyUnit> attackers;

        const std::uint32_t occVictimGen = forEnemy ? nextOccEnemyGen() : nextOccFriendlyGen();
        const std::uint32_t occAttackerGen = forEnemy ? nextOccFriendlyGen() : nextOccEnemyGen();
        auto & occVGenGrid = forEnemy ? m_occEnemyGen : m_occFriendlyGen;
        auto & occVKiGrid = forEnemy ? m_occEnemyKi : m_occFriendlyKi;
        auto & occAGenGrid = forEnemy ? m_occFriendlyGen : m_occEnemyGen;
        auto & occAKiGrid = forEnemy ? m_occFriendlyKi : m_occEnemyKi;
        const auto [vacIdxGen, fastVGrid, fastAGrid] = CombatHelper::collectVacateUnitsAndOcc(
            *this, localState, forEnemy, occVictimGen, occAttackerGen,
            occVGenGrid, occVKiGrid, occAGenGrid, occAKiGrid,
            victims, deadVictimTiles, deadVictimKis, attackers);
        if (victims.empty() || attackers.empty())
            return out;

        const auto isOccupiedByAny = [&](TilePoint t) -> bool {
            if (t.x < 0 || t.x >= m_local.width || t.y < 0 || t.y >= m_local.height)
                return false;
            const std::size_t c = static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(t.x);
            return occVGenGrid[c] == occVictimGen || occAGenGrid[c] == occAttackerGen;
        };
        std::optional<CombatReplyPosition> vacatePosition;
        std::vector<bool> unavailable;
        const auto setupVacatePosition = [&]() -> CombatReplyPosition & {
            if (!vacatePosition)
            {
                std::vector<CombatPosPawn> units;
                units.reserve(m_unitCount);
                unavailable.assign(m_unitCount, false);
                for (std::size_t ki = 0; ki < m_unitCount; ++ki)
                {
                    const auto &unit = m_local.units[ki];
                    const bool present = localState.aliveAfterReply[ki] != 0 && localState.isLoadBundled[ki] == 0;
                    units.push_back({localState.posAfterReply[ki], present, unit.enemy != forEnemy,
                        unit.ignoresCollision, pawnTravelGrid(unit), unit.movement, unit.engineUnitId,
                        unit.capper, unit.carrying});
                    // A priced hypothetical shot reserves action value until it has a physical firing order.
                    unavailable[ki] = !unit.present || localState.e0FiringTile[ki] != INVALID_TILE ||
                        localState.isDeterredShooter[ki] != 0;
                }
                vacatePosition.emplace(m_local, units, m_work);
            }
            return *vacatePosition;
        };
        const auto isOccupiedByVictim = [&](TilePoint t) -> bool {
            if (t.x < 0 || t.x >= m_local.width || t.y < 0 || t.y >= m_local.height)
                return false;
            const std::size_t c = static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(t.x);
            return occVGenGrid[c] == occVictimGen;
        };

        std::vector<std::uint8_t> attStepAside(attackers.size(), 0);
        for (std::size_t ei = 0; ei < attackers.size(); ++ei)
        {
            const auto & occ = attackers[ei];
            if (occ.move <= 0)
                continue;
            const MobilityCostGrid * gridPtr = (occ.grid >= 0 && occ.grid < static_cast<int>(m_local.grids.size()))
                ? &m_local.grids[static_cast<std::size_t>(occ.grid)] : nullptr;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const TilePoint stepT{occ.pos.x + step.dx, occ.pos.y + step.dy};
                if (stepT.x < 0 || stepT.x >= m_local.width || stepT.y < 0 || stepT.y >= m_local.height)
                    continue;
                if (isOccupiedByAny(stepT))
                    continue;
                if (gridPtr != nullptr)
                {
                    const std::int32_t c = gridPtr->cost(stepT.x, stepT.y, dir);
                    if (c == IMPASSABLE_COST || c < 0 || c > occ.move)
                        continue;
                }
                attStepAside[ei] = 1;
                break;
            }
        }
        std::vector<VacateStrikeCandidate> strikes;
        if (attackers.size() >= 2)
        {
            for (std::size_t bi = 0; bi < attackers.size(); ++bi)
            {
                const auto & blocker = attackers[bi];
                if (blocker.move <= 0 || blocker.firedInE0 || blocker.deterred)
                    continue;
                const auto offerHandoff = [&](std::size_t fi) {
                    auto &position = setupVacatePosition();
                    CombatHelper::pushCase1For(*this, position, unavailable, attackers, victims, bi, fi, strikes);
                };
                if (fastVGrid)
                {
                    std::array<std::size_t, ENTRY_DIRECTIONS.size()> adjFis{};
                    const std::size_t cnt = CombatHelper::collectAdjVictims(*this, vacIdxGen, blocker.pos, adjFis);
                    for (std::size_t ai = 0; ai < cnt; ++ai)
                        offerHandoff(adjFis[ai]);
                }
                else
                {
                    for (std::size_t fi = 0; fi < victims.size(); ++fi)
                    {
                        if (manhattanDistance(blocker.pos, victims[fi].pos) == 1)
                            offerHandoff(fi);
                    }
                }
            }
        }

        for (std::size_t di = 0; di < deadVictimTiles.size(); ++di)
        {
            const TilePoint deadTile = deadVictimTiles[di];
            const int deadKi = deadVictimKis[di];
            if (fastVGrid)
            {
                std::array<std::size_t, ENTRY_DIRECTIONS.size()> adjFis{};
                const std::size_t cnt = CombatHelper::collectAdjVictims(*this, vacIdxGen, deadTile, adjFis);
                for (std::size_t ai = 0; ai < cnt; ++ai)
                {
                    CombatHelper::pushCase2aFor(
                        *this, eval, forEnemy, attackers, victims, deadTile, deadKi, adjFis[ai],
                        occVictimGen, occVGenGrid, occVKiGrid, strikes);
                }
            }
            else
            {
                for (std::size_t fi = 0; fi < victims.size(); ++fi)
                {
                    if (manhattanDistance(deadTile, victims[fi].pos) == 1)
                    {
                        CombatHelper::pushCase2aFor(
                            *this, eval, forEnemy, attackers, victims, deadTile, deadKi, fi,
                            occVictimGen, occVGenGrid, occVKiGrid, strikes);
                    }
                }
            }
        }

        if (attackers.size() >= 2)
        {
            std::vector<std::size_t> adjVictims;
            std::vector<std::size_t> reachableAtts;
            for (std::size_t si = 0; si < victims.size(); ++si)
            {
                const auto & screen = victims[si];
                adjVictims.clear();
                if (fastVGrid)
                {
                    std::array<std::size_t, ENTRY_DIRECTIONS.size()> sAdj{};
                    const std::size_t cnt = CombatHelper::collectAdjVictims(*this, vacIdxGen, screen.pos, sAdj);
                    for (std::size_t ai = 0; ai < cnt; ++ai)
                        adjVictims.push_back(sAdj[ai]);
                }
                else
                {
                    for (std::size_t fi = 0; fi < victims.size(); ++fi)
                    {
                        if (fi != si && manhattanDistance(screen.pos, victims[fi].pos) == 1)
                            adjVictims.push_back(fi);
                    }
                }
                if (adjVictims.empty())
                    continue;
                reachableAtts.clear();
                for (std::size_t ei = 0; ei < attackers.size(); ++ei)
                {
                    const auto & att = attackers[ei];
                    if (att.deterred || !att.canMoveAndFire || att.minRange > 1 || att.move <= 0)
                        continue;
                    if (CombatHelper::attackerCanReachTile(
                            *this, att, screen.pos, screen.pos, occVictimGen, occVGenGrid, occVKiGrid))
                        reachableAtts.push_back(ei);
                }
                if (reachableAtts.empty())
                    continue;

                const MilliFunds screenLoss = combatCapitalLoss(screen.cost, screen.hp, 0.0) + screen.loadedCargoCost;
                const std::size_t vCount = adjVictims.size();
                const std::size_t aCount = reachableAtts.size();
                std::vector<std::pair<MilliFunds, double>> trades(vCount * aCount, {0, 0.0});
                std::vector<MilliFunds> maxGainByAtt(aCount, 0);
                MilliFunds maxPossibleGain = 0;
                for (std::size_t vi = 0; vi < vCount; ++vi)
                {
                    const auto & v = victims[adjVictims[vi]];
                    for (std::size_t ai = 0; ai < aCount; ++ai)
                    {
                        const auto & att = attackers[reachableAtts[ai]];
                        const auto trade = CombatHelper::directTradeFrom(*this, att, screen.pos, v, v.hp);
                        trades[vi * aCount + ai] = trade;
                        const MilliFunds attForgo = att.firedInE0 ? att.e0ShotNet : 0;
                        const MilliFunds rawGain = screenLoss + trade.first - attForgo;
                        maxGainByAtt[ai] = std::max(maxGainByAtt[ai], rawGain);
                        maxPossibleGain = std::max(maxPossibleGain, rawGain);
                    }
                }
                if (maxPossibleGain <= 0)
                    continue;

                const TerrainDefenseRule sDef = m_local.defense ? m_local.defense(screen.ki, screen.pos) : TerrainDefenseRule{};
                std::vector<ScreenKillerOpt> killerOpts;
                for (std::size_t ki = 0; ki < attackers.size(); ++ki)
                {
                    const auto & killer = attackers[ki];
                    if (killer.deterred)
                        continue;
                    const int maxR = killer.ki < static_cast<int>(m_knowledge.units().size())
                        ? std::max(1, m_knowledge.units()[static_cast<std::size_t>(killer.ki)].maxRange) : 1;
                    const double kBase = maxWeaponBaseDamage(killer.ki, screen.ki, killer.minRange);
                    if (kBase <= 0.0)
                        continue;
                    const double hitHp = engineShotDamage(terrainReducedDamage(sDef, kBase, killer.hp, ceilHpSteps(screen.hp)));
                    if (hitHp <= 0.0)
                        continue;
                    if (!killer.canMoveAndFire || killer.minRange > 1)
                    {
                        const int dist = manhattanDistance(killer.pos, screen.pos);
                        const bool reaches = !killer.canMoveAndFire
                            ? (dist >= killer.minRange && dist <= maxR)
                            : ((dist >= killer.minRange && dist <= maxR) ||
                               attackRingPathCost(killer.ki, killer.pos, screen.pos, killer.minRange, maxR) <= killer.move);
                        if (reaches)
                        {
                            const int strikeDist = std::clamp(dist, killer.minRange, std::max(killer.minRange, maxR));
                            const bool sCtrs = strikeDist == 1
                                ? screen.directCounter : unitCanCounterAtDistance(screen.ki, strikeDist);
                            const double cBase = sCtrs ? maxWeaponBaseDamage(screen.ki, killer.ki, strikeDist) : 0.0;
                            const TerrainDefenseRule aDef = (cBase > 0.0 && m_local.defense)
                                ? m_local.defense(killer.ki, killer.pos) : TerrainDefenseRule{};
                            killerOpts.push_back({ki, 0, std::numeric_limits<std::size_t>::max(),
                                                  killer.e0ShotNet, kBase, hitHp, cBase, aDef});
                        }
                    }
                    else
                    {
                        const double meleeCBase = screen.directCounter ? maxWeaponBaseDamage(screen.ki, killer.ki, 1) : 0.0;
                        for (std::uint8_t dirIdx = 0; dirIdx < static_cast<std::uint8_t>(ENTRY_DIRECTIONS.size()); ++dirIdx)
                        {
                            const StepVector step = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                            const TilePoint adj{screen.pos.x + step.dx, screen.pos.y + step.dy};
                            if (adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                                continue;
                            if (isOccupiedByVictim(adj))
                                continue;
                            std::size_t occIdx = std::numeric_limits<std::size_t>::max();
                            if (fastAGrid)
                            {
                                const std::size_t aIdx = static_cast<std::size_t>(adj.y) * static_cast<std::size_t>(m_local.width) +
                                    static_cast<std::size_t>(adj.x);
                                if (m_fast->vacEnemyIdxGen[aIdx] == vacIdxGen && m_fast->vacEnemyIdx[aIdx] != ki)
                                    occIdx = m_fast->vacEnemyIdx[aIdx];
                            }
                            else
                            {
                                for (std::size_t oi = 0; oi < attackers.size(); ++oi)
                                {
                                    if (oi != ki && attackers[oi].pos == adj)
                                    {
                                        occIdx = oi;
                                        break;
                                    }
                                }
                            }
                            if (occIdx != std::numeric_limits<std::size_t>::max() && attStepAside[occIdx] == 0)
                                continue;
                            if (CombatHelper::attackerCanReachTile(
                                    *this, killer, adj, INVALID_TILE, occVictimGen, occVGenGrid, occVKiGrid))
                            {
                                const MilliFunds occForgo = occIdx != std::numeric_limits<std::size_t>::max()
                                    ? attackers[occIdx].e0ShotNet : 0;
                                const TerrainDefenseRule aDef = (meleeCBase > 0.0 && m_local.defense)
                                    ? m_local.defense(killer.ki, adj) : TerrainDefenseRule{};
                                killerOpts.push_back({ki, static_cast<std::uint8_t>(1u << dirIdx), occIdx,
                                                      killer.e0ShotNet + occForgo, kBase, hitHp, meleeCBase, aDef});
                            }
                        }
                    }
                }
                if (killerOpts.empty())
                    continue;

                std::vector<std::size_t> uniqueKillers;
                std::vector<double> maxHitByEnemy(attackers.size(), 0.0);
                std::vector<double> maxUpperHitByEnemy(attackers.size(), 0.0);
                for (const auto & ko : killerOpts)
                {
                    maxHitByEnemy[ko.enemyIdx] = std::max(maxHitByEnemy[ko.enemyIdx], ko.maxHitHp);
                    const double upperHit = engineShotDamage(terrainReducedDamage(sDef, ko.baseDmg, attackers[ko.enemyIdx].hp, 1));
                    maxUpperHitByEnemy[ko.enemyIdx] = std::max(maxUpperHitByEnemy[ko.enemyIdx], upperHit);
                    if (std::ranges::find(uniqueKillers, ko.enemyIdx) == uniqueKillers.end())
                        uniqueKillers.push_back(ko.enemyIdx);
                }
                std::stable_sort(uniqueKillers.begin(), uniqueKillers.end(), [&](std::size_t a, std::size_t b) {
                    if (maxHitByEnemy[a] != maxHitByEnemy[b])
                        return maxHitByEnemy[a] > maxHitByEnemy[b];
                    return a < b;
                });
                const std::size_t uCount = uniqueKillers.size();
                std::vector<std::size_t> optBegin(uCount, 0);
                std::vector<std::size_t> optEnd(uCount, 0);
                std::vector<ScreenKillerOpt> groupedOpts;
                groupedOpts.reserve(killerOpts.size());
                std::vector<double> upperHitByUi(uCount, 0.0);
                std::vector<std::uint8_t> killerAdjMask(uCount, 0);
                std::vector<std::uint8_t> isMeleeKiller(uCount, 0);
                std::uint8_t allAvailAdjMask = 0;
                for (std::size_t ui = 0; ui < uCount; ++ui)
                {
                    const std::size_t eIdx = uniqueKillers[ui];
                    optBegin[ui] = groupedOpts.size();
                    std::uint8_t kMask = 0;
                    bool hasRanged = false;
                    for (const auto & ko : killerOpts)
                    {
                        if (ko.enemyIdx != eIdx)
                            continue;
                        groupedOpts.push_back(ko);
                        if (ko.adjBit == 0)
                            hasRanged = true;
                        else
                            kMask |= ko.adjBit;
                    }
                    optEnd[ui] = groupedOpts.size();
                    upperHitByUi[ui] = maxUpperHitByEnemy[eIdx];
                    killerAdjMask[ui] = kMask;
                    isMeleeKiller[ui] = (!hasRanged && kMask != 0) ? 1 : 0;
                    allAvailAdjMask |= kMask;
                }
                std::vector<double> rangedSuffixUpper(uCount + 1, 0.0);
                for (std::size_t i = uCount; i > 0; --i)
                {
                    rangedSuffixUpper[i - 1] = rangedSuffixUpper[i] +
                        (isMeleeKiller[i - 1] == 0 ? upperHitByUi[i - 1] : 0.0);
                }
                CombatHelper::WallbreakSearchCtx wbCtx{
                    attackers, uniqueKillers, optBegin, optEnd, groupedOpts,
                    rangedSuffixUpper, upperHitByUi, killerAdjMask, isMeleeKiller, allAvailAdjMask, sDef,
                    std::numeric_limits<std::size_t>::max(), maxPossibleGain, false,
                    {}, nullptr, std::numeric_limits<std::size_t>::max(), {}, {},
                    std::vector<std::uint8_t>(attackers.size(), 0),
                    std::vector<std::uint16_t>(attackers.size(), 0)
                };
                if (!CombatHelper::canKillFrom(wbCtx, 0, 0, screen.hp, std::numeric_limits<std::size_t>::max()))
                    continue;

                std::vector<std::size_t> baseIds;
                std::vector<std::size_t> baseAllOccs;
                wbCtx.bestAllOccs = &baseAllOccs;
                CombatHelper::wallbreakDfs(wbCtx, 0, screen.hp, 0, std::numeric_limits<std::size_t>::max(), 0);
                if (!wbCtx.found)
                    continue;
                baseIds = wbCtx.bestIds;
                const std::size_t baseOcc = wbCtx.bestOccOut;
                const MilliFunds baseCost = wbCtx.bestCost;
                struct AttWallbreakCache
                {
                    bool resolved{false};
                    bool ok{false};
                    std::vector<std::size_t> ids;
                    std::vector<std::size_t> allOccs;
                    std::size_t occ{std::numeric_limits<std::size_t>::max()};
                    MilliFunds cost{0};
                };
                std::vector<AttWallbreakCache> attWallbreak(aCount);
                for (std::size_t vi = 0; vi < vCount; ++vi)
                {
                    const std::size_t fi = adjVictims[vi];
                    for (std::size_t ai = 0; ai < aCount; ++ai)
                    {
                        const std::size_t ei = reachableAtts[ai];
                        const MilliFunds attForgo = attackers[ei].firedInE0 ? attackers[ei].e0ShotNet : 0;
                        const auto [net, afterV] = trades[vi * aCount + ai];
                        if (screenLoss + net - attForgo <= 0)
                            continue;
                        auto & aw = attWallbreak[ai];
                        if (!aw.resolved)
                        {
                            aw.resolved = true;
                            bool conflicts = (baseOcc != std::numeric_limits<std::size_t>::max() && ei == baseOcc);
                            for (std::size_t k = 0; k < baseIds.size() && !conflicts; ++k)
                            {
                                if (baseIds[k] == ei ||
                                    (k < baseAllOccs.size() && baseAllOccs[k] != std::numeric_limits<std::size_t>::max() &&
                                     baseAllOccs[k] == ei))
                                    conflicts = true;
                            }
                            if (!conflicts)
                            {
                                aw.ok = true;
                                aw.ids = baseIds;
                                aw.allOccs = baseAllOccs;
                                aw.occ = baseOcc;
                                aw.cost = baseCost;
                            }
                            else
                            {
                                wbCtx.excludeAttIdx = ei;
                                wbCtx.bestCost = maxGainByAtt[ai];
                                wbCtx.found = false;
                                wbCtx.bestIds.clear();
                                aw.allOccs.clear();
                                wbCtx.bestAllOccs = &aw.allOccs;
                                wbCtx.bestOccOut = std::numeric_limits<std::size_t>::max();
                                CombatHelper::wallbreakDfs(wbCtx, 0, screen.hp, 0, std::numeric_limits<std::size_t>::max(), 0);
                                aw.ok = wbCtx.found;
                                aw.ids = wbCtx.bestIds;
                                aw.occ = wbCtx.bestOccOut;
                                aw.cost = wbCtx.bestCost;
                            }
                        }
                        if (!aw.ok)
                            continue;
                        const MilliFunds totalGain = screenLoss + net - attForgo - aw.cost;
                        if (totalGain > 0)
                        {
                            VacateStrikeCandidate st;
                            st.attackerIdx = ei;
                            st.killerEnemyIndices = aw.ids;
                            st.occEnemyIndices = aw.allOccs;
                            st.openedTile = screen.pos;
                            st.screenFriendlyIdx = si;
                            st.victimIdx = fi;
                            st.netGain = totalGain;
                            st.killerCostOffset = aw.cost + attForgo;
                            st.victimAfterHp = afterV;
                            strikes.push_back(std::move(st));
                        }
                    }
                }
            }
        }
        if (strikes.empty())
            return out;

        CombatHelper::selectVacateStrikes(*this, attackers, victims, strikes, out);
        return out;
    }

    F1RetaliationResult UnifiedTeamEvaluator::computeF1RetaliationValue(
        const ReplyPassEvaluation & eval, std::span<const int> vacateKills,
        std::span<const VacateRetaliationStrike> vacateStrikes, bool forEnemy,
        std::span<const int> skipShooters) const
    {
        F1RetaliationResult res;
        fillF1RetaliationValue(res, eval, vacateKills, vacateStrikes, forEnemy, skipShooters);
        return res;
    }

    void UnifiedTeamEvaluator::fillF1RetaliationValue(F1RetaliationResult & res,
        const ReplyPassEvaluation & eval, std::span<const int> vacateKills,
        std::span<const VacateRetaliationStrike> vacateStrikes, bool forEnemy, std::span<const int> skipShooters) const
    {
        res.total = res.minimaxTotal = res.shotsMinimaxTotal = 0;
        res.enemyAfterF1.clear();
        res.usedFriendlies.clear();
        res.friendlyNextPos.clear();
        res.friendlyAfterF1.clear();
        res.deterredShooters.clear();
        res.deterredCapShooters.clear();
        res.deterredF1NetByShooter.clear();
        res.executedF1NetByShooter.clear();
        res.deterredE0RealizedByShooter.clear();
        res.deterredVacateRealizedByShooter.clear();
        res.deterredRetaliatorsByShooter.clear();
        res.deterredRetaliatorsDetailByShooter.clear();
        res.deterredEnemyAfterF1ByShooter.clear();
        res.executedEnemyAfterF1.clear();
        res.executedUsedFriendlies.clear();
        res.executedFriendlyNextPos.clear();
        if (m_stockField.horizonTurns() == 1)
            return;
        if (!forEnemy && eval.shots.empty() && vacateStrikes.empty())
            return;
        if (!m_local.weapon && !m_local.weaponSlots)
            return;
        PostReplyBoardState state =
            (m_fast && m_fast->postReplyState.sourceEval == &eval && vacateKills.empty() && skipShooters.empty())
            ? m_fast->postReplyState
            : buildPostReplyBoardState(eval, vacateKills, skipShooters);
        applyVacateHandoffs(state, vacateStrikes);

        std::vector<ReadyRetaliator> readyUnits;
        readyUnits.reserve(m_unitCount);
        const std::uint32_t occRetGen = forEnemy ? nextOccEnemyGen() : nextOccFriendlyGen();
        auto & occRetGenGrid = forEnemy ? m_occEnemyGen : m_occFriendlyGen;
        auto & occRetKiGrid = forEnemy ? m_occEnemyKi : m_occFriendlyKi;
        const auto stampRetOcc = [&](int ki, TilePoint pos) {
            if (pos.x >= 0 && pos.x < m_local.width && pos.y >= 0 && pos.y < m_local.height)
            {
                const std::size_t cIdx = static_cast<std::size_t>(pos.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(pos.x);
                occRetGenGrid[cIdx] = occRetGen;
                occRetKiGrid[cIdx] = ki;
            }
        };

        for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
        {
            const auto & up = m_local.units[ki];
            if (up.enemy != forEnemy || state.aliveAfterReply[ki] == 0 || state.isLoadBundled[ki] != 0)
                continue;
            const TilePoint pos = state.posAfterReply[ki];
            stampRetOcc(static_cast<int>(ki), pos);
            if (!unitHasNativeWeapon(static_cast<int>(ki)))
                continue;
            const int slot = state.actorSlotForKi[ki];
            if (!forEnemy && slot != NO_UNIT)
            {
                const auto & actor = eval.actors[static_cast<std::size_t>(slot)];
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                if (member.stockRow != NO_STOCK_ROW && cand.capture.has_value() && cand.capture->turnsUntilOwned > 0)
                    continue;
            }
            else if (up.capper && ki < m_knowledge.units().size() && m_knowledge.units()[ki].capturePoints > 0)
            {
                continue;
            }
            const auto [minR, maxR] = unitAttackRange(static_cast<int>(ki));
            readyUnits.push_back({static_cast<int>(ki), pos, state.hpAfterReply[ki], std::max(0, up.movement),
                                  minR, maxR, up.replacementCost, unitCanMoveAndFire(static_cast<int>(ki)), false});
        }
        if (readyUnits.empty())
            return;

        std::vector<LiveEnemyE1> liveOpponents;
        liveOpponents.reserve(m_unitCount);
        const std::uint32_t occOppGen = forEnemy ? nextOccFriendlyGen() : nextOccEnemyGen();
        auto & occOppGenGrid = forEnemy ? m_occFriendlyGen : m_occEnemyGen;
        auto & occOppKiGrid = forEnemy ? m_occFriendlyKi : m_occEnemyKi;

        for (std::size_t o = 0; o < m_local.units.size(); ++o)
        {
            const auto & op = m_local.units[o];
            if (op.enemy == forEnemy || state.aliveAfterReply[o] == 0)
                continue;
            TilePoint oPos = state.posAfterReply[o];
            bool firedE0 = state.firedInE0[o] != 0;
            if (firedE0 && state.e0FiringTile[o] != INVALID_TILE)
                oPos = state.e0FiringTile[o];
            if (!firedE0)
            {
                for (const auto & vs : vacateStrikes)
                {
                    if (vs.attackerKi == static_cast<int>(o))
                    {
                        firedE0 = true;
                        if (vs.firingTile != INVALID_TILE)
                            oPos = vs.firingTile;
                        break;
                    }
                }
            }
            if (oPos.x >= 0 && oPos.x < m_local.width && oPos.y >= 0 && oPos.y < m_local.height)
            {
                const std::size_t cIdx = static_cast<std::size_t>(oPos.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(oPos.x);
                occOppGenGrid[cIdx] = occOppGen;
                occOppKiGrid[cIdx] = static_cast<int>(o);
                const auto [oMinR, oMaxR] = unitAttackRange(static_cast<int>(o));
                if (unitHasNativeWeapon(static_cast<int>(o)) && oMaxR > 0)
                {
                    liveOpponents.push_back(LiveEnemyE1{
                        .ki = static_cast<int>(o), .pos = oPos, .hp = state.hpAfterReply[o],
                        .grid = pawnTravelGrid(op), .move = std::max(0, op.movement),
                        .minR = oMinR, .maxR = oMaxR,
                        .canMoveAndFire = unitCanMoveAndFire(static_cast<int>(o)),
                        .firedE0 = firedE0, .cost = op.replacementCost,
                    });
                }
            }
        }

        const std::vector<MilliFunds> f1ResidualCargo = CombatHelper::computeResidualCargoCosts(*this, eval);
        std::vector<MilliFunds> e0RealizedByShooter(m_local.units.size(), 0);
        std::vector<std::uint8_t> f1CargoCredited(m_local.units.size(), 0);
        std::vector<int> capperShooters;
        if (!forEnemy)
        {
            for (const auto & s : eval.shots)
            {
                if (s.shooterIndex < 0 || static_cast<std::size_t>(s.shooterIndex) >= e0RealizedByShooter.size())
                    continue;
                if (!skipShooters.empty() &&
                    std::ranges::find(skipShooters, s.shooterIndex) != skipShooters.end())
                    continue;
                MilliFunds realizedStake = std::max<MilliFunds>(0, s.targetCapital - s.counterCapital);
                if (s.hpStepsAfter <= 0 &&
                    s.targetKnowledge >= 0 && static_cast<std::size_t>(s.targetKnowledge) < m_local.units.size() &&
                    f1CargoCredited[static_cast<std::size_t>(s.targetKnowledge)] == 0)
                {
                    f1CargoCredited[static_cast<std::size_t>(s.targetKnowledge)] = 1;
                    const MilliFunds cargo = f1ResidualCargo[static_cast<std::size_t>(s.targetKnowledge)];
                    if (cargo > 0)
                        checkedAdd(realizedStake, cargo);
                }
                if (realizedStake > 0)
                    checkedAdd(e0RealizedByShooter[static_cast<std::size_t>(s.shooterIndex)], realizedStake);
                bool isCapTarget = false;
                if (s.target < eval.actors.size())
                {
                    const auto & act = eval.actors[s.target];
                    if (act.actorSlot >= 0 && static_cast<std::size_t>(act.actorSlot) < m_problem.actors().size())
                    {
                        const auto & mem = m_problem.actors()[static_cast<std::size_t>(act.actorSlot)];
                        if (act.candidateIndex >= 0 &&
                            static_cast<std::size_t>(act.candidateIndex) < mem.candidates.size() &&
                            mem.candidates[static_cast<std::size_t>(act.candidateIndex)].capture.has_value())
                        {
                            isCapTarget = true;
                        }
                    }
                }
                else
                {
                    const std::size_t obsIdx = s.target - eval.actors.size();
                    if (obsIdx < m_local.observedDefenders.size())
                    {
                        const auto & obs = m_local.observedDefenders[obsIdx];
                        if (obs.knowledgeIndex >= 0 &&
                            static_cast<std::size_t>(obs.knowledgeIndex) < m_knowledge.units().size() &&
                            m_knowledge.units()[static_cast<std::size_t>(obs.knowledgeIndex)].capturePoints > 0)
                            isCapTarget = true;
                    }
                }
                if (isCapTarget && std::ranges::find(capperShooters, s.shooterIndex) == capperShooters.end())
                    capperShooters.push_back(s.shooterIndex);
            }
        }

        std::vector<double> shooterRemHpVal(m_local.units.size(), 0.0);
        std::vector<std::uint8_t> shooterRemHpSet(m_local.units.size(), 0);
        std::vector<TilePoint> claimedF1Squares;

        CombatHelper::F1RetaliationCtx retCtx{
            *this, eval, state, forEnemy, capperShooters, liveOpponents,
            occRetGen, occRetGenGrid, occRetKiGrid,
            occOppGen, occOppGenGrid, occOppKiGrid,
            readyUnits, shooterRemHpVal, shooterRemHpSet, claimedF1Squares, res
        };

        if (!forEnemy)
        {
            std::vector<CombatHelper::RetaliationTargetSpec> shotTargets;
            shotTargets.reserve(eval.shots.size());
            std::vector<std::uint8_t> seenShotKi(m_local.units.size(), 0);
            for (const auto & shot : eval.shots)
            {
                if (shot.shooterIndex < 0 || static_cast<std::size_t>(shot.shooterIndex) >= e0RealizedByShooter.size())
                    continue;
                if (!skipShooters.empty() &&
                    std::ranges::find(skipShooters, shot.shooterIndex) != skipShooters.end())
                    continue;
                if (seenShotKi[static_cast<std::size_t>(shot.shooterIndex)] != 0)
                    continue;
                seenShotKi[static_cast<std::size_t>(shot.shooterIndex)] = 1;
                shotTargets.push_back({
                    shot.shooterIndex, shot.firingTile,
                    &e0RealizedByShooter[static_cast<std::size_t>(shot.shooterIndex)], 0, false});
            }
            CombatHelper::retaliateAgainstBatch(retCtx, shotTargets);
            res.shotsMinimaxTotal = res.minimaxTotal;

            std::vector<CombatHelper::RetaliationTargetSpec> vacateTargets;
            vacateTargets.reserve(vacateStrikes.size());
            for (const auto & vs : vacateStrikes)
            {
                if (vs.attackerKi < 0 || vs.netGain <= 0)
                    continue;
                if (!skipShooters.empty() &&
                    std::ranges::find(skipShooters, vs.attackerKi) != skipShooters.end())
                    continue;
                vacateTargets.push_back({vs.attackerKi, vs.firingTile, nullptr, vs.netGain, true});
            }
            CombatHelper::retaliateAgainstBatch(retCtx, vacateTargets);
        }
        else
        {
            std::vector<CombatHelper::RetaliationTargetSpec> ownTargets;
            ownTargets.reserve(eval.actors.size());
            for (const auto & actor : eval.actors)
            {
                if (actor.stepsAfterReply <= 0 || actor.ownShot.target < 0)
                    continue;
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                const MilliFunds ownRealized = std::max<MilliFunds>(0, actor.ownShot.targetCapital - actor.ownShot.counterCapital);
                ownTargets.push_back({member.knowledgeUnitIndex, cand.destination, nullptr, ownRealized, false});
            }
            CombatHelper::retaliateAgainstBatch(retCtx, ownTargets);
        }
        return;
    }

    // WAVE1-TEST-SHIM: test-only 1-turn trapped-victim check retained for legacy unit tests; never called in evaluateCore.
    MilliFunds UnifiedTeamEvaluator::testFollowupTrapLoss(const ReplyPassEvaluation & eval) const
    {
        if (m_local.width <= 0 || m_local.height <= 0 || (!m_local.weapon && !m_local.weaponSlots))
            return 0;
        const PostReplyBoardState state = buildPostReplyBoardState(eval);
        const std::uint32_t occEnemyGen = nextOccEnemyGen();
        const std::uint32_t occFriendlyGen = nextOccFriendlyGen();
        for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
        {
            if (state.aliveAfterReply[ki] == 0)
                continue;
            const TilePoint p = state.posAfterReply[ki];
            if (p.x < 0 || p.x >= m_local.width || p.y < 0 || p.y >= m_local.height)
                continue;
            const std::size_t c = static_cast<std::size_t>(p.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(p.x);
            if (m_local.units[ki].enemy)
            {
                m_occEnemyGen[c] = occEnemyGen;
                m_occEnemyKi[c] = static_cast<int>(ki);
            }
            else if (state.isLoadBundled[ki] == 0)
            {
                m_occFriendlyGen[c] = occFriendlyGen;
                m_occFriendlyKi[c] = static_cast<int>(ki);
            }
        }
        MilliFunds worstLoss = 0;
        for (const auto & actor : eval.actors)
        {
            const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            const int ki = member.knowledgeUnitIndex;
            if (ki < 0 || static_cast<std::size_t>(ki) >= m_local.units.size() || state.aliveAfterReply[ki] == 0)
                continue;
            const auto & fp = m_local.units[static_cast<std::size_t>(ki)];
            if (actor.stepsAfterReply >= (static_cast<std::size_t>(ki) < m_knowledge.units().size()
                                              ? m_knowledge.units()[static_cast<std::size_t>(ki)].hpRounded
                                              : UNIT_HP_STEPS))
                continue;
            const int fGrid = pawnTravelGrid(fp);
            const TilePoint start = state.posAfterReply[static_cast<std::size_t>(ki)];
            collectReachableEscapeTiles(
                ki, fGrid, start, std::max(TRAP_ESCAPE_DEFAULT_MOVE, fp.movement), fp.ignoresCollision, occEnemyGen);
            if (m_escapeTilesScratch.empty())
                m_escapeTilesScratch.push_back(start);
            MilliFunds bestSafeOutcome = combatCapitalLoss(fp.replacementCost, state.hpAfterReply[ki], 0.0);
            for (const TilePoint esc : m_escapeTilesScratch)
            {
                MilliFunds hitWorst = 0;
                for (std::size_t eKi = 0; eKi < m_local.units.size(); ++eKi)
                {
                    const auto & ep = m_local.units[eKi];
                    if (!ep.present || !ep.enemy || state.aliveAfterReply[eKi] == 0)
                        continue;
                    const auto [eMinR, eMaxR] = unitAttackRange(static_cast<int>(eKi));
                    const int mv = unitCanMoveAndFire(static_cast<int>(eKi)) ? ep.movement : 0;
                    if (!canEnemyReachAttackOccupied(static_cast<int>(eKi), state.posAfterReply[eKi], esc,
                                                     mv, eMinR, eMaxR, occFriendlyGen, start))
                        continue;
                    const double dmg = maxWeaponBaseDamage(static_cast<int>(eKi), ki, eMinR);
                    if (dmg <= 0.0)
                        continue;
                    const TerrainDefenseRule def = m_local.defense ? m_local.defense(ki, esc) : TerrainDefenseRule{};
                    const double hit = engineShotDamage(terrainReducedDamage(def, dmg, state.hpAfterReply[eKi],
                                                                             ceilHpSteps(state.hpAfterReply[ki])));
                    const double after = engineHpAfterReply(state.hpAfterReply[ki], hit);
                    hitWorst = std::max(hitWorst, combatCapitalLoss(fp.replacementCost, state.hpAfterReply[ki], after));
                }
                bestSafeOutcome = std::min(bestSafeOutcome, hitWorst);
            }
            checkedAdd(worstLoss, bestSafeOutcome);
        }
        return worstLoss;
    }
} // namespace Coordinator
