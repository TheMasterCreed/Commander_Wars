#include "ai/coordinator/victoryrulewatch.h"

#include <QVariant>

#include <algorithm>

#include "ai/coordinator/battlefieldknowledge.h"
#include "game/building.h"
#include "game/gamemap.h"
#include "game/gamerules.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"
#include "game/victoryrule.h"

namespace Coordinator
{
    namespace
    {
        constexpr const char * EXCLUDED_COUNT_UNIT_ID = "WATERMINE";
        constexpr const char * RULE_NO_UNITS = "VICTORYRULE_NOUNITS";
        constexpr const char * RULE_UNITS_DOMINATION = "VICTORYRULE_UNITSDOMINATION";
        constexpr const char * RULE_BUILDING_LIMIT = "VICTORYRULE_BUILDINGLIMIT";
        constexpr const char * RULE_ELIMINATION = "VICTORYRULE_ELIMINATION";
        constexpr const char * RULE_CO_UNIT_LOST = "VICTORYRULE_COUNITLOST";
        constexpr const char * RULE_CAPTURE_RACE = "VICTORYRULE_TURNLIMIT_CAPTURE_RACE";
        constexpr const char * RULE_TURN_LIMIT = "VICTORYRULE_TURNLIMIT";
        constexpr const char * RULE_NO_HQ = "VICTORYRULE_NOHQ";
        constexpr const char * RULE_NO_HQ_TOWN_REPLACE = "VICTORYRULE_1NOHQ_TOWN_REPLACE";
        constexpr const char * RULE_FIRST_HQ = "VICTORYRULE_FIRSTHQ";

        struct OpeningHeadquartersCapture
        {
            bool gained{false};
            bool won{false};
        };

        int countPlayerUnitsExcluding(Player * pPl, bool ignoreExcluded)
        {
            if (pPl == nullptr)
                return 0;
            int count = pPl->getUnitCount();
            if (ignoreExcluded)
                count -= pPl->getUnitCount(QLatin1String(EXCLUDED_COUNT_UNIT_ID));
            return std::max(0, count);
        }

        bool isUnitsDomQualified(VictoryRule * pDom, Player * pPl, int curCount, int threshold)
        {
            if (threshold <= 0 || pDom == nullptr || pPl == nullptr)
                return false;
            if (auto * vars = pDom->getVariables(); vars != nullptr)
            {
                if (auto * var = vars->getVariable(QStringLiteral("Active") + QString::number(pPl->getPlayerID()));
                    var != nullptr)
                {
                    return var->readDataInt32() >= threshold;
                }
            }
            return curCount >= threshold;
        }

        bool payHqWork(const CombatTerrain & terrain, std::int64_t * workLeftOverride, std::int64_t cost)
        {
            if (workLeftOverride != nullptr)
            {
                if (*workLeftOverride < cost)
                    return false;
                *workLeftOverride -= cost;
                return true;
            }
            return terrain.pay(cost);
        }

        void populateSpentEnemyActions(const ReplyPassEvaluation & eval, std::size_t unitCount,
                                       std::vector<std::uint8_t> & spentEnemyActions, bool & populated)
        {
            if (populated)
                return;
            populated = true;
            spentEnemyActions.assign(unitCount, 0);
            if (eval.openingRecruitFight && eval.openingRecruitFight->shooter >= 0 &&
                eval.openingRecruitFight->shooter < static_cast<int>(spentEnemyActions.size()))
            {
                spentEnemyActions[static_cast<std::size_t>(eval.openingRecruitFight->shooter)] = 1;
            }
            for (const auto & shot : eval.shots)
            {
                if (shot.shooterIndex >= 0 && shot.shooterIndex < static_cast<int>(spentEnemyActions.size()))
                    spentEnemyActions[static_cast<std::size_t>(shot.shooterIndex)] = 1;
            }
            for (const auto & order : eval.encirclement.blockOrders)
            {
                if (order.unitIndex >= 0 && order.unitIndex < static_cast<int>(spentEnemyActions.size()))
                    spentEnemyActions[static_cast<std::size_t>(order.unitIndex)] = 1;
            }
            if (eval.enemyWaiting >= 0 && eval.enemyWaiting < static_cast<int>(spentEnemyActions.size()))
                spentEnemyActions[static_cast<std::size_t>(eval.enemyWaiting)] = 1;
        }

        bool friendlySurvivesReply(const MasterAssignmentProblem & problem, const ReplyPassEvaluation & eval, int ki)
        {
            for (const auto & actor : eval.actors)
            {
                if (actor.actorSlot >= 0 && static_cast<std::size_t>(actor.actorSlot) < problem.actors().size() &&
                    problem.actors()[static_cast<std::size_t>(actor.actorSlot)].knowledgeUnitIndex == ki)
                {
                    return actor.stepsAfterReply > 0;
                }
            }
            if (const auto itReal = eval.realAfterReply.find(ki); itReal != eval.realAfterReply.end())
                return itReal->second > 0.0;
            for (const auto & shot : eval.shots)
            {
                if (shot.targetKnowledge == ki && shot.hpStepsAfter <= 0)
                    return false;
            }
            return true;
        }

        bool tryMatchHqThreat(std::size_t hqIdx, const std::vector<std::vector<int>> & adj,
                              std::vector<int> & matchThreat,
                              std::vector<std::uint8_t> & seenHq)
        {
            if (seenHq[hqIdx] != 0)
                return false;
            seenHq[hqIdx] = 1;
            for (const int threatKi : adj[hqIdx])
            {
                if (threatKi < 0 || static_cast<std::size_t>(threatKi) >= matchThreat.size())
                    continue;
                const int prevHq = matchThreat[static_cast<std::size_t>(threatKi)];
                if (prevHq < 0 || tryMatchHqThreat(static_cast<std::size_t>(prevHq), adj, matchThreat, seenHq))
                {
                    matchThreat[static_cast<std::size_t>(threatKi)] = static_cast<int>(hqIdx);
                    return true;
                }
            }
            return false;
        }

        OpeningHeadquartersCapture openingHeadquartersCapture(const HeadquartersWatch & watch,
                                                              const MasterAssignmentProblem & problem,
                                                              const PropertyStockField & field,
                                                              const ReplyPassEvaluation & plan)
        {
            OpeningHeadquartersCapture result;
            std::vector<TilePoint> capturedWinningHqs;
            for (const auto & actor : plan.actors)
            {
                const auto & c = problem.actors()[actor.actorSlot].candidates[actor.candidateIndex];
                const auto * part = singleComponentOf(c.source.bundle);
                if (part && part->kind == ComponentKind::Capture &&
                    std::find(watch.sites.begin(), watch.sites.end(), c.destination) != watch.sites.end() &&
                    field.actionCompletesCapture({actor.stockRow, c.destination, true}))
                {
                    result.gained = true;
                    if (c.destination == watch.away)
                    {
                        result.won = true;
                    }
                    else if (std::find(watch.winningEnemyHqs.begin(), watch.winningEnemyHqs.end(), c.destination) !=
                             watch.winningEnemyHqs.end())
                    {
                        if (watch.hasFirstHqRule || watch.winningEnemyHqs.size() <= 1)
                        {
                            result.won = true;
                        }
                        else if (std::find(capturedWinningHqs.begin(), capturedWinningHqs.end(), c.destination) ==
                                 capturedWinningHqs.end())
                        {
                            capturedWinningHqs.push_back(c.destination);
                        }
                    }
                }
            }
            if (!result.won && !watch.hasFirstHqRule && !watch.winningEnemyHqs.empty() &&
                capturedWinningHqs.size() >= watch.winningEnemyHqs.size())
            {
                result.won = true;
            }
            return result;
        }

        int seatKeyFor(const HeadquartersWatch & watch, int ownerId, bool teamMode)
        {
            if (!teamMode)
                return ownerId;
            const auto it = watch.playerTeamById.find(ownerId);
            return it != watch.playerTeamById.end() ? it->second : ownerId;
        }

        bool isExcludedCountUnit(const HeadquartersWatch & watch, int ki)
        {
            return ki >= 0 && static_cast<std::size_t>(ki) < watch.isWatermine.size() &&
                watch.isWatermine[static_cast<std::size_t>(ki)] != 0;
        }

        void buildBeforeBlockers(const CombatTerrain & terrain, const MasterAssignmentProblem & problem,
                                 const ReplyPassEvaluation & eval, HqReachMemo * reachMemo,
                                 std::vector<TilePoint> & beforeCache)
        {
            beforeCache.clear();
            std::vector<std::uint8_t> ownedActorSeen;
            std::vector<std::uint8_t> & actorSeen =
                reachMemo != nullptr ? reachMemo->actorSeenBuf : ownedActorSeen;
            actorSeen.assign(terrain.units.size(), 0);
            for (const auto & a : eval.actors)
            {
                const auto & actor = problem.actors()[static_cast<std::size_t>(a.actorSlot)];
                const int ki = actor.knowledgeUnitIndex;
                if (ki >= 0 && ki < static_cast<int>(actorSeen.size()))
                    actorSeen[static_cast<std::size_t>(ki)] = 1;
                if (a.stepsAfterOwnActions > 0)
                    beforeCache.push_back(actor.candidates[static_cast<std::size_t>(a.candidateIndex)].destination);
            }
            for (int k = 0; k < static_cast<int>(terrain.units.size()); ++k)
            {
                if (terrain.units[static_cast<std::size_t>(k)].present &&
                    !terrain.units[static_cast<std::size_t>(k)].enemy &&
                    actorSeen[static_cast<std::size_t>(k)] == 0)
                {
                    beforeCache.push_back(terrain.units[static_cast<std::size_t>(k)].tile);
                }
            }
        }

        bool loadedTransportThreatensHqInOneTurn(
            const CombatTerrain & terrain, const BattlefieldKnowledge & knowledge,
            const PropertyStockField & field, const CombatPawn & trPawn, int trKi,
            TilePoint hqTile, bool gainedHQ, const std::vector<TilePoint> & hqBlockers,
            std::int64_t * workLeftOverride, bool & budgetExhausted)
        {
            if (trPawn.grid < 0 || static_cast<std::size_t>(trPawn.grid) >= terrain.grids.size())
                return false;
            std::vector<int> capCargos;
            int maxCargoMove = 0;
            bool anyCargoZeroCost = false;
            for (const int cKi : trPawn.loadedCargoKis)
            {
                if (cKi < 0 || static_cast<std::size_t>(cKi) >= knowledge.units().size() ||
                    static_cast<std::size_t>(cKi) >= terrain.units.size())
                    continue;
                const auto & cu = knowledge.units()[static_cast<std::size_t>(cKi)];
                const auto & cp = terrain.units[static_cast<std::size_t>(cKi)];
                if (!cu.canCapture || cu.hpRounded <= 0 || cp.grid < 0 ||
                    static_cast<std::size_t>(cp.grid) >= terrain.grids.size())
                    continue;
                if (openingHqFinish(cu.hpRounded, cu.captureRate, 0, field.capturePointsToCapture(),
                                    gainedHQ, {}, false) != OpeningHqFinish::Unverified)
                    continue;
                capCargos.push_back(cKi);
                maxCargoMove = std::max(maxCargoMove, std::max(0, cp.movement));
                if (terrain.grids[static_cast<std::size_t>(cp.grid)].hasZeroCost())
                    anyCargoZeroCost = true;
            }
            if (capCargos.empty())
                return false;
            const auto & trGrid = terrain.grids[static_cast<std::size_t>(trPawn.grid)];
            const auto maskIt = terrain.transportUnloadTerrainMask.find(trKi);
            const auto * unloadMask = (maskIt != terrain.transportUnloadTerrainMask.end())
                ? &maskIt->second : nullptr;
            const bool unbounded = trGrid.hasZeroCost() || anyCargoZeroCost;
            const int dockSpan = maxCargoMove + 1;
            const int trMove = std::max(0, trPawn.movement);
            std::vector<TilePoint> candDocks;
            for (int y = 0; y < terrain.height; ++y)
            {
                for (int x = 0; x < terrain.width; ++x)
                {
                    const TilePoint dTile{x, y};
                    if (!unbounded &&
                        (std::abs(dTile.x - hqTile.x) + std::abs(dTile.y - hqTile.y) > dockSpan ||
                         std::abs(dTile.x - trPawn.tile.x) + std::abs(dTile.y - trPawn.tile.y) > trMove))
                        continue;
                    if (!trGrid.onGrid(x, y) || !trGrid.tileEnterable(x, y))
                        continue;
                    const std::size_t dCell = static_cast<std::size_t>(y) * static_cast<std::size_t>(terrain.width) +
                        static_cast<std::size_t>(x);
                    if (unloadMask != nullptr && (dCell >= unloadMask->size() || (*unloadMask)[dCell] == 0))
                        continue;
                    if (dTile != trPawn.tile && std::ranges::find(hqBlockers, dTile) != hqBlockers.end())
                        continue;
                    candDocks.push_back(dTile);
                }
            }
            if (candDocks.empty())
                return false;
            if (!payHqWork(terrain, workLeftOverride, 2LL * terrain.width * terrain.height))
            {
                budgetExhausted = true;
                return false;
            }
            ActivationField trReach;
            trReach.build(trPawn.ignoresCollision ? trGrid : trGrid.withBlockedTiles(hqBlockers),
                          trPawn.tile, trPawn.movement, 1, candDocks);
            ActivationField cargoReach;
            const std::vector<TilePoint> hqGoal{hqTile};
            for (const TilePoint dTile : candDocks)
            {
                const int trAct = trReach.activations(dTile.x, dTile.y);
                if (trAct < 0 || trAct > 1)
                    continue;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector sv = entryStep(dir);
                    const TilePoint uTile{dTile.x + sv.dx, dTile.y + sv.dy};
                    if (uTile.x < 0 || uTile.x >= terrain.width || uTile.y < 0 || uTile.y >= terrain.height)
                        continue;
                    if (uTile != hqTile && std::ranges::find(hqBlockers, uTile) != hqBlockers.end())
                        continue;
                    for (const int cKi : capCargos)
                    {
                        const auto & cp = terrain.units[static_cast<std::size_t>(cKi)];
                        const auto & cGrid = terrain.grids[static_cast<std::size_t>(cp.grid)];
                        if (!cGrid.onGrid(dTile.x, dTile.y) || !cGrid.tileEnterable(dTile.x, dTile.y) ||
                            !cGrid.onGrid(uTile.x, uTile.y) || !cGrid.tileEnterable(uTile.x, uTile.y))
                            continue;
                        if (uTile == hqTile)
                            return true;
                        if (!cGrid.hasZeroCost() &&
                            std::abs(uTile.x - hqTile.x) + std::abs(uTile.y - hqTile.y) > std::max(0, cp.movement))
                            continue;
                        if (!payHqWork(terrain, workLeftOverride, 2LL * terrain.width * terrain.height))
                        {
                            budgetExhausted = true;
                            return false;
                        }
                        cargoReach.build(cp.ignoresCollision ? cGrid : cGrid.withBlockedTiles(hqBlockers),
                                         uTile, cp.movement, 1, hqGoal);
                        const int cAct = cargoReach.activations(hqTile.x, hqTile.y);
                        if (cAct >= 0 && cAct <= 1)
                            return true;
                    }
                }
            }
            return false;
        }
    }

    HqReachMemo::HqReachMemo(int w, int h, TilePoint hqHome)
        : width(std::max(0, w)), height(std::max(0, h)), home(hqHome)
    {
        if (home != INVALID_TILE)
            homeTargets.push_back(home);
    }

    const HqReachMemo::UnblockedEntry & HqReachMemo::getUnblocked(
        int gridIdx, const MobilityCostGrid & grid, TilePoint start, int movement, int maxActs)
    {
        const UnblockedKey key{gridIdx, start.x, start.y, movement, maxActs};
        auto [it, fresh] = unblockedCache.try_emplace(key);
        if (!fresh)
            return it->second;
        if (allGridTiles.empty() && width > 0 && height > 0)
        {
            allGridTiles.reserve(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
            for (int y = 0; y < height; ++y)
            {
                for (int x = 0; x < width; ++x)
                    allGridTiles.push_back(TilePoint{x, y});
            }
        }
        reach.build(grid, start, movement, maxActs, allGridTiles);
        UnblockedEntry & entry = it->second;
        entry.homeArrival = reach.activations(home.x, home.y);
        if (entry.homeArrival > 0)
        {
            entry.activationsByCell.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), -1);
            for (int y = 0; y < height; ++y)
            {
                const std::size_t row = static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
                for (int x = 0; x < width; ++x)
                {
                    const int a = reach.activations(x, y);
                    if (a >= 0)
                        entry.activationsByCell[row + static_cast<std::size_t>(x)] = static_cast<std::int8_t>(a);
                }
            }
        }
        return entry;
    }

    int HqReachMemo::arrivalWithBlockers(int gridIdx, const MobilityCostGrid & grid,
                                         TilePoint start, int movement, int maxActs,
                                         bool ignoresCollision, const std::vector<TilePoint> & blockers)
    {
        const UnblockedEntry & entry = getUnblocked(gridIdx, grid, start, movement, maxActs);
        if (entry.homeArrival <= 0 || ignoresCollision)
            return entry.homeArrival;
        bool anyBlockerOnPath = false;
        for (const TilePoint b : blockers)
        {
            if (b.x < 0 || b.y < 0 || b.x >= width || b.y >= height)
                continue;
            const std::int8_t bAct = entry.activationsByCell[
                static_cast<std::size_t>(b.y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(b.x)];
            if (bAct >= 0 && bAct <= entry.homeArrival)
            {
                anyBlockerOnPath = true;
                break;
            }
        }
        if (!anyBlockerOnPath)
            return entry.homeArrival;
        reach.build(grid.withBlockedTiles(blockers), start, movement, maxActs, homeTargets);
        return reach.activations(home.x, home.y);
    }

    HeadquartersWatch buildHeadquartersWatch(GameMap & map, const BattlefieldKnowledge & knowledge,
                                             const CombatTerrain & terrain)
    {
        HeadquartersWatch watch;
        GameRules * rules = map.getGameRules();
        if (rules == nullptr)
            return watch;
        Player * pObs = knowledge.observerId() >= 0 && knowledge.observerId() < map.getPlayerCount()
            ? map.getPlayer(knowledge.observerId()) : nullptr;
        watch.observerTeam = pObs != nullptr ? pObs->getTeam() : 0;
        for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
        {
            if (Player * pPl = map.getPlayer(pi); pPl != nullptr)
                watch.playerTeamById[pi] = pPl->getTeam();
        }
        watch.isWatermine.assign(terrain.units.size(), 0);
        for (std::size_t ki = 0; ki < terrain.units.size() && ki < knowledge.units().size(); ++ki)
        {
            if (knowledge.units()[ki].unitId == QLatin1String(EXCLUDED_COUNT_UNIT_ID))
                watch.isWatermine[ki] = 1;
        }
        if (VictoryRule * pNoUnits = rules->getVictoryRule(QLatin1String(RULE_NO_UNITS));
            pNoUnits != nullptr && pObs != nullptr)
        {
            watch.hasNoUnitsRule = true;
            watch.noUnitsIgnoreWatermines = pNoUnits->getRuleValue(1) != 0;
            watch.ownNoUnitsStart = countPlayerUnitsExcluding(pObs, watch.noUnitsIgnoreWatermines);
            for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
            {
                Player * pOther = map.getPlayer(pi);
                if (pOther != nullptr && !pOther->getIsDefeated() && knowledge.relation(pi) == Relation::Enemy)
                    watch.enemyNoUnitsStartBySeat[pi] = countPlayerUnitsExcluding(pOther, watch.noUnitsIgnoreWatermines);
            }
        }
        if (VictoryRule * pDom = rules->getVictoryRule(QLatin1String(RULE_UNITS_DOMINATION));
            pDom != nullptr && pObs != nullptr)
        {
            watch.unitsDominationThreshold = std::max<qint32>(0, pDom->getRuleValue(0));
            watch.unitsDominationIgnoreWatermines = pDom->getRuleValue(1) != 0;
            watch.ownUnitsDomStart = countPlayerUnitsExcluding(pObs, watch.unitsDominationIgnoreWatermines);
            watch.ownUnitsDomQualified = isUnitsDomQualified(
                pDom, pObs, watch.ownUnitsDomStart, watch.unitsDominationThreshold);
            for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
            {
                Player * pOther = map.getPlayer(pi);
                if (pOther != nullptr && !pOther->getIsDefeated() && knowledge.relation(pi) == Relation::Enemy)
                {
                    const int c = countPlayerUnitsExcluding(pOther, watch.unitsDominationIgnoreWatermines);
                    watch.enemyUnitsDomStartBySeat[pi] = c;
                    watch.enemyUnitsDomQualifiedBySeat[pi] = isUnitsDomQualified(
                        pDom, pOther, c, watch.unitsDominationThreshold);
                }
            }
        }
        if (VictoryRule * pBld = rules->getVictoryRule(QLatin1String(RULE_BUILDING_LIMIT));
            pBld != nullptr && pObs != nullptr)
        {
            watch.buildingLimit = std::max<qint32>(0, pBld->getRuleValue(0));
            watch.buildingLimitTeamVictory = pBld->getRuleValue(1) == 1;
            watch.ownBuildings = std::max<qint32>(0, pBld->getRuleProgress(0, pObs));
            for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
            {
                Player * pOther = map.getPlayer(pi);
                if (pOther != nullptr && !pOther->getIsDefeated() && knowledge.relation(pi) == Relation::Enemy)
                {
                    const int prog = std::max<int>(0, pBld->getRuleProgress(0, pOther));
                    watch.maxEnemyBuildings = std::max<int>(watch.maxEnemyBuildings, prog);
                    const int key = watch.buildingLimitTeamVictory ? pOther->getTeam() : pi;
                    watch.enemyBuildingsByKey[key] = std::max(watch.enemyBuildingsByKey[key], prog);
                }
            }
        }
        if (VictoryRule * pElim = rules->getVictoryRule(QLatin1String(RULE_ELIMINATION));
            pElim != nullptr && pObs != nullptr)
        {
            watch.killLimit = std::max<qint32>(0, pElim->getRuleValue(0));
            watch.ownKills = std::max<qint32>(0, pElim->getRuleProgress(0, pObs));
            for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
            {
                Player * pOther = map.getPlayer(pi);
                if (pOther != nullptr && !pOther->getIsDefeated() && knowledge.relation(pi) == Relation::Enemy)
                    watch.maxEnemyKills = std::max<int>(watch.maxEnemyKills, pElim->getRuleProgress(0, pOther));
            }
        }
        if (VictoryRule * pCo = rules->getVictoryRule(QLatin1String(RULE_CO_UNIT_LOST));
            pCo != nullptr && pObs != nullptr)
        {
            watch.coUnitLimit = std::max<qint32>(0, pCo->getRuleValue(0));
            watch.ownCoLost = std::max<qint32>(0, pCo->getRuleProgress(0, pObs));
            bool foundEnemy = false;
            for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
            {
                Player * pOther = map.getPlayer(pi);
                if (pOther != nullptr && !pOther->getIsDefeated() && knowledge.relation(pi) == Relation::Enemy)
                {
                    const int lost = std::max<int>(0, pCo->getRuleProgress(0, pOther));
                    watch.minEnemyCoLost = foundEnemy ? std::min(watch.minEnemyCoLost, lost) : lost;
                    foundEnemy = true;
                }
            }
            watch.isCoUnit.assign(terrain.units.size(), 0);
            for (std::size_t ki = 0; ki < terrain.units.size() && ki < knowledge.units().size(); ++ki)
            {
                const auto & ku = knowledge.units()[ki];
                if (!map.onMap(ku.x, ku.y))
                    continue;
                Terrain * pT = map.getTerrain(ku.x, ku.y);
                Unit * pU = pT != nullptr ? pT->getUnit() : nullptr;
                if (pU != nullptr && pU->getUniqueID() == terrain.units[ki].engineUnitId &&
                    (pU->getUnitRank() == GameEnums::UnitRank_CO0 || pU->getUnitRank() == GameEnums::UnitRank_CO1))
                {
                    watch.isCoUnit[ki] = 1;
                }
            }
        }
        if (VictoryRule * pCapRace = rules->getVictoryRule(QLatin1String(RULE_CAPTURE_RACE));
            pCapRace != nullptr && pObs != nullptr)
        {
            const qint32 turnLimit = pCapRace->getRuleValue(0);
            if (turnLimit > 0 && map.getCurrentDay() >= turnLimit)
            {
                watch.captureRaceFinalTurn = true;
                watch.captureRaceTeamVictory = pCapRace->getRuleValue(1) == 1;
                watch.captureRaceOwnBuildings = std::max<qint32>(0, pCapRace->getRuleProgress(0, pObs));
                for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
                {
                    Player * pOther = map.getPlayer(pi);
                    if (pOther != nullptr && !pOther->getIsDefeated() && knowledge.relation(pi) == Relation::Enemy)
                    {
                        const int prog = std::max<int>(0, pCapRace->getRuleProgress(0, pOther));
                        watch.captureRaceMaxEnemyBuildings = std::max<int>(watch.captureRaceMaxEnemyBuildings, prog);
                        const int key = watch.captureRaceTeamVictory ? pOther->getTeam() : pi;
                        watch.captureRaceEnemyBuildingsByKey[key] =
                            std::max(watch.captureRaceEnemyBuildingsByKey[key], prog);
                    }
                }
            }
        }
        if (watch.buildingLimit > 0 || watch.captureRaceFinalTurn)
        {
            for (const auto & b : knowledge.buildings())
            {
                if (!map.onMap(b.x, b.y))
                    continue;
                Terrain * pT = map.getTerrain(b.x, b.y);
                Building * pB = pT != nullptr ? pT->getBuilding() : nullptr;
                if (pB == nullptr)
                    continue;
                if (!pB->isProductionBuilding() && pB->getActionList().isEmpty() &&
                    pB->getBaseIncome() == 0 && !pB->getConstructionList().isEmpty() && pB->getVisionHide())
                    continue;
                watch.buildingOwnerByTile[{b.x, b.y}] = b.ownerId;
            }
        }
        if (VictoryRule * pTl = rules->getVictoryRule(QLatin1String(RULE_TURN_LIMIT));
            pTl != nullptr && pObs != nullptr)
        {
            const qint32 turnLimit = pTl->getRuleValue(0);
            const qint32 victoryTeam = pTl->getRuleValue(1);
            if (turnLimit > 0 && map.getCurrentDay() >= turnLimit && pObs->getTeam() != victoryTeam - 1)
                watch.turnLimitLossOnFinalTurn = true;
        }
        const bool hasNoHqRule = rules->hasVictoryRule(QLatin1String(RULE_NO_HQ)) ||
            rules->hasVictoryRule(QLatin1String(RULE_NO_HQ_TOWN_REPLACE));
        const bool hasFirstHqRule = rules->hasVictoryRule(QLatin1String(RULE_FIRST_HQ));
        if (!hasNoHqRule && !hasFirstHqRule)
            return watch;
        watch.hasHqVictoryRule = true;
        watch.hasFirstHqRule = hasFirstHqRule;
        int undefeatedEnemyPlayers = 0;
        int soleEnemyPlayerId = -1;
        for (qint32 pi = 0; pi < map.getPlayerCount(); ++pi)
        {
            Player * pOther = map.getPlayer(pi);
            if (pOther != nullptr && !pOther->getIsDefeated() && knowledge.relation(pi) == Relation::Enemy)
            {
                ++undefeatedEnemyPlayers;
                soleEnemyPlayerId = pi;
            }
        }
        std::vector<TilePoint> own;
        std::map<int, std::vector<TilePoint>> enemyHqsByOwner;
        for (const auto & b : knowledge.buildings())
        {
            if (!map.onMap(b.x, b.y))
                continue;
            Terrain * pT = map.getTerrain(b.x, b.y);
            auto * site = pT != nullptr ? pT->getBuilding() : nullptr;
            if (!site || !site->isHq())
                continue;
            watch.sites.push_back({b.x, b.y});
            if (knowledge.relation(b.ownerId) == Relation::Own)
                own.push_back({b.x, b.y});
            if (knowledge.relation(b.ownerId) == Relation::Enemy)
                enemyHqsByOwner[b.ownerId].push_back({b.x, b.y});
        }
        if (undefeatedEnemyPlayers == 1 && soleEnemyPlayerId >= 0)
        {
            const auto itSole = enemyHqsByOwner.find(soleEnemyPlayerId);
            if (itSole != enemyHqsByOwner.end() && !itSole->second.empty())
                watch.winningEnemyHqs = itSole->second;
        }
        if (watch.winningEnemyHqs.size() == 1)
            watch.away = watch.winningEnemyHqs.front();
        if (own.empty())
            return watch;
        watch.ownHqs = own;
        watch.home = own.front();
        for (int i = 0; i < static_cast<int>(terrain.units.size()); ++i)
        {
            const auto & pawn = terrain.units[static_cast<std::size_t>(i)];
            if (!pawn.present || !pawn.enemy || pawn.grid < 0)
                continue;
            const bool isDirectCapper = static_cast<std::size_t>(i) < knowledge.units().size() &&
                knowledge.units()[static_cast<std::size_t>(i)].canCapture;
            int maxCargoMove = 0;
            bool isLoadedCapperTransport = false;
            if (!isDirectCapper && pawn.transportCapacity && !pawn.loadedCargoKis.empty())
            {
                for (const int cKi : pawn.loadedCargoKis)
                {
                    if (cKi >= 0 && static_cast<std::size_t>(cKi) < terrain.units.size() &&
                        static_cast<std::size_t>(cKi) < knowledge.units().size() &&
                        knowledge.units()[static_cast<std::size_t>(cKi)].canCapture)
                    {
                        isLoadedCapperTransport = true;
                        maxCargoMove = std::max(maxCargoMove, std::max(0, terrain.units[static_cast<std::size_t>(cKi)].movement));
                    }
                }
            }
            if (!isDirectCapper && !isLoadedCapperTransport)
                continue;
            const auto & grid = terrain.grids[static_cast<std::size_t>(pawn.grid)];
            const int approachSpan = isDirectCapper ? (2 * pawn.movement) : (pawn.movement + maxCargoMove + 1);
            bool nearAnyOwnHq = false;
            for (const TilePoint hqTile : watch.ownHqs)
            {
                if (isDirectCapper && pawn.tile == hqTile)
                {
                    if (hqTile == watch.home)
                        watch.standing = i;
                    if (map.onMap(hqTile.x, hqTile.y))
                    {
                        const auto & capper = knowledge.units()[static_cast<std::size_t>(i)];
                        const auto * siteTerrain = map.getTerrain(hqTile.x, hqTile.y);
                        const HeadquartersTerrainTurn turnInfo{
                            capper.ownerId < knowledge.observerId(),
                            siteTerrain != nullptr && siteTerrain->getHasStartOfTurn()};
                        watch.standingTerrainByHq[{hqTile.x, hqTile.y}] = turnInfo;
                        if (hqTile == watch.home)
                            watch.standingTerrain = turnInfo;
                    }
                    nearAnyOwnHq = true;
                }
                else if (grid.hasZeroCost() ||
                         std::abs(pawn.tile.x - hqTile.x) + std::abs(pawn.tile.y - hqTile.y) <= approachSpan)
                {
                    nearAnyOwnHq = true;
                }
            }
            if (nearAnyOwnHq)
                watch.approaching.insert(i);
        }
        return watch;
    }

    std::optional<CombatRank> unifiedHqRank(
        const HeadquartersWatch & watch, const CombatTerrain & terrain,
        const BattlefieldKnowledge & knowledge, const MasterAssignmentProblem & problem,
        const PropertyStockField & field, const ReplyPassEvaluation & eval,
        HqReachMemo * reachMemo, std::int64_t * workLeftOverride)
    {
        TerminalClass terminal = TerminalClass::Unresolved;
        int guard = NO_UNIT;
        const auto ownHQ = openingHeadquartersCapture(watch, problem, field, eval);
        const bool gainedHQ = ownHQ.gained;
        if (ownHQ.won)
            terminal = TerminalClass::ForcedWin;

        std::vector<std::uint8_t> ownedSpentEnemyActions;
        std::vector<std::uint8_t> & spentEnemyActions =
            reachMemo != nullptr ? reachMemo->spentBuf : ownedSpentEnemyActions;
        bool spentPopulated = false;

        if (!watch.approaching.empty() && !ownHQ.won)
        {
            std::vector<TilePoint> ownHqTargets = watch.ownHqs;
            if (ownHqTargets.empty() && watch.home != INVALID_TILE)
                ownHqTargets.push_back(watch.home);
            bool beforeCacheBuilt = false;
            std::vector<TilePoint> ownedBeforeCache;
            std::vector<TilePoint> & beforeCache =
                reachMemo != nullptr ? reachMemo->beforeCacheBuf : ownedBeforeCache;
            ActivationField localReach;
            const bool anyHqLossFatal = watch.hasFirstHqRule || ownHqTargets.size() <= 1;
            std::vector<std::vector<int>> hqThreats(ownHqTargets.size());
            for (std::size_t hqIdx = 0; hqIdx < ownHqTargets.size(); ++hqIdx)
            {
                const TilePoint hqTile = ownHqTargets[hqIdx];
                guard = NO_UNIT;
                for (int i = 0; i < static_cast<int>(eval.combatLocations.size()); ++i)
                {
                    const auto tileAt = eval.combatLocations[static_cast<std::size_t>(i)];
                    if (tileAt != INVALID_TILE && !terrain.units[static_cast<std::size_t>(i)].enemy &&
                        tileAt == hqTile && friendlySurvivesReply(problem, eval, i))
                    {
                        guard = i;
                        break;
                    }
                }
                const auto stIt = watch.standingTerrainByHq.find({hqTile.x, hqTile.y});
                HeadquartersTerrainTurn hqStandingTerrain{};
                if (stIt != watch.standingTerrainByHq.end())
                    hqStandingTerrain = stIt->second;
                else if (hqTile == watch.home)
                    hqStandingTerrain = watch.standingTerrain;
                const std::vector<TilePoint> localHqTargets{hqTile};
                for (const int i : watch.approaching)
                {
                    const auto & pawn = terrain.units[static_cast<std::size_t>(i)];
                    const auto & unit = knowledge.units()[static_cast<std::size_t>(i)];
                    const auto it = eval.enemyAfterOwn.find(i);
                    const int hp = it == eval.enemyAfterOwn.end() ? unit.hpRounded : it->second;
                    if (hp <= 0)
                        continue;
                    if (unit.canCapture)
                    {
                        const bool standing = pawn.tile == hqTile;
                        const int rate = replyCaptureRate(unit.captureRate, unit.hpRounded - hp, false, unit.hpRounded);
                        if (standing &&
                            openingHqFinish(hp, rate, unit.capturePoints, field.capturePointsToCapture(),
                                            gainedHQ, hqStandingTerrain, false) == OpeningHqFinish::Unverified)
                        {
                            if (anyHqLossFatal)
                                return CombatRank{TerminalClass::ForcedLoss, 0, 0, 0};
                            hqThreats[hqIdx].push_back(i);
                            continue;
                        }
                        if (!standing && guard == NO_UNIT &&
                            openingHqFinish(hp, rate, 0, field.capturePointsToCapture(), gainedHQ, {}, false) ==
                                OpeningHqFinish::Unverified)
                        {
                            if (!beforeCacheBuilt)
                            {
                                beforeCacheBuilt = true;
                                buildBeforeBlockers(terrain, problem, eval, reachMemo, beforeCache);
                            }
                            // Exclude an E0-killed guard at hqTile from blockers so friendlySurvivesReply takes effect.
                            const bool hqWasBlocked = std::ranges::find(beforeCache, hqTile) != beforeCache.end();
                            std::vector<TilePoint> hqBlockersStorage;
                            const std::vector<TilePoint> * pBlockers = &beforeCache;
                            if (hqWasBlocked)
                            {
                                hqBlockersStorage.reserve(beforeCache.size());
                                for (const TilePoint bt : beforeCache)
                                {
                                    if (bt != hqTile)
                                        hqBlockersStorage.push_back(bt);
                                }
                                pBlockers = &hqBlockersStorage;
                            }
                            if (!payHqWork(terrain, workLeftOverride, 2LL * terrain.width * terrain.height))
                                return {};
                            const auto & grid = terrain.grids[static_cast<std::size_t>(pawn.grid)];
                            int beforeArrival = UNREACHABLE;
                            if (reachMemo != nullptr && hqTile == watch.home)
                            {
                                beforeArrival = reachMemo->arrivalWithBlockers(
                                    pawn.grid, grid, pawn.tile, pawn.movement, 1, pawn.ignoresCollision, *pBlockers);
                            }
                            else
                            {
                                localReach.build(pawn.ignoresCollision ? grid : grid.withBlockedTiles(*pBlockers),
                                                 pawn.tile, pawn.movement, 1, localHqTargets);
                                beforeArrival = localReach.activations(hqTile.x, hqTile.y);
                            }
                            if (beforeArrival == 1)
                            {
                                if (anyHqLossFatal)
                                    return CombatRank{TerminalClass::ForcedLoss, 0, 0, 0};
                                hqThreats[hqIdx].push_back(i);
                            }
                        }
                    }
                    else if (pawn.transportCapacity && !pawn.loadedCargoKis.empty() &&
                             terrain.transporterRefresh && guard == NO_UNIT && pawn.grid >= 0)
                    {
                        if (!beforeCacheBuilt)
                        {
                            beforeCacheBuilt = true;
                            buildBeforeBlockers(terrain, problem, eval, reachMemo, beforeCache);
                        }
                        const bool hqWasBlocked = std::ranges::find(beforeCache, hqTile) != beforeCache.end();
                        std::vector<TilePoint> hqBlockersStorage;
                        const std::vector<TilePoint> * pBlockers = &beforeCache;
                        if (hqWasBlocked)
                        {
                            hqBlockersStorage.reserve(beforeCache.size());
                            for (const TilePoint bt : beforeCache)
                            {
                                if (bt != hqTile)
                                    hqBlockersStorage.push_back(bt);
                            }
                            pBlockers = &hqBlockersStorage;
                        }
                        bool budgetExhausted = false;
                        const bool canDropNow = loadedTransportThreatensHqInOneTurn(
                            terrain, knowledge, field, pawn, i, hqTile, gainedHQ, *pBlockers,
                            workLeftOverride, budgetExhausted);
                        if (budgetExhausted)
                            return {};
                        if (canDropNow)
                        {
                            if (anyHqLossFatal)
                                return CombatRank{TerminalClass::ForcedLoss, 0, 0, 0};
                            hqThreats[hqIdx].push_back(i);
                        }
                    }
                }
            }
            if (!anyHqLossFatal && !ownHqTargets.empty())
            {
                std::vector<int> matchThreat(terrain.units.size(), -1);
                std::size_t matchedHqs = 0;
                std::vector<std::uint8_t> seenHq(ownHqTargets.size(), 0);
                for (std::size_t hqIdx = 0; hqIdx < ownHqTargets.size(); ++hqIdx)
                {
                    std::fill(seenHq.begin(), seenHq.end(), std::uint8_t{0});
                    if (tryMatchHqThreat(hqIdx, hqThreats, matchThreat, seenHq))
                        ++matchedHqs;
                }
                if (matchedHqs >= ownHqTargets.size())
                    return CombatRank{TerminalClass::ForcedLoss, 0, 0, 0};
            }
        }

        CombatRank rank{terminal, 0, 0, 0};
        const bool needUnitTallies = watch.hasNoUnitsRule || watch.unitsDominationThreshold > 0 ||
            watch.killLimit > 0 || watch.coUnitLimit > 0;
        const bool needCaptureTallies = watch.buildingLimit > 0 || watch.captureRaceFinalTurn;
        if (std::get<0>(rank) == TerminalClass::Unresolved &&
            (needUnitTallies || needCaptureTallies || watch.turnLimitLossOnFinalTurn))
        {
            int enemyInitial = 0;
            int enemyAlive = 0;
            int ownInitial = 0;
            int ownAlive = 0;
            int ownKilledNoUnits = 0;
            int ownKilledDom = 0;
            int enemyCoKilled = 0;
            int ownCoKilled = 0;
            std::map<int, int> enemyKilledNoUnitsBySeat;
            std::map<int, int> enemyKilledDomBySeat;
            int ownFinishedCaps = 0;
            int ownLostToEnemyCaps = 0;
            std::map<int, int> enemyCapDeltaBldByKey;
            std::map<int, int> enemyCapDeltaRaceByKey;
            if (needUnitTallies)
            {
                const bool pureNoUnitsRule = watch.hasNoUnitsRule && watch.unitsDominationThreshold == 0 &&
                    watch.killLimit == 0 && watch.coUnitLimit == 0 && !watch.noUnitsIgnoreWatermines &&
                    watch.enemyNoUnitsStartBySeat.size() <= 1;
                if (pureNoUnitsRule)
                {
                    for (const auto & actor : eval.actors)
                    {
                        const int ki = problem.actors()[static_cast<std::size_t>(actor.actorSlot)].knowledgeUnitIndex;
                        if (ki >= 0 && ki < static_cast<int>(terrain.units.size()))
                        {
                            ++ownInitial;
                            if (actor.stepsAfterReply > 0)
                                ++ownAlive;
                            else
                                ++ownKilledNoUnits;
                        }
                    }
                    if (ownAlive > 0)
                    {
                        for (int ki = 0; ki < static_cast<int>(terrain.units.size()); ++ki)
                        {
                            const auto & p = terrain.units[static_cast<std::size_t>(ki)];
                            if (!p.present || !p.enemy)
                                continue;
                            ++enemyInitial;
                            int remSteps = ki < static_cast<int>(knowledge.units().size())
                                ? knowledge.units()[static_cast<std::size_t>(ki)].hpRounded
                                : ceilHpSteps(p.realHp >= 0.0 ? p.realHp : UNIT_HP_STEPS);
                            if (const auto itR = eval.enemyReplyHp.find(ki); itR != eval.enemyReplyHp.end())
                                remSteps = itR->second;
                            else if (const auto itO = eval.enemyAfterOwn.find(ki); itO != eval.enemyAfterOwn.end())
                                remSteps = itO->second;
                            if (remSteps > 0)
                            {
                                ++enemyAlive;
                                break;
                            }
                            if (ki < static_cast<int>(knowledge.units().size()))
                                ++enemyKilledNoUnitsBySeat[knowledge.units()[static_cast<std::size_t>(ki)].ownerId];
                        }
                    }
                }
                if (!pureNoUnitsRule || ownAlive == 0)
                {
                    ownInitial = 0;
                    ownAlive = 0;
                    ownKilledNoUnits = 0;
                    ownKilledDom = 0;
                    enemyKilledNoUnitsBySeat.clear();
                    enemyKilledDomBySeat.clear();
                    std::vector<std::uint8_t> seenActor(terrain.units.size(), 0);
                    for (const auto & actor : eval.actors)
                    {
                        const int ki = problem.actors()[static_cast<std::size_t>(actor.actorSlot)].knowledgeUnitIndex;
                        if (ki >= 0 && ki < static_cast<int>(seenActor.size()))
                        {
                            seenActor[static_cast<std::size_t>(ki)] = 1;
                            ++ownInitial;
                            if (actor.stepsAfterReply > 0)
                            {
                                ++ownAlive;
                            }
                            else
                            {
                                const bool wm = isExcludedCountUnit(watch, ki);
                                if (!watch.noUnitsIgnoreWatermines || !wm)
                                    ++ownKilledNoUnits;
                                if (!watch.unitsDominationIgnoreWatermines || !wm)
                                    ++ownKilledDom;
                                if (ki < static_cast<int>(watch.isCoUnit.size()) &&
                                    watch.isCoUnit[static_cast<std::size_t>(ki)] != 0)
                                    ++ownCoKilled;
                            }
                        }
                    }
                    for (int ki = 0; ki < static_cast<int>(terrain.units.size()); ++ki)
                    {
                        const auto & p = terrain.units[static_cast<std::size_t>(ki)];
                        if (!p.present)
                            continue;
                        if (p.enemy)
                        {
                            ++enemyInitial;
                            int remSteps = ki < static_cast<int>(knowledge.units().size())
                                ? knowledge.units()[static_cast<std::size_t>(ki)].hpRounded
                                : ceilHpSteps(p.realHp >= 0.0 ? p.realHp : UNIT_HP_STEPS);
                            if (const auto itR = eval.enemyReplyHp.find(ki); itR != eval.enemyReplyHp.end())
                                remSteps = itR->second;
                            else if (const auto itO = eval.enemyAfterOwn.find(ki); itO != eval.enemyAfterOwn.end())
                                remSteps = itO->second;
                            if (remSteps > 0)
                            {
                                ++enemyAlive;
                            }
                            else
                            {
                                const bool wm = isExcludedCountUnit(watch, ki);
                                const int eOwner = ki < static_cast<int>(knowledge.units().size())
                                    ? knowledge.units()[static_cast<std::size_t>(ki)].ownerId : -1;
                                if (!watch.noUnitsIgnoreWatermines || !wm)
                                    ++enemyKilledNoUnitsBySeat[eOwner];
                                if (!watch.unitsDominationIgnoreWatermines || !wm)
                                    ++enemyKilledDomBySeat[eOwner];
                                if (ki < static_cast<int>(watch.isCoUnit.size()) &&
                                    watch.isCoUnit[static_cast<std::size_t>(ki)] != 0)
                                    ++enemyCoKilled;
                            }
                        }
                        else if (seenActor[static_cast<std::size_t>(ki)] == 0 &&
                                 ki < static_cast<int>(knowledge.units().size()) &&
                                 knowledge.units()[static_cast<std::size_t>(ki)].hpRounded > 0)
                        {
                            ++ownInitial;
                            bool alive = true;
                            if (const auto itOwn = eval.realAfterReply.find(ki); itOwn != eval.realAfterReply.end())
                                alive = ceilHpSteps(itOwn->second) > 0;
                            if (alive)
                            {
                                ++ownAlive;
                            }
                            else
                            {
                                const bool wm = isExcludedCountUnit(watch, ki);
                                if (!watch.noUnitsIgnoreWatermines || !wm)
                                    ++ownKilledNoUnits;
                                if (!watch.unitsDominationIgnoreWatermines || !wm)
                                    ++ownKilledDom;
                                if (ki < static_cast<int>(watch.isCoUnit.size()) &&
                                    watch.isCoUnit[static_cast<std::size_t>(ki)] != 0)
                                    ++ownCoKilled;
                            }
                        }
                        if (pureNoUnitsRule && enemyAlive > 0 && ownAlive > 0)
                            break;
                    }
                }
            }
            if (needCaptureTallies)
            {
                populateSpentEnemyActions(eval, terrain.units.size(), spentEnemyActions, spentPopulated);
                for (const auto & actor : eval.actors)
                {
                    const auto & cand = problem.actors()[static_cast<std::size_t>(actor.actorSlot)]
                        .candidates[static_cast<std::size_t>(actor.candidateIndex)];
                    if (cand.capture.has_value() && cand.capture->turnsUntilOwned <= 0)
                    {
                        const auto ownerIt = watch.buildingOwnerByTile.find({cand.destination.x, cand.destination.y});
                        if (ownerIt != watch.buildingOwnerByTile.end())
                        {
                            ++ownFinishedCaps;
                            const int prevOwner = ownerIt->second;
                            if (prevOwner >= 0 && knowledge.relation(prevOwner) == Relation::Enemy)
                            {
                                --enemyCapDeltaBldByKey[seatKeyFor(watch, prevOwner, watch.buildingLimitTeamVictory)];
                                --enemyCapDeltaRaceByKey[seatKeyFor(watch, prevOwner, watch.captureRaceTeamVictory)];
                            }
                        }
                    }
                }
                std::vector<TilePoint> claimedEnemyCapTiles;
                std::vector<TilePoint> capBlockers;
                std::vector<TilePoint> survivingEnemyTiles;
                bool capBlockersBuilt = false;
                ActivationField capReach;
                for (int ki = 0; ki < static_cast<int>(terrain.units.size()) &&
                     ki < static_cast<int>(knowledge.units().size()); ++ki)
                {
                    const auto & p = terrain.units[static_cast<std::size_t>(ki)];
                    const auto & ku = knowledge.units()[static_cast<std::size_t>(ki)];
                    if (!p.present || !p.enemy || !ku.canCapture)
                        continue;
                    if (spentEnemyActions[static_cast<std::size_t>(ki)] != 0)
                        continue;
                    int remSteps = ku.hpRounded;
                    if (const auto itR = eval.enemyReplyHp.find(ki); itR != eval.enemyReplyHp.end())
                        remSteps = itR->second;
                    else if (const auto itO = eval.enemyAfterOwn.find(ki); itO != eval.enemyAfterOwn.end())
                        remSteps = itO->second;
                    if (remSteps <= 0)
                        continue;
                    const int effEnemyCapRate =
                        replyCaptureRate(ku.captureRate, std::max(0, ku.hpRounded - remSteps), false, ku.hpRounded);
                    if (ku.capturePoints + effEnemyCapRate < field.capturePointsToCapture())
                        continue;
                    TilePoint capTile = INVALID_TILE;
                    int prevOwner = NO_OWNER;
                    if (ku.capturePoints > 0)
                    {
                        const auto ownerIt = watch.buildingOwnerByTile.find({ku.x, ku.y});
                        if (ownerIt != watch.buildingOwnerByTile.end() &&
                            std::ranges::find(claimedEnemyCapTiles, TilePoint{ku.x, ku.y}) == claimedEnemyCapTiles.end())
                        {
                            capTile = {ku.x, ku.y};
                            prevOwner = ownerIt->second;
                        }
                    }
                    else if (effEnemyCapRate >= field.capturePointsToCapture() && p.grid >= 0 &&
                             static_cast<std::size_t>(p.grid) < terrain.grids.size())
                    {
                        if (!capBlockersBuilt)
                        {
                            capBlockersBuilt = true;
                            buildBeforeBlockers(terrain, problem, eval, reachMemo, capBlockers);
                            for (int ek = 0; ek < static_cast<int>(terrain.units.size()) &&
                                 ek < static_cast<int>(knowledge.units().size()); ++ek)
                            {
                                const auto & ep = terrain.units[static_cast<std::size_t>(ek)];
                                if (!ep.present || !ep.enemy)
                                    continue;
                                int eHp = knowledge.units()[static_cast<std::size_t>(ek)].hpRounded;
                                if (const auto itR = eval.enemyReplyHp.find(ek); itR != eval.enemyReplyHp.end())
                                    eHp = itR->second;
                                else if (const auto itO = eval.enemyAfterOwn.find(ek); itO != eval.enemyAfterOwn.end())
                                    eHp = itO->second;
                                if (eHp > 0 && ep.tile != INVALID_TILE)
                                    survivingEnemyTiles.push_back(ep.tile);
                            }
                        }
                        const auto & grid = terrain.grids[static_cast<std::size_t>(p.grid)];
                        const int capperTeam = seatKeyFor(watch, ku.ownerId, true);
                        std::vector<TilePoint> targets;
                        for (const auto & [bPos, bOwner] : watch.buildingOwnerByTile)
                        {
                            const TilePoint bt{bPos.first, bPos.second};
                            if (bOwner != NO_OWNER &&
                                (bOwner == ku.ownerId || seatKeyFor(watch, bOwner, true) == capperTeam))
                                continue;
                            if (std::ranges::find(claimedEnemyCapTiles, bt) != claimedEnemyCapTiles.end() ||
                                std::ranges::find(capBlockers, bt) != capBlockers.end() ||
                                (bt != p.tile && std::ranges::find(survivingEnemyTiles, bt) != survivingEnemyTiles.end()))
                                continue;
                            if (bt == p.tile || grid.hasZeroCost() ||
                                std::abs(bt.x - p.tile.x) + std::abs(bt.y - p.tile.y) <= std::max(0, p.movement))
                                targets.push_back(bt);
                        }
                        if (!targets.empty())
                        {
                            capReach.build(p.ignoresCollision ? grid : grid.withBlockedTiles(capBlockers),
                                           p.tile, p.movement, 1, targets);
                            bool pickedOwnTarget = false;
                            for (const TilePoint bt : targets)
                            {
                                const int act = capReach.activations(bt.x, bt.y);
                                if (act < 0 || act > 1)
                                    continue;
                                const int candOwner = watch.buildingOwnerByTile.at({bt.x, bt.y});
                                const bool isOwnLoss = candOwner >= 0 &&
                                    (candOwner == knowledge.observerId() ||
                                     (watch.captureRaceTeamVictory && seatKeyFor(watch, candOwner, true) == watch.observerTeam));
                                if (capTile == INVALID_TILE || (isOwnLoss && !pickedOwnTarget))
                                {
                                    capTile = bt;
                                    prevOwner = candOwner;
                                    pickedOwnTarget = isOwnLoss;
                                    if (pickedOwnTarget)
                                        break;
                                }
                            }
                        }
                    }
                    if (capTile == INVALID_TILE)
                        continue;
                    claimedEnemyCapTiles.push_back(capTile);
                    ++enemyCapDeltaBldByKey[seatKeyFor(watch, ku.ownerId, watch.buildingLimitTeamVictory)];
                    ++enemyCapDeltaRaceByKey[seatKeyFor(watch, ku.ownerId, watch.captureRaceTeamVictory)];
                    if (prevOwner >= 0)
                    {
                        if (prevOwner == knowledge.observerId() ||
                            (watch.captureRaceTeamVictory && seatKeyFor(watch, prevOwner, true) == watch.observerTeam))
                        {
                            ++ownLostToEnemyCaps;
                        }
                        else if (knowledge.relation(prevOwner) == Relation::Enemy && prevOwner != ku.ownerId)
                        {
                            --enemyCapDeltaBldByKey[seatKeyFor(watch, prevOwner, watch.buildingLimitTeamVictory)];
                            --enemyCapDeltaRaceByKey[seatKeyFor(watch, prevOwner, watch.captureRaceTeamVictory)];
                        }
                    }
                }
            }
            const int enemyKilled = std::max(0, enemyInitial - enemyAlive);
            const int ownKilled = std::max(0, ownInitial - ownAlive);
            bool wonByNoUnits = false;
            bool lostByNoUnits = false;
            if (watch.hasNoUnitsRule)
            {
                if (watch.ownNoUnitsStart > 0)
                    lostByNoUnits = (watch.ownNoUnitsStart - ownKilledNoUnits) <= 0;
                else
                    lostByNoUnits = ownInitial > 0 && ownAlive == 0;
                if (!watch.enemyNoUnitsStartBySeat.empty())
                {
                    bool allEnemiesEliminated = true;
                    bool anyEnemyQualified = false;
                    for (const auto & [seat, startCount] : watch.enemyNoUnitsStartBySeat)
                    {
                        if (startCount <= 0)
                            continue;
                        anyEnemyQualified = true;
                        const auto kIt = enemyKilledNoUnitsBySeat.find(seat);
                        const int killed = kIt != enemyKilledNoUnitsBySeat.end() ? kIt->second : 0;
                        if (startCount - killed > 0)
                        {
                            allEnemiesEliminated = false;
                            break;
                        }
                    }
                    wonByNoUnits = anyEnemyQualified && allEnemiesEliminated;
                }
                else
                {
                    wonByNoUnits = enemyInitial > 0 && enemyAlive == 0;
                }
            }
            bool wonByUnitsDom = false;
            bool lostByUnitsDom = false;
            if (watch.unitsDominationThreshold > 0)
            {
                lostByUnitsDom = watch.ownUnitsDomQualified &&
                    (watch.ownUnitsDomStart - ownKilledDom) < watch.unitsDominationThreshold;
                if (!watch.enemyUnitsDomStartBySeat.empty())
                {
                    bool allEnemiesDefeated = true;
                    bool anyEnemyDefeated = false;
                    for (const auto & [seat, startCount] : watch.enemyUnitsDomStartBySeat)
                    {
                        const auto qIt = watch.enemyUnitsDomQualifiedBySeat.find(seat);
                        const bool qual = qIt != watch.enemyUnitsDomQualifiedBySeat.end() && qIt->second;
                        const auto kIt = enemyKilledDomBySeat.find(seat);
                        const int killed = kIt != enemyKilledDomBySeat.end() ? kIt->second : 0;
                        const bool seatDefeated = qual && (startCount - killed) < watch.unitsDominationThreshold;
                        if (seatDefeated)
                            anyEnemyDefeated = true;
                        else
                            allEnemiesDefeated = false;
                    }
                    wonByUnitsDom = anyEnemyDefeated && allEnemiesDefeated;
                }
            }
            const bool wonByElim = watch.killLimit > 0 && (watch.ownKills + enemyKilled) >= watch.killLimit;
            const bool lostByElim = watch.killLimit > 0 && (watch.maxEnemyKills + ownKilled) >= watch.killLimit;
            const bool wonByCo = watch.coUnitLimit > 0 && enemyCoKilled > 0 &&
                (watch.minEnemyCoLost + enemyCoKilled) >= watch.coUnitLimit;
            const bool lostByCo = watch.coUnitLimit > 0 && ownCoKilled > 0 &&
                (watch.ownCoLost + ownCoKilled) >= watch.coUnitLimit;
            const bool wonByBld = watch.buildingLimit > 0 && (watch.ownBuildings + ownFinishedCaps) >= watch.buildingLimit;
            bool lostByBld = false;
            if (watch.buildingLimit > 0)
            {
                for (const auto & [key, baseBld] : watch.enemyBuildingsByKey)
                {
                    const auto dIt = enemyCapDeltaBldByKey.find(key);
                    const int delta = dIt != enemyCapDeltaBldByKey.end() ? dIt->second : 0;
                    if (baseBld + delta >= watch.buildingLimit)
                    {
                        lostByBld = true;
                        break;
                    }
                }
            }
            bool wonByCapRace = false;
            bool lostByCapRace = false;
            if (watch.captureRaceFinalTurn)
            {
                const int ownRaceTotal = watch.captureRaceOwnBuildings + ownFinishedCaps - ownLostToEnemyCaps;
                int maxEnemyRaceTotal = 0;
                for (const auto & [key, baseBld] : watch.captureRaceEnemyBuildingsByKey)
                {
                    const auto dIt = enemyCapDeltaRaceByKey.find(key);
                    const int delta = dIt != enemyCapDeltaRaceByKey.end() ? dIt->second : 0;
                    maxEnemyRaceTotal = std::max(maxEnemyRaceTotal, baseBld + delta);
                }
                wonByCapRace = ownRaceTotal > maxEnemyRaceTotal;
                lostByCapRace = ownRaceTotal < maxEnemyRaceTotal;
            }
            if (wonByNoUnits || wonByUnitsDom || wonByElim || wonByCo || wonByBld || wonByCapRace)
                std::get<0>(rank) = TerminalClass::ForcedWin;
            else if (lostByNoUnits || lostByUnitsDom || lostByElim || lostByCo || lostByBld || lostByCapRace ||
                     watch.turnLimitLossOnFinalTurn)
                std::get<0>(rank) = TerminalClass::ForcedLoss;
        }
        return rank;
    }
}
