#ifdef COW_CREEDFISH_COACH

#include "ai/coordinator/creedfishcoachdiag.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <queue>
#include <set>
#include <tuple>

#include "ai/coreai.h"
#include "game/GameEnums.h"
#include "game/building.h"
#include "game/co.h"
#include "game/gamemap.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"
#include "game/unitpathfindingsystem.h"

namespace Coordinator
{
    namespace
    {
        static constexpr double DIAG_HP_FULL = 10.0;
        static constexpr qint32 DIAG_DEFAULT_CAP_LIMIT = 20;
        static constexpr qint32 DIAG_DEFAULT_CAP_RATE = 10;
        static constexpr qint32 DIAG_MAX_CO_SLOTS = 2;
        static constexpr qint32 DIAG_SCREEN_RADIUS = 2;
        static constexpr qint32 DIAG_CHOKEPOINT_MAX_NEIGHBORS = 2;
        static constexpr std::array<std::pair<qint32, qint32>, 4> ORTHO_DIRS = {{
            {1, 0}, {-1, 0}, {0, 1}, {0, -1},
        }};

        qint32 manhattanTile(TilePoint a, TilePoint b)
        {
            return std::abs(a.x - b.x) + std::abs(a.y - b.y);
        }

        MilliFunds unitCapitalMilli(Unit* pUnit)
        {
            if (pUnit == nullptr)
                return 0;
            const MilliFunds cost = toMilliFunds(pUnit->getUnitCosts());
            const double hp = std::max(0.0, static_cast<double>(pUnit->getHp()));
            return static_cast<MilliFunds>(std::llround(static_cast<double>(cost) * (hp / DIAG_HP_FULL)));
        }

        MilliFunds ledgerUnitCapitalMilli(const CoachUnitLedgerEntry & u)
        {
            return static_cast<MilliFunds>(std::llround(static_cast<double>(u.cost) * (u.hp / DIAG_HP_FULL)));
        }

        QString domainLabelForUnit(Unit* pUnit)
        {
            if (pUnit == nullptr)
                return QStringLiteral("GROUND");
            const qint32 ut = pUnit->getUnitType();
            if (ut == GameEnums::UnitType_Air)
                return QStringLiteral("AIR");
            if (ut == GameEnums::UnitType_Naval)
                return QStringLiteral("NAVAL");
            return QStringLiteral("GROUND");
        }

        bool isCapperUnit(Unit* pUnit)
        {
            return pUnit != nullptr && pUnit->getActionList().contains(CoreAI::ACTION_CAPTURE);
        }

        bool isResupplyUnit(Unit* pUnit)
        {
            if (pUnit == nullptr)
                return false;
            const QStringList acts = pUnit->getActionList();
            return acts.contains(CoreAI::ACTION_SUPPORTALL) ||
                   acts.contains(CoreAI::ACTION_SUPPORTALL_RATION) ||
                   acts.contains(CoreAI::ACTION_SUPPORTALL_RATION_MONEY) ||
                   acts.contains(CoreAI::ACTION_SUPPORTSINGLE) ||
                   acts.contains(CoreAI::ACTION_SUPPORTSINGLE_REPAIR) ||
                   acts.contains(CoreAI::ACTION_SUPPORTSINGLE_FREEREPAIR) ||
                   acts.contains(CoreAI::ACTION_SUPPORTSINGLE_SUPPLY);
        }

        bool isOwnOrAllyOwner(Player* pPlayer, GameMap* pMap, qint32 ownerId)
        {
            if (pPlayer == nullptr || pMap == nullptr || ownerId < 0)
                return false;
            if (ownerId == pPlayer->getPlayerID())
                return true;
            Player* pOther = pMap->getPlayer(ownerId);
            return pOther != nullptr && pPlayer->isAlly(pOther);
        }

        struct EnemyStrikerResult
        {
            qint32 count{0};
            MilliFunds totalCapitalMilli{0};
            std::vector<qint32> strikerIds;
        };

        EnemyStrikerResult countEnemyStrikersReachingTile(
            GameMap* pMap, Player* pPlayer, Unit* pTargetUnit, TilePoint dest,
            TilePoint vacatedOrigin, const CoachBoardLedger & ledger)
        {
            EnemyStrikerResult res;
            if (pMap == nullptr || pPlayer == nullptr || pTargetUnit == nullptr || !pMap->onMap(dest.x, dest.y))
                return res;

            const QPoint qDest(dest.x, dest.y);
            const QPoint qVacated(vacatedOrigin.x, vacatedOrigin.y);
            for (const auto & u : ledger.units)
            {
                Unit* pEnemy = pMap->getUnit(u.uniqueId);
                if (pEnemy == nullptr || pEnemy->getOwner() == nullptr ||
                    !pPlayer->isEnemy(pEnemy->getOwner()) || pEnemy->isStealthed(pPlayer))
                    continue;
                if (!pEnemy->hasWeapons() || pEnemy->getBaseDamage(pTargetUnit) <= 0.0)
                    continue;
                const QPoint ePos(u.tile.x, u.tile.y);
                const qint32 eMin = pEnemy->getMinRange(ePos);
                const qint32 eMax = pEnemy->getMaxRange(ePos);
                if (eMax <= 0)
                    continue;
                const qint32 directDist = manhattanTile(u.tile, dest);
                if (!pEnemy->canMoveAndFire(ePos))
                {
                    if (directDist >= eMin && directDist <= eMax)
                    {
                        ++res.count;
                        res.totalCapitalMilli += ledgerUnitCapitalMilli(u);
                        res.strikerIds.push_back(u.uniqueId);
                    }
                    continue;
                }
                const qint32 eMp = pEnemy->getMovementpoints(ePos);
                // Conservative unreachable lower-bound prune (min terrain step cost >= 1).
                if (directDist > eMp + eMax)
                    continue;
                UnitPathFindingSystem ePfs(pMap, pEnemy, pEnemy->getOwner());
                ePfs.setMovepoints(eMp);
                ePfs.explore();
                for (const QPoint & pt : ePfs.getAllNodePointsFast())
                {
                    const qint32 d = std::abs(pt.x() - dest.x) + std::abs(pt.y() - dest.y);
                    if (d < eMin || d > eMax || pt == qDest)
                        continue;
                    Unit* pOcc = pMap->getTerrain(pt.x(), pt.y())->getUnit();
                    if (pOcc == nullptr || pOcc == pEnemy || pt == qVacated)
                    {
                        ++res.count;
                        res.totalCapitalMilli += ledgerUnitCapitalMilli(u);
                        res.strikerIds.push_back(u.uniqueId);
                        break;
                    }
                }
            }
            return res;
        }

        qint32 minEtaToUnownedBuildings(const std::vector<qint32> & etaGrid, qint32 w,
                                        Player* pPlayer, GameMap* pMap,
                                        const CoachBoardLedger & ledger, bool productionOnly)
        {
            qint32 best = -1;
            for (const auto & b : ledger.buildings)
            {
                if (isOwnOrAllyOwner(pPlayer, pMap, b.ownerId))
                    continue;
                if (productionOnly && !b.isProductionSite)
                    continue;
                const qint32 idx = b.tile.y * w + b.tile.x;
                if (idx < 0 || idx >= static_cast<qint32>(etaGrid.size()))
                    continue;
                const qint32 eta = etaGrid[idx];
                if (eta >= 0 && (best < 0 || eta < best))
                    best = eta;
            }
            return best;
        }

        qint32 minEtaAdjacentOrOnUnownedBuildings(const std::vector<qint32> & etaGrid, qint32 w, qint32 h,
                                                  Player* pPlayer, GameMap* pMap,
                                                  const CoachBoardLedger & ledger)
        {
            qint32 best = -1;
            auto consider = [&](qint32 tx, qint32 ty) {
                if (tx < 0 || ty < 0 || tx >= w || ty >= h)
                    return;
                const qint32 eta = etaGrid[ty * w + tx];
                if (eta >= 0 && (best < 0 || eta < best))
                    best = eta;
            };
            for (const auto & b : ledger.buildings)
            {
                if (isOwnOrAllyOwner(pPlayer, pMap, b.ownerId))
                    continue;
                consider(b.tile.x, b.tile.y);
                for (const auto & [dx, dy] : ORTHO_DIRS)
                    consider(b.tile.x + dx, b.tile.y + dy);
            }
            return best;
        }
    }

    qint32 FrontClusterPartition::frontAt(TilePoint pt) const
    {
        if (pt.x < 0 || pt.y < 0 || pt.x >= width || pt.y >= height)
            return -1;
        const std::size_t idx =
            static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(pt.x);
        return idx < tileFrontId.size() ? tileFrontId[idx] : -1;
    }

    std::vector<qint32> computeTurnSteppedEtaGrid(GameMap* pMap, Unit* pUnit, TilePoint start)
    {
        std::vector<qint32> turnsOut;
        if (pMap == nullptr || pUnit == nullptr || !pMap->onMap(start.x, start.y))
            return turnsOut;
        const qint32 w = pMap->getMapWidth();
        const qint32 h = pMap->getMapHeight();
        const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
        turnsOut.assign(total, -1);

        const qint32 mp = pUnit->getMovementpoints(QPoint(start.x, start.y));
        if (mp <= 0)
        {
            turnsOut[static_cast<std::size_t>(start.y) * static_cast<std::size_t>(w) +
                     static_cast<std::size_t>(start.x)] = 0;
            return turnsOut;
        }

        using State = std::tuple<qint32, qint32, qint32>;
        constexpr qint32 INF_VAL = std::numeric_limits<qint32>::max();
        std::vector<std::pair<qint32, qint32>> best(total, {INF_VAL, INF_VAL});
        std::priority_queue<State, std::vector<State>, std::greater<State>> pq;

        const qint32 startIdx = start.y * w + start.x;
        best[static_cast<std::size_t>(startIdx)] = {0, 0};
        pq.emplace(0, 0, startIdx);

        while (!pq.empty())
        {
            const auto [curTurns, curMp, idx] = pq.top();
            pq.pop();
            if (std::make_pair(curTurns, curMp) > best[static_cast<std::size_t>(idx)])
                continue;
            const qint32 cx = idx % w;
            const qint32 cy = idx / w;
            for (const auto & [dx, dy] : ORTHO_DIRS)
            {
                const qint32 nx = cx + dx;
                const qint32 ny = cy + dy;
                if (nx < 0 || ny < 0 || nx >= w || ny >= h)
                    continue;
                const qint32 stepCost = pUnit->getMovementCosts(nx, ny, cx, cy);
                if (stepCost <= 0 || stepCost > mp)
                    continue;
                // Leftover MP cannot carry into a tile whose cost exceeds remaining turn MP.
                qint32 nextTurns = curTurns;
                qint32 nextMp = curMp + stepCost;
                if (curTurns == 0)
                {
                    nextTurns = 1;
                    nextMp = stepCost;
                }
                else if (nextMp > mp)
                {
                    nextTurns = curTurns + 1;
                    nextMp = stepCost;
                }
                const qint32 nIdx = ny * w + nx;
                const auto cand = std::make_pair(nextTurns, nextMp);
                if (cand < best[static_cast<std::size_t>(nIdx)])
                {
                    best[static_cast<std::size_t>(nIdx)] = cand;
                    pq.emplace(nextTurns, nextMp, nIdx);
                }
            }
        }

        for (std::size_t i = 0; i < total; ++i)
        {
            if (best[i].first < INF_VAL)
                turnsOut[i] = best[i].first;
        }
        return turnsOut;
    }

    FrontClusterPartition buildFrontClusterPartition(GameMap* pMap, Player* pPlayer,
                                                     const CoachBoardLedger & ledger)
    {
        FrontClusterPartition part;
        if (pMap == nullptr)
            return part;
        part.width = pMap->getMapWidth();
        part.height = pMap->getMapHeight();
        const qint32 total = part.width * part.height;
        part.tileFrontId.assign(static_cast<std::size_t>(total), -1);

        Unit* pLandProbe = nullptr;
        for (const auto & u : ledger.units)
        {
            if (Unit* pU = pMap->getUnit(u.uniqueId); isCapperUnit(pU))
            {
                pLandProbe = pU;
                break;
            }
        }
        auto isLandPassable = [&](qint32 nx, qint32 ny, qint32 cx, qint32 cy) -> bool {
            Terrain* pT = pMap->getTerrain(nx, ny);
            if (pT == nullptr)
                return false;
            if (pLandProbe != nullptr)
                return pLandProbe->getMovementCosts(nx, ny, cx, cy) > 0;
            return pT->getTerrainGroup() > 0;
        };

        std::vector<qint32> compOfTile(static_cast<std::size_t>(total), -1);
        qint32 nextComp = 0;
        std::queue<TilePoint> q;
        for (qint32 y = 0; y < part.height; ++y)
        {
            for (qint32 x = 0; x < part.width; ++x)
            {
                const qint32 idx = y * part.width + x;
                if (compOfTile[static_cast<std::size_t>(idx)] >= 0)
                    continue;
                if (!isLandPassable(x, y, x, y))
                    continue;
                const qint32 cid = nextComp++;
                compOfTile[static_cast<std::size_t>(idx)] = cid;
                q.push({x, y});
                while (!q.empty())
                {
                    const TilePoint cur = q.front();
                    q.pop();
                    for (const auto & [dx, dy] : ORTHO_DIRS)
                    {
                        const qint32 nx = cur.x + dx;
                        const qint32 ny = cur.y + dy;
                        if (nx < 0 || ny < 0 || nx >= part.width || ny >= part.height)
                            continue;
                        const qint32 nIdx = ny * part.width + nx;
                        if (compOfTile[static_cast<std::size_t>(nIdx)] >= 0)
                            continue;
                        if (isLandPassable(nx, ny, cur.x, cur.y))
                        {
                            compOfTile[static_cast<std::size_t>(nIdx)] = cid;
                            q.push({nx, ny});
                        }
                    }
                }
            }
        }

        // Only components that contain at least one building become deterministic FrontClusterInfo entries.
        std::map<qint32, qint32> compToFront;
        for (const auto & b : ledger.buildings)
        {
            const qint32 idx = b.tile.y * part.width + b.tile.x;
            qint32 cid = (idx >= 0 && idx < total) ? compOfTile[static_cast<std::size_t>(idx)] : -1;
            if (cid < 0)
                cid = -(idx + 1);
            auto it = compToFront.find(cid);
            if (it == compToFront.end())
            {
                const qint32 fid = static_cast<qint32>(part.fronts.size());
                compToFront[cid] = fid;
                FrontClusterInfo info;
                info.frontId = fid;
                part.fronts.push_back(std::move(info));
                it = compToFront.find(cid);
            }
            FrontClusterInfo & front = part.fronts[static_cast<std::size_t>(it->second)];
            ++front.totalProperties;
            const bool owned = isOwnOrAllyOwner(pPlayer, pMap, b.ownerId);
            if (!owned)
                ++front.unownedProperties;
            if (b.isProductionSite)
            {
                ++front.totalProductionSites;
                if (!owned)
                    ++front.unownedProductionSites;
            }
            front.propertyTiles.push_back(b.tile);
        }

        for (qint32 i = 0; i < total; ++i)
        {
            const qint32 cid = compOfTile[static_cast<std::size_t>(i)];
            if (auto it = compToFront.find(cid); it != compToFront.end())
                part.tileFrontId[static_cast<std::size_t>(i)] = it->second;
        }
        for (const auto & b : ledger.buildings)
        {
            const qint32 idx = b.tile.y * part.width + b.tile.x;
            if (idx >= 0 && idx < total && part.tileFrontId[static_cast<std::size_t>(idx)] < 0)
            {
                if (auto it = compToFront.find(-(idx + 1)); it != compToFront.end())
                    part.tileFrontId[static_cast<std::size_t>(idx)] = it->second;
            }
        }
        return part;
    }

    FootprintDiagnostics computeFootprintDiagnostics(
        GameMap* pMap, Player* pPlayer, Unit* pUnit, TilePoint dest,
        const QString & actionId, qint32 capturePointsLimit,
        const std::vector<TilePoint> & plannedDropTiles,
        const CoachBoardLedger & ledger, const FrontClusterPartition & fronts)
    {
        FootprintDiagnostics diag;
        if (pMap == nullptr || pPlayer == nullptr || pUnit == nullptr || !pMap->onMap(dest.x, dest.y))
            return diag;

        const qint32 w = pMap->getMapWidth();
        const qint32 h = pMap->getMapHeight();
        const QPoint qDest(dest.x, dest.y);
        const TilePoint unitOrigin{pUnit->Unit::getX(), pUnit->Unit::getY()};

        diag.valid = true;
        diag.unitType = pUnit->getUnitID();
        diag.unitDomain = domainLabelForUnit(pUnit);
        diag.dest = dest;

        const bool armed = pUnit->hasWeapons();
        diag.minRange = armed ? pUnit->getMinRange(qDest) : 0;
        diag.maxRange = armed ? pUnit->getMaxRange(qDest) : 0;
        diag.canMoveAndFire = armed && pUnit->canMoveAndFire(qDest);

        Terrain* pDestTerrain = pMap->getTerrain(dest.x, dest.y);
        if (pDestTerrain != nullptr)
        {
            diag.terrainDefenseStarsAtDest = pDestTerrain->getDefense(pUnit);
            if (Building* pBldg = pDestTerrain->getBuilding(); pBldg != nullptr)
            {
                const qint32 bOwner = pBldg->getOwner() != nullptr ? pBldg->getOwner()->getPlayerID() : NO_OWNER;
                diag.destBuildingId = pBldg->getBuildingID();
                diag.destBuildingOwner = bOwner;
                diag.destIsProductionSite = pBldg->isProductionBuilding();
                diag.destIsHq = pBldg->isHq();
                diag.destIsStrategicStructure = (pBldg->getOffensiveBonus() > 0 ||
                                                 pBldg->getDefensiveBonus() > 0 ||
                                                 pBldg->getVisionBonus() > 0 ||
                                                 !pBldg->getActionList().isEmpty());
                diag.onRepairBuilding = isOwnOrAllyOwner(pPlayer, pMap, bOwner) && pBldg->canRepair(pUnit);
                if (!isOwnOrAllyOwner(pPlayer, pMap, bOwner))
                {
                    const qint32 capLimit = capturePointsLimit > 0 ? capturePointsLimit : DIAG_DEFAULT_CAP_LIMIT;
                    const qint32 existingCap = (dest == unitOrigin) ? pUnit->getCapturePoints() : 0;
                    diag.destRemainingCapPoints = std::max<qint32>(0, capLimit - existingCap);
                }
            }
        }
        if (dest != unitOrigin && pUnit->getCapturePoints() > 0)
            diag.abandonedPartialCapPoints = pUnit->getCapturePoints();

        for (const auto & [dx, dy] : ORTHO_DIRS)
        {
            const qint32 nx = dest.x + dx;
            const qint32 ny = dest.y + dy;
            if (pMap->onMap(nx, ny) && pUnit->getMovementCosts(nx, ny, dest.x, dest.y) > 0)
                ++diag.orthogonalPassableNeighbors;
        }

        // Threat & coverage footprint (both static firing arc and 1-turn move+fire projection for directs).
        if (armed && diag.maxRange > 0)
        {
            const qint32 yMin = std::max<qint32>(0, dest.y - diag.maxRange);
            const qint32 yMax = std::min<qint32>(h - 1, dest.y + diag.maxRange);
            const qint32 xMin = std::max<qint32>(0, dest.x - diag.maxRange);
            const qint32 xMax = std::min<qint32>(w - 1, dest.x + diag.maxRange);
            for (qint32 y = yMin; y <= yMax; ++y)
            {
                for (qint32 x = xMin; x <= xMax; ++x)
                {
                    const qint32 d = std::abs(x - dest.x) + std::abs(y - dest.y);
                    if (d >= diag.minRange && d <= diag.maxRange)
                        ++diag.coveredBoardTilesCount;
                }
            }

            std::vector<QPoint> fireOrigins;
            if (diag.canMoveAndFire)
            {
                UnitPathFindingSystem pfs(pMap, pUnit, pPlayer);
                pfs.setStartPoint(dest.x, dest.y);
                pfs.setMovepoints(pUnit->getMovementpoints(qDest));
                pfs.explore();
                fireOrigins = pfs.getAllNodePointsFast();
                if (std::ranges::find(fireOrigins, qDest) == fireOrigins.end())
                    fireOrigins.push_back(qDest);
            }
            else
            {
                fireOrigins.push_back(qDest);
            }

            if (diag.canMoveAndFire)
            {
                std::vector<std::uint8_t> tileHit(static_cast<std::size_t>(w * h), 0);
                for (const QPoint & orig : fireOrigins)
                {
                    const qint32 oyMin = std::max<qint32>(0, orig.y() - diag.maxRange);
                    const qint32 oyMax = std::min<qint32>(h - 1, orig.y() + diag.maxRange);
                    const qint32 oxMin = std::max<qint32>(0, orig.x() - diag.maxRange);
                    const qint32 oxMax = std::min<qint32>(w - 1, orig.x() + diag.maxRange);
                    for (qint32 y = oyMin; y <= oyMax; ++y)
                    {
                        for (qint32 x = oxMin; x <= oxMax; ++x)
                        {
                            const qint32 d = std::abs(x - orig.x()) + std::abs(y - orig.y());
                            if (d >= diag.minRange && d <= diag.maxRange)
                                tileHit[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                        static_cast<std::size_t>(x)] = 1;
                        }
                    }
                }
                for (const std::uint8_t hit : tileHit)
                    diag.threatenedTilesCount += hit;
                for (const auto & b : ledger.buildings)
                {
                    if (tileHit[static_cast<std::size_t>(b.tile.y) * static_cast<std::size_t>(w) +
                                static_cast<std::size_t>(b.tile.x)] != 0)
                        ++diag.contestedPropsCoveredCount;
                }
            }
            else
            {
                diag.threatenedTilesCount = diag.coveredBoardTilesCount;
                for (const auto & b : ledger.buildings)
                {
                    const qint32 d = manhattanTile(b.tile, dest);
                    if (d >= diag.minRange && d <= diag.maxRange)
                        ++diag.contestedPropsCoveredCount;
                }
            }

            for (const auto & u : ledger.units)
            {
                Unit* pEnemy = pMap->getUnit(u.uniqueId);
                if (pEnemy == nullptr || pEnemy->getOwner() == nullptr ||
                    !pPlayer->isEnemy(pEnemy->getOwner()) || pEnemy->isStealthed(pPlayer))
                    continue;
                if (pUnit->getBaseDamage(pEnemy) <= 0.0)
                    continue;
                for (const QPoint & orig : fireOrigins)
                {
                    const qint32 d = std::abs(orig.x() - u.tile.x) + std::abs(orig.y() - u.tile.y);
                    if (d >= diag.minRange && d <= diag.maxRange)
                    {
                        ++diag.threatenedEnemiesCount;
                        diag.threatenedEnemyCapitalMilli += ledgerUnitCapitalMilli(u);
                        break;
                    }
                }
            }
        }

        // Incoming enemy strikers & friendly screening / chokepoint value.
        const EnemyStrikerResult incoming =
            countEnemyStrikersReachingTile(pMap, pPlayer, pUnit, dest, unitOrigin, ledger);
        diag.enemyStrikersReachingDestCount = incoming.count;
        diag.enemyStrikersTotalCapitalMilli = incoming.totalCapitalMilli;

        bool ownPropNearby = false;
        for (const auto & b : ledger.buildings)
        {
            if (isOwnOrAllyOwner(pPlayer, pMap, b.ownerId) && manhattanTile(b.tile, dest) <= DIAG_SCREEN_RADIUS)
            {
                ownPropNearby = true;
                break;
            }
        }
        for (const auto & u : ledger.units)
        {
            if (u.uniqueId == pUnit->getUniqueID())
                continue;
            if (!isOwnOrAllyOwner(pPlayer, pMap, u.ownerId))
                continue;
            const qint32 d = manhattanTile(u.tile, dest);
            if (d > DIAG_SCREEN_RADIUS)
                continue;
            Unit* pAlly = pMap->getUnit(u.uniqueId);
            if (pAlly == nullptr)
                continue;
            const QPoint aPos(u.tile.x, u.tile.y);
            const bool allyIsIndirect = pAlly->hasWeapons() && !pAlly->canMoveAndFire(aPos) && pAlly->getMaxRange(aPos) > 1;
            const bool allyIsCapper = isCapperUnit(pAlly);
            const bool allyIsTransport = pAlly->getLoadingPlace() > 0;
            if (allyIsIndirect || allyIsCapper || allyIsTransport)
            {
                ++diag.friendlyUnitsScreenedCount;
                diag.friendlyScreenedCapitalMilli += ledgerUnitCapitalMilli(u);
            }
        }
        diag.blocksEnemyPathToOwnPropOrIndirect =
            (diag.enemyStrikersReachingDestCount > 0) &&
            (diag.friendlyUnitsScreenedCount > 0 || ownPropNearby);

        // Capture phase exact turn-stepped ETAs.
        diag.canCapture = isCapperUnit(pUnit);
        diag.loadingPlace = pUnit->getLoadingPlace();
        diag.isTransporter = (diag.loadingPlace > 0);
        diag.cargoCount = pUnit->getLoadedUnitCount();
        diag.canResupply = isResupplyUnit(pUnit);

        const bool needEtaGrid = diag.canCapture || diag.isTransporter || diag.canResupply ||
            actionId == CoreAI::ACTION_LOAD || actionId == CoreAI::ACTION_UNLOAD;
        std::vector<qint32> destEtaGrid;
        if (needEtaGrid)
            destEtaGrid = computeTurnSteppedEtaGrid(pMap, pUnit, dest);

        if (diag.canCapture && !destEtaGrid.empty())
        {
            diag.nearestUnownedFactoryTurnSteppedEta =
                minEtaToUnownedBuildings(destEtaGrid, w, pPlayer, pMap, ledger, true);
            diag.nearestUnownedPropTurnSteppedEta =
                minEtaToUnownedBuildings(destEtaGrid, w, pPlayer, pMap, ledger, false);
        }

        // Transport, cargo, resupply, staging & drops.
        if (diag.isTransporter)
        {
            for (qint32 ci = 0; ci < diag.cargoCount; ++ci)
            {
                if (Unit* pCargo = pUnit->getLoadedUnit(ci); pCargo != nullptr)
                {
                    diag.loadedPassengerIds.push_back(pCargo->getUniqueID());
                    diag.loadedCargoCapitalMilli += unitCapitalMilli(pCargo);
                }
            }
        }
        if (diag.isTransporter || diag.canResupply)
        {
            for (const auto & u : ledger.units)
            {
                if (u.uniqueId == pUnit->getUniqueID() || !isOwnOrAllyOwner(pPlayer, pMap, u.ownerId))
                    continue;
                if (manhattanTile(u.tile, dest) != 1)
                    continue;
                Unit* pAlly = pMap->getUnit(u.uniqueId);
                if (pAlly == nullptr)
                    continue;
                if (diag.isTransporter && pUnit->canTransportUnit(pAlly, true))
                    ++diag.adjacentCompatibleCappersOrCargo;
                if (diag.canResupply)
                {
                    const bool needsSupply =
                        (pAlly->getMaxFuel() > 0 && pAlly->getFuel() < pAlly->getMaxFuel()) ||
                        (pAlly->getMaxAmmo1() > 0 && pAlly->getAmmo1() < pAlly->getMaxAmmo1()) ||
                        (pAlly->getMaxAmmo2() > 0 && pAlly->getAmmo2() < pAlly->getMaxAmmo2()) ||
                        (pAlly->getHp() < DIAG_HP_FULL);
                    if (needsSupply)
                    {
                        ++diag.adjacentResuppliedAlliesCount;
                        diag.resuppliedAlliesCapitalMilli += ledgerUnitCapitalMilli(u);
                    }
                }
            }
            if (!destEtaGrid.empty())
                diag.minTurnSteppedEtaToUnownedFront =
                    minEtaAdjacentOrOnUnownedBuildings(destEtaGrid, w, h, pPlayer, pMap, ledger);
        }

        // ACTION_LOAD or passenger boarding/approaching a transporter: walk ETA vs ferry ETA.
        if (actionId == CoreAI::ACTION_LOAD || (diag.canCapture && !diag.isTransporter))
        {
            const std::vector<qint32> walkEtaGrid =
                !destEtaGrid.empty() ? destEtaGrid : computeTurnSteppedEtaGrid(pMap, pUnit, unitOrigin);
            diag.passengerWalkEtaToNearestUnownedProp =
                minEtaToUnownedBuildings(walkEtaGrid, w, pPlayer, pMap, ledger, false);

            Unit* pTargetTrans = nullptr;
            if (pDestTerrain != nullptr && pDestTerrain->getUnit() != nullptr &&
                pDestTerrain->getUnit() != pUnit && pDestTerrain->getUnit()->getLoadingPlace() > 0 &&
                pDestTerrain->getUnit()->canTransportUnit(pUnit, true))
            {
                pTargetTrans = pDestTerrain->getUnit();
            }
            else if (actionId != CoreAI::ACTION_LOAD)
            {
                qint32 bestDist = std::numeric_limits<qint32>::max();
                for (const auto & u : ledger.units)
                {
                    if (!isOwnOrAllyOwner(pPlayer, pMap, u.ownerId))
                        continue;
                    Unit* pCand = pMap->getUnit(u.uniqueId);
                    if (pCand != nullptr && pCand->getLoadingPlace() > 0 && pCand->canTransportUnit(pUnit, true))
                    {
                        const qint32 d = manhattanTile(u.tile, dest);
                        if (d <= DIAG_SCREEN_RADIUS && d < bestDist)
                        {
                            bestDist = d;
                            pTargetTrans = pCand;
                        }
                    }
                }
            }
            if (pTargetTrans != nullptr)
            {
                const TilePoint transPos{pTargetTrans->Unit::getX(), pTargetTrans->Unit::getY()};
                const auto transEtaGrid = computeTurnSteppedEtaGrid(pMap, pTargetTrans, transPos);
                const qint32 ferryFrontEta =
                    minEtaAdjacentOrOnUnownedBuildings(transEtaGrid, w, h, pPlayer, pMap, ledger);
                if (ferryFrontEta >= 0)
                {
                    // Boarding takes the current turn; unloading occurs on the transport's arrival turn + 1.
                    diag.transportDropEtaToNearestUnownedProp = ferryFrontEta + 1;
                    if (diag.passengerWalkEtaToNearestUnownedProp >= 0)
                        diag.ferryTurnsSaved =
                            diag.passengerWalkEtaToNearestUnownedProp - diag.transportDropEtaToNearestUnownedProp;
                }
            }
        }

        // ACTION_UNLOAD planned drops (human drops enriched post-action via enrichUnloadDropDiagnostics).
        if (!plannedDropTiles.empty())
        {
            diag.dropTilesSelected = plannedDropTiles;
            Unit* pFirstCargo = diag.cargoCount > 0 ? pUnit->getLoadedUnit(0) : nullptr;
            for (const TilePoint dt : plannedDropTiles)
            {
                if (!pMap->onMap(dt.x, dt.y))
                    continue;
                if (pFirstCargo != nullptr)
                {
                    const auto cargoEta = computeTurnSteppedEtaGrid(pMap, pFirstCargo, dt);
                    const qint32 toProp = minEtaToUnownedBuildings(cargoEta, w, pPlayer, pMap, ledger, false);
                    if (toProp >= 0 && (diag.droppedPassengerTurnSteppedEtaToTargetProp < 0 ||
                                        toProp < diag.droppedPassengerTurnSteppedEtaToTargetProp))
                        diag.droppedPassengerTurnSteppedEtaToTargetProp = toProp;
                    const auto dropRisk =
                        countEnemyStrikersReachingTile(pMap, pPlayer, pFirstCargo, dt, unitOrigin, ledger);
                    diag.dropTileEnemyStrikersCount += dropRisk.count;
                }
            }
        }

        // Empty transport staging diagnostics (rendezvous with capper / open factory / exposed chokepoint).
        if (diag.isTransporter && diag.cargoCount == 0 && !destEtaGrid.empty())
        {
            for (const auto & u : ledger.units)
            {
                if (u.uniqueId == pUnit->getUniqueID() || !isOwnOrAllyOwner(pPlayer, pMap, u.ownerId))
                    continue;
                Unit* pAlly = pMap->getUnit(u.uniqueId);
                if (pAlly == nullptr || !isCapperUnit(pAlly) || !pUnit->canTransportUnit(pAlly, true))
                    continue;
                auto checkTile = [&](qint32 tx, qint32 ty) {
                    if (tx < 0 || ty < 0 || tx >= w || ty >= h)
                        return;
                    const qint32 eta = destEtaGrid[static_cast<std::size_t>(ty) * static_cast<std::size_t>(w) +
                                                   static_cast<std::size_t>(tx)];
                    if (eta >= 0 && (diag.turnSteppedEtaFromDestToNearestFriendlyCapper < 0 ||
                                     eta < diag.turnSteppedEtaFromDestToNearestFriendlyCapper))
                        diag.turnSteppedEtaFromDestToNearestFriendlyCapper = eta;
                };
                checkTile(u.tile.x, u.tile.y);
                for (const auto & [dx, dy] : ORTHO_DIRS)
                    checkTile(u.tile.x + dx, u.tile.y + dy);
            }
            for (const auto & b : ledger.buildings)
            {
                if (!b.isProductionSite || !isOwnOrAllyOwner(pPlayer, pMap, b.ownerId))
                    continue;
                if (pMap->getTerrain(b.tile.x, b.tile.y)->getUnit() != nullptr)
                    continue;
                auto checkTile = [&](qint32 tx, qint32 ty) {
                    if (tx < 0 || ty < 0 || tx >= w || ty >= h)
                        return;
                    const qint32 eta = destEtaGrid[static_cast<std::size_t>(ty) * static_cast<std::size_t>(w) +
                                                   static_cast<std::size_t>(tx)];
                    if (eta >= 0 && (diag.turnSteppedEtaFromDestToNearestOpenFactory < 0 ||
                                     eta < diag.turnSteppedEtaFromDestToNearestOpenFactory))
                        diag.turnSteppedEtaFromDestToNearestOpenFactory = eta;
                };
                checkTile(b.tile.x, b.tile.y);
                for (const auto & [dx, dy] : ORTHO_DIRS)
                    checkTile(b.tile.x + dx, b.tile.y + dy);
            }
            diag.onChokepointOrExposedCoast =
                (diag.orthogonalPassableNeighbors <= DIAG_CHOKEPOINT_MAX_NEIGHBORS) ||
                (diag.enemyStrikersReachingDestCount > 0);
        }

        (void)fronts;
        return diag;
    }

    void enrichUnloadDropDiagnostics(GameMap* pMap, Player* pPlayer,
                                     const std::vector<qint32> & droppedUnitIds,
                                     const CoachBoardLedger & afterLedger,
                                     FootprintDiagnostics & diag)
    {
        if (pMap == nullptr || pPlayer == nullptr || droppedUnitIds.empty())
            return;
        const qint32 w = pMap->getMapWidth();
        diag.dropTilesSelected.clear();
        diag.droppedPassengerTurnSteppedEtaToTargetProp = -1;
        diag.dropTileEnemyStrikersCount = 0;

        for (const qint32 uid : droppedUnitIds)
        {
            Unit* pDropped = pMap->getUnit(uid);
            if (pDropped == nullptr)
                continue;
            const TilePoint dt{pDropped->Unit::getX(), pDropped->Unit::getY()};
            diag.dropTilesSelected.push_back(dt);
            const auto cargoEta = computeTurnSteppedEtaGrid(pMap, pDropped, dt);
            const qint32 toProp = minEtaToUnownedBuildings(cargoEta, w, pPlayer, pMap, afterLedger, false);
            if (toProp >= 0 && (diag.droppedPassengerTurnSteppedEtaToTargetProp < 0 ||
                                toProp < diag.droppedPassengerTurnSteppedEtaToTargetProp))
                diag.droppedPassengerTurnSteppedEtaToTargetProp = toProp;
            const auto dropRisk = countEnemyStrikersReachingTile(pMap, pPlayer, pDropped, dt, INVALID_TILE, afterLedger);
            diag.dropTileEnemyStrikersCount += dropRisk.count;
        }
    }

    std::vector<FrontCaptureScheduleEntry> computeFrontCaptureSchedule(
        GameMap* pMap, Player* pPlayer, qint32 currentDay, qint32 capturePointsLimit,
        const std::map<qint32, TilePoint> & unitPosOverrides,
        const CoachBoardLedger & ledger, const FrontClusterPartition & fronts)
    {
        std::vector<FrontCaptureScheduleEntry> result;
        if (pMap == nullptr || pPlayer == nullptr)
            return result;

        const qint32 w = pMap->getMapWidth();
        const qint32 h = pMap->getMapHeight();
        const qint32 capLimit = capturePointsLimit > 0 ? capturePointsLimit : DIAG_DEFAULT_CAP_LIMIT;
        const qint32 fullCapTurns = (capLimit + DIAG_DEFAULT_CAP_RATE - 1) / DIAG_DEFAULT_CAP_RATE;

        struct LiveCapperEta
        {
            qint32 unitId{NO_UNIT};
            Unit* pUnit{nullptr};
            TilePoint pos{INVALID_TILE};
            std::vector<qint32> etaGrid;
        };
        std::vector<LiveCapperEta> cappers;
        struct LiveTransportEta
        {
            qint32 unitId{NO_UNIT};
            Unit* pUnit{nullptr};
            TilePoint pos{INVALID_TILE};
            std::vector<qint32> etaGrid;
        };
        std::vector<LiveTransportEta> transports;

        for (const auto & u : ledger.units)
        {
            if (!isOwnOrAllyOwner(pPlayer, pMap, u.ownerId))
                continue;
            Unit* pU = pMap->getUnit(u.uniqueId);
            if (pU == nullptr)
                continue;
            TilePoint pos = u.tile;
            if (auto it = unitPosOverrides.find(u.uniqueId); it != unitPosOverrides.end() && pMap->onMap(it->second.x, it->second.y))
                pos = it->second;
            if (isCapperUnit(pU))
                cappers.push_back({u.uniqueId, pU, pos, computeTurnSteppedEtaGrid(pMap, pU, pos)});
            if (pU->getLoadingPlace() > 0)
                transports.push_back({u.uniqueId, pU, pos, computeTurnSteppedEtaGrid(pMap, pU, pos)});
        }

        for (const auto & f : fronts.fronts)
        {
            FrontCaptureScheduleEntry entry;
            entry.frontId = f.frontId;
            entry.totalProperties = f.totalProperties;
            entry.unownedProperties = f.unownedProperties;
            entry.unownedProductionSites = f.unownedProductionSites;
            if (f.unownedProperties == 0)
            {
                entry.earliestCaptureDay = currentDay;
                entry.fullControlDay = currentDay;
                result.push_back(std::move(entry));
                continue;
            }

            std::vector<qint32> propCapDays;
            for (const TilePoint pt : f.propertyTiles)
            {
                Building* pBldg = pMap->getTerrain(pt.x, pt.y)->getBuilding();
                if (pBldg == nullptr)
                    continue;
                const qint32 ownerId = pBldg->getOwner() != nullptr ? pBldg->getOwner()->getPlayerID() : NO_OWNER;
                if (isOwnOrAllyOwner(pPlayer, pMap, ownerId))
                    continue;

                qint32 bestTurns = -1;
                for (const auto & cap : cappers)
                {
                    const qint32 eta = cap.etaGrid[static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(w) +
                                                   static_cast<std::size_t>(pt.x)];
                    if (eta < 0)
                        continue;
                    const qint32 remCap = (cap.pos == pt && cap.pUnit != nullptr)
                        ? std::max<qint32>(0, capLimit - cap.pUnit->getCapturePoints())
                        : capLimit;
                    const qint32 capTurns = std::max<qint32>(1, (remCap + DIAG_DEFAULT_CAP_RATE - 1) / DIAG_DEFAULT_CAP_RATE);
                    const qint32 finishTurns = eta + capTurns - 1;
                    if (bestTurns < 0 || finishTurns < bestTurns)
                        bestTurns = finishTurns;
                }
                // Check transport ferry arrival for properties unreachable on foot or faster by transport.
                for (const auto & tr : transports)
                {
                    qint32 dropEta = -1;
                    auto checkDrop = [&](qint32 tx, qint32 ty) {
                        if (tx < 0 || ty < 0 || tx >= w || ty >= h)
                            return;
                        const qint32 e = tr.etaGrid[static_cast<std::size_t>(ty) * static_cast<std::size_t>(w) +
                                                    static_cast<std::size_t>(tx)];
                        if (e >= 0 && (dropEta < 0 || e < dropEta))
                            dropEta = e;
                    };
                    checkDrop(pt.x, pt.y);
                    for (const auto & [dx, dy] : ORTHO_DIRS)
                        checkDrop(pt.x + dx, pt.y + dy);
                    if (dropEta < 0)
                        continue;

                    qint32 passengerId = NO_UNIT;
                    qint32 boardWait = -1;
                    qint32 walkEta = -1;
                    for (qint32 ci = 0; ci < tr.pUnit->getLoadedUnitCount(); ++ci)
                    {
                        if (Unit* pCargo = tr.pUnit->getLoadedUnit(ci); isCapperUnit(pCargo))
                        {
                            passengerId = pCargo->getUniqueID();
                            boardWait = 0;
                            break;
                        }
                    }
                    if (boardWait < 0)
                    {
                        for (const auto & cap : cappers)
                        {
                            if (!tr.pUnit->canTransportUnit(cap.pUnit, true))
                                continue;
                            const qint32 toTr = cap.etaGrid[static_cast<std::size_t>(tr.pos.y) * static_cast<std::size_t>(w) +
                                                            static_cast<std::size_t>(tr.pos.x)];
                            if (toTr >= 0 && (boardWait < 0 || toTr < boardWait))
                            {
                                boardWait = toTr;
                                passengerId = cap.unitId;
                                walkEta = cap.etaGrid[static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(w) +
                                                      static_cast<std::size_t>(pt.x)];
                            }
                        }
                    }
                    if (boardWait >= 0)
                    {
                        const qint32 ferryDropEta = boardWait + dropEta + 1;
                        const qint32 ferryFinish = ferryDropEta + fullCapTurns - 1;
                        if (bestTurns < 0 || ferryFinish < bestTurns)
                        {
                            bestTurns = ferryFinish;
                            const qint32 saved = (walkEta >= 0) ? (walkEta - ferryDropEta) : 0;
                            bool alreadyRecorded = false;
                            for (const auto & fa : entry.ferryAssignments)
                            {
                                if (fa.transportId == tr.unitId && fa.passengerId == passengerId)
                                {
                                    alreadyRecorded = true;
                                    break;
                                }
                            }
                            if (!alreadyRecorded)
                            {
                                entry.ferryAssignments.push_back(
                                    {tr.unitId, passengerId, f.frontId, walkEta, ferryDropEta, saved});
                            }
                        }
                    }
                }
                if (bestTurns >= 0)
                    propCapDays.push_back(currentDay + bestTurns);
            }

            if (!propCapDays.empty())
            {
                std::ranges::sort(propCapDays);
                entry.earliestCaptureDay = propCapDays.front();
                if (static_cast<qint32>(propCapDays.size()) >= f.unownedProperties)
                {
                    // Multiple unowned properties on one front with fewer cappers serialize across turns.
                    const qint32 activeCappers = std::max<qint32>(1, static_cast<qint32>(cappers.size()));
                    const qint32 extraWaves = (f.unownedProperties - 1) / activeCappers;
                    entry.fullControlDay = propCapDays.back() + extraWaves * fullCapTurns;
                }
            }
            result.push_back(std::move(entry));
        }
        return result;
    }

    TeamPhaseSummary computeTeamPhaseSummary(
        GameMap* pMap, Player* pPlayer,
        const std::map<qint32, TilePoint> & unitPosOverrides,
        const CoachBoardLedger & ledger, const FrontClusterPartition & fronts)
    {
        TeamPhaseSummary summary;
        if (pMap == nullptr || pPlayer == nullptr)
            return summary;
        summary.valid = true;

        struct OwnUnitEval
        {
            qint32 unitId{NO_UNIT};
            Unit* pUnit{nullptr};
            TilePoint pos{INVALID_TILE};
            TilePoint origPos{INVALID_TILE};
            MilliFunds capital{0};
            MilliFunds cost{0};
            QString domain;
            bool armed{false};
            bool isTransporter{false};
            bool isCapper{false};
            EnemyStrikerResult incoming;
        };

        std::vector<OwnUnitEval> ownUnits;
        MilliFunds totalOwnCost = 0;
        for (const auto & u : ledger.units)
        {
            if (!isOwnOrAllyOwner(pPlayer, pMap, u.ownerId))
                continue;
            Unit* pU = pMap->getUnit(u.uniqueId);
            if (pU == nullptr)
                continue;
            TilePoint pos = u.tile;
            if (auto it = unitPosOverrides.find(u.uniqueId); it != unitPosOverrides.end() && pMap->onMap(it->second.x, it->second.y))
                pos = it->second;
            OwnUnitEval ev;
            ev.unitId = u.uniqueId;
            ev.pUnit = pU;
            ev.pos = pos;
            ev.origPos = u.tile;
            ev.capital = ledgerUnitCapitalMilli(u);
            ev.cost = u.cost;
            ev.domain = domainLabelForUnit(pU);
            ev.armed = pU->hasWeapons() && pU->getMaxRange(QPoint(pos.x, pos.y)) > 0;
            ev.isTransporter = pU->getLoadingPlace() > 0;
            ev.isCapper = isCapperUnit(pU);
            ev.incoming = countEnemyStrikersReachingTile(pMap, pPlayer, pU, pos, u.tile, ledger);
            totalOwnCost += ev.cost;
            ownUnits.push_back(std::move(ev));
        }

        const MilliFunds meanCost = ownUnits.empty() ? 0 : (totalOwnCost / static_cast<MilliFunds>(ownUnits.size()));
        const qint32 w = pMap->getMapWidth();

        // 1. Safe T+1 Assault Wave Staging by domain & synchronized wave per contested front.
        std::map<qint32, std::pair<qint32, MilliFunds>> frontWaveCountAndCap;
        for (const auto & ev : ownUnits)
        {
            if (!ev.armed)
                continue;
            const QPoint qPos(ev.pos.x, ev.pos.y);
            const qint32 minR = ev.pUnit->getMinRange(qPos);
            const qint32 maxR = ev.pUnit->getMaxRange(qPos);
            const bool canMoveFire = ev.pUnit->canMoveAndFire(qPos);
            const auto etaGrid = computeTurnSteppedEtaGrid(pMap, ev.pUnit, ev.pos);

            std::set<qint32> reachedFronts;
            auto canStrikeTileIn1Turn = [&](TilePoint target) -> bool {
                if (!canMoveFire)
                {
                    const qint32 d = manhattanTile(ev.pos, target);
                    return d >= minR && d <= maxR;
                }
                const qint32 yMin = std::max<qint32>(0, target.y - maxR);
                const qint32 yMax = std::min<qint32>(pMap->getMapHeight() - 1, target.y + maxR);
                const qint32 xMin = std::max<qint32>(0, target.x - maxR);
                const qint32 xMax = std::min<qint32>(w - 1, target.x + maxR);
                for (qint32 y = yMin; y <= yMax; ++y)
                {
                    for (qint32 x = xMin; x <= xMax; ++x)
                    {
                        const qint32 d = std::abs(x - target.x) + std::abs(y - target.y);
                        if (d < minR || d > maxR)
                            continue;
                        const qint32 eta = etaGrid[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                                   static_cast<std::size_t>(x)];
                        if (eta >= 0 && eta <= 1)
                            return true;
                    }
                }
                return false;
            };

            for (const auto & u : ledger.units)
            {
                Unit* pEnemy = pMap->getUnit(u.uniqueId);
                if (pEnemy == nullptr || pEnemy->getOwner() == nullptr ||
                    !pPlayer->isEnemy(pEnemy->getOwner()) || pEnemy->isStealthed(pPlayer))
                    continue;
                if (ev.pUnit->getBaseDamage(pEnemy) <= 0.0)
                    continue;
                if (canStrikeTileIn1Turn(u.tile))
                {
                    const qint32 fid = fronts.frontAt(u.tile);
                    reachedFronts.insert(fid >= 0 ? fid : -1);
                }
            }
            for (const auto & f : fronts.fronts)
            {
                if (f.unownedProperties <= 0 || reachedFronts.count(f.frontId) > 0)
                    continue;
                for (const TilePoint pt : f.propertyTiles)
                {
                    if (canStrikeTileIn1Turn(pt))
                    {
                        reachedFronts.insert(f.frontId);
                        break;
                    }
                }
            }

            DomainWaveSummary & domSummary = (ev.domain == QStringLiteral("AIR"))
                ? summary.airWave
                : ((ev.domain == QStringLiteral("NAVAL")) ? summary.navalWave : summary.groundWave);

            if (ev.incoming.count > 0)
            {
                ++domSummary.exposedCount;
                domSummary.exposedCapitalMilli += ev.capital;
            }
            else if (!reachedFronts.empty())
            {
                ++domSummary.safeStagedCount;
                domSummary.safeStagedCapitalMilli += ev.capital;
                for (const qint32 fid : reachedFronts)
                {
                    auto & agg = frontWaveCountAndCap[fid];
                    ++agg.first;
                    agg.second += ev.capital;
                }
            }
        }

        for (const auto & [fid, agg] : frontWaveCountAndCap)
        {
            if (agg.first > summary.maxSynchronizedWaveUnitsOnTargetCluster ||
                (agg.first == summary.maxSynchronizedWaveUnitsOnTargetCluster &&
                 agg.second > summary.synchronizedWaveCapitalMilli))
            {
                summary.maxSynchronizedWaveUnitsOnTargetCluster = agg.first;
                summary.synchronizedWaveCapitalMilli = agg.second;
                summary.topTargetFrontId = fid;
            }
        }

        // 2. Air & Naval / Transport Escort Envelope (counter-cover against threatening enemy strikers).
        const qint32 mapH = pMap->getMapHeight();
        std::vector<std::vector<qint32>> allyEtaCache(ownUnits.size());
        auto allyCanReachRing = [&](std::size_t allyIdx, const OwnUnitEval & ally,
                                    TilePoint target, qint32 aMin, qint32 aMax, bool canMoveFire) -> bool {
            if (!canMoveFire)
            {
                const qint32 d = manhattanTile(ally.pos, target);
                return d >= aMin && d <= aMax;
            }
            auto & grid = allyEtaCache[allyIdx];
            if (grid.empty())
                grid = computeTurnSteppedEtaGrid(pMap, ally.pUnit, ally.pos);
            if (grid.empty())
                return false;
            const qint32 yMin = std::max<qint32>(0, target.y - aMax);
            const qint32 yMax = std::min<qint32>(mapH - 1, target.y + aMax);
            const qint32 xMin = std::max<qint32>(0, target.x - aMax);
            const qint32 xMax = std::min<qint32>(w - 1, target.x + aMax);
            for (qint32 y = yMin; y <= yMax; ++y)
            {
                for (qint32 x = xMin; x <= xMax; ++x)
                {
                    const qint32 d = std::abs(x - target.x) + std::abs(y - target.y);
                    if (d < aMin || d > aMax)
                        continue;
                    const qint32 eta = grid[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                            static_cast<std::size_t>(x)];
                    if (eta >= 0 && eta <= 1)
                        return true;
                }
            }
            return false;
        };
        auto hasFriendlyCounterCover = [&](const OwnUnitEval & vip) -> bool {
            for (const qint32 enemyId : vip.incoming.strikerIds)
            {
                Unit* pThreat = pMap->getUnit(enemyId);
                if (pThreat == nullptr)
                    continue;
                const TilePoint threatPos{pThreat->Unit::getX(), pThreat->Unit::getY()};
                for (std::size_t ai = 0; ai < ownUnits.size(); ++ai)
                {
                    const auto & ally = ownUnits[ai];
                    if (ally.unitId == vip.unitId || !ally.armed)
                        continue;
                    if (ally.pUnit->getBaseDamage(pThreat) <= 0.0)
                        continue;
                    const QPoint aPos(ally.pos.x, ally.pos.y);
                    const qint32 aMin = ally.pUnit->getMinRange(aPos);
                    const qint32 aMax = ally.pUnit->getMaxRange(aPos);
                    const bool canMoveFire = ally.pUnit->canMoveAndFire(aPos);
                    if (allyCanReachRing(ai, ally, vip.pos, aMin, aMax, canMoveFire) ||
                        allyCanReachRing(ai, ally, threatPos, aMin, aMax, canMoveFire))
                        return true;
                }
            }
            return false;
        };

        for (const auto & ev : ownUnits)
        {
            if (ev.incoming.count <= 0)
                continue;
            const bool isHighValueStrike = !ev.isTransporter && !ev.isCapper && ev.armed &&
                (ev.cost >= meanCost || ev.domain != QStringLiteral("GROUND"));
            if (ev.isTransporter)
            {
                ++summary.transportsInThreatTotal;
                if (hasFriendlyCounterCover(ev))
                    ++summary.transportsEscortedCount;
                else
                {
                    ++summary.transportsUnescortedCount;
                    summary.transportsUnescortedCapitalMilli += ev.capital;
                }
            }
            else if (isHighValueStrike)
            {
                ++summary.highValueStrikeInThreatTotal;
                if (hasFriendlyCounterCover(ev))
                    ++summary.highValueStrikeEscortedCount;
                else
                {
                    ++summary.highValueStrikeUnescortedCount;
                    summary.highValueStrikeUnescortedCapitalMilli += ev.capital;
                }
            }
        }
        return summary;
    }

    QJsonArray coPowerStatusToJson(Player* pPlayer)
    {
        QJsonArray arr;
        if (pPlayer == nullptr)
            return arr;
        for (qint32 i = 0; i < DIAG_MAX_CO_SLOTS; ++i)
        {
            CO* pCo = pPlayer->getCO(i);
            if (pCo == nullptr)
                continue;
            arr.append(QJsonObject{
                {"slot", i},
                {"coId", pCo->getCoID()},
                {"canUsePower", pCo->canUsePower()},
                {"canUseSuperpower", pCo->canUseSuperpower()},
                {"powerFilled", pCo->getPowerFilled()},
                {"powerStars", pCo->getPowerStars()},
                {"superpowerStars", pCo->getSuperpowerStars()},
            });
        }
        return arr;
    }

    QJsonObject footprintDiagToJson(const FootprintDiagnostics & d)
    {
        if (!d.valid)
            return QJsonObject{};
        QJsonArray loadedIds;
        for (const qint32 id : d.loadedPassengerIds)
            loadedIds.append(id);
        QJsonArray dropArr;
        for (const TilePoint pt : d.dropTilesSelected)
            dropArr.append(QJsonArray{pt.x, pt.y});

        return QJsonObject{
            {"valid", true},
            {"unitType", d.unitType},
            {"unitDomain", d.unitDomain},
            {"dest", QJsonArray{d.dest.x, d.dest.y}},
            {"canMoveAndFire", d.canMoveAndFire},
            {"minRange", d.minRange},
            {"maxRange", d.maxRange},
            {"terrainDefenseStarsAtDest", d.terrainDefenseStarsAtDest},
            {"onRepairBuilding", d.onRepairBuilding},
            {"coveredBoardTilesCount", d.coveredBoardTilesCount},
            {"threatenedTilesCount", d.threatenedTilesCount},
            {"threatenedEnemiesCount", d.threatenedEnemiesCount},
            {"threatenedEnemyCapital_mF", static_cast<qint64>(d.threatenedEnemyCapitalMilli)},
            {"contestedPropsCoveredCount", d.contestedPropsCoveredCount},
            {"friendlyUnitsScreenedCount", d.friendlyUnitsScreenedCount},
            {"friendlyScreenedCapital_mF", static_cast<qint64>(d.friendlyScreenedCapitalMilli)},
            {"orthogonalPassableNeighbors", d.orthogonalPassableNeighbors},
            {"blocksEnemyPathToOwnPropOrIndirect", d.blocksEnemyPathToOwnPropOrIndirect},
            {"enemyStrikersReachingDestCount", d.enemyStrikersReachingDestCount},
            {"enemyStrikersTotalCapital_mF", static_cast<qint64>(d.enemyStrikersTotalCapitalMilli)},
            {"canCapture", d.canCapture},
            {"destBuildingId", d.destBuildingId},
            {"destBuildingOwner", d.destBuildingOwner},
            {"destIsProductionSite", d.destIsProductionSite},
            {"destIsHq", d.destIsHq},
            {"destIsStrategicStructure", d.destIsStrategicStructure},
            {"destRemainingCapPoints", d.destRemainingCapPoints},
            {"abandonedPartialCapPoints", d.abandonedPartialCapPoints},
            {"nearestUnownedFactoryTurnSteppedEta", d.nearestUnownedFactoryTurnSteppedEta},
            {"nearestUnownedPropTurnSteppedEta", d.nearestUnownedPropTurnSteppedEta},
            {"isTransporter", d.isTransporter},
            {"loadingPlace", d.loadingPlace},
            {"cargoCount", d.cargoCount},
            {"loadedPassengerIds", loadedIds},
            {"loadedCargoCapital_mF", static_cast<qint64>(d.loadedCargoCapitalMilli)},
            {"canResupply", d.canResupply},
            {"adjacentCompatibleCappersOrCargo", d.adjacentCompatibleCappersOrCargo},
            {"adjacentResuppliedAlliesCount", d.adjacentResuppliedAlliesCount},
            {"resuppliedAlliesCapital_mF", static_cast<qint64>(d.resuppliedAlliesCapitalMilli)},
            {"minTurnSteppedEtaToUnownedFront", d.minTurnSteppedEtaToUnownedFront},
            {"passengerWalkEtaToNearestUnownedProp", d.passengerWalkEtaToNearestUnownedProp},
            {"transportDropEtaToNearestUnownedProp", d.transportDropEtaToNearestUnownedProp},
            {"ferryTurnsSaved", d.ferryTurnsSaved},
            {"dropTilesSelected", dropArr},
            {"droppedPassengerTurnSteppedEtaToTargetProp", d.droppedPassengerTurnSteppedEtaToTargetProp},
            {"dropTileEnemyStrikersCount", d.dropTileEnemyStrikersCount},
            {"turnSteppedEtaFromDestToNearestFriendlyCapper", d.turnSteppedEtaFromDestToNearestFriendlyCapper},
            {"turnSteppedEtaFromDestToNearestOpenFactory", d.turnSteppedEtaFromDestToNearestOpenFactory},
            {"onChokepointOrExposedCoast", d.onChokepointOrExposedCoast},
        };
    }

    QJsonArray frontScheduleToJson(const std::vector<FrontCaptureScheduleEntry> & schedule)
    {
        QJsonArray arr;
        for (const auto & e : schedule)
        {
            QJsonArray ferries;
            for (const auto & fa : e.ferryAssignments)
            {
                ferries.append(QJsonObject{
                    {"transportId", fa.transportId},
                    {"passengerId", fa.passengerId},
                    {"targetFrontId", fa.targetFrontId},
                    {"walkEta", fa.walkEta},
                    {"ferryDropEta", fa.ferryDropEta},
                    {"ferryTurnsSaved", fa.ferryTurnsSaved},
                });
            }
            arr.append(QJsonObject{
                {"frontId", e.frontId},
                {"totalProperties", e.totalProperties},
                {"unownedProperties", e.unownedProperties},
                {"unownedProductionSites", e.unownedProductionSites},
                {"earliestCaptureDay", e.earliestCaptureDay},
                {"fullControlDay", e.fullControlDay},
                {"ferryAssignments", ferries},
            });
        }
        return arr;
    }

    QJsonObject teamPhaseSummaryToJson(const TeamPhaseSummary & s)
    {
        if (!s.valid)
            return QJsonObject{};
        auto domObj = [](const DomainWaveSummary & d) {
            return QJsonObject{
                {"safeStagedCount", d.safeStagedCount},
                {"safeStagedCapital_mF", static_cast<qint64>(d.safeStagedCapitalMilli)},
                {"exposedCount", d.exposedCount},
                {"exposedCapital_mF", static_cast<qint64>(d.exposedCapitalMilli)},
            };
        };
        return QJsonObject{
            {"valid", true},
            {"stagedSafeStrikeWave", QJsonObject{
                {"ground", domObj(s.groundWave)},
                {"air", domObj(s.airWave)},
                {"naval", domObj(s.navalWave)},
                {"maxSynchronizedWaveUnitsOnTargetCluster", s.maxSynchronizedWaveUnitsOnTargetCluster},
                {"synchronizedWaveCapital_mF", static_cast<qint64>(s.synchronizedWaveCapitalMilli)},
                {"topTargetFrontId", s.topTargetFrontId},
            }},
            {"escortEnvelope", QJsonObject{
                {"transportsInThreatTotal", s.transportsInThreatTotal},
                {"transportsEscortedCount", s.transportsEscortedCount},
                {"transportsUnescortedCount", s.transportsUnescortedCount},
                {"transportsUnescortedCapital_mF", static_cast<qint64>(s.transportsUnescortedCapitalMilli)},
                {"highValueStrikeInThreatTotal", s.highValueStrikeInThreatTotal},
                {"highValueStrikeEscortedCount", s.highValueStrikeEscortedCount},
                {"highValueStrikeUnescortedCount", s.highValueStrikeUnescortedCount},
                {"highValueStrikeUnescortedCapital_mF", static_cast<qint64>(s.highValueStrikeUnescortedCapitalMilli)},
            }},
        };
    }
}

#endif
