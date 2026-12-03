#ifdef COW_CREEDFISH_COACH

#include "ai/coordinator/creedfishcoachdiag.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <queue>
#include <set>
#include <tuple>

#include "ai/coordinator/battlefieldknowledge.h"
#include "ai/coordinator/bundlevaluation.h"
#include "ai/coordinator/damageoracle.h"
#include "ai/coordinator/mobilityfield.h"
#include "ai/coordinator/unifiedproduction.h"
#include "ai/coreai.h"
#include "game/GameEnums.h"
#include "game/building.h"
#include "game/co.h"
#include "game/gamemap.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"

namespace Coordinator
{
    namespace
    {
        static constexpr std::array<std::pair<qint32, qint32>, 4> ORTHO_DIRS = {{
            {1, 0}, {-1, 0}, {0, 1}, {0, -1},
        }};

        qint32 manhattanTile(TilePoint a, TilePoint b)
        {
            return std::abs(a.x - b.x) + std::abs(a.y - b.y);
        }

        const char* unitDomainName(UnitDomain domain)
        {
            switch (domain)
            {
                case UnitDomain::Ground:
                    return "GROUND";
                case UnitDomain::Air:
                    return "AIR";
                case UnitDomain::Naval:
                    return "NAVAL";
            }
            return "GROUND";
        }

        UnitDomain domainForUnit(Unit* pUnit)
        {
            if (pUnit == nullptr)
                return UnitDomain::Ground;
            const qint32 ut = pUnit->getUnitType();
            if (ut == GameEnums::UnitType_Air)
                return UnitDomain::Air;
            if (ut == GameEnums::UnitType_Naval)
                return UnitDomain::Naval;
            return UnitDomain::Ground;
        }

        MilliFunds ledgerUnitCapitalMilli(const CoachUnitLedgerEntry & u)
        {
            return DEFAULT_CAPITAL_POLICY.bookValue(u.cost, u.hpSteps);
        }

        MilliFunds recursiveLoadedCargoCapital(Unit* pUnit, std::vector<qint32> & passengerIds)
        {
            if (pUnit == nullptr)
                return 0;
            MilliFunds total = 0;
            const qint32 count = pUnit->getLoadedUnitCount();
            for (qint32 i = 0; i < count; ++i)
            {
                Unit* pCargo = pUnit->getLoadedUnit(i);
                if (pCargo == nullptr || pCargo->getHpRounded() <= 0)
                    continue;
                passengerIds.push_back(pCargo->getUniqueID());
                const MilliFunds cCost = toMilliFunds(std::max<qint32>(0, pCargo->getUnitCosts()));
                total += DEFAULT_CAPITAL_POLICY.bookValue(cCost, pCargo->getHpRounded());
                total += recursiveLoadedCargoCapital(pCargo, passengerIds);
            }
            return total;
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

        bool canRepairAllies(Unit* pUnit)
        {
            if (pUnit == nullptr)
                return false;
            const QStringList acts = pUnit->getActionList();
            return acts.contains(CoreAI::ACTION_SUPPORTSINGLE_REPAIR) ||
                   acts.contains(CoreAI::ACTION_SUPPORTSINGLE_FREEREPAIR);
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

        bool isEnemyOwner(Player* pPlayer, GameMap* pMap, qint32 ownerId)
        {
            if (pPlayer == nullptr || pMap == nullptr || ownerId < 0)
                return false;
            Player* pOther = pMap->getPlayer(ownerId);
            return pOther != nullptr && pPlayer->isEnemy(pOther);
        }

        bool matchesSide(Player* pPlayer, GameMap* pMap, qint32 ownerId, bool forEnemy)
        {
            return forEnemy ? isEnemyOwner(pPlayer, pMap, ownerId)
                            : isOwnOrAllyOwner(pPlayer, pMap, ownerId);
        }

        std::vector<TilePoint> hostileTilesForSide(Player* pPlayer, GameMap* pMap,
                                                   const CoachBoardLedger & ledger, bool forEnemy)
        {
            std::vector<TilePoint> blocked;
            for (const auto & u : ledger.units)
            {
                if (u.inTransport)
                    continue;
                const bool isHostile = forEnemy ? isOwnOrAllyOwner(pPlayer, pMap, u.ownerId)
                                                : isEnemyOwner(pPlayer, pMap, u.ownerId);
                if (isHostile && pMap->onMap(u.tile.x, u.tile.y))
                    blocked.push_back(u.tile);
            }
            return blocked;
        }

        std::vector<qint32> buildHostileAwareEtaGrid(GameMap* pMap, MobilityFieldCache & mobCache,
                                                     Unit* pUnit, TilePoint start,
                                                     const std::vector<TilePoint> & hostileTiles)
        {
            std::vector<qint32> turnsOut;
            if (pMap == nullptr || pUnit == nullptr || pUnit->getOwner() == nullptr ||
                !pMap->onMap(start.x, start.y))
            {
                return turnsOut;
            }
            const MobilityCostGrid & baseGrid =
                mobCache.grid(*pMap, *pUnit->getOwner(), pUnit->getUnitID());
            const qint32 mp = std::max<qint32>(0, pUnit->getMovementpoints(QPoint(start.x, start.y)));
            std::vector<std::int32_t> rawTurns;
            if (!pUnit->getIgnoreUnitCollision() && !hostileTiles.empty())
            {
                const MobilityCostGrid blockedGrid = baseGrid.withBlockedTiles(hostileTiles);
                rawTurns = buildTurnSteppedTurns(blockedGrid, start, mp);
            }
            else
            {
                rawTurns = buildTurnSteppedTurns(baseGrid, start, mp);
            }
            turnsOut.resize(rawTurns.size(), -1);
            for (std::size_t i = 0; i < rawTurns.size(); ++i)
            {
                const std::int32_t t = rawTurns[i];
                if (t >= 0 && t < UNIFIED_PROD_UNREACHABLE_TURNS)
                    turnsOut[i] = t;
            }
            return turnsOut;
        }

        struct CachedStrikerEntry
        {
            qint32 unitId{NO_UNIT};
            Unit* pUnit{nullptr};
            TilePoint pos{INVALID_TILE};
            MilliFunds capital{0};
            qint32 minRange{1};
            qint32 maxRange{1};
            bool canMoveAndFire{false};
            bool ignoresUnitCollision{false};
            std::vector<qint32> etaGrid;
        };

        class CoachThreatCache
        {
        public:
            CoachThreatCache(GameMap* pMap, Player* pPlayer, const CoachBoardLedger & ledger,
                             MobilityFieldCache & mobCache, bool targetIsEnemySide)
                : m_pMap(pMap),
                  m_pPlayer(pPlayer),
                  m_oracle(*pMap)
            {
                if (pMap == nullptr || pPlayer == nullptr)
                    return;
                m_width = pMap->getMapWidth();
                m_height = pMap->getMapHeight();
                m_hostileForStrikers = hostileTilesForSide(pPlayer, pMap, ledger, !targetIsEnemySide);

                const std::size_t total =
                    static_cast<std::size_t>(std::max<qint32>(0, m_width)) *
                    static_cast<std::size_t>(std::max<qint32>(0, m_height));
                m_baseOccupied.assign(total, 0);
                for (const auto & u : ledger.units)
                {
                    if (!u.inTransport && pMap->onMap(u.tile.x, u.tile.y))
                        m_baseOccupied[tileIdx(u.tile)] = 1;
                }

                for (const auto & u : ledger.units)
                {
                    if (u.inTransport)
                        continue;
                    if (!matchesSide(pPlayer, pMap, u.ownerId, !targetIsEnemySide))
                        continue;
                    Unit* pStriker = pMap->getUnit(u.uniqueId);
                    if (pStriker == nullptr || !pStriker->hasWeapons())
                        continue;
                    if (!targetIsEnemySide && pStriker->isStealthed(pPlayer))
                        continue;
                    const QPoint ePos(u.tile.x, u.tile.y);
                    const qint32 eMax = pStriker->getMaxRange(ePos);
                    if (eMax <= 0)
                        continue;

                    CachedStrikerEntry entry;
                    entry.unitId = u.uniqueId;
                    entry.pUnit = pStriker;
                    entry.pos = u.tile;
                    entry.capital = ledgerUnitCapitalMilli(u);
                    entry.minRange = std::max<qint32>(1, pStriker->getMinRange(ePos));
                    entry.maxRange = eMax;
                    entry.canMoveAndFire = pStriker->canMoveAndFire(ePos);
                    entry.ignoresUnitCollision = pStriker->getIgnoreUnitCollision();
                    if (entry.canMoveAndFire)
                    {
                        entry.etaGrid = buildHostileAwareEtaGrid(
                            pMap, mobCache, pStriker, u.tile, m_hostileForStrikers);
                    }
                    m_strikers.push_back(std::move(entry));
                }
            }

            struct StrikerResult
            {
                qint32 count{0};
                MilliFunds totalCapitalMilli{0};
                std::vector<qint32> strikerIds;
            };

            StrikerResult strikersReachingTile(Unit* pTargetUnit, TilePoint dest, TilePoint vacatedOrigin,
                                               const std::map<qint32, TilePoint> * pOverrides,
                                               const CoachBoardLedger & ledger) const
            {
                StrikerResult res;
                if (m_pMap == nullptr || m_pPlayer == nullptr || pTargetUnit == nullptr ||
                    !m_pMap->onMap(dest.x, dest.y))
                {
                    return res;
                }
                const bool targetHidden = pTargetUnit->getHidden();
                const std::vector<std::uint8_t> occupied = buildEffectiveOccupied(
                    pTargetUnit->getUniqueID(), dest, vacatedOrigin, pOverrides, ledger);

                for (const auto & s : m_strikers)
                {
                    if (s.pUnit == nullptr || s.unitId == pTargetUnit->getUniqueID())
                        continue;
                    if (targetHidden && !s.pUnit->canAttackStealthedUnit(pTargetUnit))
                        continue;
                    if (!s.canMoveAndFire)
                    {
                        const qint32 d = manhattanTile(s.pos, dest);
                        if (d >= s.minRange && d <= s.maxRange &&
                            m_oracle.baseDamageAgainst(*s.pUnit, *pTargetUnit, d, s.minRange, s.maxRange) > 0.0)
                        {
                            ++res.count;
                            res.totalCapitalMilli += s.capital;
                            res.strikerIds.push_back(s.unitId);
                        }
                        continue;
                    }
                    if (s.etaGrid.empty())
                        continue;
                    const qint32 eMin = s.minRange;
                    const qint32 eMax = s.maxRange;
                    if (m_oracle.baseDamageAgainst(*s.pUnit, *pTargetUnit, eMin, eMin, eMax) <= 0.0)
                        continue;
                    const qint32 y0 = std::max<qint32>(0, dest.y - eMax);
                    const qint32 y1 = std::min<qint32>(m_height - 1, dest.y + eMax);
                    const qint32 x0 = std::max<qint32>(0, dest.x - eMax);
                    const qint32 x1 = std::min<qint32>(m_width - 1, dest.x + eMax);
                    bool canHit = false;
                    for (qint32 y = y0; y <= y1 && !canHit; ++y)
                    {
                        for (qint32 x = x0; x <= x1; ++x)
                        {
                            const qint32 d = std::abs(x - dest.x) + std::abs(y - dest.y);
                            if (d < eMin || d > eMax)
                                continue;
                            const TilePoint pt{x, y};
                            if (pt == dest)
                                continue;
                            const qint32 eta = s.etaGrid[tileIdx(pt)];
                            if (eta < 0 || eta > 1)
                                continue;
                            if (pt != s.pos && occupied[tileIdx(pt)] != 0)
                                continue;
                            const QPoint qPt(pt.x, pt.y);
                            const qint32 localMin = std::max<qint32>(1, s.pUnit->getMinRange(qPt));
                            const qint32 localMax = std::max<qint32>(localMin, s.pUnit->getMaxRange(qPt));
                            if (d >= localMin && d <= localMax &&
                                m_oracle.baseDamageAgainst(*s.pUnit, *pTargetUnit, d, localMin, localMax) > 0.0)
                            {
                                canHit = true;
                                break;
                            }
                        }
                    }
                    if (canHit)
                    {
                        ++res.count;
                        res.totalCapitalMilli += s.capital;
                        res.strikerIds.push_back(s.unitId);
                    }
                }
                return res;
            }

            const std::vector<CachedStrikerEntry> & strikers() const
            {
                return m_strikers;
            }

            const std::vector<TilePoint> & hostileTilesForStrikers() const
            {
                return m_hostileForStrikers;
            }

        private:
            std::size_t tileIdx(TilePoint pt) const
            {
                return static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(m_width) +
                       static_cast<std::size_t>(pt.x);
            }

            std::vector<std::uint8_t> buildEffectiveOccupied(
                qint32 targetUnitId, TilePoint dest, TilePoint vacatedOrigin,
                const std::map<qint32, TilePoint> * pOverrides, const CoachBoardLedger & ledger) const
            {
                std::vector<std::uint8_t> occ = m_baseOccupied;
                if (pOverrides == nullptr)
                {
                    if (m_pMap->onMap(vacatedOrigin.x, vacatedOrigin.y))
                        occ[tileIdx(vacatedOrigin)] = 0;
                    if (m_pMap->onMap(dest.x, dest.y))
                        occ[tileIdx(dest)] = 1;
                    return occ;
                }
                for (const auto & u : ledger.units)
                {
                    if (u.inTransport)
                        continue;
                    if (auto it = pOverrides->find(u.uniqueId); it != pOverrides->end())
                    {
                        if (m_pMap->onMap(u.tile.x, u.tile.y))
                            occ[tileIdx(u.tile)] = 0;
                    }
                }
                for (const auto & u : ledger.units)
                {
                    if (u.inTransport)
                        continue;
                    if (auto it = pOverrides->find(u.uniqueId); it != pOverrides->end() &&
                        m_pMap->onMap(it->second.x, it->second.y))
                    {
                        occ[tileIdx(it->second)] = 1;
                    }
                }
                if (targetUnitId != NO_UNIT && m_pMap->onMap(dest.x, dest.y))
                    occ[tileIdx(dest)] = 1;
                return occ;
            }

            GameMap* m_pMap{nullptr};
            Player* m_pPlayer{nullptr};
            mutable DamageOracle m_oracle;
            qint32 m_width{0};
            qint32 m_height{0};
            std::vector<std::uint8_t> m_baseOccupied;
            std::vector<TilePoint> m_hostileForStrikers;
            std::vector<CachedStrikerEntry> m_strikers;
        };

        bool tileDropLegalForPassenger(GameMap* pMap, MobilityFieldCache & mobCache,
                                       Unit* pPassenger, TilePoint dropTile)
        {
            if (pMap == nullptr || pPassenger == nullptr || pPassenger->getOwner() == nullptr ||
                !pMap->onMap(dropTile.x, dropTile.y))
            {
                return false;
            }
            const MobilityCostGrid & grid =
                mobCache.grid(*pMap, *pPassenger->getOwner(), pPassenger->getUnitID());
            return grid.tileEnterable(dropTile.x, dropTile.y);
        }

        QJsonValue optionalIntToJson(std::optional<qint32> v)
        {
            return v.has_value() ? QJsonValue(*v) : QJsonValue(QJsonValue::Null);
        }

        std::optional<qint32> minEtaToBuildings(const std::vector<qint32> & etaGrid, qint32 w,
                                                Player* pPlayer, GameMap* pMap,
                                                const CoachBoardLedger & ledger, bool productionOnly, bool forEnemy)
        {
            std::optional<qint32> best;
            for (const auto & b : ledger.buildings)
            {
                if (matchesSide(pPlayer, pMap, b.ownerId, forEnemy))
                    continue;
                if (productionOnly && !b.isProductionSite)
                    continue;
                const qint32 idx = b.tile.y * w + b.tile.x;
                if (idx < 0 || idx >= static_cast<qint32>(etaGrid.size()))
                    continue;
                const qint32 eta = etaGrid[static_cast<std::size_t>(idx)];
                if (eta >= 0 && (!best || eta < *best))
                    best = eta;
            }
            return best;
        }

        std::optional<qint32> minLegalDropEtaToBuildings(const std::vector<qint32> & transportEta, qint32 w, qint32 h,
                                                         Player* pPlayer, GameMap* pMap, MobilityFieldCache & mobCache,
                                                         Unit* pSamplePassenger, const CoachBoardLedger & ledger)
        {
            std::optional<qint32> best;
            auto consider = [&](qint32 tx, qint32 ty) {
                if (tx < 0 || ty < 0 || tx >= w || ty >= h)
                    return;
                if (pSamplePassenger != nullptr &&
                    !tileDropLegalForPassenger(pMap, mobCache, pSamplePassenger, {tx, ty}))
                {
                    return;
                }
                const qint32 eta = transportEta[static_cast<std::size_t>(ty) * static_cast<std::size_t>(w) +
                                                static_cast<std::size_t>(tx)];
                if (eta >= 0 && (!best || eta < *best))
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

        void updateMinEtaAroundTile(const std::vector<qint32> & etaGrid, qint32 w, qint32 h,
                                    TilePoint center, std::optional<qint32> & outBest)
        {
            auto check = [&](qint32 tx, qint32 ty) {
                if (tx < 0 || ty < 0 || tx >= w || ty >= h)
                    return;
                const qint32 eta = etaGrid[static_cast<std::size_t>(ty) * static_cast<std::size_t>(w) +
                                           static_cast<std::size_t>(tx)];
                if (eta >= 0 && (!outBest || eta < *outBest))
                    outBest = eta;
            };
            check(center.x, center.y);
            for (const auto & [dx, dy] : ORTHO_DIRS)
                check(center.x + dx, center.y + dy);
        }

        std::optional<qint32> minDropEtaForBuilding(const std::vector<qint32> & transEta, qint32 w, qint32 h,
                                                    GameMap* pMap, MobilityFieldCache & mobCache,
                                                    Unit* pUnit, TilePoint targetTile)
        {
            std::optional<qint32> dropEta;
            auto tryDrop = [&](qint32 tx, qint32 ty) {
                if (tx < 0 || ty < 0 || tx >= w || ty >= h)
                    return;
                if (!tileDropLegalForPassenger(pMap, mobCache, pUnit, {tx, ty}))
                    return;
                const qint32 te = transEta[static_cast<std::size_t>(ty) * static_cast<std::size_t>(w) +
                                           static_cast<std::size_t>(tx)];
                if (te >= 0 && (!dropEta || te < *dropEta))
                    dropEta = te;
            };
            tryDrop(targetTile.x, targetTile.y);
            for (const auto & [dx, dy] : ORTHO_DIRS)
                tryDrop(targetTile.x + dx, targetTile.y + dy);
            return dropEta;
        }

        void populateCombatAndScreenDiagnostics(
            GameMap* pMap, Player* pPlayer, Unit* pUnit, TilePoint dest, TilePoint unitOrigin,
            qint32 capturePointsLimit, const CoachBoardLedger & ledger, MobilityFieldCache & mobCache,
            const MobilityCostGrid & unitBaseGrid, const std::vector<TilePoint> & hostileTiles,
            const std::vector<qint32> & destEtaGrid, const CoachThreatCache & threatCache,
            FootprintDiagnostics & diag)
        {
            const qint32 w = pMap->getMapWidth();
            const qint32 h = pMap->getMapHeight();
            const QPoint qDest(dest.x, dest.y);
            const bool armed = pUnit->hasWeapons();
            diag.minRange = armed ? std::max<qint32>(1, pUnit->getMinRange(qDest)) : 0;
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
                    diag.destIsStrategicStructure = isStrategicBuilding(pBldg);
                    diag.onRepairBuilding = isOwnOrAllyOwner(pPlayer, pMap, bOwner) && pBldg->canRepair(pUnit);
                    if (!isOwnOrAllyOwner(pPlayer, pMap, bOwner))
                    {
                        const qint32 capLimit = capturePointsLimit > 0
                            ? capturePointsLimit : Unit::MAX_CAPTURE_POINTS;
                        const qint32 existingCap = (dest == unitOrigin) ? pUnit->getCapturePoints() : 0;
                        diag.destRemainingCapPoints = std::max<qint32>(0, capLimit - existingCap);
                    }
                }
            }
            if (dest != unitOrigin && pUnit->getCapturePoints() > 0)
                diag.abandonedPartialCapPoints = pUnit->getCapturePoints();

            const bool honorUnitCollision = !pUnit->getIgnoreUnitCollision();
            for (const auto & [dx, dy] : ORTHO_DIRS)
            {
                const qint32 nx = dest.x + dx;
                const qint32 ny = dest.y + dy;
                if (!pMap->onMap(nx, ny) || !unitBaseGrid.tileEnterable(nx, ny))
                    continue;
                if (honorUnitCollision &&
                    std::ranges::find(hostileTiles, TilePoint{nx, ny}) != hostileTiles.end())
                {
                    continue;
                }
                ++diag.orthogonalPassableNeighbors;
            }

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

                std::vector<TilePoint> fireOrigins;
                fireOrigins.push_back(dest);
                if (diag.canMoveAndFire && !destEtaGrid.empty())
                {
                    for (qint32 y = 0; y < h; ++y)
                    {
                        for (qint32 x = 0; x < w; ++x)
                        {
                            const TilePoint pt{x, y};
                            if (pt == dest)
                                continue;
                            const qint32 eta = destEtaGrid[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                                           static_cast<std::size_t>(x)];
                            if (eta != 1)
                                continue;
                            Unit* pOcc = pMap->getTerrain(x, y) != nullptr
                                ? pMap->getTerrain(x, y)->getUnit() : nullptr;
                            if (pOcc == nullptr || pOcc == pUnit || pt == unitOrigin)
                                fireOrigins.push_back(pt);
                        }
                    }
                }

                DamageOracle oracle(*pMap);
                std::vector<std::uint8_t> tileHit(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
                for (const TilePoint orig : fireOrigins)
                {
                    const QPoint qOrig(orig.x, orig.y);
                    const qint32 minR = std::max<qint32>(1, pUnit->getMinRange(qOrig));
                    const qint32 maxR = std::max<qint32>(minR, pUnit->getMaxRange(qOrig));
                    const qint32 oyMin = std::max<qint32>(0, orig.y - maxR);
                    const qint32 oyMax = std::min<qint32>(h - 1, orig.y + maxR);
                    const qint32 oxMin = std::max<qint32>(0, orig.x - maxR);
                    const qint32 oxMax = std::min<qint32>(w - 1, orig.x + maxR);
                    for (qint32 y = oyMin; y <= oyMax; ++y)
                    {
                        for (qint32 x = oxMin; x <= oxMax; ++x)
                        {
                            const qint32 d = std::abs(x - orig.x) + std::abs(y - orig.y);
                            if (d >= minR && d <= maxR)
                                tileHit[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                        static_cast<std::size_t>(x)] = 1;
                        }
                    }
                }
                for (const std::uint8_t hit : tileHit)
                    diag.threatenedTilesCount += hit;
                for (const auto & b : ledger.buildings)
                {
                    if (!isOwnOrAllyOwner(pPlayer, pMap, b.ownerId) &&
                        tileHit[static_cast<std::size_t>(b.tile.y) * static_cast<std::size_t>(w) +
                                static_cast<std::size_t>(b.tile.x)] != 0)
                    {
                        ++diag.contestedPropsCoveredCount;
                    }
                }
                for (const auto & u : ledger.units)
                {
                    if (u.inTransport)
                        continue;
                    Unit* pEnemy = pMap->getUnit(u.uniqueId);
                    if (pEnemy == nullptr || pEnemy->getOwner() == nullptr ||
                        !pPlayer->isEnemy(pEnemy->getOwner()) || pEnemy->isStealthed(pPlayer))
                    {
                        continue;
                    }
                    for (const TilePoint orig : fireOrigins)
                    {
                        const qint32 d = manhattanTile(orig, u.tile);
                        const QPoint qOrig(orig.x, orig.y);
                        const qint32 minR = std::max<qint32>(1, pUnit->getMinRange(qOrig));
                        const qint32 maxR = std::max<qint32>(minR, pUnit->getMaxRange(qOrig));
                        if (d >= minR && d <= maxR &&
                            oracle.baseDamageAgainst(*pUnit, *pEnemy, d, minR, maxR) > 0.0)
                        {
                            ++diag.threatenedEnemiesCount;
                            diag.threatenedEnemyCapitalMilli += ledgerUnitCapitalMilli(u);
                            break;
                        }
                    }
                }
            }

            const CoachThreatCache::StrikerResult incoming =
                threatCache.strikersReachingTile(pUnit, dest, unitOrigin, nullptr, ledger);
            diag.enemyStrikersReachingDestCount = incoming.count;
            diag.enemyStrikersTotalCapitalMilli = incoming.totalCapitalMilli;

            std::vector<TilePoint> vipTargets;
            for (const auto & b : ledger.buildings)
            {
                if (isOwnOrAllyOwner(pPlayer, pMap, b.ownerId))
                    vipTargets.push_back(b.tile);
            }
            std::vector<TilePoint> allyScreenTiles;
            for (const auto & u : ledger.units)
            {
                if (u.inTransport || u.uniqueId == pUnit->getUniqueID() ||
                    !isOwnOrAllyOwner(pPlayer, pMap, u.ownerId))
                {
                    continue;
                }
                Unit* pAlly = pMap->getUnit(u.uniqueId);
                if (pAlly == nullptr)
                    continue;
                const QPoint aPos(u.tile.x, u.tile.y);
                const bool allyIsIndirect =
                    pAlly->hasWeapons() && !pAlly->canMoveAndFire(aPos) && pAlly->getMaxRange(aPos) > 1;
                if (allyIsIndirect || isCapperUnit(pAlly) || pAlly->getLoadingPlace() > 0)
                    allyScreenTiles.push_back(u.tile);
            }
            if (incoming.count > 0 && (!vipTargets.empty() || !allyScreenTiles.empty()))
            {
                std::vector<TilePoint> withDestBlocked = threatCache.hostileTilesForStrikers();
                withDestBlocked.push_back(dest);
                bool blocksAny = false;
                for (const auto & s : threatCache.strikers())
                {
                    if (std::ranges::find(incoming.strikerIds, s.unitId) == incoming.strikerIds.end() ||
                        s.ignoresUnitCollision || s.pUnit == nullptr || s.pUnit->getOwner() == nullptr)
                    {
                        continue;
                    }
                    const MobilityCostGrid & eBase =
                        mobCache.grid(*pMap, *s.pUnit->getOwner(), s.pUnit->getUnitID());
                    const qint32 eMp = std::max<qint32>(0, s.pUnit->getMovementpoints(QPoint(s.pos.x, s.pos.y)));
                    const auto etaOpen = buildTurnSteppedTurns(
                        eBase.withBlockedTiles(threatCache.hostileTilesForStrikers()), s.pos, eMp);
                    const auto etaBlocked = buildTurnSteppedTurns(eBase.withBlockedTiles(withDestBlocked), s.pos, eMp);
                    for (const TilePoint vip : allyScreenTiles)
                    {
                        const std::size_t idx =
                            static_cast<std::size_t>(vip.y) * static_cast<std::size_t>(w) +
                            static_cast<std::size_t>(vip.x);
                        if (idx < etaOpen.size() && idx < etaBlocked.size() && etaBlocked[idx] > etaOpen[idx])
                        {
                            ++diag.friendlyUnitsScreenedCount;
                            for (const auto & u : ledger.units)
                            {
                                if (!u.inTransport && u.tile == vip && isOwnOrAllyOwner(pPlayer, pMap, u.ownerId))
                                    diag.friendlyScreenedCapitalMilli += ledgerUnitCapitalMilli(u);
                            }
                            blocksAny = true;
                        }
                    }
                    if (!blocksAny)
                    {
                        for (const TilePoint bPt : vipTargets)
                        {
                            const std::size_t idx =
                                static_cast<std::size_t>(bPt.y) * static_cast<std::size_t>(w) +
                                static_cast<std::size_t>(bPt.x);
                            if (idx < etaOpen.size() && idx < etaBlocked.size() && etaBlocked[idx] > etaOpen[idx])
                            {
                                blocksAny = true;
                                break;
                            }
                        }
                    }
                }
                diag.blocksEnemyPathToOwnPropOrIndirect = blocksAny;
            }
        }

        void populateCaptureAndResupplyDiagnostics(
            GameMap* pMap, Player* pPlayer, Unit* pUnit, TilePoint dest,
            const CoachBoardLedger & ledger, MobilityFieldCache & mobCache,
            const std::vector<qint32> & destEtaGrid, FootprintDiagnostics & diag)
        {
            const qint32 w = pMap->getMapWidth();
            const qint32 h = pMap->getMapHeight();
            diag.canCapture = isCapperUnit(pUnit);
            diag.loadingPlace = pUnit->getLoadingPlace();
            diag.isTransporter = (diag.loadingPlace > 0);
            diag.cargoCount = pUnit->getLoadedUnitCount();
            diag.canResupply = isResupplyUnit(pUnit);

            if (diag.canCapture && !destEtaGrid.empty())
            {
                diag.nearestUnownedFactoryTurnSteppedEta =
                    minEtaToBuildings(destEtaGrid, w, pPlayer, pMap, ledger, true, false);
                diag.nearestUnownedPropTurnSteppedEta =
                    minEtaToBuildings(destEtaGrid, w, pPlayer, pMap, ledger, false, false);
            }
            if (diag.isTransporter)
                diag.loadedCargoCapitalMilli = recursiveLoadedCargoCapital(pUnit, diag.loadedPassengerIds);

            if (diag.isTransporter || diag.canResupply)
            {
                const bool repairCapable = canRepairAllies(pUnit);
                for (const auto & u : ledger.units)
                {
                    if (u.inTransport || u.uniqueId == pUnit->getUniqueID() ||
                        !isOwnOrAllyOwner(pPlayer, pMap, u.ownerId) || manhattanTile(u.tile, dest) != 1)
                    {
                        continue;
                    }
                    Unit* pAlly = pMap->getUnit(u.uniqueId);
                    if (pAlly == nullptr)
                        continue;
                    if (diag.isTransporter && pUnit->canTransportUnit(pAlly, true))
                        ++diag.adjacentCompatibleCappersOrCargo;
                    if (diag.canResupply)
                    {
                        const bool needsAmmoOrFuel =
                            (pAlly->getMaxFuel() > 0 && pAlly->getFuel() < pAlly->getMaxFuel()) ||
                            (pAlly->getMaxAmmo1() > 0 && pAlly->getAmmo1() < pAlly->getMaxAmmo1()) ||
                            (pAlly->getMaxAmmo2() > 0 && pAlly->getAmmo2() < pAlly->getMaxAmmo2());
                        const bool needsHpRepair = repairCapable && pAlly->getHpRounded() < UNIT_HP_STEPS;
                        if (needsAmmoOrFuel || needsHpRepair)
                        {
                            ++diag.adjacentResuppliedAlliesCount;
                            diag.resuppliedAlliesCapitalMilli += ledgerUnitCapitalMilli(u);
                        }
                    }
                }
                if (!destEtaGrid.empty())
                {
                    Unit* pSampleCargo = diag.cargoCount > 0 ? pUnit->getLoadedUnit(0) : nullptr;
                    diag.minTurnSteppedEtaToUnownedFront =
                        minLegalDropEtaToBuildings(destEtaGrid, w, h, pPlayer, pMap, mobCache, pSampleCargo, ledger);
                }
            }
        }

        void populateFerryAndUnloadDiagnostics(
            GameMap* pMap, Player* pPlayer, Unit* pUnit, TilePoint dest, TilePoint unitOrigin,
            const QString & actionId, std::span<const PlannedUnloadStep> plannedUnloadSteps,
            const CoachBoardLedger & ledger, MobilityFieldCache & mobCache,
            const std::vector<TilePoint> & hostileTiles, const std::vector<qint32> & destEtaGrid,
            const CoachThreatCache & threatCache, FootprintDiagnostics & diag)
        {
            const qint32 w = pMap->getMapWidth();
            const qint32 h = pMap->getMapHeight();
            Terrain* pDestTerrain = pMap->getTerrain(dest.x, dest.y);

            if (actionId == CoreAI::ACTION_LOAD || (diag.canCapture && !diag.isTransporter))
            {
                const std::vector<qint32> walkEtaGrid = !destEtaGrid.empty()
                    ? destEtaGrid
                    : buildHostileAwareEtaGrid(pMap, mobCache, pUnit, unitOrigin, hostileTiles);
                diag.passengerWalkEtaToNearestUnownedProp =
                    minEtaToBuildings(walkEtaGrid, w, pPlayer, pMap, ledger, false, false);

                std::vector<Unit*> candidateTransports;
                if (pDestTerrain != nullptr && pDestTerrain->getUnit() != nullptr &&
                    pDestTerrain->getUnit() != pUnit && pDestTerrain->getUnit()->getLoadingPlace() > 0 &&
                    pDestTerrain->getUnit()->canTransportUnit(pUnit, true))
                {
                    candidateTransports.push_back(pDestTerrain->getUnit());
                }
                else if (actionId != CoreAI::ACTION_LOAD)
                {
                    for (const auto & u : ledger.units)
                    {
                        if (u.inTransport || !isOwnOrAllyOwner(pPlayer, pMap, u.ownerId))
                            continue;
                        Unit* pCand = pMap->getUnit(u.uniqueId);
                        if (pCand != nullptr && pCand->getLoadingPlace() > 0 && pCand->canTransportUnit(pUnit, true))
                            candidateTransports.push_back(pCand);
                    }
                }

                const std::vector<qint32> originWalkEta =
                    buildHostileAwareEtaGrid(pMap, mobCache, pUnit, unitOrigin, hostileTiles);
                std::optional<qint32> bestFerryEta;
                std::optional<qint32> bestMatchingWalkEta;
                for (Unit* pTrans : candidateTransports)
                {
                    const TilePoint transPos{pTrans->Unit::getX(), pTrans->Unit::getY()};
                    const std::size_t tIdx =
                        static_cast<std::size_t>(transPos.y) * static_cast<std::size_t>(w) +
                        static_cast<std::size_t>(transPos.x);
                    const qint32 walkToTrans =
                        (actionId == CoreAI::ACTION_LOAD) ? 0
                        : (tIdx < walkEtaGrid.size() ? walkEtaGrid[tIdx] : -1);
                    if (walkToTrans < 0)
                        continue;
                    const auto transEta = buildHostileAwareEtaGrid(pMap, mobCache, pTrans, transPos, hostileTiles);
                    for (const auto & b : ledger.buildings)
                    {
                        if (isOwnOrAllyOwner(pPlayer, pMap, b.ownerId))
                            continue;
                        const std::optional<qint32> dropEta =
                            minDropEtaForBuilding(transEta, w, h, pMap, mobCache, pUnit, b.tile);
                        if (!dropEta)
                            continue;
                        const qint32 arrivalTurn = walkToTrans + *dropEta + (pTrans->getHasMoved() ? 1 : 0);
                        const std::size_t bIdx =
                            static_cast<std::size_t>(b.tile.y) * static_cast<std::size_t>(w) +
                            static_cast<std::size_t>(b.tile.x);
                        std::optional<qint32> samePropWalk;
                        if (bIdx < originWalkEta.size() && originWalkEta[bIdx] >= 0)
                            samePropWalk = originWalkEta[bIdx];
                        if (!bestFerryEta || arrivalTurn < *bestFerryEta)
                        {
                            bestFerryEta = arrivalTurn;
                            bestMatchingWalkEta = samePropWalk;
                        }
                    }
                }
                if (bestFerryEta)
                {
                    diag.transportDropEtaToNearestUnownedProp = bestFerryEta;
                    if (bestMatchingWalkEta)
                        diag.ferryTurnsSaved = *bestMatchingWalkEta - *bestFerryEta;
                }
            }

            if (!plannedUnloadSteps.empty())
            {
                for (const PlannedUnloadStep & step : plannedUnloadSteps)
                {
                    const TilePoint dt = step.unloadTile;
                    diag.dropTilesSelected.push_back(dt);
                    if (!pMap->onMap(dt.x, dt.y))
                        continue;
                    Unit* pCargo = (step.cargoSlot >= 0 && step.cargoSlot < diag.cargoCount)
                        ? pUnit->getLoadedUnit(step.cargoSlot)
                        : (diag.cargoCount > 0 ? pUnit->getLoadedUnit(0) : nullptr);
                    if (pCargo != nullptr)
                    {
                        const auto cargoEta = buildHostileAwareEtaGrid(pMap, mobCache, pCargo, dt, hostileTiles);
                        const std::optional<qint32> toProp =
                            minEtaToBuildings(cargoEta, w, pPlayer, pMap, ledger, false, false);
                        if (toProp && (!diag.droppedPassengerTurnSteppedEtaToTargetProp ||
                                       *toProp < *diag.droppedPassengerTurnSteppedEtaToTargetProp))
                        {
                            diag.droppedPassengerTurnSteppedEtaToTargetProp = toProp;
                        }
                        const auto dropRisk = threatCache.strikersReachingTile(pCargo, dt, unitOrigin, nullptr, ledger);
                        diag.dropTileEnemyStrikersCount += dropRisk.count;
                    }
                }
            }
        }

        void populateEmptyTransportStagingDiagnostics(
            GameMap* pMap, Player* pPlayer, Unit* pUnit, TilePoint dest,
            const CoachBoardLedger & ledger, const MobilityCostGrid & unitBaseGrid,
            const std::vector<qint32> & destEtaGrid, FootprintDiagnostics & diag)
        {
            if (!diag.isTransporter || diag.cargoCount != 0 || destEtaGrid.empty())
                return;
            const qint32 w = pMap->getMapWidth();
            const qint32 h = pMap->getMapHeight();
            for (const auto & u : ledger.units)
            {
                if (u.inTransport || u.uniqueId == pUnit->getUniqueID() ||
                    !isOwnOrAllyOwner(pPlayer, pMap, u.ownerId))
                {
                    continue;
                }
                Unit* pAlly = pMap->getUnit(u.uniqueId);
                if (pAlly == nullptr || !isCapperUnit(pAlly) || !pUnit->canTransportUnit(pAlly, true))
                    continue;
                updateMinEtaAroundTile(destEtaGrid, w, h, u.tile, diag.turnSteppedEtaFromDestToNearestFriendlyCapper);
            }
            std::vector<TilePoint> unownedPropSinks;
            for (const auto & b : ledger.buildings)
            {
                if (!isOwnOrAllyOwner(pPlayer, pMap, b.ownerId))
                    unownedPropSinks.push_back(b.tile);
                if (!b.isProductionSite || !isOwnOrAllyOwner(pPlayer, pMap, b.ownerId))
                    continue;
                if (pMap->getTerrain(b.tile.x, b.tile.y)->getUnit() != nullptr)
                    continue;
                updateMinEtaAroundTile(destEtaGrid, w, h, b.tile, diag.turnSteppedEtaFromDestToNearestOpenFactory);
            }
            bool narrowCut = false;
            if (!unownedPropSinks.empty() && unitBaseGrid.tileEnterable(dest.x, dest.y))
            {
                const std::vector<TilePoint> sources{dest};
                const qint32 cut = UnifiedProductionModel::computeGridCorridorMinCut(
                    unitBaseGrid, sources, unownedPropSinks);
                narrowCut = (cut == 1);
            }
            diag.onChokepointOrExposedCoast = narrowCut || (diag.enemyStrikersReachingDestCount > 0);
        }
    }

    bool isStrategicBuilding(Building* pBuilding)
    {
        return pBuilding != nullptr &&
               (pBuilding->getOffensiveBonus() > 0 ||
                pBuilding->getDefensiveBonus() > 0 ||
                pBuilding->getVisionBonus() > 0 ||
                !pBuilding->getActionList().isEmpty());
    }

    qint32 FrontClusterPartition::frontAt(TilePoint pt) const
    {
        if (pt.x < 0 || pt.y < 0 || pt.x >= width || pt.y >= height)
            return -1;
        const std::size_t idx =
            static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(pt.x);
        return idx < tileFrontId.size() ? tileFrontId[idx] : -1;
    }

    FrontClusterPartition buildFrontClusterPartition(GameMap* pMap, Player* pPlayer,
                                                     const CoachBoardLedger & ledger,
                                                     bool forEnemy)
    {
        FrontClusterPartition part;
        if (pMap == nullptr)
            return part;
        part.width = pMap->getMapWidth();
        part.height = pMap->getMapHeight();
        const qint32 total = part.width * part.height;
        part.tileFrontId.assign(static_cast<std::size_t>(total), -1);

        // Union land-capper mobility grids so mountains/rivers match actual infantry vs mech connectivity.
        MobilityFieldCache mobCache;
        std::vector<std::uint8_t> landPassable(static_cast<std::size_t>(total), 0);
        bool anyCapperGrid = false;
        std::set<std::pair<qint32, QString>> seenTypes;
        for (const auto & u : ledger.units)
        {
            if (u.inTransport)
                continue;
            Unit* pU = pMap->getUnit(u.uniqueId);
            if (!isCapperUnit(pU) || pU->getOwner() == nullptr || pU->getUnitType() != GameEnums::UnitType_Ground)
                continue;
            const auto key = std::pair{u.ownerId, u.unitId};
            if (!seenTypes.insert(key).second)
                continue;
            const MobilityCostGrid & g = mobCache.grid(*pMap, *pU->getOwner(), u.unitId);
            anyCapperGrid = true;
            for (qint32 y = 0; y < part.height; ++y)
            {
                for (qint32 x = 0; x < part.width; ++x)
                {
                    if (g.tileEnterable(x, y))
                        landPassable[static_cast<std::size_t>(y) * static_cast<std::size_t>(part.width) +
                                     static_cast<std::size_t>(x)] = 1;
                }
            }
        }
        if (!anyCapperGrid)
        {
            for (qint32 y = 0; y < part.height; ++y)
            {
                for (qint32 x = 0; x < part.width; ++x)
                {
                    if (Terrain* pT = pMap->getTerrain(x, y); pT != nullptr && pT->getBuilding() != nullptr)
                        landPassable[static_cast<std::size_t>(y) * static_cast<std::size_t>(part.width) +
                                     static_cast<std::size_t>(x)] = 1;
                }
            }
        }

        std::vector<qint32> compOfTile(static_cast<std::size_t>(total), -1);
        qint32 nextComp = 0;
        std::queue<TilePoint> q;
        for (qint32 y = 0; y < part.height; ++y)
        {
            for (qint32 x = 0; x < part.width; ++x)
            {
                const qint32 idx = y * part.width + x;
                if (compOfTile[static_cast<std::size_t>(idx)] >= 0 ||
                    landPassable[static_cast<std::size_t>(idx)] == 0)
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
                        if (compOfTile[static_cast<std::size_t>(nIdx)] >= 0 ||
                            landPassable[static_cast<std::size_t>(nIdx)] == 0)
                            continue;
                        compOfTile[static_cast<std::size_t>(nIdx)] = cid;
                        q.push({nx, ny});
                    }
                }
            }
        }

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
            const bool owned = matchesSide(pPlayer, pMap, b.ownerId, forEnemy);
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
        std::span<const PlannedUnloadStep> plannedUnloadSteps,
        const CoachBoardLedger & ledger)
    {
        FootprintDiagnostics diag;
        if (pMap == nullptr || pPlayer == nullptr || pUnit == nullptr || !pMap->onMap(dest.x, dest.y))
            return diag;

        const TilePoint unitOrigin{pUnit->Unit::getX(), pUnit->Unit::getY()};
        MobilityFieldCache mobCache;
        const std::vector<TilePoint> hostileTiles = hostileTilesForSide(pPlayer, pMap, ledger, false);

        diag.valid = true;
        diag.unitType = pUnit->getUnitID();
        diag.unitDomain = domainForUnit(pUnit);
        diag.dest = dest;

        const MobilityCostGrid & unitBaseGrid =
            mobCache.grid(*pMap, *pUnit->getOwner(), pUnit->getUnitID());
        const std::vector<qint32> destEtaGrid =
            buildHostileAwareEtaGrid(pMap, mobCache, pUnit, dest, hostileTiles);
        CoachThreatCache threatCache(pMap, pPlayer, ledger, mobCache, false);

        populateCombatAndScreenDiagnostics(
            pMap, pPlayer, pUnit, dest, unitOrigin, capturePointsLimit, ledger, mobCache,
            unitBaseGrid, hostileTiles, destEtaGrid, threatCache, diag);
        populateCaptureAndResupplyDiagnostics(
            pMap, pPlayer, pUnit, dest, ledger, mobCache, destEtaGrid, diag);
        populateFerryAndUnloadDiagnostics(
            pMap, pPlayer, pUnit, dest, unitOrigin, actionId, plannedUnloadSteps, ledger,
            mobCache, hostileTiles, destEtaGrid, threatCache, diag);
        populateEmptyTransportStagingDiagnostics(
            pMap, pPlayer, pUnit, dest, ledger, unitBaseGrid, destEtaGrid, diag);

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
        MobilityFieldCache mobCache;
        const std::vector<TilePoint> hostileTiles = hostileTilesForSide(pPlayer, pMap, afterLedger, false);
        CoachThreatCache threatCache(pMap, pPlayer, afterLedger, mobCache, false);

        diag.dropTilesSelected.clear();
        diag.droppedPassengerTurnSteppedEtaToTargetProp.reset();
        diag.dropTileEnemyStrikersCount = 0;

        for (const qint32 uid : droppedUnitIds)
        {
            Unit* pDropped = pMap->getUnit(uid);
            if (pDropped == nullptr)
                continue;
            const TilePoint dt{pDropped->Unit::getX(), pDropped->Unit::getY()};
            diag.dropTilesSelected.push_back(dt);
            const auto cargoEta = buildHostileAwareEtaGrid(pMap, mobCache, pDropped, dt, hostileTiles);
            const std::optional<qint32> toProp =
                minEtaToBuildings(cargoEta, w, pPlayer, pMap, afterLedger, false, false);
            if (toProp && (!diag.droppedPassengerTurnSteppedEtaToTargetProp ||
                           *toProp < *diag.droppedPassengerTurnSteppedEtaToTargetProp))
            {
                diag.droppedPassengerTurnSteppedEtaToTargetProp = toProp;
            }
            const auto dropRisk = threatCache.strikersReachingTile(pDropped, dt, INVALID_TILE, nullptr, afterLedger);
            diag.dropTileEnemyStrikersCount += dropRisk.count;
        }
    }

    std::vector<FrontCaptureScheduleEntry> computeFrontCaptureSchedule(
        GameMap* pMap, Player* pPlayer, qint32 currentDay, qint32 capturePointsLimit,
        const std::map<qint32, TilePoint> & unitPosOverrides,
        const CoachBoardLedger & ledger, const FrontClusterPartition & fronts,
        bool forEnemy)
    {
        std::vector<FrontCaptureScheduleEntry> result;
        if (pMap == nullptr || pPlayer == nullptr)
            return result;

        const qint32 w = pMap->getMapWidth();
        const qint32 h = pMap->getMapHeight();
        const qint32 capLimit = capturePointsLimit > 0 ? capturePointsLimit : Unit::MAX_CAPTURE_POINTS;
        MobilityFieldCache mobCache;
        const std::vector<TilePoint> hostileTiles = hostileTilesForSide(pPlayer, pMap, ledger, forEnemy);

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
            if (u.inTransport || !matchesSide(pPlayer, pMap, u.ownerId, forEnemy))
                continue;
            Unit* pU = pMap->getUnit(u.uniqueId);
            if (pU == nullptr)
                continue;
            TilePoint pos = u.tile;
            if (auto it = unitPosOverrides.find(u.uniqueId);
                it != unitPosOverrides.end() && pMap->onMap(it->second.x, it->second.y))
            {
                pos = it->second;
            }
            if (isCapperUnit(pU))
                cappers.push_back({u.uniqueId, pU, pos, buildHostileAwareEtaGrid(pMap, mobCache, pU, pos, hostileTiles)});
            if (pU->getLoadingPlace() > 0)
                transports.push_back({u.uniqueId, pU, pos, buildHostileAwareEtaGrid(pMap, mobCache, pU, pos, hostileTiles)});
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
            std::set<qint32> frontCapperIds;
            qint32 sumCapRate = 0;
            for (const TilePoint pt : f.propertyTiles)
            {
                Building* pBldg = pMap->getTerrain(pt.x, pt.y)->getBuilding();
                if (pBldg == nullptr)
                    continue;
                const qint32 ownerId = pBldg->getOwner() != nullptr ? pBldg->getOwner()->getPlayerID() : NO_OWNER;
                if (matchesSide(pPlayer, pMap, ownerId, forEnemy))
                    continue;

                qint32 bestTurns = -1;
                const QPoint qPt(pt.x, pt.y);
                for (const auto & cap : cappers)
                {
                    const qint32 eta = cap.etaGrid[static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(w) +
                                                   static_cast<std::size_t>(pt.x)];
                    if (eta < 0)
                        continue;
                    if (frontCapperIds.insert(cap.unitId).second)
                        sumCapRate += std::max<qint32>(1, cap.pUnit->getCaptureRate(qPt));
                    const qint32 rate = std::max<qint32>(1, cap.pUnit->getCaptureRate(qPt));
                    const qint32 remCap = (cap.pos == pt && cap.pUnit != nullptr)
                        ? std::max<qint32>(0, capLimit - cap.pUnit->getCapturePoints())
                        : capLimit;
                    const qint32 capTurns = std::max<qint32>(1, (remCap + rate - 1) / rate);
                    const qint32 finishTurns = eta + capTurns - 1;
                    if (bestTurns < 0 || finishTurns < bestTurns)
                        bestTurns = finishTurns;
                }
                for (const auto & tr : transports)
                {
                    if (tr.pUnit == nullptr)
                        continue;
                    Unit* pSampleCargo = nullptr;
                    qint32 passengerId = NO_UNIT;
                    qint32 boardWait = -1;
                    std::optional<qint32> walkEta;
                    qint32 capRate = 0;
                    for (qint32 ci = 0; ci < tr.pUnit->getLoadedUnitCount(); ++ci)
                    {
                        if (Unit* pCargo = tr.pUnit->getLoadedUnit(ci); isCapperUnit(pCargo))
                        {
                            const qint32 r = std::max<qint32>(1, pCargo->getCaptureRate(qPt));
                            if (pSampleCargo == nullptr || r > capRate)
                            {
                                pSampleCargo = pCargo;
                                passengerId = pCargo->getUniqueID();
                                boardWait = 0;
                                capRate = r;
                            }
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
                                pSampleCargo = cap.pUnit;
                                capRate = std::max<qint32>(1, cap.pUnit->getCaptureRate(qPt));
                                const qint32 wEta = cap.etaGrid[static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(w) +
                                                                static_cast<std::size_t>(pt.x)];
                                if (wEta >= 0)
                                    walkEta = wEta;
                                else
                                    walkEta.reset();
                            }
                        }
                    }
                    if (boardWait < 0 || pSampleCargo == nullptr || capRate <= 0)
                        continue;
                    const std::optional<qint32> dropEta =
                        minDropEtaForBuilding(tr.etaGrid, w, h, pMap, mobCache, pSampleCargo, pt);
                    if (!dropEta)
                        continue;

                    const qint32 ferryDropEta = boardWait + *dropEta + (boardWait > 0 ? 1 : 0);
                    const qint32 capTurns = std::max<qint32>(1, (capLimit + capRate - 1) / capRate);
                    const qint32 ferryFinish = ferryDropEta + capTurns - 1;
                    if (bestTurns < 0 || ferryFinish < bestTurns)
                    {
                        bestTurns = ferryFinish;
                        if (frontCapperIds.insert(passengerId).second)
                            sumCapRate += capRate;
                        const qint32 saved = walkEta ? (*walkEta - ferryDropEta) : 0;
                        const bool alreadyRecorded = std::ranges::any_of(entry.ferryAssignments, [&](const FerryAssignmentDiag & fa) {
                            return fa.transportId == tr.unitId && fa.passengerId == passengerId;
                        });
                        if (!alreadyRecorded)
                        {
                            entry.ferryAssignments.push_back(
                                {tr.unitId, passengerId, f.frontId, walkEta, ferryDropEta, saved});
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
                    const qint32 activeCappers = std::max<qint32>(1, static_cast<qint32>(frontCapperIds.size()));
                    const qint32 avgRate = std::max<qint32>(1, sumCapRate / activeCappers);
                    const qint32 avgCapTurns = std::max<qint32>(1, (capLimit + avgRate - 1) / avgRate);
                    const qint32 extraWaves = (f.unownedProperties - 1) / activeCappers;
                    entry.fullControlDay = propCapDays.back() + extraWaves * avgCapTurns;
                }
            }
            result.push_back(std::move(entry));
        }
        return result;
    }

    namespace
    {
        struct SideUnitEval
        {
            qint32 unitId{NO_UNIT};
            Unit* pUnit{nullptr};
            TilePoint pos{INVALID_TILE};
            MilliFunds capital{0};
            MilliFunds cost{0};
            UnitDomain domain{UnitDomain::Ground};
            bool armed{false};
            bool isTransporter{false};
            bool isCapper{false};
            CoachThreatCache::StrikerResult incoming;
        };

        bool canUnitStrikeTileIn1Turn(
            GameMap* pMap,
            const CoachBoardLedger & ledger,
            MobilityFieldCache & mobCache,
            DamageOracle & oracle,
            const std::vector<TilePoint> & actorHostiles,
            const std::vector<std::uint8_t> & postOverrideOccupied,
            std::vector<std::vector<qint32>> & unitEtaCache,
            const std::vector<SideUnitEval> & sideUnits,
            std::size_t idx,
            qint32 minR,
            qint32 maxR,
            bool canMoveFire,
            TilePoint target,
            Unit* pTargetUnit)
        {
            Unit* pAttacker = sideUnits[idx].pUnit;
            const TilePoint pos = sideUnits[idx].pos;
            if (!canMoveFire)
            {
                const qint32 d = manhattanTile(pos, target);
                if (d < minR || d > maxR)
                    return false;
                return pTargetUnit == nullptr ||
                       oracle.baseDamageAgainst(*pAttacker, *pTargetUnit, d, minR, maxR) > 0.0;
            }
            if (unitEtaCache[idx].empty())
            {
                unitEtaCache[idx] = buildHostileAwareEtaGrid(
                    pMap, mobCache, pAttacker, pos, actorHostiles);
            }
            const auto & grid = unitEtaCache[idx];
            if (grid.empty())
                return false;
            const qint32 w = pMap->getMapWidth();
            const qint32 mapH = pMap->getMapHeight();
            const qint32 yMin = std::max<qint32>(0, target.y - maxR);
            const qint32 yMax = std::min<qint32>(mapH - 1, target.y + maxR);
            const qint32 xMin = std::max<qint32>(0, target.x - maxR);
            const qint32 xMax = std::min<qint32>(w - 1, target.x + maxR);
            for (qint32 y = yMin; y <= yMax; ++y)
            {
                for (qint32 x = xMin; x <= xMax; ++x)
                {
                    const qint32 d = std::abs(x - target.x) + std::abs(y - target.y);
                    if (d < minR || d > maxR)
                        continue;
                    const TilePoint pt{x, y};
                    if (pt == target)
                        continue;
                    const std::size_t cell =
                        static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x);
                    const qint32 eta = grid[cell];
                    if (eta < 0 || eta > 1)
                        continue;
                    if (pt != pos && postOverrideOccupied[cell] != 0)
                        continue;
                    if (pTargetUnit == nullptr)
                        return true;
                    const QPoint qPt(x, y);
                    const qint32 localMin = std::max<qint32>(1, pAttacker->getMinRange(qPt));
                    const qint32 localMax = std::max<qint32>(localMin, pAttacker->getMaxRange(qPt));
                    if (d >= localMin && d <= localMax &&
                        oracle.baseDamageAgainst(*pAttacker, *pTargetUnit, d, localMin, localMax) > 0.0)
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        bool hasConservedFriendlyCounterCover(
            GameMap* pMap,
            const CoachBoardLedger & ledger,
            MobilityFieldCache & mobCache,
            DamageOracle & oracle,
            const std::vector<TilePoint> & actorHostiles,
            const std::vector<std::uint8_t> & postOverrideOccupied,
            std::vector<std::vector<qint32>> & unitEtaCache,
            const std::vector<SideUnitEval> & sideUnits,
            const SideUnitEval & vip)
        {
            MilliFunds coverCap = 0;
            for (const qint32 enemyId : vip.incoming.strikerIds)
            {
                Unit* pThreat = pMap->getUnit(enemyId);
                if (pThreat == nullptr)
                    continue;
                const TilePoint threatPos{pThreat->Unit::getX(), pThreat->Unit::getY()};
                for (std::size_t ai = 0; ai < sideUnits.size(); ++ai)
                {
                    const auto & ally = sideUnits[ai];
                    if (ally.unitId == vip.unitId || !ally.armed)
                        continue;
                    const QPoint aPos(ally.pos.x, ally.pos.y);
                    const qint32 aMin = std::max<qint32>(1, ally.pUnit->getMinRange(aPos));
                    const qint32 aMax = ally.pUnit->getMaxRange(aPos);
                    const bool canMoveFire = ally.pUnit->canMoveAndFire(aPos);
                    if (canUnitStrikeTileIn1Turn(pMap, ledger, mobCache, oracle, actorHostiles, postOverrideOccupied,
                                                 unitEtaCache, sideUnits, ai, aMin, aMax, canMoveFire, vip.pos, pThreat) ||
                        canUnitStrikeTileIn1Turn(pMap, ledger, mobCache, oracle, actorHostiles, postOverrideOccupied,
                                                 unitEtaCache, sideUnits, ai, aMin, aMax, canMoveFire, threatPos, pThreat))
                    {
                        coverCap += ally.capital;
                    }
                }
            }
            return coverCap > 0 && coverCap >= vip.incoming.totalCapitalMilli;
        }
    }

    TeamPhaseSummary computeTeamPhaseSummary(
        GameMap* pMap, Player* pPlayer,
        const std::map<qint32, TilePoint> & unitPosOverrides,
        const CoachBoardLedger & ledger, const FrontClusterPartition & fronts,
        bool forEnemy)
    {
        TeamPhaseSummary summary;
        if (pMap == nullptr || pPlayer == nullptr)
            return summary;
        summary.valid = true;

        MobilityFieldCache mobCache;
        DamageOracle oracle(*pMap);
        CoachThreatCache threatCache(pMap, pPlayer, ledger, mobCache, forEnemy);
        const std::vector<TilePoint> actorHostiles = hostileTilesForSide(pPlayer, pMap, ledger, forEnemy);

        std::vector<SideUnitEval> sideUnits;
        MilliFunds totalSideCost = 0;
        for (const auto & u : ledger.units)
        {
            if (u.inTransport || !matchesSide(pPlayer, pMap, u.ownerId, forEnemy))
                continue;
            Unit* pU = pMap->getUnit(u.uniqueId);
            if (pU == nullptr)
                continue;
            TilePoint pos = u.tile;
            if (auto it = unitPosOverrides.find(u.uniqueId);
                it != unitPosOverrides.end() && pMap->onMap(it->second.x, it->second.y))
            {
                pos = it->second;
            }
            SideUnitEval ev;
            ev.unitId = u.uniqueId;
            ev.pUnit = pU;
            ev.pos = pos;
            ev.capital = ledgerUnitCapitalMilli(u);
            ev.cost = u.cost;
            ev.domain = domainForUnit(pU);
            ev.armed = pU->hasWeapons() && pU->getMaxRange(QPoint(pos.x, pos.y)) > 0;
            ev.isTransporter = pU->getLoadingPlace() > 0;
            ev.isCapper = isCapperUnit(pU);
            ev.incoming = threatCache.strikersReachingTile(pU, pos, u.tile, &unitPosOverrides, ledger);
            totalSideCost += ev.cost;
            sideUnits.push_back(std::move(ev));
        }

        const MilliFunds meanCost = sideUnits.empty()
            ? 0 : (totalSideCost / static_cast<MilliFunds>(sideUnits.size()));
        const qint32 w = pMap->getMapWidth();
        const qint32 mapH = pMap->getMapHeight();

        std::vector<std::uint8_t> postOverrideOccupied(
            static_cast<std::size_t>(std::max<qint32>(0, w)) *
                static_cast<std::size_t>(std::max<qint32>(0, mapH)),
            0);
        for (const auto & u : ledger.units)
        {
            if (u.inTransport)
                continue;
            TilePoint pos = u.tile;
            if (auto it = unitPosOverrides.find(u.uniqueId);
                it != unitPosOverrides.end() && pMap->onMap(it->second.x, it->second.y))
            {
                pos = it->second;
            }
            if (pMap->onMap(pos.x, pos.y))
            {
                postOverrideOccupied[static_cast<std::size_t>(pos.y) * static_cast<std::size_t>(w) +
                                     static_cast<std::size_t>(pos.x)] = 1;
            }
        }

        auto domainBucket = [&](UnitDomain d) -> DomainWaveSummary & {
            switch (d)
            {
                case UnitDomain::Air:
                    return summary.airWave;
                case UnitDomain::Naval:
                    return summary.navalWave;
                case UnitDomain::Ground:
                    break;
            }
            return summary.groundWave;
        };

        // 1. Safe T+1 Assault Wave Staging (each unit assigned to at most one conserved front).
        std::vector<std::vector<qint32>> unitEtaCache(sideUnits.size());
        std::map<qint32, std::pair<qint32, MilliFunds>> frontWaveCountAndCap;
        for (std::size_t i = 0; i < sideUnits.size(); ++i)
        {
            const auto & ev = sideUnits[i];
            if (!ev.armed)
                continue;
            const QPoint qPos(ev.pos.x, ev.pos.y);
            const qint32 minR = std::max<qint32>(1, ev.pUnit->getMinRange(qPos));
            const qint32 maxR = ev.pUnit->getMaxRange(qPos);
            const bool canMoveFire = ev.pUnit->canMoveAndFire(qPos);

            std::optional<qint32> primaryFront;
            qint32 bestDist = std::numeric_limits<qint32>::max();
            bool anyFront = false;
            for (const auto & u : ledger.units)
            {
                if (u.inTransport || matchesSide(pPlayer, pMap, u.ownerId, forEnemy))
                    continue;
                Unit* pEnemy = pMap->getUnit(u.uniqueId);
                if (pEnemy == nullptr || pEnemy->getOwner() == nullptr)
                    continue;
                if (!forEnemy && pEnemy->isStealthed(pPlayer))
                    continue;
                if (canUnitStrikeTileIn1Turn(pMap, ledger, mobCache, oracle, actorHostiles, postOverrideOccupied,
                                             unitEtaCache, sideUnits, i, minR, maxR, canMoveFire, u.tile, pEnemy))
                {
                    const qint32 d = manhattanTile(ev.pos, u.tile);
                    const qint32 fid = fronts.frontAt(u.tile);
                    if (!anyFront || d < bestDist)
                    {
                        anyFront = true;
                        bestDist = d;
                        if (fid >= 0)
                            primaryFront = fid;
                        else
                            primaryFront.reset();
                    }
                }
            }
            for (const auto & f : fronts.fronts)
            {
                if (f.unownedProperties <= 0)
                    continue;
                for (const TilePoint pt : f.propertyTiles)
                {
                    if (canUnitStrikeTileIn1Turn(pMap, ledger, mobCache, oracle, actorHostiles, postOverrideOccupied,
                                                 unitEtaCache, sideUnits, i, minR, maxR, canMoveFire, pt, nullptr))
                    {
                        const qint32 d = manhattanTile(ev.pos, pt);
                        if (!anyFront || d < bestDist)
                        {
                            anyFront = true;
                            bestDist = d;
                            primaryFront = f.frontId;
                        }
                        break;
                    }
                }
            }

            DomainWaveSummary & domSummary = domainBucket(ev.domain);
            if (ev.incoming.count > 0)
            {
                ++domSummary.exposedCount;
                domSummary.exposedCapitalMilli += ev.capital;
            }
            else if (anyFront)
            {
                ++domSummary.safeStagedCount;
                domSummary.safeStagedCapitalMilli += ev.capital;
                if (primaryFront)
                {
                    auto & agg = frontWaveCountAndCap[*primaryFront];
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

        // 2. Escort envelope requiring conserved 1:1 friendly counter-cover capital parity.
        for (const auto & ev : sideUnits)
        {
            if (ev.incoming.count <= 0)
                continue;
            const bool isHighValueStrike =
                !ev.isTransporter && !ev.isCapper && ev.armed && ev.cost >= meanCost;
            const bool covered = hasConservedFriendlyCounterCover(
                pMap, ledger, mobCache, oracle, actorHostiles, postOverrideOccupied,
                unitEtaCache, sideUnits, ev);
            if (ev.isTransporter)
            {
                ++summary.transportsInThreatTotal;
                if (covered)
                {
                    ++summary.transportsEscortedCount;
                }
                else
                {
                    ++summary.transportsUnescortedCount;
                    summary.transportsUnescortedCapitalMilli += ev.capital;
                }
            }
            else if (isHighValueStrike)
            {
                ++summary.highValueStrikeInThreatTotal;
                if (covered)
                {
                    ++summary.highValueStrikeEscortedCount;
                }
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
        const qint32 coCount = std::max<qint32>(0, pPlayer->getMaxCoCount());
        for (qint32 i = 0; i < coCount; ++i)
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
            {"unitDomain", QString::fromLatin1(unitDomainName(d.unitDomain))},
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
            {"nearestUnownedFactoryTurnSteppedEta", optionalIntToJson(d.nearestUnownedFactoryTurnSteppedEta)},
            {"nearestUnownedPropTurnSteppedEta", optionalIntToJson(d.nearestUnownedPropTurnSteppedEta)},
            {"isTransporter", d.isTransporter},
            {"loadingPlace", d.loadingPlace},
            {"cargoCount", d.cargoCount},
            {"loadedPassengerIds", loadedIds},
            {"loadedCargoCapital_mF", static_cast<qint64>(d.loadedCargoCapitalMilli)},
            {"canResupply", d.canResupply},
            {"adjacentCompatibleCappersOrCargo", d.adjacentCompatibleCappersOrCargo},
            {"adjacentResuppliedAlliesCount", d.adjacentResuppliedAlliesCount},
            {"resuppliedAlliesCapital_mF", static_cast<qint64>(d.resuppliedAlliesCapitalMilli)},
            {"minTurnSteppedEtaToUnownedFront", optionalIntToJson(d.minTurnSteppedEtaToUnownedFront)},
            {"passengerWalkEtaToNearestUnownedProp", optionalIntToJson(d.passengerWalkEtaToNearestUnownedProp)},
            {"transportDropEtaToNearestUnownedProp", optionalIntToJson(d.transportDropEtaToNearestUnownedProp)},
            {"ferryTurnsSaved", d.ferryTurnsSaved},
            {"dropTilesSelected", dropArr},
            {"droppedPassengerTurnSteppedEtaToTargetProp", optionalIntToJson(d.droppedPassengerTurnSteppedEtaToTargetProp)},
            {"dropTileEnemyStrikersCount", d.dropTileEnemyStrikersCount},
            {"turnSteppedEtaFromDestToNearestFriendlyCapper", optionalIntToJson(d.turnSteppedEtaFromDestToNearestFriendlyCapper)},
            {"turnSteppedEtaFromDestToNearestOpenFactory", optionalIntToJson(d.turnSteppedEtaFromDestToNearestOpenFactory)},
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
                    {"walkEta", optionalIntToJson(fa.walkEta)},
                    {"ferryDropEta", optionalIntToJson(fa.ferryDropEta)},
                    {"ferryTurnsSaved", fa.ferryTurnsSaved},
                });
            }
            arr.append(QJsonObject{
                {"frontId", e.frontId},
                {"totalProperties", e.totalProperties},
                {"unownedProperties", e.unownedProperties},
                {"unownedProductionSites", e.unownedProductionSites},
                {"earliestCaptureDay", optionalIntToJson(e.earliestCaptureDay)},
                {"fullControlDay", optionalIntToJson(e.fullControlDay)},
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
                {"topTargetFrontId", optionalIntToJson(s.topTargetFrontId)},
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
