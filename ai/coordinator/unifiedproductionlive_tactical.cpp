#include "ai/coordinator/unifiedproductionlive_internal.h"
#include "ai/coordinator/unifiedproduction_internal.h"
#include "ai/coordinator/unifiedspecialactions.h"
#include "game/building.h"
#include "game/gamemap.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"
#include "game/victoryrule.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <ranges>

namespace Coordinator::ProdLiveInternal
{
    namespace
    {
        MilliFunds computeSideProjectedSiloLoss(
            const std::vector<MilliFunds> & curve, std::size_t liveCnt,
            std::size_t siteCnt, std::int32_t reachTurn, std::int32_t horizon,
            double blastTiles, double dmgFrac)
        {
            if (curve.empty() || reachTurn >= horizon)
                return 0;
            const std::size_t tIdx = static_cast<std::size_t>(
                std::clamp<std::int32_t>(reachTurn, 0, static_cast<std::int32_t>(curve.size()) - 1));
            const MilliFunds capAtT = curve[tIdx];
            if (capAtT <= 0)
                return 0;
            const double projUnits = std::max(
                1.0, static_cast<double>(liveCnt) +
                    static_cast<double>(tIdx) * static_cast<double>(std::max<std::size_t>(1, siteCnt)));
            const double clusterShare = std::min(1.0, blastTiles / projUnits);
            return static_cast<MilliFunds>(std::llround(static_cast<double>(capAtT) * dmgFrac * clusterShare));
        }

        MilliFunds saturatingStakeAdd(MilliFunds base, MilliFunds bonus) noexcept
        {
            if (bonus <= 0)
                return base;
            static constexpr MilliFunds STAKE_HEADROOM_DIVISOR = 4;
            static constexpr MilliFunds MAX_SAFE_STAKE =
                std::numeric_limits<MilliFunds>::max() / STAKE_HEADROOM_DIVISOR;
            if (base >= MAX_SAFE_STAKE || bonus >= MAX_SAFE_STAKE - base)
                return MAX_SAFE_STAKE;
            return base + bonus;
        }

        void addFriendlyUnitStake(SideUnitRoster & roster, std::size_t fi, MilliFunds bonus)
        {
            if (bonus <= 0 || fi >= roster.input.friendlyCombatUnits.size() ||
                fi >= roster.friendlyCombatLiveUnits.size())
            {
                return;
            }
            Unit * pFu = roster.friendlyCombatLiveUnits[fi];
            auto & fu = roster.input.friendlyCombatUnits[fi];
            const double hpFrac = pFu != nullptr
                ? std::clamp(static_cast<double>(pFu->getHp()) / UNIFIED_PROD_FULL_HP, 0.0, 1.0)
                : 1.0;
            fu.replacementCost = saturatingStakeAdd(fu.replacementCost, bonus);
            const MilliFunds liveBonus = static_cast<MilliFunds>(std::llround(static_cast<double>(bonus) * hpFrac));
            fu.liveCapital = saturatingStakeAdd(fu.liveCapital, liveBonus);
        }

        bool isCountableVictoryUnit(Unit * pUnit, VictoryRule & rule)
        {
            if (pUnit == nullptr || pUnit->getOwner() == nullptr)
                return false;
            if (rule.getRuleValue(1) == 0)
                return true;
            Player * pOwner = pUnit->getOwner();
            if (pOwner->getUnitCount() == rule.getRuleProgress(0, pOwner))
                return true;
            return !(pUnit->getBaseMovementPoints() <= 0 && !pUnit->hasWeapons() &&
                     !pUnit->canCapture() && pUnit->getActionList().isEmpty());
        }

        qint32 countPlayerVictoryUnits(VictoryRule & rule, Player & player)
        {
            return std::max<qint32>(0, rule.getRuleProgress(0, &player));
        }

        bool isUnitsDomRuleQualified(VictoryRule & rule, Player & player, qint32 curCount, qint32 threshold)
        {
            if (threshold <= 0)
                return false;
            if (auto * vars = rule.getVariables(); vars != nullptr)
            {
                if (auto * var = vars->getVariable(QStringLiteral("Active") + QString::number(player.getPlayerID()));
                    var != nullptr)
                {
                    return var->readDataInt32() >= threshold;
                }
            }
            return curCount >= threshold;
        }

        bool hasOpenAffordableProduction(
            LiveBoardFactCache & ctx, const SideUnitRoster & roster, Player & player)
        {
            const qint32 pid = player.getPlayerID();
            if (pid < 0 || static_cast<std::size_t>(pid) >= ctx.prodSitesByOwner.size())
                return false;
            const auto & ownerSites = ctx.prodSitesByOwner[static_cast<std::size_t>(pid)];
            if (ownerSites.empty())
                return false;
            const MilliFunds availFunds = saturatingStakeAdd(
                toMilliFunds(std::max<qint32>(0, player.getFunds())), ctx.ownerIncome(player));
            for (const PropertyFacts * pProp : ownerSites)
            {
                if (pProp == nullptr || !ctx.map.onMap(pProp->x, pProp->y))
                    continue;
                Terrain * pT = ctx.map.getTerrain(pProp->x, pProp->y);
                Unit * pOcc = pT != nullptr ? pT->getUnit() : nullptr;
                if (pOcc != nullptr && pOcc->getOwner() != nullptr && player.isEnemy(pOcc->getOwner()))
                    continue;
                const TilePoint siteTile{pProp->x, pProp->y};
                bool matchedSite = false;
                for (const auto & site : roster.input.sites)
                {
                    if (site.tile != siteTile)
                        continue;
                    matchedSite = true;
                    for (std::size_t bi = 0; bi < site.buildableTemplateIndices.size(); ++bi)
                    {
                        const int ti = site.buildableTemplateIndices[bi];
                        if (ti < 0 || static_cast<std::size_t>(ti) >= roster.input.templates.size())
                            continue;
                        const MilliFunds cost =
                            (bi < site.buildableTemplateCosts.size() && site.buildableTemplateCosts[bi] > 0)
                            ? site.buildableTemplateCosts[bi]
                            : roster.input.templates[static_cast<std::size_t>(ti)].cost;
                        if (cost > 0 && cost <= availFunds)
                            return true;
                    }
                    break;
                }
                if (!matchedSite && availFunds > 0)
                    return true;
            }
            return false;
        }

        void applyUnitVictoryStakes(
            LiveBoardFactCache & ctx, SideUnitRoster & roster,
            std::span<const MilliFunds> capByPlayer,
            MilliFunds ownElimStake, MilliFunds ownTeamElimStake,
            MilliFunds hostileElimStake, std::int32_t horizon)
        {
            if (ctx.pRules == nullptr)
                return;
            const qint32 pCount = ctx.map.getPlayerCount();
            if (VictoryRule * pElim = ctx.pRules->getVictoryRule(QString::fromLatin1(VICTORYRULE_ELIMINATION)))
            {
                const qint32 killLim = pElim->getRuleValue(0);
                if (killLim > 0)
                {
                    const bool teamMode = pElim->getRuleValue(1) == 1;
                    const qint32 ownKills = std::max<qint32>(0, pElim->getRuleProgress(0, &roster.viewer));
                    const qint32 ownRem = std::max<qint32>(1, killLim - ownKills);
                    const MilliFunds elimEnemyBonus = hostileElimStake / ownRem;
                    for (std::size_t ei = 0; ei < roster.input.enemies.size() && ei < roster.hostileLiveUnits.size(); ++ei)
                    {
                        if (roster.hostileLiveUnits[ei] != nullptr)
                            roster.input.enemies[ei].replacementCost =
                                saturatingStakeAdd(roster.input.enemies[ei].replacementCost, elimEnemyBonus);
                    }
                    qint32 maxEnemyKills = 0;
                    for (qint32 pi = 0; pi < pCount; ++pi)
                    {
                        Player * pEn = ctx.map.getPlayer(pi);
                        if (pEn != nullptr && !pEn->getIsDefeated() && roster.viewer.isEnemy(pEn))
                            maxEnemyKills = std::max(maxEnemyKills, std::max<qint32>(0, pElim->getRuleProgress(0, pEn)));
                    }
                    const qint32 enRem = std::max<qint32>(1, killLim - maxEnemyKills);
                    const MilliFunds ownRuleStake = teamMode ? ownTeamElimStake : ownElimStake;
                    const MilliFunds elimOwnBonus = ownRuleStake / enRem;
                    for (std::size_t fi = 0;
                         fi < roster.input.friendlyCombatUnits.size() && fi < roster.friendlyCombatLiveUnits.size(); ++fi)
                    {
                        Unit * pFu = roster.friendlyCombatLiveUnits[fi];
                        if (pFu != nullptr && (teamMode || pFu->getOwner() == &roster.viewer))
                            addFriendlyUnitStake(roster, fi, elimOwnBonus);
                    }
                }
            }
            if (VictoryRule * pCo = ctx.pRules->getVictoryRule(QString::fromLatin1(VICTORYRULE_COUNITLOST)))
            {
                const qint32 coLim = pCo->getRuleValue(0);
                if (coLim > 0)
                {
                    for (std::size_t ei = 0; ei < roster.input.enemies.size() && ei < roster.hostileLiveUnits.size(); ++ei)
                    {
                        Unit * pEu = roster.hostileLiveUnits[ei];
                        if (pEu == nullptr || pEu->getOwner() == nullptr)
                            continue;
                        if (pEu->getUnitRank() == GameEnums::UnitRank_CO0 ||
                            pEu->getUnitRank() == GameEnums::UnitRank_CO1)
                        {
                            Player * pE = pEu->getOwner();
                            const int eid = pE->getPlayerID();
                            const MilliFunds targetCap = (eid >= 0 && static_cast<std::size_t>(eid) < capByPlayer.size())
                                ? capByPlayer[static_cast<std::size_t>(eid)] : hostileElimStake;
                            const MilliFunds targetElim = saturatingStakeAdd(
                                targetCap, scalePaybackToRelevanceHorizon(ctx.ownerIncome(*pE) * horizon, horizon));
                            const qint32 remCo = std::max<qint32>(1, coLim - pCo->getRuleProgress(0, pE));
                            roster.input.enemies[ei].replacementCost =
                                saturatingStakeAdd(roster.input.enemies[ei].replacementCost, targetElim / remCo);
                        }
                    }
                    for (std::size_t fi = 0;
                         fi < roster.input.friendlyCombatUnits.size() && fi < roster.friendlyCombatLiveUnits.size(); ++fi)
                    {
                        Unit * pFu = roster.friendlyCombatLiveUnits[fi];
                        if (pFu == nullptr || pFu->getOwner() == nullptr)
                            continue;
                        if (pFu->getUnitRank() == GameEnums::UnitRank_CO0 ||
                            pFu->getUnitRank() == GameEnums::UnitRank_CO1)
                        {
                            Player * pF = pFu->getOwner();
                            const int fid = pF->getPlayerID();
                            const MilliFunds fCap = (fid >= 0 && static_cast<std::size_t>(fid) < capByPlayer.size())
                                ? capByPlayer[static_cast<std::size_t>(fid)] : ownElimStake;
                            const MilliFunds fElim = saturatingStakeAdd(
                                fCap, scalePaybackToRelevanceHorizon(ctx.ownerIncome(*pF) * horizon, horizon));
                            const qint32 remCo = std::max<qint32>(1, coLim - pCo->getRuleProgress(0, pF));
                            addFriendlyUnitStake(roster, fi, fElim / remCo);
                        }
                    }
                }
            }
            if (VictoryRule * pNoUnits = ctx.pRules->getVictoryRule(QString::fromLatin1(VICTORYRULE_NOUNITS)))
            {
                std::vector<MilliFunds> bonusByPlayer(static_cast<std::size_t>(std::max<qint32>(1, pCount)), 0);
                for (qint32 pi = 0; pi < pCount; ++pi)
                {
                    Player * pPl = ctx.map.getPlayer(pi);
                    if (pPl == nullptr || pPl->getIsDefeated() || hasOpenAffordableProduction(ctx, roster, *pPl))
                        continue;
                    const qint32 nAlive = countPlayerVictoryUnits(*pNoUnits, *pPl);
                    if (nAlive <= 0)
                        continue;
                    const MilliFunds incHorizon =
                        scalePaybackToRelevanceHorizon(ctx.ownerIncome(*pPl) * horizon, horizon);
                    if (incHorizon > 0)
                        bonusByPlayer[static_cast<std::size_t>(pi)] = incHorizon / nAlive;
                }
                for (std::size_t ei = 0; ei < roster.input.enemies.size() && ei < roster.hostileLiveUnits.size(); ++ei)
                {
                    Unit * pEu = roster.hostileLiveUnits[ei];
                    if (!isCountableVictoryUnit(pEu, *pNoUnits) || pEu->getOwner() == nullptr)
                        continue;
                    const int eid = pEu->getOwner()->getPlayerID();
                    if (eid >= 0 && static_cast<std::size_t>(eid) < bonusByPlayer.size())
                    {
                        roster.input.enemies[ei].replacementCost = saturatingStakeAdd(
                            roster.input.enemies[ei].replacementCost, bonusByPlayer[static_cast<std::size_t>(eid)]);
                    }
                }
                for (std::size_t fi = 0;
                     fi < roster.input.friendlyCombatUnits.size() && fi < roster.friendlyCombatLiveUnits.size(); ++fi)
                {
                    Unit * pFu = roster.friendlyCombatLiveUnits[fi];
                    if (!isCountableVictoryUnit(pFu, *pNoUnits) || pFu->getOwner() == nullptr)
                        continue;
                    const int fid = pFu->getOwner()->getPlayerID();
                    if (fid >= 0 && static_cast<std::size_t>(fid) < bonusByPlayer.size())
                        addFriendlyUnitStake(roster, fi, bonusByPlayer[static_cast<std::size_t>(fid)]);
                }
            }
            if (VictoryRule * pDom = ctx.pRules->getVictoryRule(QString::fromLatin1(VICTORYRULE_UNITSDOMINATION)))
            {
                const qint32 threshold = pDom->getRuleValue(0);
                if (threshold > 0)
                {
                    std::vector<MilliFunds> bonusByPlayer(static_cast<std::size_t>(std::max<qint32>(1, pCount)), 0);
                    for (qint32 pi = 0; pi < pCount; ++pi)
                    {
                        Player * pPl = ctx.map.getPlayer(pi);
                        if (pPl == nullptr || pPl->getIsDefeated())
                            continue;
                        const qint32 curUnits = countPlayerVictoryUnits(*pDom, *pPl);
                        if (!isUnitsDomRuleQualified(*pDom, *pPl, curUnits, threshold))
                            continue;
                        const qint32 margin = curUnits - threshold + 1;
                        if (margin <= 0)
                            continue;
                        const MilliFunds pCap = static_cast<std::size_t>(pi) < capByPlayer.size()
                            ? capByPlayer[static_cast<std::size_t>(pi)] : 0;
                        const MilliFunds pElim = saturatingStakeAdd(
                            pCap, scalePaybackToRelevanceHorizon(ctx.ownerIncome(*pPl) * horizon, horizon));
                        if (pElim > 0)
                            bonusByPlayer[static_cast<std::size_t>(pi)] = pElim / margin;
                    }
                    for (std::size_t ei = 0; ei < roster.input.enemies.size() && ei < roster.hostileLiveUnits.size(); ++ei)
                    {
                        Unit * pEu = roster.hostileLiveUnits[ei];
                        if (!isCountableVictoryUnit(pEu, *pDom) || pEu->getOwner() == nullptr)
                            continue;
                        const int eid = pEu->getOwner()->getPlayerID();
                        if (eid >= 0 && static_cast<std::size_t>(eid) < bonusByPlayer.size())
                        {
                            roster.input.enemies[ei].replacementCost = saturatingStakeAdd(
                                roster.input.enemies[ei].replacementCost, bonusByPlayer[static_cast<std::size_t>(eid)]);
                        }
                    }
                    for (std::size_t fi = 0;
                         fi < roster.input.friendlyCombatUnits.size() && fi < roster.friendlyCombatLiveUnits.size(); ++fi)
                    {
                        Unit * pFu = roster.friendlyCombatLiveUnits[fi];
                        if (!isCountableVictoryUnit(pFu, *pDom) || pFu->getOwner() == nullptr)
                            continue;
                        const int fid = pFu->getOwner()->getPlayerID();
                        if (fid >= 0 && static_cast<std::size_t>(fid) < bonusByPlayer.size())
                            addFriendlyUnitStake(roster, fi, bonusByPlayer[static_cast<std::size_t>(fid)]);
                    }
                }
            }
        }

        MilliFunds computeProjectedSiloSwing(
            const std::vector<MilliFunds> & ownCurve, const std::vector<MilliFunds> & enemyCurve,
            std::size_t ownLiveCnt, std::size_t enemyLiveCnt,
            std::size_t ownSiteCnt, std::size_t enemySiteCnt,
            std::int32_t ownReach, std::int32_t enemyReach,
            std::int32_t horizon, MilliFunds liveOffSwing, MilliFunds liveDefSwing,
            SiloRuleParameters rules, std::size_t mapCells)
        {
            const auto radius = static_cast<double>(rules.blastRadius);
            const double blastTiles = std::min(static_cast<double>(mapCells), 1.0 + 2.0 * radius * (radius + 1.0));
            const double dmgFrac = std::min(1.0, static_cast<double>(rules.damageSteps) / UNIFIED_PROD_FULL_HP);
            const MilliFunds offSwing = ownReach < horizon
                ? std::max(liveOffSwing, computeSideProjectedSiloLoss(
                                             enemyCurve, enemyLiveCnt, enemySiteCnt, ownReach, horizon, blastTiles, dmgFrac))
                : 0;
            const MilliFunds defSwing = enemyReach < horizon
                ? std::max(liveDefSwing, computeSideProjectedSiloLoss(
                                             ownCurve, ownLiveCnt, ownSiteCnt, enemyReach, horizon, blastTiles, dmgFrac))
                : 0;
            return offSwing + defSwing;
        }

        struct ImmediateThreatScratch
        {
            LiveBoardFactCache & ctx;
            ProductionModelInput & dstInput;
            std::span<Unit * const> hostileUnits;
            std::span<const std::uint8_t> friendlyOcc;
            std::span<const std::uint8_t> enemyOcc;
            std::span<const int> friendlyKiAtCell;
            std::span<Unit * const> friendlyPtrByKi;
            std::span<const int> ownSiteAtCell;
            std::vector<std::uint8_t> & outThreatMask;
            std::vector<std::uint32_t> friendlyStrikeSeenGen;
            std::uint32_t friendlyStrikeGen{0};
            std::vector<std::int32_t> e0Dist;
            std::vector<std::uint32_t> e0SeenGen;
            std::uint32_t e0Gen{0};
        };

        void markImmediateThreatWeaponRing(ImmediateThreatScratch & st, TilePoint firingTile,
                                           std::int32_t minR, std::int32_t maxR, std::size_t ei)
        {
            const auto & eu = st.dstInput.enemies[ei];
            Unit * pEnemy = st.hostileUnits[ei];
            Player & eOwner = *pEnemy->getOwner();
            const int x0 = std::max(0, firingTile.x - maxR);
            const int x1 = std::min(st.dstInput.width - 1, firingTile.x + maxR);
            const int y0 = std::max(0, firingTile.y - maxR);
            const int y1 = std::min(st.dstInput.height - 1, firingTile.y + maxR);
            for (int y = y0; y <= y1; ++y)
            {
                for (int x = x0; x <= x1; ++x)
                {
                    const TilePoint target{x, y};
                    const int md = manhattanDistance(firingTile, target);
                    if (md < minR || md > maxR)
                        continue;
                    const std::size_t cell = st.ctx.maskIdxOf(target);
                    st.outThreatMask[cell] = 1;
                    if (target == firingTile)
                        continue;
                    const int ownSi = st.ownSiteAtCell[cell];
                    if (ownSi >= 0)
                        st.dstInput.sites[static_cast<std::size_t>(ownSi)].enemyCanStrikeInE0[ei] = 1;
                    const int fKi = st.friendlyKiAtCell[cell];
                    if (fKi < 0 || st.friendlyStrikeSeenGen[static_cast<std::size_t>(fKi)] == st.friendlyStrikeGen)
                        continue;
                    st.friendlyStrikeSeenGen[static_cast<std::size_t>(fKi)] = st.friendlyStrikeGen;
                    Unit * pFriend = st.friendlyPtrByKi[static_cast<std::size_t>(fKi)];
                    if (pFriend == nullptr || pFriend->getHp() <= 0.0 || pFriend->getOwner() == nullptr)
                        continue;
                    if (pFriend->getHidden() &&
                        !st.ctx.queryStealthCanHit(eOwner, pEnemy->getUnitID(), *pFriend->getOwner(), pFriend->getUnitID()))
                    {
                        continue;
                    }
                    const double rawBaseDmg = eu.repairsOnTile
                        ? st.ctx.oracle.baseDamageWithAmmo(*pEnemy, *pFriend, md, minR, maxR)
                        : st.ctx.oracle.baseDamageAgainst(*pEnemy, *pFriend, md, minR, maxR);
                    const QPoint atkQPt(firingTile.x, firingTile.y);
                    const QPoint defQPt(x, y);
                    const double baseDmg = rawBaseDmg > 0.0
                        ? rawBaseDmg * st.ctx.queryAttackOffenseScale(
                              eOwner, *pEnemy, atkQPt, pFriend->getOwner(), pFriend, defQPt, false, false, false)
                        : rawBaseDmg;
                    if (baseDmg <= 0.0)
                        continue;
                    const double fHp = std::max(0.0, static_cast<double>(pFriend->getHp()));
                    const qint32 fallbackStars = pFriend->useTerrainDefense()
                        ? std::max<qint32>(0, st.ctx.map.getTerrain(x, y)->getDefense(pFriend)) : 0;
                    const qint32 fStars = (static_cast<std::size_t>(fKi) < st.ctx.liveUnitDefStarsByKi.size() &&
                                           st.ctx.liveUnitDefStarsByKi[static_cast<std::size_t>(fKi)] >= 0)
                        ? st.ctx.liveUnitDefStarsByKi[static_cast<std::size_t>(fKi)]
                        : fallbackStars;
                    const double fDefBonus = (static_cast<std::size_t>(fKi) < st.ctx.liveUnitDefNoTerrainByKi.size() &&
                                              !std::isnan(st.ctx.liveUnitDefNoTerrainByKi[static_cast<std::size_t>(fKi)]))
                        ? st.ctx.liveUnitDefNoTerrainByKi[static_cast<std::size_t>(fKi)]
                        : st.ctx.effectiveUnitDefenseBonusNoTerrain(*pFriend, defQPt, st.dstInput.terrainDefensePerStarPct, st.dstInput.hpDefenseReduction);
                    const double defFactor = UnifiedProductionModel::combatDefenseFactor(
                        fDefBonus, fStars, fHp, !pFriend->useTerrainDefense(),
                        st.dstInput.useAdvanceWars4DamageFormula, st.dstInput.terrainDefensePerStarPct, st.dstInput.hpDefenseReduction);
                    const double dealtHp = std::min(
                        fHp, (baseDmg * (eu.hp / UNIFIED_PROD_FULL_HP) * defFactor) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                    const MilliFunds fCost = (static_cast<std::size_t>(fKi) < st.ctx.liveUnitCostByKi.size() &&
                                              st.ctx.liveUnitCostByKi[static_cast<std::size_t>(fKi)] >= 0)
                        ? st.ctx.liveUnitCostByKi[static_cast<std::size_t>(fKi)]
                        : st.ctx.queryPlayerUnitCost(*pFriend->getOwner(), pFriend->getUnitID(), defQPt, *pFriend);
                    const double fLoss = (static_cast<double>(fCost) * dealtHp) / UNIFIED_PROD_FULL_HP;
                    const double fAfterHp = std::max(0.0, fHp - dealtHp);
                    double eCtrLoss = 0.0;
                    const auto & fk = st.ctx.knowledge.units()[static_cast<std::size_t>(fKi)];
                    const std::int32_t fMinR = std::max<std::int32_t>(1, fk.minRange);
                    const std::int32_t fMaxR = std::max(fMinR, fk.maxRange);
                    if (fAfterHp > 0.0 && pFriend->hasWeapons() &&
                        canCounterAtDist(md, fMinR, fMaxR, st.ctx.queryCanCounterOnRangeAttacks(*pFriend->getOwner(), *pFriend)))
                    {
                        const double rawCDmg = st.ctx.oracle.baseDamageWithAmmo(*pFriend, *pEnemy, md, fMinR, fMaxR);
                        const double cDmg = rawCDmg > 0.0
                            ? rawCDmg * st.ctx.queryAttackOffenseScale(*pFriend->getOwner(), *pFriend, defQPt, &eOwner, pEnemy, atkQPt, true, false, false)
                            : 0.0;
                        if (cDmg > 0.0)
                        {
                            const double eCtrDef = UnifiedProductionModel::combatDefenseFactor(
                                eu.defenseBonusPct, eu.defenseStars, eu.hp, eu.bypassesGroundScreen,
                                st.dstInput.useAdvanceWars4DamageFormula, st.dstInput.terrainDefensePerStarPct, st.dstInput.hpDefenseReduction);
                            const double cHp = std::min(
                                eu.hp, (cDmg * (fAfterHp / UNIFIED_PROD_FULL_HP) * eCtrDef) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                            eCtrLoss = (static_cast<double>(eu.replacementCost) * cHp) / UNIFIED_PROD_FULL_HP;
                        }
                    }
                    const MilliFunds netThreat = static_cast<MilliFunds>(std::llround(std::max(0.0, fLoss - eCtrLoss)));
                    if (netThreat > st.dstInput.enemies[ei].bestE0FriendlyStrikeNet)
                        st.dstInput.enemies[ei].bestE0FriendlyStrikeNet = netThreat;
                }
            }
        }

        template <typename PushFn>
        void visitImmediateThreatCell(ImmediateThreatScratch & st, const MobilityCostGrid & eGrid,
                                      std::size_t ei, bool hasWep, std::int32_t curIdx, std::int32_t d,
                                      PushFn && pushNext)
        {
            const auto & eu = st.dstInput.enemies[ei];
            const TilePoint cur{curIdx % st.dstInput.width, curIdx / st.dstInput.width};
            if (eu.canCapture && eu.captureRate > 0)
            {
                const int ownSi = st.ownSiteAtCell[static_cast<std::size_t>(curIdx)];
                if (ownSi >= 0)
                    st.dstInput.sites[static_cast<std::size_t>(ownSi)].enemyCapperCanStepInE0[ei] = 1;
            }
            const bool occupiedByPeer = cur != eu.tile && st.enemyOcc[static_cast<std::size_t>(curIdx)] != 0;
            const bool occupiedByFriend = st.friendlyOcc[static_cast<std::size_t>(curIdx)] != 0;
            if (hasWep && !occupiedByPeer && !occupiedByFriend)
                markImmediateThreatWeaponRing(st, cur, eu.minRange, eu.maxRange, ei);
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const int nx = cur.x + step.dx;
                const int ny = cur.y + step.dy;
                if (nx < 0 || ny < 0 || nx >= st.dstInput.width || ny >= st.dstInput.height)
                    continue;
                const std::size_t nextIdx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(st.dstInput.width) +
                                          static_cast<std::size_t>(nx);
                // Honor ignoresCollision so pass-through units can traverse occupied friendly tiles.
                if (!eu.ignoresCollision && st.friendlyOcc[nextIdx] != 0)
                    continue;
                const std::int32_t c = eGrid.uncheckedCost(nextIdx, dir);
                if (c == IMPASSABLE_COST)
                    continue;
                const std::int32_t nd = d + c;
                if (nd <= eu.movementPoints && (st.e0SeenGen[nextIdx] != st.e0Gen || nd < st.e0Dist[nextIdx]))
                {
                    st.e0SeenGen[nextIdx] = st.e0Gen;
                    st.e0Dist[nextIdx] = nd;
                    pushNext(nd, static_cast<std::int32_t>(nextIdx));
                }
            }
        }

        struct GuardTimeline
        {
            TilePoint curTile{INVALID_TILE};
            std::int32_t curTurn{0};
            const std::vector<std::int32_t> * curFwd{nullptr};
        };

        void advanceGuardEscortTimeline(
            LiveBoardFactCache & ctx, GuardTimeline & tl, int canonGridId, std::int32_t movePts,
            TilePoint targetTile, std::int32_t minRange, std::int32_t maxRange,
            std::int32_t arriveTurn, std::int32_t capArrive)
        {
            const std::int32_t effMin = std::max<std::int32_t>(1, minRange);
            const std::int32_t effMax = std::max(effMin, maxRange);
            TilePoint endTile = targetTile;
            if (canonGridId >= 0 && movePts > 0 && tl.curFwd != nullptr &&
                manhattanDistance(tl.curTile, targetTile) > effMax)
            {
                const auto & gr = *ctx.canonGrids[static_cast<std::size_t>(canonGridId)];
                std::int32_t bestTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                std::int32_t bestC = std::numeric_limits<std::int32_t>::max();
                for (int dy = -effMax; dy <= effMax; ++dy)
                {
                    for (int dx = -effMax; dx <= effMax; ++dx)
                    {
                        const int md = std::abs(dx) + std::abs(dy);
                        if (md < effMin || md > effMax)
                            continue;
                        const TilePoint sq{targetTile.x + dx, targetTile.y + dy};
                        if (!gr.onGrid(sq.x, sq.y))
                            continue;
                        const std::int32_t t = ctx.liveMoveTurnsBetween(canonGridId, tl.curTile, movePts, sq, tl.curFwd);
                        if (t >= UNIFIED_PROD_UNREACHABLE_TURNS)
                            continue;
                        const std::int32_t c = ctx.lookupGridCost(*tl.curFwd, sq);
                        if (t < bestTurns ||
                            (t == bestTurns &&
                             (c < bestC || (c == bestC && std::tie(sq.y, sq.x) < std::tie(endTile.y, endTile.x)))))
                        {
                            bestTurns = t;
                            bestC = c;
                            endTile = sq;
                        }
                    }
                }
            }
            tl.curTile = endTile;
            tl.curTurn = std::max(arriveTurn, capArrive) + 1;
            tl.curFwd = (canonGridId >= 0 && movePts > 0) ? &ctx.getLiveFwd(canonGridId, endTile) : nullptr;
        }

        struct LiveFerrySource
        {
            int trCanonGrid{-1};
            std::int32_t trMove{1};
            int capCanonGrid{-1};
            std::int32_t capMove{1};
            const std::vector<std::uint8_t> * canUnload{nullptr};
            std::vector<std::tuple<TilePoint, const std::vector<std::int32_t> *, std::int32_t>> departFwds;
            std::vector<std::pair<TilePoint, std::int32_t>> unloadStops;
        };

        bool gridEnterableTactical(const MobilityCostGrid & g, TilePoint t) noexcept
        {
            if (!g.onGrid(t.x, t.y))
                return false;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                if (g.cost(t.x, t.y, dir) != IMPASSABLE_COST)
                    return true;
            }
            return false;
        }

        MilliFunds propAuraSide(const LiveBoardFactCache &, std::int32_t horizon,
                                std::int32_t ownTurn, MilliFunds liveCap,
                                std::span<const MilliFunds> futureCurve, MilliFunds fallbackIncomeFlow, double bonusFrac)
        {
            if (bonusFrac <= 0.0 || ownTurn < 0 || ownTurn >= horizon || horizon <= 0)
                return 0;
            const MilliFunds fallbackFlow = futureCurve.empty() ? std::max<MilliFunds>(0, fallbackIncomeFlow) : 0;
            return UnifiedProductionModel::computeAuraSideValue(
                liveCap, futureCurve, fallbackFlow, bonusFrac, ownTurn, horizon);
        }

        MilliFunds propHorizonValue(const LiveBoardFactCache & ctx, std::int32_t horizon,
                                    const ProductionModelInput & modelInp,
                                    const ProductionCapturableProperty & cp,
                                    const UnifiedProductionModel * siteSurplusModel,
                                    MilliFunds selfFallbackFlow, MilliFunds oppFallbackFlow,
                                    std::int32_t ownTurn, bool forEnemy = false)
        {
            if (ownTurn < 0 || ownTurn >= horizon)
                return 0;
            const std::int32_t remTurns = std::max<std::int32_t>(0, horizon - ownTurn);
            const std::int32_t denomH = std::max<std::int32_t>(1, horizon);
            const MilliFunds enemyLost = cp.enemyLostIncome >= 0 ? cp.enemyLostIncome : cp.income;
            const MilliFunds swing = cp.owner == OwnerSign::Enemy ? (cp.income + enemyLost) : cp.income;
            MilliFunds total = swing > 0
                ? scalePaybackToRelevanceHorizon(swing * static_cast<MilliFunds>(remTurns), horizon)
                : 0;
            if (cp.hqEliminationValue > 0)
                total += (cp.hqEliminationValue * static_cast<MilliFunds>(remTurns)) / denomH;
            if (cp.oneShotStrategicSwing > 0)
                total += (cp.oneShotStrategicSwing * static_cast<MilliFunds>(remTurns)) / denomH;
            const std::int32_t bonusPctInt =
                std::max<std::int32_t>(0, cp.offensiveBonus) +
                std::max<std::int32_t>(0, cp.defensiveBonus);
            if (bonusPctInt > 0)
            {
                const double bonusFrac = static_cast<double>(bonusPctInt) / UNIFIED_PROD_PERCENT_SCALE;
                const MilliFunds selfCap = forEnemy ? modelInp.totalEnemyCombatCapital : modelInp.totalFriendlyCombatCapital;
                const auto & selfCurve = forEnemy ? modelInp.enemyFutureCombatCapByTurn : modelInp.futureCombatCapByTurn;
                const MilliFunds oppCap = forEnemy ? modelInp.totalFriendlyCombatCapital : modelInp.totalEnemyCombatCapital;
                const auto & oppCurve = forEnemy ? modelInp.futureCombatCapByTurn : modelInp.enemyFutureCombatCapByTurn;
                total += propAuraSide(ctx, horizon, ownTurn, selfCap, selfCurve, selfFallbackFlow, bonusFrac);
                if (cp.owner == OwnerSign::Enemy)
                    total += propAuraSide(ctx, horizon, ownTurn, oppCap, oppCurve, oppFallbackFlow, bonusFrac);
            }
            if (siteSurplusModel != nullptr && ownTurn < horizon - 1)
                total += siteSurplusModel->siteCaptureProductionSurplus(cp.tile, ownTurn, horizon);
            return total;
        }

        void appendLoadedFerryProfile(
            int gridId, std::int32_t movePts, std::span<const int> localToCanon,
            int trCanon, std::int32_t trMove, TilePoint liveTrTile,
            const std::vector<std::int32_t> & trFwd, const ProductionUnitTemplate & trTmpl,
            std::vector<std::pair<int, std::int32_t>> & seenProfiles,
            std::vector<LiveFerrySource> & outSources)
        {
            if (gridId < 0 || static_cast<std::size_t>(gridId) >= localToCanon.size() || movePts <= 0)
                return;
            const int capCanon = localToCanon[static_cast<std::size_t>(gridId)];
            if (capCanon < 0)
                return;
            const std::pair<int, std::int32_t> key{capCanon, movePts};
            if (std::ranges::find(seenProfiles, key) != seenProfiles.end())
                return;
            seenProfiles.push_back(key);
            LiveFerrySource src;
            src.trCanonGrid = trCanon;
            src.trMove = trMove;
            src.capCanonGrid = capCanon;
            src.capMove = std::max<std::int32_t>(1, movePts);
            src.canUnload = trTmpl.canUnloadAtCell.empty() ? nullptr : &trTmpl.canUnloadAtCell;
            src.departFwds.emplace_back(liveTrTile, &trFwd, 1);
            outSources.push_back(std::move(src));
        }

        void buildLiveFerrySources(
            LiveBoardFactCache & ctx, const ProductionModelInput & inp,
            std::span<const int> localToCanon, std::span<const LiveCapperAnchor> ownAnchors,
            std::vector<LiveFerrySource> & outSources)
        {
            outSources.clear();
            if (inp.friendlyTransports.empty() || ctx.liveMapCells == 0)
                return;
            for (const auto & liveTr : inp.friendlyTransports)
            {
                if (liveTr.loadingPlace <= 0 || liveTr.templateIndex < 0 ||
                    liveTr.templateIndex >= static_cast<int>(inp.templates.size()) ||
                    liveTr.tile == INVALID_TILE)
                {
                    continue;
                }
                const auto & trTmpl = inp.templates[static_cast<std::size_t>(liveTr.templateIndex)];
                if (!trTmpl.isTransporter || trTmpl.movementPoints <= 0 || trTmpl.gridId < 0 ||
                    static_cast<std::size_t>(trTmpl.gridId) >= localToCanon.size())
                {
                    continue;
                }
                const int trCanon = localToCanon[static_cast<std::size_t>(trTmpl.gridId)];
                if (trCanon < 0)
                    continue;
                const auto & trFwd = ctx.getLiveFwd(trCanon, liveTr.tile);
                const auto & trGrid = *ctx.canonGrids[static_cast<std::size_t>(trCanon)];
                const std::int32_t trMove = std::max<std::int32_t>(1, trTmpl.movementPoints);
                if (liveTr.loadedCapperCount > 0)
                {
                    std::vector<std::pair<int, std::int32_t>> seenProfiles;
                    if (!liveTr.loadedCappers.empty())
                    {
                        for (const auto & prof : liveTr.loadedCappers)
                        {
                            appendLoadedFerryProfile(
                                prof.gridId, prof.movementPoints, localToCanon, trCanon, trMove,
                                liveTr.tile, trFwd, trTmpl, seenProfiles, outSources);
                        }
                    }
                    else
                    {
                        appendLoadedFerryProfile(
                            liveTr.loadedCapperGridId, liveTr.loadedCapperMove, localToCanon, trCanon, trMove,
                            liveTr.tile, trFwd, trTmpl, seenProfiles, outSources);
                    }
                }
                const std::int32_t freeSlots = std::max<std::int32_t>(0, liveTr.loadingPlace - liveTr.loadedCount);
                if (freeSlots <= 0 || ownAnchors.empty())
                    continue;
                int bestCapTi = -1;
                for (std::size_t ti = 0; ti < inp.templates.size(); ++ti)
                {
                    const auto & ct = inp.templates[ti];
                    if (!ct.canCapture || ct.gridId < 0 || ct.movementPoints <= 0)
                        continue;
                    const bool compat = (!trTmpl.hasExplicitTransportList && trTmpl.transportableTemplateIndices.empty()) ||
                        std::ranges::find(trTmpl.transportableTemplateIndices, static_cast<int>(ti)) !=
                            trTmpl.transportableTemplateIndices.end();
                    if (compat && (bestCapTi < 0 || ct.movementPoints > inp.templates[static_cast<std::size_t>(bestCapTi)].movementPoints))
                        bestCapTi = static_cast<int>(ti);
                }
                if (bestCapTi < 0)
                    continue;
                const auto & capTmpl = inp.templates[static_cast<std::size_t>(bestCapTi)];
                if (static_cast<std::size_t>(capTmpl.gridId) >= localToCanon.size())
                    continue;
                const int capCanon = localToCanon[static_cast<std::size_t>(capTmpl.gridId)];
                if (capCanon < 0)
                    continue;
                const auto & capGrid = *ctx.canonGrids[static_cast<std::size_t>(capCanon)];
                struct EmbarkCand
                {
                    TilePoint tile{INVALID_TILE};
                    std::int32_t sailBase{UNIFIED_PROD_UNREACHABLE_TURNS};
                };
                std::vector<EmbarkCand> embarks;
                for (qint32 y = 0; y < inp.height; ++y)
                {
                    for (qint32 x = 0; x < inp.width; ++x)
                    {
                        const TilePoint e{x, y};
                        if (!gridEnterableTactical(trGrid, e) || !gridEnterableTactical(capGrid, e))
                            continue;
                        const std::size_t eIdx = ctx.maskIdxOf(e);
                        if (!trTmpl.canLoadAtCell.empty() &&
                            (eIdx >= trTmpl.canLoadAtCell.size() || trTmpl.canLoadAtCell[eIdx] == 0))
                        {
                            continue;
                        }
                        const std::int32_t trMoveToE = ctx.liveMoveTurnsBetween(trCanon, liveTr.tile, trMove, e, &trFwd);
                        if (trMoveToE >= UNIFIED_PROD_UNREACHABLE_TURNS)
                            continue;
                        std::int32_t bestCapToE = UNIFIED_PROD_UNREACHABLE_TURNS;
                        for (const auto & a : ownAnchors)
                        {
                            const std::int32_t rawWt = ctx.liveMoveTurnsBetween(
                                capCanon, a.tile, std::max<std::int32_t>(1, a.movePts), e);
                            if (rawWt >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                continue;
                            const std::int32_t wt = std::max<std::int32_t>(1, rawWt);
                            const std::int32_t capT = std::max<std::int32_t>(1, (a.delayTurns > 0 ? a.delayTurns - 1 : 0) + wt);
                            bestCapToE = std::min(bestCapToE, capT);
                        }
                        if (bestCapToE >= UNIFIED_PROD_UNREACHABLE_TURNS)
                            continue;
                        const std::int32_t boardDay = std::max(trMoveToE, bestCapToE);
                        const bool trMovedOnBoard = (trMoveToE > 0 && trMoveToE == boardDay);
                        embarks.push_back({e, boardDay + (trMovedOnBoard ? 1 : 0)});
                    }
                }
                if (embarks.empty())
                    continue;
                std::ranges::sort(embarks, [](const EmbarkCand & a, const EmbarkCand & b) {
                    return std::tuple{a.sailBase, a.tile.x, a.tile.y} < std::tuple{b.sailBase, b.tile.x, b.tile.y};
                });
                LiveFerrySource src;
                src.trCanonGrid = trCanon;
                src.trMove = trMove;
                src.capCanonGrid = capCanon;
                src.capMove = std::max<std::int32_t>(1, capTmpl.movementPoints);
                src.canUnload = trTmpl.canUnloadAtCell.empty() ? nullptr : &trTmpl.canUnloadAtCell;
                std::vector<std::uint8_t> dom(embarks.size(), 0);
                for (std::size_t i = 0; i < embarks.size(); ++i)
                {
                    if (dom[i] != 0)
                        continue;
                    const auto & ef = ctx.getLiveFwd(trCanon, embarks[i].tile);
                    src.departFwds.emplace_back(embarks[i].tile, &ef, embarks[i].sailBase);
                    for (std::size_t j = i + 1; j < embarks.size(); ++j)
                    {
                        if (dom[j] != 0 || embarks[j].sailBase <= embarks[i].sailBase)
                            continue;
                        const std::int32_t sailDelta = ctx.liveMoveTurnsBetween(
                            trCanon, embarks[i].tile, trMove, embarks[j].tile, &ef);
                        if (sailDelta < UNIFIED_PROD_UNREACHABLE_TURNS &&
                            embarks[i].sailBase + sailDelta <= embarks[j].sailBase)
                        {
                            dom[j] = 1;
                        }
                    }
                }
                if (!src.departFwds.empty())
                    outSources.push_back(std::move(src));
            }
            for (auto & src : outSources)
            {
                const auto & capGrid = *ctx.canonGrids[static_cast<std::size_t>(src.capCanonGrid)];
                for (qint32 y = 0; y < inp.height; ++y)
                {
                    for (qint32 x = 0; x < inp.width; ++x)
                    {
                        const TilePoint unloadPt{x, y};
                        const std::size_t dIdx = ctx.maskIdxOf(unloadPt);
                        if (src.canUnload != nullptr && (dIdx >= src.canUnload->size() || (*src.canUnload)[dIdx] == 0))
                            continue;
                        if (!gridEnterableTactical(capGrid, unloadPt))
                            continue;
                        std::int32_t minSailDepart = UNIFIED_PROD_UNREACHABLE_TURNS;
                        for (const auto & [emTile, df, sailBase] : src.departFwds)
                        {
                            const std::int32_t rawSail = ctx.liveMoveTurnsBetween(src.trCanonGrid, emTile, src.trMove, unloadPt, df);
                            if (rawSail < UNIFIED_PROD_UNREACHABLE_TURNS)
                                minSailDepart = std::min(minSailDepart, sailBase + std::max<std::int32_t>(1, rawSail));
                        }
                        if (minSailDepart < inp.horizonTurns)
                            src.unloadStops.emplace_back(unloadPt, minSailDepart);
                    }
                }
            }
        }

        std::int32_t minOwnFerryTurns(
            LiveBoardFactCache & ctx, const ProductionModelInput & inp,
            std::span<const LiveFerrySource> ferrySources, TilePoint target)
        {
            if (ferrySources.empty())
                return UNIFIED_PROD_UNREACHABLE_TURNS;
            std::map<std::pair<int, std::int32_t>, std::vector<std::int32_t>> revTurnsByCapCanonMp;
            std::int32_t best = UNIFIED_PROD_UNREACHABLE_TURNS;
            const std::array<TilePoint, 1> pt{target};
            for (const auto & src : ferrySources)
            {
                if (src.unloadStops.empty())
                    continue;
                const std::pair<int, std::int32_t> rKey{src.capCanonGrid, src.capMove};
                auto revIt = revTurnsByCapCanonMp.find(rKey);
                if (revIt == revTurnsByCapCanonMp.end())
                {
                    revIt = revTurnsByCapCanonMp.emplace(
                        rKey,
                        buildReverseTurnSteppedTurns(*ctx.canonGrids[static_cast<std::size_t>(src.capCanonGrid)], pt, 0, 0, src.capMove)).first;
                }
                const auto & capRev = revIt->second;
                const auto & capGrid = *ctx.canonGrids[static_cast<std::size_t>(src.capCanonGrid)];
                for (const auto & [unloadPt, sailDepart] : src.unloadStops)
                {
                    if (sailDepart >= best)
                        continue;
                    std::int32_t minWalkTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const StepVector sv = entryStep(dir);
                        const TilePoint adj{unloadPt.x + sv.dx, unloadPt.y + sv.dy};
                        if (!capGrid.onGrid(adj.x, adj.y))
                            continue;
                        const std::size_t uIdx = ctx.maskIdxOf(adj);
                        if (uIdx < capRev.size() && capRev[uIdx] < minWalkTurns)
                            minWalkTurns = capRev[uIdx];
                    }
                    if (minWalkTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    // Unloading consumes the transport action; unloaded units act next turn, so add 1 + minWalkTurns when moving.
                    const std::int32_t walkT = std::max<std::int32_t>(0, minWalkTurns);
                    best = std::min(best, sailDepart + walkT);
                }
            }
            return best;
        }

        std::int32_t minAnchorTurns(LiveBoardFactCache & ctx, std::span<const LiveCapperAnchor> anchors,
                                    int fallbackGridId, TilePoint target)
        {
            std::int32_t best = UNIFIED_PROD_UNREACHABLE_TURNS;
            for (const auto & a : anchors)
            {
                const int gridCid = a.canonGridId >= 0 ? a.canonGridId : fallbackGridId;
                const std::int32_t mt = ctx.liveMoveTurnsBetween(
                    gridCid, a.tile, std::max<std::int32_t>(1, a.movePts), target);
                if (mt < UNIFIED_PROD_UNREACHABLE_TURNS)
                    best = std::min(best, a.delayTurns + mt);
            }
            return best;
        }

        std::pair<double, double> computeLiveFirstStrikeHp(
            const ProductionModelInput & inp,
            double atkScaledAtFullHp, double retDmg,
            double attackerHp, double attackerDefBonusPct, bool attackerBypassesTerrain,
            const ProductionEnemyUnit & enemy, double enemyHp)
        {
            if (attackerHp <= 0.0 || enemyHp <= 0.0)
                return {0.0, 0.0};
            const double defFactor = UnifiedProductionModel::defenderTerrainFactor(
                enemy, enemyHp, inp.useAdvanceWars4DamageFormula,
                inp.terrainDefensePerStarPct, inp.hpDefenseReduction);
            const double dealtEnemyHp = std::min(
                enemyHp,
                (atkScaledAtFullHp * (attackerHp / UNIFIED_PROD_FULL_HP) * defFactor) /
                    UNIFIED_PROD_HP_PERCENT_PER_STEP);
            const double afterEnemyHp = std::max(0.0, enemyHp - dealtEnemyHp);
            double retAttackerHp = 0.0;
            if (afterEnemyHp > 0.0 && retDmg > 0.0)
            {
                const double attDefFactor = UnifiedProductionModel::combatDefenseFactor(
                    attackerDefBonusPct, 0, attackerHp, attackerBypassesTerrain,
                    inp.useAdvanceWars4DamageFormula, inp.terrainDefensePerStarPct, inp.hpDefenseReduction);
                retAttackerHp = std::min(
                    attackerHp,
                    (retDmg * (afterEnemyHp / UNIFIED_PROD_FULL_HP) * attDefFactor) /
                        UNIFIED_PROD_HP_PERCENT_PER_STEP);
            }
            return {dealtEnemyHp, retAttackerHp};
        }

        bool isCapperStoppedPastHorizon(
            double remCapHp, double startCapHp, std::int32_t startCapRate,
            std::int32_t capPts, std::int32_t capStartTurn, std::int32_t horizon) noexcept
        {
            if (remCapHp <= 0.0)
                return true;
            const double propRate = (remCapHp * static_cast<double>(startCapRate)) /
                std::max(MIN_THREAT_HP_NORM, startCapHp);
            const std::int32_t newRate = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::ceil(propRate)));
            const std::int32_t newCapT = std::max<std::int32_t>(1, (capPts + newRate - 1) / newRate);
            return capStartTurn + newCapT >= horizon;
        }

        void filterDefendedOwnPropertiesForSide(
            LiveBoardFactCache & ctx, ProductionModelInput & inp,
            std::span<Unit * const> hostileUnits,
            std::span<const int> localToCanon,
            const std::vector<std::tuple<Unit *, KnownUnit, int, const std::vector<std::int32_t> *>> & defenders,
            std::int32_t horizon)
        {
            if (inp.ownProperties.empty())
                return;
            const std::int32_t capPts = inp.capturePointsToCapture;
            std::vector<std::size_t> opOrder(inp.ownProperties.size());
            for (std::size_t oi = 0; oi < opOrder.size(); ++oi)
                opOrder[oi] = oi;
            std::ranges::stable_sort(opOrder, [&](std::size_t a, std::size_t b) {
                return inp.ownProperties[a].captureLoss > inp.ownProperties[b].captureLoss;
            });
            std::vector<std::int32_t> defenderLastActionTurn(defenders.size(), 0);
            std::vector<TilePoint> defenderPos(defenders.size(), INVALID_TILE);
            std::vector<const std::vector<std::int32_t> *> defenderFwd(defenders.size(), nullptr);
            std::vector<double> defenderRemHp(defenders.size(), 0.0);
            for (std::size_t di = 0; di < defenders.size(); ++di)
            {
                const auto & [pDef, dKnown, dCanon, dFwd] = defenders[di];
                (void)dCanon;
                defenderPos[di] = {dKnown.x, dKnown.y};
                defenderFwd[di] = dFwd;
                defenderRemHp[di] = pDef != nullptr ? std::max(0.0, static_cast<double>(pDef->getHp())) : 0.0;
            }
            std::vector<std::uint8_t> keepMask(inp.ownProperties.size(), 0);
            for (const std::size_t oi : opOrder)
            {
                const auto & op = inp.ownProperties[oi];
                struct ThreatCapCand
                {
                    std::size_t ei{0};
                    std::int32_t distT{UNIFIED_PROD_UNREACHABLE_TURNS};
                    std::int32_t capT{1};
                    std::int32_t lastInt{0};
                };
                std::vector<ThreatCapCand> cands;
                for (std::size_t ei = 0; ei < inp.enemies.size(); ++ei)
                {
                    const auto & eu = inp.enemies[ei];
                    if (!eu.canCapture || eu.captureRate <= 0 || eu.hp <= 0.0 ||
                        eu.tile == INVALID_TILE || eu.initialFriendlyCoverage >= 1.0)
                    {
                        continue;
                    }
                    Unit * pCap = ei < hostileUnits.size() ? hostileUnits[ei] : nullptr;
                    std::int32_t distT = UNIFIED_PROD_UNREACHABLE_TURNS;
                    if (eu.tile == op.tile)
                    {
                        distT = 0;
                    }
                    else if (eu.movementPoints > 0)
                    {
                        int cid = -1;
                        if (eu.gridId >= 0 && static_cast<std::size_t>(eu.gridId) < localToCanon.size())
                            cid = localToCanon[static_cast<std::size_t>(eu.gridId)];
                        else if (pCap != nullptr && pCap->getOwner() != nullptr)
                            cid = ctx.ensurePlayerUnitCanonGrid(*pCap->getOwner(), pCap->getUnitID());
                        if (cid >= 0)
                            distT = ctx.liveMoveTurnsBetween(cid, eu.tile, eu.movementPoints, op.tile);
                    }
                    if (distT >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    const std::int32_t capT = std::max<std::int32_t>(
                        1, (capPts + eu.captureRate - 1) / eu.captureRate);
                    const std::int32_t lastInt =
                        eu.spawnDelayTurns + std::max<std::int32_t>(1, distT) + capT - 2;
                    if (lastInt < 1 || lastInt >= horizon)
                        continue;
                    cands.push_back({ei, distT, capT, lastInt});
                }
                if (cands.empty())
                    continue;
                std::ranges::stable_sort(cands, [](const ThreatCapCand & a, const ThreatCapCand & b) {
                    return std::tie(a.lastInt, a.distT, a.ei) < std::tie(b.lastInt, b.distT, b.ei);
                });
                std::int32_t nextTileFreeTurn = 0;
                bool anyUndefended = false;
                for (const auto & cand : cands)
                {
                    const auto & eu = inp.enemies[cand.ei];
                    Unit * pCap = cand.ei < hostileUnits.size() ? hostileUnits[cand.ei] : nullptr;
                    const std::int32_t rawCapStart = eu.spawnDelayTurns + std::max<std::int32_t>(1, cand.distT) - 1;
                    // Only one capper can occupy op.tile at a time, so subsequent unstarted cappers serialize behind it.
                    const std::int32_t effCapStart = cand.distT > 0
                        ? std::max(rawCapStart, nextTileFreeTurn)
                        : rawCapStart;
                    const std::int32_t effLastInt = std::max(cand.lastInt, effCapStart + cand.capT - 1);
                    if (effLastInt >= horizon)
                        continue;
                    double remCapHp = eu.hp;
                    struct AssignedDefenderStep
                    {
                        std::size_t di{0};
                        std::int32_t hitTurn{0};
                        double afterHp{0.0};
                        TilePoint nextPos{INVALID_TILE};
                    };
                    std::vector<AssignedDefenderStep> assignedDefs;
                    for (std::size_t di = 0; di < defenders.size(); ++di)
                    {
                        if (defenderRemHp[di] <= 0.0)
                            continue;
                        const auto & [pDef, dKnown, dCanon, dInitFwd] = defenders[di];
                        (void)dInitFwd;
                        if (pDef == nullptr || pDef->getOwner() == nullptr)
                            continue;
                        const std::int32_t fMinR = std::max<std::int32_t>(1, dKnown.minRange);
                        const std::int32_t fMaxR = std::max(fMinR, dKnown.maxRange);
                        const std::int32_t movedDelay = dKnown.hasMoved ? 1 : 0;
                        const std::int32_t earliestReady = defenderLastActionTurn[di] > 0
                            ? (defenderLastActionTurn[di] + 1)
                            : (1 + movedDelay);
                        if (earliestReady > effLastInt)
                            continue;
                        double rawDmg = 0.0;
                        if (pCap != nullptr)
                        {
                            rawDmg = ctx.oracle.baseDamageWithAmmo(*pDef, *pCap, fMinR, fMinR, fMaxR);
                        }
                        else if (eu.templateIndex >= 0 && static_cast<std::size_t>(eu.templateIndex) < inp.templates.size())
                        {
                            const QString & capId = inp.templates[static_cast<std::size_t>(eu.templateIndex)].unitId;
                            Unit & probeCap = ctx.getDetachedProbe(*pDef->getOwner(), capId);
                            rawDmg = ctx.oracle.baseDamageWithAmmo(*pDef, probeCap, fMinR, fMinR, fMaxR);
                        }
                        if (rawDmg <= 0.0)
                            continue;
                        const TilePoint curDefPos = defenderPos[di];
                        const std::vector<std::int32_t> * curFwd = defenderFwd[di];
                        if (curFwd == nullptr && dCanon >= 0 && dKnown.movementPoints > 0)
                            curFwd = &ctx.getLiveFwd(dCanon, curDefPos);
                        const std::int32_t strikeOp = (curDefPos == op.tile && dKnown.canMoveAndFire && fMinR == 1)
                            ? 1
                            : ctx.minTurnsToStrikeTile(
                                  curFwd, curDefPos, dKnown.movementPoints, dKnown.canMoveAndFire, fMinR, fMaxR, op.tile);
                        const std::int32_t strikeCap = (curDefPos == eu.tile && dKnown.canMoveAndFire && fMinR == 1)
                            ? 1
                            : ctx.minTurnsToStrikeTile(
                                  curFwd, curDefPos, dKnown.movementPoints, dKnown.canMoveAndFire, fMinR, fMaxR, eu.tile);
                        // Striking on op.tile cannot happen before F(effCapStart + 1), when the capper occupies op.tile.
                        std::int32_t hitTurnOp = UNIFIED_PROD_UNREACHABLE_TURNS;
                        if (strikeOp < UNIFIED_PROD_UNREACHABLE_TURNS)
                        {
                            const std::int32_t rawOp = defenderLastActionTurn[di] > 0
                                ? (defenderLastActionTurn[di] + strikeOp)
                                : (strikeOp + movedDelay);
                            hitTurnOp = std::max(rawOp, effCapStart + 1);
                        }
                        std::int32_t hitTurnCap = UNIFIED_PROD_UNREACHABLE_TURNS;
                        if (strikeCap < UNIFIED_PROD_UNREACHABLE_TURNS)
                        {
                            hitTurnCap = defenderLastActionTurn[di] > 0
                                ? (defenderLastActionTurn[di] + strikeCap)
                                : (strikeCap + movedDelay);
                        }
                        const bool useOpTile = hitTurnOp <= hitTurnCap;
                        const std::int32_t hitTurn = useOpTile ? hitTurnOp : hitTurnCap;
                        if (hitTurn >= UNIFIED_PROD_UNREACHABLE_TURNS || hitTurn > effLastInt)
                            continue;
                        const double defHp = defenderRemHp[di];
                        const TilePoint hitTile = useOpTile ? op.tile : eu.tile;
                        const QPoint defPt(curDefPos.x, curDefPos.y);
                        const QPoint hitPt(hitTile.x, hitTile.y);
                        Player * pCapOwner = pCap != nullptr ? pCap->getOwner() : nullptr;
                        const double offScale = ctx.queryAttackOffenseScale(
                            *pDef->getOwner(), *pDef, defPt, pCapOwner, pCap, hitPt, false, false, false);
                        std::int32_t hitDefStars = eu.defenseStars;
                        if (!eu.bypassesGroundScreen && ctx.map.onMap(hitTile.x, hitTile.y))
                        {
                            if (Terrain * pT = ctx.map.getTerrain(hitTile.x, hitTile.y))
                            {
                                Unit * pDefProbe = pCap;
                                if (pDefProbe == nullptr && eu.templateIndex >= 0 &&
                                    static_cast<std::size_t>(eu.templateIndex) < inp.templates.size())
                                {
                                    pDefProbe = &ctx.getDetachedProbe(
                                        *pDef->getOwner(), inp.templates[static_cast<std::size_t>(eu.templateIndex)].unitId);
                                }
                                hitDefStars = std::max<std::int32_t>(0, pT->getDefense(pDefProbe));
                            }
                        }
                        const double capDefFactor = UnifiedProductionModel::combatDefenseFactor(
                            eu.defenseBonusPct, hitDefStars, remCapHp, eu.bypassesGroundScreen,
                            inp.useAdvanceWars4DamageFormula, inp.terrainDefensePerStarPct, inp.hpDefenseReduction);
                        const double hitHp = std::min(
                            remCapHp,
                            (rawDmg * offScale * (defHp / UNIFIED_PROD_FULL_HP) * capDefFactor) /
                                UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        if (hitHp <= 0.0)
                            continue;
                        const double afterCapHp = std::max(0.0, remCapHp - hitHp);
                        double retDefHp = 0.0;
                        if (afterCapHp > 0.0 && pCap != nullptr && pCap->hasWeapons() && pCapOwner != nullptr &&
                            canCounterAtDist(fMinR, eu.minRange, eu.maxRange, eu.canCounterOnRangeAttacks))
                        {
                            const double rawRet = std::max(
                                0.0, ctx.oracle.baseDamageWithAmmo(*pCap, *pDef, fMinR, eu.minRange, eu.maxRange));
                            if (rawRet > 0.0)
                            {
                                const double retScale = ctx.queryAttackOffenseScale(
                                    *pCapOwner, *pCap, hitPt, pDef->getOwner(), pDef, defPt, true, false, false);
                                const double defBonusPct = ctx.effectiveUnitDefenseBonusNoTerrain(
                                    *pDef, defPt, inp.terrainDefensePerStarPct, inp.hpDefenseReduction);
                                const double attDefFactor = UnifiedProductionModel::combatDefenseFactor(
                                    defBonusPct, 0, defHp, !pDef->useTerrainDefense(),
                                    inp.useAdvanceWars4DamageFormula, inp.terrainDefensePerStarPct, inp.hpDefenseReduction);
                                retDefHp = std::min(
                                    defHp,
                                    (rawRet * retScale * (afterCapHp / UNIFIED_PROD_FULL_HP) * attDefFactor) /
                                        UNIFIED_PROD_HP_PERCENT_PER_STEP);
                            }
                        }
                        const int curMd = manhattanDistance(curDefPos, hitTile);
                        const bool movesToEngage = dKnown.canMoveAndFire && fMinR == 1 && curMd > fMaxR;
                        const TilePoint nextDefPos = movesToEngage ? hitTile : curDefPos;
                        remCapHp = afterCapHp;
                        assignedDefs.push_back({di, hitTurn, std::max(0.0, defHp - retDefHp), nextDefPos});
                        if (isCapperStoppedPastHorizon(remCapHp, eu.hp, eu.captureRate, capPts, effCapStart, horizon))
                            break;
                    }
                    const bool stopped = isCapperStoppedPastHorizon(
                        remCapHp, eu.hp, eu.captureRate, capPts, effCapStart, horizon);
                    if (stopped)
                    {
                        std::int32_t stopTurn = 0;
                        for (const auto & step : assignedDefs)
                            stopTurn = std::max(stopTurn, step.hitTurn);
                        for (const auto & step : assignedDefs)
                        {
                            defenderLastActionTurn[step.di] = std::max(defenderLastActionTurn[step.di], step.hitTurn);
                            defenderRemHp[step.di] = step.afterHp;
                            if (defenderPos[step.di] != step.nextPos)
                            {
                                defenderPos[step.di] = step.nextPos;
                                defenderFwd[step.di] = nullptr;
                            }
                        }
                        if (stopTurn > effCapStart)
                            nextTileFreeTurn = std::max(nextTileFreeTurn, stopTurn);
                    }
                    else
                    {
                        anyUndefended = true;
                        break;
                    }
                }
                if (anyUndefended)
                    keepMask[oi] = 1;
            }
            std::vector<ProductionOwnProperty> keptOwn;
            keptOwn.reserve(inp.ownProperties.size());
            for (std::size_t oi = 0; oi < inp.ownProperties.size(); ++oi)
            {
                if (keepMask[oi] != 0)
                    keptOwn.push_back(inp.ownProperties[oi]);
            }
            inp.ownProperties = std::move(keptOwn);
        }
    } // namespace

    void applyLiveSideCoverage(
        LiveBoardFactCache & ctx, SideUnitRoster & roster,
        std::vector<LiveFriendlyPlan> & outOrder,
        std::vector<std::vector<PositiveEnemyTrade>> & outTrades,
        std::vector<std::size_t> & outDeferredCapperPlans)
    {
        outOrder.clear();
        outOrder.reserve(roster.ownLiveUnits.size());
        outTrades.assign(roster.ownLiveUnits.size(), {});
        outDeferredCapperPlans.clear();

        for (std::size_t fi = 0; fi < roster.ownLiveUnits.size(); ++fi)
        {
            Unit * pFriendly = roster.ownLiveUnits[fi];
            const int ki = roster.ownLiveUnitKis[fi];
            if (pFriendly == nullptr || ki < 0 || static_cast<std::size_t>(ki) >= ctx.knowledge.units().size())
                continue;
            const auto & known = ctx.knowledge.units()[static_cast<std::size_t>(ki)];
            const double fHp = std::max(0.0, static_cast<double>(pFriendly->getHp()));
            if (known.hasWeapons && fHp > 0.0 && pFriendly->getOwner() != nullptr)
            {
                Player & fOwner = *pFriendly->getOwner();
                const QPoint fPt(known.x, known.y);
                const qint32 minR = std::max<qint32>(1, known.minRange);
                const qint32 maxR = std::max<qint32>(1, known.maxRange);
                const MilliFunds fCost = (static_cast<std::size_t>(ki) < ctx.liveUnitCostByKi.size() &&
                                          ctx.liveUnitCostByKi[static_cast<std::size_t>(ki)] >= 0)
                    ? ctx.liveUnitCostByKi[static_cast<std::size_t>(ki)]
                    : ctx.queryPlayerUnitCost(fOwner, known.unitId, fPt, *pFriendly);
                ProductionUnitTemplate fTmpl;
                fTmpl.cost = fCost;
                fTmpl.canMoveAndFire = known.canMoveAndFire;
                fTmpl.canCounterOnRangeAttacks = ctx.queryCanCounterOnRangeAttacks(fOwner, *pFriendly);
                fTmpl.minRange = minR;
                fTmpl.maxRange = maxR;
                fTmpl.defenseBonusPct = (static_cast<std::size_t>(ki) < ctx.liveUnitDefNoTerrainByKi.size() &&
                                         !std::isnan(ctx.liveUnitDefNoTerrainByKi[static_cast<std::size_t>(ki)]))
                    ? ctx.liveUnitDefNoTerrainByKi[static_cast<std::size_t>(ki)] : 0.0;
                auto & trades = outTrades[fi];
                for (std::size_t ei = 0; ei < roster.input.enemies.size() && ei < roster.hostileLiveUnits.size(); ++ei)
                {
                    Unit * pEnemy = roster.hostileLiveUnits[ei];
                    const auto & enemy = roster.input.enemies[ei];
                    if (pEnemy == nullptr || enemy.hp <= 0.0 || enemy.replacementCost <= 0 ||
                        pEnemy->getOwner() == nullptr)
                    {
                        continue;
                    }
                    Player & eOwner = *pEnemy->getOwner();
                    const bool enemyReqAntiStealth =
                        enemy.isStealthCapable && (pEnemy->getHidden() || enemy.knowledgeUnitIndex == NO_UNIT);
                    if (enemyReqAntiStealth && !ctx.queryStealthCanHit(fOwner, known.unitId, eOwner, pEnemy->getUnitID()))
                        continue;
                    const double rawDmg = ctx.oracle.baseDamageWithAmmo(
                        *pFriendly, *pEnemy, fTmpl.minRange, fTmpl.minRange, fTmpl.maxRange);
                    if (rawDmg <= 0.0)
                        continue;
                    const QPoint ePt(enemy.tile.x, enemy.tile.y);
                    const double atkScaled = rawDmg * ctx.queryAttackOffenseScale(
                        fOwner, *pFriendly, fPt, &eOwner, pEnemy, ePt, false, false, false);
                    const bool eCanCounterUs =
                        (!pFriendly->isStatusStealthed() || ctx.queryStealthCanHit(eOwner, pEnemy->getUnitID(), fOwner, known.unitId)) &&
                        canCounterAtDist(fTmpl.minRange, enemy.minRange, enemy.maxRange, enemy.canCounterOnRangeAttacks);
                    double retDmg = 0.0;
                    if (eCanCounterUs)
                    {
                        const double rawRet = ctx.oracle.baseDamageWithAmmo(
                            *pEnemy, *pFriendly, fTmpl.minRange, enemy.minRange, enemy.maxRange);
                        if (rawRet > 0.0)
                        {
                            retDmg = rawRet * ctx.queryAttackOffenseScale(
                                eOwner, *pEnemy, ePt, &fOwner, pFriendly, fPt, true, false, false);
                        }
                    }
                    const double effAtk = atkScaled * (fHp / UNIFIED_PROD_FULL_HP);
                    const double trade = UnifiedProductionModel::firstStrikeNetTrade(
                        fTmpl, enemy, effAtk, retDmg, fTmpl.minRange,
                        roster.input.useAdvanceWars4DamageFormula, roster.input.terrainDefensePerStarPct,
                        roster.input.hpDefenseReduction);
                    if (trade > 0.0)
                    {
                        const double liveCap = (static_cast<double>(enemy.replacementCost) * enemy.hp) / UNIFIED_PROD_FULL_HP;
                        trades.push_back({ei, trade, liveCap, atkScaled, retDmg});
                    }
                }
            }
            outOrder.push_back({fi, outTrades[fi].size()});
        }

        std::stable_sort(outOrder.begin(), outOrder.end(), [](const LiveFriendlyPlan & a, const LiveFriendlyPlan & b) {
            return std::tuple{a.targetCount, a.orderIdx} < std::tuple{b.targetCount, b.orderIdx};
        });
        for (std::size_t ordIdx = 0; ordIdx < outOrder.size(); ++ordIdx)
        {
            const auto & fpPlan = outOrder[ordIdx];
            const int ki = roster.ownLiveUnitKis[fpPlan.orderIdx];
            if (ki >= 0 && static_cast<std::size_t>(ki) < ctx.knowledge.units().size() &&
                ctx.knowledge.units()[static_cast<std::size_t>(ki)].canCapture &&
                ctx.knowledge.units()[static_cast<std::size_t>(ki)].captureRate > 0)
            {
                outDeferredCapperPlans.push_back(ordIdx);
                continue;
            }
            applyLiveSideCoveragePlan(
                ctx, roster.input, roster.viewer, roster.ownLiveUnits, roster.ownLiveUnitKis, fpPlan,
                outTrades[fpPlan.orderIdx]);
        }
    }

    void applyLiveSideCoveragePlan(
        LiveBoardFactCache & ctx, ProductionModelInput & dstInput,
        Player & mainViewer, std::span<Unit * const> liveUnits,
        std::span<const int> liveKis, const LiveFriendlyPlan & fpPlan,
        const std::vector<PositiveEnemyTrade> & trades)
    {
        if (trades.empty() || fpPlan.orderIdx >= liveUnits.size() || fpPlan.orderIdx >= liveKis.size())
            return;
        Unit * pFriendly = liveUnits[fpPlan.orderIdx];
        const int ki = liveKis[fpPlan.orderIdx];
        if (pFriendly == nullptr || ki < 0 || static_cast<std::size_t>(ki) >= ctx.knowledge.units().size())
            return;
        const auto & fKnown = ctx.knowledge.units()[static_cast<std::size_t>(ki)];
        Player & fOwner = pFriendly->getOwner() != nullptr ? *pFriendly->getOwner() : mainViewer;
        const QPoint fPt(fKnown.x, fKnown.y);
        const MilliFunds fCost = (static_cast<std::size_t>(ki) < ctx.liveUnitCostByKi.size() &&
                                  ctx.liveUnitCostByKi[static_cast<std::size_t>(ki)] >= 0)
            ? ctx.liveUnitCostByKi[static_cast<std::size_t>(ki)]
            : ctx.queryPlayerUnitCost(fOwner, fKnown.unitId, fPt, *pFriendly);
        const double fHp = std::max(0.0, static_cast<double>(pFriendly->getHp()));
        const MilliFunds fLiveCap = static_cast<MilliFunds>(std::llround(
            static_cast<double>(fCost) * (fHp / UNIFIED_PROD_FULL_HP)));
        if (fLiveCap <= 0)
            return;
        const int fMinR = std::max<int>(1, fKnown.minRange);
        const int fMaxR = std::max<int>(fMinR, fKnown.maxRange);
        const std::vector<std::int32_t> * fFwd = nullptr;
        if (fKnown.movementPoints > 0)
        {
            const int fCanon = ctx.ensurePlayerUnitCanonGrid(fOwner, fKnown.unitId);
            fFwd = &ctx.getLiveFwd(fCanon, {fKnown.x, fKnown.y});
        }
        struct ReachableTrade
        {
            std::size_t ei{0};
            std::int32_t arriveTurn{1};
            double share{0.0};
            double liveCap{0.0};
            double atkScaled{0.0};
            double retDmg{0.0};
        };
        std::vector<ReachableTrade> sortedTrades;
        sortedTrades.reserve(trades.size());
        for (const auto & tr : trades)
        {
            const auto & enemy = dstInput.enemies[tr.ei];
            const double remUncov = std::max(0.0, 1.0 - std::max(0.0, enemy.initialFriendlyCoverage));
            if (remUncov <= 0.0 || tr.liveCap <= 0.0)
                continue;
            const std::int32_t mt = ctx.minTurnsToStrikeTile(
                fFwd, {fKnown.x, fKnown.y}, fKnown.movementPoints, fKnown.canMoveAndFire, fMinR, fMaxR, enemy.tile);
            const std::int32_t arriveTurn = mt + (fKnown.hasMoved ? 1 : 0);
            if (arriveTurn < dstInput.horizonTurns)
            {
                sortedTrades.push_back({tr.ei, arriveTurn, std::min(remUncov, tr.trade / tr.liveCap),
                                        tr.liveCap, tr.atkScaled, tr.retDmg});
            }
        }
        std::stable_sort(sortedTrades.begin(), sortedTrades.end(), [](const ReachableTrade & a, const ReachableTrade & b) {
            if (a.arriveTurn != b.arriveTurn)
                return a.arriveTurn < b.arriveTurn;
            if (a.share != b.share)
                return a.share > b.share;
            return a.ei < b.ei;
        });
        // Conserve live coverage via exact terrain/CO defense counter-HP attrition and turn-timeline budget.
        double fDefBonusPct = 0.0;
        if (static_cast<std::size_t>(ki) < ctx.liveUnitDefNoTerrainByKi.size() &&
            !std::isnan(ctx.liveUnitDefNoTerrainByKi[static_cast<std::size_t>(ki)]))
        {
            fDefBonusPct = ctx.liveUnitDefNoTerrainByKi[static_cast<std::size_t>(ki)];
        }
        const bool fBypassesTerrain = !pFriendly->useTerrainDefense();
        double remHp = fHp;
        const std::int32_t startTurn = fKnown.hasMoved ? 1 : 0;
        std::int32_t curTurn = startTurn;
        const TilePoint startTile{fKnown.x, fKnown.y};
        TilePoint curTile = startTile;
        const int fCanon = fKnown.movementPoints > 0 ? ctx.ensurePlayerUnitCanonGrid(fOwner, fKnown.unitId) : -1;
        const std::vector<std::int32_t> * curFwd = fFwd;
        for (const auto & rt : sortedTrades)
        {
            if (remHp <= 0.0 || curTurn >= dstInput.horizonTurns)
                break;
            auto & enemy = dstInput.enemies[rt.ei];
            const double remUncov = std::max(0.0, 1.0 - std::max(0.0, enemy.initialFriendlyCoverage));
            if (remUncov <= 0.0)
                continue;
            std::int32_t moveT = rt.arriveTurn;
            if (curTurn != startTurn || curTile != startTile)
            {
                const std::int32_t stepMt = ctx.minTurnsToStrikeTile(
                    curFwd, curTile, fKnown.movementPoints, fKnown.canMoveAndFire, fMinR, fMaxR, enemy.tile);
                if (stepMt >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    continue;
                moveT = curTurn + stepMt;
            }
            if (moveT >= dstInput.horizonTurns)
                continue;
            const double hpScale = remHp / std::max(MIN_THREAT_HP_NORM, fHp);
            const double effShare = std::min(remUncov, rt.share * hpScale);
            if (effShare <= 0.0)
                continue;
            const auto [dealtE, retOur] = computeLiveFirstStrikeHp(
                dstInput, rt.atkScaled, rt.retDmg, remHp, fDefBonusPct, fBypassesTerrain,
                enemy, enemy.hp * remUncov);
            (void)dealtE;
            enemy.initialFriendlyCoverage = std::min(1.0, enemy.initialFriendlyCoverage + effShare);
            enemy.initialThreatStopTurn = std::min(enemy.initialThreatStopTurn, moveT);
            remHp = std::max(0.0, remHp - retOur);
            curTurn = moveT + 1;
            if (fKnown.canMoveAndFire && enemy.tile != INVALID_TILE && fCanon >= 0)
            {
                curTile = enemy.tile;
                curFwd = &ctx.getLiveFwd(fCanon, curTile);
            }
        }
    }

    void applyFfaRivalCoverage(
        LiveBoardFactCache & ctx, ProductionModelInput & dstInput,
        std::span<Unit * const> enemyUnits, std::size_t liveEnemyCount,
        std::span<const TilePoint> ownSiteTiles)
    {
        if (liveEnemyCount < 2)
            return;
        bool multipleHostileFactions = false;
        Player * firstHostileOwner = nullptr;
        for (std::size_t ei = 0; ei < liveEnemyCount && ei < enemyUnits.size(); ++ei)
        {
            Unit * pE = enemyUnits[ei];
            if (pE == nullptr || pE->getOwner() == nullptr)
                continue;
            if (firstHostileOwner == nullptr)
                firstHostileOwner = pE->getOwner();
            else if (firstHostileOwner != pE->getOwner() && firstHostileOwner->isEnemy(pE->getOwner()))
            {
                multipleHostileFactions = true;
                break;
            }
        }
        if (!multipleHostileFactions)
            return;
        std::vector<int> liveEnemyCanon(liveEnemyCount, -1);
        std::vector<std::int32_t> minTurnsToOurs(liveEnemyCount, UNIFIED_PROD_UNREACHABLE_TURNS);
        for (std::size_t ei = 0; ei < liveEnemyCount && ei < dstInput.enemies.size(); ++ei)
        {
            Unit * pE = enemyUnits[ei];
            const auto & euE = dstInput.enemies[ei];
            if (pE == nullptr || pE->getOwner() == nullptr || euE.hp <= 0.0 || euE.tile == INVALID_TILE)
                continue;
            const int eCanon = ctx.ensurePlayerUnitCanonGrid(*pE->getOwner(), pE->getUnitID());
            liveEnemyCanon[ei] = eCanon;
            const auto & eFwd = ctx.getLiveFwd(eCanon, euE.tile);
            std::int32_t bestT = UNIFIED_PROD_UNREACHABLE_TURNS;
            for (const TilePoint os : ownSiteTiles)
            {
                const std::int32_t t = pE->hasWeapons()
                    ? ctx.minTurnsToStrikeTile(&eFwd, euE.tile, euE.movementPoints, euE.canMoveAndFire,
                                               euE.minRange, euE.maxRange, os)
                    : ctx.liveMoveTurnsBetween(eCanon, euE.tile, std::max<std::int32_t>(1, euE.movementPoints), os, &eFwd);
                bestT = std::min(bestT, t);
            }
            minTurnsToOurs[ei] = bestT;
        }
        struct RivalCovCand
        {
            std::size_t eb{0};
            double share{0.0};
            std::int32_t dist{0};
            MilliFunds cost{0};
            double liveCap{0.0};
            double atkAtFullHp{0.0};
            double retDmg{0.0};
        };
        std::vector<RivalCovCand> rivalCands;
        for (std::size_t ea = 0; ea < liveEnemyCount && ea < dstInput.enemies.size(); ++ea)
        {
            Unit * pA = enemyUnits[ea];
            const auto & euA = dstInput.enemies[ea];
            if (pA == nullptr || pA->getOwner() == nullptr || !pA->hasWeapons() ||
                euA.hp <= 0.0 || liveEnemyCanon[ea] < 0)
            {
                continue;
            }
            Player & aOwner = *pA->getOwner();
            const QPoint aPt(euA.tile.x, euA.tile.y);
            const auto & aFwd = ctx.getLiveFwd(liveEnemyCanon[ea], euA.tile);
            ProductionUnitTemplate aTmpl;
            aTmpl.cost = euA.replacementCost;
            aTmpl.canMoveAndFire = euA.canMoveAndFire;
            aTmpl.canCounterOnRangeAttacks = euA.canCounterOnRangeAttacks;
            aTmpl.minRange = euA.minRange;
            aTmpl.maxRange = euA.maxRange;
            aTmpl.defenseBonusPct = euA.defenseBonusPct;
            rivalCands.clear();
            for (std::size_t eb = 0; eb < liveEnemyCount && eb < dstInput.enemies.size(); ++eb)
            {
                if (eb == ea)
                    continue;
                Unit * pB = enemyUnits[eb];
                const auto & euB = dstInput.enemies[eb];
                if (pB == nullptr || pB->getOwner() == nullptr || !aOwner.isEnemy(pB->getOwner()))
                    continue;
                const double rem = std::max(0.0, 1.0 - std::max(0.0, euB.initialFriendlyCoverage));
                if (rem <= 0.0 || euB.hp <= 0.0 || euB.replacementCost <= 0 || euB.tile == INVALID_TILE)
                    continue;
                const std::int32_t abTurns = ctx.minTurnsToStrikeTile(
                    &aFwd, euA.tile, euA.movementPoints, euA.canMoveAndFire, euA.minRange, euA.maxRange, euB.tile);
                if (abTurns >= UNIFIED_PROD_UNREACHABLE_TURNS || abTurns >= minTurnsToOurs[eb])
                    continue;
                const double rawDmg = ctx.oracle.baseDamageWithAmmo(*pA, *pB, aTmpl.minRange, aTmpl.minRange, aTmpl.maxRange);
                if (rawDmg <= 0.0)
                    continue;
                const QPoint bPt(euB.tile.x, euB.tile.y);
                const double atkAtFullHp = rawDmg *
                    ctx.queryAttackOffenseScale(aOwner, *pA, aPt, pB->getOwner(), pB, bPt, false, false, false);
                const double scaledDmg = atkAtFullHp * (euA.hp / UNIFIED_PROD_FULL_HP);
                const double rawRet = canCounterAtDist(aTmpl.minRange, euB.minRange, euB.maxRange, euB.canCounterOnRangeAttacks)
                    ? std::max(0.0, ctx.oracle.baseDamageWithAmmo(*pB, *pA, aTmpl.minRange, euB.minRange, euB.maxRange))
                    : 0.0;
                const double retDmg = rawRet > 0.0
                    ? rawRet * ctx.queryAttackOffenseScale(*pB->getOwner(), *pB, bPt, &aOwner, pA, aPt, true, false, false)
                    : 0.0;
                const double trade = UnifiedProductionModel::firstStrikeNetTrade(
                    aTmpl, euB, scaledDmg, retDmg, aTmpl.minRange,
                    dstInput.useAdvanceWars4DamageFormula, dstInput.terrainDefensePerStarPct, dstInput.hpDefenseReduction);
                const double liveCap = (static_cast<double>(euB.replacementCost) * euB.hp) / UNIFIED_PROD_FULL_HP;
                if (trade > 0.0 && liveCap > 0.0)
                {
                    const double share = std::min(rem, trade / liveCap);
                    if (share > 0.0)
                        rivalCands.push_back({eb, share, abTurns, euB.replacementCost, liveCap, atkAtFullHp, retDmg});
                }
            }
            if (!rivalCands.empty())
            {
                std::stable_sort(rivalCands.begin(), rivalCands.end(), [](const RivalCovCand & x, const RivalCovCand & y) {
                    if (x.dist != y.dist)
                        return x.dist < y.dist;
                    return std::tuple{x.cost, x.share} > std::tuple{y.cost, y.share};
                });
                double remRivalHp = euA.hp;
                std::int32_t curRivalTurn = 0;
                TilePoint curRivalTile = euA.tile;
                const std::vector<std::int32_t> * curRivalFwd = &aFwd;
                for (const auto & c : rivalCands)
                {
                    if (remRivalHp <= 0.0 || curRivalTurn >= dstInput.horizonTurns)
                        break;
                    auto & targetEu = dstInput.enemies[c.eb];
                    const double rem = std::max(0.0, 1.0 - std::max(0.0, targetEu.initialFriendlyCoverage));
                    if (rem <= 0.0)
                        continue;
                    std::int32_t stepT = c.dist;
                    if (curRivalTurn != 0)
                    {
                        const std::int32_t stepMt = ctx.minTurnsToStrikeTile(
                            curRivalFwd, curRivalTile, euA.movementPoints, euA.canMoveAndFire,
                            euA.minRange, euA.maxRange, targetEu.tile);
                        if (stepMt >= UNIFIED_PROD_UNREACHABLE_TURNS)
                            continue;
                        stepT = curRivalTurn + stepMt;
                    }
                    if (stepT >= dstInput.horizonTurns)
                        continue;
                    const double hpScale = remRivalHp / std::max(MIN_THREAT_HP_NORM, euA.hp);
                    const double alloc = std::min(rem, c.share * hpScale);
                    if (alloc > 0.0)
                    {
                        const auto [dealtB, retA] = computeLiveFirstStrikeHp(
                            dstInput, c.atkAtFullHp, c.retDmg, remRivalHp,
                            euA.defenseBonusPct, euA.bypassesGroundScreen, targetEu, targetEu.hp * rem);
                        (void)dealtB;
                        targetEu.initialFriendlyCoverage = std::min(1.0, targetEu.initialFriendlyCoverage + alloc);
                        targetEu.initialThreatStopTurn = std::min(targetEu.initialThreatStopTurn, stepT);
                        remRivalHp = std::max(0.0, remRivalHp - retA);
                        curRivalTurn = stepT + 1;
                        if (euA.canMoveAndFire && targetEu.tile != INVALID_TILE)
                        {
                            curRivalTile = targetEu.tile;
                            curRivalFwd = &ctx.getLiveFwd(liveEnemyCanon[ea], curRivalTile);
                        }
                    }
                }
            }
        }
    }

    void fillTemplateDamageMatrix(
        LiveBoardFactCache & ctx, ProductionModelInput & dstInput,
        Player & ownerPlayer, std::span<Unit * const> templateProbes,
        std::span<Unit * const> enemyUnits, QPoint samplePos)
    {
        const std::size_t tCount = dstInput.templates.size();
        const std::size_t eCount = dstInput.enemies.size();
        const bool anyStealthTmpl = std::ranges::any_of(dstInput.templates, [](const ProductionUnitTemplate & t) {
            return t.isStealthCapable;
        });
        const bool anyStealthEnemy = std::ranges::any_of(dstInput.enemies, [](const ProductionEnemyUnit & e) {
            return e.isStealthCapable;
        });
        for (std::size_t ti = 0; ti < tCount && ti < templateProbes.size(); ++ti)
        {
            pumpUiEventsIfDue();
            auto & tmpl = dstInput.templates[ti];
            tmpl.baseDamageVsEnemy.assign(eCount, UNIFIED_PROD_UNCOMPUTED_DAMAGE);
            tmpl.returnDamageFromEnemy.assign(eCount, 0.0);
            tmpl.enemyFirstStrikeVsMe.assign(eCount, 0.0);
            tmpl.counterDamageWhenStruck.assign(eCount, 0.0);
            tmpl.weaponSlotVsEnemy.assign(eCount, 0);
            tmpl.baseDamageVsTemplate.assign(tCount, UNIFIED_PROD_UNCOMPUTED_DAMAGE);
            if (anyStealthTmpl)
                tmpl.canAttackStealthedTemplate.assign(tCount, 0);
            if (anyStealthEnemy)
                tmpl.canAttackStealthedEnemy.assign(eCount, 0);
            if (tmpl.isStealthCapable)
                tmpl.enemyCanAttackStealthedMe.assign(eCount, 0);
            Unit * pProbe = templateProbes[ti];
            if (pProbe == nullptr)
                continue;
            if (tmpl.hasWeapons)
            {
                for (std::size_t tj = 0; tj < tCount && tj < templateProbes.size(); ++tj)
                {
                    Unit * pDef = templateProbes[tj];
                    if (pDef == nullptr)
                        continue;
                    const double rawTt = ctx.oracle.baseDamageWithAmmo(*pProbe, *pDef, tmpl.minRange, tmpl.minRange, tmpl.maxRange);
                    tmpl.baseDamageVsTemplate[tj] = rawTt > 0.0
                        ? rawTt * ctx.queryAttackOffenseScale(ownerPlayer, *pProbe, samplePos, &ownerPlayer, pDef, samplePos, false, true, true)
                        : rawTt;
                    if (anyStealthTmpl && dstInput.templates[tj].isStealthCapable &&
                        ctx.queryStealthCanHit(ownerPlayer, tmpl.unitId, ownerPlayer, dstInput.templates[tj].unitId))
                    {
                        tmpl.canAttackStealthedTemplate[tj] = 1;
                    }
                }
            }
            for (std::size_t ei = 0; ei < eCount && ei < enemyUnits.size(); ++ei)
            {
                Unit * pEnemy = enemyUnits[ei];
                const auto & enemy = dstInput.enemies[ei];
                if (pEnemy == nullptr || pEnemy->getOwner() == nullptr)
                    continue;
                Player & eOwner = *pEnemy->getOwner();
                const QPoint enemyPos(enemy.tile.x, enemy.tile.y);
                const bool enemyLiveEmpty = !enemy.isProjected && enemy.spawnDelayTurns == 0 && !enemy.repairsOnTile;
                const bool eIsDet = enemy.knowledgeUnitIndex == NO_UNIT;
                if (tmpl.isStealthCapable && ctx.queryStealthCanHit(eOwner, pEnemy->getUnitID(), ownerPlayer, tmpl.unitId))
                    tmpl.enemyCanAttackStealthedMe[ei] = 1;
                if (tmpl.hasWeapons)
                {
                    const bool canHitStealth = !enemy.isStealthCapable ||
                        ctx.queryStealthCanHit(ownerPlayer, tmpl.unitId, eOwner, pEnemy->getUnitID());
                    if (anyStealthEnemy && enemy.isStealthCapable && canHitStealth)
                        tmpl.canAttackStealthedEnemy[ei] = 1;
                    const bool targetReqAntiStealth =
                        enemy.isStealthCapable && (pEnemy->getHidden() || enemy.knowledgeUnitIndex == NO_UNIT);
                    if (!targetReqAntiStealth || canHitStealth)
                    {
                        const auto [rawDmg, slotKind] = ctx.oracle.bestSlotDamageWithKind(
                            *pProbe, *pEnemy, tmpl.minRange, tmpl.minRange, tmpl.maxRange, true, true);
                        tmpl.baseDamageVsEnemy[ei] = rawDmg > 0.0
                            ? rawDmg * ctx.queryAttackOffenseScale(ownerPlayer, *pProbe, samplePos, &eOwner, pEnemy, enemyPos, false, true, eIsDet)
                            : rawDmg;
                        tmpl.weaponSlotVsEnemy[ei] = static_cast<std::uint8_t>(slotKind);
                        const bool eCanCounterStealth = !tmpl.isStealthCapable ||
                            (ei < tmpl.enemyCanAttackStealthedMe.size() && tmpl.enemyCanAttackStealthedMe[ei] != 0);
                        if (eCanCounterStealth &&
                            canCounterAtDist(tmpl.minRange, enemy.minRange, enemy.maxRange, enemy.canCounterOnRangeAttacks))
                        {
                            const double rawRet = enemyLiveEmpty
                                ? ctx.oracle.baseDamageAgainst(*pEnemy, *pProbe, tmpl.minRange, enemy.minRange, enemy.maxRange)
                                : ctx.oracle.baseDamageWithAmmo(*pEnemy, *pProbe, tmpl.minRange, enemy.minRange, enemy.maxRange);
                            tmpl.returnDamageFromEnemy[ei] = rawRet > 0.0
                                ? rawRet * ctx.queryAttackOffenseScale(eOwner, *pEnemy, enemyPos, &ownerPlayer, pProbe, samplePos, true, eIsDet, true)
                                : 0.0;
                        }
                    }
                }
                const double rawStrike = enemyLiveEmpty
                    ? ctx.oracle.baseDamageAgainst(*pEnemy, *pProbe, enemy.minRange, enemy.minRange, enemy.maxRange)
                    : ctx.oracle.baseDamageWithAmmo(*pEnemy, *pProbe, enemy.minRange, enemy.minRange, enemy.maxRange);
                if (rawStrike > 0.0)
                {
                    tmpl.enemyFirstStrikeVsMe[ei] = rawStrike *
                        ctx.queryAttackOffenseScale(eOwner, *pEnemy, enemyPos, &ownerPlayer, pProbe, samplePos, false, eIsDet, true);
                    if (tmpl.hasWeapons &&
                        canCounterAtDist(enemy.minRange, tmpl.minRange, tmpl.maxRange, tmpl.canCounterOnRangeAttacks))
                    {
                        const double rawCtr = ctx.oracle.baseDamageWithAmmo(
                            *pProbe, *pEnemy, enemy.minRange, tmpl.minRange, tmpl.maxRange);
                        tmpl.counterDamageWhenStruck[ei] = rawCtr > 0.0
                            ? rawCtr * ctx.queryAttackOffenseScale(ownerPlayer, *pProbe, samplePos, &eOwner, pEnemy, enemyPos, true, true, eIsDet)
                            : 0.0;
                    }
                }
            }
        }
    }

    void collectVictoryAndPropertiesForSide(
        LiveBoardFactCache & ctx, SideUnitRoster & roster,
        std::span<const MilliFunds> ownFutureCombatCap,
        std::span<const MilliFunds> totalEnemyFutureCombatCap)
    {
        const std::int32_t horizon = std::max<std::int32_t>(1, roster.input.horizonTurns);
        const int viewerId = roster.viewer.getPlayerID();
        const qint32 pCount = ctx.map.getPlayerCount();
        std::vector<MilliFunds> capByPlayer(static_cast<std::size_t>(std::max<qint32>(1, pCount)), 0);
        for (std::size_t ei = 0; ei < roster.input.enemies.size() && ei < roster.hostileLiveUnits.size(); ++ei)
        {
            Unit * pEu = roster.hostileLiveUnits[ei];
            if (pEu == nullptr || pEu->getOwner() == nullptr)
                continue;
            const int eid = pEu->getOwner()->getPlayerID();
            if (eid >= 0 && static_cast<std::size_t>(eid) < capByPlayer.size())
            {
                capByPlayer[static_cast<std::size_t>(eid)] += static_cast<MilliFunds>(std::llround(
                    static_cast<double>(roster.input.enemies[ei].replacementCost) *
                    (roster.input.enemies[ei].hp / UNIFIED_PROD_FULL_HP)));
            }
        }
        for (std::size_t fi = 0;
             fi < roster.input.friendlyCombatUnits.size() && fi < roster.friendlyCombatLiveUnits.size(); ++fi)
        {
            Unit * pFu = roster.friendlyCombatLiveUnits[fi];
            if (pFu == nullptr || pFu->getOwner() == nullptr)
                continue;
            const int fid = pFu->getOwner()->getPlayerID();
            if (fid >= 0 && static_cast<std::size_t>(fid) < capByPlayer.size())
                capByPlayer[static_cast<std::size_t>(fid)] += roster.input.friendlyCombatUnits[fi].liveCapital;
        }
        MilliFunds hostileTotalIncome = 0;
        MilliFunds ownTeamIncome = 0;
        for (qint32 pi = 0; pi < pCount; ++pi)
        {
            Player * pPl = ctx.map.getPlayer(pi);
            if (pPl == nullptr || pPl->getIsDefeated())
                continue;
            if (roster.viewer.isEnemy(pPl))
                hostileTotalIncome += ctx.ownerIncome(*pPl);
            else
                ownTeamIncome += ctx.ownerIncome(*pPl);
        }
        const MilliFunds ownViewerCap =
            (viewerId >= 0 && static_cast<std::size_t>(viewerId) < capByPlayer.size())
            ? capByPlayer[static_cast<std::size_t>(viewerId)] : roster.input.totalFriendlyCombatCapital;
        const MilliFunds ownElimStake = ownViewerCap +
            scalePaybackToRelevanceHorizon(roster.input.nextTurnIncome * horizon, horizon);
        const MilliFunds ownTeamElimStake = roster.input.totalFriendlyCombatCapital +
            scalePaybackToRelevanceHorizon(ownTeamIncome * horizon, horizon);
        // Use actual hostile capital and income rather than viewer's own income for enemy elimination stakes.
        const MilliFunds hostileElimStake = roster.input.totalEnemyCombatCapital +
            scalePaybackToRelevanceHorizon(hostileTotalIncome * horizon, horizon);

        MilliFunds bldLimitWinPerProp = 0;
        MilliFunds bldLimitLossPerProp = 0;
        bool bldLimitUsesTeam = false;
        if (ctx.pRules != nullptr)
        {
            if (VictoryRule * pBld = ctx.pRules->getVictoryRule(QString::fromLatin1(VICTORYRULE_BUILDINGLIMIT)))
            {
                const qint32 lim = pBld->getRuleValue(0);
                if (lim > 0)
                {
                    const bool teamMode = pBld->getRuleValue(1) == 1;
                    bldLimitUsesTeam = bldLimitUsesTeam || teamMode;
                    const MilliFunds ownRuleStake = teamMode ? ownTeamElimStake : ownElimStake;
                    const qint32 ownRem = lim - pBld->getRuleProgress(0, &roster.viewer);
                    if (ownRem > 0)
                        bldLimitWinPerProp = std::max(bldLimitWinPerProp, hostileElimStake / ownRem);
                    for (qint32 pi = 0; pi < pCount; ++pi)
                    {
                        Player * pEn = ctx.map.getPlayer(pi);
                        if (pEn != nullptr && !pEn->getIsDefeated() && roster.viewer.isEnemy(pEn))
                        {
                            const qint32 enRem = lim - pBld->getRuleProgress(0, pEn);
                            if (enRem > 0)
                                bldLimitLossPerProp = std::max(bldLimitLossPerProp, ownRuleStake / enRem);
                        }
                    }
                }
            }
            if (VictoryRule * pCapRace = ctx.pRules->getVictoryRule(QString::fromLatin1(VICTORYRULE_TURNLIMIT_CAPTURE_RACE)))
            {
                const qint32 lim = pCapRace->getRuleValue(0);
                if (lim > 0 && (lim - ctx.map.getCurrentDay() + 1) <= horizon)
                {
                    const bool teamMode = pCapRace->getRuleValue(1) == 1;
                    bldLimitUsesTeam = bldLimitUsesTeam || teamMode;
                    const MilliFunds ownRuleStake = teamMode ? ownTeamElimStake : ownElimStake;
                    const qint32 ownBld = pCapRace->getRuleProgress(0, &roster.viewer);
                    qint32 maxEnBld = 0;
                    for (qint32 pi = 0; pi < pCount; ++pi)
                    {
                        Player * pEn = ctx.map.getPlayer(pi);
                        if (pEn != nullptr && !pEn->getIsDefeated() && roster.viewer.isEnemy(pEn))
                            maxEnBld = std::max(maxEnBld, pCapRace->getRuleProgress(0, pEn));
                    }
                    const qint32 gap = std::max<qint32>(1, std::abs(maxEnBld - ownBld) + 1);
                    bldLimitWinPerProp = std::max(bldLimitWinPerProp, hostileElimStake / gap);
                    bldLimitLossPerProp = std::max(bldLimitLossPerProp, ownRuleStake / gap);
                }
            }
            applyUnitVictoryStakes(
                ctx, roster, capByPlayer, ownElimStake, ownTeamElimStake, hostileElimStake, horizon);
        }

        const bool viewerHasCo = roster.viewer.getCO(0) != nullptr || roster.viewer.getCO(1) != nullptr;
        for (const auto & prop : ctx.properties)
        {
            if (!prop.capturable)
                continue;
            Player * pPropOwner = (prop.ownerId >= 0 && prop.ownerId < pCount)
                ? ctx.map.getPlayer(prop.ownerId) : nullptr;
            const bool isOwn = prop.ownerId == viewerId;
            const bool isAllied = !isOwn && pPropOwner != nullptr && !roster.viewer.isEnemy(pPropOwner);
            if (isOwn || isAllied)
            {
                MilliFunds ownLoss = (isOwn || bldLimitUsesTeam)
                    ? saturatingStakeAdd(bldLimitWinPerProp, bldLimitLossPerProp)
                    : bldLimitLossPerProp;
                std::int32_t bonusPct = 0;
                if (ctx.map.onMap(prop.x, prop.y))
                {
                    if (Building * pBuilding = ctx.map.getTerrain(prop.x, prop.y)->getBuilding())
                    {
                        bonusPct = std::max<qint32>(0, pBuilding->getOffensiveBonus()) +
                            std::max<qint32>(0, pBuilding->getDefensiveBonus());
                        if (bonusPct > 0)
                            roster.input.ownStrategicAuraBonusPct.emplace(std::pair{prop.x, prop.y}, bonusPct);
                        if (prop.canProduce && isAllied && pPropOwner != nullptr)
                        {
                            const MilliFunds allyInc = ctx.ownerIncome(*pPropOwner);
                            int allySame = 0;
                            for (const auto * pAllyProp : ctx.prodSitesByOwner[static_cast<std::size_t>(prop.ownerId)])
                            {
                                if (pAllyProp != nullptr && pAllyProp->buildingId == prop.buildingId)
                                    ++allySame;
                            }
                            if (allyInc > 0)
                                ownLoss += allyInc / std::max(1, allySame);
                        }
                        if (ctx.hasHqVictoryRule && prop.objective == ObjectiveKind::Headquarters)
                            ownLoss = std::max(ownLoss, ownElimStake);
                    }
                }
                if (ownLoss > 0)
                    roster.input.ownStrategicLoss.emplace(std::pair{prop.x, prop.y}, ownLoss);
                const MilliFunds propInc = toMilliFunds(
                    std::max<qint32>(0, prop.incomePerTurn > 0 ? prop.incomePerTurn : prop.baseIncome));
                if (ownLoss > 0 || propInc > 0 || prop.canProduce || bonusPct > 0)
                {
                    roster.input.ownProperties.push_back(ProductionOwnProperty{
                        .tile = {prop.x, prop.y},
                        .captureLoss = ownLoss,
                        .isHq = prop.objective == ObjectiveKind::Headquarters,
                        .income = propInc,
                    });
                }
                continue;
            }
            const bool isHostile = pPropOwner != nullptr && roster.viewer.isEnemy(pPropOwner);
            ProductionCapturableProperty cp;
            cp.tile = {prop.x, prop.y};
            const MilliFunds fallbackPropInc = toMilliFunds(
                std::max<qint32>(0, prop.incomePerTurn > 0 ? prop.incomePerTurn : prop.baseIncome));
            cp.income = fallbackPropInc;
            cp.enemyLostIncome = isHostile ? toMilliFunds(std::max<qint32>(0, prop.incomePerTurn)) : -1;
            cp.owner = isHostile ? OwnerSign::Enemy : OwnerSign::Neutral;
            cp.claimedTurn = horizon;
            cp.blocked = false;
            cp.hqEliminationValue = isHostile
                ? saturatingStakeAdd(bldLimitWinPerProp, bldLimitLossPerProp)
                : bldLimitWinPerProp;
            cp.enemyCaptureLossValue = isHostile ? 0 : bldLimitLossPerProp;
            if (ctx.hasHqVictoryRule && prop.objective == ObjectiveKind::Headquarters && isHostile && pPropOwner != nullptr)
            {
                const int pid = prop.ownerId;
                const MilliFunds ownerCap = (pid >= 0 && static_cast<std::size_t>(pid) < capByPlayer.size())
                    ? capByPlayer[static_cast<std::size_t>(pid)] : 0;
                const MilliFunds ownerInc = ctx.ownerIncome(*pPropOwner);
                MilliFunds hqOwnInc = 0;
                if (ctx.map.onMap(prop.x, prop.y))
                {
                    if (Building * pB = ctx.map.getTerrain(prop.x, prop.y)->getBuilding())
                        hqOwnInc = ctx.computeBuildingIncomeForOwner(*pB, *pPropOwner);
                }
                const MilliFunds cascadeInc = std::max<MilliFunds>(0, ownerInc - hqOwnInc);
                const MilliFunds scaledCascade = scalePaybackToRelevanceHorizon(cascadeInc * horizon, horizon);
                cp.hqEliminationValue = std::max(cp.hqEliminationValue, ownerCap + scaledCascade);
            }
            if (ctx.map.onMap(prop.x, prop.y))
            {
                Terrain * pTerr = ctx.map.getTerrain(prop.x, prop.y);
                cp.defenseStars = std::max<qint32>(0, pTerr->getBaseDefense());
                if (Building * pBuilding = pTerr->getBuilding())
                {
                    cp.income = ctx.computeBuildingIncomeForOwner(*pBuilding, roster.viewer);
                    cp.offensiveBonus = std::max<qint32>(0, pBuilding->getOffensiveBonus());
                    cp.defensiveBonus = std::max<qint32>(0, pBuilding->getDefensiveBonus());
                    if (viewerHasCo)
                        cp.powerChargeBonus = std::max<qint32>(0, pBuilding->getPowerChargeBonus());
                }
            }
            roster.input.properties.push_back(cp);
        }
        roster.input.futureCombatCapByTurn.assign(ownFutureCombatCap.begin(), ownFutureCombatCap.end());
        roster.input.enemyFutureCombatCapByTurn.assign(totalEnemyFutureCombatCap.begin(), totalEnemyFutureCombatCap.end());
        for (const TilePoint sTile : ctx.unfiredSiloTiles)
        {
            ProductionCapturableProperty scp;
            scp.tile = sTile;
            scp.income = 0;
            scp.enemyLostIncome = 0;
            scp.owner = OwnerSign::Neutral;
            scp.claimedTurn = horizon;
            scp.singleTurnStepActivate = true;
            scp.oneShotStrategicSwing = 0;
            roster.input.properties.push_back(scp);
        }
    }

    namespace
    {
        struct ProjectedCapAnchor
        {
            TilePoint tile{INVALID_TILE};
            int canonGrid{NO_UNIT};
            std::int32_t move{1};
        };

        void collectLiveCapperAnchors(
            LiveBoardFactCache & ctx, std::span<Unit * const> units, std::span<const int> kis,
            std::vector<ProjectedCapAnchor> & dst, std::int32_t & capRateOut, std::size_t * countOut)
        {
            for (std::size_t i = 0; i < units.size() && i < kis.size(); ++i)
            {
                Unit * pU = units[i];
                const int ki = kis[i];
                if (pU == nullptr || pU->getOwner() == nullptr || ki < 0 ||
                    static_cast<std::size_t>(ki) >= ctx.knowledge.units().size())
                    continue;
                const auto & ku = ctx.knowledge.units()[static_cast<std::size_t>(ki)];
                if (!ku.canCapture || ku.hpRounded <= 0)
                    continue;
                const int canonG = ctx.ensurePlayerUnitCanonGrid(*pU->getOwner(), pU->getUnitID());
                const std::int32_t mv = std::max<std::int32_t>(1, ku.movementPoints);
                if (ku.captureRate > 0)
                    capRateOut = std::max(capRateOut, ku.captureRate);
                dst.push_back({{pU->getX(), pU->getY()}, canonG, mv});
                if (countOut != nullptr)
                    ++(*countOut);
            }
        }
    } // namespace

    std::vector<MilliFunds> projectSideCaptureIncomeCurve(
        LiveBoardFactCache & ctx, const SideUnitRoster & roster,
        MilliFunds baseIncome, std::int32_t horizon)
    {
        const std::size_t hSz = static_cast<std::size_t>(std::max<std::int32_t>(1, horizon));
        std::vector<MilliFunds> curve(hSz, std::max<MilliFunds>(0, baseIncome));
        if (ctx.properties.empty() || hSz <= 1)
            return curve;
        std::vector<ProjectedCapAnchor> ownAnchors;
        std::vector<ProjectedCapAnchor> oppAnchors;
        std::size_t ownCapSiteCnt = 0;
        std::int32_t capRate = UNIT_HP_STEPS;
        // Dynamically filter sites to those able to build a capper template (zero non-capper Airports/Harbours).
        for (const auto & s : roster.input.sites)
        {
            if (s.owner != OwnerSign::Ours && s.owner != OwnerSign::Enemy)
                continue;
            int bestCanon = NO_UNIT;
            std::int32_t bestMove = 0;
            for (const int ti : s.buildableTemplateIndices)
            {
                if (ti < 0 || static_cast<std::size_t>(ti) >= roster.input.templates.size())
                    continue;
                const auto & t = roster.input.templates[static_cast<std::size_t>(ti)];
                if (!t.canCapture || t.captureRate <= 0 || t.movementPoints <= 0)
                    continue;
                capRate = std::max(capRate, t.captureRate);
                if (t.gridId >= 0 && static_cast<std::size_t>(t.gridId) < roster.localToCanon.size() &&
                    t.movementPoints > bestMove)
                {
                    bestMove = t.movementPoints;
                    bestCanon = roster.localToCanon[static_cast<std::size_t>(t.gridId)];
                }
            }
            if (bestCanon < 0 || bestMove <= 0)
                continue;
            if (s.owner == OwnerSign::Ours)
            {
                ownAnchors.push_back({s.tile, bestCanon, bestMove});
                ++ownCapSiteCnt;
            }
            else
            {
                oppAnchors.push_back({s.tile, bestCanon, bestMove});
            }
        }
        std::size_t ownCapperCnt = 0;
        collectLiveCapperAnchors(ctx, roster.ownLiveUnits, roster.ownLiveUnitKis, ownAnchors, capRate, &ownCapperCnt);
        collectLiveCapperAnchors(ctx, roster.hostileLiveUnits, roster.hostileLiveUnitKis, oppAnchors, capRate, nullptr);
        if (ownAnchors.empty())
            return curve;
        const std::int32_t capTurns = std::max<std::int32_t>(
            1, (std::max<std::int32_t>(1, ctx.defaultCapPoints) + capRate - 1) / capRate);
        std::vector<std::pair<std::int32_t, MilliFunds>> closerNeutrals;
        for (const auto & prop : ctx.properties)
        {
            if (prop.ownerId != NO_OWNER || !prop.capturable)
                continue;
            const MilliFunds inc = toMilliFunds(std::max<qint32>(0, prop.incomePerTurn > 0 ? prop.incomePerTurn : prop.baseIncome));
            if (inc <= 0)
                continue;
            const TilePoint pt{prop.x, prop.y};
            // Use exact turn-stepped MP reset via cached mobility grids so unreachable islands are skipped cleanly.
            std::int32_t ownT = UNIFIED_PROD_UNREACHABLE_TURNS;
            for (const auto & a : ownAnchors)
                ownT = std::min(ownT, ctx.liveMoveTurnsBetween(a.canonGrid, a.tile, a.move, pt));
            if (ownT >= UNIFIED_PROD_UNREACHABLE_TURNS)
                continue;
            std::int32_t oppT = UNIFIED_PROD_UNREACHABLE_TURNS;
            for (const auto & a : oppAnchors)
                oppT = std::min(oppT, ctx.liveMoveTurnsBetween(a.canonGrid, a.tile, a.move, pt));
            if (ownT < oppT)
            {
                const std::int32_t eta = std::max<std::int32_t>(1, ownT) + capTurns;
                if (eta < horizon)
                    closerNeutrals.emplace_back(eta, inc);
            }
        }
        std::stable_sort(closerNeutrals.begin(), closerNeutrals.end(),
                         [](const std::pair<std::int32_t, MilliFunds> & a, const std::pair<std::int32_t, MilliFunds> & b) {
                             return a.first != b.first ? (a.first < b.first) : (a.second > b.second);
                         });
        // Conserve capture growth by capper-capable sites and live cappers so Day-2 aura sees realistic income ramp.
        const std::size_t slotCnt = std::max<std::size_t>(1, ownCapSiteCnt + ownCapperCnt);
        std::vector<std::int32_t> slotAvail(slotCnt, 0);
        for (const auto & [eta, inc] : closerNeutrals)
        {
            auto bestSlot = std::ranges::min_element(slotAvail);
            const std::int32_t fin = std::max(eta, *bestSlot + capTurns);
            if (fin >= horizon)
                continue;
            *bestSlot = fin;
            for (std::size_t tau = static_cast<std::size_t>(fin); tau < hSz; ++tau)
                curve[tau] += inc;
        }
        return curve;
    }

    std::vector<MilliFunds> buildProjectedCombatCapCurve(
        MilliFunds liveCap, MilliFunds curFunds, MilliFunds perTurnIncome,
        MilliFunds siteMaxCapSum, std::int32_t horizon,
        std::span<const MilliFunds> projectedWaveIncome)
    {
        const std::size_t hSz = static_cast<std::size_t>(std::max<std::int32_t>(1, horizon));
        const MilliFunds safeLive = std::max<MilliFunds>(0, liveCap);
        std::vector<MilliFunds> curve(hSz, safeLive);
        // Zero-factory sides have zero build turnover and reduce purely to Class 1 live army stock.
        if (siteMaxCapSum <= 0)
            return curve;
        MilliFunds acc = safeLive + std::min(std::max<MilliFunds>(0, curFunds), siteMaxCapSum);
        curve[0] = acc;
        for (std::size_t tau = 1; tau < hSz; ++tau)
        {
            const MilliFunds incTau = tau < projectedWaveIncome.size() ? projectedWaveIncome[tau] : perTurnIncome;
            acc += std::min(std::max<MilliFunds>(0, incTau), siteMaxCapSum);
            curve[tau] = acc;
        }
        return curve;
    }

    MilliFunds computeSiteMaxCapSum(
        const std::vector<UnifiedProductionSite> & sites,
        const std::vector<ProductionUnitTemplate> & tmpls,
        OwnerSign wantOwner, std::size_t & outCount)
    {
        MilliFunds sum = 0;
        outCount = 0;
        for (const auto & s : sites)
        {
            if (s.owner != wantOwner)
                continue;
            ++outCount;
            MilliFunds siteMax = 0;
            for (const int ti : s.buildableTemplateIndices)
            {
                if (ti >= 0 && static_cast<std::size_t>(ti) < tmpls.size())
                    siteMax = std::max(siteMax, tmpls[static_cast<std::size_t>(ti)].cost);
            }
            sum += siteMax;
        }
        return sum;
    }

    MilliFunds computeLiveSiloSwing(
        LiveBoardFactCache & ctx, bool forEnemyView,
        std::span<Unit * const> ownUnits, std::span<const int> ownKis,
        const ProductionModelInput & mainInput)
    {
        if (ctx.unfiredSiloTiles.empty())
            return 0;
        const bool specialDestruction = ctx.pRules != nullptr && ctx.pRules->getSpecialDestruction();
        std::vector<SpecialActionUnit> units;
        units.reserve(ownUnits.size() + mainInput.enemies.size());
        for (std::size_t i = 0; i < ownUnits.size() && i < ownKis.size(); ++i)
        {
            Unit * pFu = ownUnits[i];
            const int ki = ownKis[i];
            if (pFu == nullptr || pFu->getHp() <= 0.0 || ki < 0 || static_cast<std::size_t>(ki) >= ctx.knowledge.units().size())
                continue;
            const auto & fk = ctx.knowledge.units()[static_cast<std::size_t>(ki)];
            Player & unitOwner = pFu->getOwner() != nullptr ? *pFu->getOwner() : ctx.mainPlayer;
            const MilliFunds cost = (static_cast<std::size_t>(ki) < ctx.liveUnitCostByKi.size() &&
                                     ctx.liveUnitCostByKi[static_cast<std::size_t>(ki)] >= 0)
                ? ctx.liveUnitCostByKi[static_cast<std::size_t>(ki)]
                : ctx.queryPlayerUnitCost(unitOwner, fk.unitId, {fk.x, fk.y}, *pFu);
            units.push_back({.tile = {fk.x, fk.y}, .replacementCost = cost,
                .hpSteps = pFu->getHpRounded(), .isEnemy = forEnemyView, .realHp = pFu->getHp(),
                .loadedCargoCapital = specialDestruction ? visibleLoadedCargoCapital(pFu, &ctx.mainPlayer) : 0});
        }
        for (const auto & eu : mainInput.enemies)
        {
            if (eu.hp <= 0.0 || eu.tile == INVALID_TILE || eu.replacementCost < 0)
                continue;
            Unit * live = nullptr;
            if (specialDestruction && eu.knowledgeUnitIndex >= 0)
                if (auto * tile = ctx.map.getTerrain(eu.tile.x, eu.tile.y))
                    live = tile->getUnit();
            units.push_back({.tile = eu.tile, .replacementCost = eu.replacementCost,
                .hpSteps = static_cast<std::int32_t>(std::ceil(eu.hp)), .isEnemy = !forEnemyView, .realHp = eu.hp,
                .loadedCargoCapital = visibleLoadedCargoCapital(live, &ctx.mainPlayer)});
        }
        return evaluateBestSiloStrike(ctx.width, ctx.height, INVALID_TILE, INVALID_TILE, 0, 0, units,
            specialDestruction, ctx.siloRules.damageSteps, ctx.siloRules.blastRadius).netValue;
    }

    void reserveEnemyConnectedGroundSites(LiveBoardFactCache & ctx, SideUnitRoster & roster)
    {
        auto & inp = roster.input;
        std::vector<TilePoint> connectedObjectives;
        for (const auto & s : inp.sites)
        {
            if (s.owner == OwnerSign::Ours)
                connectedObjectives.push_back(s.tile);
        }
        for (const int ki : roster.ownLiveUnitKis)
        {
            if (ki >= 0 && static_cast<std::size_t>(ki) < ctx.knowledge.units().size())
                connectedObjectives.push_back({ctx.knowledge.units()[static_cast<std::size_t>(ki)].x,
                                               ctx.knowledge.units()[static_cast<std::size_t>(ki)].y});
        }
        for (const auto & cp : inp.properties)
        {
            if (cp.owner == OwnerSign::Neutral)
                connectedObjectives.push_back(cp.tile);
        }
        std::vector<MilliFunds> siteMinBuildableCost(inp.sites.size(), 0);
        std::vector<MilliFunds> siteConnectedGroundFloor(inp.sites.size(), 0);
        std::vector<MilliFunds> ownerConnectedGroundSum(static_cast<std::size_t>(std::max<qint32>(1, ctx.map.getPlayerCount())), 0);
        const std::int32_t maxReachTurns = std::max<std::int32_t>(1, inp.horizonTurns - 1);
        for (std::size_t si = 0; si < inp.sites.size(); ++si)
        {
            const auto & s = inp.sites[si];
            if (s.owner != OwnerSign::Enemy || si >= roster.siteEnemyOwnerId.size() || roster.siteEnemyOwnerId[si] == NO_OWNER)
                continue;
            MilliFunds minAny = 0;
            MilliFunds minConnectedGround = 0;
            for (const int ti : s.buildableTemplateIndices)
            {
                if (ti < 0 || static_cast<std::size_t>(ti) >= inp.templates.size())
                    continue;
                const auto & tmpl = inp.templates[static_cast<std::size_t>(ti)];
                if (tmpl.cost <= 0)
                    continue;
                if (minAny == 0 || tmpl.cost < minAny)
                    minAny = tmpl.cost;
                if (tmpl.movementPoints <= 0 || tmpl.ignoresCollision ||
                    (tmpl.unitType & GameEnums::UnitType_Naval) != 0 ||
                    tmpl.gridId < 0 || static_cast<std::size_t>(tmpl.gridId) >= roster.localToCanon.size() ||
                    connectedObjectives.empty())
                {
                    continue;
                }
                if (minConnectedGround > 0 && tmpl.cost >= minConnectedGround)
                    continue;
                const int canonId = roster.localToCanon[static_cast<std::size_t>(tmpl.gridId)];
                const auto & fwd = ctx.getLiveFwd(canonId, s.tile);
                // Enforce exact turn-stepped reachability rather than raw additive cost * MP.
                const bool reaches = std::ranges::any_of(connectedObjectives, [&](TilePoint obj) {
                    return ctx.liveMoveTurnsBetween(canonId, s.tile, tmpl.movementPoints, obj, &fwd) <= maxReachTurns;
                });
                if (reaches)
                    minConnectedGround = tmpl.cost;
            }
            siteMinBuildableCost[si] = minAny;
            siteConnectedGroundFloor[si] = minConnectedGround;
            const int oid = roster.siteEnemyOwnerId[si];
            if (minConnectedGround > 0 && oid >= 0 && static_cast<std::size_t>(oid) < ownerConnectedGroundSum.size())
                ownerConnectedGroundSum[static_cast<std::size_t>(oid)] += minConnectedGround;
        }
        for (std::size_t si = 0; si < inp.sites.size(); ++si)
        {
            auto & s = inp.sites[si];
            if (s.owner != OwnerSign::Enemy || s.ownerAvailableFunds <= 0 ||
                si >= roster.siteEnemyOwnerId.size() || roster.siteEnemyOwnerId[si] == NO_OWNER)
            {
                continue;
            }
            const int oid = roster.siteEnemyOwnerId[si];
            const MilliFunds ownerSum = (oid >= 0 && static_cast<std::size_t>(oid) < ownerConnectedGroundSum.size())
                ? ownerConnectedGroundSum[static_cast<std::size_t>(oid)] : 0;
            const MilliFunds otherFloor = std::max<MilliFunds>(0, ownerSum - siteConnectedGroundFloor[si]);
            s.ownerAvailableFunds = std::max(siteMinBuildableCost[si], s.ownerAvailableFunds - otherFloor);
            s.ownerNetPerTurnIncome = std::max<MilliFunds>(0, s.ownerIncome - otherFloor);
        }
    }

    void computeEnemyPerTurnThreats(
        LiveBoardFactCache & ctx, SideUnitRoster & roster,
        std::span<Unit * const> liveEnemyUnits)
    {
        auto & inp = roster.input;
        MilliFunds minPropIncome = 0;
        for (const auto & prop : inp.properties)
        {
            if (prop.income > 0 && (minPropIncome == 0 || prop.income < minPropIncome))
                minPropIncome = prop.income;
        }
        for (std::size_t ei = 0; ei < inp.enemies.size() && ei < liveEnemyUnits.size(); ++ei)
        {
            auto & eu = inp.enemies[ei];
            Unit * pEnemy = liveEnemyUnits[ei];
            if (pEnemy == nullptr || eu.hp <= 0.0 || pEnemy->getOwner() == nullptr)
                continue;
            Player & eOwner = *pEnemy->getOwner();
            const QPoint ePt(eu.tile.x, eu.tile.y);
            const std::vector<std::int32_t> * eFwdPtr = nullptr;
            if (eu.movementPoints > 0)
            {
                const int eCanon = (eu.gridId >= 0 && static_cast<std::size_t>(eu.gridId) < roster.localToCanon.size())
                    ? roster.localToCanon[static_cast<std::size_t>(eu.gridId)]
                    : ctx.ensurePlayerUnitCanonGrid(eOwner, pEnemy->getUnitID());
                eFwdPtr = &ctx.getLiveFwd(eCanon, eu.tile);
            }
            ProductionEnemyUnit fullEnemy = eu;
            fullEnemy.hp = UNIFIED_PROD_FULL_HP;
            MilliFunds threatSum = 0;
            std::int32_t threatCount = 0;
            for (std::size_t fi = 0; fi < roster.ownLiveUnits.size() && fi < roster.ownLiveUnitKis.size(); ++fi)
            {
                Unit * pFriendly = roster.ownLiveUnits[fi];
                const int ki = roster.ownLiveUnitKis[fi];
                if (pFriendly == nullptr || ki < 0 || static_cast<std::size_t>(ki) >= ctx.knowledge.units().size())
                    continue;
                const auto & fKnown = ctx.knowledge.units()[static_cast<std::size_t>(ki)];
                if (ctx.minTurnsToStrikeTile(eFwdPtr, eu.tile, eu.movementPoints, eu.canMoveAndFire,
                                             eu.minRange, eu.maxRange, {fKnown.x, fKnown.y}) >= inp.horizonTurns)
                {
                    continue;
                }
                Player & fOwner = pFriendly->getOwner() != nullptr ? *pFriendly->getOwner() : roster.viewer;
                const QPoint fPt(fKnown.x, fKnown.y);
                ProductionUnitTemplate fTmpl;
                fTmpl.cost = (static_cast<std::size_t>(ki) < ctx.liveUnitCostByKi.size() &&
                              ctx.liveUnitCostByKi[static_cast<std::size_t>(ki)] >= 0)
                    ? ctx.liveUnitCostByKi[static_cast<std::size_t>(ki)]
                    : ctx.queryPlayerUnitCost(fOwner, fKnown.unitId, fPt, *pFriendly);
                if (fTmpl.cost <= 0)
                    continue;
                fTmpl.canMoveAndFire = fKnown.canMoveAndFire;
                fTmpl.minRange = std::max<std::int32_t>(1, fKnown.minRange);
                fTmpl.maxRange = std::max(fTmpl.minRange, fKnown.maxRange);
                fTmpl.canCounterOnRangeAttacks = ctx.queryCanCounterOnRangeAttacks(fOwner, *pFriendly);
                fTmpl.defenseBonusPct = (static_cast<std::size_t>(ki) < ctx.liveUnitDefNoTerrainByKi.size() &&
                                         !std::isnan(ctx.liveUnitDefNoTerrainByKi[static_cast<std::size_t>(ki)]))
                    ? ctx.liveUnitDefNoTerrainByKi[static_cast<std::size_t>(ki)] : 0.0;
                const double rawEStrike = std::max(0.0, ctx.oracle.baseDamageWithAmmo(
                    *pEnemy, *pFriendly, eu.minRange, eu.minRange, eu.maxRange));
                if (rawEStrike <= 0.0)
                    continue;
                const double eStrike = rawEStrike *
                    ctx.queryAttackOffenseScale(eOwner, *pEnemy, ePt, &fOwner, pFriendly, fPt, false, eu.knowledgeUnitIndex == NO_UNIT, false);
                double ourCounter = 0.0;
                if (fKnown.hasWeapons &&
                    canCounterAtDist(eu.minRange, fTmpl.minRange, fTmpl.maxRange, fTmpl.canCounterOnRangeAttacks))
                {
                    const double rawCtr = std::max(0.0, ctx.oracle.baseDamageWithAmmo(
                        *pFriendly, *pEnemy, eu.minRange, fTmpl.minRange, fTmpl.maxRange));
                    if (rawCtr > 0.0)
                    {
                        ourCounter = rawCtr *
                            ctx.queryAttackOffenseScale(fOwner, *pFriendly, fPt, &eOwner, pEnemy, ePt, true, false, eu.knowledgeUnitIndex == NO_UNIT);
                    }
                }
                const MilliFunds strikeThreat = static_cast<MilliFunds>(std::llround(
                    UnifiedProductionModel::enemyFirstStrikeNetThreat(
                        fTmpl, fullEnemy, eStrike, ourCounter, eu.minRange,
                        inp.useAdvanceWars4DamageFormula, inp.terrainDefensePerStarPct, inp.hpDefenseReduction)));
                if (strikeThreat > 0)
                {
                    threatSum += strikeThreat;
                    ++threatCount;
                }
            }
            MilliFunds bestThreat = threatCount > 0 ? (threatSum / threatCount) : 0;
            if (eu.canCapture && eu.captureRate > 0 && minPropIncome > 0)
            {
                const std::int32_t capTurns = std::max<std::int32_t>(
                    1, (inp.capturePointsToCapture + eu.captureRate - 1) / eu.captureRate);
                bestThreat = std::max(bestThreat, minPropIncome / capTurns);
            }
            eu.perTurnThreat = bestThreat;
        }
    }

    void computeImmediateThreatMaskForSide(
        LiveBoardFactCache & ctx, ProductionModelInput & dstInput,
        Player & actingPlayer, std::span<Unit * const> hostileUnits,
        std::span<Unit * const> ownUnits, std::span<const int> ownKis,
        std::vector<std::uint8_t> & outThreatMask)
    {
        const std::size_t mapCells = ctx.liveMapCells;
        outThreatMask.assign(mapCells, 0);
        if (dstInput.width <= 0 || dstInput.height <= 0 || mapCells == 0)
            return;
        std::vector<std::uint8_t> friendlyOcc(mapCells, 0);
        std::vector<std::uint8_t> enemyOcc(mapCells, 0);
        std::vector<int> friendlyKiAtCell(mapCells, -1);
        std::vector<Unit *> friendlyPtrByKi(ctx.knowledge.units().size(), nullptr);
        for (std::size_t i = 0; i < ownUnits.size() && i < ownKis.size(); ++i)
        {
            const int fKi = ownKis[i];
            if (fKi >= 0 && static_cast<std::size_t>(fKi) < friendlyPtrByKi.size())
                friendlyPtrByKi[static_cast<std::size_t>(fKi)] = ownUnits[i];
        }
        const int actingId = actingPlayer.getPlayerID();
        for (int ki = 0; ki < static_cast<int>(ctx.knowledge.units().size()); ++ki)
        {
            const auto & known = ctx.knowledge.units()[static_cast<std::size_t>(ki)];
            if (known.carrier != KnownUnit::NO_CARRIER || known.hpRounded <= 0 || !ctx.map.onMap(known.x, known.y))
                continue;
            Unit * pU = ctx.map.getTerrain(known.x, known.y)->getUnit();
            const bool isHostile = pU != nullptr && pU->getOwner() != nullptr && actingPlayer.isEnemy(pU->getOwner());
            const std::size_t cIdx = ctx.maskIdxOf({known.x, known.y});
            if (isHostile)
            {
                enemyOcc[cIdx] = 1;
            }
            else
            {
                friendlyOcc[cIdx] = 1;
                if (known.ownerId == actingId && friendlyPtrByKi[static_cast<std::size_t>(ki)] != nullptr)
                    friendlyKiAtCell[cIdx] = ki;
            }
        }
        std::vector<int> ownSiteAtCell(mapCells, -1);
        std::vector<int> ownSiteIndices;
        for (int si = 0; si < static_cast<int>(dstInput.sites.size()); ++si)
        {
            auto & site = dstInput.sites[static_cast<std::size_t>(si)];
            if (site.owner != OwnerSign::Ours)
                continue;
            site.enemyCanStrikeInE0.assign(dstInput.enemies.size(), 0);
            site.enemyCapperCanStepInE0.assign(dstInput.enemies.size(), 0);
            site.enemyCapperCanStepInE1.assign(dstInput.enemies.size(), 0);
            ownSiteIndices.push_back(si);
            if (site.tile.x >= 0 && site.tile.x < dstInput.width && site.tile.y >= 0 && site.tile.y < dstInput.height)
                ownSiteAtCell[ctx.maskIdxOf(site.tile)] = si;
        }
        ImmediateThreatScratch scratch{
            .ctx = ctx,
            .dstInput = dstInput,
            .hostileUnits = hostileUnits,
            .friendlyOcc = friendlyOcc,
            .enemyOcc = enemyOcc,
            .friendlyKiAtCell = friendlyKiAtCell,
            .friendlyPtrByKi = friendlyPtrByKi,
            .ownSiteAtCell = ownSiteAtCell,
            .outThreatMask = outThreatMask,
            .friendlyStrikeSeenGen = std::vector<std::uint32_t>(ctx.knowledge.units().size(), 0),
            .friendlyStrikeGen = 0,
            .e0Dist = std::vector<std::int32_t>(mapCells, std::numeric_limits<std::int32_t>::max()),
            .e0SeenGen = std::vector<std::uint32_t>(mapCells, 0),
            .e0Gen = 0,
        };
        std::vector<std::vector<std::int32_t>> e0Buckets(static_cast<std::size_t>(LIVE_E0_DIAL_MAX_MP) + 1);
        using E0Node = std::pair<std::int32_t, std::int32_t>;
        constexpr auto e0HeapCmp = [](const E0Node & a, const E0Node & b) { return a.first > b.first; };
        std::vector<E0Node> e0Heap;
        for (std::size_t ei = 0; ei < dstInput.enemies.size() && ei < hostileUnits.size(); ++ei)
        {
            const auto & eu = dstInput.enemies[ei];
            Unit * pEnemy = hostileUnits[ei];
            if (eu.isProjected || eu.spawnDelayTurns > 0 || eu.hp <= 0.0 ||
                pEnemy == nullptr || pEnemy->getOwner() == nullptr)
            {
                continue;
            }
            if (++scratch.friendlyStrikeGen == 0)
            {
                std::ranges::fill(scratch.friendlyStrikeSeenGen, 0);
                scratch.friendlyStrikeGen = 1;
            }
            const bool hasWep = pEnemy->hasWeapons() &&
                (eu.repairsOnTile || pEnemy->hasAmmo1() || pEnemy->hasAmmo2());
            if (!eu.canMoveAndFire || eu.movementPoints <= 0)
            {
                if (hasWep)
                    markImmediateThreatWeaponRing(scratch, eu.tile, eu.minRange, eu.maxRange, ei);
                if (eu.canCapture && eu.captureRate > 0 && eu.tile.x >= 0 && eu.tile.x < dstInput.width &&
                    eu.tile.y >= 0 && eu.tile.y < dstInput.height)
                {
                    const int ownSi = ownSiteAtCell[ctx.maskIdxOf(eu.tile)];
                    if (ownSi >= 0)
                        dstInput.sites[static_cast<std::size_t>(ownSi)].enemyCapperCanStepInE0[ei] = 1;
                }
                continue;
            }
            const MobilityCostGrid & eGrid = (eu.gridId >= 0 && eu.gridId < static_cast<int>(dstInput.grids.size()))
                ? dstInput.grids[static_cast<std::size_t>(eu.gridId)]
                : ctx.mobilityFields.grid(ctx.map, *pEnemy->getOwner(), pEnemy->getUnitID());
            if (!eGrid.onGrid(eu.tile.x, eu.tile.y))
                continue;
            if (++scratch.e0Gen == 0)
            {
                std::ranges::fill(scratch.e0SeenGen, 0);
                scratch.e0Gen = 1;
            }
            const std::int32_t startIdx = static_cast<std::int32_t>(ctx.maskIdxOf(eu.tile));
            scratch.e0SeenGen[static_cast<std::size_t>(startIdx)] = scratch.e0Gen;
            scratch.e0Dist[static_cast<std::size_t>(startIdx)] = 0;
            if (eu.movementPoints <= LIVE_E0_DIAL_MAX_MP && eGrid.maxEdgeCost() <= DIAL_MAX_EDGE_COST)
            {
                const std::size_t maxB = static_cast<std::size_t>(eu.movementPoints);
                for (std::size_t b = 0; b <= maxB; ++b)
                    e0Buckets[b].clear();
                e0Buckets[0].push_back(startIdx);
                for (std::size_t b = 0; b <= maxB; ++b)
                {
                    for (std::size_t head = 0; head < e0Buckets[b].size(); ++head)
                    {
                        const std::int32_t curIdx = e0Buckets[b][head];
                        if (static_cast<std::int32_t>(b) <= scratch.e0Dist[static_cast<std::size_t>(curIdx)])
                        {
                            visitImmediateThreatCell(
                                scratch, eGrid, ei, hasWep, curIdx, static_cast<std::int32_t>(b),
                                [&](std::int32_t nd, std::int32_t nextIdx) {
                                    e0Buckets[static_cast<std::size_t>(nd)].push_back(nextIdx);
                                });
                        }
                    }
                }
            }
            else
            {
                e0Heap.clear();
                e0Heap.push_back({0, startIdx});
                while (!e0Heap.empty())
                {
                    std::pop_heap(e0Heap.begin(), e0Heap.end(), e0HeapCmp);
                    const auto [d, curIdx] = e0Heap.back();
                    e0Heap.pop_back();
                    if (d <= scratch.e0Dist[static_cast<std::size_t>(curIdx)])
                    {
                        visitImmediateThreatCell(
                            scratch, eGrid, ei, hasWep, curIdx, d,
                            [&](std::int32_t nd, std::int32_t nextIdx) {
                                e0Heap.push_back({nd, nextIdx});
                                std::push_heap(e0Heap.begin(), e0Heap.end(), e0HeapCmp);
                            });
                    }
                }
            }
            if (eu.canCapture && eu.captureRate > 0 && eu.movementPoints > 0 && !ownSiteIndices.empty())
            {
                const int eCanon = ctx.ensurePlayerUnitCanonGrid(*pEnemy->getOwner(), pEnemy->getUnitID());
                const auto & eFwd = ctx.getLiveFwd(eCanon, eu.tile);
                for (const int ownSi : ownSiteIndices)
                {
                    auto & oSite = dstInput.sites[static_cast<std::size_t>(ownSi)];
                    if (oSite.enemyCapperCanStepInE0[ei] == 0 &&
                        ctx.liveMoveTurnsBetween(eCanon, eu.tile, eu.movementPoints, oSite.tile, &eFwd) <= 2)
                    {
                        oSite.enemyCapperCanStepInE1[ei] = 1;
                    }
                }
            }
        }
    }

    std::int32_t claimLiveCappersSimultaneously(
        LiveBoardFactCache & ctx, std::int32_t horizon,
        const ProductionModelInput & modelInp,
        std::vector<ActiveLiveCapper> & cappers,
        std::vector<ProductionCapturableProperty> & props,
        const std::vector<std::uint8_t> * threatMask,
        const std::vector<std::int32_t> * propEnemyStrikeTurn,
        const std::vector<std::int32_t> * propEnemyCapperTurn,
        std::vector<std::uint8_t> * claimedAnyOut,
        std::span<const int> canonToLocal,
        bool allowSiteSurplusModel,
        bool forEnemy,
        MilliFunds selfIncome,
        MilliFunds oppIncome,
        std::optional<UnifiedProductionModel> * reusableStaticModelOut)
    {
        const MilliFunds selfFallbackFlow = selfIncome >= 0 ? selfIncome : modelInp.nextTurnIncome;
        const MilliFunds oppFallbackFlow = oppIncome >= 0 ? oppIncome : modelInp.nextTurnIncome;
        std::vector<std::uint8_t> reachableNonOwnSiteMask(modelInp.sites.size(), 0);
        bool hasCapturableSite = false;
        if (allowSiteSurplusModel && !cappers.empty() && horizon > 1)
        {
            for (std::size_t si = 0; si < modelInp.sites.size(); ++si)
            {
                const auto & s = modelInp.sites[si];
                if (s.owner == OwnerSign::Ours || s.buildableTemplateIndices.empty())
                    continue;
                const ProductionCapturableProperty * siteProp = nullptr;
                for (const auto & cp : props)
                {
                    if (!cp.blocked && cp.claimedTurn >= horizon && cp.owner != OwnerSign::Ours && cp.tile == s.tile)
                    {
                        siteProp = &cp;
                        break;
                    }
                }
                if (siteProp == nullptr)
                    continue;
                for (auto & c : cappers)
                {
                    if (c.canonGridId < 0 || c.curTurn >= horizon - 1)
                        continue;
                    if (c.fwd == nullptr)
                        c.fwd = &ctx.getLiveFwd(c.canonGridId, c.curTile);
                    if (ctx.lookupGridCost(*c.fwd, siteProp->tile) == std::numeric_limits<std::int32_t>::max())
                        continue;
                    const std::int32_t moveTurns =
                        ctx.liveMoveTurnsBetween(c.canonGridId, c.curTile, c.move, siteProp->tile, c.fwd);
                    if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    const std::int32_t minArrival = c.curTurn + std::max<std::int32_t>(1, moveTurns) - 1;
                    const std::int32_t minOwnTurn =
                        siteProp->singleTurnStepActivate ? minArrival : (minArrival + c.capTurns);
                    if (minOwnTurn < horizon - 1)
                    {
                        reachableNonOwnSiteMask[si] = 1;
                        hasCapturableSite = true;
                        break;
                    }
                }
            }
        }
        std::optional<UnifiedProductionModel> siteSurplusModel;
        if (hasCapturableSite)
        {
            ProductionModelInput probeInp = modelInp;
            probeInp.properties = props;
            probeInp.computeEnemySiteSurpluses = false;
            probeInp.enemyRolloutPreprojected = true;
            probeInp.computeOwnSiteSurpluses = true;
            auto probeFwd = canonToLocal.empty()
                ? std::vector<UnifiedProductionModel::PrecomputedForwardGrid>{}
                : ctx.collectPrecomputedForward(canonToLocal, false);
            siteSurplusModel.emplace(UnifiedProductionInternalAccess::buildModelWithSurplusOptions(
                std::move(probeInp), std::move(probeFwd),
                UnifiedProductionInternalAccess::SurplusPrecomputeOptions{
                    .skipUnthreatenedOwnSites = false,
                    .skipAllOwnSites = true,
                    .nonOwnSiteMask = reachableNonOwnSiteMask}));
            siteSurplusModel->clearStoredWorkPointer();
        }

        std::vector<std::uint8_t> localClaimed(cappers.size(), 0);
        std::vector<std::uint8_t> localBusy(cappers.size(), 0);
        for (std::size_t ci = 0; ci < cappers.size(); ++ci)
        {
            if (cappers[ci].busyInitial)
            {
                localClaimed[ci] = 1;
                localBusy[ci] = 1;
            }
        }
        for (;;)
        {
            int bestCap = -1;
            int bestProp = -1;
            MilliFunds bestVal = -1;
            std::int32_t bestOwnTurn = horizon;
            std::int32_t bestArrivalTurn = horizon;
            TilePoint bestTile{std::numeric_limits<std::int32_t>::max(), std::numeric_limits<std::int32_t>::max()};
            for (int ci = 0; ci < static_cast<int>(cappers.size()); ++ci)
            {
                auto & c = cappers[static_cast<std::size_t>(ci)];
                if (c.canonGridId < 0 || c.curTurn >= horizon - 1)
                    continue;
                if (c.fwd == nullptr)
                    c.fwd = &ctx.getLiveFwd(c.canonGridId, c.curTile);
                for (int p = 0; p < static_cast<int>(props.size()); ++p)
                {
                    const auto & cp = props[static_cast<std::size_t>(p)];
                    if (cp.blocked || cp.claimedTurn < horizon || cp.tile == c.curTile || cp.owner == OwnerSign::Ours)
                    {
                        continue;
                    }
                    if (ctx.lookupGridCost(*c.fwd, cp.tile) == std::numeric_limits<std::int32_t>::max())
                        continue;
                    const std::size_t cell = ctx.maskIdxOf(cp.tile);
                    const bool contested = threatMask != nullptr && cell < threatMask->size() && (*threatMask)[cell] != 0;
                    const std::int32_t clearTurns = (cp.owner == OwnerSign::Enemy || contested) ? 1 : 0;
                    const std::int32_t moveTurns = ctx.liveMoveTurnsBetween(c.canonGridId, c.curTile, c.move, cp.tile, c.fwd);
                    if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    const std::int32_t arrivalTurn = c.curTurn + std::max<std::int32_t>(1, moveTurns) - 1 + clearTurns;
                    if (cp.owner == OwnerSign::Neutral && propEnemyCapperTurn != nullptr &&
                        static_cast<std::size_t>(p) < propEnemyCapperTurn->size())
                    {
                        const std::int32_t eTurn = (*propEnemyCapperTurn)[static_cast<std::size_t>(p)];
                        if (cp.singleTurnStepActivate ? (eTurn <= arrivalTurn)
                                                      : (localClaimed[static_cast<std::size_t>(ci)] != 0 && eTurn < arrivalTurn))
                        {
                            continue;
                        }
                    }
                    const std::int32_t ownTurn = cp.singleTurnStepActivate ? arrivalTurn : (arrivalTurn + c.capTurns);
                    if (ownTurn >= horizon)
                        continue;
                    const MilliFunds val = propHorizonValue(
                        ctx, horizon, modelInp, cp, siteSurplusModel ? &(*siteSurplusModel) : nullptr,
                        selfFallbackFlow, oppFallbackFlow, ownTurn, forEnemy);
                    if (val > bestVal ||
                        (val == bestVal &&
                         (ownTurn < bestOwnTurn ||
                          (ownTurn == bestOwnTurn && std::tie(cp.tile.y, cp.tile.x) < std::tie(bestTile.y, bestTile.x)))))
                    {
                        bestVal = val;
                        bestOwnTurn = ownTurn;
                        bestArrivalTurn = arrivalTurn;
                        bestTile = cp.tile;
                        bestCap = ci;
                        bestProp = p;
                    }
                }
            }
            if (bestCap < 0 || bestProp < 0)
                break;
            const auto & chosenProp = props[static_cast<std::size_t>(bestProp)];
            auto & chosenCap = cappers[static_cast<std::size_t>(bestCap)];
            const std::size_t chosenCell = ctx.maskIdxOf(chosenProp.tile);
            const bool chosenContested =
                (threatMask != nullptr && chosenCell < threatMask->size() && (*threatMask)[chosenCell] != 0) ||
                (propEnemyStrikeTurn != nullptr && static_cast<std::size_t>(bestProp) < propEnemyStrikeTurn->size() &&
                 (*propEnemyStrikeTurn)[static_cast<std::size_t>(bestProp)] <= bestOwnTurn);
            props[static_cast<std::size_t>(bestProp)].claimedTurn = bestOwnTurn;
            chosenCap.curTile = chosenProp.tile;
            const std::int32_t nextFreeTurn = chosenProp.singleTurnStepActivate ? (bestArrivalTurn + 1) : bestOwnTurn;
            chosenCap.curTurn = (chosenProp.owner == OwnerSign::Enemy || chosenContested) ? horizon : nextFreeTurn;
            chosenCap.fwd = nullptr;
            if (localClaimed[static_cast<std::size_t>(bestCap)] == 0 && bestArrivalTurn <= WAVE0_PROJECTED_SPAWN_MOVE_TURN)
                localBusy[static_cast<std::size_t>(bestCap)] = 1;
            localClaimed[static_cast<std::size_t>(bestCap)] = 1;
        }
        if (reusableStaticModelOut != nullptr && siteSurplusModel.has_value())
            *reusableStaticModelOut = std::move(siteSurplusModel);
        if (claimedAnyOut != nullptr)
            *claimedAnyOut = std::move(localClaimed);
        return static_cast<std::int32_t>(std::count(localBusy.begin(), localBusy.end(), std::uint8_t{1}));
    }

    void runThreatAndTerritoryPassForSide(
        LiveBoardFactCache & ctx, SideUnitRoster & roster,
        std::span<const std::uint8_t> threatMask,
        std::size_t ownProdSiteCnt, std::size_t totalEnemyProdSiteCnt,
        const std::vector<MilliFunds> & ownFutureCombatCap,
        const std::vector<MilliFunds> & totalEnemyFutureCombatCap,
        MilliFunds liveSiloSwingOwn, MilliFunds liveSiloSwingEnemy,
        std::span<const LiveFriendlyPlan> friendlyOrder,
        std::span<const std::vector<PositiveEnemyTrade>> friendlyPositiveTrades,
        std::optional<UnifiedProductionModel> * reusableStaticModelOut)
    {
        auto & inp = roster.input;
        const std::int32_t horizon = inp.horizonTurns;
        const std::int32_t capPts = inp.capturePointsToCapture;

        // Build live guards and escorts symmetrically so ownProperties filtering runs even on combat-only maps.
        struct LiveGuardState
        {
            std::size_t ei{0};
            MilliFunds liveCap{0};
            int canonGridId{-1};
            const std::vector<std::int32_t> * fwd{nullptr};
        };
        std::vector<LiveGuardState> liveGuards;
        for (std::size_t ei = 0; ei < inp.enemies.size() && ei < roster.hostileLiveUnits.size(); ++ei)
        {
            const auto & eu = inp.enemies[ei];
            Unit * pEnemy = roster.hostileLiveUnits[ei];
            if (eu.isProjected || eu.spawnDelayTurns > 0 || eu.hp <= 0.0 ||
                pEnemy == nullptr || pEnemy->getOwner() == nullptr)
            {
                continue;
            }
            const MilliFunds liveCap = static_cast<MilliFunds>(std::llround(
                (static_cast<double>(eu.replacementCost) * eu.hp) / UNIFIED_PROD_FULL_HP));
            if (liveCap <= 0)
                continue;
            int cid = -1;
            const std::vector<std::int32_t> * fwd = nullptr;
            if (eu.movementPoints > 0 && pEnemy->hasWeapons())
            {
                cid = (eu.gridId >= 0 && static_cast<std::size_t>(eu.gridId) < roster.localToCanon.size())
                    ? roster.localToCanon[static_cast<std::size_t>(eu.gridId)]
                    : ctx.ensurePlayerUnitCanonGrid(*pEnemy->getOwner(), pEnemy->getUnitID());
                fwd = &ctx.getLiveFwd(cid, eu.tile);
            }
            liveGuards.push_back({ei, liveCap, cid, fwd});
        }

        std::vector<std::tuple<Unit *, KnownUnit, int, const std::vector<std::int32_t> *>> ownDefenders;
        struct LiveEscortState
        {
            Unit * unit{nullptr};
            KnownUnit known;
            MilliFunds cost{0};
            MilliFunds liveCap{0};
            int canonGridId{-1};
            const std::vector<std::int32_t> * fwd{nullptr};
        };
        std::vector<LiveEscortState> liveEscorts;
        for (std::size_t fi = 0; fi < roster.ownLiveUnits.size() && fi < roster.ownLiveUnitKis.size(); ++fi)
        {
            Unit * pFriendly = roster.ownLiveUnits[fi];
            const int ki = roster.ownLiveUnitKis[fi];
            if (pFriendly == nullptr || ki < 0 || static_cast<std::size_t>(ki) >= ctx.knowledge.units().size())
                continue;
            const auto & fKnown = ctx.knowledge.units()[static_cast<std::size_t>(ki)];
            if (!fKnown.hasWeapons || pFriendly->getHp() <= 0.0 || fKnown.capturePoints > 0 || fKnown.canCapture)
                continue;
            Player & fOwner = pFriendly->getOwner() != nullptr ? *pFriendly->getOwner() : roster.viewer;
            const MilliFunds fullCost = (static_cast<std::size_t>(ki) < ctx.liveUnitCostByKi.size() &&
                                         ctx.liveUnitCostByKi[static_cast<std::size_t>(ki)] >= 0)
                ? ctx.liveUnitCostByKi[static_cast<std::size_t>(ki)]
                : ctx.queryPlayerUnitCost(fOwner, fKnown.unitId, {fKnown.x, fKnown.y}, *pFriendly);
            const MilliFunds liveCap = static_cast<MilliFunds>(std::llround(
                (static_cast<double>(fullCost) * static_cast<double>(pFriendly->getHp())) / UNIFIED_PROD_FULL_HP));
            if (liveCap <= 0)
                continue;
            int cid = -1;
            const std::vector<std::int32_t> * fwd = nullptr;
            if (fKnown.movementPoints > 0)
            {
                cid = ctx.ensurePlayerUnitCanonGrid(fOwner, fKnown.unitId);
                fwd = &ctx.getLiveFwd(cid, {fKnown.x, fKnown.y});
            }
            liveEscorts.push_back({pFriendly, fKnown, fullCost, liveCap, cid, fwd});
            ownDefenders.emplace_back(pFriendly, fKnown, cid, fwd);
        }

        filterDefendedOwnPropertiesForSide(
            ctx, inp, roster.hostileLiveUnits, roster.localToCanon, ownDefenders, horizon);

        int capperCanonGridId = -1;
        for (const auto & tmpl : inp.templates)
        {
            if (tmpl.canCapture && tmpl.gridId >= 0 && static_cast<std::size_t>(tmpl.gridId) < roster.localToCanon.size())
            {
                capperCanonGridId = roster.localToCanon[static_cast<std::size_t>(tmpl.gridId)];
                break;
            }
        }
        if (capperCanonGridId < 0)
        {
            for (const int ki : roster.ownLiveUnitKis)
            {
                if (ki >= 0 && static_cast<std::size_t>(ki) < ctx.knowledge.units().size() &&
                    ctx.knowledge.units()[static_cast<std::size_t>(ki)].canCapture)
                {
                    capperCanonGridId = ctx.ensurePlayerUnitCanonGrid(
                        roster.viewer, ctx.knowledge.units()[static_cast<std::size_t>(ki)].unitId);
                    break;
                }
            }
        }

        std::vector<std::int32_t> propEnemyStrikeTurn(inp.properties.size(), UNIFIED_PROD_UNREACHABLE_TURNS);
        std::vector<std::int32_t> propEnemyCapperTurn(inp.properties.size(), UNIFIED_PROD_UNREACHABLE_TURNS);
        std::vector<std::int32_t> propOwnCapperTurn(inp.properties.size(), UNIFIED_PROD_UNREACHABLE_TURNS);

        if (!inp.properties.empty() && capperCanonGridId >= 0)
        {
            std::vector<LiveCapperAnchor> ownAnchors;
            std::vector<LiveCapperAnchor> alliedAnchors;
            std::vector<LiveCapperAnchor> enemyAnchors;
            std::int32_t defaultCapperMove = 0;
            for (const auto & tmpl : inp.templates)
            {
                if (tmpl.canCapture && tmpl.movementPoints > 0)
                    defaultCapperMove = std::max(defaultCapperMove, tmpl.movementPoints);
            }
            if (defaultCapperMove > 0)
            {
                for (const auto & s : inp.sites)
                {
                    std::vector<std::pair<int, std::int32_t>> seenGm;
                    for (const int ti : s.buildableTemplateIndices)
                    {
                        if (ti < 0 || static_cast<std::size_t>(ti) >= inp.templates.size())
                            continue;
                        const auto & ct = inp.templates[static_cast<std::size_t>(ti)];
                        if (!ct.canCapture || ct.movementPoints <= 0)
                            continue;
                        const int cid = (ct.gridId >= 0 && static_cast<std::size_t>(ct.gridId) < roster.localToCanon.size() &&
                                         roster.localToCanon[static_cast<std::size_t>(ct.gridId)] >= 0)
                            ? roster.localToCanon[static_cast<std::size_t>(ct.gridId)]
                            : capperCanonGridId;
                        const std::pair<int, std::int32_t> gm{cid, ct.movementPoints};
                        if (std::ranges::find(seenGm, gm) != seenGm.end())
                            continue;
                        seenGm.push_back(gm);
                        const std::int32_t ctCapRate = std::max<std::int32_t>(
                            1, ct.captureRate > 0 ? ct.captureRate : UNIT_HP_STEPS);
                        const std::int32_t ctCapTurns = std::max<std::int32_t>(1, (capPts + ctCapRate - 1) / ctCapRate);
                        if (s.owner == OwnerSign::Ours)
                            ownAnchors.push_back({s.tile, 1, ct.movementPoints, cid, ctCapTurns});
                        else if (s.owner == OwnerSign::Enemy)
                            enemyAnchors.push_back({s.tile, 1, ct.movementPoints, cid, ctCapTurns});
                    }
                }
                const std::int32_t defaultCapTurns = std::max<std::int32_t>(
                    1, (capPts + UNIT_HP_STEPS - 1) / UNIT_HP_STEPS);
                for (const auto & prop : ctx.properties)
                {
                    if (!prop.canProduce || !prop.canProduceCapper)
                        continue;
                    Player * pO = (prop.ownerId >= 0 && prop.ownerId < ctx.map.getPlayerCount())
                        ? ctx.map.getPlayer(prop.ownerId) : nullptr;
                    if (pO != nullptr && pO != &roster.viewer && !roster.viewer.isEnemy(pO))
                        alliedAnchors.push_back({{prop.x, prop.y}, 1, defaultCapperMove, capperCanonGridId, defaultCapTurns});
                }
            }
            for (std::size_t fi = 0; fi < roster.ownLiveUnits.size() && fi < roster.ownLiveUnitKis.size(); ++fi)
            {
                const int ki = roster.ownLiveUnitKis[fi];
                Unit * pU = roster.ownLiveUnits[fi];
                if (ki < 0 || static_cast<std::size_t>(ki) >= ctx.knowledge.units().size())
                    continue;
                const auto & known = ctx.knowledge.units()[static_cast<std::size_t>(ki)];
                if (!known.canCapture || known.movementPoints <= 0)
                    continue;
                int cid = capperCanonGridId;
                if (pU != nullptr && pU->getOwner() != nullptr)
                {
                    const int uCid = ctx.ensurePlayerUnitCanonGrid(*pU->getOwner(), pU->getUnitID());
                    if (uCid >= 0)
                        cid = uCid;
                }
                const std::int32_t kRate = std::max<std::int32_t>(
                    1, known.captureRate > 0 ? known.captureRate : UNIT_HP_STEPS);
                const std::int32_t kCapTurns = std::max<std::int32_t>(1, (capPts + kRate - 1) / kRate);
                if (known.ownerId == roster.viewer.getPlayerID())
                {
                    std::int32_t delay = known.hasMoved ? 1 : 0;
                    if (known.capturePoints > 0 && known.captureRate > 0)
                    {
                        delay += std::max<std::int32_t>(
                            1, (capPts - known.capturePoints + known.captureRate - 1) / known.captureRate);
                    }
                    ownAnchors.push_back({{known.x, known.y}, delay, known.movementPoints, cid, kCapTurns});
                }
                else
                {
                    alliedAnchors.push_back({{known.x, known.y}, 1, known.movementPoints, cid, kCapTurns});
                }
            }
            for (std::size_t ei = 0; ei < inp.enemies.size() && ei < roster.hostileLiveUnits.size(); ++ei)
            {
                const auto & eu = inp.enemies[ei];
                Unit * pEu = roster.hostileLiveUnits[ei];
                if (eu.isProjected || eu.hp <= 0.0 || !eu.canCapture || eu.movementPoints <= 0 ||
                    pEu == nullptr || pEu->getOwner() == nullptr)
                {
                    continue;
                }
                const int cid = (eu.gridId >= 0 && static_cast<std::size_t>(eu.gridId) < roster.localToCanon.size())
                    ? roster.localToCanon[static_cast<std::size_t>(eu.gridId)]
                    : ctx.ensurePlayerUnitCanonGrid(*pEu->getOwner(), pEu->getUnitID());
                const std::int32_t eRate = std::max<std::int32_t>(
                    1, eu.captureRate > 0 ? eu.captureRate : UNIT_HP_STEPS);
                const std::int32_t eCapTurns = std::max<std::int32_t>(1, (capPts + eRate - 1) / eRate);
                std::int32_t delay = 1;
                if (eu.knowledgeUnitIndex >= 0 && static_cast<std::size_t>(eu.knowledgeUnitIndex) < ctx.knowledge.units().size())
                {
                    const auto & ek = ctx.knowledge.units()[static_cast<std::size_t>(eu.knowledgeUnitIndex)];
                    if (ek.capturePoints > 0 && eu.captureRate > 0)
                    {
                        delay += std::max<std::int32_t>(
                            1, (capPts - ek.capturePoints + eu.captureRate - 1) / eu.captureRate);
                    }
                }
                enemyAnchors.push_back({eu.tile, delay, eu.movementPoints, cid, eCapTurns});
            }

            std::vector<LiveFerrySource> ferrySources;
            bool ferrySourcesBuilt = false;
            std::vector<std::int32_t> propOwnFerryArrive(inp.properties.size(), UNIFIED_PROD_UNREACHABLE_TURNS);
            for (std::size_t pi = 0; pi < inp.properties.size(); ++pi)
            {
                auto & cp = inp.properties[pi];
                if (cp.owner != OwnerSign::Neutral)
                    continue;
                const std::int32_t minOwn = ownAnchors.empty()
                    ? UNIFIED_PROD_UNREACHABLE_TURNS
                    : minAnchorTurns(ctx, ownAnchors, capperCanonGridId, cp.tile);
                std::int32_t minOwnEff = minOwn;
                const std::int32_t minEnemy = enemyAnchors.empty()
                    ? UNIFIED_PROD_UNREACHABLE_TURNS
                    : minAnchorTurns(ctx, enemyAnchors, capperCanonGridId, cp.tile);
                const std::int32_t minAlly = alliedAnchors.empty()
                    ? UNIFIED_PROD_UNREACHABLE_TURNS
                    : minAnchorTurns(ctx, alliedAnchors, capperCanonGridId, cp.tile);
                const auto losesRace = [&](std::int32_t otherT, std::int32_t ownT) {
                    return cp.singleTurnStepActivate ? (otherT <= ownT) : (otherT + 1 < ownT);
                };
                if (!enemyAnchors.empty())
                {
                    cp.enemyCapperTurn = minEnemy;
                    propEnemyCapperTurn[pi] = minEnemy;
                    if (!ownAnchors.empty() && minEnemy < UNIFIED_PROD_UNREACHABLE_TURNS && losesRace(minEnemy, minOwnEff))
                    {
                        if (!inp.friendlyTransports.empty())
                        {
                            if (!ferrySourcesBuilt)
                            {
                                buildLiveFerrySources(ctx, inp, roster.localToCanon, ownAnchors, ferrySources);
                                ferrySourcesBuilt = true;
                            }
                            propOwnFerryArrive[pi] = minOwnFerryTurns(ctx, inp, ferrySources, cp.tile);
                            minOwnEff = std::min(minOwnEff, propOwnFerryArrive[pi]);
                        }
                        if (losesRace(minEnemy, minOwnEff))
                            cp.blocked = true;
                    }
                }
                if (!ownAnchors.empty() && !cp.blocked && !alliedAnchors.empty())
                {
                    if (minAlly < UNIFIED_PROD_UNREACHABLE_TURNS && losesRace(minAlly, minOwnEff))
                    {
                        if (!inp.friendlyTransports.empty() && propOwnFerryArrive[pi] >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        {
                            if (!ferrySourcesBuilt)
                            {
                                buildLiveFerrySources(ctx, inp, roster.localToCanon, ownAnchors, ferrySources);
                                ferrySourcesBuilt = true;
                            }
                            propOwnFerryArrive[pi] = minOwnFerryTurns(ctx, inp, ferrySources, cp.tile);
                            minOwnEff = std::min(minOwnEff, propOwnFerryArrive[pi]);
                        }
                        if (losesRace(minAlly, minOwnEff))
                            cp.blocked = true;
                    }
                }
                if (cp.singleTurnStepActivate && !ownAnchors.empty())
                {
                    if (!inp.friendlyTransports.empty() && minOwnEff >= horizon &&
                        propOwnFerryArrive[pi] >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    {
                        if (!ferrySourcesBuilt)
                        {
                            buildLiveFerrySources(ctx, inp, roster.localToCanon, ownAnchors, ferrySources);
                            ferrySourcesBuilt = true;
                        }
                        propOwnFerryArrive[pi] = minOwnFerryTurns(ctx, inp, ferrySources, cp.tile);
                        minOwnEff = std::min(minOwnEff, propOwnFerryArrive[pi]);
                    }
                    if (liveSiloSwingOwn > 0 || liveSiloSwingEnemy > 0 ||
                        !ownFutureCombatCap.empty() || !totalEnemyFutureCombatCap.empty())
                    {
                        cp.oneShotStrategicSwing = computeProjectedSiloSwing(
                            ownFutureCombatCap, totalEnemyFutureCombatCap,
                            roster.ownLiveUnits.size(), roster.hostileLiveUnits.size(),
                            ownProdSiteCnt, totalEnemyProdSiteCnt,
                            minOwnEff, cp.enemyCapperTurn, horizon,
                            liveSiloSwingOwn, liveSiloSwingEnemy, ctx.siloRules, ctx.liveMapCells);
                    }
                    if (minOwnEff >= horizon)
                        cp.blocked = true;
                }
                const std::int32_t minFriendlyEff = std::min(minOwnEff, minAlly);
                propOwnCapperTurn[pi] = minFriendlyEff;
                cp.hasEnemyBlocked = true;
                cp.enemyBlocked = (minFriendlyEff < UNIFIED_PROD_UNREACHABLE_TURNS && losesRace(minFriendlyEff, minEnemy)) ||
                    (cp.singleTurnStepActivate && minEnemy >= horizon);
            }

            const std::size_t propCount = inp.properties.size();
            std::vector<std::int32_t> guardStrikeCache(liveGuards.size() * propCount, -1);
            auto getGuardStrikeTurn = [&](std::size_t gi, std::size_t pi) -> std::int32_t {
                std::int32_t & cached = guardStrikeCache[gi * propCount + pi];
                if (cached >= 0)
                    return cached;
                const auto & eu = inp.enemies[liveGuards[gi].ei];
                cached = ctx.minTurnsToStrikeTile(
                    liveGuards[gi].fwd, eu.tile, eu.movementPoints, eu.canMoveAndFire,
                    eu.minRange, eu.maxRange, inp.properties[pi].tile);
                return cached;
            };

            if (!liveGuards.empty() && !ownAnchors.empty())
            {
                std::vector<GuardTimeline> guardState(liveGuards.size());
                for (std::size_t gi = 0; gi < liveGuards.size(); ++gi)
                    guardState[gi] = {inp.enemies[liveGuards[gi].ei].tile, 0, liveGuards[gi].fwd};
                std::vector<GuardTimeline> escortState(liveEscorts.size());
                for (std::size_t esi = 0; esi < liveEscorts.size(); ++esi)
                    escortState[esi] = {{liveEscorts[esi].known.x, liveEscorts[esi].known.y},
                                        liveEscorts[esi].known.hasMoved ? 1 : 0, liveEscorts[esi].fwd};

                struct ContestedPropCand
                {
                    std::size_t pi{0};
                    std::int32_t capArrive{UNIFIED_PROD_UNREACHABLE_TURNS};
                    std::int32_t capFinish{0};
                    bool hasDirectGarrison{false};
                    bool isHq{false};
                    bool isProdSite{false};
                    MilliFunds stake{0};
                };
                std::vector<ContestedPropCand> propOrder;
                propOrder.reserve(propCount);
                for (std::size_t pi = 0; pi < propCount; ++pi)
                {
                    auto & cp = inp.properties[pi];
                    if (cp.blocked || (cp.owner != OwnerSign::Enemy && cp.owner != OwnerSign::Neutral))
                        continue;
                    bool midCap = false;
                    for (std::size_t fi = 0; fi < roster.ownLiveUnitKis.size(); ++fi)
                    {
                        const auto & fk = ctx.knowledge.units()[static_cast<std::size_t>(roster.ownLiveUnitKis[fi])];
                        if (fk.capturePoints > 0 && fk.x == cp.tile.x && fk.y == cp.tile.y)
                        {
                            midCap = true;
                            break;
                        }
                    }
                    if (midCap)
                        continue;
                    std::int32_t capArrive = propOwnFerryArrive[pi];
                    std::int32_t bestCapTurns = std::max<std::int32_t>(
                        1, (capPts + UNIT_HP_STEPS - 1) / UNIT_HP_STEPS);
                    for (const auto & a : ownAnchors)
                    {
                        const int gridCid = a.canonGridId >= 0 ? a.canonGridId : capperCanonGridId;
                        const std::int32_t mt = ctx.liveMoveTurnsBetween(
                            gridCid, a.tile, std::max<std::int32_t>(1, a.movePts), cp.tile);
                        if (mt >= UNIFIED_PROD_UNREACHABLE_TURNS)
                            continue;
                        const std::int32_t arr = a.delayTurns + mt;
                        const std::int32_t aCapT = cp.singleTurnStepActivate ? 1 : std::max<std::int32_t>(1, a.capTurns);
                        if (arr + aCapT < capArrive + bestCapTurns ||
                            (arr + aCapT == capArrive + bestCapTurns && arr < capArrive))
                        {
                            capArrive = arr;
                            bestCapTurns = aCapT;
                        }
                    }
                    if (capArrive >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    {
                        if (cp.owner != OwnerSign::Neutral)
                            cp.blocked = true;
                        continue;
                    }
                    const std::int32_t effCapSteps = cp.singleTurnStepActivate ? 0 : std::max<std::int32_t>(0, bestCapTurns - 1);
                    const std::int32_t capFinish = std::min<std::int32_t>(horizon, std::max<std::int32_t>(1, capArrive) + effCapSteps);
                    const bool hasGarrison = std::ranges::any_of(liveGuards, [&](const LiveGuardState & g) {
                        return inp.enemies[g.ei].tile == cp.tile;
                    });
                    const MilliFunds lostEnemy = cp.enemyLostIncome >= 0 ? cp.enemyLostIncome : cp.income;
                    const MilliFunds swing = cp.owner == OwnerSign::Enemy ? (cp.income + lostEnemy) : cp.income;
                    const std::int32_t remTurns = std::max<std::int32_t>(0, horizon - capFinish);
                    const std::int32_t denomH = std::max<std::int32_t>(1, horizon);
                    const MilliFunds stake = scalePaybackToRelevanceHorizon(swing * remTurns, horizon) +
                        ((cp.hqEliminationValue + cp.oneShotStrategicSwing) * static_cast<MilliFunds>(remTurns)) / denomH;
                    const bool isProdSite = std::ranges::any_of(inp.sites, [&](const UnifiedProductionSite & s) {
                        return s.tile == cp.tile && !s.buildableTemplateIndices.empty();
                    });
                    propOrder.push_back({pi, capArrive, capFinish, hasGarrison, cp.hqEliminationValue > 0, isProdSite, stake});
                }
                std::stable_sort(propOrder.begin(), propOrder.end(), [](const ContestedPropCand & a, const ContestedPropCand & b) {
                    return std::tuple{a.hasDirectGarrison, a.isHq, a.isProdSite, a.stake, -a.capFinish, -static_cast<int>(a.pi)} >
                           std::tuple{b.hasDirectGarrison, b.isHq, b.isProdSite, b.stake, -b.capFinish, -static_cast<int>(b.pi)};
                });

                struct ReachableUnit
                {
                    std::size_t idx{0};
                    MilliFunds liveCap{0};
                    std::int32_t arriveTurn{0};
                };
                struct EscortGuardExchange
                {
                    bool evaluated{false};
                    bool positive{false};
                    double dealtToGuardHp{0.0};
                    double retToEscortHp{0.0};
                    double netTrade{0.0};
                };
                const std::size_t escortCount = liveEscorts.size();
                const std::size_t guardCount = liveGuards.size();
                std::vector<ProductionUnitTemplate> escortTemplates(escortCount);
                for (std::size_t esi = 0; esi < escortCount; ++esi)
                {
                    const auto & esc = liveEscorts[esi];
                    const std::int32_t fMinR = std::max<std::int32_t>(1, esc.known.minRange);
                    const std::int32_t fMaxR = std::max(fMinR, esc.known.maxRange);
                    Player & fOwner = esc.unit->getOwner() != nullptr ? *esc.unit->getOwner() : roster.viewer;
                    auto & fTmpl = escortTemplates[esi];
                    fTmpl.cost = esc.cost;
                    fTmpl.minRange = fMinR;
                    fTmpl.maxRange = fMaxR;
                    fTmpl.canMoveAndFire = esc.known.canMoveAndFire;
                    fTmpl.canCounterOnRangeAttacks = ctx.queryCanCounterOnRangeAttacks(fOwner, *esc.unit);
                    fTmpl.bypassesGroundDefense = !esc.unit->useTerrainDefense();
                    fTmpl.defenseBonusPct = ctx.effectiveUnitDefenseBonusNoTerrain(
                        *esc.unit, {esc.known.x, esc.known.y}, inp.terrainDefensePerStarPct, inp.hpDefenseReduction);
                    fTmpl.hasWeapons = true;
                }
                // Cache (escort, guard) weapon exchange per escort tile to avoid O(P*E*G) oracle/JS queries.
                std::vector<EscortGuardExchange> escortExchangeCache(escortCount * guardCount);
                std::vector<TilePoint> cachedEscortTile(escortCount, INVALID_TILE);

                std::vector<ReachableUnit> candGuards;
                std::vector<ReachableUnit> candEscorts;
                for (const auto & pc : propOrder)
                {
                    auto & cp = inp.properties[pc.pi];
                    candGuards.clear();
                    for (std::size_t gi = 0; gi < guardCount; ++gi)
                    {
                        const auto & g = liveGuards[gi];
                        const auto & eu = inp.enemies[g.ei];
                        const auto & gtl = guardState[gi];
                        if (gtl.curTurn > pc.capFinish)
                            continue;
                        const std::int32_t tGuard = (gtl.curTurn == 0)
                            ? getGuardStrikeTurn(gi, pc.pi)
                            : ctx.minTurnsToStrikeTile(gtl.curFwd, gtl.curTile, eu.movementPoints, eu.canMoveAndFire,
                                                       eu.minRange, eu.maxRange, cp.tile);
                        if (tGuard < UNIFIED_PROD_UNREACHABLE_TURNS && gtl.curTurn + tGuard <= pc.capFinish)
                        {
                            candGuards.push_back({gi, g.liveCap, gtl.curTurn + tGuard});
                        }
                    }
                    if (candGuards.empty())
                        continue;

                    candEscorts.clear();
                    for (std::size_t esi = 0; esi < escortCount; ++esi)
                    {
                        const auto & esc = liveEscorts[esi];
                        const auto & etl = escortState[esi];
                        if (etl.curTurn > pc.capFinish)
                            continue;
                        const auto & fTmpl = escortTemplates[esi];
                        const std::int32_t tEscort = ctx.minTurnsToStrikeTile(
                            etl.curFwd, etl.curTile, esc.known.movementPoints, esc.known.canMoveAndFire,
                            fTmpl.minRange, fTmpl.maxRange, cp.tile);
                        if (tEscort >= UNIFIED_PROD_UNREACHABLE_TURNS || etl.curTurn + tEscort > pc.capFinish)
                            continue;
                        const std::size_t rowOff = esi * guardCount;
                        if (cachedEscortTile[esi] != etl.curTile)
                        {
                            std::fill(escortExchangeCache.begin() + static_cast<std::ptrdiff_t>(rowOff),
                                      escortExchangeCache.begin() + static_cast<std::ptrdiff_t>(rowOff + guardCount),
                                      EscortGuardExchange{});
                            cachedEscortTile[esi] = etl.curTile;
                        }
                        Player & fOwner = esc.unit->getOwner() != nullptr ? *esc.unit->getOwner() : roster.viewer;
                        bool canHurtAnyGuard = false;
                        for (const auto & rg : candGuards)
                        {
                            auto & slot = escortExchangeCache[rowOff + rg.idx];
                            if (!slot.evaluated)
                            {
                                slot.evaluated = true;
                                const std::size_t ei = liveGuards[rg.idx].ei;
                                Unit * pGuard = roster.hostileLiveUnits[ei];
                                const auto & geu = inp.enemies[ei];
                                const double rawDmg = ctx.oracle.baseDamageWithAmmo(
                                    *esc.unit, *pGuard, fTmpl.minRange, fTmpl.minRange, fTmpl.maxRange);
                                if (rawDmg > 0.0)
                                {
                                    const QPoint gPt = geu.tile == INVALID_TILE ? QPoint(0, 0) : QPoint(geu.tile.x, geu.tile.y);
                                    const double eHp = std::max(0.0, static_cast<double>(esc.unit->getHp()));
                                    const double bAtkFull = rawDmg * ctx.queryAttackOffenseScale(
                                        fOwner, *esc.unit, {etl.curTile.x, etl.curTile.y}, pGuard->getOwner(), pGuard, gPt, false, false, false);
                                    const double bDmg = bAtkFull * (eHp / UNIFIED_PROD_FULL_HP);
                                    const double rawR = canCounterAtDist(fTmpl.minRange, geu.minRange, geu.maxRange, geu.canCounterOnRangeAttacks)
                                        ? std::max(0.0, ctx.oracle.baseDamageWithAmmo(*pGuard, *esc.unit, fTmpl.minRange, geu.minRange, geu.maxRange))
                                        : 0.0;
                                    const double rDmg = rawR > 0.0
                                        ? rawR * ctx.queryAttackOffenseScale(*pGuard->getOwner(), *pGuard, QPoint(geu.tile.x, geu.tile.y), &fOwner, esc.unit, {etl.curTile.x, etl.curTile.y}, true, false, false)
                                        : 0.0;
                                    const double netTrade = UnifiedProductionModel::firstStrikeNetTrade(
                                        fTmpl, geu, bDmg, rDmg, fTmpl.minRange,
                                        inp.useAdvanceWars4DamageFormula, inp.terrainDefensePerStarPct, inp.hpDefenseReduction);
                                    if (netTrade > 0.0)
                                    {
                                        slot.positive = true;
                                        slot.netTrade = netTrade;
                                        const auto [dealtG, retEsc] = computeLiveFirstStrikeHp(
                                            inp, bAtkFull, rDmg, eHp, fTmpl.defenseBonusPct,
                                            fTmpl.bypassesGroundDefense, geu, geu.hp);
                                        slot.dealtToGuardHp = dealtG;
                                        slot.retToEscortHp = retEsc;
                                    }
                                }
                            }
                            if (slot.positive)
                                canHurtAnyGuard = true;
                        }
                        if (canHurtAnyGuard)
                            candEscorts.push_back({esi, esc.liveCap, etl.curTurn + tEscort});
                    }
                    std::stable_sort(candGuards.begin(), candGuards.end(), [](const ReachableUnit & a, const ReachableUnit & b) {
                        return std::tie(a.arriveTurn, b.liveCap) < std::tie(b.arriveTurn, a.liveCap);
                    });
                    std::stable_sort(candEscorts.begin(), candEscorts.end(), [](const ReachableUnit & a, const ReachableUnit & b) {
                        return std::tie(a.arriveTurn, b.liveCap) < std::tie(b.arriveTurn, a.liveCap);
                    });
                    // Simulate weapon-exchange clearance between reachable escorts and guards instead of raw capital comparison.
                    std::vector<double> remGuardHp(candGuards.size(), 0.0);
                    for (std::size_t k = 0; k < candGuards.size(); ++k)
                        remGuardHp[k] = inp.enemies[liveGuards[candGuards[k].idx].ei].hp;
                    std::vector<std::uint8_t> escortCommitted(candEscorts.size(), 0);
                    for (std::size_t ek = 0; ek < candEscorts.size(); ++ek)
                    {
                        const auto & re = candEscorts[ek];
                        const std::size_t rowOff = re.idx * guardCount;
                        double remEscHp = std::max(0.0, static_cast<double>(liveEscorts[re.idx].unit->getHp()));
                        const double startEscHp = std::max(MIN_THREAT_HP_NORM, remEscHp);
                        std::int32_t shotsLeft = std::max<std::int32_t>(1, pc.capFinish - re.arriveTurn + 1);
                        while (shotsLeft > 0 && remEscHp > 0.0)
                        {
                            int bestGk = -1;
                            double bestScore = 0.0;
                            for (std::size_t gk = 0; gk < candGuards.size(); ++gk)
                            {
                                if (remGuardHp[gk] <= 0.0)
                                    continue;
                                const auto & ex = escortExchangeCache[rowOff + candGuards[gk].idx];
                                if (!ex.positive || ex.dealtToGuardHp <= 0.0)
                                    continue;
                                if (ex.netTrade > bestScore)
                                {
                                    bestScore = ex.netTrade;
                                    bestGk = static_cast<int>(gk);
                                }
                            }
                            if (bestGk < 0)
                                break;
                            const auto & ex = escortExchangeCache[rowOff + candGuards[static_cast<std::size_t>(bestGk)].idx];
                            const double hpScale = remEscHp / startEscHp;
                            const double dealt = std::min(remGuardHp[static_cast<std::size_t>(bestGk)], ex.dealtToGuardHp * hpScale);
                            remGuardHp[static_cast<std::size_t>(bestGk)] = std::max(0.0, remGuardHp[static_cast<std::size_t>(bestGk)] - dealt);
                            remEscHp = std::max(0.0, remEscHp - ex.retToEscortHp);
                            escortCommitted[ek] = 1;
                            --shotsLeft;
                        }
                    }
                    const bool anyGuardSurvives = std::ranges::any_of(remGuardHp, [](double hp) { return hp > 0.0; });
                    if (anyGuardSurvives)
                    {
                        cp.blocked = true;
                        for (std::size_t gk = 0; gk < candGuards.size(); ++gk)
                        {
                            if (remGuardHp[gk] <= 0.0)
                                continue;
                            const auto & rg = candGuards[gk];
                            const auto & g = liveGuards[rg.idx];
                            const auto & eu = inp.enemies[g.ei];
                            advanceGuardEscortTimeline(ctx, guardState[rg.idx], g.canonGridId, eu.movementPoints, cp.tile,
                                                       eu.minRange, eu.maxRange, rg.arriveTurn, pc.capArrive);
                        }
                    }
                    else
                    {
                        for (std::size_t ek = 0; ek < candEscorts.size(); ++ek)
                        {
                            if (escortCommitted[ek] == 0)
                                continue;
                            const auto & re = candEscorts[ek];
                            const auto & esc = liveEscorts[re.idx];
                            advanceGuardEscortTimeline(ctx, escortState[re.idx], esc.canonGridId, esc.known.movementPoints, cp.tile,
                                                       std::max<std::int32_t>(1, esc.known.minRange),
                                                       std::max<std::int32_t>(1, esc.known.maxRange),
                                                       re.arriveTurn, pc.capArrive);
                        }
                        for (const auto & rg : candGuards)
                        {
                            const auto & g = liveGuards[rg.idx];
                            const auto & eu = inp.enemies[g.ei];
                            advanceGuardEscortTimeline(ctx, guardState[rg.idx], g.canonGridId, eu.movementPoints, cp.tile,
                                                       eu.minRange, eu.maxRange, rg.arriveTurn, pc.capArrive);
                        }
                    }
                }
            }

            std::vector<std::pair<std::size_t, const std::vector<std::int32_t> *>> projectedStrikers;
            for (std::size_t ei = 0; ei < inp.enemies.size(); ++ei)
            {
                const auto & eu = inp.enemies[ei];
                if (!eu.isProjected || eu.spawnDelayTurns >= horizon || eu.hp <= 0.0)
                    continue;
                Unit * pEnemy = ei < roster.hostileLiveUnits.size() ? roster.hostileLiveUnits[ei] : nullptr;
                const bool hasWep = pEnemy != nullptr
                    ? pEnemy->hasWeapons()
                    : (eu.templateIndex >= 0 && static_cast<std::size_t>(eu.templateIndex) < inp.templates.size() &&
                       inp.templates[static_cast<std::size_t>(eu.templateIndex)].hasWeapons);
                if (!hasWep)
                    continue;
                const std::vector<std::int32_t> * fwd = nullptr;
                if (eu.movementPoints > 0)
                {
                    int cid = -1;
                    if (eu.gridId >= 0 && static_cast<std::size_t>(eu.gridId) < roster.localToCanon.size())
                        cid = roster.localToCanon[static_cast<std::size_t>(eu.gridId)];
                    else if (pEnemy != nullptr && pEnemy->getOwner() != nullptr)
                        cid = ctx.ensurePlayerUnitCanonGrid(*pEnemy->getOwner(), pEnemy->getUnitID());
                    if (cid >= 0)
                        fwd = &ctx.getLiveFwd(cid, eu.tile);
                }
                projectedStrikers.emplace_back(ei, fwd);
            }
            for (std::size_t pi = 0; pi < propCount; ++pi)
            {
                const auto & cp = inp.properties[pi];
                if (propEnemyCapperTurn[pi] >= UNIFIED_PROD_UNREACHABLE_TURNS && !enemyAnchors.empty())
                    propEnemyCapperTurn[pi] = minAnchorTurns(ctx, enemyAnchors, capperCanonGridId, cp.tile);
                std::int32_t bestStrike = UNIFIED_PROD_UNREACHABLE_TURNS;
                for (std::size_t gi = 0; gi < liveGuards.size(); ++gi)
                {
                    const auto & g = liveGuards[gi];
                    const auto & eu = inp.enemies[g.ei];
                    Unit * pEnemy = roster.hostileLiveUnits[g.ei];
                    if (pEnemy == nullptr || !pEnemy->hasWeapons())
                        continue;
                    if (eu.tile == cp.tile)
                    {
                        bestStrike = 0;
                        break;
                    }
                    bestStrike = std::min(bestStrike, getGuardStrikeTurn(gi, pi));
                }
                for (const auto & [ei, fwd] : projectedStrikers)
                {
                    const auto & eu = inp.enemies[ei];
                    const std::int32_t st = ctx.minTurnsToStrikeTile(
                        fwd, eu.tile, eu.movementPoints, eu.canMoveAndFire, eu.minRange, eu.maxRange, cp.tile);
                    if (st < UNIFIED_PROD_UNREACHABLE_TURNS)
                        bestStrike = std::min(bestStrike, eu.spawnDelayTurns + 1 + st);
                }
                propEnemyStrikeTurn[pi] = bestStrike;
            }
        }

        (void)threatMask;
        std::vector<ActiveLiveCapper> ownLiveCappers;
        std::vector<int> ownLiveCapperKis;
        for (std::size_t fi = 0; fi < roster.ownLiveUnits.size() && fi < roster.ownLiveUnitKis.size(); ++fi)
        {
            const int ki = roster.ownLiveUnitKis[fi];
            Unit * pU = roster.ownLiveUnits[fi];
            if (ki < 0 || static_cast<std::size_t>(ki) >= ctx.knowledge.units().size() ||
                pU == nullptr || pU->getOwner() != &roster.viewer)
            {
                continue;
            }
            const auto & known = ctx.knowledge.units()[static_cast<std::size_t>(ki)];
            if (!known.canCapture || known.captureRate <= 0 || known.movementPoints <= 0)
                continue;
            const int capTurns = (capPts + known.captureRate - 1) / known.captureRate;
            TilePoint curTile{known.x, known.y};
            std::int32_t curTurn = known.hasMoved ? 1 : 0;
            if (known.capturePoints > 0)
            {
                for (auto & cp : inp.properties)
                {
                    if (cp.tile == curTile)
                    {
                        const int remCap = std::max<int>(
                            1, (capPts - known.capturePoints + known.captureRate - 1) / known.captureRate);
                        const std::int32_t finishTurn = curTurn + remCap - 1;
                        cp.claimedTurn = std::min<std::int32_t>(cp.claimedTurn, finishTurn);
                        curTurn = finishTurn + 1;
                        break;
                    }
                }
            }
            if (known.hpRounded >= 1 && curTurn < horizon - 1)
            {
                const int passIdx = static_cast<std::size_t>(ki) < roster.kiToPassengerIdx.size()
                    ? roster.kiToPassengerIdx[static_cast<std::size_t>(ki)] : -1;
                ownLiveCapperKis.push_back(ki);
                ownLiveCappers.push_back(ActiveLiveCapper{
                    .curTile = curTile,
                    .curTurn = curTurn,
                    .move = std::max<int>(1, known.movementPoints),
                    .capTurns = capTurns,
                    .canonGridId = ctx.ensurePlayerUnitCanonGrid(roster.viewer, known.unitId),
                    .fwd = nullptr,
                    .busyInitial = (known.capturePoints > 0),
                    .passengerIdx = passIdx,
                });
            }
        }
        MilliFunds totalHostileIncome = 0;
        const qint32 pCnt = ctx.map.getPlayerCount();
        for (qint32 pi = 0; pi < pCnt; ++pi)
        {
            Player * pEn = ctx.map.getPlayer(pi);
            if (pEn != nullptr && !pEn->getIsDefeated() && roster.viewer.isEnemy(pEn))
                totalHostileIncome += ctx.ownerIncome(*pEn);
        }
        std::vector<std::uint8_t> ownClaimedOnFoot;
        const std::int32_t busyOwnCappers = claimLiveCappersSimultaneously(
            ctx, horizon, inp, ownLiveCappers, inp.properties, nullptr,
            &propEnemyStrikeTurn, &propEnemyCapperTurn, &ownClaimedOnFoot, roster.canonToLocal,
            true, false, inp.nextTurnIncome, totalHostileIncome, reusableStaticModelOut);

        // Conserved 1:1 sequential enemy capper claims so mirrored production never treats 2 cappers as claiming 30 cities.
        {
            std::vector<ProductionCapturableProperty> mirroredProps = inp.properties;
            for (auto & mp : mirroredProps)
            {
                if (mp.owner == OwnerSign::Ours)
                    mp.owner = OwnerSign::Enemy;
                else if (mp.owner == OwnerSign::Enemy)
                    mp.owner = OwnerSign::Ours;
                mp.blocked = mp.hasEnemyBlocked ? mp.enemyBlocked : false;
                mp.claimedTurn = horizon;
            }
            std::vector<ActiveLiveCapper> enemyLiveCappers;
            for (std::size_t ei = 0; ei < inp.enemies.size() && ei < roster.hostileLiveUnits.size(); ++ei)
            {
                const auto & eu = inp.enemies[ei];
                Unit * pEu = roster.hostileLiveUnits[ei];
                if (eu.isProjected || eu.hp <= 0.0 || pEu == nullptr || pEu->getOwner() == nullptr)
                    continue;
                if (!eu.canCapture || eu.movementPoints <= 0)
                    continue;
                const std::int32_t rate = std::max<std::int32_t>(1, eu.captureRate > 0 ? eu.captureRate : UNIT_HP_STEPS);
                const std::int32_t capTurns = std::max<std::int32_t>(1, (capPts + rate - 1) / rate);
                std::int32_t curTurn = 1;
                bool busyInitial = false;
                if (eu.knowledgeUnitIndex >= 0 &&
                    static_cast<std::size_t>(eu.knowledgeUnitIndex) < ctx.knowledge.units().size())
                {
                    const auto & ek = ctx.knowledge.units()[static_cast<std::size_t>(eu.knowledgeUnitIndex)];
                    if (ek.capturePoints > 0)
                    {
                        busyInitial = true;
                        const std::int32_t remTurns = std::max<std::int32_t>(1, (capPts - ek.capturePoints + rate - 1) / rate);
                        curTurn += remTurns;
                        for (auto & mp : mirroredProps)
                        {
                            if (mp.tile == eu.tile && mp.owner != OwnerSign::Ours)
                            {
                                mp.claimedTurn = std::min(mp.claimedTurn, curTurn);
                                break;
                            }
                        }
                    }
                }
                if (curTurn < horizon - 1)
                {
                    const int eCid = (eu.gridId >= 0 && static_cast<std::size_t>(eu.gridId) < roster.localToCanon.size())
                        ? roster.localToCanon[static_cast<std::size_t>(eu.gridId)]
                        : ctx.ensurePlayerUnitCanonGrid(*pEu->getOwner(), pEu->getUnitID());
                    enemyLiveCappers.push_back(ActiveLiveCapper{
                        .curTile = eu.tile,
                        .curTurn = curTurn,
                        .move = std::max<int>(1, eu.movementPoints),
                        .capTurns = capTurns,
                        .canonGridId = eCid,
                        .fwd = nullptr,
                        .busyInitial = busyInitial,
                        .passengerIdx = NO_UNIT,
                    });
                }
            }
            claimLiveCappersSimultaneously(
                ctx, horizon, inp, enemyLiveCappers, mirroredProps, nullptr,
                nullptr, &propOwnCapperTurn, nullptr, roster.canonToLocal,
                false, true, totalHostileIncome, inp.nextTurnIncome);
            for (std::size_t pi = 0; pi < inp.properties.size() && pi < mirroredProps.size(); ++pi)
            {
                inp.properties[pi].enemySequentialClaimedTurn = mirroredProps[pi].claimedTurn;
                inp.properties[pi].hasEnemySequentialClaimedTurn = true;
            }
        }
        std::vector<std::uint8_t> committedCapperMask(ctx.knowledge.units().size(), 0);
        for (std::size_t ci = 0; ci < ownLiveCappers.size() && ci < ownClaimedOnFoot.size(); ++ci)
        {
            if ((ownClaimedOnFoot[ci] != 0 || ownLiveCappers[ci].busyInitial) &&
                ownLiveCapperKis[ci] >= 0 &&
                static_cast<std::size_t>(ownLiveCapperKis[ci]) < committedCapperMask.size())
            {
                committedCapperMask[static_cast<std::size_t>(ownLiveCapperKis[ci])] = 1;
            }
            const int pIdx = ownLiveCappers[ci].passengerIdx;
            if (ownClaimedOnFoot[ci] != 0 && pIdx >= 0 && static_cast<std::size_t>(pIdx) < inp.friendlyPassengers.size())
                inp.friendlyPassengers[static_cast<std::size_t>(pIdx)].claimedOnFoot = true;
        }
        for (const std::size_t ordIdx : roster.deferredCapperCovOrder)
        {
            const auto & fpPlan = friendlyOrder[ordIdx];
            const int ki = roster.ownLiveUnitKis[fpPlan.orderIdx];
            if (ki < 0 || static_cast<std::size_t>(ki) >= committedCapperMask.size() ||
                committedCapperMask[static_cast<std::size_t>(ki)] == 0)
            {
                applyLiveSideCoveragePlan(
                    ctx, inp, roster.viewer, roster.ownLiveUnits, roster.ownLiveUnitKis,
                    fpPlan, friendlyPositiveTrades[fpPlan.orderIdx]);
            }
        }
        const std::int32_t totalMobileCappers = static_cast<std::int32_t>(
            std::floor(roster.totalMobileCapperHp / UNIFIED_PROD_FULL_HP));
        inp.friendlyScreenBodies = std::max<std::int32_t>(0, totalMobileCappers - busyOwnCappers) +
            roster.extraGroundScreenBodies;
    }

    std::vector<ProjectedProductionSpawn> buildProjectedSpawnsForOrders(
        LiveBoardFactCache & ctx, Player & ownerPlayer,
        const ProductionModelInput & ownerInput,
        const ProductionPlan & plan,
        std::span<Unit * const> templateProbes,
        std::span<Unit * const> hostileUnits,
        std::span<const int> hostileKis,
        bool scaleWithOffense)
    {
        const std::size_t kCount = ctx.knowledge.units().size();
        std::vector<ProjectedProductionSpawn> spawns;
        spawns.reserve(plan.orders.size());
        for (const auto & ord : plan.orders)
        {
            if (ord.survivingCapital <= 0 || ord.cost <= 0 || ord.templateIndex < 0 ||
                static_cast<std::size_t>(ord.templateIndex) >= ownerInput.templates.size())
            {
                continue;
            }
            const auto & tmpl = ownerInput.templates[static_cast<std::size_t>(ord.templateIndex)];
            ProjectedProductionSpawn ps;
            for (std::size_t si = 0; si < ownerInput.sites.size(); ++si)
            {
                if (ownerInput.sites[si].owner == OwnerSign::Ours && ownerInput.sites[si].tile == ord.tile)
                {
                    ps.siteIdx = static_cast<int>(si);
                    break;
                }
            }
            ps.tile = ord.tile;
            ps.ownerPlayerId = ownerPlayer.getPlayerID();
            ps.templateIdx = ord.templateIndex;
            ps.unitId = ord.unitId;
            ps.cost = ord.cost;
            ps.hp = UNIFIED_PROD_FULL_HP * static_cast<double>(ord.survivingCapital) / static_cast<double>(ord.cost);
            ps.gridId = tmpl.gridId;
            ps.movementPoints = tmpl.movementPoints;
            ps.minRange = tmpl.minRange;
            ps.maxRange = tmpl.maxRange;
            ps.canMoveAndFire = tmpl.canMoveAndFire;
            ps.canCounterOnRangeAttacks = tmpl.canCounterOnRangeAttacks;
            ps.isStealthCapable = tmpl.isStealthCapable;
            ps.canCapture = tmpl.canCapture;
            ps.captureRate = tmpl.captureRate;
            ps.hasWeapons = tmpl.hasWeapons;
            ps.bypassesGroundScreen = tmpl.bypassesGroundDefense;
            ps.ignoresCollision = tmpl.ignoresCollision;
            Unit * pProbe = (static_cast<std::size_t>(ord.templateIndex) < templateProbes.size() &&
                             templateProbes[static_cast<std::size_t>(ord.templateIndex)] != nullptr)
                ? templateProbes[static_cast<std::size_t>(ord.templateIndex)]
                : &ctx.getDetachedProbe(ownerPlayer, ord.unitId);
            ps.useTerrainDefense = pProbe->useTerrainDefense();
            ps.unitType = static_cast<GameEnums::UnitType>(tmpl.unitType);
            Unit * pPadOcc = (ctx.map.onMap(ord.tile.x, ord.tile.y) &&
                              ctx.map.getTerrain(ord.tile.x, ord.tile.y) != nullptr)
                ? ctx.map.getTerrain(ord.tile.x, ord.tile.y)->getUnit()
                : nullptr;
            ps.padOccupiedNow = pPadOcc != nullptr &&
                (pPadOcc->getOwner() == &ctx.mainPlayer ||
                 (!pPadOcc->isStealthed(&ctx.mainPlayer) && ctx.mainPlayer.getFieldVisible(ord.tile.x, ord.tile.y)));
            ps.spawnMoveTurn = WAVE0_PROJECTED_SPAWN_MOVE_TURN;
            ps.baseDamageVsUnitKi.assign(kCount, 0.0);
            ps.counterFromUnitKi.assign(kCount, 0.0);
            ps.attackDamageFromUnitKi.assign(kCount, 0.0);
            ps.canAttackStealthedUnitKi.assign(kCount, 1);
            ps.unitCanAttackStealthedMeKi.assign(kCount, 1);

            for (std::size_t ei = 0; ei < ownerInput.enemies.size() && ei < hostileUnits.size(); ++ei)
            {
                const int rawKi = ei < hostileKis.size() ? hostileKis[ei] : ownerInput.enemies[ei].knowledgeUnitIndex;
                if (rawKi < 0 || static_cast<std::size_t>(rawKi) >= kCount)
                    continue;
                const std::size_t uKi = static_cast<std::size_t>(rawKi);
                Unit * pHostile = hostileUnits[ei];
                if (pHostile == nullptr || pHostile->getOwner() == nullptr)
                    continue;
                if (ei < tmpl.baseDamageVsEnemy.size())
                    ps.baseDamageVsUnitKi[uKi] = std::max(0.0, tmpl.baseDamageVsEnemy[ei]);
                if (ei < tmpl.returnDamageFromEnemy.size())
                    ps.counterFromUnitKi[uKi] = std::max(0.0, tmpl.returnDamageFromEnemy[ei]);
                if (ei < tmpl.enemyFirstStrikeVsMe.size())
                    ps.attackDamageFromUnitKi[uKi] = std::max(0.0, tmpl.enemyFirstStrikeVsMe[ei]);
                if (!scaleWithOffense && ei >= tmpl.baseDamageVsEnemy.size() && pProbe->hasWeapons())
                {
                    ps.baseDamageVsUnitKi[uKi] = std::max(
                        0.0, ctx.oracle.baseDamageWithAmmo(*pProbe, *pHostile, tmpl.minRange, tmpl.minRange, tmpl.maxRange));
                }
                if (tmpl.isStealthCapable)
                {
                    if (ei < tmpl.enemyCanAttackStealthedMe.size())
                        ps.unitCanAttackStealthedMeKi[uKi] = tmpl.enemyCanAttackStealthedMe[ei] != 0 ? 1 : 0;
                    else
                        ps.unitCanAttackStealthedMeKi[uKi] = (pHostile->hasWeapons() && ctx.queryStealthCanHit(*pHostile->getOwner(), pHostile->getUnitID(), ownerPlayer, ord.unitId)) ? 1 : 0;
                }
                if (ownerInput.enemies[ei].isStealthCapable && tmpl.hasWeapons)
                {
                    if (ei < tmpl.canAttackStealthedEnemy.size())
                        ps.canAttackStealthedUnitKi[uKi] = tmpl.canAttackStealthedEnemy[ei] != 0 ? 1 : 0;
                    else
                        ps.canAttackStealthedUnitKi[uKi] = ctx.queryStealthCanHit(ownerPlayer, ord.unitId, *pHostile->getOwner(), pHostile->getUnitID()) ? 1 : 0;
                }
            }
            spawns.push_back(std::move(ps));
        }
        return spawns;
    }
}
