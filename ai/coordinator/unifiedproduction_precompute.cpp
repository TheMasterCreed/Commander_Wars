#include "ai/coordinator/unifiedproduction_internal.h"

namespace Coordinator
{
    using namespace ProdInternal;

    namespace
    {
        struct NearestUnloadDrop
        {
            TilePoint tile{INVALID_TILE};
            std::int32_t outTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
        };

        NearestUnloadDrop findNearestUnloadDrop(
            const UnifiedProductionModel & mdl, const ProductionModelInput & input,
            const ProductionUnitTemplate & trTmpl, const MobilityCostGrid & trGrid,
            TilePoint origin, const std::vector<std::int32_t> & trFwd)
        {
            NearestUnloadDrop best;
            for (int dy = 0; dy < input.height; ++dy)
            {
                for (int dx = 0; dx < input.width; ++dx)
                {
                    const TilePoint d{dx, dy};
                    const std::size_t dIdx =
                        static_cast<std::size_t>(dy) * static_cast<std::size_t>(input.width) + static_cast<std::size_t>(dx);
                    if (!trGrid.tileEnterable(d.x, d.y))
                        continue;
                    if (!trTmpl.canUnloadAtCell.empty() &&
                        (dIdx >= trTmpl.canUnloadAtCell.size() || trTmpl.canUnloadAtCell[dIdx] == 0))
                        continue;
                    const std::int32_t outT = std::max<std::int32_t>(
                        1, UnifiedProductionInternalAccess::exactMoveTurns(
                               mdl, trTmpl.gridId, origin, dIdx, trTmpl.movementPoints, &trFwd));
                    if (outT < best.outTurns)
                        best = {d, outT};
                }
            }
            return best;
        }

        bool templateMatchesDomain(const ProductionUnitTemplate & t, bool navalDomain) noexcept
        {
            const bool isNaval = isNavalUnitType(t.unitType);
            return navalDomain ? isNaval : isGroundDomainUnit(t.unitType, t.bypassesGroundDefense);
        }

        std::int32_t computeFallbackDomainCutFor(const ProductionModelInput & input,
                                                 std::size_t gridCount, bool navalDomain)
        {
            const std::size_t tmplCount = input.templates.size();
            const MobilityCostGrid * pChokeGrid = nullptr;
            for (const auto & tmpl : input.templates)
            {
                if (tmpl.hasWeapons && tmpl.canMoveAndFire && !tmpl.canCapture &&
                    templateMatchesDomain(tmpl, navalDomain) &&
                    tmpl.gridId >= 0 && static_cast<std::size_t>(tmpl.gridId) < gridCount)
                {
                    pChokeGrid = &input.grids[static_cast<std::size_t>(tmpl.gridId)];
                    break;
                }
            }
            if (pChokeGrid == nullptr)
            {
                for (const auto & tmpl : input.templates)
                {
                    if (templateMatchesDomain(tmpl, navalDomain) && tmpl.gridId >= 0 &&
                        static_cast<std::size_t>(tmpl.gridId) < gridCount)
                    {
                        pChokeGrid = &input.grids[static_cast<std::size_t>(tmpl.gridId)];
                        break;
                    }
                }
            }
            if (pChokeGrid == nullptr)
                return 0;
            std::vector<TilePoint> srcTiles;
            std::vector<TilePoint> snkTiles;
            for (const auto & s : input.sites)
            {
                if (s.tile == INVALID_TILE)
                    continue;
                const bool matches = std::ranges::any_of(s.buildableTemplateIndices, [&](int ti) {
                    return ti >= 0 && ti < static_cast<int>(tmplCount) &&
                           templateMatchesDomain(input.templates[static_cast<std::size_t>(ti)], navalDomain);
                });
                if (!matches)
                    continue;
                if (s.owner == OwnerSign::Ours)
                    srcTiles.push_back(s.tile);
                else if (s.owner == OwnerSign::Enemy)
                    snkTiles.push_back(s.tile);
            }
            if (srcTiles.empty())
            {
                for (const auto & fu : input.friendlyCombatUnits)
                {
                    const bool isNaval = isNavalUnitType(fu.unitType);
                    if (fu.liveCapital > 0 && fu.tile != INVALID_TILE &&
                        (navalDomain ? isNaval : isGroundDomainUnit(fu.unitType, fu.bypassesGroundDefense)))
                    {
                        srcTiles.push_back(fu.tile);
                    }
                }
            }
            if (snkTiles.empty())
            {
                for (const auto & eu : input.enemies)
                {
                    const bool isNaval = isNavalUnitType(eu.unitType);
                    if (eu.hp > 0.0 && !eu.isProjected && !eu.ignoresCollision && eu.tile != INVALID_TILE &&
                        (navalDomain ? isNaval : isGroundDomainUnit(eu.unitType, eu.bypassesGroundScreen)))
                    {
                        snkTiles.push_back(eu.tile);
                    }
                }
            }
            return UnifiedProductionModel::computeGridCorridorMinCut(*pChokeGrid, srcTiles, snkTiles);
        }

        struct RawIndirectZoneTarget
        {
            TilePoint tile{INVALID_TILE};
            MilliFunds neutralIncome{0};
            double neutralStake{0.0};
            MilliFunds ownLoss{0};
            std::vector<std::size_t> occupyingEnemies;
            std::int32_t propIdx{-1};
        };

        void addContestedZoneTargetIfAny(const ProductionModelInput & input,
                                         const std::function<std::int32_t(std::size_t, TilePoint)> & enemyAtkTurns,
                                         TilePoint targetTile, MilliFunds neutralIncome, double neutralStake,
                                         MilliFunds ownLoss, std::int32_t maxCapDist,
                                         std::vector<RawIndirectZoneTarget> & outTargets,
                                         std::int32_t propIdx = -1)
        {
            if (targetTile == INVALID_TILE)
                return;
            bool contested = false;
            std::vector<std::size_t> occ;
            for (std::size_t ei = 0; ei < input.enemies.size(); ++ei)
            {
                const auto & e = input.enemies[ei];
                if (e.hp <= 0.0 || e.tile == INVALID_TILE)
                    continue;
                if (e.tile == targetTile)
                    occ.push_back(ei);
                if (e.canCapture && enemyAtkTurns(ei, targetTile) <= maxCapDist)
                    contested = true;
            }
            if (contested)
                outTargets.push_back({targetTile, neutralIncome, neutralStake, ownLoss, std::move(occ), propIdx});
        }
        template <typename CacheMap>
        void prewarmTileForwards(
            const std::vector<MobilityCostGrid> & grids,
            CacheMap & tileForwardCache,
            std::span<const ProdTileKey> missingKeys)
        {
            if (missingKeys.empty())
                return;
            const int preThreads = resolvedUnifiedThreadCount();
            if (missingKeys.size() > 1 && preThreads > 1 && !detail::threadLocalInUnifiedPool())
            {
                std::vector<std::vector<std::int32_t>> built(missingKeys.size());
                UnifiedThreadPool::instance().parallelFor(
                    static_cast<int>(missingKeys.size()), preThreads,
                    [&](int, int idx) {
                        const ProdTileKey & k = missingKeys[static_cast<std::size_t>(idx)];
                        built[static_cast<std::size_t>(idx)] =
                            computeForwardDistances(grids[static_cast<std::size_t>(k.gridId)], TilePoint{k.x, k.y});
                    });
                for (std::size_t i = 0; i < missingKeys.size(); ++i)
                    tileForwardCache.emplace(missingKeys[i], std::move(built[i]));
                return;
            }
            for (const ProdTileKey & k : missingKeys)
            {
                tileForwardCache.emplace(
                    k, computeForwardDistances(grids[static_cast<std::size_t>(k.gridId)], TilePoint{k.x, k.y}));
            }
        }

        template <typename CacheMap>
        void queueMissingTileForward(
            const CacheMap & tileForwardCache,
            std::vector<ProdTileKey> & pending,
            int gridId, TilePoint tile)
        {
            if (gridId < 0 || tile == INVALID_TILE)
                return;
            const ProdTileKey key{gridId, tile.x, tile.y};
            if (!tileForwardCache.contains(key) && std::ranges::find(pending, key) == pending.end())
                pending.push_back(key);
        }
    } // namespace

    struct UnifiedProductionModel::StaticTransportPrepCtx
    {
        std::map<std::pair<int, std::int32_t>, std::vector<std::vector<std::int32_t>>> propRevTurnsByGridMp;
        std::map<std::pair<int, std::int32_t>, std::vector<std::int32_t>> enemyRevTurnsByGridMp;
        std::vector<TilePoint> liveEnemyTiles;
        MilliFunds maxLiveEnemyCap{0};
        std::map<int, std::vector<TilePoint>> capperFactoryTiles;
        std::vector<const std::vector<std::int32_t> *> livePassengerFwd;
    };

    struct UnifiedProductionModel::CombatDropOption
    {
        TilePoint dropTile{INVALID_TILE};
        TilePoint unloadTile{INVALID_TILE};
        std::int32_t walkTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
    };

    struct UnifiedProductionModel::CombatFerryCtx
    {
        std::vector<std::size_t> liveCombatEnemies;
        std::map<std::tuple<int, std::int32_t, std::int32_t, std::int32_t>,
                 std::vector<std::vector<std::int32_t>>> combatEnemyRevCache;
        std::map<std::tuple<std::size_t, int, std::int32_t, std::int32_t, std::int32_t, bool>,
                 std::vector<std::vector<CombatDropOption>>> dropsByTrAndCombat;
        std::int32_t totalLiveCombatTransportCount{0};
        std::int32_t totalLiveCombatTransportSlots{0};
        std::vector<std::uint8_t> livePassengerHasFerry;
        std::vector<std::uint8_t> livePassengerOnOverrunIsland;
        std::vector<std::int32_t> livePassengerDoomTurn;
    };

    struct UnifiedProductionModel::LiveCapperFerryCtx
    {
        struct WaitingSource
        {
            std::size_t trTmplIdx{0};
            TilePoint startTile{INVALID_TILE};
            std::int32_t startDelay{0};
            std::ptrdiff_t slotStart{0};
            int slotCount{0};
        };
        std::vector<std::int32_t> liveWalkFloor;
        std::vector<std::uint8_t> liveCapperAssigned;
        std::int32_t remainingLegacyCappers{0};
        std::map<std::tuple<std::size_t, int, std::int32_t>,
                 std::vector<std::vector<std::pair<TilePoint, std::int32_t>>>> dynCapDrops;
        std::map<std::pair<int, std::int32_t>, std::vector<std::vector<std::int32_t>>> dynPropRevTurnsByGridMp;
        std::vector<WaitingSource> waitingLiveSources;
    };

    std::vector<ProductionFriendlyCombatUnit> UnifiedProductionModel::collectSpatialFriendlyCombatUnits() const
    {
        if (!m_input.friendlyCombatUnits.empty())
            return m_input.friendlyCombatUnits;
        const std::size_t tmplCount = m_input.templates.size();
        std::vector<ProductionFriendlyCombatUnit> units;
        for (const auto & lp : m_input.friendlyPassengers)
        {
            if (!lp.hasWeapons || lp.liveCapital <= 0 || lp.tile == INVALID_TILE)
                continue;
            std::int32_t fMinR = 1;
            std::int32_t fMaxR = 1;
            bool fMoveFire = true;
            if (lp.templateIndex >= 0 && lp.templateIndex < static_cast<int>(tmplCount))
            {
                const auto & pt = m_input.templates[static_cast<std::size_t>(lp.templateIndex)];
                fMinR = std::max<std::int32_t>(1, pt.minRange);
                fMaxR = std::max(fMinR, pt.maxRange);
                fMoveFire = pt.canMoveAndFire;
            }
            units.push_back(ProductionFriendlyCombatUnit{
                .tile = lp.tile,
                .gridId = lp.gridId,
                .movementPoints = lp.movementPoints,
                .minRange = fMinR,
                .maxRange = fMaxR,
                .canMoveAndFire = fMoveFire,
                .canCapture = lp.canCapture,
                .liveCapital = lp.liveCapital,
            });
        }
        return units;
    }

    std::int32_t UnifiedProductionModel::friendlyUnitAttackTurnsToTile(
        const ProductionFriendlyCombatUnit & fu, TilePoint target) const
    {
        if (fu.tile == INVALID_TILE || target == INVALID_TILE || m_input.width <= 0 || m_input.height <= 0)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const std::int32_t effMin = std::max<std::int32_t>(1, fu.minRange);
        const std::int32_t effMax = std::max(effMin, fu.maxRange);
        const int md = manhattanDistance(fu.tile, target);
        if (md == 0 || (md >= effMin && md <= effMax))
            return 1;
        if (fu.movementPoints <= 0 || fu.gridId < 0 || fu.gridId >= static_cast<int>(m_input.grids.size()))
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const auto * fwd = getTileForward(fu.gridId, fu.tile);
        const std::int32_t ringMin = effMin == 1 ? 0 : effMin;
        const std::int32_t rawMt = exactMoveTurnsToRing(
            fu.gridId, fu.tile, target, ringMin, effMax, fu.movementPoints, nullptr, fwd);
        if (rawMt >= UNIFIED_PROD_UNREACHABLE_TURNS)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const std::int32_t mt = std::max<std::int32_t>(1, rawMt);
        return fu.canMoveAndFire ? mt : (mt + 1);
    }

    MilliFunds UnifiedProductionModel::friendlyCapitalReachingTile(
        const std::vector<ProductionFriendlyCombatUnit> & spatialFriendlies,
        TilePoint target, std::int32_t maxTurns) const
    {
        if (spatialFriendlies.empty())
            return std::max(m_input.totalFriendlyCombatCapital, m_input.friendlyDirectCapital);
        MilliFunds cap = 0;
        for (const auto & fu : spatialFriendlies)
        {
            if (fu.liveCapital <= 0)
                continue;
            if (friendlyUnitAttackTurnsToTile(fu, target) <= maxTurns)
                cap += fu.liveCapital;
        }
        return cap;
    }

    bool UnifiedProductionModel::canTransportCarryTemplate(
        const ProductionUnitTemplate & trTmpl, int candTi) const
    {
        if (!trTmpl.hasExplicitTransportList && trTmpl.transportableTemplateIndices.empty())
        {
            if (candTi < 0 || candTi >= static_cast<int>(m_input.templates.size()))
                return false;
            const auto & cand = m_input.templates[static_cast<std::size_t>(candTi)];
            return isGroundDomainUnit(cand.unitType, cand.bypassesGroundDefense);
        }
        return std::ranges::find(trTmpl.transportableTemplateIndices, candTi) !=
               trTmpl.transportableTemplateIndices.end();
    }

    namespace
    {
        void appendProjectedEnemySpawnOrder(
            ProductionModelInput & targetInp, const ProductionModelInput & mirrorInp,
            const ProductionBuildOrder & ord, std::int32_t delayWave,
            const std::vector<TilePoint> & existingWave0Tiles)
        {
            if (ord.templateIndex < 0 ||
                static_cast<std::size_t>(ord.templateIndex) >= mirrorInp.templates.size() ||
                ord.tile == INVALID_TILE)
            {
                return;
            }
            if (delayWave == 0 &&
                std::ranges::find(existingWave0Tiles, ord.tile) != existingWave0Tiles.end())
            {
                return;
            }
            const auto & et = mirrorInp.templates[static_cast<std::size_t>(ord.templateIndex)];
            ProductionEnemyUnit eu;
            eu.templateIndex = ord.templateIndex;
            eu.tile = ord.tile;
            eu.gridId = et.gridId;
            eu.replacementCost = et.cost;
            eu.hp = UNIFIED_PROD_FULL_HP;
            eu.movementPoints = et.movementPoints;
            eu.minRange = et.minRange;
            eu.maxRange = et.maxRange;
            eu.canMoveAndFire = et.canMoveAndFire;
            eu.canCounterOnRangeAttacks = et.canCounterOnRangeAttacks;
            eu.canCapture = et.canCapture;
            eu.captureRate = et.captureRate;
            eu.bypassesGroundScreen = et.bypassesGroundDefense;
            eu.isStealthCapable = et.isStealthCapable;
            eu.ignoresCollision = et.ignoresCollision;
            eu.unitType = et.unitType;
            eu.isProjected = true;
            eu.spawnDelayTurns = delayWave;
            const std::int32_t horizon = std::max<std::int32_t>(1, targetInp.horizonTurns);
            const MilliFunds capVal = ord.cost > 0 ? ord.cost : et.cost;
            const MilliFunds scaledCap = delayWave == 0
                ? capVal
                : (capVal * static_cast<MilliFunds>(std::max<std::int32_t>(0, horizon - delayWave))) / horizon;
            if (et.hasWeapons && scaledCap > 0)
            {
                targetInp.totalEnemyCombatCapital += scaledCap;
                if (isNavalUnitType(eu.unitType) && eu.canMoveAndFire)
                    targetInp.enemyNavalDirectCapital += scaledCap;
                if (eu.canMoveAndFire && !eu.canCapture && !eu.bypassesGroundScreen)
                {
                    targetInp.enemyDirectCapital += scaledCap;
                    if (delayWave == 0)
                        ++targetInp.enemyDirectCount;
                }
                if (delayWave >= 0 && delayWave < horizon)
                {
                    if (targetInp.enemyFutureCombatCapByTurn.size() < static_cast<std::size_t>(horizon))
                        targetInp.enemyFutureCombatCapByTurn.resize(static_cast<std::size_t>(horizon), 0);
                    for (std::int32_t t = delayWave; t < horizon; ++t)
                        targetInp.enemyFutureCombatCapByTurn[static_cast<std::size_t>(t)] += capVal;
                }
            }
            const std::size_t newEnemyIdx = targetInp.enemies.size();
            targetInp.enemies.push_back(eu);
            const std::size_t eTmplIdx = static_cast<std::size_t>(ord.templateIndex);
            for (std::size_t ti = 0; ti < targetInp.templates.size(); ++ti)
            {
                auto & t = targetInp.templates[ti];
                const double myD = eTmplIdx < t.baseDamageVsTemplate.size()
                    ? t.baseDamageVsTemplate[eTmplIdx] : 0.0;
                const double eD = ti < et.baseDamageVsTemplate.size()
                    ? et.baseDamageVsTemplate[ti] : 0.0;
                const bool canReturn = ProdInternal::canDefenderCounter(
                    t.minRange, et.minRange, et.maxRange, et.canCounterOnRangeAttacks);
                const bool canOurCtr = ProdInternal::canDefenderCounter(
                    et.minRange, t.minRange, t.maxRange, t.canCounterOnRangeAttacks);
                if (t.baseDamageVsEnemy.size() < newEnemyIdx)
                    t.baseDamageVsEnemy.resize(newEnemyIdx, 0.0);
                if (t.returnDamageFromEnemy.size() < newEnemyIdx)
                    t.returnDamageFromEnemy.resize(newEnemyIdx, 0.0);
                if (t.enemyFirstStrikeVsMe.size() < newEnemyIdx)
                    t.enemyFirstStrikeVsMe.resize(newEnemyIdx, 0.0);
                if (t.counterDamageWhenStruck.size() < newEnemyIdx)
                    t.counterDamageWhenStruck.resize(newEnemyIdx, 0.0);
                t.baseDamageVsEnemy.push_back(myD);
                t.returnDamageFromEnemy.push_back(canReturn ? eD : 0.0);
                t.enemyFirstStrikeVsMe.push_back(eD);
                t.counterDamageWhenStruck.push_back(canOurCtr ? myD : 0.0);
                if (!t.enemyCanAttackStealthedMe.empty() || ti < et.canAttackStealthedTemplate.size())
                {
                    if (t.enemyCanAttackStealthedMe.size() < newEnemyIdx)
                        t.enemyCanAttackStealthedMe.resize(newEnemyIdx, 1);
                    t.enemyCanAttackStealthedMe.push_back(
                        ti < et.canAttackStealthedTemplate.size()
                            ? et.canAttackStealthedTemplate[ti]
                            : static_cast<std::uint8_t>(et.canMoveAndFire ? 1 : 0));
                }
            }
        }
    } // namespace

    void UnifiedProductionModel::projectMissingEnemySpawns()
    {
        if (m_input.enemyRolloutPreprojected || m_input.horizonTurns <= 1)
            return;
        bool hasEnemySite = false;
        MilliFunds enemyWave0Funds = 0;
        MilliFunds enemySiteIncome = 0;
        for (const auto & s : m_input.sites)
        {
            if (s.owner != OwnerSign::Enemy || s.tile == INVALID_TILE || s.buildableTemplateIndices.empty())
                continue;
            hasEnemySite = true;
            enemyWave0Funds = std::max({enemyWave0Funds, s.ownerAvailableFunds, s.ownerLiquidFunds});
            enemySiteIncome = std::max({enemySiteIncome, s.ownerIncome, s.ownerNetPerTurnIncome});
        }
        if (!hasEnemySite || (enemyWave0Funds <= 0 && enemySiteIncome <= 0))
            return;

        ProductionModelInput curEInp = UnifiedProductionInternalAccess::buildMirroredEnemyInput(m_input, m_input.workLeft);
        curEInp.enemyRolloutPreprojected = true;
        curEInp.computeEnemySiteSurpluses = false;
        curEInp.nextTurnIncome = enemySiteIncome;
        curEInp.currentFunds = enemyWave0Funds;

        std::vector<TilePoint> enemySiteTiles;
        for (const auto & ms : curEInp.sites)
        {
            if (ms.owner != OwnerSign::Ours || ms.tile == INVALID_TILE)
                continue;
            enemySiteTiles.push_back(ms.tile);
        }
        if (enemySiteTiles.empty())
            return;

        std::vector<TilePoint> existingWave0Tiles;
        for (const auto & e : m_input.enemies)
        {
            if (e.hp > 0.0 && e.spawnDelayTurns == 0 && e.tile != INVALID_TILE)
                existingWave0Tiles.push_back(e.tile);
        }

        const std::int32_t eRollH = std::max<std::int32_t>(2, m_input.horizonTurns);
        UnifiedProductionModel eModel0(curEInp);
        eModel0.clearStoredWorkPointer();
        ProductionPlan prevPlan;
        prevPlan.remainingFunds = enemyWave0Funds;
        if (enemyWave0Funds > 0)
        {
            prevPlan = eModel0.planBuilds(enemySiteTiles, enemyWave0Funds, {}, m_input.workLeft);
            for (const auto & ord : prevPlan.orders)
                appendProjectedEnemySpawnOrder(m_input, curEInp, ord, 0, existingWave0Tiles);
        }

        std::optional<UnifiedProductionModel> rollingModel;
        for (std::int32_t tau = 1; tau < eRollH - 1; ++tau)
        {
            const UnifiedProductionModel & curRef = tau == 1 ? eModel0 : *rollingModel;
            const MilliFunds repairTau = curRef.m_input.nextTurnRepairBill;
            curEInp.horizonTurns = std::max<std::int32_t>(2, eRollH - tau);
            curEInp.computeOwnSiteSurpluses = false;
            if (!curRef.carryPurchasesForward(curEInp, prevPlan, true, m_input.workLeft))
                break;
            const MilliFunds waveBudget = std::max<MilliFunds>(0, prevPlan.remainingFunds + curEInp.nextTurnIncome - repairTau);
            const bool hasPendingClaimIncome = std::ranges::any_of(curEInp.properties, [&](const ProductionCapturableProperty & cp) {
                return cp.income > 0 && cp.claimedTurn > 0 && cp.claimedTurn < curEInp.horizonTurns;
            });
            if (waveBudget <= 0 && curEInp.nextTurnIncome <= 0 && !hasPendingClaimIncome)
                break;
            curEInp.currentFunds = waveBudget;
            curEInp.workLeft = m_input.workLeft;
            UnifiedProductionModel nextMdl = curRef.cloneForNextWave(curEInp);
            nextMdl.clearStoredWorkPointer();
            const ProductionPlan tauPlan = nextMdl.planBuilds(enemySiteTiles, waveBudget, {}, m_input.workLeft);
            for (const auto & ord : tauPlan.orders)
                appendProjectedEnemySpawnOrder(m_input, curEInp, ord, tau, existingWave0Tiles);
            prevPlan = tauPlan;
            rollingModel.emplace(std::move(nextMdl));
        }
        m_input.enemyRolloutPreprojected = true;
    }

    UnifiedProductionModel UnifiedProductionInternalAccess::buildModelWithSurplusOptions(
        ProductionModelInput input,
        std::vector<UnifiedProductionModel::PrecomputedForwardGrid> precomputedForward,
        SurplusPrecomputeOptions opts)
    {
        UnifiedProductionModel out;
        out.m_input = std::move(input);
        if (!out.valid())
            return out;
        out.projectMissingEnemySpawns();
        out.precomputePhaseForwardGrids(precomputedForward);
        if (out.m_input.sites.empty() && out.m_input.templates.empty())
            return out;
        if (out.m_fast)
        {
            out.m_fast->surplusSkipUnthreatenedOwnSites = opts.skipUnthreatenedOwnSites;
            out.m_fast->surplusSkipAllOwnSites = opts.skipAllOwnSites;
            if (!opts.nonOwnSiteMask.empty())
                out.m_fast->surplusNonOwnSiteMask.assign(opts.nonOwnSiteMask.begin(), opts.nonOwnSiteMask.end());
        }
        out.precomputePhaseCapperAndEnemyReach();
        out.precomputePhaseSiteFacts();
        out.precomputePhaseIndirectZones();
        out.precomputePhaseTransportGeometry();
        {
            auto & fast = *out.m_fast;
            FastCache::ScopedTimer dynTimer(fast.prof.enabled, &fast.prof.preDynNs);
            out.recomputeDynamicTables();
        }
        return out;
    }

    void UnifiedProductionModel::precompute(std::vector<PrecomputedForwardGrid> precomputedForward)
    {
        if (!valid())
            return;
        projectMissingEnemySpawns();
        precomputePhaseForwardGrids(precomputedForward);
        if (m_input.sites.empty() && m_input.templates.empty())
            return;
        precomputePhaseCapperAndEnemyReach();
        precomputePhaseSiteFacts();
        precomputePhaseIndirectZones();
        precomputePhaseTransportGeometry();
        {
            auto & fast = *m_fast;
            FastCache::ScopedTimer dynTimer(fast.prof.enabled, &fast.prof.preDynNs);
            recomputeDynamicTables();
        }
    }

    void UnifiedProductionModel::precomputePhaseForwardGrids(std::vector<PrecomputedForwardGrid> & precomputedForward)
    {
        const std::size_t siteCount = m_input.sites.size();
        const std::size_t tmplCount = m_input.templates.size();
        const std::size_t propCount = m_input.properties.size();
        const std::size_t gridCount = m_input.grids.size();
        const std::size_t cellCount =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        m_combatMoveTurns.assign(siteCount, std::vector<std::int32_t>(tmplCount, UNIFIED_PROD_UNREACHABLE_TURNS));

        auto fast = std::make_shared<FastCache>();
        FastCache::ScopedTimer preTimer(fast->prof.enabled, &fast->prof.preNs);
        auto & sc = *fast->sc;
        fast->siteCount = siteCount;
        fast->tmplCount = tmplCount;
        fast->enemyCount = m_input.enemies.size();
        fast->sitePrices = FastCache::buildSitePriceIndex(m_input);
        fast->hasFreshCapperTerrain = precomputedForward.empty();
        sc.tileForwardCost.reserve(PROD_PATH_CACHE_INITIAL_BUCKETS + precomputedForward.size());
        sc.target2MoveCache.reserve(PROD_TILE_ENEMY_CACHE_BUCKETS);
        sc.hardCounterAtSqCache.reserve(PROD_HARD_COUNTER_SQ_CACHE_BUCKETS);
        for (auto & entry : precomputedForward)
        {
            if (entry.gridId >= 0 && static_cast<std::size_t>(entry.gridId) < gridCount &&
                entry.origin != INVALID_TILE && entry.dist.size() == cellCount)
            {
                sc.tileForwardCost.emplace(ProdTileKey{entry.gridId, entry.origin.x, entry.origin.y},
                                           std::move(entry.dist));
            }
        }
        m_fast = fast;

        fast->tileToProp.assign(cellCount, -1);
        for (int pi = 0; pi < static_cast<int>(propCount); ++pi)
        {
            const TilePoint pt = m_input.properties[static_cast<std::size_t>(pi)].tile;
            if (pt.x >= 0 && pt.x < m_input.width && pt.y >= 0 && pt.y < m_input.height)
            {
                const std::size_t cell =
                    static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(m_input.width) +
                    static_cast<std::size_t>(pt.x);
                if (fast->tileToProp[cell] < 0)
                    fast->tileToProp[cell] = pi;
            }
        }
        if (siteCount == 0 && tmplCount == 0)
        {
            fast->dynSnap = fast->mutableDynSnap;
            return;
        }
        fast->tileToNonOwnSite.assign(cellCount, -1);
        fast->tileToOwnSite.assign(cellCount, -1);
        for (int si = 0; si < static_cast<int>(siteCount); ++si)
        {
            const auto & s = m_input.sites[static_cast<std::size_t>(si)];
            if (s.owner == OwnerSign::Ours)
            {
                ++fast->ownSiteCount;
                if (s.tile.x >= 0 && s.tile.x < m_input.width && s.tile.y >= 0 && s.tile.y < m_input.height)
                {
                    const std::size_t cell =
                        static_cast<std::size_t>(s.tile.y) * static_cast<std::size_t>(m_input.width) +
                        static_cast<std::size_t>(s.tile.x);
                    if (fast->tileToOwnSite[cell] < 0)
                        fast->tileToOwnSite[cell] = si;
                }
                for (const int ti : s.buildableTemplateIndices)
                {
                    if (ti >= 0 && ti < static_cast<int>(tmplCount))
                        fast->maxOwnBuildableCost = std::max(
                            fast->maxOwnBuildableCost, m_input.templates[static_cast<std::size_t>(ti)].cost);
                }
            }
            else if (s.tile.x >= 0 && s.tile.x < m_input.width && s.tile.y >= 0 && s.tile.y < m_input.height)
            {
                const std::size_t cell =
                    static_cast<std::size_t>(s.tile.y) * static_cast<std::size_t>(m_input.width) +
                    static_cast<std::size_t>(s.tile.x);
                if (fast->tileToNonOwnSite[cell] < 0)
                    fast->tileToNonOwnSite[cell] = si;
            }
        }

        m_liveGroundEnemyCount = 0;
        m_liveNavalEnemyCount = 0;
        for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
        {
            const auto & enemy = m_input.enemies[ei];
            if (enemy.hp <= 0.0)
                continue;
            const bool isNaval = isNavalUnitType(enemy.unitType);
            const bool isAir = isAirUnitType(enemy.unitType, enemy.bypassesGroundScreen);
            if (!isAir && enemy.replacementCost > 0)
            {
                if (isNaval)
                    ++m_liveNavalEnemyCount;
                else
                    ++m_liveGroundEnemyCount;
            }
            if (enemy.canMoveAndFire && enemy.spawnDelayTurns < m_input.horizonTurns && !enemy.ignoresCollision && !isAir)
            {
                fast->liveGroundMobileEnemies.push_back(ei);
                fast->liveGroundMobileMask.set(ei);
            }
        }
        m_totalFrontDirectSlots = (m_input.frontDirectSlotsMeasured || m_input.totalFrontDirectSlots > 0)
            ? m_input.totalFrontDirectSlots : computeFallbackDomainCutFor(m_input, gridCount, false);
        m_navalFrontDirectSlots = (m_input.frontDirectSlotsMeasured || m_input.navalFrontDirectSlots > 0)
            ? m_input.navalFrontDirectSlots : computeFallbackDomainCutFor(m_input, gridCount, true);
        const std::size_t enemyCount = m_input.enemies.size();
        fast->enemyCorridorWidthByEnemy.assign(enemyCount, 0);
        if (gridCount > 0 && enemyCount > 0)
        {
            std::vector<TilePoint> allOwnSiteTiles;
            for (const auto & s : m_input.sites)
            {
                if (s.owner == OwnerSign::Ours && s.tile != INVALID_TILE)
                    allOwnSiteTiles.push_back(s.tile);
            }
            if (allOwnSiteTiles.empty())
            {
                for (const auto & fu : m_input.friendlyCombatUnits)
                {
                    if (fu.liveCapital > 0 && fu.tile != INVALID_TILE)
                        allOwnSiteTiles.push_back(fu.tile);
                }
            }
            std::vector<std::int32_t> cutByGrid(gridCount, -1);
            for (std::size_t ei = 0; ei < enemyCount; ++ei)
            {
                const auto & enemy = m_input.enemies[ei];
                if (enemy.hp <= 0.0 || enemy.ignoresCollision || enemy.gridId < 0 ||
                    static_cast<std::size_t>(enemy.gridId) >= gridCount || enemy.tile == INVALID_TILE)
                {
                    continue;
                }
                const std::size_t gid = static_cast<std::size_t>(enemy.gridId);
                if (cutByGrid[gid] < 0)
                {
                    std::vector<TilePoint> sameGridEnemyTiles;
                    for (const auto & e2 : m_input.enemies)
                    {
                        if (e2.hp > 0.0 && !e2.isProjected && e2.gridId == enemy.gridId && e2.tile != INVALID_TILE)
                            sameGridEnemyTiles.push_back(e2.tile);
                    }
                    if (sameGridEnemyTiles.empty())
                        sameGridEnemyTiles.push_back(enemy.tile);
                    cutByGrid[gid] = computeGridCorridorMinCut(m_input.grids[gid], allOwnSiteTiles, sameGridEnemyTiles);
                }
                fast->enemyCorridorWidthByEnemy[ei] = cutByGrid[gid];
            }
        }

        // 1. Precompute forward Dijkstra only for (grid, site) pairs buildable at each site (or capper grids).
        sc.siteForwardByGrid.resize(gridCount);
        std::vector<std::uint8_t> siteNeedsGrid(gridCount * siteCount, 0);
        for (std::size_t si = 0; si < siteCount; ++si)
        {
            for (const int ti : m_input.sites[si].buildableTemplateIndices)
            {
                if (ti < 0 || ti >= static_cast<int>(tmplCount)) continue;
                const int g = m_input.templates[static_cast<std::size_t>(ti)].gridId;
                if (g >= 0 && static_cast<std::size_t>(g) < gridCount)
                    siteNeedsGrid[static_cast<std::size_t>(g) * siteCount + si] = 1;
            }
        }
        std::vector<ProdTileKey> missingForwardKeys;
        for (std::size_t g = 0; g < gridCount; ++g)
        {
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                if (siteNeedsGrid[g * siteCount + si] != 0)
                    queueMissingTileForward(sc.tileForwardCost, missingForwardKeys, static_cast<int>(g), m_input.sites[si].tile);
            }
        }
        for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
        {
            const auto & enemy = m_input.enemies[ei];
            if (enemy.hp <= 0.0 || enemy.tile == INVALID_TILE || enemy.movementPoints <= 0)
                continue;
            int eGrid = !m_input.grids.empty() ? 0 : -1;
            if (enemy.gridId >= 0 && enemy.gridId < static_cast<int>(gridCount))
                eGrid = enemy.gridId;
            if (eGrid >= 0)
                queueMissingTileForward(sc.tileForwardCost, missingForwardKeys, eGrid, enemy.tile);
        }
        prewarmTileForwards(m_input.grids, sc.tileForwardCost, missingForwardKeys);

        for (std::size_t g = 0; g < gridCount; ++g)
        {
            bool anyForG = false;
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                if (siteNeedsGrid[g * siteCount + si] != 0)
                {
                    anyForG = true;
                    break;
                }
            }
            if (!anyForG) continue;
            auto & gridFwd = sc.siteForwardByGrid[g];
            gridFwd.resize(siteCount);
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                if (siteNeedsGrid[g * siteCount + si] == 0) continue;
                pumpUiEventsIfDue();
                const auto * fwd = getTileForward(static_cast<int>(g), m_input.sites[si].tile);
                if (fwd != nullptr)
                    gridFwd[si] = *fwd;
            }
        }

        m_enemyForwardCost.clear();
        m_enemyForwardCost.resize(m_input.enemies.size());
        for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
        {
            const auto & enemy = m_input.enemies[ei];
            if (enemy.hp <= 0.0 || enemy.tile == INVALID_TILE || enemy.movementPoints <= 0)
                continue;
            int eGrid = !m_input.grids.empty() ? 0 : -1;
            if (enemy.gridId >= 0 && enemy.gridId < static_cast<int>(gridCount))
                eGrid = enemy.gridId;
            if (eGrid >= 0)
            {
                pumpUiEventsIfDue();
                const auto * fwd = getTileForward(eGrid, enemy.tile);
                if (fwd != nullptr)
                    m_enemyForwardCost[ei] = *fwd;
            }
        }

        struct ReverseTurnJob
        {
            int gridId{-1};
            std::int32_t minRange{1};
            std::int32_t maxRange{1};
            std::int32_t movementPoints{0};
            std::vector<int> targetIds;
            std::vector<TilePoint> targetTiles;
        };
        std::vector<ReverseTurnJob> reverseJobs;
        std::vector<int> tmplReverseJobIdx(tmplCount, -1);
        for (std::size_t ti = 0; ti < tmplCount; ++ti)
        {
            const auto & tmpl = m_input.templates[ti];
            if (!tmpl.hasWeapons || tmpl.movementPoints <= 0 ||
                tmpl.gridId < 0 || tmpl.gridId >= static_cast<int>(gridCount))
            {
                continue;
            }
            std::vector<TilePoint> targetTiles;
            std::vector<int> targetIds;
            for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
            {
                if (ei < tmpl.baseDamageVsEnemy.size() && tmpl.baseDamageVsEnemy[ei] > 0.0 &&
                    m_input.enemies[ei].tile != INVALID_TILE)
                {
                    targetTiles.push_back(m_input.enemies[ei].tile);
                    targetIds.push_back(static_cast<int>(ei));
                }
            }
            if (targetTiles.empty())
                continue;
            const std::int32_t effMaxR = tmpl.tileMaxRange.empty()
                ? tmpl.maxRange : std::max(tmpl.maxRange, tmpl.maxPossibleRange);
            int foundIdx = -1;
            for (std::size_t j = 0; j < reverseJobs.size(); ++j)
            {
                const auto & existing = reverseJobs[j];
                if (existing.gridId == tmpl.gridId && existing.minRange == tmpl.minRange &&
                    existing.maxRange == effMaxR && existing.movementPoints == tmpl.movementPoints &&
                    existing.targetIds == targetIds)
                {
                    foundIdx = static_cast<int>(j);
                    break;
                }
            }
            if (foundIdx < 0)
            {
                foundIdx = static_cast<int>(reverseJobs.size());
                reverseJobs.push_back(ReverseTurnJob{
                    tmpl.gridId, tmpl.minRange, effMaxR, tmpl.movementPoints,
                    std::move(targetIds), std::move(targetTiles)});
            }
            tmplReverseJobIdx[ti] = foundIdx;
        }
        std::vector<std::vector<std::int32_t>> builtReverseTurns(reverseJobs.size());
        const int revThreads = resolvedUnifiedThreadCount();
        if (reverseJobs.size() > 1 && revThreads > 1 && !detail::threadLocalInUnifiedPool())
        {
            UnifiedThreadPool::instance().parallelFor(
                static_cast<int>(reverseJobs.size()), revThreads,
                [&](int, int idx) {
                    const auto & job = reverseJobs[static_cast<std::size_t>(idx)];
                    builtReverseTurns[static_cast<std::size_t>(idx)] = buildReverseTurnSteppedTurns(
                        job.gridId, job.targetTiles, job.minRange, job.maxRange, job.movementPoints);
                });
        }
        else
        {
            for (std::size_t j = 0; j < reverseJobs.size(); ++j)
            {
                pumpUiEventsIfDue();
                const auto & job = reverseJobs[j];
                builtReverseTurns[j] = buildReverseTurnSteppedTurns(
                    job.gridId, job.targetTiles, job.minRange, job.maxRange, job.movementPoints);
            }
        }
        for (std::size_t ti = 0; ti < tmplCount; ++ti)
        {
            const int jobIdx = tmplReverseJobIdx[ti];
            if (jobIdx < 0)
                continue;
            const auto & turnsGrid = builtReverseTurns[static_cast<std::size_t>(jobIdx)];
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                const TilePoint st = m_input.sites[si].tile;
                if (st.x >= 0 && st.x < m_input.width && st.y >= 0 && st.y < m_input.height)
                {
                    const std::size_t cell =
                        static_cast<std::size_t>(st.y) * static_cast<std::size_t>(m_input.width) +
                        static_cast<std::size_t>(st.x);
                    if (cell < turnsGrid.size() && turnsGrid[cell] < UNIFIED_PROD_UNREACHABLE_TURNS)
                        m_combatMoveTurns[si][ti] = turnsGrid[cell];
                }
            }
        }
    }

    void UnifiedProductionModel::precomputePhaseCapperAndEnemyReach()
    {
        auto fast = m_fast;
        auto & sc = *fast->sc;
        const std::size_t siteCount = fast->siteCount;
        const std::size_t tmplCount = fast->tmplCount;
        const std::size_t propCount = m_input.properties.size();
        const std::size_t gridCount = m_input.grids.size();
        const std::size_t cellCount =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        FastCache::ScopedTimer preTimer(fast->prof.enabled, &fast->prof.preNs);

        // 2. Precompute capper distances from sites and between unowned properties per capper grid.
        std::vector<int> capperGrids;
        for (const auto & tmpl : m_input.templates)
        {
            if (tmpl.canCapture && tmpl.captureRate > 0 && tmpl.movementPoints > 0 &&
                tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(gridCount) &&
                std::ranges::find(capperGrids, tmpl.gridId) == capperGrids.end())
            {
                capperGrids.push_back(tmpl.gridId);
            }
        }
        sc.siteToPropByGrid.resize(gridCount);
        sc.propToPropByGrid.resize(gridCount);
        std::vector<ProdTileKey> missingPropForwards;
        for (const int g : capperGrids)
        {
            for (std::size_t si = 0; si < siteCount; ++si)
                queueMissingTileForward(sc.tileForwardCost, missingPropForwards, g, m_input.sites[si].tile);
            for (std::size_t pA = 0; pA < propCount; ++pA)
                queueMissingTileForward(sc.tileForwardCost, missingPropForwards, g, m_input.properties[pA].tile);
        }
        prewarmTileForwards(m_input.grids, sc.tileForwardCost, missingPropForwards);
        for (const int g : capperGrids)
        {
            auto & siteToProp = sc.siteToPropByGrid[static_cast<std::size_t>(g)];
            siteToProp.assign(siteCount, std::vector<std::int32_t>(propCount, std::numeric_limits<std::int32_t>::max()));
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                const auto * fwdPtr = getSiteForward(g, static_cast<int>(si));
                if (fwdPtr == nullptr) continue;
                const auto & fwd = *fwdPtr;
                for (std::size_t pi = 0; pi < propCount; ++pi)
                {
                    const TilePoint pt = m_input.properties[pi].tile;
                    if (pt.x >= 0 && pt.x < m_input.width && pt.y >= 0 && pt.y < m_input.height)
                    {
                        const std::size_t cell =
                            static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(m_input.width) +
                            static_cast<std::size_t>(pt.x);
                        siteToProp[si][pi] = fwd[cell];
                    }
                }
            }
            auto & propToProp = sc.propToPropByGrid[static_cast<std::size_t>(g)];
            propToProp.assign(propCount, std::vector<std::int32_t>(propCount, std::numeric_limits<std::int32_t>::max()));
            for (std::size_t pA = 0; pA < propCount; ++pA)
            {
                const auto * fwdPtr = getTileForward(g, m_input.properties[pA].tile);
                if (fwdPtr == nullptr) continue;
                const auto & fwd = *fwdPtr;
                for (std::size_t pB = 0; pB < propCount; ++pB)
                {
                    const TilePoint pt = m_input.properties[pB].tile;
                    if (pt.x >= 0 && pt.x < m_input.width && pt.y >= 0 && pt.y < m_input.height)
                    {
                        const std::size_t cell =
                            static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(m_input.width) +
                            static_cast<std::size_t>(pt.x);
                        propToProp[pA][pB] = fwd[cell];
                    }
                }
            }
        }

        fast->siteBuildsOnlyAir.assign(siteCount, 0);
        fast->siteMinArrival.assign(siteCount, UNIFIED_PROD_UNREACHABLE_TURNS);
        for (std::size_t si = 0; si < siteCount; ++si)
        {
            bool any = false;
            bool allAir = true;
            std::int32_t bestArr = UNIFIED_PROD_UNREACHABLE_TURNS;
            for (const int ti : m_input.sites[si].buildableTemplateIndices)
            {
                if (ti < 0 || ti >= static_cast<int>(tmplCount)) continue;
                any = true;
                const auto & t = m_input.templates[static_cast<std::size_t>(ti)];
                if (!isAirUnitType(t.unitType, t.bypassesGroundDefense))
                    allAir = false;
                bestArr = std::min(bestArr, m_combatMoveTurns[si][static_cast<std::size_t>(ti)]);
            }
            fast->siteBuildsOnlyAir[si] = (any && allAir) ? 1 : 0;
            fast->siteMinArrival[si] = bestArr;
        }

        sc.enemyAttackTurnsGrid.resize(m_input.enemies.size());
        std::vector<TurnSteppedKey> missingEnemyTsKeys;
        for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
        {
            const auto & e = m_input.enemies[ei];
            if (e.tile == INVALID_TILE || cellCount == 0 || !e.canMoveAndFire || e.movementPoints <= 0 ||
                ei >= m_enemyForwardCost.size() || m_enemyForwardCost[ei].empty())
            {
                continue;
            }
            int eGridId = !m_input.grids.empty() ? 0 : -1;
            if (e.gridId >= 0 && e.gridId < static_cast<int>(gridCount))
                eGridId = e.gridId;
            if (eGridId < 0)
                continue;
            const auto & grid = m_input.grids[static_cast<std::size_t>(eGridId)];
            if (grid.maxEdgeCost() <= 1 || !grid.onGrid(e.tile.x, e.tile.y))
                continue;
            const TurnSteppedKey tsKey{eGridId, e.tile.x, e.tile.y, e.movementPoints};
            if (!sc.turnSteppedTurns.contains(tsKey) &&
                std::ranges::find(missingEnemyTsKeys, tsKey) == missingEnemyTsKeys.end())
            {
                missingEnemyTsKeys.push_back(tsKey);
            }
        }
        const int enemyTsThreads = resolvedUnifiedThreadCount();
        if (missingEnemyTsKeys.size() > 1 && enemyTsThreads > 1 && !detail::threadLocalInUnifiedPool())
        {
            std::vector<std::vector<std::int32_t>> builtEnemyTs(missingEnemyTsKeys.size());
            UnifiedThreadPool::instance().parallelFor(
                static_cast<int>(missingEnemyTsKeys.size()), enemyTsThreads,
                [&](int, int idx) {
                    const auto & k = missingEnemyTsKeys[static_cast<std::size_t>(idx)];
                    builtEnemyTs[static_cast<std::size_t>(idx)] = buildTurnSteppedTurns(
                        m_input.grids[static_cast<std::size_t>(k.gridId)], TilePoint{k.x, k.y}, k.mp);
                });
            for (std::size_t i = 0; i < missingEnemyTsKeys.size(); ++i)
                sc.turnSteppedTurns.emplace(missingEnemyTsKeys[i], std::move(builtEnemyTs[i]));
        }
        std::vector<std::int32_t> ringBestCost;
        for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
        {
            const auto & e = m_input.enemies[ei];
            if (e.tile == INVALID_TILE || cellCount == 0)
                continue;
            auto & outGrid = sc.enemyAttackTurnsGrid[ei];
            outGrid.assign(cellCount, UNIFIED_PROD_UNREACHABLE_TURNS);
            const std::int32_t minR = std::max<std::int32_t>(1, e.minRange);
            const std::int32_t maxR = std::max<std::int32_t>(minR, e.maxRange);
            if (e.canMoveAndFire && e.movementPoints > 0 &&
                ei < m_enemyForwardCost.size() && !m_enemyForwardCost[ei].empty())
            {
                int eGridId = !m_input.grids.empty() ? 0 : -1;
                if (e.gridId >= 0 && e.gridId < static_cast<int>(gridCount))
                    eGridId = e.gridId;
                const bool useStepped = eGridId >= 0 && m_input.grids[static_cast<std::size_t>(eGridId)].maxEdgeCost() > 1;
                const std::vector<std::int32_t> * steppedPtr =
                    useStepped ? getTurnSteppedTurns(eGridId, e.tile, e.movementPoints) : nullptr;
                const bool hasStepped = steppedPtr != nullptr && steppedPtr->size() >= cellCount;
                const auto & srcGrid = hasStepped ? *steppedPtr : m_enemyForwardCost[ei];
                const std::int32_t unreachVal = hasStepped
                    ? UNIFIED_PROD_UNREACHABLE_TURNS : std::numeric_limits<std::int32_t>::max();
                ringBestCost.assign(cellCount, unreachVal);
                if (minR == 1 && maxR == 1)
                {
                    const int w = m_input.width;
                    const int h = m_input.height;
                    for (int sy = 0; sy < h; ++sy)
                    {
                        const std::size_t rowOff = static_cast<std::size_t>(sy) * static_cast<std::size_t>(w);
                        for (int sx = 0; sx < w; ++sx)
                        {
                            const std::int32_t c = srcGrid[rowOff + static_cast<std::size_t>(sx)];
                            if (c >= unreachVal)
                                continue;
                            if (sx > 0 && c < ringBestCost[rowOff + static_cast<std::size_t>(sx - 1)])
                                ringBestCost[rowOff + static_cast<std::size_t>(sx - 1)] = c;
                            if (sx + 1 < w && c < ringBestCost[rowOff + static_cast<std::size_t>(sx + 1)])
                                ringBestCost[rowOff + static_cast<std::size_t>(sx + 1)] = c;
                            if (sy > 0 && c < ringBestCost[rowOff - static_cast<std::size_t>(w) + static_cast<std::size_t>(sx)])
                                ringBestCost[rowOff - static_cast<std::size_t>(w) + static_cast<std::size_t>(sx)] = c;
                            if (sy + 1 < h && c < ringBestCost[rowOff + static_cast<std::size_t>(w) + static_cast<std::size_t>(sx)])
                                ringBestCost[rowOff + static_cast<std::size_t>(w) + static_cast<std::size_t>(sx)] = c;
                        }
                    }
                }
                else
                {
                    for (int sy = 0; sy < m_input.height; ++sy)
                    {
                        for (int sx = 0; sx < m_input.width; ++sx)
                        {
                            const std::size_t sIdx =
                                static_cast<std::size_t>(sy) * static_cast<std::size_t>(m_input.width) +
                                static_cast<std::size_t>(sx);
                            const std::int32_t c = srcGrid[sIdx];
                            if (c >= unreachVal)
                                continue;
                            const int ty0 = std::max(0, sy - maxR);
                            const int ty1 = std::min(m_input.height - 1, sy + maxR);
                            for (int ty = ty0; ty <= ty1; ++ty)
                            {
                                const int dy = std::abs(ty - sy);
                                const int remX = maxR - dy;
                                const int tx0 = std::max(0, sx - remX);
                                const int tx1 = std::min(m_input.width - 1, sx + remX);
                                for (int tx = tx0; tx <= tx1; ++tx)
                                {
                                    const int d = std::abs(tx - sx) + dy;
                                    if (d < minR)
                                        continue;
                                    const std::size_t tIdx =
                                        static_cast<std::size_t>(ty) * static_cast<std::size_t>(m_input.width) +
                                        static_cast<std::size_t>(tx);
                                    if (c < ringBestCost[tIdx])
                                        ringBestCost[tIdx] = c;
                                }
                            }
                        }
                    }
                }
                for (std::size_t cIdx = 0; cIdx < cellCount; ++cIdx)
                {
                    if (ringBestCost[cIdx] < unreachVal)
                    {
                        const std::int32_t costTurns =
                            ringBestCost[cIdx] == 0 ? 0 : (ringBestCost[cIdx] + e.movementPoints - 1) / e.movementPoints;
                        outGrid[cIdx] = e.spawnDelayTurns + (hasStepped ? ringBestCost[cIdx] : costTurns);
                    }
                }
            }
            const int ty0 = std::max(0, e.tile.y - maxR);
            const int ty1 = std::min(m_input.height - 1, e.tile.y + maxR);
            for (int ty = ty0; ty <= ty1; ++ty)
            {
                const int dy = std::abs(ty - e.tile.y);
                const int remX = maxR - dy;
                const int tx0 = std::max(0, e.tile.x - remX);
                const int tx1 = std::min(m_input.width - 1, e.tile.x + remX);
                for (int tx = tx0; tx <= tx1; ++tx)
                {
                    if (std::abs(tx - e.tile.x) + dy < minR)
                        continue;
                    const std::size_t tIdx =
                        static_cast<std::size_t>(ty) * static_cast<std::size_t>(m_input.width) +
                        static_cast<std::size_t>(tx);
                    outGrid[tIdx] = e.spawnDelayTurns;
                }
            }
        }

        sc.siteTmplPrecomputed.assign(siteCount * tmplCount, 0);
        sc.siteToEnemyMoveTurns.assign(siteCount * tmplCount * m_input.enemies.size(), UNIFIED_PROD_UNREACHABLE_TURNS);
        sc.siteToEnemyBestSq.assign(siteCount * tmplCount * m_input.enemies.size(), INVALID_TILE);
        sc.tmplAmbushAlways.assign(tmplCount, {});
        sc.tmplAmbushUnscreened.assign(tmplCount, {});
        sc.tmplHardCounters.assign(tmplCount, {});
        for (std::size_t ti = 0; ti < tmplCount; ++ti)
        {
            const auto & tmpl = m_input.templates[ti];
            if (!tmpl.hasWeapons || tmpl.movementPoints <= 0)
                continue;
            for (std::size_t ej = 0; ej < m_input.enemies.size(); ++ej)
            {
                const auto & rep = m_input.enemies[ej];
                const double strike = (ej < tmpl.enemyFirstStrikeVsMe.size() && enemyCanStrikeTemplate(tmpl, ej, rep))
                    ? tmpl.enemyFirstStrikeVsMe[ej] : 0.0;
                if (rep.hp <= 0.0 || strike <= 0.0)
                    continue;
                const bool skippedWhenScreened = !rep.ignoresCollision && rep.maxRange <= 1 &&
                    !(isAirUnitType(rep.unitType, rep.bypassesGroundScreen) && rep.gridId < 0);
                if (!tmpl.canMoveAndFire && rep.canMoveAndFire)
                {
                    if (skippedWhenScreened)
                        sc.tmplAmbushUnscreened[ti].push_back({static_cast<int>(ej), strike});
                    else
                        sc.tmplAmbushAlways[ti].push_back({static_cast<int>(ej), strike});
                }
                if (rep.replacementCost > 0 && rep.tile != INVALID_TILE)
                {
                    const double myD = ej < tmpl.baseDamageVsEnemy.size()
                        ? tmpl.baseDamageVsEnemy[ej] : UNIFIED_PROD_UNCOMPUTED_DAMAGE;
                    const double retD = ej < tmpl.returnDamageFromEnemy.size() ? tmpl.returnDamageFromEnemy[ej] : 0.0;
                    const double rawHit =
                        (strike * (rep.hp / UNIFIED_PROD_FULL_HP)) / UNIFIED_PROD_HP_PERCENT_PER_STEP;
                    const bool netPos = modelFirstStrikeNetTrade(tmpl, rep, myD, retD, tmpl.minRange) > 0.0;
                    sc.tmplHardCounters[ti].push_back(FastCache::HardCounterEnemyEntry{
                        static_cast<int>(ej), rawHit, netPos, skippedWhenScreened, rep.canMoveAndFire});
                }
            }
        }
        fast->activeCapperProps.clear();
        fast->activeCapperProps.reserve(propCount);
        for (std::size_t p = 0; p < propCount; ++p)
        {
            if (!m_input.properties[p].blocked)
                fast->activeCapperProps.push_back(static_cast<int>(p));
        }
        sc.siteTmplHasReachableCapProp.assign(siteCount * tmplCount, 0);
        sc.siteTmplCombatMeta.resize(siteCount * tmplCount);
        sc.factoryCounters.resize(siteCount * tmplCount);
        {
            FastCache::ScopedTimer stTimer(fast->prof.enabled, &fast->prof.preStNs);
            std::vector<std::pair<int, int>> siteTmplPairs;
            std::vector<std::uint8_t> pairSeen(siteCount * tmplCount, 0);
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                for (const int ti : m_input.sites[si].buildableTemplateIndices)
                {
                    if (ti < 0 || ti >= static_cast<int>(tmplCount))
                        continue;
                    const std::size_t stKey = si * tmplCount + static_cast<std::size_t>(ti);
                    if (pairSeen[stKey] == 0)
                    {
                        pairSeen[stKey] = 1;
                        siteTmplPairs.emplace_back(static_cast<int>(si), ti);
                    }
                }
            }
            const int preThreads = resolvedUnifiedThreadCount();
            if (siteTmplPairs.size() >= PROD_PARALLEL_PRECOMPUTE_MIN_PAIRS &&
                preThreads > 1 && !detail::threadLocalInUnifiedPool())
            {
                // Pre-populate shared forward/turn-stepped/enemy lookup maps on main thread so ensureSiteTmplPrecomputed is lock-free.
                std::vector<TurnSteppedKey> pendingTsKeys;
                const auto queueTsKey = [&](int gridId, TilePoint origin, std::int32_t mp) {
                    if (mp <= 0 || gridId < 0 || gridId >= static_cast<int>(gridCount))
                        return;
                    const auto & g = m_input.grids[static_cast<std::size_t>(gridId)];
                    if (g.maxEdgeCost() <= 1 || !g.onGrid(origin.x, origin.y))
                        return;
                    const TurnSteppedKey tsKey{gridId, origin.x, origin.y, mp};
                    if (!sc.turnSteppedTurns.contains(tsKey) &&
                        std::ranges::find(pendingTsKeys, tsKey) == pendingTsKeys.end())
                    {
                        pendingTsKeys.push_back(tsKey);
                    }
                };
                int groundCapGridId = -1;
                for (const auto & ct : m_input.templates)
                {
                    if (ct.canCapture && isGroundDomainUnit(ct.unitType, ct.bypassesGroundDefense) &&
                        ct.gridId >= 0 && ct.gridId < static_cast<int>(gridCount))
                    {
                        groundCapGridId = ct.gridId;
                        break;
                    }
                }
                for (const auto & [si, ti] : siteTmplPairs)
                {
                    const auto & tmpl = m_input.templates[static_cast<std::size_t>(ti)];
                    int effGrid = !m_input.grids.empty() ? 0 : -1;
                    if (tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(gridCount))
                        effGrid = tmpl.gridId;
                    if (effGrid >= 0)
                        (void)getSiteForward(effGrid, si);
                    if (groundCapGridId >= 0)
                        (void)getSiteForward(groundCapGridId, si);
                    queueTsKey(tmpl.gridId, m_input.sites[static_cast<std::size_t>(si)].tile, tmpl.movementPoints);
                }
                for (const auto & enemy : m_input.enemies)
                {
                    if (enemy.hp <= 0.0 || enemy.tile == INVALID_TILE ||
                        enemy.gridId < 0 || enemy.gridId >= static_cast<int>(gridCount))
                    {
                        continue;
                    }
                    (void)getTileForward(enemy.gridId, enemy.tile);
                    queueTsKey(enemy.gridId, enemy.tile, enemy.movementPoints);
                }
                if (!pendingTsKeys.empty())
                {
                    std::vector<std::vector<std::int32_t>> builtTs(pendingTsKeys.size());
                    UnifiedThreadPool::instance().parallelFor(
                        static_cast<int>(pendingTsKeys.size()), preThreads,
                        [&](int, int idx) {
                            const auto & k = pendingTsKeys[static_cast<std::size_t>(idx)];
                            builtTs[static_cast<std::size_t>(idx)] = buildTurnSteppedTurns(
                                m_input.grids[static_cast<std::size_t>(k.gridId)], TilePoint{k.x, k.y}, k.mp);
                        });
                    for (std::size_t i = 0; i < pendingTsKeys.size(); ++i)
                        sc.turnSteppedTurns.emplace(pendingTsKeys[i], std::move(builtTs[i]));
                }
                UnifiedThreadPool::instance().parallelFor(
                    static_cast<int>(siteTmplPairs.size()), preThreads,
                    [&](int, int idx) {
                        const auto [si, ti] = siteTmplPairs[static_cast<std::size_t>(idx)];
                        ensureSiteTmplPrecomputed(si, ti);
                    });
            }
            else
            {
                for (const auto & [si, ti] : siteTmplPairs)
                    ensureSiteTmplPrecomputed(si, ti);
            }
        }

        fast->enemyDefendsProp.assign(propCount, 0);
        fast->enemyContestingNeutralPropEnemies.assign(propCount, {});
        fast->neutralContestEnemyList.clear();
        fast->neutralContestEnemyMask.clear();
        for (std::size_t p = 0; p < propCount; ++p)
        {
            const auto & prop = m_input.properties[p];
            if (prop.owner == OwnerSign::Enemy)
            {
                for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                {
                    const auto & e = m_input.enemies[ei];
                    if (e.hp <= 0.0 || e.isProjected || e.tile == INVALID_TILE)
                        continue;
                    if (e.tile == prop.tile ||
                        (!e.canCapture && e.replacementCost > 0 && enemyAttackTurnsToTile(ei, prop.tile) <= 1))
                    {
                        fast->enemyDefendsProp[p] = 1;
                        break;
                    }
                }
            }
            else if (prop.owner == OwnerSign::Neutral)
            {
                for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                {
                    const auto & e = m_input.enemies[ei];
                    if (e.hp <= 0.0 || e.isProjected || e.tile == INVALID_TILE)
                        continue;
                    if (e.tile == prop.tile || enemyAttackTurnsToTile(ei, prop.tile) <= 1)
                    {
                        fast->enemyContestingNeutralPropEnemies[p].push_back(ei);
                        fast->neutralContestEnemyMask.set(ei);
                    }
                }
            }
        }
        for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
        {
            if (fast->neutralContestEnemyMask.test(ei))
                fast->neutralContestEnemyList.push_back(ei);
        }
    }

    void UnifiedProductionModel::precomputePhaseSiteFacts()
    {
        auto fast = m_fast;
        auto & sc = *fast->sc;
        const std::size_t siteCount = fast->siteCount;
        const std::size_t tmplCount = fast->tmplCount;
        FastCache::ScopedTimer preTimer(fast->prof.enabled, &fast->prof.preNs);

        fast->siteMinDirectVehicleCost.assign(siteCount, 0);
        fast->siteMinBuildableCost.assign(siteCount, std::numeric_limits<MilliFunds>::max());
        fast->siteMaxBuildableCost.assign(siteCount, 0);
        fast->siteHasE0PadEvent.assign(siteCount, 0);
        fast->siteE0Strikers.assign(siteCount, {});
        fast->siteE0Cappers.assign(siteCount, {});
        fast->siteE1Cappers.assign(siteCount, {});
        sc.siteE0StrikerMask.assign(siteCount, {});
        sc.siteE1CapperMask.assign(siteCount, {});
        sc.minOwnBuildableCost = std::numeric_limits<MilliFunds>::max();
        sc.maxOwnMinDirectVehicleCost = 0;
        fast->hasOwnNavalSite = false;
        fast->hasAnyStealthTemplate = false;
        for (const auto & t : m_input.templates)
        {
            if (t.isStealthCapable)
            {
                fast->hasAnyStealthTemplate = true;
                break;
            }
        }
        std::vector<std::uint8_t> ownCovMark(m_input.enemies.size(), 0);
        std::vector<std::uint8_t> ownStopMark(m_input.enemies.size(), 0);
        for (std::size_t si = 0; si < siteCount; ++si)
        {
            const auto & site = m_input.sites[si];
            MilliFunds minC = 0;
            MilliFunds minAny = std::numeric_limits<MilliFunds>::max();
            MilliFunds maxAny = 0;
            for (const int ti : site.buildableTemplateIndices)
            {
                if (ti < 0 || ti >= static_cast<int>(tmplCount)) continue;
                const auto & t = m_input.templates[static_cast<std::size_t>(ti)];
                const MilliFunds cost0 = templateCostFor(static_cast<int>(si), ti, 0);
                const MilliFunds costFut = templateCostFor(static_cast<int>(si), ti, 1);
                const MilliFunds minWaveCost = (cost0 > 0 && costFut > 0) ? std::min(cost0, costFut)
                                                                          : std::max(cost0, costFut);
                const MilliFunds maxWaveCost = std::max(cost0, costFut);
                if (minWaveCost > 0)
                {
                    if (minWaveCost < minAny) minAny = minWaveCost;
                    if (maxWaveCost > maxAny) maxAny = maxWaveCost;
                }
                if (site.owner == OwnerSign::Ours)
                {
                    if (minWaveCost > 0 && minWaveCost < sc.minOwnBuildableCost)
                        sc.minOwnBuildableCost = minWaveCost;
                    if ((t.unitType & GameEnums::UnitType_Naval) != 0)
                        fast->hasOwnNavalSite = true;
                    const std::size_t stKey = si * tmplCount + static_cast<std::size_t>(ti);
                    if (stKey < sc.siteTmplCombatMeta.size())
                    {
                        for (const std::size_t ei : sc.siteTmplCombatMeta[stKey].covRelevantEnemies)
                            ownCovMark[ei] = 1;
                        for (const std::size_t ei : sc.siteTmplCombatMeta[stKey].stopRelevantEnemies)
                            ownStopMark[ei] = 1;
                    }
                }
                if (t.hasWeapons && t.canMoveAndFire && !t.canCapture &&
                    isGroundDomainUnit(t.unitType, t.bypassesGroundDefense) &&
                    t.cost > 0 && (minC == 0 || t.cost < minC))
                    minC = t.cost;
            }
            fast->siteMinDirectVehicleCost[si] = minC;
            fast->siteMinBuildableCost[si] = minAny;
            fast->siteMaxBuildableCost[si] = maxAny;
            if (site.owner == OwnerSign::Ours)
            {
                if (minC > sc.maxOwnMinDirectVehicleCost)
                    sc.maxOwnMinDirectVehicleCost = minC;
                for (std::size_t ei = 0; ei < site.enemyCanStrikeInE0.size() && ei < m_input.enemies.size(); ++ei)
                {
                    if (site.enemyCanStrikeInE0[ei] != 0 && m_input.enemies[ei].hp > 0.0)
                    {
                        fast->siteE0Strikers[si].push_back(ei);
                        ownCovMark[ei] = 1;
                        sc.siteE0StrikerMask[si].set(ei);
                    }
                }
                for (std::size_t ei = 0; ei < site.enemyCapperCanStepInE0.size() && ei < m_input.enemies.size(); ++ei)
                {
                    if (site.enemyCapperCanStepInE0[ei] != 0)
                        fast->siteE0Cappers[si].push_back(ei);
                }
                for (std::size_t ei = 0; ei < site.enemyCapperCanStepInE1.size() && ei < m_input.enemies.size(); ++ei)
                {
                    if (site.enemyCapperCanStepInE1[ei] != 0)
                    {
                        fast->siteE1Cappers[si].push_back(ei);
                        ownCovMark[ei] = 1;
                        sc.siteE1CapperMask[si].set(ei);
                    }
                }
                if (!fast->siteE0Strikers[si].empty() || !fast->siteE0Cappers[si].empty() || !fast->siteE1Cappers[si].empty())
                    fast->siteHasE0PadEvent[si] = 1;
            }
        }
        sc.ownCovRelevantEnemies.clear();
        sc.ownStopRelevantEnemies.clear();
        for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
        {
            if (ownCovMark[ei] != 0)
                sc.ownCovRelevantEnemies.push_back(ei);
            if (ownStopMark[ei] != 0)
                sc.ownStopRelevantEnemies.push_back(ei);
        }
        sc.siteTmplE0Spawn0.assign(siteCount * tmplCount, {});
        sc.siteTmplE0Spawn0Ready.assign(siteCount * tmplCount, 0);

        for (const auto & enemy : m_input.enemies)
        {
            if (enemy.hp > 0.0 && enemy.canMoveAndFire &&
                !isAirUnitType(enemy.unitType, enemy.bypassesGroundScreen) &&
                !enemy.canCapture && !enemy.isProjected)
            {
                const MilliFunds cap = static_cast<MilliFunds>(std::llround(
                    static_cast<double>(enemy.replacementCost) * (enemy.hp / UNIFIED_PROD_FULL_HP)));
                if (isNavalUnitType(enemy.unitType))
                    fast->sortedNavalDirectEnemyCaps.push_back(cap);
                else
                    fast->sortedDirectEnemyCaps.push_back(cap);
            }
        }
        std::ranges::sort(fast->sortedDirectEnemyCaps, std::greater<>{});
        std::ranges::sort(fast->sortedNavalDirectEnemyCaps, std::greater<>{});
        fast->minGroundScreenCost = 0;
        fast->minGroundIndirectCost = 0;
        fast->minNavalScreenCost = 0;
        fast->minNavalIndirectCost = 0;
        for (const auto & tmpl : m_input.templates)
        {
            if (tmpl.cost <= 0)
                continue;
            const bool isNaval = isNavalUnitType(tmpl.unitType);
            if (isNaval)
            {
                if (!tmpl.ignoresCollision && tmpl.canMoveAndFire &&
                    (fast->minNavalScreenCost == 0 || tmpl.cost < fast->minNavalScreenCost))
                {
                    fast->minNavalScreenCost = tmpl.cost;
                }
                if (!tmpl.canMoveAndFire && tmpl.maxRange > 1 && tmpl.hasWeapons &&
                    (fast->minNavalIndirectCost == 0 || tmpl.cost < fast->minNavalIndirectCost))
                {
                    fast->minNavalIndirectCost = tmpl.cost;
                }
            }
            else
            {
                if (!tmpl.ignoresCollision && tmpl.canMoveAndFire &&
                    (fast->minGroundScreenCost == 0 || tmpl.cost < fast->minGroundScreenCost))
                {
                    fast->minGroundScreenCost = tmpl.cost;
                }
                if (!isAirUnitType(tmpl.unitType, tmpl.bypassesGroundDefense) &&
                    !tmpl.canMoveAndFire && tmpl.maxRange > 1 && tmpl.hasWeapons &&
                    (fast->minGroundIndirectCost == 0 || tmpl.cost < fast->minGroundIndirectCost))
                {
                    fast->minGroundIndirectCost = tmpl.cost;
                }
            }
        }
        fast->liveDirectEnemyCap = m_input.enemyDirectCapital;
        if (fast->liveDirectEnemyCap <= 0)
        {
            for (const MilliFunds cap : fast->sortedDirectEnemyCaps)
                fast->liveDirectEnemyCap += cap;
        }
        fast->liveNavalDirectEnemyCap = m_input.enemyNavalDirectCapital;
        if (fast->liveNavalDirectEnemyCap <= 0)
        {
            for (const MilliFunds cap : fast->sortedNavalDirectEnemyCaps)
                fast->liveNavalDirectEnemyCap += cap;
        }
        if (!fast->sortedDirectEnemyCaps.empty())
        {
            fast->groundDirectEnemyCount = static_cast<std::int32_t>(fast->sortedDirectEnemyCaps.size());
            const std::int32_t capCount = m_totalFrontDirectSlots > 0
                ? std::min(m_totalFrontDirectSlots, fast->groundDirectEnemyCount)
                : fast->groundDirectEnemyCount;
            for (std::int32_t k = 0; k < capCount; ++k)
                fast->groundSimulEnemyDirectCap += fast->sortedDirectEnemyCaps[static_cast<std::size_t>(k)];
        }
        else if (fast->liveDirectEnemyCap > 0)
        {
            fast->groundDirectEnemyCount = std::max<std::int32_t>(1, m_input.enemyDirectCount);
            fast->groundSimulEnemyDirectCap = fast->liveDirectEnemyCap;
        }
        if (!fast->sortedNavalDirectEnemyCaps.empty())
        {
            fast->navalDirectEnemyCount = static_cast<std::int32_t>(fast->sortedNavalDirectEnemyCaps.size());
            const std::int32_t navalCapCount = m_navalFrontDirectSlots > 0
                ? std::min(m_navalFrontDirectSlots, fast->navalDirectEnemyCount)
                : fast->navalDirectEnemyCount;
            for (std::int32_t k = 0; k < navalCapCount; ++k)
                fast->navalSimulEnemyDirectCap += fast->sortedNavalDirectEnemyCaps[static_cast<std::size_t>(k)];
        }
        else if (fast->liveNavalDirectEnemyCap > 0)
        {
            fast->navalDirectEnemyCount = std::max<std::int32_t>(1, m_input.enemyNavalDirectCount);
            fast->navalSimulEnemyDirectCap = fast->liveNavalDirectEnemyCap;
        }
        fast->groundEnemyStrikersByTmpl.assign(tmplCount, 0);
        for (std::size_t ti = 0; ti < tmplCount; ++ti)
        {
            const auto & tmpl = m_input.templates[ti];
            if (tmpl.ignoresCollision)
                continue;
            std::int32_t strikers = 0;
            for (const auto & enemy : m_input.enemies)
            {
                if (enemy.hp > 0.0 && enemy.canMoveAndFire && !enemy.ignoresCollision &&
                    !(enemy.bypassesGroundScreen && enemy.gridId < 0) &&
                    !(enemy.canCapture && enemy.replacementCost <= tmpl.cost) &&
                    enemy.spawnDelayTurns < m_input.horizonTurns)
                {
                    ++strikers;
                }
            }
            fast->groundEnemyStrikersByTmpl[ti] = strikers;
        }
    }

    void UnifiedProductionModel::precomputePhaseIndirectZones()
    {
        auto fast = m_fast;
        const std::size_t siteCount = fast->siteCount;
        const std::size_t tmplCount = fast->tmplCount;
        const std::size_t propCount = m_input.properties.size();
        const std::size_t gridCount = m_input.grids.size();
        FastCache::ScopedTimer preTimer(fast->prof.enabled, &fast->prof.preNs);

        // Precompute static indirect zone-denial targets and ring costs per buildable (siteIdx, tmplIdx).
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);
        fast->baseIndirectZoneTargets.resize(siteCount * tmplCount);
        if (!m_input.properties.empty() || !m_input.ownStrategicLoss.empty())
        {
            const std::int32_t capTurns = std::max<std::int32_t>(
                1, (m_input.capturePointsToCapture + static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP) - 1) /
                       static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP));
            std::vector<RawIndirectZoneTarget> contestedTargets;
            const auto enemyAtk = [this](std::size_t ei, TilePoint sq) {
                return enemyAttackTurnsToTile(ei, sq);
            };
            for (std::size_t pi = 0; pi < m_input.properties.size(); ++pi)
            {
                const auto & prop = m_input.properties[pi];
                if (prop.income <= 0 || prop.owner != OwnerSign::Neutral) continue;
                const MilliFunds scaledInc = scalePaybackToRelevanceHorizon(
                    prop.income * static_cast<MilliFunds>(H), H);
                const double stake = static_cast<double>(scaledInc) / static_cast<double>(capTurns);
                addContestedZoneTargetIfAny(m_input, enemyAtk, prop.tile, prop.income, stake, 0, 2, contestedTargets,
                                            static_cast<std::int32_t>(pi));
            }
            for (const auto & [coords, ownLoss] : m_input.ownStrategicLoss)
            {
                if (ownLoss <= 0) continue;
                addContestedZoneTargetIfAny(
                    m_input, enemyAtk, {coords.first, coords.second}, 0, 0.0, ownLoss, 1, contestedTargets);
            }
            for (const auto & [coords, auraPct] : m_input.ownStrategicAuraBonusPct)
            {
                if (auraPct <= 0 || m_input.ownStrategicLoss.contains(coords)) continue;
                const MilliFunds auraLoss = ownStrategicCaptureLoss({coords.first, coords.second}, 0, H);
                if (auraLoss > 0)
                {
                    addContestedZoneTargetIfAny(
                        m_input, enemyAtk, {coords.first, coords.second}, 0, 0.0, auraLoss, 1, contestedTargets);
                }
            }
            if (!contestedTargets.empty())
            {
                std::vector<std::size_t> groundDirectEnemies;
                for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                {
                    const auto & e = m_input.enemies[ei];
                    if (e.hp > 0.0 && e.canMoveAndFire &&
                        isGroundDomainUnit(e.unitType, e.bypassesGroundScreen) && e.maxRange <= 1 && !e.canCapture)
                        groundDirectEnemies.push_back(ei);
                }
                const auto tileSafeUnscreened = [&](TilePoint sq, TilePoint targetTile) -> bool {
                    if (groundDirectEnemies.empty()) return true;
                    for (const std::size_t ei : groundDirectEnemies)
                    {
                        const std::int32_t toTarget = enemyAttackTurnsToTile(ei, targetTile);
                        const std::int32_t toSq = enemyAttackTurnsToTile(ei, sq);
                        if (toSq <= 1) return false;
                        if (toTarget < UNIFIED_PROD_UNREACHABLE_TURNS && toSq < toTarget + 2) return false;
                    }
                    return true;
                };
                for (std::size_t si = 0; si < siteCount; ++si)
                {
                    for (const int tiInt : m_input.sites[si].buildableTemplateIndices)
                    {
                        if (tiInt < 0 || tiInt >= static_cast<int>(tmplCount)) continue;
                        const std::size_t ti = static_cast<std::size_t>(tiInt);
                        const auto & tmpl = m_input.templates[ti];
                        if (!tmpl.hasWeapons || tmpl.canMoveAndFire || tmpl.maxRange <= 1 || tmpl.movementPoints <= 0)
                            continue;
                        const bool useStepped = tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(gridCount) &&
                            m_input.grids[static_cast<std::size_t>(tmpl.gridId)].maxEdgeCost() > 1;
                        const auto * tsPtr = useStepped
                            ? getTurnSteppedTurns(tmpl.gridId, m_input.sites[si].tile, tmpl.movementPoints) : nullptr;
                        const auto * fwdPtr = tsPtr == nullptr ? getSiteForward(tmpl.gridId, static_cast<int>(si)) : nullptr;
                        if (tsPtr == nullptr && fwdPtr == nullptr) continue;
                        const std::int32_t minR = std::max<std::int32_t>(1, tmpl.minRange);
                        const std::int32_t maxR = std::max<std::int32_t>(minR, tmpl.maxRange);
                        auto & zoneList = fast->baseIndirectZoneTargets[si * tmplCount + ti];
                        for (const auto & rt : contestedTargets)
                        {
                            if (rt.ownLoss <= 0 && rt.neutralIncome <= 0)
                                continue;
                            const int x0 = std::max(0, rt.tile.x - maxR);
                            const int x1 = std::min(m_input.width - 1, rt.tile.x + maxR);
                            const int y0 = std::max(0, rt.tile.y - maxR);
                            const int y1 = std::min(m_input.height - 1, rt.tile.y + maxR);
                            std::int32_t bestScreened = UNIFIED_PROD_UNREACHABLE_TURNS;
                            std::int32_t bestUnscreened = UNIFIED_PROD_UNREACHABLE_TURNS;
                            for (int y = y0; y <= y1; ++y)
                            {
                                for (int x = x0; x <= x1; ++x)
                                {
                                    const int d = manhattanDistance({x, y}, rt.tile);
                                    if (d < minR || d > maxR) continue;
                                    const std::size_t cell =
                                        static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) +
                                        static_cast<std::size_t>(x);
                                    std::int32_t mt = UNIFIED_PROD_UNREACHABLE_TURNS;
                                    if (tsPtr != nullptr)
                                    {
                                        if (cell < tsPtr->size()) mt = (*tsPtr)[cell];
                                    }
                                    else if (cell < fwdPtr->size() && (*fwdPtr)[cell] < std::numeric_limits<std::int32_t>::max())
                                    {
                                        const std::int32_t fc = (*fwdPtr)[cell];
                                        mt = fc == 0 ? 0 : (fc + tmpl.movementPoints - 1) / tmpl.movementPoints;
                                    }
                                    if (mt >= UNIFIED_PROD_UNREACHABLE_TURNS) continue;
                                    if (mt < bestScreened) bestScreened = mt;
                                    if (mt < bestUnscreened && tileSafeUnscreened({x, y}, rt.tile))
                                        bestUnscreened = mt;
                                }
                            }
                            const MilliFunds neutralInc = rt.ownLoss > 0 ? 0 : rt.neutralIncome;
                            if (bestScreened < UNIFIED_PROD_UNREACHABLE_TURNS ||
                                bestUnscreened < UNIFIED_PROD_UNREACHABLE_TURNS)
                            {
                                zoneList.push_back({rt.tile, rt.ownLoss, neutralInc, capTurns, bestScreened,
                                                    bestUnscreened, rt.occupyingEnemies, rt.propIdx});
                                if (rt.propIdx >= 0)
                                {
                                    if (fast->indirectZoneMinMoveByProp.empty())
                                        fast->indirectZoneMinMoveByProp.resize(propCount, UNIFIED_PROD_UNREACHABLE_TURNS);
                                    auto & earliestMove = fast->indirectZoneMinMoveByProp[static_cast<std::size_t>(rt.propIdx)];
                                    earliestMove = std::min({earliestMove, bestScreened, bestUnscreened});
                                }
                            }
                        }
                    }
                }
            }
        }

        fast->futureMemoClaimProps = FastCache::buildFutureMemoClaimProps(
            fast->activeCapperProps, m_input.properties, fast->indirectZoneMinMoveByProp);

        // Precompute static own-site capper walk-floor base (offset by spawnTurn inside evaluateTransportGain).
        fast->ownSiteCapperWalkFloorBase.assign(propCount, UNIFIED_PROD_UNREACHABLE_TURNS);
        fast->anyOwnCapperFactory = false;
        fast->bestOwnCapperRate = static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP);
        for (const auto & lp : m_input.friendlyPassengers)
        {
            if (lp.canCapture && lp.captureRate > fast->bestOwnCapperRate)
                fast->bestOwnCapperRate = lp.captureRate;
        }
        for (std::size_t si = 0; si < siteCount; ++si)
        {
            const auto & ownS = m_input.sites[si];
            if (ownS.owner != OwnerSign::Ours) continue;
            for (const int cti : ownS.buildableTemplateIndices)
            {
                if (cti < 0 || cti >= static_cast<int>(tmplCount)) continue;
                const auto & cTmpl = m_input.templates[static_cast<std::size_t>(cti)];
                if (!cTmpl.canCapture || cTmpl.captureRate <= 0 || cTmpl.movementPoints <= 0) continue;
                fast->anyOwnCapperFactory = true;
                fast->bestOwnCapperRate = std::max(fast->bestOwnCapperRate, cTmpl.captureRate);
                const std::int32_t capTurns = std::max<std::int32_t>(
                    1, (m_input.capturePointsToCapture + cTmpl.captureRate - 1) / cTmpl.captureRate);
                const std::int32_t maxWalkTurns = std::max<std::int32_t>(1, m_input.horizonTurns);
                for (std::size_t pi = 0; pi < propCount; ++pi)
                {
                    const std::int32_t wt = travelTurnsSiteToProp(static_cast<int>(si), static_cast<int>(pi), cTmpl);
                    if (wt < maxWalkTurns)
                        fast->ownSiteCapperWalkFloorBase[pi] = std::min(
                            fast->ownSiteCapperWalkFloorBase[pi], 1 + std::max<std::int32_t>(0, wt - 1) + capTurns);
                }
            }
        }
    }

    void UnifiedProductionModel::precomputePhaseTransportGeometry()
    {
        auto fast = m_fast;
        const std::size_t siteCount = fast->siteCount;
        const std::size_t tmplCount = fast->tmplCount;
        const std::size_t propCount = m_input.properties.size();
        const std::size_t gridCount = m_input.grids.size();
        const std::size_t cellCount =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        FastCache::ScopedTimer preTimer(fast->prof.enabled, &fast->prof.preNs);

        // 3. Precompute static multi-modal ferry geometry for transport templates (kept gated until after site surplus).
        fast->baseTransportBySiteTmpl.resize(siteCount * tmplCount);
        fast->anyTransportTemplate = std::ranges::any_of(m_input.templates, [](const ProductionUnitTemplate & t) {
            return t.isTransporter && t.loadingPlace > 0 && t.movementPoints > 0 && t.gridId >= 0;
        });
        fast->tmplCarriesCombat.assign(tmplCount, 0);
        fast->tmplCanDeterEnemySite.assign(tmplCount, 0);
        for (std::size_t ti = 0; ti < tmplCount; ++ti)
        {
            if (templateCanDeterAnyEnemySite(m_input, static_cast<int>(ti)))
                fast->tmplCanDeterEnemySite[ti] = 1;
        }
        fast->anyCombatTransportTemplate = false;
        if (fast->anyTransportTemplate)
        {
            for (std::size_t ti = 0; ti < tmplCount; ++ti)
            {
                const auto & trTmpl = m_input.templates[ti];
                if (!trTmpl.isTransporter || trTmpl.loadingPlace <= 0 || trTmpl.movementPoints <= 0 ||
                    trTmpl.gridId < 0 || trTmpl.gridId >= static_cast<int>(gridCount))
                    continue;
                for (std::size_t cti = 0; cti < tmplCount; ++cti)
                {
                    const auto & ct = m_input.templates[cti];
                    if (!ct.hasWeapons || ct.canCapture || ct.cost <= 0 || ct.gridId < 0 || ct.movementPoints <= 0)
                        continue;
                    const bool compat = (!trTmpl.hasExplicitTransportList && trTmpl.transportableTemplateIndices.empty())
                        ? isGroundDomainUnit(ct.unitType, ct.bypassesGroundDefense)
                        : (std::ranges::find(trTmpl.transportableTemplateIndices, static_cast<int>(cti)) !=
                           trTmpl.transportableTemplateIndices.end());
                    if (compat)
                    {
                        fast->tmplCarriesCombat[ti] = 1;
                        fast->anyCombatTransportTemplate = true;
                        break;
                    }
                }
            }
        }
        if (fast->anyTransportTemplate && m_input.width > 0 && m_input.height > 0)
        {
            const std::size_t cells = cellCount;
            const auto cellIdxOf = [&](TilePoint t) -> std::size_t {
                return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                       static_cast<std::size_t>(t.x);
            };
            StaticTransportPrepCtx ctx;
            for (const auto & e : m_input.enemies)
            {
                if (e.hp > 0.0 && !e.isProjected && e.tile != INVALID_TILE && e.replacementCost > 0)
                {
                    ctx.liveEnemyTiles.push_back(e.tile);
                    const MilliFunds cap = static_cast<MilliFunds>(std::llround(
                        static_cast<double>(e.replacementCost) * (e.hp / UNIFIED_PROD_FULL_HP)));
                    ctx.maxLiveEnemyCap = std::max(ctx.maxLiveEnemyCap, cap);
                }
            }
            for (const auto & s : m_input.sites)
            {
                if (s.owner != OwnerSign::Ours) continue;
                for (const int ti : s.buildableTemplateIndices)
                {
                    if (ti >= 0 && ti < static_cast<int>(tmplCount) && m_input.templates[static_cast<std::size_t>(ti)].canCapture)
                        ctx.capperFactoryTiles[ti].push_back(s.tile);
                }
            }
            fast->liveCapperWalkFloor.assign(propCount, UNIFIED_PROD_UNREACHABLE_TURNS);
            ctx.livePassengerFwd.assign(m_input.friendlyPassengers.size(), nullptr);
            for (std::size_t li = 0; li < m_input.friendlyPassengers.size(); ++li)
            {
                const auto & lp = m_input.friendlyPassengers[li];
                if (lp.gridId >= 0 && lp.gridId < static_cast<int>(gridCount) && lp.tile != INVALID_TILE)
                {
                    ctx.livePassengerFwd[li] = getTileForward(lp.gridId, lp.tile);
                    if (lp.canCapture && lp.movementPoints > 0 && ctx.livePassengerFwd[li] != nullptr)
                    {
                        const auto & lf = *ctx.livePassengerFwd[li];
                        const std::int32_t rate = std::max<std::int32_t>(
                            1, lp.captureRate > 0 ? lp.captureRate : static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP));
                        const std::int32_t capTurns = std::max<std::int32_t>(
                            1, (m_input.capturePointsToCapture + rate - 1) / rate);
                        for (std::size_t pi = 0; pi < propCount; ++pi)
                        {
                            const std::size_t pIdx = cellIdxOf(m_input.properties[pi].tile);
                            const std::int32_t mt = exactMoveTurns(lp.gridId, lp.tile, pIdx, lp.movementPoints, &lf);
                            if (mt < UNIFIED_PROD_UNREACHABLE_TURNS)
                            {
                                const std::int32_t wt = std::max<std::int32_t>(0, mt - 1);
                                fast->liveCapperWalkFloor[pi] = std::min(fast->liveCapperWalkFloor[pi], wt + capTurns);
                            }
                        }
                    }
                }
            }

            fast->sc->propDropsByTrTmpl.assign(tmplCount, {});
            fast->sc->bestCapTiByTrTmpl.assign(tmplCount, -1);
            for (std::size_t ti = 0; ti < tmplCount; ++ti)
            {
                const auto & trTmpl = m_input.templates[ti];
                if (!trTmpl.isTransporter || trTmpl.loadingPlace <= 0 || trTmpl.movementPoints <= 0 ||
                    trTmpl.gridId < 0 || trTmpl.gridId >= static_cast<int>(gridCount))
                {
                    continue;
                }
                std::vector<std::vector<std::pair<TilePoint, std::int32_t>>> propDrops;
                int bestCapTi = -1;
                std::vector<std::size_t> compatLiveCapperIdx;
                std::vector<std::size_t> strandedCombatIdx;
                buildStaticTransportCapperDrops(
                    ti, ctx, propDrops, bestCapTi, compatLiveCapperIdx, strandedCombatIdx);
                populateSiteStaticTransportGeom(
                    ti, propDrops, bestCapTi, compatLiveCapperIdx, strandedCombatIdx, ctx);
            }
        }

        // Prewarm property-origin forward/turn-stepped fields for capper templates so residual screen queries never miss on workers.
        if (!fast->isParallelWorker && !m_input.properties.empty())
        {
            for (const auto & tmpl : m_input.templates)
            {
                if (!tmpl.canCapture || !tmpl.canMoveAndFire || tmpl.ignoresCollision ||
                    tmpl.movementPoints <= 0 || tmpl.gridId < 0 ||
                    tmpl.gridId >= static_cast<int>(m_input.grids.size()))
                    continue;
                const bool needTs = m_input.grids[static_cast<std::size_t>(tmpl.gridId)].maxEdgeCost() > 1;
                for (const auto & prop : m_input.properties)
                {
                    if (prop.tile == INVALID_TILE)
                        continue;
                    (void)getTileForward(tmpl.gridId, prop.tile);
                    if (needTs)
                        (void)getTurnSteppedTurns(tmpl.gridId, prop.tile, tmpl.movementPoints);
                }
            }
        }
    }

    void UnifiedProductionModel::buildStaticTransportCapperDrops(
        std::size_t ti, StaticTransportPrepCtx & ctx,
        std::vector<std::vector<std::pair<TilePoint, std::int32_t>>> & propDrops,
        int & bestCapTi, std::vector<std::size_t> & compatLiveCapperIdx,
        std::vector<std::size_t> & strandedCombatIdx) const
    {
        const auto & fast = *m_fast;
        const std::size_t tmplCount = fast.tmplCount;
        const std::size_t propCount = m_input.properties.size();
        const std::size_t gridCount = m_input.grids.size();
        const std::size_t cells =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        const auto cellIdxOf = [&](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                   static_cast<std::size_t>(t.x);
        };
        const auto ensurePropRevTurns = [&](int gId, std::int32_t mp) {
            const std::int32_t effMp = std::max<std::int32_t>(1, mp);
            const std::pair<int, std::int32_t> key{gId, effMp};
            if (gId < 0 || gId >= static_cast<int>(gridCount) || ctx.propRevTurnsByGridMp.contains(key))
                return;
            auto & vec = ctx.propRevTurnsByGridMp[key];
            vec.resize(propCount);
            for (std::size_t pi = 0; pi < propCount; ++pi)
            {
                const std::array<TilePoint, 1> pt{m_input.properties[pi].tile};
                vec[pi] = buildReverseTurnSteppedTurns(gId, pt, 0, 0, effMp);
            }
        };
        const auto ensureEnemyRevTurns = [&](int gId, std::int32_t mp) {
            const std::int32_t effMp = std::max<std::int32_t>(1, mp);
            const std::pair<int, std::int32_t> key{gId, effMp};
            if (gId < 0 || gId >= static_cast<int>(gridCount) ||
                ctx.enemyRevTurnsByGridMp.contains(key) || ctx.liveEnemyTiles.empty())
            {
                return;
            }
            ctx.enemyRevTurnsByGridMp[key] = buildReverseTurnSteppedTurns(gId, ctx.liveEnemyTiles, 1, 1, effMp);
        };

        const auto & trTmpl = m_input.templates[ti];
        const auto & trGrid = m_input.grids[static_cast<std::size_t>(trTmpl.gridId)];
        const auto canUnloadCell = [&](TilePoint t) -> bool {
            if (!tileEnterable(trGrid, t)) return false;
            const std::size_t idx = cellIdxOf(t);
            return trTmpl.canUnloadAtCell.empty() || (idx < trTmpl.canUnloadAtCell.size() && trTmpl.canUnloadAtCell[idx] != 0);
        };
        bestCapTi = -1;
                for (const int cti : trTmpl.transportableTemplateIndices)
                {
                    if (cti < 0 || cti >= static_cast<int>(tmplCount)) continue;
                    const auto & ct = m_input.templates[static_cast<std::size_t>(cti)];
                    if (!ct.canCapture || ct.gridId < 0 || ct.movementPoints <= 0) continue;
                    if (bestCapTi < 0 || ct.cost < m_input.templates[static_cast<std::size_t>(bestCapTi)].cost)
                        bestCapTi = cti;
                }
                if (bestCapTi < 0 && !trTmpl.hasExplicitTransportList && trTmpl.transportableTemplateIndices.empty())
                {
                    for (std::size_t cti = 0; cti < tmplCount; ++cti)
                    {
                        const auto & ct = m_input.templates[cti];
                        if (ct.canCapture && ct.gridId >= 0 && ct.movementPoints > 0)
                        {
                            bestCapTi = static_cast<int>(cti);
                            break;
                        }
                    }
                }
                const auto canCarryTemplate = [&](int candTi) -> bool {
                    return canTransportCarryTemplate(trTmpl, candTi);
                };

                // Collect closest drop tiles per property in O(W * H * P) preserving exact (y, x) insertion order.
                propDrops.assign(propCount, {});
                if (bestCapTi >= 0)
                {
                    const auto & capTmpl = m_input.templates[static_cast<std::size_t>(bestCapTi)];
                    const std::int32_t capMove = std::max<std::int32_t>(1, capTmpl.movementPoints);
                    ensurePropRevTurns(capTmpl.gridId, capMove);
                    const auto & capGrid = m_input.grids[static_cast<std::size_t>(capTmpl.gridId)];
                    const auto & revTable = ctx.propRevTurnsByGridMp[{capTmpl.gridId, capMove}];
                    for (int y = 0; y < m_input.height; ++y)
                    {
                        for (int x = 0; x < m_input.width; ++x)
                        {
                            const TilePoint d{x, y};
                            if (!canUnloadCell(d) || !tileEnterable(capGrid, d))
                                continue;
                            std::array<std::size_t, ENTRY_DIRECTION_COUNT> validU{};
                            int validCount = 0;
                            for (const EntryDirection dir : ENTRY_DIRECTIONS)
                            {
                                const StepVector st = entryStep(dir);
                                const TilePoint u{x + st.dx, y + st.dy};
                                if (u.x >= 0 && u.x < m_input.width && u.y >= 0 && u.y < m_input.height &&
                                    tileEnterable(capGrid, u))
                                {
                                    validU[static_cast<std::size_t>(validCount++)] = cellIdxOf(u);
                                }
                            }
                            if (validCount == 0)
                                continue;
                            for (std::size_t pi = 0; pi < propCount; ++pi)
                            {
                                const auto & rev = revTable[pi];
                                std::int32_t minWalkTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                                for (int k = 0; k < validCount; ++k)
                                {
                                    const std::size_t uIdx = validU[static_cast<std::size_t>(k)];
                                    if (uIdx < rev.size() && rev[uIdx] < minWalkTurns)
                                        minWalkTurns = rev[uIdx];
                                }
                                if (minWalkTurns < UNIFIED_PROD_UNREACHABLE_TURNS)
                                {
                                    const std::int32_t walkTurns = std::max<std::int32_t>(0, minWalkTurns - 1);
                                    propDrops[pi].emplace_back(d, walkTurns);
                                }
                            }
                        }
                    }
                    const std::int32_t trMove = std::max<std::int32_t>(1, trTmpl.movementPoints);
                    std::map<std::size_t, std::vector<std::int32_t>> trRevTurnsByDropCell;
                    for (auto & list : propDrops)
                    {
                        if (list.size() <= 1)
                            continue;
                        std::ranges::sort(list, [](const auto & a, const auto & b) {
                            return std::tuple{a.second, a.first.x, a.first.y} <
                                   std::tuple{b.second, b.first.x, b.first.y};
                        });
                        std::vector<std::uint8_t> dom(list.size(), 0);
                        std::vector<std::pair<TilePoint, std::int32_t>> kept;
                        kept.reserve(list.size());
                        for (std::size_t i = 0; i < list.size(); ++i)
                        {
                            if (dom[i] != 0)
                                continue;
                            kept.push_back(list[i]);
                            bool anyHigher = false;
                            for (std::size_t j = i + 1; j < list.size(); ++j)
                            {
                                if (dom[j] == 0 && list[j].second > list[i].second)
                                {
                                    anyHigher = true;
                                    break;
                                }
                            }
                            if (!anyHigher)
                                continue;
                            const std::size_t iCell = cellIdxOf(list[i].first);
                            auto revIt = trRevTurnsByDropCell.find(iCell);
                            if (revIt == trRevTurnsByDropCell.end())
                            {
                                const std::array<TilePoint, 1> pt{list[i].first};
                                revIt = trRevTurnsByDropCell.emplace(
                                    iCell, buildReverseTurnSteppedTurns(trTmpl.gridId, pt, 0, 0, trMove)).first;
                            }
                            const auto & d1Rev = revIt->second;
                            if (d1Rev.size() < cells)
                                continue;
                            for (std::size_t j = i + 1; j < list.size(); ++j)
                            {
                                if (dom[j] != 0 || list[j].second <= list[i].second)
                                    continue;
                                const std::int32_t sailDelta = d1Rev[cellIdxOf(list[j].first)];
                                if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                if (list[i].second + sailDelta <= list[j].second)
                                    dom[j] = 1;
                            }
                        }
                        list = std::move(kept);
                    }
                    fast.sc->bestCapTiByTrTmpl[ti] = bestCapTi;
                    fast.sc->propDropsByTrTmpl[ti] = propDrops;
                }

                compatLiveCapperIdx.clear();
                strandedCombatIdx.clear();
                for (std::size_t li = 0; li < m_input.friendlyPassengers.size(); ++li)
                {
                    const auto & lp = m_input.friendlyPassengers[li];
                    if (lp.templateIndex >= 0 && !canCarryTemplate(lp.templateIndex))
                        continue;
                    if (lp.canCapture)
                    {
                        compatLiveCapperIdx.push_back(li);
                    }
                    else if (lp.templateIndex < 0 && lp.hasWeapons && lp.liveCapital > 0 &&
                             lp.gridId >= 0 && !ctx.liveEnemyTiles.empty())
                    {
                        const std::int32_t effMp = std::max<std::int32_t>(1, lp.movementPoints);
                        ensureEnemyRevTurns(lp.gridId, effMp);
                        const auto & eRev = ctx.enemyRevTurnsByGridMp[{lp.gridId, effMp}];
                        const std::size_t pIdx = cellIdxOf(lp.tile);
                        if (pIdx < eRev.size() && eRev[pIdx] >= UNIFIED_PROD_UNREACHABLE_TURNS)
                            strandedCombatIdx.push_back(li);
                    }
                }
    }

    void UnifiedProductionModel::populateSiteStaticTransportGeom(
        std::size_t ti, const std::vector<std::vector<std::pair<TilePoint, std::int32_t>>> & propDrops,
        int bestCapTi, const std::vector<std::size_t> & compatLiveCapperIdx,
        const std::vector<std::size_t> & strandedCombatIdx, StaticTransportPrepCtx & ctx)
    {
        auto & fast = *m_fast;
        const std::size_t siteCount = fast.siteCount;
        const std::size_t tmplCount = fast.tmplCount;
        const std::size_t propCount = m_input.properties.size();
        const std::size_t gridCount = m_input.grids.size();
        const std::size_t cells =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        const auto cellIdxOf = [&](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                   static_cast<std::size_t>(t.x);
        };
        const auto & trTmpl = m_input.templates[ti];
        const auto & trGrid = m_input.grids[static_cast<std::size_t>(trTmpl.gridId)];
        const auto canLoadCell = [&](TilePoint t) -> bool {
            if (!tileEnterable(trGrid, t)) return false;
            const std::size_t idx = cellIdxOf(t);
            return trTmpl.canLoadAtCell.empty() ||
                   (idx < trTmpl.canLoadAtCell.size() && trTmpl.canLoadAtCell[idx] != 0);
        };
        const auto canUnloadCell = [&](TilePoint t) -> bool {
            if (!tileEnterable(trGrid, t)) return false;
            const std::size_t idx = cellIdxOf(t);
            return trTmpl.canUnloadAtCell.empty() ||
                   (idx < trTmpl.canUnloadAtCell.size() && trTmpl.canUnloadAtCell[idx] != 0);
        };
        const auto ensureEnemyRevTurns = [&](int gId, std::int32_t mp) {
            const std::int32_t effMp = std::max<std::int32_t>(1, mp);
            const std::pair<int, std::int32_t> key{gId, effMp};
            if (gId < 0 || gId >= static_cast<int>(gridCount) ||
                ctx.enemyRevTurnsByGridMp.contains(key) || ctx.liveEnemyTiles.empty())
            {
                return;
            }
            ctx.enemyRevTurnsByGridMp[key] = buildReverseTurnSteppedTurns(gId, ctx.liveEnemyTiles, 1, 1, effMp);
        };

                for (std::size_t si = 0; si < siteCount; ++si)
                {
                    const auto & site = m_input.sites[si];
                    if (std::ranges::find(site.buildableTemplateIndices, static_cast<int>(ti)) ==
                        site.buildableTemplateIndices.end())
                        continue;
                    auto & tsd = fast.baseTransportBySiteTmpl[si * tmplCount + ti];
                    tsd.compatibleLiveCappers = static_cast<std::int32_t>(compatLiveCapperIdx.size());
                    tsd.compatibleLiveCapperIndices = compatLiveCapperIdx;
                    tsd.repCapperCost = bestCapTi >= 0 ? m_input.templates[static_cast<std::size_t>(bestCapTi)].cost : 0;
                    tsd.hasOwnCapperFactory = bestCapTi >= 0 && ctx.capperFactoryTiles.contains(bestCapTi) &&
                                              !ctx.capperFactoryTiles[bestCapTi].empty();
                    for (const auto & liveTr : m_input.friendlyTransports)
                    {
                        if (liveTr.loadingPlace <= 0 || liveTr.templateIndex < 0 ||
                            liveTr.templateIndex >= static_cast<int>(tmplCount))
                            continue;
                        const std::int32_t freeSlots = std::max<std::int32_t>(0, liveTr.loadingPlace - liveTr.loadedCount);
                        if (freeSlots <= 0)
                            continue;
                        const auto & lTmpl = m_input.templates[static_cast<std::size_t>(liveTr.templateIndex)];
                        const bool sameCapRole = (liveTr.templateIndex == static_cast<int>(ti)) ||
                            (bestCapTi >= 0 && ((!lTmpl.hasExplicitTransportList && lTmpl.transportableTemplateIndices.empty()) ||
                                std::ranges::find(lTmpl.transportableTemplateIndices, bestCapTi) !=
                                    lTmpl.transportableTemplateIndices.end()));
                        if (sameCapRole)
                            tsd.liveCompatibleTransportSlots += freeSlots;
                    }
                    const auto * trFromSitePtr = getSiteForward(trTmpl.gridId, static_cast<int>(si));
                    if (trFromSitePtr == nullptr || trFromSitePtr->size() < cells)
                        continue;
                    const auto & trFromSite = *trFromSitePtr;
                    // Newly built units sit immobilized on their spawn pad for E0 only (1 turn before Turn-1 departure).
                    constexpr std::int32_t spawnPadWindow = 1;

                    if (bestCapTi >= 0 && (tsd.compatibleLiveCappers > 0 || tsd.hasOwnCapperFactory))
                    {
                        const auto & capTmpl = m_input.templates[static_cast<std::size_t>(bestCapTi)];
                        const auto & capGrid = m_input.grids[static_cast<std::size_t>(capTmpl.gridId)];
                        struct EmbarkChoice
                        {
                            TilePoint tile{INVALID_TILE};
                            std::int32_t meetTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
                        };
                        std::vector<EmbarkChoice> embarks;
                        std::vector<std::pair<TilePoint, const std::vector<std::int32_t> *>> capFactoryFwds;
                        if (tsd.hasOwnCapperFactory)
                        {
                            for (std::size_t fsi = 0; fsi < siteCount; ++fsi)
                            {
                                if (m_input.sites[fsi].owner != OwnerSign::Ours) continue;
                                if (std::ranges::find(m_input.sites[fsi].buildableTemplateIndices, bestCapTi) ==
                                    m_input.sites[fsi].buildableTemplateIndices.end())
                                    continue;
                                if (const auto * fPtr = getSiteForward(capTmpl.gridId, static_cast<int>(fsi)))
                                    capFactoryFwds.emplace_back(m_input.sites[fsi].tile, fPtr);
                            }
                        }
                        const TilePoint trSiteTile = m_input.sites[si].tile;
                        for (int y = 0; y < m_input.height; ++y)
                        {
                            for (int x = 0; x < m_input.width; ++x)
                            {
                                const TilePoint e{x, y};
                                if (!canLoadCell(e) || !tileEnterable(capGrid, e))
                                    continue;
                                const std::size_t eIdx = cellIdxOf(e);
                                const std::int32_t trT = exactMoveTurns(
                                    trTmpl.gridId, trSiteTile, eIdx, trTmpl.movementPoints, &trFromSite);
                                if (trT >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                const std::int32_t trReadyToSail = (trT == 0) ? 1 : (trT + 1);
                                std::int32_t bestCapT = UNIFIED_PROD_UNREACHABLE_TURNS;
                                for (const std::size_t li : compatLiveCapperIdx)
                                {
                                    const auto * lf = ctx.livePassengerFwd[li];
                                    if (lf != nullptr && eIdx < lf->size() && (*lf)[eIdx] < std::numeric_limits<std::int32_t>::max())
                                    {
                                        const auto & lp = m_input.friendlyPassengers[li];
                                        const std::int32_t mv = std::max<std::int32_t>(1, lp.movementPoints);
                                        const std::int32_t wt = exactMoveTurns(lp.gridId, lp.tile, eIdx, mv, lf);
                                        if (wt < UNIFIED_PROD_UNREACHABLE_TURNS)
                                            bestCapT = std::min(bestCapT, std::max<std::int32_t>(1, wt));
                                    }
                                }
                                if (bestCapT >= UNIFIED_PROD_UNREACHABLE_TURNS && !capFactoryFwds.empty())
                                {
                                    for (const auto & [fTile, cf] : capFactoryFwds)
                                    {
                                        if (eIdx < cf->size() && (*cf)[eIdx] < std::numeric_limits<std::int32_t>::max())
                                        {
                                            const std::int32_t wt = exactMoveTurns(
                                                capTmpl.gridId, fTile, eIdx, capTmpl.movementPoints, cf);
                                            if (wt < UNIFIED_PROD_UNREACHABLE_TURNS)
                                                bestCapT = std::min(bestCapT, std::max<std::int32_t>(1, wt));
                                        }
                                    }
                                }
                                if (bestCapT < UNIFIED_PROD_UNREACHABLE_TURNS)
                                    embarks.push_back({e, std::max(trReadyToSail, bestCapT)});
                            }
                        }
                        std::ranges::sort(embarks, [](const EmbarkChoice & a, const EmbarkChoice & b) {
                            return std::tuple{a.meetTurns, a.tile.x, a.tile.y} <
                                   std::tuple{b.meetTurns, b.tile.x, b.tile.y};
                        });
                        const std::int32_t trMove = std::max<std::int32_t>(1, trTmpl.movementPoints);
                        std::vector<EmbarkChoice> keptEmbarks;
                        std::vector<const std::vector<std::int32_t> *> embarkFwd;
                        keptEmbarks.reserve(embarks.size());
                        embarkFwd.reserve(embarks.size());
                        std::vector<std::uint8_t> domEm(embarks.size(), 0);
                        for (std::size_t i = 0; i < embarks.size(); ++i)
                        {
                            if (domEm[i] != 0)
                                continue;
                            const auto * ef = getTileForward(trTmpl.gridId, embarks[i].tile);
                            keptEmbarks.push_back(embarks[i]);
                            embarkFwd.push_back(ef);
                            if (ef == nullptr || ef->size() < cells)
                                continue;
                            for (std::size_t j = i + 1; j < embarks.size(); ++j)
                            {
                                if (domEm[j] != 0 || embarks[j].meetTurns <= embarks[i].meetTurns)
                                    continue;
                                const std::int32_t sailDelta = exactMoveTurns(
                                    trTmpl.gridId, embarks[i].tile, cellIdxOf(embarks[j].tile), trMove, ef);
                                if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                if (embarks[i].meetTurns + sailDelta <= embarks[j].meetTurns)
                                    domEm[j] = 1;
                            }
                        }
                        embarks = std::move(keptEmbarks);

                        for (std::size_t pi = 0; pi < propCount; ++pi)
                        {
                            if (propDrops[pi].empty()) continue;
                            const std::size_t pCell = cellIdxOf(m_input.properties[pi].tile);
                            std::int32_t bestFootArrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                            for (const std::size_t li : compatLiveCapperIdx)
                            {
                                const auto * lf = ctx.livePassengerFwd[li];
                                if (lf != nullptr && pCell < lf->size() && (*lf)[pCell] < std::numeric_limits<std::int32_t>::max())
                                {
                                    const auto & lp = m_input.friendlyPassengers[li];
                                    const std::int32_t mv = std::max<std::int32_t>(1, lp.movementPoints);
                                    const std::int32_t wt = exactMoveTurns(lp.gridId, lp.tile, pCell, mv, lf);
                                    if (wt < UNIFIED_PROD_UNREACHABLE_TURNS)
                                        bestFootArrive = std::min(bestFootArrive, std::max<std::int32_t>(1, wt));
                                }
                            }
                            for (const auto & [fTile, cf] : capFactoryFwds)
                            {
                                if (pCell < cf->size() && (*cf)[pCell] < std::numeric_limits<std::int32_t>::max())
                                {
                                    const std::int32_t wt = exactMoveTurns(
                                        capTmpl.gridId, fTile, pCell, capTmpl.movementPoints, cf);
                                    if (wt < UNIFIED_PROD_UNREACHABLE_TURNS)
                                        bestFootArrive = std::min(bestFootArrive, 1 + std::max<std::int32_t>(1, wt));
                                }
                            }
                            std::int32_t bestArrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                            std::int32_t bestRoundTrip = UNIFIED_PROD_UNREACHABLE_TURNS;
                            for (std::size_t ei = 0; ei < embarks.size(); ++ei)
                            {
                                const auto * ef = embarkFwd[ei];
                                if (ef == nullptr) continue;
                                for (const auto & [dTile, walkTurns] : propDrops[pi])
                                {
                                    const std::size_t dIdx = cellIdxOf(dTile);
                                    const std::int32_t rawSail = exactMoveTurns(
                                        trTmpl.gridId, embarks[ei].tile, dIdx, trTmpl.movementPoints, ef);
                                    if (rawSail >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                        continue;
                                    const std::int32_t sailTurns = std::max<std::int32_t>(1, rawSail);
                                    // Unmoved transport loads, drives sailTurns, and unloads on the same turn; capper acts next turn.
                                    const std::int32_t arrive = embarks[ei].meetTurns + sailTurns + walkTurns;
                                    if (arrive < bestArrive)
                                    {
                                        bestArrive = arrive;
                                        bestRoundTrip = sailTurns * 2;
                                    }
                                }
                            }
                            if (bestArrive < UNIFIED_PROD_UNREACHABLE_TURNS && bestArrive < bestFootArrive)
                            {
                                tsd.capperLegs.push_back({
                                    static_cast<std::int32_t>(pi),
                                    bestArrive,
                                    bestRoundTrip,
                                    capTmpl.gridId,
                                    std::max<std::int32_t>(1, capTmpl.movementPoints),
                                    std::max<std::int32_t>(1, capTmpl.captureRate > 0 ? capTmpl.captureRate : static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP)),
                                });
                            }
                        }
                    }

                    if (!strandedCombatIdx.empty() && ctx.maxLiveEnemyCap > 0)
                    {
                        for (const std::size_t li : strandedCombatIdx)
                        {
                            const auto & lp = m_input.friendlyPassengers[li];
                            const auto & pGrid = m_input.grids[static_cast<std::size_t>(lp.gridId)];
                            const std::int32_t effMp = std::max<std::int32_t>(1, lp.movementPoints);
                            ensureEnemyRevTurns(lp.gridId, effMp);
                            const auto & eRev = ctx.enemyRevTurnsByGridMp[{lp.gridId, effMp}];
                            const auto * pFwdPtr = ctx.livePassengerFwd[li];
                            if (pFwdPtr == nullptr) continue;
                            const auto & pFwd = *pFwdPtr;
                            std::int32_t bestEmbarkT = UNIFIED_PROD_UNREACHABLE_TURNS;
                            TilePoint bestEmbark = INVALID_TILE;
                            for (int y = 0; y < m_input.height; ++y)
                            {
                                for (int x = 0; x < m_input.width; ++x)
                                {
                                    const TilePoint e{x, y};
                                    if (!canLoadCell(e) || !tileEnterable(pGrid, e)) continue;
                                    const std::size_t eIdx = cellIdxOf(e);
                                    const std::int32_t tTr = exactMoveTurns(
                                        trTmpl.gridId, m_input.sites[si].tile, eIdx, trTmpl.movementPoints, &trFromSite);
                                    const std::int32_t tP = exactMoveTurns(
                                        lp.gridId, lp.tile, eIdx, std::max<std::int32_t>(1, lp.movementPoints), &pFwd);
                                    if (tTr >= UNIFIED_PROD_UNREACHABLE_TURNS || tP >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                        continue;
                                    const std::int32_t mt = std::max(tTr, tP);
                                    if (mt < bestEmbarkT)
                                    {
                                        bestEmbarkT = mt;
                                        bestEmbark = e;
                                    }
                                }
                            }
                            if (bestEmbark == INVALID_TILE) continue;
                            const auto * eFwdPtr = getTileForward(trTmpl.gridId, bestEmbark);
                            if (eFwdPtr == nullptr) continue;
                            const auto & eFwd = *eFwdPtr;
                            std::int32_t bestArrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                            for (int y = 0; y < m_input.height; ++y)
                            {
                                for (int x = 0; x < m_input.width; ++x)
                                {
                                    const TilePoint d{x, y};
                                    if (!canUnloadCell(d) || !tileEnterable(pGrid, d)) continue;
                                    const std::size_t dIdx = cellIdxOf(d);
                                    const std::int32_t rawSailT = exactMoveTurns(
                                        trTmpl.gridId, bestEmbark, dIdx, trTmpl.movementPoints, &eFwd);
                                    if (rawSailT >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                        continue;
                                    const std::int32_t sailT = std::max<std::int32_t>(1, rawSailT);
                                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                                    {
                                        const StepVector st = entryStep(dir);
                                        const TilePoint u{x + st.dx, y + st.dy};
                                        if (u.x < 0 || u.x >= m_input.width || u.y < 0 || u.y >= m_input.height ||
                                            !tileEnterable(pGrid, u))
                                            continue;
                                        const std::size_t uIdx = cellIdxOf(u);
                                        if (uIdx >= eRev.size() || eRev[uIdx] >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                            continue;
                                        const std::int32_t walkT = eRev[uIdx];
                                        bestArrive = std::min(bestArrive, 1 + bestEmbarkT + sailT + walkT);
                                    }
                                }
                            }
                            if (bestArrive < m_input.horizonTurns)
                            {
                                const MilliFunds stake = std::min(lp.liveCapital, ctx.maxLiveEnemyCap);
                                tsd.combatUnlockEntries.push_back({li, stake, bestArrive});
                            }
                        }
                    }

                    // Price N-attacker E0 spawn-pad interception focus-fire before the transport departs on Turn 1.
                    struct PadStriker
                    {
                        double rawStrike{0.0};
                        double enemyHp{0.0};
                        bool isDirect{true};
                    };
                    std::vector<PadStriker> padStrikers;
                    for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                    {
                        const auto & enemy = m_input.enemies[ei];
                        if (enemy.hp <= 0.0 || enemy.isProjected || enemy.replacementCost <= 0)
                            continue;
                        const double strike = (ei < trTmpl.enemyFirstStrikeVsMe.size() && enemyCanStrikeTemplate(trTmpl, ei, enemy))
                            ? trTmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                        if (strike <= 0.0)
                            continue;
                        if (enemyAttackTurnsToTile(ei, site.tile) > spawnPadWindow)
                            continue;
                        padStrikers.push_back({strike, enemy.hp, enemy.minRange <= 1});
                    }
                    if (padStrikers.size() > 1)
                    {
                        std::ranges::sort(padStrikers, [](const PadStriker & a, const PadStriker & b) {
                            return a.rawStrike * a.enemyHp > b.rawStrike * b.enemyHp;
                        });
                    }
                    double remPadHp = UNIFIED_PROD_FULL_HP;
                    std::int32_t directUsed = 0;
                    for (const auto & ps : padStrikers)
                    {
                        if (remPadHp <= 0.0)
                            break;
                        if (ps.isDirect)
                        {
                            if (directUsed >= UNIFIED_PROD_OPEN_ADJACENT_SLOTS)
                                continue;
                            ++directUsed;
                        }
                        const double trDefF = modelUnitDefenseFactor(trTmpl, 0, remPadHp);
                        const double hitHp = std::min(
                            remPadHp,
                            (ps.rawStrike * (ps.enemyHp / UNIFIED_PROD_FULL_HP) * trDefF) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        remPadHp = std::max(0.0, remPadHp - hitHp);
                    }
                    const double totalHitHp = UNIFIED_PROD_FULL_HP - remPadHp;
                    tsd.maxInterceptLoss = totalHitHp > 0.0
                        ? std::min(trTmpl.cost, static_cast<MilliFunds>(std::llround(
                              (static_cast<double>(trTmpl.cost) * totalHitHp) / UNIFIED_PROD_FULL_HP)))
                        : 0;
                }
    }

    namespace
    {
        void addBoardReadTile(const ProductionModelInput & input, TilePoint sq,
                              std::vector<std::uint32_t> & tileStamp, std::uint32_t gen,
                              std::vector<TilePoint> & outTiles)
        {
            if (sq == INVALID_TILE || sq.x < 0 || sq.x >= input.width ||
                sq.y < 0 || sq.y >= input.height)
            {
                return;
            }
            const std::size_t idx =
                static_cast<std::size_t>(sq.y) * static_cast<std::size_t>(input.width) +
                static_cast<std::size_t>(sq.x);
            if (tileStamp[idx] == gen)
                return;
            tileStamp[idx] = gen;
            outTiles.push_back(sq);
        }

        void appendRingTilesForBoardReadMask(
            const ProductionModelInput & input, const ProductionUnitTemplate & tmpl,
            TilePoint center, std::int32_t scanMaxR,
            std::vector<std::uint32_t> & tileStamp, std::uint32_t gen,
            std::vector<TilePoint> & outTiles)
        {
            if (center == INVALID_TILE || input.width <= 0 || input.height <= 0)
                return;
            addBoardReadTile(input, center, tileStamp, gen, outTiles);
            const bool hasGrid = tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(input.grids.size());
            const int x0 = std::max(0, center.x - scanMaxR);
            const int x1 = std::min(input.width - 1, center.x + scanMaxR);
            const int y0 = std::max(0, center.y - scanMaxR);
            const int y1 = std::min(input.height - 1, center.y + scanMaxR);
            for (int y = y0; y <= y1; ++y)
            {
                for (int x = x0; x <= x1; ++x)
                {
                    const TilePoint sq{x, y};
                    if (manhattanDistance(sq, center) > scanMaxR)
                        continue;
                    if (hasGrid && !input.grids[static_cast<std::size_t>(tmpl.gridId)].tileEnterable(x, y))
                        continue;
                    addBoardReadTile(input, sq, tileStamp, gen, outTiles);
                }
            }
        }

        void scanBoardLegsForReadMask(
            const ProductionModelInput & input, const ProductionUnitTemplate & tmpl,
            const std::vector<UnifiedProductionInternalAccess::FastCache::WaitingTransportCombatLeg> & legs,
            std::size_t enemyCount, std::int32_t scanMaxR,
            DynamicBitMask & covMask, DynamicBitMask & stopMask,
            std::vector<std::uint32_t> & tileStamp, std::uint32_t gen,
            std::vector<TilePoint> & possibleTiles)
        {
            for (const auto & bl : legs)
            {
                if (bl.enemyIdx >= enemyCount)
                    continue;
                covMask.set(bl.enemyIdx);
                stopMask.set(bl.enemyIdx);
                addBoardReadTile(input, bl.bestFireSq, tileStamp, gen, possibleTiles);
                addBoardReadTile(input, bl.unloadTile, tileStamp, gen, possibleTiles);
                appendRingTilesForBoardReadMask(
                    input, tmpl, input.enemies[bl.enemyIdx].tile, scanMaxR,
                    tileStamp, gen, possibleTiles);
            }
        }

        void populateBoardCombatReadMasks(const UnifiedProductionModel & model,
                                          UnifiedProductionInternalAccess::DynamicSnapshot & dyn)
        {
            using Access = UnifiedProductionInternalAccess;
            const auto & input = Access::input(model);
            const auto & fast = Access::fast(model);
            const auto & sc = *fast.sc;
            const std::size_t siteCount = fast.siteCount;
            const std::size_t tmplCount = fast.tmplCount;
            const std::size_t enemyCount = input.enemies.size();
            const std::int32_t H = std::max<std::int32_t>(1, input.horizonTurns);
            if (input.width <= 0 || input.height <= 0 || enemyCount == 0)
                return;
            const std::size_t mapCells =
                static_cast<std::size_t>(input.width) * static_cast<std::size_t>(input.height);
            std::vector<std::uint32_t> tileStamp(mapCells, 0);
            std::uint32_t gen = 0;
            std::vector<TilePoint> possibleTiles;
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                for (std::size_t ti = 0; ti < tmplCount; ++ti)
                {
                    const std::size_t stKey = si * tmplCount + ti;
                    const bool hasWait = stKey < dyn.waitingTransportCombatBySiteTmpl.size() &&
                        !dyn.waitingTransportCombatBySiteTmpl[stKey].empty();
                    const bool hasBought = stKey < dyn.boughtTransportCombatBySiteTmpl.size() &&
                        !dyn.boughtTransportCombatBySiteTmpl[stKey].empty();
                    if (!hasWait && !hasBought)
                        continue;
                    Access::ensureSiteTmplPrecomputed(model, static_cast<int>(si), static_cast<int>(ti));
                    Access::ensureDynSiteTmplCombat(model, static_cast<int>(si), static_cast<int>(ti));
                    const auto & tmpl = input.templates[ti];
                    const std::int32_t minR = std::max<std::int32_t>(1, tmpl.minRange);
                    const std::int32_t maxR = std::max<std::int32_t>(minR, tmpl.maxRange);
                    const std::int32_t scanMaxR =
                        !tmpl.tileMaxRange.empty() ? std::max(maxR, tmpl.maxPossibleRange) : maxR;
                    DynamicBitMask covMask;
                    DynamicBitMask stopMask;
                    if (++gen == 0)
                    {
                        std::fill(tileStamp.begin(), tileStamp.end(), 0);
                        gen = 1;
                    }
                    possibleTiles.clear();
                    if (hasWait)
                    {
                        scanBoardLegsForReadMask(
                            input, tmpl, dyn.waitingTransportCombatBySiteTmpl[stKey],
                            enemyCount, scanMaxR, covMask, stopMask, tileStamp, gen, possibleTiles);
                    }
                    if (hasBought)
                    {
                        scanBoardLegsForReadMask(
                            input, tmpl, dyn.boughtTransportCombatBySiteTmpl[stKey],
                            enemyCount, scanMaxR, covMask, stopMask, tileStamp, gen, possibleTiles);
                    }
                    if (stKey < sc.siteTmplCombatMeta.size())
                    {
                        for (const auto & te : sc.siteTmplCombatMeta[stKey].targetableEnemies)
                        {
                            addBoardReadTile(input, te.firstBestSq, tileStamp, gen, possibleTiles);
                            if (te.ei >= 0 && static_cast<std::size_t>(te.ei) < enemyCount)
                            {
                                appendRingTilesForBoardReadMask(
                                    input, tmpl, input.enemies[static_cast<std::size_t>(te.ei)].tile, scanMaxR,
                                    tileStamp, gen, possibleTiles);
                            }
                        }
                    }
                    const auto visBurn = tmpl.dailyFuelBurn.value_or(0);
                    const auto actBurn = tmpl.isStealthCapable
                        ? std::max(visBurn, tmpl.hiddenDailyFuelBurn.value_or(0)) : visBurn;
                    const bool trackFuel = tmpl.maxFuel > 0 && tmpl.dailyFuelBurn &&
                        (!tmpl.isStealthCapable || tmpl.hiddenDailyFuelBurn) && actBurn > 0;
                    if (trackFuel)
                    {
                        for (const auto & ownS : input.sites)
                        {
                            if (ownS.owner == OwnerSign::Ours &&
                                std::ranges::find(ownS.buildableTemplateIndices, static_cast<int>(ti)) !=
                                    ownS.buildableTemplateIndices.end())
                            {
                                addBoardReadTile(input, ownS.tile, tileStamp, gen, possibleTiles);
                            }
                        }
                    }
                    if (ti < sc.tmplHardCounters.size())
                    {
                        for (const auto & hc : sc.tmplHardCounters[ti])
                        {
                            if (hc.ej >= 0 && static_cast<std::size_t>(hc.ej) < enemyCount)
                            {
                                covMask.set(static_cast<std::size_t>(hc.ej));
                                stopMask.set(static_cast<std::size_t>(hc.ej));
                            }
                        }
                    }
                    if (!tmpl.canMoveAndFire && ti < sc.tmplAmbushAlways.size())
                    {
                        for (const auto & amb : sc.tmplAmbushAlways[ti])
                        {
                            if (amb.ej >= 0 && static_cast<std::size_t>(amb.ej) < enemyCount)
                                covMask.set(static_cast<std::size_t>(amb.ej));
                        }
                        for (const auto & amb : sc.tmplAmbushUnscreened[ti])
                        {
                            if (amb.ej >= 0 && static_cast<std::size_t>(amb.ej) < enemyCount)
                                covMask.set(static_cast<std::size_t>(amb.ej));
                        }
                    }
                    for (std::size_t rei = 0; rei < enemyCount; ++rei)
                    {
                        if (covMask.test(rei))
                            continue;
                        const auto & rep = input.enemies[rei];
                        if (rep.hp <= 0.0 || rep.replacementCost <= 0)
                            continue;
                        if (rei >= tmpl.enemyFirstStrikeVsMe.size() ||
                            tmpl.enemyFirstStrikeVsMe[rei] <= 0.0 ||
                            !Access::enemyCanStrikeTemplate(model, tmpl, rei, rep))
                        {
                            continue;
                        }
                        for (const TilePoint sq : possibleTiles)
                        {
                            if (Access::enemyAttackTurnsToTile(model, rei, sq) < H)
                            {
                                covMask.set(rei);
                                break;
                            }
                        }
                    }
                    dyn.boardCombatCovMask[stKey] = covMask;
                    DynamicBitMask allCov = covMask;
                    DynamicBitMask allStop = stopMask;
                    if (stKey < dyn.dynSiteTmplCombat.size() && dyn.dynSiteTmplCombat[stKey].ready)
                    {
                        const auto & dtc = dyn.dynSiteTmplCombat[stKey];
                        allCov.orWith(dtc.activeCovMaskUnion[0]);
                        for (const std::uint16_t ei : dtc.waveStopEnemyIds[0])
                            allStop.set(static_cast<std::size_t>(ei));
                    }
                    auto & allCovVec = dyn.boardCombatAllCovEnemies[stKey];
                    auto & allStopVec = dyn.boardCombatAllStopEnemies[stKey];
                    allCovVec.clear();
                    allStopVec.clear();
                    for (std::size_t ei = 0; ei < enemyCount; ++ei)
                    {
                        if (allCov.test(ei))
                            allCovVec.push_back(ei);
                        if (allStop.test(ei))
                            allStopVec.push_back(static_cast<std::uint16_t>(ei));
                    }
                }
            }
        }
    } // namespace

    void UnifiedProductionModel::recomputeDynamicTables()
    {
        if (!valid() || !m_fast)
            return;
        auto & fast = *m_fast;
        auto nextDyn = std::make_shared<FastCache::DynamicSnapshot>();
        fast.mutableDynSnap = nextDyn;
        FastCache::DynamicSnapshot & dyn = *nextDyn;
        dyn.indirectZoneTargets = fast.baseIndirectZoneTargets;
        dyn.transportBySiteTmpl = fast.baseTransportBySiteTmpl;
        const std::size_t siteCount = fast.siteCount;
        const std::size_t tmplCount = fast.tmplCount;
        const std::size_t propCount = m_input.properties.size();
        const std::size_t enemyCount = m_input.enemies.size();
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);

        const auto threatenedOwnPropEnemies = recomputeDynPhaseEnemyThreats();
        if (!m_input.ownProperties.empty())
        {
            std::map<std::pair<std::int32_t, std::int32_t>, std::vector<std::size_t>> threatByOwnTile;
            for (const auto & op : m_input.ownProperties)
                threatByOwnTile.try_emplace(std::pair{op.tile.x, op.tile.y});
            for (const auto & [eIdx, oi, lastInt] : threatenedOwnPropEnemies)
            {
                (void)lastInt;
                if (oi >= m_input.ownProperties.size())
                    continue;
                const TilePoint opTile = m_input.ownProperties[oi].tile;
                auto & vec = threatByOwnTile[{opTile.x, opTile.y}];
                if (std::ranges::find(vec, eIdx) == vec.end())
                    vec.push_back(eIdx);
            }
            for (auto & [coords, vec] : threatByOwnTile)
            {
                (void)coords;
                std::sort(vec.begin(), vec.end());
            }
            for (auto & zoneList : dyn.indirectZoneTargets)
            {
                std::erase_if(zoneList, [&](FastCache::IndirectZoneEntry & zt) {
                    if (zt.ownLoss <= 0)
                        return false;
                    const auto it = threatByOwnTile.find({zt.targetTile.x, zt.targetTile.y});
                    if (it == threatByOwnTile.end())
                        return false;
                    if (it->second.empty())
                        return true;
                    zt.threateningEnemies = it->second;
                    return false;
                });
            }
        }
        recomputeDynPhaseScreenAndCombatTables();
        recomputeDynPhaseFrontOverrunAndHold();
        recomputeDynPhaseGuardAndCapFloor();

        if (fast.anyTransportTemplate && m_input.width > 0 && m_input.height > 0)
        {
            if (fast.anyCombatTransportTemplate && enemyCount > 0)
            {
                CombatFerryCtx combatCtx;
                combatCtx.liveCombatEnemies.reserve(enemyCount);
                for (std::size_t ei = 0; ei < enemyCount; ++ei)
                {
                    const auto & e = m_input.enemies[ei];
                    if (e.hp > 0.0 && !e.isProjected && e.tile != INVALID_TILE && e.replacementCost > 0)
                        combatCtx.liveCombatEnemies.push_back(ei);
                }
                if (!combatCtx.liveCombatEnemies.empty())
                {
                    for (const auto & liveTr : m_input.friendlyTransports)
                    {
                        if (liveTr.templateIndex < 0 || liveTr.templateIndex >= static_cast<int>(tmplCount) ||
                            fast.tmplCarriesCombat[static_cast<std::size_t>(liveTr.templateIndex)] == 0)
                        {
                            continue;
                        }
                        const std::int32_t freeSlots =
                            std::max<std::int32_t>(0, liveTr.loadingPlace - liveTr.loadedCount);
                        if (freeSlots > 0)
                        {
                            ++combatCtx.totalLiveCombatTransportCount;
                            combatCtx.totalLiveCombatTransportSlots += freeSlots;
                        }
                    }
                    recomputeDynPhaseOverrunIslandEvac(combatCtx);
                    recomputeDynPhaseCombatFerrySiteTmpl(combatCtx);
                    recomputeDynPhaseCombatFerryLiveTransports(combatCtx);
                    populateBoardCombatReadMasks(*this, dyn);
                }
            }
            if (!dyn.guardedFerryEnemyList.empty() || !dyn.hqGuardEnemyList.empty() || fast.anyCombatTransportTemplate)
            {
                std::vector<std::uint8_t> extraCovMark(enemyCount, 0);
                std::vector<std::uint8_t> extraStopMark(enemyCount, 0);
                for (const std::size_t ei : dyn.guardedFerryEnemyList)
                    extraCovMark[ei] = 1;
                for (const std::size_t ei : dyn.hqGuardEnemyList)
                    extraCovMark[ei] = 1;
                for (std::size_t si = 0; si < siteCount; ++si)
                {
                    if (m_input.sites[si].owner == OwnerSign::Enemy)
                        continue;
                    for (const int tiInt : m_input.sites[si].buildableTemplateIndices)
                    {
                        if (tiInt < 0 || tiInt >= static_cast<int>(tmplCount))
                            continue;
                        const std::size_t stKey = si * tmplCount + static_cast<std::size_t>(tiInt);
                        auto & tsd = dyn.transportBySiteTmpl[stKey];
                        const bool hasAnyTransportUse = !tsd.capperLegs.empty() || !tsd.liveCombatLegs.empty() ||
                            !tsd.factoryCombatLegs.empty();
                        if (hasAnyTransportUse && (!dyn.guardedFerryEnemyList.empty() || !dyn.hqGuardEnemyList.empty() ||
                                                   !tsd.liveCombatLegs.empty() || !tsd.factoryCombatLegs.empty()))
                        {
                            std::vector<std::uint8_t> trMark(enemyCount, 0);
                            // A ferry passenger can unlock guarded properties,
                            // and a dropped capper can walk to a later HQ. The
                            // payoff and its memo depend on both guard sets.
                            for (const std::size_t ei : dyn.guardedFerryEnemyList)
                                trMark[ei] = 1;
                            for (const std::size_t ei : dyn.hqGuardEnemyList)
                                trMark[ei] = 1;
                            for (const auto & cl : tsd.liveCombatLegs)
                                for (const auto & el : cl.reachableEnemies)
                                    trMark[el.enemyIdx] = 1;
                            for (const auto & fl : tsd.factoryCombatLegs)
                                for (const auto & el : fl.reachableEnemies)
                                    trMark[el.enemyIdx] = 1;
                            for (std::size_t ei = 0; ei < enemyCount; ++ei)
                            {
                                if (trMark[ei] == 0)
                                    continue;
                                tsd.combatCovEnemies.push_back(ei);
                                extraCovMark[ei] = 1;
                                tsd.combatCovMask.set(ei);
                            }
                        }
                        if (stKey < dyn.waitingTransportCombatBySiteTmpl.size())
                        {
                            for (const auto & bl : dyn.waitingTransportCombatBySiteTmpl[stKey])
                            {
                                extraCovMark[bl.enemyIdx] = 1;
                                extraStopMark[bl.enemyIdx] = 1;
                            }
                        }
                        if (stKey < dyn.boughtTransportCombatBySiteTmpl.size())
                        {
                            for (const auto & bl : dyn.boughtTransportCombatBySiteTmpl[stKey])
                            {
                                extraCovMark[bl.enemyIdx] = 1;
                                extraStopMark[bl.enemyIdx] = 1;
                            }
                        }
                    }
                }
                for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
                {
                    bool addedCov = false;
                    bool addedStop = false;
                    for (std::size_t ei = 0; ei < enemyCount; ++ei)
                    {
                        if (extraCovMark[ei] != 0 &&
                            std::ranges::find(dyn.ownCovRelevantEnemiesByWave[wb], ei) ==
                                dyn.ownCovRelevantEnemiesByWave[wb].end())
                        {
                            dyn.ownCovRelevantEnemiesByWave[wb].push_back(ei);
                            addedCov = true;
                        }
                        if (extraStopMark[ei] != 0 &&
                            std::ranges::find(dyn.ownStopRelevantEnemiesByWave[wb], ei) ==
                                dyn.ownStopRelevantEnemiesByWave[wb].end())
                        {
                            dyn.ownStopRelevantEnemiesByWave[wb].push_back(ei);
                            addedStop = true;
                        }
                    }
                    if (addedCov)
                        std::ranges::sort(dyn.ownCovRelevantEnemiesByWave[wb]);
                    if (addedStop)
                        std::ranges::sort(dyn.ownStopRelevantEnemiesByWave[wb]);
                }
            }
            recomputeDynPhaseLiveCapperFerry();
            // Project each transport's claim-cache key to only properties its capper chains or guard unlocks can read.
            const std::size_t propCntTr = m_input.properties.size();
            const auto & p2pByGrid = fast.sc->propToPropByGrid;
            const bool anyGuardedTr = !dyn.guardedFerryEnemyList.empty();
            std::vector<std::uint8_t> propMark(propCntTr, 0);
            std::vector<std::size_t> bfsQueue;
            bfsQueue.reserve(propCntTr);
            for (auto & tsd : dyn.transportBySiteTmpl)
            {
                tsd.relevantClaimProps.clear();
                if (tsd.capperLegs.empty() && (!anyGuardedTr || tsd.liveCombatLegs.empty()))
                    continue;
                std::fill(propMark.begin(), propMark.end(), 0);
                for (const auto & leg : tsd.capperLegs)
                {
                    if (leg.propIdx < 0 || static_cast<std::size_t>(leg.propIdx) >= propCntTr)
                        continue;
                    const auto startPi = static_cast<std::size_t>(leg.propIdx);
                    if (propMark[startPi] == 0)
                    {
                        propMark[startPi] = 1;
                        bfsQueue.clear();
                        bfsQueue.push_back(startPi);
                        if (leg.capperGridId >= 0 && static_cast<std::size_t>(leg.capperGridId) < p2pByGrid.size() &&
                            !p2pByGrid[static_cast<std::size_t>(leg.capperGridId)].empty())
                        {
                            const auto & p2p = p2pByGrid[static_cast<std::size_t>(leg.capperGridId)];
                            for (std::size_t qi = 0; qi < bfsQueue.size(); ++qi)
                            {
                                const std::size_t cur = bfsQueue[qi];
                                if (cur >= p2p.size())
                                    continue;
                                for (std::size_t nxt = 0; nxt < propCntTr && nxt < p2p[cur].size(); ++nxt)
                                {
                                    if (propMark[nxt] == 0 && p2p[cur][nxt] < std::numeric_limits<std::int32_t>::max())
                                    {
                                        propMark[nxt] = 1;
                                        bfsQueue.push_back(nxt);
                                    }
                                }
                            }
                        }
                    }
                }
                if (anyGuardedTr && !tsd.liveCombatLegs.empty())
                {
                    for (std::size_t pi = 0; pi < propCntTr && pi < dyn.propIsGuardedFerry.size(); ++pi)
                    {
                        if (dyn.propIsGuardedFerry[pi] != 0)
                            propMark[pi] = 1;
                    }
                }
                for (std::size_t pi = 0; pi < propCntTr; ++pi)
                {
                    if (propMark[pi] != 0)
                        tsd.relevantClaimProps.push_back(pi);
                }
            }
        }

        // Tabulate baseline streams so computeSiteCaptureSurpluses evaluates ferry/transport missions accurately, then refresh with final site surpluses.
        rebuildPropStreamTable(H);
        computeSiteCaptureSurpluses(threatenedOwnPropEnemies);
        rebuildPropStreamTable(H);
        dyn.siteMinCaptureArrival.assign(siteCount, UNIFIED_PROD_UNREACHABLE_TURNS);
        for (std::size_t si = 0; si < siteCount; ++si)
        {
            std::int32_t best = UNIFIED_PROD_UNREACHABLE_TURNS;
            for (const int ti : m_input.sites[si].buildableTemplateIndices)
            {
                if (ti < 0 || ti >= static_cast<int>(tmplCount)) continue;
                const auto & tmpl = m_input.templates[static_cast<std::size_t>(ti)];
                if (!tmpl.canCapture || tmpl.captureRate <= 0 || tmpl.movementPoints <= 0) continue;
                const std::int32_t capTurns =
                    (m_input.capturePointsToCapture + tmpl.captureRate - 1) / tmpl.captureRate;
                for (int p = 0; p < static_cast<int>(propCount); ++p)
                {
                    const auto & prop = m_input.properties[static_cast<std::size_t>(p)];
                    if (prop.blocked || prop.owner != OwnerSign::Neutral) continue;
                    const std::int32_t mv = travelTurnsSiteToProp(static_cast<int>(si), p, tmpl);
                    if (mv >= UNIFIED_PROD_UNREACHABLE_TURNS) continue;
                    const std::int32_t ownTurn = std::max<std::int32_t>(1, mv) + (prop.singleTurnStepActivate ? 0 : capTurns);
                    if (ownTurn < prop.claimedTurn && ownTurn < m_input.horizonTurns && ownTurn < best)
                        best = ownTurn;
                }
                const std::size_t bKey = si * tmplCount + static_cast<std::size_t>(ti);
                if (bKey < dyn.waitingTransportBySiteCapTmpl.size())
                {
                    for (const auto & leg : dyn.waitingTransportBySiteCapTmpl[bKey])
                    {
                        const std::size_t pi = static_cast<std::size_t>(leg.propIdx);
                        if (pi >= propCount || m_input.properties[pi].blocked ||
                            m_input.properties[pi].owner != OwnerSign::Neutral)
                        {
                            continue;
                        }
                        const std::int32_t ownTurn = leg.arriveTurns + capTurns;
                        if (ownTurn < m_input.properties[pi].claimedTurn && ownTurn < H && ownTurn < best)
                            best = ownTurn;
                    }
                }
            }
            dyn.siteMinCaptureArrival[si] = best;
        }
        if (m_input.horizonTurns > 1)
        {
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                for (const int ti : m_input.sites[si].buildableTemplateIndices)
                {
                    if (ti >= 0 && static_cast<std::size_t>(ti) < tmplCount)
                    {
                        ensureSiteTmplPrecomputed(static_cast<int>(si), ti);
                        ensureDynSiteTmplCombat(static_cast<int>(si), ti);
                    }
                }
            }
        }
        fast.dynSnap = nextDyn;
        fast.mutableDynSnap.reset();
        // Preserve baseT1Cache across clearDynamicCaches when enemyThreatFromTurn did not change.
        auto preservedBaseT1 = std::move(fast.baseT1Cache);
        fast.clearDynamicCaches();
        fast.baseT1Cache = std::move(preservedBaseT1);
    }

    std::vector<std::tuple<std::size_t, std::size_t, std::int32_t>>
    UnifiedProductionModel::recomputeDynPhaseEnemyThreats()
    {
        auto & fast = *m_fast;
        const std::size_t tmplCount = fast.tmplCount;
        const std::size_t enemyCount = m_input.enemies.size();
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);

        // 1. Enemy 1-turn combat threat for screen/relevance; strategic capture/property denial stays separate in m_enemyThreatFromTurn.
        m_enemyPerTurnThreat.assign(enemyCount, 0);
        m_enemyThreatFromTurn.assign(
            enemyCount,
            std::vector<MilliFunds>(static_cast<std::size_t>(std::max<std::int32_t>(2, H + 1)), 0));
        std::vector<int> ownBuildable;
        MilliFunds minOwnCost = 0;
        MilliFunds maxBuildableCost = 0;
        for (const auto & site : m_input.sites)
        {
            if (site.owner != OwnerSign::Ours) continue;
            for (const int ti : site.buildableTemplateIndices)
            {
                if (ti < 0 || ti >= static_cast<int>(tmplCount)) continue;
                const MilliFunds tc = m_input.templates[static_cast<std::size_t>(ti)].cost;
                if (tc > 0 && (minOwnCost == 0 || tc < minOwnCost))
                    minOwnCost = tc;
                maxBuildableCost = std::max(maxBuildableCost, tc);
                if (std::ranges::find(ownBuildable, ti) == ownBuildable.end())
                    ownBuildable.push_back(ti);
            }
        }
        std::vector<int> ownTargetIndices = ownBuildable;
        for (const auto & fu : m_input.friendlyCombatUnits)
        {
            if (fu.liveCapital <= 0 || fu.templateIndex < 0 || fu.templateIndex >= static_cast<int>(tmplCount))
                continue;
            if (std::ranges::find(ownTargetIndices, fu.templateIndex) == ownTargetIndices.end())
                ownTargetIndices.push_back(fu.templateIndex);
        }
        const MilliFunds wavePurchaseCap = maxBuildableCost > 0
            ? std::min(maxBuildableCost, std::max<MilliFunds>(0, m_input.currentFunds) + std::max<MilliFunds>(0, m_input.nextTurnIncome))
            : 0;
        const MilliFunds maxTargetCost = std::max({minOwnCost, m_input.totalFriendlyCombatCapital, wavePurchaseCap});
        std::vector<TilePoint> threatTargetTiles;
        for (const auto & site : m_input.sites)
        {
            if (site.owner == OwnerSign::Ours && site.tile != INVALID_TILE)
                threatTargetTiles.push_back(site.tile);
        }
        for (const auto & fu : m_input.friendlyCombatUnits)
        {
            if (fu.liveCapital > 0 && fu.tile != INVALID_TILE)
                threatTargetTiles.push_back(fu.tile);
        }
        MilliFunds minPropIncome = 0;
        for (const auto & prop : m_input.properties)
        {
            if (prop.income > 0 && (minPropIncome == 0 || prop.income < minPropIncome))
                minPropIncome = prop.income;
        }
        const bool hasDirectBuildable = std::ranges::any_of(ownBuildable, [&](int ti) {
            return m_input.templates[static_cast<std::size_t>(ti)].canMoveAndFire;
        });
        for (std::size_t ei = 0; ei < enemyCount; ++ei)
        {
            const auto & enemy = m_input.enemies[ei];
            std::int32_t reachTurn = std::max<std::int32_t>(1, enemy.spawnDelayTurns);
            if (!threatTargetTiles.empty() && enemy.tile != INVALID_TILE && enemy.hp > 0.0)
            {
                std::int32_t bestAtkTurn = UNIFIED_PROD_UNREACHABLE_TURNS;
                for (const TilePoint tTile : threatTargetTiles)
                    bestAtkTurn = std::min(bestAtkTurn, enemyAttackTurnsToTile(ei, tTile));
                reachTurn = bestAtkTurn < UNIFIED_PROD_UNREACHABLE_TURNS
                    ? std::clamp<std::int32_t>(bestAtkTurn, std::max<std::int32_t>(1, enemy.spawnDelayTurns), H)
                    : H;
            }
            MilliFunds best = std::max<MilliFunds>(0, enemy.perTurnThreat);
            if (best <= 0 && enemy.hp > 0.0)
            {
                ProductionEnemyUnit fullEnemy = enemy;
                fullEnemy.hp = UNIFIED_PROD_FULL_HP;
                MilliFunds threatSum = 0;
                std::int32_t threatCount = 0;
                for (const int ti : ownTargetIndices)
                {
                    const auto & tmpl = m_input.templates[static_cast<std::size_t>(ti)];
                    if (tmpl.cost <= 0 || tmpl.cost > maxTargetCost) continue;
                    if (!tmpl.canMoveAndFire && hasDirectBuildable && m_input.friendlyIndirectCount <= 0) continue;
                    const double eStrike = (ei < tmpl.enemyFirstStrikeVsMe.size() && enemyCanStrikeTemplate(tmpl, ei, enemy))
                        ? tmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                    const double ourCounter = ei < tmpl.counterDamageWhenStruck.size() ? tmpl.counterDamageWhenStruck[ei] : 0.0;
                    const MilliFunds threat = static_cast<MilliFunds>(std::llround(
                        modelEnemyFirstStrikeNetThreat(tmpl, fullEnemy, eStrike, ourCounter)));
                    if (threat <= 0) continue;
                    threatSum += threat;
                    ++threatCount;
                }
                if (threatCount > 0)
                    best = threatSum / threatCount;
            }
            // Direct combat replacement is already conserved in enemyCapLoss; m_enemyThreatFromTurn tracks only non-overlapping indirect siege/capture denial.
            if (enemy.hp > 0.0 && !enemy.canMoveAndFire && enemy.maxRange >= 2 &&
                enemy.perTurnThreat > 0 && reachTurn < H && enemy.replacementCost > 0)
            {
                const MilliFunds scaledThreat = static_cast<MilliFunds>(std::llround(
                    static_cast<double>(enemy.perTurnThreat) * (enemy.hp / UNIFIED_PROD_FULL_HP)));
                for (std::int32_t ft = H - 1; ft >= 1; --ft)
                {
                    const std::int32_t activeTurns = std::max<std::int32_t>(0, H - std::max(ft, reachTurn));
                    const MilliFunds scaled =
                        scalePaybackToRelevanceHorizon(scaledThreat * static_cast<MilliFunds>(activeTurns), H);
                    m_enemyThreatFromTurn[ei][static_cast<std::size_t>(ft)] = std::max(
                        m_enemyThreatFromTurn[ei][static_cast<std::size_t>(ft)], scaled);
                }
            }
            if (enemy.hp > 0.0 && enemy.canCapture && enemy.captureRate > 0 && minPropIncome > 0)
            {
                const std::int32_t capTurns = std::max<std::int32_t>(
                    1, (m_input.capturePointsToCapture + enemy.captureRate - 1) / enemy.captureRate);
                const MilliFunds capPerTurn = minPropIncome / capTurns;
                best = std::max(best, capPerTurn);
                // Generic unallocated capper threat stays bounded by replacementCost; specific threatened own properties conserve below.
                for (std::int32_t ft = 1; ft < H; ++ft)
                {
                    m_enemyThreatFromTurn[ei][static_cast<std::size_t>(ft)] = std::max(
                        m_enemyThreatFromTurn[ei][static_cast<std::size_t>(ft)],
                        std::min(enemy.replacementCost, scalePaybackToRelevanceHorizon(capPerTurn * (H - ft), H)));
                }
            }
            m_enemyPerTurnThreat[ei] = best;
        }
        // Track threatened own properties whose site production loss is populated later by computeSiteCaptureSurplus.
        std::vector<std::tuple<std::size_t, std::size_t, std::int32_t>> threatenedOwnPropEnemies;
        // Conserve threatened own-property / HQ capture stakes onto the closest uncovered, live-undefended enemy capper.
        if (!m_input.ownProperties.empty() && enemyCount > 0)
        {
            const std::vector<ProductionFriendlyCombatUnit> ownDefenders = collectSpatialFriendlyCombatUnits();
            std::vector<std::int32_t> defenderLastActionTurn(ownDefenders.size(), 0);
            std::vector<TilePoint> defenderPos(ownDefenders.size(), INVALID_TILE);
            std::vector<double> defenderRemHp(ownDefenders.size(), 0.0);
            for (std::size_t di = 0; di < ownDefenders.size(); ++di)
            {
                const auto & fu = ownDefenders[di];
                defenderPos[di] = fu.tile;
                if (fu.liveCapital > 0)
                {
                    defenderRemHp[di] = fu.replacementCost > 0
                        ? std::clamp((UNIFIED_PROD_FULL_HP * static_cast<double>(fu.liveCapital)) /
                                         static_cast<double>(fu.replacementCost),
                                     UNIFIED_NONLETHAL_MIN_REAL_HP, UNIFIED_PROD_FULL_HP)
                        : UNIFIED_PROD_FULL_HP;
                }
            }
            std::vector<std::size_t> opOrder(m_input.ownProperties.size());
            for (std::size_t oi = 0; oi < opOrder.size(); ++oi)
                opOrder[oi] = oi;
            std::ranges::stable_sort(opOrder, [&](std::size_t a, std::size_t b) {
                return m_input.ownProperties[a].captureLoss > m_input.ownProperties[b].captureLoss;
            });
            for (const std::size_t oi : opOrder)
            {
                const auto & op = m_input.ownProperties[oi];
                if (op.tile == INVALID_TILE || op.captureLoss <= 0)
                    continue;
                struct ThreatCapperCand
                {
                    std::size_t ei{0};
                    std::int32_t distTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
                    std::int32_t capTurns{1};
                    std::int32_t lastInterruptTurn{0};
                    double hp{0.0};
                };
                std::vector<ThreatCapperCand> cands;
                for (std::size_t ei = 0; ei < enemyCount; ++ei)
                {
                    const auto & e = m_input.enemies[ei];
                    if (!e.canCapture || e.captureRate <= 0 || e.hp <= 0.0 ||
                        e.tile == INVALID_TILE || e.initialFriendlyCoverage >= 1.0)
                    {
                        continue;
                    }
                    std::int32_t distTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                    if (e.tile == op.tile)
                    {
                        distTurns = 0;
                    }
                    else if (e.gridId >= 0 && e.gridId < static_cast<int>(m_input.grids.size()) && e.movementPoints > 0)
                    {
                        const auto * eFwd = getTileForward(e.gridId, e.tile);
                        if (eFwd != nullptr && op.tile.x >= 0 && op.tile.x < m_input.width &&
                            op.tile.y >= 0 && op.tile.y < m_input.height)
                        {
                            const std::size_t cell =
                                static_cast<std::size_t>(op.tile.y) * static_cast<std::size_t>(m_input.width) +
                                static_cast<std::size_t>(op.tile.x);
                            distTurns = exactMoveTurns(e.gridId, e.tile, cell, e.movementPoints, eFwd);
                        }
                    }
                    if (distTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    const std::int32_t capTurns = std::max<std::int32_t>(
                        1, (m_input.capturePointsToCapture + e.captureRate - 1) / e.captureRate);
                    // Capture started on E0 (distTurns <= 1) completes on E(capTurns - 1), so F0 builds must interrupt by capTurns - 1.
                    const std::int32_t lastInterruptTurn =
                        e.spawnDelayTurns + std::max<std::int32_t>(1, distTurns) + capTurns - 2;
                    if (lastInterruptTurn < 1 || lastInterruptTurn >= H)
                        continue;
                    cands.push_back({ei, distTurns, capTurns, lastInterruptTurn, e.hp});
                }
                if (cands.empty())
                    continue;
                std::ranges::stable_sort(cands, [](const ThreatCapperCand & a, const ThreatCapperCand & b) {
                    if (a.lastInterruptTurn != b.lastInterruptTurn)
                        return a.lastInterruptTurn < b.lastInterruptTurn;
                    if (a.distTurns != b.distTurns)
                        return a.distTurns < b.distTurns;
                    return a.hp > b.hp;
                });
                const bool opOnBoard = op.tile.x >= 0 && op.tile.x < m_input.width &&
                    op.tile.y >= 0 && op.tile.y < m_input.height;
                std::int32_t nextTileFreeTurn = 0;
                std::vector<std::pair<std::size_t, std::int32_t>> undefendedCappers;
                std::int32_t minEffLastInt = H;
                for (const auto & cand : cands)
                {
                    const auto & capEnemy = m_input.enemies[cand.ei];
                    const std::int32_t rawCapStart =
                        capEnemy.spawnDelayTurns + std::max<std::int32_t>(1, cand.distTurns) - 1;
                    // Only one capper can occupy op.tile at a time, so subsequent unstarted cappers serialize behind it.
                    const std::int32_t effCapStart = cand.distTurns > 0
                        ? std::max(rawCapStart, nextTileFreeTurn)
                        : rawCapStart;
                    const std::int32_t effLastInt = std::max(cand.lastInterruptTurn, effCapStart + cand.capTurns - 1);
                    if (effLastInt >= H)
                        continue;
                    bool liveDefenderInTime = false;
                    if (opOnBoard)
                    {
                        const std::int32_t capPts = m_input.capturePointsToCapture;
                        const auto capperStopped = [&](double curHp) noexcept {
                            if (curHp <= 0.0)
                                return true;
                            const double propRate = (curHp * static_cast<double>(capEnemy.captureRate)) /
                                std::max(UNIFIED_NONLETHAL_MIN_REAL_HP, capEnemy.hp);
                            const std::int32_t newRate = std::max<std::int32_t>(
                                1, static_cast<std::int32_t>(std::ceil(propRate)));
                            const std::int32_t newCapT = std::max<std::int32_t>(1, (capPts + newRate - 1) / newRate);
                            return effCapStart + newCapT >= H;
                        };
                        const MilliFunds capEnemyLiveCap = static_cast<MilliFunds>(std::llround(
                            (static_cast<double>(capEnemy.replacementCost) * capEnemy.hp) / UNIFIED_PROD_FULL_HP));
                        double remCapHp = capEnemy.hp;
                        struct AssignedOwnDefender
                        {
                            std::size_t di{0};
                            std::int32_t hitTurn{0};
                            double afterHp{0.0};
                            TilePoint nextPos{INVALID_TILE};
                        };
                        std::vector<AssignedOwnDefender> assignedDefs;
                        for (std::size_t di = 0; di < ownDefenders.size(); ++di)
                        {
                            if (defenderRemHp[di] <= 0.0)
                                continue;
                            const std::int32_t earliestReady = defenderLastActionTurn[di] > 0
                                ? (defenderLastActionTurn[di] + 1)
                                : 1;
                            if (earliestReady > effLastInt)
                                continue;
                            ProductionFriendlyCombatUnit fu = ownDefenders[di];
                            fu.tile = defenderPos[di];
                            if (fu.liveCapital <= 0 || fu.tile == INVALID_TILE)
                                continue;
                            const MilliFunds curDefLiveCap = fu.replacementCost > 0
                                ? static_cast<MilliFunds>(std::llround(
                                      (static_cast<double>(fu.replacementCost) * defenderRemHp[di]) /
                                          UNIFIED_PROD_FULL_HP))
                                : fu.liveCapital;
                            if (curDefLiveCap <= 0)
                                continue;
                            if (fu.canCapture && curDefLiveCap < capEnemyLiveCap)
                                continue;
                            const ProductionUnitTemplate * ftPtr = nullptr;
                            if (fu.templateIndex >= 0 && static_cast<std::size_t>(fu.templateIndex) < m_input.templates.size())
                            {
                                ftPtr = &m_input.templates[static_cast<std::size_t>(fu.templateIndex)];
                                if (cand.ei < ftPtr->baseDamageVsEnemy.size() && ftPtr->baseDamageVsEnemy[cand.ei] <= 0.0)
                                    continue;
                            }
                            const std::int32_t strikeOp = friendlyUnitAttackTurnsToTile(fu, op.tile);
                            const std::int32_t strikeCap = friendlyUnitAttackTurnsToTile(fu, capEnemy.tile);
                            // Striking on op.tile cannot happen before F(effCapStart + 1), when the capper occupies op.tile.
                            std::int32_t hitTurnOp = UNIFIED_PROD_UNREACHABLE_TURNS;
                            if (strikeOp < UNIFIED_PROD_UNREACHABLE_TURNS)
                            {
                                const std::int32_t rawOp = defenderLastActionTurn[di] > 0
                                    ? (defenderLastActionTurn[di] + strikeOp)
                                    : strikeOp;
                                hitTurnOp = std::max(rawOp, effCapStart + 1);
                            }
                            std::int32_t hitTurnCap = UNIFIED_PROD_UNREACHABLE_TURNS;
                            if (strikeCap < UNIFIED_PROD_UNREACHABLE_TURNS)
                            {
                                hitTurnCap = defenderLastActionTurn[di] > 0
                                    ? (defenderLastActionTurn[di] + strikeCap)
                                    : strikeCap;
                            }
                            const bool useOpTile = hitTurnOp <= hitTurnCap;
                            const std::int32_t hitTurn = useOpTile ? hitTurnOp : hitTurnCap;
                            if (hitTurn >= UNIFIED_PROD_UNREACHABLE_TURNS || hitTurn > effLastInt)
                                continue;
                            const double defHp = defenderRemHp[di];
                            double afterDefHp = defHp;
                            if (ftPtr != nullptr && cand.ei < ftPtr->baseDamageVsEnemy.size())
                            {
                                const double capDefFactor = defenderTerrainFactor(
                                    capEnemy, remCapHp, m_input.useAdvanceWars4DamageFormula,
                                    m_input.terrainDefensePerStarPct, m_input.hpDefenseReduction);
                                const double hitHp = std::min(
                                    remCapHp,
                                    (ftPtr->baseDamageVsEnemy[cand.ei] * (defHp / UNIFIED_PROD_FULL_HP) * capDefFactor) /
                                        UNIFIED_PROD_HP_PERCENT_PER_STEP);
                                if (hitHp <= 0.0)
                                    continue;
                                const double afterCapHp = std::max(0.0, remCapHp - hitHp);
                                const std::int32_t fireDist = std::max<std::int32_t>(1, fu.minRange);
                                const double retDmg = cand.ei < ftPtr->returnDamageFromEnemy.size()
                                    ? ftPtr->returnDamageFromEnemy[cand.ei]
                                    : 0.0;
                                if (afterCapHp > 0.0 && retDmg > 0.0 &&
                                    canDefenderCounter(fireDist, capEnemy.minRange, capEnemy.maxRange,
                                                       capEnemy.canCounterOnRangeAttacks))
                                {
                                    const double defFactor = combatDefenseFactor(
                                        ftPtr->defenseBonusPct, 0, defHp, fu.bypassesGroundDefense,
                                        m_input.useAdvanceWars4DamageFormula, m_input.terrainDefensePerStarPct,
                                        m_input.hpDefenseReduction);
                                    const double retDefHp = std::min(
                                        defHp,
                                        (retDmg * (afterCapHp / UNIFIED_PROD_FULL_HP) * defFactor) /
                                            UNIFIED_PROD_HP_PERCENT_PER_STEP);
                                    afterDefHp = std::max(0.0, defHp - retDefHp);
                                }
                                remCapHp = afterCapHp;
                            }
                            else
                            {
                                remCapHp = 0.0;
                            }
                            const TilePoint hitTile = useOpTile ? op.tile : capEnemy.tile;
                            const std::int32_t fMinR = std::max<std::int32_t>(1, fu.minRange);
                            const std::int32_t fMaxR = std::max(fMinR, fu.maxRange);
                            const TilePoint nextDefPos = (fu.canMoveAndFire && fMinR == 1 && manhattanDistance(fu.tile, hitTile) > fMaxR)
                                ? hitTile : fu.tile;
                            assignedDefs.push_back({di, hitTurn, afterDefHp, nextDefPos});
                            if (capperStopped(remCapHp))
                                break;
                        }
                        if (capperStopped(remCapHp))
                        {
                            std::int32_t stopTurn = 0;
                            for (const auto & step : assignedDefs)
                            {
                                stopTurn = std::max(stopTurn, step.hitTurn);
                                defenderLastActionTurn[step.di] = std::max(defenderLastActionTurn[step.di], step.hitTurn);
                                defenderRemHp[step.di] = step.afterHp;
                                defenderPos[step.di] = step.nextPos;
                            }
                            if (stopTurn > effCapStart)
                                nextTileFreeTurn = std::max(nextTileFreeTurn, stopTurn);
                            liveDefenderInTime = true;
                        }
                    }
                    if (liveDefenderInTime)
                        continue;
                    undefendedCappers.emplace_back(cand.ei, effLastInt);
                    minEffLastInt = std::min(minEffLastInt, effLastInt);
                }
                if (undefendedCappers.empty() || minEffLastInt >= H)
                    continue;
                // Only one capper can claim op at a time; split the single-property stake across earliest-tier cappers.
                MilliFunds tiedCount = 0;
                for (const auto & [cEi, cLastInt] : undefendedCappers)
                {
                    (void)cEi;
                    if (cLastInt == minEffLastInt)
                        ++tiedCount;
                }
                if (tiedCount <= 0)
                    continue;
                const std::int32_t finishTurn = std::min<std::int32_t>(H, minEffLastInt + 1);
                const MilliFunds stratLoss = ownStrategicCaptureLoss(op.tile, finishTurn, H);
                const MilliFunds incLoss = op.income > 0
                    ? scalePaybackToRelevanceHorizon(
                          2 * op.income * static_cast<MilliFunds>(std::max<std::int32_t>(0, H - finishTurn)), H)
                    : 0;
                const MilliFunds totalStake = (stratLoss > 0 || incLoss > 0)
                    ? (stratLoss + incLoss)
                    : ((op.captureLoss * static_cast<MilliFunds>(H - minEffLastInt)) / H);
                const MilliFunds splitStake = totalStake > 0 ? (totalStake / tiedCount) : 0;
                for (const auto & [cEi, cLastInt] : undefendedCappers)
                {
                    if (cLastInt != minEffLastInt)
                        continue;
                    threatenedOwnPropEnemies.emplace_back(cEi, oi, cLastInt);
                    if (splitStake <= 0)
                        continue;
                    for (std::int32_t ft = 1; ft <= cLastInt && ft < H; ++ft)
                    {
                        m_enemyThreatFromTurn[cEi][static_cast<std::size_t>(ft)] = std::max(
                            m_enemyThreatFromTurn[cEi][static_cast<std::size_t>(ft)], splitStake);
                    }
                }
            }
        }
        return threatenedOwnPropEnemies;
    }

    void UnifiedProductionModel::recomputeDynPhaseScreenAndCombatTables()
    {
        auto & fast = *m_fast;
        FastCache::DynamicSnapshot & dyn = fast.editSnap();
        const std::size_t siteCount = fast.siteCount;
        const std::size_t tmplCount = fast.tmplCount;
        const std::size_t propCount = m_input.properties.size();
        const std::size_t enemyCount = m_input.enemies.size();

        // 2. Hoist per-(template, enemy) screen threat envelopes once for direct-only [0] and direct+indirect [1].
        std::vector<std::uint8_t> ownBuildableTmpl(tmplCount, 0);
        for (const auto & site : m_input.sites)
        {
            if (site.owner != OwnerSign::Ours)
                continue;
            for (const int pti : site.buildableTemplateIndices)
            {
                if (pti >= 0 && pti < static_cast<int>(tmplCount))
                    ownBuildableTmpl[static_cast<std::size_t>(pti)] = 1;
            }
        }
        for (const auto & fu : m_input.friendlyCombatUnits)
        {
            if (fu.templateIndex >= 0 && fu.templateIndex < static_cast<int>(tmplCount))
                ownBuildableTmpl[static_cast<std::size_t>(fu.templateIndex)] = 1;
        }
        dyn.screenThreatByEnemy[0].assign(enemyCount, {});
        dyn.screenThreatByEnemy[1].assign(enemyCount, {});
        std::array<std::vector<FastCache::ScreenThreatStep>, 2> rawSteps;
        for (const std::size_t ei : fast.liveGroundMobileEnemies)
        {
            const auto & enemy = m_input.enemies[ei];
            ProductionEnemyUnit fullEnemy = enemy;
            fullEnemy.hp = UNIFIED_PROD_FULL_HP;
            rawSteps[0].clear();
            rawSteps[1].clear();
            rawSteps[0].push_back({0, m_enemyPerTurnThreat[ei]});
            rawSteps[1].push_back({0, m_enemyPerTurnThreat[ei]});
            for (std::size_t pti = 0; pti < tmplCount; ++pti)
            {
                if (ownBuildableTmpl[pti] == 0)
                    continue;
                const auto & pTmpl = m_input.templates[pti];
                if (pTmpl.canCapture || !pTmpl.hasWeapons)
                    continue;
                const double eStrikeP = (ei < pTmpl.enemyFirstStrikeVsMe.size() && enemyCanStrikeTemplate(pTmpl, ei, enemy))
                    ? pTmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                const double cDmgP = ei < pTmpl.counterDamageWhenStruck.size() ? pTmpl.counterDamageWhenStruck[ei] : 0.0;
                const double exchangeLoss = modelEnemyFirstStrikeNetThreat(pTmpl, fullEnemy, eStrikeP, cDmgP);
                const double pDealtHp = eStrikeP > 0.0
                    ? std::min(UNIFIED_PROD_FULL_HP,
                               (eStrikeP * modelUnitDefenseFactor(pTmpl, 0, UNIFIED_PROD_FULL_HP)) /
                                   UNIFIED_PROD_HP_PERCENT_PER_STEP)
                    : 0.0;
                const double pAtk = ei < pTmpl.baseDamageVsEnemy.size() ? pTmpl.baseDamageVsEnemy[ei] : 0.0;
                const double pRet = ei < pTmpl.returnDamageFromEnemy.size() ? pTmpl.returnDamageFromEnemy[ei] : 0.0;
                const double lostFirstStrikeSwing = pDealtHp > 0.0
                    ? (pDealtHp / UNIFIED_PROD_FULL_HP) * modelFirstStrikeNetTrade(pTmpl, fullEnemy, pAtk, pRet) : 0.0;
                const MilliFunds threatVal = static_cast<MilliFunds>(std::llround(exchangeLoss + lostFirstStrikeSwing));
                if (threatVal < 0)
                    continue;
                rawSteps[1].push_back({pTmpl.cost, threatVal});
                if (pTmpl.canMoveAndFire)
                    rawSteps[0].push_back({pTmpl.cost, threatVal});
            }
            for (std::size_t mode = 0; mode < 2; ++mode)
            {
                std::ranges::sort(rawSteps[mode], [](const auto & a, const auto & b) {
                    return a.cost != b.cost ? a.cost < b.cost : a.threat > b.threat;
                });
                auto & pared = dyn.screenThreatByEnemy[mode][ei];
                MilliFunds runMax = -1;
                for (const auto & step : rawSteps[mode])
                {
                    if (step.threat > runMax)
                    {
                        pared.push_back(step);
                        runMax = step.threat;
                    }
                }
            }
        }

        // Count live friendly ground combat units at or above each template's cost for priority choke queueing.
        dyn.liveGroundAheadByTmpl.assign(tmplCount, -1);
        dyn.maxLiveFriendlyDirectCost = 0;
        dyn.maxLiveFriendlyIndirectCost = 0;
        if (!m_input.friendlyCombatUnits.empty())
        {
            std::vector<MilliFunds> groundUnitCosts;
            groundUnitCosts.reserve(m_input.friendlyCombatUnits.size());
            for (const auto & fu : m_input.friendlyCombatUnits)
            {
                if (fu.liveCapital <= 0 || !isGroundDomainUnit(fu.unitType, fu.bypassesGroundDefense))
                    continue;
                const MilliFunds c = fu.replacementCost > 0 ? fu.replacementCost : fu.liveCapital;
                if (c > 0)
                {
                    groundUnitCosts.push_back(c);
                    if (!fu.canCapture && fu.canMoveAndFire && c > dyn.maxLiveFriendlyDirectCost)
                        dyn.maxLiveFriendlyDirectCost = c;
                    else if (!fu.canMoveAndFire && fu.maxRange > 1 && c > dyn.maxLiveFriendlyIndirectCost)
                        dyn.maxLiveFriendlyIndirectCost = c;
                }
            }
            for (std::size_t ti = 0; ti < tmplCount; ++ti)
            {
                const MilliFunds tc = m_input.templates[ti].cost;
                std::int32_t ahead = 0;
                for (const MilliFunds uc : groundUnitCosts)
                {
                    if (uc >= tc)
                        ++ahead;
                }
                dyn.liveGroundAheadByTmpl[ti] = ahead;
            }
        }

        // 2b. Per-model horizon/base-coverage dynamic combat tables (rebuilt in cloneForNextWave).
        dyn.baseEnemyCoverage.resize(enemyCount);
        dyn.baseEnemyCoverageBits.resize(enemyCount);
        for (std::size_t ei = 0; ei < enemyCount; ++ei)
        {
            const double c = m_input.enemies[ei].initialFriendlyCoverage > 0.0
                ? m_input.enemies[ei].initialFriendlyCoverage : 0.0;
            dyn.baseEnemyCoverage[ei] = c;
            dyn.baseEnemyCoverageBits[ei] = std::bit_cast<std::uint64_t>(c);
        }
        dyn.dynSiteTmplCombat.assign(siteCount * tmplCount, {});
        for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
        {
            dyn.ownCovRelevantEnemiesByWave[wb].clear();
            dyn.ownStopRelevantEnemiesByWave[wb].clear();
        }
        {
            std::array<std::vector<std::uint8_t>, PROD_WAVE_BUCKETS> covMarkByWave;
            std::array<std::vector<std::uint8_t>, PROD_WAVE_BUCKETS> stopMarkByWave;
            for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
            {
                covMarkByWave[wb].assign(enemyCount, 0);
                stopMarkByWave[wb].assign(enemyCount, 0);
            }
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                const auto & site = m_input.sites[si];
                if (site.owner != OwnerSign::Ours)
                    continue;
                for (const int ti : site.buildableTemplateIndices)
                {
                    if (ti < 0 || ti >= static_cast<int>(tmplCount))
                        continue;
                    ensureDynSiteTmplCombat(static_cast<int>(si), ti);
                    const std::size_t stKey = si * tmplCount + static_cast<std::size_t>(ti);
                    const auto & dtc = dyn.dynSiteTmplCombat[stKey];
                    for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
                    {
                        for (const std::size_t ei : dtc.activeCovEnemies[wb][0])
                            covMarkByWave[wb][ei] = 1;
                        for (const std::size_t ei : dtc.activeCovEnemies[wb][1])
                            covMarkByWave[wb][ei] = 1;
                        for (const std::uint16_t ei : dtc.waveStopEnemyIds[wb])
                            stopMarkByWave[wb][static_cast<std::size_t>(ei)] = 1;
                    }
                }
                for (const std::size_t ei : fast.siteE0Strikers[si])
                {
                    for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
                        covMarkByWave[wb][ei] = 1;
                }
                if constexpr (PROD_WAVE_BUCKETS > 1)
                {
                    for (const std::size_t ei : fast.siteE1Cappers[si])
                        covMarkByWave[1][ei] = 1;
                }
            }
            for (const std::size_t ei : fast.liveGroundMobileEnemies)
            {
                for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
                    covMarkByWave[wb][ei] = 1;
            }
            for (const std::size_t ei : fast.neutralContestEnemyList)
            {
                for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
                    covMarkByWave[wb][ei] = 1;
            }
            for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
            {
                for (std::size_t ei = 0; ei < enemyCount; ++ei)
                {
                    if (covMarkByWave[wb][ei] != 0)
                        dyn.ownCovRelevantEnemiesByWave[wb].push_back(ei);
                    if (stopMarkByWave[wb][ei] != 0)
                        dyn.ownStopRelevantEnemiesByWave[wb].push_back(ei);
                }
            }
        }

        // 3. Precompute recurring non-transport per-turn marginal production surplus before enabling transport tables.
        dyn.transportTablesReady = false;
        dyn.liveTransportClaimTurns.assign(propCount, UNIFIED_PROD_UNREACHABLE_TURNS);
        dyn.siteCaptureSurplusByIdx.assign(siteCount, 0);
        dyn.siteCaptureOneTimeSurplusByIdx.assign(siteCount, 0);
        dyn.ownSiteLossSurplusByIdx.assign(siteCount, 0);
        dyn.ownSiteLossOneTimeSurplusByIdx.assign(siteCount, 0);
        dyn.propStreamHorizon = 0;
        dyn.propStreamByTurn.clear();
        fast.clearDynamicCaches();
        dyn.siteOneTurnHoldValue.assign(siteCount, 0);
        dyn.siteFrontComp.assign(siteCount, 0);
        dyn.siteHasOvermatchFront.assign(siteCount, 0);
        dyn.siteOverrunTurn.assign(siteCount, UNIFIED_PROD_UNREACHABLE_TURNS);
        dyn.siteLocalFriendlyCap.assign(siteCount, 0);
        dyn.siteCompWave0MassCap.assign(siteCount, 0);
        dyn.siteOtherFrontMassCap.assign(siteCount, 0);
        dyn.siteOverrunEnemies.assign(siteCount, {});
        dyn.enemyLocalFriendlyCap.assign(enemyCount, 0);
        dyn.enemyReachableFriendlyCap.assign(enemyCount, 0);
        dyn.enemyLocalEnemyCap.assign(enemyCount, 0);
        dyn.propGuardedLandFerry.assign(propCount, 0);
        dyn.frontHasOvermatchMask.clear();
        dyn.frontCompCount = 0;
    }

    void UnifiedProductionModel::recomputeDynPhaseFrontOverrunAndHold()
    {
        auto & fast = *m_fast;
        FastCache::DynamicSnapshot & dyn = fast.editSnap();
        const std::size_t siteCount = fast.siteCount;
        const std::size_t tmplCount = fast.tmplCount;
        const std::size_t propCount = m_input.properties.size();
        const std::size_t enemyCount = m_input.enemies.size();
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);

        // 2b. Precompute front components, local force balance, and multi-turn site overrun turns over 1..H.
        const std::vector<ProductionFriendlyCombatUnit> spatialFriendlies = collectSpatialFriendlyCombatUnits();
        const std::size_t gridCnt = m_input.grids.size();
        const std::size_t mapCells = (m_input.width > 0 && m_input.height > 0)
            ? static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height)
            : 0;
        const auto cellOf = [&](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                   static_cast<std::size_t>(t.x);
        };

            // Group own sites into compact front components (sites mutually reinforceable within 2 ground turns).
            std::vector<int> ownIdxList;
            for (std::size_t si = 0; si < siteCount; ++si)
                if (m_input.sites[si].owner == OwnerSign::Ours)
                    ownIdxList.push_back(static_cast<int>(si));
            std::vector<int> parent(siteCount, 0);
            for (std::size_t si = 0; si < siteCount; ++si)
                parent[si] = static_cast<int>(si);
            const auto findRoot = [&](int x) {
                while (parent[static_cast<std::size_t>(x)] != x)
                {
                    parent[static_cast<std::size_t>(x)] = parent[static_cast<std::size_t>(parent[static_cast<std::size_t>(x)])];
                    x = parent[static_cast<std::size_t>(x)];
                }
                return x;
            };
            if (mapCells > 0 && ownIdxList.size() > 1)
            {
                for (const int si : ownIdxList)
                {
                    int gGrid = -1;
                    std::int32_t gMove = 0;
                    for (const int ti : m_input.sites[static_cast<std::size_t>(si)].buildableTemplateIndices)
                    {
                        if (ti < 0 || ti >= static_cast<int>(tmplCount))
                            continue;
                        const auto & t = m_input.templates[static_cast<std::size_t>(ti)];
                        if (isGroundDomainUnit(t.unitType, t.bypassesGroundDefense) &&
                            t.gridId >= 0 && t.gridId < static_cast<int>(gridCnt) && t.movementPoints > gMove)
                        {
                            gGrid = t.gridId;
                            gMove = t.movementPoints;
                        }
                    }
                    if (gGrid < 0 || gMove <= 0)
                        continue;
                    const auto * sf = getSiteForward(gGrid, si);
                    if (sf == nullptr || sf->size() < mapCells)
                        continue;
                    const TilePoint st = m_input.sites[static_cast<std::size_t>(si)].tile;
                    for (const int sj : ownIdxList)
                    {
                        if (sj == si)
                            continue;
                        const TilePoint jt = m_input.sites[static_cast<std::size_t>(sj)].tile;
                        if (jt.x < 0 || jt.x >= m_input.width || jt.y < 0 || jt.y >= m_input.height)
                            continue;
                        if (exactMoveTurns(gGrid, st, cellOf(jt), gMove, sf) <= 2)
                            parent[static_cast<std::size_t>(findRoot(sj))] = findRoot(si);
                    }
                }
            }
            std::vector<int> rootToComp(siteCount, -1);
            int nextComp = 0;
            for (const int si : ownIdxList)
            {
                const int r = findRoot(si);
                if (rootToComp[static_cast<std::size_t>(r)] < 0)
                    rootToComp[static_cast<std::size_t>(r)] = nextComp++;
                dyn.siteFrontComp[static_cast<std::size_t>(si)] = rootToComp[static_cast<std::size_t>(r)];
            }
            dyn.frontCompCount = static_cast<std::size_t>(nextComp);
            // Simultaneous Wave-0 massing capacity across own factories on the same front component.
            std::vector<MilliFunds> siteMaxArmedCost(siteCount, 0);
            std::vector<MilliFunds> rootSumMaxArmedCost(siteCount, 0);
            for (const int si : ownIdxList)
            {
                MilliFunds maxArmed = 0;
                for (const int ti : m_input.sites[static_cast<std::size_t>(si)].buildableTemplateIndices)
                {
                    if (ti >= 0 && ti < static_cast<int>(tmplCount) &&
                        m_input.templates[static_cast<std::size_t>(ti)].hasWeapons)
                    {
                        maxArmed = std::max(maxArmed, m_input.templates[static_cast<std::size_t>(ti)].cost);
                    }
                }
                siteMaxArmedCost[static_cast<std::size_t>(si)] = maxArmed;
                rootSumMaxArmedCost[static_cast<std::size_t>(findRoot(si))] += maxArmed;
            }
            for (const int si : ownIdxList)
            {
                const std::size_t uSi = static_cast<std::size_t>(si);
                const MilliFunds compSum = rootSumMaxArmedCost[static_cast<std::size_t>(findRoot(si))];
                dyn.siteCompWave0MassCap[uSi] = std::min<MilliFunds>(std::max<MilliFunds>(0, m_input.currentFunds), compSum);
                dyn.siteOtherFrontMassCap[uSi] = std::max<MilliFunds>(0, compSum - siteMaxArmedCost[uSi]);
            }

            // Local friendly vs enemy combat capital around each live armed enemy (2-turn tactical neighborhood).
            std::vector<std::uint8_t> armedLiveEnemy(enemyCount, 0);
            std::vector<MilliFunds> liveEnemyCapVec(enemyCount, 0);
            for (std::size_t ei = 0; ei < enemyCount; ++ei)
            {
                const auto & e = m_input.enemies[ei];
                if (e.hp <= 0.0 || e.isProjected || e.replacementCost <= 0 || e.tile == INVALID_TILE)
                    continue;
                bool armed = (ei < m_enemyPerTurnThreat.size() && m_enemyPerTurnThreat[ei] > 0) || e.perTurnThreat > 0;
                for (std::size_t ti = 0; ti < tmplCount && !armed; ++ti)
                {
                    if (ei < m_input.templates[ti].enemyFirstStrikeVsMe.size() &&
                        m_input.templates[ti].enemyFirstStrikeVsMe[ei] > 0.0)
                    {
                        armed = true;
                    }
                }
                if (!armed)
                    continue;
                armedLiveEnemy[ei] = 1;
                liveEnemyCapVec[ei] = static_cast<MilliFunds>(std::llround(
                    (static_cast<double>(e.replacementCost) * e.hp) / UNIFIED_PROD_FULL_HP));
            }
            const std::int32_t screenReachTurns = std::max<std::int32_t>(2, H - 1);
            for (std::size_t ei = 0; ei < enemyCount; ++ei)
            {
                if (armedLiveEnemy[ei] == 0)
                    continue;
                const TilePoint eTile = m_input.enemies[ei].tile;
                dyn.enemyLocalFriendlyCap[ei] = friendlyCapitalReachingTile(spatialFriendlies, eTile, 2);
                dyn.enemyReachableFriendlyCap[ei] = friendlyCapitalReachingTile(spatialFriendlies, eTile, screenReachTurns);
                MilliFunds eLoc = 0;
                for (std::size_t ej = 0; ej < enemyCount; ++ej)
                {
                    if (armedLiveEnemy[ej] == 0)
                        continue;
                    if (ej == ei || enemyAttackTurnsToTile(ej, eTile) <= 2)
                        eLoc += liveEnemyCapVec[ej];
                }
                dyn.enemyLocalEnemyCap[ei] = eLoc;
            }
            dyn.capperDoomEnemyList.clear();
            dyn.capperDoomEnemyMask.clear();
            if (!m_input.friendlyCombatUnits.empty() || !m_input.friendlyPassengers.empty())
            {
                for (std::size_t ei = 0; ei < enemyCount; ++ei)
                {
                    const auto & e = m_input.enemies[ei];
                    if (e.hp > 0.0 && !e.isProjected && !e.canCapture && e.replacementCost > 0 &&
                        dyn.enemyLocalEnemyCap[ei] > dyn.enemyLocalFriendlyCap[ei])
                    {
                        dyn.capperDoomEnemyList.push_back(ei);
                        dyn.capperDoomEnemyMask.set(ei);
                    }
                }
                if (!dyn.capperDoomEnemyList.empty())
                {
                    for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
                    {
                        bool added = false;
                        for (const std::size_t ei : dyn.capperDoomEnemyList)
                        {
                            if (std::ranges::find(dyn.ownCovRelevantEnemiesByWave[wb], ei) ==
                                dyn.ownCovRelevantEnemiesByWave[wb].end())
                            {
                                dyn.ownCovRelevantEnemiesByWave[wb].push_back(ei);
                                added = true;
                            }
                        }
                        if (added)
                            std::ranges::sort(dyn.ownCovRelevantEnemiesByWave[wb]);
                    }
                }
            }
            // Block continuous-land ferry drops onto properties guarded by enemy units or active enemy production sites.
            if (fast.anyTransportTemplate && mapCells > 0 && propCount > 0)
            {
                const std::int32_t landGuardTurns = std::max<std::int32_t>(
                    1, (m_input.capturePointsToCapture + fast.bestOwnCapperRate - 1) /
                           std::max<std::int32_t>(1, fast.bestOwnCapperRate));
                recomputeDynPhasePropLandFerryGuard(
                    spatialFriendlies, armedLiveEnemy, liveEnemyCapVec, landGuardTurns);
            }
            recomputeDynPhaseSiteOverrunAndHold(spatialFriendlies, armedLiveEnemy, liveEnemyCapVec);
    }

    void UnifiedProductionModel::recomputeDynPhasePropLandFerryGuard(
        const std::vector<ProductionFriendlyCombatUnit> & spatialFriendlies,
        const std::vector<std::uint8_t> & armedLiveEnemy,
        const std::vector<MilliFunds> & liveEnemyCapVec,
        std::int32_t landGuardTurns)
    {
        auto & fast = *m_fast;
        FastCache::DynamicSnapshot & dyn = fast.editSnap();
        const std::size_t siteCount = fast.siteCount;
        const std::size_t tmplCount = fast.tmplCount;
        const std::size_t propCount = m_input.properties.size();
        const std::size_t enemyCount = m_input.enemies.size();
        const std::size_t gridCnt = m_input.grids.size();
        const std::size_t mapCells =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        {
                struct EnemySiteGuardUnit
                {
                    int gridId{-1};
                    std::int32_t mp{0};
                    std::int32_t minR{1};
                    std::int32_t maxR{1};
                    bool canMoveAndFire{true};
                    const std::vector<std::int32_t> * sf{nullptr};
                };
                struct EnemySiteGuardReach
                {
                    TilePoint tile{INVALID_TILE};
                    MilliFunds spawnCap{0};
                    std::vector<EnemySiteGuardUnit> units;
                };
                std::vector<EnemySiteGuardReach> enemyGuardSites;
                for (std::size_t esi = 0; esi < siteCount; ++esi)
                {
                    const auto & es = m_input.sites[esi];
                    if (es.owner != OwnerSign::Enemy || es.tile == INVALID_TILE)
                        continue;
                    const MilliFunds esBudget = std::max(es.ownerAvailableFunds, es.ownerIncome);
                    if (esBudget <= 0)
                        continue;
                    EnemySiteGuardReach rec;
                    rec.tile = es.tile;
                    for (const int bti : es.buildableTemplateIndices)
                    {
                        if (bti < 0 || bti >= static_cast<int>(tmplCount))
                            continue;
                        const auto & bt = m_input.templates[static_cast<std::size_t>(bti)];
                        if (!bt.hasWeapons || bt.cost <= 0 || bt.cost > esBudget)
                            continue;
                        rec.spawnCap = std::max(rec.spawnCap, bt.cost);
                        if (bt.gridId < 0 || bt.gridId >= static_cast<int>(gridCnt) || bt.movementPoints <= 0)
                            continue;
                        const auto * sf = getSiteForward(bt.gridId, static_cast<int>(esi));
                        if (sf == nullptr || sf->size() < mapCells)
                            continue;
                        const std::int32_t bMinR = std::max<std::int32_t>(1, bt.minRange);
                        const std::int32_t bMaxR = std::max(bMinR, bt.maxRange);
                        bool merged = false;
                        for (auto & u : rec.units)
                        {
                            if (u.gridId == bt.gridId && u.minR == bMinR && u.maxR == bMaxR &&
                                u.canMoveAndFire == bt.canMoveAndFire)
                            {
                                u.mp = std::max(u.mp, bt.movementPoints);
                                merged = true;
                                break;
                            }
                        }
                        if (!merged)
                            rec.units.push_back({bt.gridId, bt.movementPoints, bMinR, bMaxR, bt.canMoveAndFire, sf});
                    }
                    if (rec.spawnCap > 0)
                        enemyGuardSites.push_back(std::move(rec));
                }
                for (std::size_t pi = 0; pi < propCount; ++pi)
                {
                    const auto & prop = m_input.properties[pi];
                    if (prop.blocked || prop.tile == INVALID_TILE ||
                        pi >= fast.ownSiteCapperWalkFloorBase.size() ||
                        fast.ownSiteCapperWalkFloorBase[pi] >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    {
                        continue;
                    }
                    const TilePoint pTile = prop.tile;
                    if (pTile.x < 0 || pTile.x >= m_input.width || pTile.y < 0 || pTile.y >= m_input.height)
                        continue;
                    MilliFunds enemyGuardCap = 0;
                    for (std::size_t ei = 0; ei < enemyCount; ++ei)
                    {
                        if (armedLiveEnemy[ei] == 0)
                            continue;
                        if (m_input.enemies[ei].tile == pTile ||
                            enemyAttackTurnsToTile(ei, pTile) <= landGuardTurns)
                        {
                            enemyGuardCap += liveEnemyCapVec[ei];
                        }
                    }
                    for (const auto & egs : enemyGuardSites)
                    {
                        bool reaches = (egs.tile == pTile);
                        if (!reaches)
                        {
                            for (const auto & u : egs.units)
                            {
                                const std::int32_t ringMin = u.minR == 1 ? 0 : u.minR;
                                const std::int32_t mt = exactMoveTurnsToRing(
                                    u.gridId, egs.tile, pTile, ringMin, u.maxR, u.mp, nullptr, u.sf);
                                if (mt < UNIFIED_PROD_UNREACHABLE_TURNS &&
                                    (mt + ((!u.canMoveAndFire && mt > 0) ? 1 : 0)) <= landGuardTurns)
                                {
                                    reaches = true;
                                    break;
                                }
                            }
                        }
                        if (reaches)
                            enemyGuardCap += egs.spawnCap;
                    }
                    if (enemyGuardCap > 0 &&
                        friendlyCapitalReachingTile(spatialFriendlies, pTile, landGuardTurns) < enemyGuardCap)
                        dyn.propGuardedLandFerry[pi] = 1;
                }
        }
    }

    void UnifiedProductionModel::recomputeDynPhaseSiteOverrunAndHold(
        const std::vector<ProductionFriendlyCombatUnit> & spatialFriendlies,
        const std::vector<std::uint8_t> & armedLiveEnemy,
        const std::vector<MilliFunds> & liveEnemyCapVec)
    {
        auto & fast = *m_fast;
        FastCache::DynamicSnapshot & dyn = fast.editSnap();
        const std::size_t siteCount = fast.siteCount;
        const std::size_t tmplCount = fast.tmplCount;
        const std::size_t enemyCount = m_input.enemies.size();
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);
        const bool hasSpatialFriendlies = !spatialFriendlies.empty();
        const std::size_t gridCnt = m_input.grids.size();
        const std::size_t mapCells = (m_input.width > 0 && m_input.height > 0)
            ? static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height)
            : 0;
        const auto cellOf = [&](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                   static_cast<std::size_t>(t.x);
        };

            // Own-site multi-turn overrun turn and local overmatch flags.
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                const auto & site = m_input.sites[si];
                if (site.owner != OwnerSign::Ours)
                    continue;
                dyn.siteLocalFriendlyCap[si] = friendlyCapitalReachingTile(
                    spatialFriendlies, site.tile, std::max<std::int32_t>(1, H - 1));
                std::int32_t ovTurn = site.overrunTurn;
                if (mapCells > 0 && site.tile != INVALID_TILE)
                {
                    for (std::int32_t t = 1; t < H; ++t)
                    {
                        MilliFunds eCapT = 0;
                        bool anyOccupy = false;
                        for (std::size_t ei = 0; ei < enemyCount; ++ei)
                        {
                            const auto & e = m_input.enemies[ei];
                            if (e.hp <= 0.0 || e.isProjected || e.tile == INVALID_TILE)
                                continue;
                            const bool isArmed = armedLiveEnemy[ei] != 0;
                            if (isArmed && (e.tile == site.tile || enemyAttackTurnsToTile(ei, site.tile) <= t))
                                eCapT += liveEnemyCapVec[ei];
                            if (!anyOccupy && (e.canCapture || (isArmed && !e.ignoresCollision)))
                            {
                                if (e.tile == site.tile)
                                {
                                    anyOccupy = true;
                                }
                                else if (e.gridId >= 0 && e.gridId < static_cast<int>(gridCnt) && e.movementPoints > 0)
                                {
                                    const auto * ef = getTileForward(e.gridId, e.tile);
                                    const std::int32_t mt = exactMoveTurns(e.gridId, e.tile, cellOf(site.tile), e.movementPoints, ef);
                                    if (mt <= t)
                                        anyOccupy = true;
                                }
                            }
                        }
                        const MilliFunds activeWave0Mass = (t >= 2) ? dyn.siteCompWave0MassCap[si] : 0;
                        if (anyOccupy && eCapT > friendlyCapitalReachingTile(spatialFriendlies, site.tile, t) + activeWave0Mass)
                        {
                            ovTurn = std::min(ovTurn, t);
                            for (std::size_t ei = 0; ei < enemyCount; ++ei)
                            {
                                if (armedLiveEnemy[ei] != 0 &&
                                    (m_input.enemies[ei].tile == site.tile || enemyAttackTurnsToTile(ei, site.tile) <= t))
                                {
                                    dyn.siteOverrunEnemies[si].push_back(ei);
                                }
                            }
                            break;
                        }
                    }
                }
                dyn.siteOverrunTurn[si] = ovTurn;
                bool siteOvermatched = (ovTurn < H);
                for (std::size_t ei = 0; ei < enemyCount && !siteOvermatched; ++ei)
                {
                    if (armedLiveEnemy[ei] == 0 || dyn.enemyLocalEnemyCap[ei] <= dyn.enemyLocalFriendlyCap[ei])
                        continue;
                    for (const int ti : site.buildableTemplateIndices)
                    {
                        if (ti < 0 || ti >= static_cast<int>(tmplCount))
                            continue;
                        const std::size_t flat = (si * tmplCount + static_cast<std::size_t>(ti)) * enemyCount + ei;
                        if (flat < fast.sc->siteToEnemyMoveTurns.size() &&
                            fast.sc->siteToEnemyMoveTurns[flat] < H)
                        {
                            siteOvermatched = true;
                            break;
                        }
                    }
                }
                if (siteOvermatched)
                {
                    dyn.siteHasOvermatchFront[si] = 1;
                    if (dyn.siteFrontComp[si] >= 0)
                        dyn.frontHasOvermatchMask.set(static_cast<std::size_t>(dyn.siteFrontComp[si]));
                }

                const MilliFunds strategicHold = m_input.horizonTurns > 1
                    ? std::max<MilliFunds>(
                          0, ownStrategicCaptureLoss(site.tile, 0, m_input.horizonTurns) -
                              ownStrategicCaptureLoss(site.tile, 1, m_input.horizonTurns))
                    : 0;
                dyn.siteOneTurnHoldValue[si] = site.overrunHoldValue > 0 ? site.overrunHoldValue : strategicHold;
            }
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                if (dyn.siteOverrunTurn[si] >= H || dyn.siteOverrunEnemies[si].empty())
                    continue;
                for (std::size_t wb = 1; wb < PROD_WAVE_BUCKETS; ++wb)
                {
                    bool added = false;
                    for (const std::size_t ei : dyn.siteOverrunEnemies[si])
                    {
                        if (std::ranges::find(dyn.ownCovRelevantEnemiesByWave[wb], ei) ==
                            dyn.ownCovRelevantEnemiesByWave[wb].end())
                        {
                            dyn.ownCovRelevantEnemiesByWave[wb].push_back(ei);
                            added = true;
                        }
                    }
                    if (added)
                        std::ranges::sort(dyn.ownCovRelevantEnemiesByWave[wb]);
                }
            }
    }

    namespace
    {
        template <typename DynSnap>
        void appendWaveRelevantEnemies(
            DynSnap & dyn,
            const std::vector<std::size_t> & enemyIndices)
        {
            if (enemyIndices.empty())
                return;
            for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
            {
                bool added = false;
                for (const std::size_t ei : enemyIndices)
                {
                    if (std::ranges::find(dyn.ownCovRelevantEnemiesByWave[wb], ei) ==
                        dyn.ownCovRelevantEnemiesByWave[wb].end())
                    {
                        dyn.ownCovRelevantEnemiesByWave[wb].push_back(ei);
                        added = true;
                    }
                }
                if (added)
                    std::ranges::sort(dyn.ownCovRelevantEnemiesByWave[wb]);
            }
        }
    } // namespace

    void UnifiedProductionModel::markLandFriendlyCombatReach(
        TilePoint tile, int gridId, std::int32_t mv) const
    {
        auto & fast = *m_fast;
        FastCache::DynamicSnapshot & dyn = fast.editSnap();
        const std::size_t propCount = m_input.properties.size();
        const std::size_t gridCount = m_input.grids.size();
        const std::size_t cells =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);
        if (gridId < 0 || gridId >= static_cast<int>(gridCount) || tile == INVALID_TILE || mv <= 0)
            return;
        const auto * lf = getTileForward(gridId, tile);
        if (lf == nullptr || lf->size() < cells)
            return;
        const std::int32_t maxTurns = std::max<std::int32_t>(1, H - 1);
        for (std::size_t pi = 0; pi < propCount; ++pi)
        {
            if (m_input.properties[pi].blocked ||
                fast.ownSiteCapperWalkFloorBase[pi] < UNIFIED_PROD_UNREACHABLE_TURNS)
            {
                continue;
            }
            const TilePoint pt = m_input.properties[pi].tile;
            const std::size_t pCell =
                static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(m_input.width) +
                static_cast<std::size_t>(pt.x);
            if (pCell < lf->size() && exactMoveTurns(gridId, tile, pCell, mv, lf) <= maxTurns)
                dyn.propHasLiveFriendlyCombatOnLand[pi] = 1;
        }
    }

    void UnifiedProductionModel::recomputeDynPhaseGuardAndCapFloor()
    {
        auto & fast = *m_fast;
        FastCache::DynamicSnapshot & dyn = fast.editSnap();
        const std::size_t siteCount = fast.siteCount;
        const std::size_t tmplCount = fast.tmplCount;
        const std::size_t propCount = m_input.properties.size();
        const std::size_t enemyCount = m_input.enemies.size();
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);

        // 4. Enable transport tables and compute ferry horizon + live transport claims for current claimedTurn.
        dyn.transportTablesReady = true;
        dyn.waitingTransportBySiteCapTmpl.assign(siteCount * tmplCount, {});
        dyn.boughtTransportBySiteCapTmpl.assign(siteCount * tmplCount, {});
        dyn.paidFerryEmbarks.clear();
        dyn.paidFerryDocks.clear();
        dyn.waitingTransportCombatBySiteTmpl.assign(siteCount * tmplCount, {});
        dyn.boughtTransportCombatBySiteTmpl.assign(siteCount * tmplCount, {});
        dyn.boardCombatCovMask.assign(siteCount * tmplCount, {});
        dyn.boardCombatAllCovEnemies.assign(siteCount * tmplCount, {});
        dyn.boardCombatAllStopEnemies.assign(siteCount * tmplCount, {});
        dyn.totalWaitingLiveTransportSlots = 0;
        dyn.totalWaitingLiveCombatTransportSlots = 0;
        dyn.totalLiveIdleCombatTransportCount = 0;
        dyn.propGuardEnemies.assign(propCount, {});
        dyn.propHasLiveFriendlyCombatOnLand.assign(propCount, 0);
        dyn.propHasEnemyProdOnLand.assign(propCount, 0);
        dyn.propIsGuardedFerry.assign(propCount, 0);
        dyn.guardedFerryEnemyList.clear();
        dyn.guardedFerryEnemyMask.clear();
        dyn.propHqGuardEnemies.assign(propCount, {});
        dyn.hqGuardEnemyList.clear();
        dyn.hqGuardEnemyMask.clear();
        dyn.minCapperFerryArrive.assign(propCount, UNIFIED_PROD_UNREACHABLE_TURNS);
        // Identify enemy production sites and armed defenders guarding any HQ-elimination property (land or island).
        if (m_input.width > 0 && m_input.height > 0 && propCount > 0)
        {
            const std::size_t gCnt = m_input.grids.size();
            const std::size_t mapCells =
                static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
            const auto propCellOf = [&](TilePoint t) -> std::size_t {
                return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                       static_cast<std::size_t>(t.x);
            };
            bool anyHqProp = false;
            for (const auto & prop : m_input.properties)
            {
                if (!prop.blocked && prop.hqEliminationValue > 0)
                {
                    anyHqProp = true;
                    break;
                }
            }
            if (anyHqProp)
            {
                for (std::size_t si = 0; si < siteCount; ++si)
                {
                    const auto & es = m_input.sites[si];
                    if (es.owner != OwnerSign::Enemy || es.tile == INVALID_TILE)
                        continue;
                    int landGrid = -1;
                    for (const int bti : es.buildableTemplateIndices)
                    {
                        if (bti < 0 || bti >= static_cast<int>(tmplCount))
                            continue;
                        const auto & bt = m_input.templates[static_cast<std::size_t>(bti)];
                        if (isGroundDomainUnit(bt.unitType, bt.bypassesGroundDefense) &&
                            bt.gridId >= 0 && bt.gridId < static_cast<int>(gCnt))
                        {
                            landGrid = bt.gridId;
                            if (bt.canCapture)
                                break;
                        }
                    }
                    if (landGrid < 0)
                        continue;
                    const auto * sf = getSiteForward(landGrid, static_cast<int>(si));
                    if (sf == nullptr || sf->size() < mapCells)
                        continue;
                    for (std::size_t pi = 0; pi < propCount; ++pi)
                    {
                        const auto & prop = m_input.properties[pi];
                        if (prop.blocked || prop.hqEliminationValue <= 0 || prop.tile == INVALID_TILE)
                            continue;
                        const std::size_t pCell = propCellOf(prop.tile);
                        if (pCell < sf->size() && (*sf)[pCell] < std::numeric_limits<std::int32_t>::max())
                            dyn.propHasEnemyProdOnLand[pi] = 1;
                    }
                }
                bool anyUnprodHq = false;
                for (std::size_t pi = 0; pi < propCount; ++pi)
                {
                    const auto & prop = m_input.properties[pi];
                    if (!prop.blocked && prop.hqEliminationValue > 0 && prop.tile != INVALID_TILE &&
                        dyn.propHasEnemyProdOnLand[pi] == 0)
                    {
                        anyUnprodHq = true;
                        break;
                    }
                }
                if (anyUnprodHq)
                {
                    std::vector<std::uint8_t> hqGuardMark(enemyCount, 0);
                    for (std::size_t ei = 0; ei < enemyCount; ++ei)
                    {
                        const auto & e = m_input.enemies[ei];
                        if (e.hp <= 0.0 || e.isProjected || e.tile == INVALID_TILE || e.replacementCost <= 0)
                            continue;
                        bool armed = (ei < m_enemyPerTurnThreat.size() && m_enemyPerTurnThreat[ei] > 0) || e.perTurnThreat > 0;
                        for (std::size_t ti = 0; ti < tmplCount && !armed; ++ti)
                        {
                            if (ei < m_input.templates[ti].enemyFirstStrikeVsMe.size() &&
                                m_input.templates[ti].enemyFirstStrikeVsMe[ei] > 0.0)
                            {
                                armed = true;
                            }
                        }
                        if (!armed)
                            continue;
                        const bool isLandEnemy = isGroundDomainUnit(e.unitType, e.bypassesGroundScreen) &&
                            e.gridId >= 0 && e.gridId < static_cast<int>(gCnt);
                        const std::vector<std::int32_t> * eFwd = isLandEnemy ? getTileForward(e.gridId, e.tile) : nullptr;
                        for (std::size_t pi = 0; pi < propCount; ++pi)
                        {
                            const auto & prop = m_input.properties[pi];
                            if (prop.blocked || prop.hqEliminationValue <= 0 || prop.tile == INVALID_TILE ||
                                dyn.propHasEnemyProdOnLand[pi] != 0)
                            {
                                continue;
                            }
                            bool guardsHq = (e.tile == prop.tile) || (enemyAttackTurnsToTile(ei, prop.tile) <= 2);
                            if (!guardsHq && eFwd != nullptr && eFwd->size() >= mapCells)
                            {
                                const std::size_t pCell = propCellOf(prop.tile);
                                if (pCell < eFwd->size() && (*eFwd)[pCell] < std::numeric_limits<std::int32_t>::max())
                                    guardsHq = true;
                            }
                            if (guardsHq)
                            {
                                dyn.propHqGuardEnemies[pi].push_back(ei);
                                hqGuardMark[ei] = 1;
                            }
                        }
                    }
                    for (std::size_t ei = 0; ei < enemyCount; ++ei)
                    {
                        if (hqGuardMark[ei] == 0)
                            continue;
                        dyn.hqGuardEnemyList.push_back(ei);
                        dyn.hqGuardEnemyMask.set(ei);
                    }
                    appendWaveRelevantEnemies(dyn, dyn.hqGuardEnemyList);
                }
            }
        }
        for (auto & tsd : dyn.transportBySiteTmpl)
        {
            tsd.liveCombatTransportCount = 0;
            tsd.liveCombatTransportSlots = 0;
            tsd.liveCombatLegs.clear();
            tsd.factoryCombatLegs.clear();
            tsd.combatCovEnemies.clear();
            tsd.relevantClaimProps.clear();
            tsd.combatCovMask.clear();
        }
        if (fast.anyTransportTemplate && m_input.width > 0 && m_input.height > 0)
        {
            const std::size_t gridCount = m_input.grids.size();
            const std::size_t cells =
                static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
            const auto cellIdxOf = [&](TilePoint t) -> std::size_t {
                return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                       static_cast<std::size_t>(t.x);
            };
            const auto canCarryTemplate = [&](const ProductionUnitTemplate & trTmpl, int candTi) -> bool {
                if (!trTmpl.hasExplicitTransportList && trTmpl.transportableTemplateIndices.empty())
                {
                    if (candTi < 0 || candTi >= static_cast<int>(tmplCount))
                        return false;
                    const auto & cand = m_input.templates[static_cast<std::size_t>(candTi)];
                    return isGroundDomainUnit(cand.unitType, cand.bypassesGroundDefense);
                }
                return std::ranges::find(trTmpl.transportableTemplateIndices, candTi) !=
                       trTmpl.transportableTemplateIndices.end();
            };

            // 4a. Guarded outer-island properties (only when ferry-only properties exist; zero work on pure land maps).
            bool anyFerryProp = false;
            for (std::size_t pi = 0; pi < propCount; ++pi)
            {
                if (!m_input.properties[pi].blocked &&
                    pi < fast.ownSiteCapperWalkFloorBase.size() &&
                    fast.ownSiteCapperWalkFloorBase[pi] >= UNIFIED_PROD_UNREACHABLE_TURNS)
                {
                    anyFerryProp = true;
                    break;
                }
            }
            if (anyFerryProp && enemyCount > 0)
            {
                std::vector<std::uint8_t> enemyHasWeapon(enemyCount, 0);
                for (std::size_t ei = 0; ei < enemyCount; ++ei)
                {
                    const auto & e = m_input.enemies[ei];
                    if (e.hp <= 0.0 || e.isProjected || e.tile == INVALID_TILE || e.replacementCost <= 0)
                        continue;
                    bool armed = (ei < m_enemyPerTurnThreat.size() && m_enemyPerTurnThreat[ei] > 0) || e.perTurnThreat > 0;
                    if (!armed)
                    {
                        for (std::size_t ti = 0; ti < tmplCount && !armed; ++ti)
                        {
                            if (ei < m_input.templates[ti].enemyFirstStrikeVsMe.size() &&
                                m_input.templates[ti].enemyFirstStrikeVsMe[ei] > 0.0)
                            {
                                armed = true;
                            }
                        }
                    }
                    enemyHasWeapon[ei] = armed ? 1 : 0;
                }
                if (!m_input.friendlyCombatUnits.empty())
                {
                    for (const auto & fu : m_input.friendlyCombatUnits)
                    {
                        if (fu.canCapture || fu.liveCapital <= 0 ||
                            !isGroundDomainUnit(fu.unitType, fu.bypassesGroundDefense))
                        {
                            continue;
                        }
                        markLandFriendlyCombatReach(fu.tile, fu.gridId, fu.movementPoints);
                    }
                }
                else
                {
                    for (const auto & lp : m_input.friendlyPassengers)
                    {
                        if (!lp.hasWeapons || lp.canCapture || lp.liveCapital <= 0)
                            continue;
                        markLandFriendlyCombatReach(lp.tile, lp.gridId, lp.movementPoints);
                    }
                }
                std::vector<std::uint8_t> guardMark(enemyCount, 0);
                for (std::size_t pi = 0; pi < propCount; ++pi)
                {
                    if (m_input.properties[pi].blocked ||
                        fast.ownSiteCapperWalkFloorBase[pi] < UNIFIED_PROD_UNREACHABLE_TURNS ||
                        dyn.propHasLiveFriendlyCombatOnLand[pi] != 0)
                    {
                        continue;
                    }
                    const TilePoint pTile = m_input.properties[pi].tile;
                    for (std::size_t ei = 0; ei < enemyCount; ++ei)
                    {
                        if (enemyHasWeapon[ei] == 0)
                            continue;
                        if (m_input.enemies[ei].tile == pTile || enemyAttackTurnsToTile(ei, pTile) <= 1)
                        {
                            dyn.propGuardEnemies[pi].push_back(ei);
                            guardMark[ei] = 1;
                        }
                    }
                    if (!dyn.propGuardEnemies[pi].empty())
                        dyn.propIsGuardedFerry[pi] = 1;
                }
                // One non-OHKO guard cannot hold >= 2 island cities against a multi-capper transport when no air/ferry combat counter exists.
                bool anyAntiGuardClear = false;
                std::int32_t maxCapperLoad = 0;
                int cheapCapperTi = -1;
                MilliFunds minCapperCost = std::numeric_limits<MilliFunds>::max();
                for (std::size_t ti = 0; ti < tmplCount; ++ti)
                {
                    const auto & t = m_input.templates[ti];
                    if (t.hasWeapons && isAirUnitType(t.unitType, t.bypassesGroundDefense))
                        anyAntiGuardClear = true;
                    if (t.canCapture && t.captureRate > 0 && t.cost > 0 && t.cost < minCapperCost)
                    {
                        minCapperCost = t.cost;
                        cheapCapperTi = static_cast<int>(ti);
                    }
                    if (!t.isTransporter || t.loadingPlace <= 0)
                        continue;
                    bool carriesCapper = false;
                    for (std::size_t cti = 0; cti < tmplCount; ++cti)
                    {
                        if (!canCarryTemplate(t, static_cast<int>(cti)))
                            continue;
                        const auto & ct = m_input.templates[cti];
                        if (ct.hasWeapons && !ct.canCapture)
                            anyAntiGuardClear = true;
                        if (ct.canCapture && ct.captureRate > 0)
                            carriesCapper = true;
                    }
                    if (carriesCapper && t.loadingPlace > maxCapperLoad)
                        maxCapperLoad = t.loadingPlace;
                }
                if (!anyAntiGuardClear && maxCapperLoad >= 2 && cheapCapperTi >= 0)
                {
                    const auto & capTmpl = m_input.templates[static_cast<std::size_t>(cheapCapperTi)];
                    std::vector<std::vector<std::tuple<std::int32_t, std::int32_t, std::size_t>>> bySingleGuard(enemyCount);
                    for (std::size_t pi = 0; pi < propCount; ++pi)
                    {
                        if (dyn.propIsGuardedFerry[pi] != 0 && dyn.propGuardEnemies[pi].size() == 1)
                        {
                            const std::size_t gEi = dyn.propGuardEnemies[pi][0];
                            const std::int32_t atkT = enemyAttackTurnsToTile(gEi, m_input.properties[pi].tile);
                            const std::int32_t dist = manhattanDistance(m_input.enemies[gEi].tile, m_input.properties[pi].tile);
                            bySingleGuard[gEi].emplace_back(atkT, dist, pi);
                        }
                    }
                    for (std::size_t gEi = 0; gEi < enemyCount; ++gEi)
                    {
                        if (bySingleGuard[gEi].size() < 2)
                            continue;
                        const double rawHit = gEi < capTmpl.enemyFirstStrikeVsMe.size() ? capTmpl.enemyFirstStrikeVsMe[gEi] : 0.0;
                        const double scaledHit = (rawHit * (m_input.enemies[gEi].hp / UNIFIED_PROD_FULL_HP));
                        if (scaledHit >= UNIFIED_PROD_PERCENT_SCALE)
                            continue;
                        std::ranges::sort(bySingleGuard[gEi]);
                        for (std::size_t k = 1; k < bySingleGuard[gEi].size(); ++k)
                        {
                            const std::size_t pi = std::get<2>(bySingleGuard[gEi][k]);
                            dyn.propGuardEnemies[pi].clear();
                            dyn.propIsGuardedFerry[pi] = 0;
                        }
                    }
                    std::ranges::fill(guardMark, 0);
                    for (std::size_t pi = 0; pi < propCount; ++pi)
                        for (const std::size_t gEi : dyn.propGuardEnemies[pi])
                            guardMark[gEi] = 1;
                }
                for (std::size_t ei = 0; ei < enemyCount; ++ei)
                {
                    if (guardMark[ei] == 0)
                        continue;
                    dyn.guardedFerryEnemyList.push_back(ei);
                    dyn.guardedFerryEnemyMask.set(ei);
                }
                // Guarded-ferry enemies gate island transport value, so memo/LP keys must track their coverage.
                appendWaveRelevantEnemies(dyn, dyn.guardedFerryEnemyList);
            }
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                if (m_input.sites[si].owner != OwnerSign::Ours)
                    continue;
                for (const int tiInt : m_input.sites[si].buildableTemplateIndices)
                {
                    if (tiInt < 0 || tiInt >= static_cast<int>(tmplCount))
                        continue;
                    const auto & tsd = dyn.transportBySiteTmpl[si * tmplCount + static_cast<std::size_t>(tiInt)];
                    for (const auto & leg : tsd.capperLegs)
                    {
                        const std::size_t pi = static_cast<std::size_t>(leg.propIdx);
                        if (pi < propCount && leg.arriveTurns < dyn.minCapperFerryArrive[pi])
                            dyn.minCapperFerryArrive[pi] = leg.arriveTurns;
                    }
                }
            }

        }
    }

    const std::vector<std::vector<std::int32_t>> * UnifiedProductionModel::getCombatEnemyRevTurns(
        CombatFerryCtx & ctx, int gId, std::int32_t minR, std::int32_t maxR, std::int32_t mp) const
    {
        const std::size_t gridCount = m_input.grids.size();
        const std::size_t enemyCount = m_input.enemies.size();
        if (gId < 0 || gId >= static_cast<int>(gridCount) || mp <= 0)
            return nullptr;
        const std::tuple<int, std::int32_t, std::int32_t, std::int32_t> key{gId, minR, maxR, mp};
        auto it = ctx.combatEnemyRevCache.find(key);
        if (it == ctx.combatEnemyRevCache.end())
        {
            std::vector<std::vector<std::int32_t>> table(enemyCount);
            for (const std::size_t ei : ctx.liveCombatEnemies)
            {
                const std::array<TilePoint, 1> pt{m_input.enemies[ei].tile};
                table[ei] = buildReverseTurnSteppedTurns(gId, pt, minR, maxR, mp);
            }
            it = ctx.combatEnemyRevCache.emplace(key, std::move(table)).first;
        }
        return &it->second;
    }

    const std::vector<std::vector<UnifiedProductionModel::CombatDropOption>> *
    UnifiedProductionModel::getCombatTransportDrops(
        CombatFerryCtx & ctx, std::size_t trTi, int cGridId, std::int32_t minR,
        std::int32_t maxR, std::int32_t cMove, bool cCanMoveAndFire) const
    {
        const std::size_t gridCount = m_input.grids.size();
        const std::size_t enemyCount = m_input.enemies.size();
        const std::size_t cells =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        const auto cellIdxOf = [&](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                   static_cast<std::size_t>(t.x);
        };
        if (cGridId < 0 || cGridId >= static_cast<int>(gridCount))
            return nullptr;
        const std::int32_t effCMove = std::max<std::int32_t>(1, cMove);
        const std::tuple<std::size_t, int, std::int32_t, std::int32_t, std::int32_t, bool> dKey{
            trTi, cGridId, minR, maxR, effCMove, cCanMoveAndFire};
        auto it = ctx.dropsByTrAndCombat.find(dKey);
        if (it != ctx.dropsByTrAndCombat.end())
            return &it->second;
        const auto * revTablePtr = getCombatEnemyRevTurns(ctx, cGridId, minR, maxR, effCMove);
        if (revTablePtr == nullptr)
            return nullptr;
        const auto & revTable = *revTablePtr;
        const auto & trTmpl = m_input.templates[trTi];
        const auto & trGrid = m_input.grids[static_cast<std::size_t>(trTmpl.gridId)];
        const auto & cGrid = m_input.grids[static_cast<std::size_t>(cGridId)];
        const std::int32_t trMove = std::max<std::int32_t>(1, trTmpl.movementPoints);
        std::vector<std::vector<CombatDropOption>> drops(enemyCount);
        for (int y = 0; y < m_input.height; ++y)
        {
            for (int x = 0; x < m_input.width; ++x)
            {
                const TilePoint d{x, y};
                if (!tileEnterable(trGrid, d) || !tileEnterable(cGrid, d))
                    continue;
                const std::size_t dIdx = cellIdxOf(d);
                if (!trTmpl.canUnloadAtCell.empty() &&
                    (dIdx >= trTmpl.canUnloadAtCell.size() || trTmpl.canUnloadAtCell[dIdx] == 0))
                {
                    continue;
                }
                std::array<TilePoint, ENTRY_DIRECTION_COUNT> validUTiles{};
                std::array<std::size_t, ENTRY_DIRECTION_COUNT> validUIdx{};
                int validCount = 0;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector st = entryStep(dir);
                    const TilePoint u{x + st.dx, y + st.dy};
                    if (u.x >= 0 && u.x < m_input.width && u.y >= 0 && u.y < m_input.height &&
                        tileEnterable(cGrid, u))
                    {
                        validUTiles[static_cast<std::size_t>(validCount)] = u;
                        validUIdx[static_cast<std::size_t>(validCount)] = cellIdxOf(u);
                        ++validCount;
                    }
                }
                if (validCount == 0)
                    continue;
                for (const std::size_t ei : ctx.liveCombatEnemies)
                {
                    const auto & rev = revTable[ei];
                    std::int32_t bestT = UNIFIED_PROD_UNREACHABLE_TURNS;
                    TilePoint bestU = INVALID_TILE;
                    for (int k = 0; k < validCount; ++k)
                    {
                        const std::size_t uIdx = validUIdx[static_cast<std::size_t>(k)];
                        if (uIdx < rev.size() && rev[uIdx] < bestT)
                        {
                            bestT = rev[uIdx];
                            bestU = validUTiles[static_cast<std::size_t>(k)];
                        }
                    }
                    if (bestT < UNIFIED_PROD_UNREACHABLE_TURNS)
                        drops[ei].push_back({d, bestU, bestT});
                }
            }
        }
        const auto walkTurnsWave1 = [&](std::int32_t mt) noexcept -> std::int32_t {
            if (cCanMoveAndFire)
                return std::max<std::int32_t>(0, mt - 1);
            return mt == 0 ? 0 : (mt + 1);
        };
        const auto walkTurnsBoard = [&](std::int32_t mt) noexcept -> std::int32_t {
            if (cCanMoveAndFire)
                return std::max<std::int32_t>(0, mt - 1);
            return mt;
        };
        std::map<std::size_t, std::vector<std::int32_t>> trRevByDropCell;
        for (const std::size_t ei : ctx.liveCombatEnemies)
        {
            auto & list = drops[ei];
            if (list.size() <= 1)
                continue;
            std::ranges::sort(list, [](const CombatDropOption & a, const CombatDropOption & b) {
                return std::tuple{a.walkTurns, a.dropTile.x, a.dropTile.y} <
                       std::tuple{b.walkTurns, b.dropTile.x, b.dropTile.y};
            });
            std::vector<std::uint8_t> dom(list.size(), 0);
            std::vector<CombatDropOption> kept;
            kept.reserve(list.size());
            for (std::size_t i = 0; i < list.size(); ++i)
            {
                if (dom[i] != 0)
                    continue;
                kept.push_back(list[i]);
                const std::int32_t wt1I = walkTurnsWave1(list[i].walkTurns);
                const std::int32_t wtBI = walkTurnsBoard(list[i].walkTurns);
                bool anyHigher = false;
                for (std::size_t j = i + 1; j < list.size(); ++j)
                {
                    if (dom[j] == 0 && walkTurnsWave1(list[j].walkTurns) > wt1I &&
                        walkTurnsBoard(list[j].walkTurns) > wtBI)
                    {
                        anyHigher = true;
                        break;
                    }
                }
                if (!anyHigher)
                    continue;
                const std::size_t iCell = cellIdxOf(list[i].dropTile);
                auto revIt = trRevByDropCell.find(iCell);
                if (revIt == trRevByDropCell.end())
                {
                    const std::array<TilePoint, 1> pt{list[i].dropTile};
                    revIt = trRevByDropCell.emplace(
                        iCell, buildReverseTurnSteppedTurns(trTmpl.gridId, pt, 0, 0, trMove)).first;
                }
                const auto & d1Rev = revIt->second;
                if (d1Rev.size() < cells)
                    continue;
                for (std::size_t j = i + 1; j < list.size(); ++j)
                {
                    if (dom[j] != 0)
                        continue;
                    const std::int32_t wt1J = walkTurnsWave1(list[j].walkTurns);
                    const std::int32_t wtBJ = walkTurnsBoard(list[j].walkTurns);
                    if (wt1J <= wt1I || wtBJ <= wtBI)
                        continue;
                    const std::int32_t sailDelta = d1Rev[cellIdxOf(list[j].dropTile)];
                    if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    if (wt1I + sailDelta <= wt1J && wtBI + sailDelta <= wtBJ)
                        dom[j] = 1;
                }
            }
            list = std::move(kept);
        }
        it = ctx.dropsByTrAndCombat.emplace(dKey, std::move(drops)).first;
        return &it->second;
    }

    bool UnifiedProductionModel::destHasFriendlyCombatScreen(
        const ProductionUnitTemplate & cTmpl, TilePoint uTile) const
    {
        if (cTmpl.canMoveAndFire || uTile == INVALID_TILE)
            return false;
        const std::size_t gridCount = m_input.grids.size();
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);
        const std::size_t uCell =
            static_cast<std::size_t>(uTile.y) * static_cast<std::size_t>(m_input.width) +
            static_cast<std::size_t>(uTile.x);
        const auto screenReaches = [&](TilePoint tile, int gridId, std::int32_t mv) -> bool {
            if (gridId < 0 || gridId >= static_cast<int>(gridCount) || tile == INVALID_TILE || mv <= 0)
                return false;
            const auto * lf = getTileForward(gridId, tile);
            const std::int32_t maxTurns = std::max<std::int32_t>(1, H - 1);
            return lf != nullptr && uCell < lf->size() &&
                   exactMoveTurns(gridId, tile, uCell, mv, lf) <= maxTurns;
        };
        if (!m_input.friendlyCombatUnits.empty())
        {
            for (const auto & fu : m_input.friendlyCombatUnits)
            {
                if (fu.canCapture || fu.liveCapital <= 0 ||
                    !isGroundDomainUnit(fu.unitType, fu.bypassesGroundDefense))
                {
                    continue;
                }
                if (screenReaches(fu.tile, fu.gridId, fu.movementPoints))
                    return true;
            }
        }
        else
        {
            for (const auto & lp : m_input.friendlyPassengers)
            {
                if (!lp.hasWeapons || lp.canCapture || lp.liveCapital <= 0)
                    continue;
                if (screenReaches(lp.tile, lp.gridId, lp.movementPoints))
                    return true;
            }
        }
        return false;
    }

    void UnifiedProductionModel::upsertWaitingCombatTransportLeg(
        std::size_t stKey, int cti, std::size_t ei, std::int32_t boardMoveTurns,
        TilePoint unloadTile, TilePoint bestFireSq, bool indirectNeedsSetup,
        int sourceSiteIdx, bool boughtTable)
    {
        auto & dyn = m_fast->editSnap();
        auto & dstTable = boughtTable
            ? dyn.boughtTransportCombatBySiteTmpl
            : dyn.waitingTransportCombatBySiteTmpl;
        const auto & cTmpl = m_input.templates[static_cast<std::size_t>(cti)];
        const auto & enemy = m_input.enemies[ei];
        auto & list = dstTable[stKey];
        for (auto & existing : list)
        {
            if (existing.enemyIdx == ei && existing.sourceSiteIdx == sourceSiteIdx)
            {
                if (boardMoveTurns < existing.boardMoveTurns ||
                    (boardMoveTurns == existing.boardMoveTurns && !indirectNeedsSetup && existing.indirectNeedsSetup))
                {
                    existing.boardMoveTurns = boardMoveTurns;
                    existing.unloadTile = unloadTile;
                    existing.bestFireSq = bestFireSq;
                    existing.indirectNeedsSetup = indirectNeedsSetup;
                    existing.firstTargetIndirectRetaliates = !cTmpl.canMoveAndFire && enemy.canMoveAndFire &&
                        bestFireSq != INVALID_TILE &&
                        (enemyAttackTurnsToTile(ei, bestFireSq) - enemy.spawnDelayTurns) <= 1;
                    existing.destHasFriendlyScreen = destHasFriendlyCombatScreen(cTmpl, unloadTile);
                }
                return;
            }
        }
        const double baseDmg = ei < cTmpl.baseDamageVsEnemy.size()
            ? cTmpl.baseDamageVsEnemy[ei] : UNIFIED_PROD_UNCOMPUTED_DAMAGE;
        if (baseDmg <= 0.0)
            return;
        const double retDmg = ei < cTmpl.returnDamageFromEnemy.size() ? cTmpl.returnDamageFromEnemy[ei] : 0.0;
        const double eStrike = (ei < cTmpl.enemyFirstStrikeVsMe.size() && enemyCanStrikeTemplate(cTmpl, ei, enemy))
            ? cTmpl.enemyFirstStrikeVsMe[ei] : 0.0;
        const double counterDmg = ei < cTmpl.counterDamageWhenStruck.size() ? cTmpl.counterDamageWhenStruck[ei] : 0.0;
        const bool openFieldMobile = !cTmpl.canMoveAndFire && enemy.movementPoints > 0 &&
            enemy.directAttackSlots > 1;
        const bool fasterFleeingEnemy = enemy.movementPoints > cTmpl.movementPoints && retDmg <= 0.0;
        const bool firstTargetIndirectRetaliates = !cTmpl.canMoveAndFire && enemy.canMoveAndFire &&
            bestFireSq != INVALID_TILE &&
            (enemyAttackTurnsToTile(ei, bestFireSq) - enemy.spawnDelayTurns) <= 1;
        const bool destHasFriendlyScreen = destHasFriendlyCombatScreen(cTmpl, unloadTile);
        list.push_back(FastCache::WaitingTransportCombatLeg{
            ei, boardMoveTurns, unloadTile, bestFireSq, baseDmg, retDmg, eStrike, counterDmg,
            openFieldMobile, fasterFleeingEnemy, indirectNeedsSetup,
            firstTargetIndirectRetaliates, destHasFriendlyScreen, sourceSiteIdx});
    }

    void UnifiedProductionModel::recomputeDynPhaseOverrunIslandEvac(CombatFerryCtx & ctx) const
    {
        const std::size_t tmplCount = m_fast->tmplCount;
        const std::size_t enemyCount = m_input.enemies.size();
        const std::size_t gridCount = m_input.grids.size();
        const std::size_t cells =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);
        const auto cellIdxOf = [&](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                   static_cast<std::size_t>(t.x);
        };
        ctx.livePassengerHasFerry.assign(m_input.friendlyPassengers.size(), 0);
        // Detect live passengers stranded on a locally overrun island and compute earliest doom turn.
        ctx.livePassengerOnOverrunIsland.assign(m_input.friendlyPassengers.size(), 0);
        ctx.livePassengerDoomTurn.assign(
            m_input.friendlyPassengers.size(), UNIFIED_PROD_UNREACHABLE_TURNS);
                    for (std::size_t li = 0; li < m_input.friendlyPassengers.size(); ++li)
                    {
                        const auto & lp = m_input.friendlyPassengers[li];
                        if ((!lp.hasWeapons && !lp.canCapture) || lp.liveCapital <= 0 ||
                            lp.gridId < 0 || lp.gridId >= static_cast<int>(gridCount) || lp.tile == INVALID_TILE)
                        {
                            continue;
                        }
                        const auto * pFwdPtr = getTileForward(lp.gridId, lp.tile);
                        if (pFwdPtr == nullptr || pFwdPtr->size() < cells)
                            continue;
                        const std::int32_t lpHorizonTurns = std::max<std::int32_t>(1, H - 1);
                        MilliFunds islandFriendlyCap = 0;
                        if (!m_input.friendlyCombatUnits.empty())
                        {
                            for (const auto & fu : m_input.friendlyCombatUnits)
                            {
                                if (fu.canCapture || fu.liveCapital <= 0 || fu.tile == INVALID_TILE)
                                    continue;
                                const std::size_t fc = cellIdxOf(fu.tile);
                                const std::int32_t moveT = fc < pFwdPtr->size()
                                    ? exactMoveTurns(lp.gridId, lp.tile, fc, lp.movementPoints, pFwdPtr)
                                    : UNIFIED_PROD_UNREACHABLE_TURNS;
                                if (moveT <= lpHorizonTurns || friendlyUnitAttackTurnsToTile(fu, lp.tile) <= 2)
                                {
                                    islandFriendlyCap += fu.liveCapital;
                                }
                            }
                        }
                        else
                        {
                            for (const auto & fp : m_input.friendlyPassengers)
                            {
                                if (!fp.hasWeapons || fp.canCapture || fp.liveCapital <= 0 || fp.tile == INVALID_TILE)
                                    continue;
                                const std::size_t fc = cellIdxOf(fp.tile);
                                if (fc < pFwdPtr->size() &&
                                    exactMoveTurns(lp.gridId, lp.tile, fc, lp.movementPoints, pFwdPtr) <= lpHorizonTurns)
                                {
                                    islandFriendlyCap += fp.liveCapital;
                                }
                            }
                        }
                        struct IslandEnemyAttacker
                        {
                            std::int32_t arriveT{UNIFIED_PROD_UNREACHABLE_TURNS};
                            MilliFunds liveCap{0};
                            double hitHpPerTurn{0.0};
                            bool isDirect{true};
                        };
                        std::vector<IslandEnemyAttacker> islandAttackers;
                        MilliFunds islandEnemyCap = 0;
                        const bool hasLpTmpl = lp.templateIndex >= 0 && lp.templateIndex < static_cast<int>(tmplCount);
                        const double lpHp = hasLpTmpl && m_input.templates[static_cast<std::size_t>(lp.templateIndex)].cost > 0
                            ? std::clamp(
                                  UNIFIED_PROD_FULL_HP * static_cast<double>(lp.liveCapital) /
                                      static_cast<double>(m_input.templates[static_cast<std::size_t>(lp.templateIndex)].cost),
                                  1.0, UNIFIED_PROD_FULL_HP)
                            : UNIFIED_PROD_FULL_HP;
                        for (std::size_t ei = 0; ei < enemyCount; ++ei)
                        {
                            const auto & e = m_input.enemies[ei];
                            if (e.hp <= 0.0 || e.isProjected || e.replacementCost <= 0 || e.tile == INVALID_TILE)
                                continue;
                            const std::size_t ec = cellIdxOf(e.tile);
                            const std::int32_t tStrike = std::max<std::int32_t>(1, enemyAttackTurnsToTile(ei, lp.tile));
                            const std::int32_t eMoveT = ec < pFwdPtr->size()
                                ? exactMoveTurns(lp.gridId, lp.tile, ec, lp.movementPoints, pFwdPtr)
                                : UNIFIED_PROD_UNREACHABLE_TURNS;
                            if (eMoveT <= lpHorizonTurns || tStrike <= 2)
                            {
                                const MilliFunds eCap = static_cast<MilliFunds>(std::llround(
                                    (static_cast<double>(e.replacementCost) * e.hp) / UNIFIED_PROD_FULL_HP));
                                islandEnemyCap += eCap;
                                if (tStrike < H)
                                {
                                    double rawStrike = UNIFIED_PROD_PERCENT_SCALE;
                                    if (hasLpTmpl)
                                    {
                                        const auto & lpTmpl = m_input.templates[static_cast<std::size_t>(lp.templateIndex)];
                                        rawStrike = (ei < lpTmpl.enemyFirstStrikeVsMe.size() &&
                                                     enemyCanStrikeTemplate(lpTmpl, ei, e))
                                            ? lpTmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                                    }
                                    const double hitHp = std::min(
                                        UNIFIED_PROD_FULL_HP,
                                        (rawStrike * (e.hp / UNIFIED_PROD_FULL_HP)) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                                    if (hitHp > 0.0)
                                        islandAttackers.push_back({tStrike, eCap, hitHp, e.minRange <= 1});
                                }
                            }
                        }
                        if (islandEnemyCap > islandFriendlyCap)
                        {
                            ctx.livePassengerOnOverrunIsland[li] = 1;
                            std::ranges::sort(islandAttackers, [](const IslandEnemyAttacker & a, const IslandEnemyAttacker & b) {
                                return a.hitHpPerTurn > b.hitHpPerTurn;
                            });
                            for (std::int32_t t = 1; t < H; ++t)
                            {
                                MilliFunds eCapByT = 0;
                                for (const auto & ia : islandAttackers)
                                {
                                    if (ia.arriveT <= t)
                                        eCapByT += ia.liveCap;
                                }
                                if (eCapByT <= islandFriendlyCap)
                                    continue;
                                const MilliFunds surplusCap = eCapByT - islandFriendlyCap;
                                MilliFunds spentSurplus = 0;
                                double cumHitHp = 0.0;
                                std::int32_t directUsed = 0;
                                const std::int32_t directSlotBudget = UNIFIED_PROD_OPEN_ADJACENT_SLOTS * t;
                                for (const auto & ia : islandAttackers)
                                {
                                    if (ia.arriveT > t || spentSurplus >= surplusCap)
                                        continue;
                                    const std::int32_t activeTurns = t - ia.arriveT + 1;
                                    if (ia.isDirect)
                                    {
                                        if (directUsed >= directSlotBudget)
                                            continue;
                                        directUsed += activeTurns;
                                    }
                                    cumHitHp += ia.hitHpPerTurn * static_cast<double>(activeTurns);
                                    spentSurplus += ia.liveCap;
                                    if (cumHitHp >= lpHp)
                                        break;
                                }
                                if (cumHitHp >= lpHp)
                                {
                                    ctx.livePassengerDoomTurn[li] = t;
                                    break;
                                }
                            }
                        }
                    }
    }

    void UnifiedProductionModel::recomputeDynPhaseCombatFerrySiteTmpl(CombatFerryCtx & ctx)
    {
        auto & fast = *m_fast;
        const std::size_t siteCount = fast.siteCount;
        const std::size_t tmplCount = fast.tmplCount;
        const std::size_t gridCount = m_input.grids.size();
        const std::size_t cells =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        for (std::size_t ti = 0; ti < tmplCount; ++ti)
        {
            if (fast.tmplCarriesCombat[ti] == 0)
                continue;
            const auto & trTmpl = m_input.templates[ti];
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                const auto & site = m_input.sites[si];
                if (std::ranges::find(site.buildableTemplateIndices, static_cast<int>(ti)) ==
                    site.buildableTemplateIndices.end())
                {
                    continue;
                }
                const auto * trFromSitePtr = getSiteForward(trTmpl.gridId, static_cast<int>(si));
                if (trFromSitePtr == nullptr || trFromSitePtr->size() < cells)
                    continue;
                populateSiteTmplLiveCombatFerryLegs(ctx, ti, si, *trFromSitePtr);
                populateSiteTmplFactoryCombatFerryLegs(ctx, ti, si, *trFromSitePtr);
            }
        }
    }

    void UnifiedProductionModel::populateSiteTmplLiveCombatFerryLegs(
        CombatFerryCtx & ctx, std::size_t ti, std::size_t si,
        const std::vector<std::int32_t> & trFromSite)
    {
        auto & fast = *m_fast;
        FastCache::DynamicSnapshot & dyn = fast.editSnap();
        const std::size_t siteCount = fast.siteCount;
        const std::size_t tmplCount = fast.tmplCount;
        const std::size_t gridCount = m_input.grids.size();
        const std::size_t cells =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);
        const auto cellIdxOf = [&](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                   static_cast<std::size_t>(t.x);
        };
        const auto & trTmpl = m_input.templates[ti];
        const auto & trGrid = m_input.grids[static_cast<std::size_t>(trTmpl.gridId)];
        const auto canLoadCell = [&](TilePoint t) -> bool {
            if (!tileEnterable(trGrid, t))
                return false;
            const std::size_t idx = cellIdxOf(t);
            return trTmpl.canLoadAtCell.empty() ||
                   (idx < trTmpl.canLoadAtCell.size() && trTmpl.canLoadAtCell[idx] != 0);
        };
        auto & tsd = dyn.transportBySiteTmpl[si * tmplCount + ti];
        tsd.liveCombatTransportCount = ctx.totalLiveCombatTransportCount;
        tsd.liveCombatTransportSlots = ctx.totalLiveCombatTransportSlots;

        // 1) Live compatible combat passengers (plus overrun-island evacuation legs for combat/cappers).
        for (std::size_t li = 0; li < m_input.friendlyPassengers.size(); ++li)
        {
            const auto & lp = m_input.friendlyPassengers[li];
            const bool isOverrunEvac = ctx.livePassengerOnOverrunIsland[li] != 0;
            if ((!isOverrunEvac && (lp.canCapture || !lp.hasWeapons)) || lp.liveCapital <= 0 ||
                lp.templateIndex < 0 || lp.templateIndex >= static_cast<int>(tmplCount) ||
                lp.gridId < 0 || lp.gridId >= static_cast<int>(gridCount) ||
                lp.movementPoints <= 0 || lp.tile == INVALID_TILE ||
                !canTransportCarryTemplate(trTmpl, lp.templateIndex))
            {
                continue;
            }
                                const auto & pTmpl = m_input.templates[static_cast<std::size_t>(lp.templateIndex)];
                                if ((!isOverrunEvac && !pTmpl.hasWeapons) || pTmpl.cost <= 0)
                                    continue;
                                const auto * pFwdPtr = getTileForward(lp.gridId, lp.tile);
                                if (pFwdPtr == nullptr || pFwdPtr->size() < cells)
                                    continue;
                                const auto & pFwd = *pFwdPtr;
                                const auto & pGrid = m_input.grids[static_cast<std::size_t>(lp.gridId)];
                                struct LiveEmbark
                                {
                                    TilePoint tile{INVALID_TILE};
                                    std::int32_t meetT{UNIFIED_PROD_UNREACHABLE_TURNS};
                                };
                                std::vector<LiveEmbark> embarks;
                                for (int y = 0; y < m_input.height; ++y)
                                {
                                    for (int x = 0; x < m_input.width; ++x)
                                    {
                                        const TilePoint e{x, y};
                                        if (!canLoadCell(e) || !tileEnterable(pGrid, e))
                                            continue;
                                        const std::size_t eIdx = cellIdxOf(e);
                                        const std::int32_t tTr = exactMoveTurns(
                                            trTmpl.gridId, m_input.sites[si].tile, eIdx, trTmpl.movementPoints, &trFromSite);
                                        const std::int32_t tP = exactMoveTurns(
                                            lp.gridId, lp.tile, eIdx, lp.movementPoints, &pFwd);
                                        if (tTr >= UNIFIED_PROD_UNREACHABLE_TURNS || tP >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                        {
                                            continue;
                                        }
                                        embarks.push_back({e, std::max(tTr, tP)});
                                    }
                                }
                                if (embarks.empty())
                                    continue;
                                std::ranges::sort(embarks, [](const LiveEmbark & a, const LiveEmbark & b) {
                                    return std::tuple{a.meetT, a.tile.x, a.tile.y} <
                                           std::tuple{b.meetT, b.tile.x, b.tile.y};
                                });
                                const std::int32_t trMove = std::max<std::int32_t>(1, trTmpl.movementPoints);
                                std::vector<LiveEmbark> keptEmbarks;
                                std::vector<const std::vector<std::int32_t> *> embarkFwds;
                                keptEmbarks.reserve(embarks.size());
                                embarkFwds.reserve(embarks.size());
                                std::vector<std::uint8_t> domEm(embarks.size(), 0);
                                for (std::size_t i = 0; i < embarks.size(); ++i)
                                {
                                    if (domEm[i] != 0)
                                        continue;
                                    const auto * ef = getTileForward(trTmpl.gridId, embarks[i].tile);
                                    keptEmbarks.push_back(embarks[i]);
                                    embarkFwds.push_back(ef);
                                    if (ef == nullptr || ef->size() < cells)
                                        continue;
                                    for (std::size_t j = i + 1; j < embarks.size(); ++j)
                                    {
                                        if (domEm[j] != 0 || embarks[j].meetT <= embarks[i].meetT)
                                            continue;
                                        const std::int32_t sailDelta = exactMoveTurns(
                                            trTmpl.gridId, embarks[i].tile, cellIdxOf(embarks[j].tile), trMove, ef);
                                        if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                            continue;
                                        if (embarks[i].meetT + sailDelta <= embarks[j].meetT)
                                            domEm[j] = 1;
                                    }
                                }
                                embarks = std::move(keptEmbarks);
                                const std::int32_t minR = std::max<std::int32_t>(1, pTmpl.minRange);
                                const std::int32_t maxR = std::max<std::int32_t>(minR, pTmpl.maxRange);
                                const auto * dropsPtr = getCombatTransportDrops(
                                    ctx, ti, lp.gridId, minR, maxR, lp.movementPoints, pTmpl.canMoveAndFire);
                                if (dropsPtr == nullptr)
                                    continue;
                                const auto & drops = *dropsPtr;
                                FastCache::TransportCombatFerryLeg cLeg;
                                cLeg.passengerTmplIdx = lp.templateIndex;
                                cLeg.livePassengerIdx = static_cast<int>(li);
                                cLeg.factorySiteIdx = -1;
                                cLeg.passengerCost = lp.liveCapital;
                                cLeg.passengerHp = std::clamp(
                                    UNIFIED_PROD_FULL_HP * static_cast<double>(lp.liveCapital) /
                                        static_cast<double>(std::max<MilliFunds>(1, pTmpl.cost)),
                                    1.0, UNIFIED_PROD_FULL_HP);
                                for (const std::size_t ei : ctx.liveCombatEnemies)
                                {
                                    if (ei >= pTmpl.baseDamageVsEnemy.size() || pTmpl.baseDamageVsEnemy[ei] <= 0.0 ||
                                        drops[ei].empty())
                                    {
                                        continue;
                                    }
                                    const std::int32_t walkToEnemy = tileToEnemyMoveAndSquare(lp.tile, pTmpl, ei, pFwdPtr).first;
                                    std::int32_t bestArrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                                    std::int32_t bestRt = UNIFIED_PROD_UNREACHABLE_TURNS;
                                    TilePoint bestUnload = INVALID_TILE;
                                    for (std::size_t emi = 0; emi < embarks.size(); ++emi)
                                    {
                                        const auto * ef = embarkFwds[emi];
                                        if (ef == nullptr)
                                            continue;
                                        for (const auto & dop : drops[ei])
                                        {
                                            const std::size_t dIdx = cellIdxOf(dop.dropTile);
                                            const std::int32_t rawSail = exactMoveTurns(
                                                trTmpl.gridId, embarks[emi].tile, dIdx, trTmpl.movementPoints, ef);
                                            if (rawSail >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                                continue;
                                            const std::int32_t sailT = std::max<std::int32_t>(1, rawSail);
                                            const std::int32_t indWalkT = dop.walkTurns == 0 ? 0 : (dop.walkTurns + 1);
                                            const std::int32_t walkT = pTmpl.canMoveAndFire
                                                ? std::max<std::int32_t>(0, dop.walkTurns - 1)
                                                : indWalkT;
                                            const std::int32_t arriveT = 1 + embarks[emi].meetT + sailT + 1 + walkT;
                                            if (arriveT < bestArrive)
                                            {
                                                bestArrive = arriveT;
                                                bestRt = sailT * 2;
                                                bestUnload = dop.unloadTile;
                                            }
                                        }
                                    }
                                    if (bestArrive < walkToEnemy && bestArrive < H)
                                    {
                                        const TilePoint bestSq = tileToEnemyMoveAndSquare(bestUnload, pTmpl, ei).second;
                                        cLeg.reachableEnemies.push_back({
                                            ei, bestArrive, bestRt, bestUnload, bestSq,
                                            walkToEnemy >= UNIFIED_PROD_UNREACHABLE_TURNS});
                                    }
                                }
                                if (isOverrunEvac)
                                {
                                    // Find fastest safe off-island unload (onto a winnable/safe landmass away from the overrun island).
                                    std::int32_t bestEvacArrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                                    std::int32_t bestEvacMeet = std::max<std::int32_t>(1, embarks.front().meetT);
                                    for (const auto & eLeg : cLeg.reachableEnemies)
                                    {
                                        if (eLeg.enemyIdx < dyn.enemyLocalEnemyCap.size() &&
                                            dyn.enemyLocalEnemyCap[eLeg.enemyIdx] <=
                                                dyn.enemyLocalFriendlyCap[eLeg.enemyIdx] + lp.liveCapital)
                                        {
                                            bestEvacArrive = std::min(bestEvacArrive, eLeg.arriveTurns);
                                        }
                                    }
                                    if (bestEvacArrive >= H)
                                    {
                                        for (std::size_t emi = 0; emi < embarks.size(); ++emi)
                                        {
                                            const auto * ef = embarkFwds[emi];
                                            if (ef == nullptr || ef->size() < cells)
                                                continue;
                                            const std::int32_t emMeet = std::max<std::int32_t>(1, embarks[emi].meetT);
                                            for (std::size_t osi = 0; osi < siteCount; ++osi)
                                            {
                                                if (m_input.sites[osi].owner != OwnerSign::Ours ||
                                                    dyn.siteOverrunTurn[osi] < H)
                                                {
                                                    continue;
                                                }
                                                const TilePoint stTile = m_input.sites[osi].tile;
                                                const std::size_t sCell = cellIdxOf(stTile);
                                                const std::int32_t maxWalkTurns = std::max<std::int32_t>(1, H - 1);
                                                if (sCell < pFwd.size() &&
                                                    exactMoveTurns(lp.gridId, lp.tile, sCell,
                                                                   std::max<std::int32_t>(1, lp.movementPoints), &pFwd) <= maxWalkTurns)
                                                {
                                                    continue;
                                                }
                                                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                                                {
                                                    const StepVector sv = entryStep(dir);
                                                    const int dx = stTile.x + sv.dx;
                                                    const int dy = stTile.y + sv.dy;
                                                    if (dx < 0 || dx >= m_input.width || dy < 0 || dy >= m_input.height)
                                                        continue;
                                                    const std::size_t dIdx = cellIdxOf({dx, dy});
                                                    const bool unloadOk = trTmpl.canUnloadAtCell.empty() ||
                                                        (dIdx < trTmpl.canUnloadAtCell.size() && trTmpl.canUnloadAtCell[dIdx] != 0);
                                                    if (!unloadOk)
                                                        continue;
                                                    const std::int32_t rawSail = exactMoveTurns(
                                                        trTmpl.gridId, embarks[emi].tile, dIdx, trTmpl.movementPoints, ef);
                                                    if (rawSail >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                                        continue;
                                                    const std::int32_t sailT = std::max<std::int32_t>(1, rawSail);
                                                    const std::int32_t candArrive = 1 + embarks[emi].meetT + sailT + 1;
                                                    if (candArrive < bestEvacArrive)
                                                    {
                                                        bestEvacArrive = candArrive;
                                                        bestEvacMeet = emMeet;
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    if (bestEvacArrive < H)
                                    {
                                        cLeg.evacSavedCapital = lp.liveCapital;
                                        cLeg.evacArriveTurns = bestEvacArrive;
                                        cLeg.evacMeetTurn = bestEvacMeet;
                                        cLeg.evacDoomTurn = ctx.livePassengerDoomTurn[li];
                                    }
                                }
                                if (!cLeg.reachableEnemies.empty() || cLeg.evacSavedCapital > 0)
                                {
                                    ctx.livePassengerHasFerry[li] = 1;
                                    tsd.liveCombatLegs.push_back(std::move(cLeg));
                                }
                            }
    }

    void UnifiedProductionModel::populateSiteTmplFactoryCombatFerryLegs(
        CombatFerryCtx & ctx, std::size_t ti, std::size_t si,
        const std::vector<std::int32_t> & trFromSite)
    {
        auto & fast = *m_fast;
        FastCache::DynamicSnapshot & dyn = fast.editSnap();
        const std::size_t siteCount = fast.siteCount;
        const std::size_t tmplCount = fast.tmplCount;
        const std::size_t enemyCount = m_input.enemies.size();
        const std::size_t gridCount = m_input.grids.size();
        const std::size_t cells =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);
        const auto cellIdxOf = [&](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                   static_cast<std::size_t>(t.x);
        };
        const auto & site = m_input.sites[si];
        const auto & trTmpl = m_input.templates[ti];
        const auto & trGrid = m_input.grids[static_cast<std::size_t>(trTmpl.gridId)];
        const auto canLoadCell = [&](TilePoint t) -> bool {
            if (!tileEnterable(trGrid, t))
                return false;
            const std::size_t idx = cellIdxOf(t);
            return trTmpl.canLoadAtCell.empty() ||
                   (idx < trTmpl.canLoadAtCell.size() && trTmpl.canLoadAtCell[idx] != 0);
        };
        auto & tsd = dyn.transportBySiteTmpl[si * tmplCount + ti];

                            // 2) Own-factory compatible buildable combat templates (factoryCombatLegs + Wave-0 boarding legs).
                            for (std::size_t fsi = 0; fsi < siteCount; ++fsi)
                            {
                                const auto & fSite = m_input.sites[fsi];
                                if (fSite.owner != OwnerSign::Ours)
                                    continue;
                                struct FacEmbark
                                {
                                    TilePoint tile{INVALID_TILE};
                                    std::int32_t meetWave1{0};
                                    std::int32_t meetSameWave{0};
                                    const std::vector<std::int32_t> * fwd{nullptr};
                                };
                                std::map<std::pair<int, std::int32_t>, std::vector<FacEmbark>> embarksByGridMove;
                                for (const int cti : fSite.buildableTemplateIndices)
                                {
                                    if (cti < 0 || cti >= static_cast<int>(tmplCount))
                                        continue;
                                    const auto & cTmpl = m_input.templates[static_cast<std::size_t>(cti)];
                                    if (!cTmpl.hasWeapons || cTmpl.canCapture || cTmpl.cost <= 0 ||
                                        cTmpl.gridId < 0 || cTmpl.gridId >= static_cast<int>(gridCount) ||
                                        cTmpl.movementPoints <= 0 || !canTransportCarryTemplate(trTmpl, cti))
                                    {
                                        continue;
                                    }
                                    const std::pair<int, std::int32_t> gmKey{cTmpl.gridId, cTmpl.movementPoints};
                                    auto emIt = embarksByGridMove.find(gmKey);
                                    if (emIt == embarksByGridMove.end())
                                    {
                                        std::vector<FacEmbark> rawList;
                                        const auto * fFwdPtr = getSiteForward(cTmpl.gridId, static_cast<int>(fsi));
                                        if (fFwdPtr != nullptr && fFwdPtr->size() >= cells)
                                        {
                                            const auto & fFwd = *fFwdPtr;
                                            const auto & cGrid = m_input.grids[static_cast<std::size_t>(cTmpl.gridId)];
                                            const std::int32_t trMove = std::max<std::int32_t>(1, trTmpl.movementPoints);
                                            for (int y = 0; y < m_input.height; ++y)
                                            {
                                                for (int x = 0; x < m_input.width; ++x)
                                                {
                                                    const TilePoint e{x, y};
                                                    if (!canLoadCell(e) || !tileEnterable(cGrid, e))
                                                        continue;
                                                    const std::size_t eIdx = cellIdxOf(e);
                                                    const std::int32_t tTr = exactMoveTurns(
                                                        trTmpl.gridId, m_input.sites[si].tile, eIdx, trMove, &trFromSite);
                                                    const std::int32_t tF = exactMoveTurns(
                                                        cTmpl.gridId, fSite.tile, eIdx, cTmpl.movementPoints, &fFwd);
                                                    if (tTr >= UNIFIED_PROD_UNREACHABLE_TURNS || tF >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                                    {
                                                        continue;
                                                    }
                                                    // A transport moving to a remote embark berth arrives moved and cannot depart until the next turn.
                                                    const std::int32_t capSame = std::max<std::int32_t>(1, tF);
                                                    const std::int32_t boardSame = std::max(tTr, capSame);
                                                    const std::int32_t meetSame =
                                                        boardSame + ((tTr > 0 && tTr == boardSame) ? 1 : 0);
                                                    const std::int32_t capWave1 = 1 + std::max<std::int32_t>(1, tF);
                                                    const std::int32_t boardWave1 = std::max(tTr, capWave1);
                                                    const std::int32_t meetWave1 =
                                                        boardWave1 + ((tTr > 0 && tTr == boardWave1) ? 1 : 0);
                                                    rawList.push_back({e, meetWave1, meetSame, nullptr});
                                                }
                                            }
                                            std::ranges::sort(rawList, [](const FacEmbark & a, const FacEmbark & b) {
                                                return std::tuple{a.meetSameWave, a.meetWave1, a.tile.x, a.tile.y} <
                                                       std::tuple{b.meetSameWave, b.meetWave1, b.tile.x, b.tile.y};
                                            });
                                            std::vector<FacEmbark> kept;
                                            kept.reserve(rawList.size());
                                            std::vector<std::uint8_t> domEm(rawList.size(), 0);
                                            for (std::size_t i = 0; i < rawList.size(); ++i)
                                            {
                                                if (domEm[i] != 0)
                                                    continue;
                                                const auto * ef = getTileForward(trTmpl.gridId, rawList[i].tile);
                                                rawList[i].fwd = ef;
                                                kept.push_back(rawList[i]);
                                                if (ef == nullptr || ef->size() < cells)
                                                    continue;
                                                for (std::size_t j = i + 1; j < rawList.size(); ++j)
                                                {
                                                    if (domEm[j] != 0)
                                                        continue;
                                                    if (rawList[j].meetSameWave <= rawList[i].meetSameWave ||
                                                        rawList[j].meetWave1 <= rawList[i].meetWave1)
                                                    {
                                                        continue;
                                                    }
                                                    const std::int32_t sailDelta = exactMoveTurns(
                                                        trTmpl.gridId, rawList[i].tile, cellIdxOf(rawList[j].tile), trMove, ef);
                                                    if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                                        continue;
                                                    if (rawList[i].meetSameWave + sailDelta <= rawList[j].meetSameWave &&
                                                        rawList[i].meetWave1 + sailDelta <= rawList[j].meetWave1)
                                                    {
                                                        domEm[j] = 1;
                                                    }
                                                }
                                            }
                                            rawList = std::move(kept);
                                        }
                                        emIt = embarksByGridMove.emplace(gmKey, std::move(rawList)).first;
                                    }
                                    const auto & embarks = emIt->second;
                                    if (embarks.empty())
                                        continue;
                                    const std::int32_t minR = std::max<std::int32_t>(1, cTmpl.minRange);
                                    const std::int32_t maxR = std::max<std::int32_t>(minR, cTmpl.maxRange);
                                    const auto * dropsPtr = getCombatTransportDrops(
                                        ctx, ti, cTmpl.gridId, minR, maxR, cTmpl.movementPoints, cTmpl.canMoveAndFire);
                                    if (dropsPtr == nullptr)
                                        continue;
                                    const auto & drops = *dropsPtr;
                                    const std::size_t fStKey = fsi * tmplCount + static_cast<std::size_t>(cti);
                                    if (fStKey < fast.sc->siteTmplPrecomputed.size() && fast.sc->siteTmplPrecomputed[fStKey] == 0)
                                        ensureSiteTmplPrecomputed(static_cast<int>(fsi), cti);
                                    const std::size_t fFlatBase = fStKey * enemyCount;

                                    FastCache::TransportCombatFerryLeg fLeg;
                                    fLeg.passengerTmplIdx = cti;
                                    fLeg.livePassengerIdx = -1;
                                    fLeg.factorySiteIdx = static_cast<int>(fsi);
                                    fLeg.passengerCost = cTmpl.cost;
                                    fLeg.passengerHp = UNIFIED_PROD_FULL_HP;

                                    for (const std::size_t ei : ctx.liveCombatEnemies)
                                    {
                                        if (ei >= cTmpl.baseDamageVsEnemy.size() || cTmpl.baseDamageVsEnemy[ei] <= 0.0 ||
                                            drops[ei].empty())
                                        {
                                            continue;
                                        }
                                        const std::int32_t landMoveT = (fFlatBase + ei < fast.sc->siteToEnemyMoveTurns.size())
                                            ? fast.sc->siteToEnemyMoveTurns[fFlatBase + ei]
                                            : UNIFIED_PROD_UNREACHABLE_TURNS;
                                        std::int32_t bestWave1Arrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                                        std::int32_t bestWave1Rt = UNIFIED_PROD_UNREACHABLE_TURNS;
                                        TilePoint bestWave1Unload = INVALID_TILE;
                                        std::int32_t bestBoardMove = UNIFIED_PROD_UNREACHABLE_TURNS;
                                        TilePoint bestBoardUnload = INVALID_TILE;
                                        bool bestBoardNeedsSetup = false;
                                        for (const auto & em : embarks)
                                        {
                                            const auto * ef = em.fwd;
                                            if (ef == nullptr)
                                                continue;
                                            const std::int32_t meetWave1 = em.meetWave1;
                                            const std::int32_t meetSameWave = em.meetSameWave;
                                            for (const auto & dop : drops[ei])
                                            {
                                                const std::size_t dIdx = cellIdxOf(dop.dropTile);
                                                const std::int32_t rawSail = exactMoveTurns(
                                                    trTmpl.gridId, em.tile, dIdx, trTmpl.movementPoints, ef);
                                                if (rawSail >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                                    continue;
                                                const std::int32_t sailT = std::max<std::int32_t>(1, rawSail);
                                                const std::int32_t walkDirect =
                                                    std::max<std::int32_t>(0, dop.walkTurns - 1);
                                                const std::int32_t walkIndMove = dop.walkTurns;
                                                const bool indSetup = !cTmpl.canMoveAndFire && dop.walkTurns > 0;
                                                std::int32_t walkT = walkDirect;
                                                if (!cTmpl.canMoveAndFire)
                                                    walkT = walkIndMove + (indSetup ? 1 : 0);
                                                const std::int32_t wave1Arrive = 1 + meetWave1 + sailT + 1 + walkT;
                                                if (wave1Arrive < bestWave1Arrive)
                                                {
                                                    bestWave1Arrive = wave1Arrive;
                                                    bestWave1Rt = sailT * 2;
                                                    bestWave1Unload = dop.unloadTile;
                                                }
                                                const std::int32_t boardMove = meetSameWave + sailT + 1 + (cTmpl.canMoveAndFire ? walkDirect : walkIndMove);
                                                if (boardMove < bestBoardMove)
                                                {
                                                    bestBoardMove = boardMove;
                                                    bestBoardUnload = dop.unloadTile;
                                                    bestBoardNeedsSetup = indSetup;
                                                }
                                            }
                                        }
                                        if (bestWave1Arrive < H &&
                                            (landMoveT >= UNIFIED_PROD_UNREACHABLE_TURNS || bestWave1Arrive < 1 + landMoveT))
                                        {
                                            const TilePoint bestSq = tileToEnemyMoveAndSquare(bestWave1Unload, cTmpl, ei).second;
                                            fLeg.reachableEnemies.push_back({
                                                ei, bestWave1Arrive, bestWave1Rt, bestWave1Unload, bestSq,
                                                landMoveT >= UNIFIED_PROD_UNREACHABLE_TURNS});
                                        }
                                        if (site.owner == OwnerSign::Ours && bestBoardMove < landMoveT &&
                                            1 + bestBoardMove < m_input.horizonTurns)
                                        {
                                            const TilePoint bestSq = tileToEnemyMoveAndSquare(bestBoardUnload, cTmpl, ei).second;
                                            upsertWaitingCombatTransportLeg(
                                                fStKey, cti, ei, bestBoardMove, bestBoardUnload, bestSq,
                                                bestBoardNeedsSetup, static_cast<int>(si), true);
                                        }
                                    }
                                    if (!fLeg.reachableEnemies.empty())
                                        tsd.factoryCombatLegs.push_back(std::move(fLeg));
                                }
                            }
    }

    bool UnifiedProductionModel::tryClaimReachableCapperOnlyTransport(
        std::vector<std::pair<std::size_t, std::pair<TilePoint, const std::vector<std::int32_t> *>>> & trList,
        std::vector<std::int32_t> & trFreeSlots, std::size_t li) const
    {
        const std::size_t gridCount = m_input.grids.size();
        const auto & lp = m_input.friendlyPassengers[li];
        if (lp.gridId < 0 || lp.gridId >= static_cast<int>(gridCount) || lp.tile == INVALID_TILE)
            return false;
        const auto * pFwd = getTileForward(lp.gridId, lp.tile);
        const std::size_t cells =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        if (pFwd == nullptr || pFwd->size() < cells)
            return false;
        const std::int32_t pMove = std::max<std::int32_t>(1, lp.movementPoints);
        for (std::size_t ti = 0; ti < trList.size(); ++ti)
        {
            if (trFreeSlots[ti] <= 0)
                continue;
            const auto & cTrTmpl = m_input.templates[trList[ti].first];
            if (!canTransportCarryTemplate(cTrTmpl, lp.templateIndex))
                continue;
            const TilePoint trTile = trList[ti].second.first;
            const auto * trFwd = trList[ti].second.second;
            const auto & cTrGrid = m_input.grids[static_cast<std::size_t>(cTrTmpl.gridId)];
            const std::int32_t trMove = std::max<std::int32_t>(1, cTrTmpl.movementPoints);
            bool canMeet = false;
            for (int y = 0; y < m_input.height && !canMeet; ++y)
            {
                for (int x = 0; x < m_input.width; ++x)
                {
                    const TilePoint e{x, y};
                    if (!tileEnterable(cTrGrid, e))
                        continue;
                    const std::size_t eIdx =
                        static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) +
                        static_cast<std::size_t>(x);
                    if ((cTrTmpl.canLoadAtCell.empty() ||
                         (eIdx < cTrTmpl.canLoadAtCell.size() && cTrTmpl.canLoadAtCell[eIdx] != 0)) &&
                        exactMoveTurns(cTrTmpl.gridId, trTile, eIdx, trMove, trFwd) <= 2 &&
                        exactMoveTurns(lp.gridId, lp.tile, eIdx, pMove, pFwd) <= 2)
                    {
                        canMeet = true;
                        break;
                    }
                }
            }
            if (canMeet)
            {
                --trFreeSlots[ti];
                return true;
            }
        }
        return false;
    }

    bool UnifiedProductionModel::canPassengerMeetCombatTransport(
        const ProductionUnitTemplate & lTmpl, TilePoint trTile,
        const std::vector<std::int32_t> & trFromLive, std::size_t li) const
    {
        const std::size_t gridCount = m_input.grids.size();
        const std::size_t cells =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        const auto & lp = m_input.friendlyPassengers[li];
        if (lp.gridId < 0 || lp.gridId >= static_cast<int>(gridCount) || lp.tile == INVALID_TILE ||
            !canTransportCarryTemplate(lTmpl, lp.templateIndex))
        {
            return false;
        }
        const auto * pFwd = getTileForward(lp.gridId, lp.tile);
        if (pFwd == nullptr || pFwd->size() < cells)
            return false;
        const auto & trGrid = m_input.grids[static_cast<std::size_t>(lTmpl.gridId)];
        const std::int32_t trMove = std::max<std::int32_t>(1, lTmpl.movementPoints);
        const std::int32_t pMove = std::max<std::int32_t>(1, lp.movementPoints);
        for (int y = 0; y < m_input.height; ++y)
        {
            for (int x = 0; x < m_input.width; ++x)
            {
                const TilePoint e{x, y};
                if (!tileEnterable(trGrid, e))
                    continue;
                const std::size_t eIdx =
                    static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) +
                    static_cast<std::size_t>(x);
                if ((lTmpl.canLoadAtCell.empty() ||
                     (eIdx < lTmpl.canLoadAtCell.size() && lTmpl.canLoadAtCell[eIdx] != 0)) &&
                    exactMoveTurns(lTmpl.gridId, trTile, eIdx, trMove, &trFromLive) <= 2 &&
                    exactMoveTurns(lp.gridId, lp.tile, eIdx, pMove, pFwd) <= 2)
                {
                    return true;
                }
            }
        }
        return false;
    }

    void UnifiedProductionModel::recomputeDynPhaseCombatFerryLiveTransports(CombatFerryCtx & ctx)
    {
        auto & fast = *m_fast;
        FastCache::DynamicSnapshot & dyn = fast.editSnap();
        const std::size_t siteCount = fast.siteCount;
        const std::size_t tmplCount = fast.tmplCount;
        const std::size_t propCount = m_input.properties.size();
        const std::size_t enemyCount = m_input.enemies.size();
        const std::size_t gridCount = m_input.grids.size();
        const std::size_t cells =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        const auto cellIdxOf = [&](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                   static_cast<std::size_t>(t.x);
        };

                    // 3) Live combat-capable transports with open slots: localize slot drain to embarkable passengers.
                    bool anyUnguardedFerryProp = false;
                    for (std::size_t pi = 0; pi < propCount; ++pi)
                    {
                        if (!m_input.properties[pi].blocked &&
                            pi < fast.ownSiteCapperWalkFloorBase.size() &&
                            fast.ownSiteCapperWalkFloorBase[pi] >= UNIFIED_PROD_UNREACHABLE_TURNS &&
                            dyn.propIsGuardedFerry[pi] == 0)
                        {
                            anyUnguardedFerryProp = true;
                            break;
                        }
                    }
                    std::vector<std::pair<std::size_t, std::pair<TilePoint, const std::vector<std::int32_t> *>>> capperOnlyTransports;
                    std::vector<std::int32_t> capperOnlyFreeSlots;
                    for (const auto & liveTr : m_input.friendlyTransports)
                    {
                        if (liveTr.templateIndex < 0 || liveTr.templateIndex >= static_cast<int>(tmplCount) ||
                            liveTr.loadingPlace <= 0 || liveTr.tile == INVALID_TILE ||
                            fast.tmplCarriesCombat[static_cast<std::size_t>(liveTr.templateIndex)] != 0)
                        {
                            continue;
                        }
                        const std::int32_t fSlots = std::max<std::int32_t>(0, liveTr.loadingPlace - liveTr.loadedCount);
                        if (fSlots <= 0)
                            continue;
                        const auto & cTrTmpl = m_input.templates[static_cast<std::size_t>(liveTr.templateIndex)];
                        const auto * cTrFwd = getTileForward(cTrTmpl.gridId, liveTr.tile);
                        if (cTrFwd == nullptr || cTrFwd->size() < cells)
                            continue;
                        capperOnlyTransports.push_back({
                            static_cast<std::size_t>(liveTr.templateIndex), {liveTr.tile, cTrFwd}});
                        capperOnlyFreeSlots.push_back(fSlots);
                    }
                    std::vector<std::uint8_t> passengerAssignedToLiveTr(m_input.friendlyPassengers.size(), 0);
                    for (const auto & liveTr : m_input.friendlyTransports)
                    {
                        if (liveTr.templateIndex < 0 || liveTr.templateIndex >= static_cast<int>(tmplCount) ||
                            liveTr.loadingPlace <= 0 || liveTr.tile == INVALID_TILE ||
                            fast.tmplCarriesCombat[static_cast<std::size_t>(liveTr.templateIndex)] == 0)
                        {
                            continue;
                        }
                        if (liveTr.loadedCount == 0)
                            ++dyn.totalLiveIdleCombatTransportCount;
                        const std::int32_t freeSlots = std::max<std::int32_t>(0, liveTr.loadingPlace - liveTr.loadedCount);
                        if (freeSlots <= 0)
                            continue;
                        const std::size_t trTi = static_cast<std::size_t>(liveTr.templateIndex);
                        const auto & lTmpl = m_input.templates[trTi];
                        const auto * trFromLivePtr = getTileForward(lTmpl.gridId, liveTr.tile);
                        if (trFromLivePtr == nullptr || trFromLivePtr->size() < cells)
                            continue;
                        const auto & trFromLive = *trFromLivePtr;
                        const auto & trGrid = m_input.grids[static_cast<std::size_t>(lTmpl.gridId)];
                        const auto canLoadCell = [&](TilePoint t) -> bool {
                            if (!tileEnterable(trGrid, t))
                                return false;
                            const std::size_t idx = cellIdxOf(t);
                            return lTmpl.canLoadAtCell.empty() ||
                                   (idx < lTmpl.canLoadAtCell.size() && lTmpl.canLoadAtCell[idx] != 0);
                        };
                        const std::int32_t trMove = std::max<std::int32_t>(1, lTmpl.movementPoints);
                        std::int32_t cFill = 0;
                        for (std::size_t li = 0; li < m_input.friendlyPassengers.size() && cFill < freeSlots; ++li)
                        {
                            if (passengerAssignedToLiveTr[li] == 0 && ctx.livePassengerHasFerry[li] != 0 &&
                                canPassengerMeetCombatTransport(lTmpl, liveTr.tile, trFromLive, li))
                            {
                                passengerAssignedToLiveTr[li] = 1;
                                ++cFill;
                            }
                        }
                        std::int32_t capFill = 0;
                        if (anyUnguardedFerryProp && cFill < freeSlots)
                        {
                            for (std::size_t li = 0; li < m_input.friendlyPassengers.size() && cFill + capFill < freeSlots; ++li)
                            {
                                if (passengerAssignedToLiveTr[li] == 0 && m_input.friendlyPassengers[li].canCapture &&
                                    canPassengerMeetCombatTransport(lTmpl, liveTr.tile, trFromLive, li))
                                {
                                    if (tryClaimReachableCapperOnlyTransport(capperOnlyTransports, capperOnlyFreeSlots, li))
                                    {
                                        passengerAssignedToLiveTr[li] = 1;
                                        continue;
                                    }
                                    passengerAssignedToLiveTr[li] = 1;
                                    ++capFill;
                                }
                            }
                        }
                        const std::int32_t openCombatSlots = std::max<std::int32_t>(0, freeSlots - cFill - capFill);
                        if (openCombatSlots <= 0)
                            continue;
                        // A loaded transport must sail to its nearest reachable unload tile before returning to embark.
                        TilePoint dischargeOrigin = liveTr.tile;
                        std::int32_t dischargeOutTurns = 0;
                        const std::vector<std::int32_t> * dischargeFwd = &trFromLive;
                        if (liveTr.loadedCount > 0)
                        {
                            const NearestUnloadDrop drop = findNearestUnloadDrop(
                                *this, m_input, lTmpl, trGrid, liveTr.tile, trFromLive);
                            if (drop.tile == INVALID_TILE || drop.outTurns >= m_input.horizonTurns)
                                continue;
                            const auto * dropFwdPtr = getTileForward(lTmpl.gridId, drop.tile);
                            if (dropFwdPtr == nullptr || dropFwdPtr->size() < cells)
                                continue;
                            dischargeOrigin = drop.tile;
                            dischargeOutTurns = drop.outTurns;
                            dischargeFwd = dropFwdPtr;
                        }
                        dyn.totalWaitingLiveCombatTransportSlots += openCombatSlots;
                        for (std::size_t fsi = 0; fsi < siteCount; ++fsi)
                        {
                            const auto & fSite = m_input.sites[fsi];
                            if (fSite.owner != OwnerSign::Ours)
                                continue;
                            for (const int cti : fSite.buildableTemplateIndices)
                            {
                                if (cti < 0 || cti >= static_cast<int>(tmplCount))
                                    continue;
                                const auto & cTmpl = m_input.templates[static_cast<std::size_t>(cti)];
                                if (!cTmpl.hasWeapons || cTmpl.canCapture || cTmpl.cost <= 0 ||
                                    cTmpl.gridId < 0 || cTmpl.gridId >= static_cast<int>(gridCount) ||
                                    cTmpl.movementPoints <= 0 || !canTransportCarryTemplate(lTmpl, cti))
                                {
                                    continue;
                                }
                                const auto * fFwdPtr = getSiteForward(cTmpl.gridId, static_cast<int>(fsi));
                                if (fFwdPtr == nullptr || fFwdPtr->size() < cells)
                                    continue;
                                const auto & fFwd = *fFwdPtr;
                                const auto & cGrid = m_input.grids[static_cast<std::size_t>(cTmpl.gridId)];
                                struct LiveTrEmbark
                                {
                                    TilePoint tile{INVALID_TILE};
                                    std::int32_t meetT{UNIFIED_PROD_UNREACHABLE_TURNS};
                                };
                                std::vector<LiveTrEmbark> embarks;
                                for (int y = 0; y < m_input.height; ++y)
                                {
                                    for (int x = 0; x < m_input.width; ++x)
                                    {
                                        const TilePoint e{x, y};
                                        if (!canLoadCell(e) || !tileEnterable(cGrid, e))
                                            continue;
                                        const std::size_t eIdx = cellIdxOf(e);
                                        const std::int32_t rawTr = exactMoveTurns(
                                            lTmpl.gridId, dischargeOrigin, eIdx, lTmpl.movementPoints, dischargeFwd);
                                        const std::int32_t tF = exactMoveTurns(
                                            cTmpl.gridId, fSite.tile, eIdx, cTmpl.movementPoints, &fFwd);
                                        if (rawTr >= UNIFIED_PROD_UNREACHABLE_TURNS || tF >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                        {
                                            continue;
                                        }
                                        const std::int32_t tTr = dischargeOutTurns + rawTr;
                                        const std::int32_t capT = std::max<std::int32_t>(1, tF);
                                        const std::int32_t boardDay = std::max(tTr, capT);
                                        const std::int32_t meetT =
                                            boardDay + ((tTr > 0 && tTr == boardDay) ? 1 : 0);
                                        embarks.push_back({e, meetT});
                                    }
                                }
                                if (embarks.empty())
                                    continue;
                                std::ranges::sort(embarks, [](const LiveTrEmbark & a, const LiveTrEmbark & b) {
                                    return std::tuple{a.meetT, a.tile.x, a.tile.y} <
                                           std::tuple{b.meetT, b.tile.x, b.tile.y};
                                });
                                const std::int32_t liveTrMove = std::max<std::int32_t>(1, lTmpl.movementPoints);
                                std::vector<LiveTrEmbark> keptEmbarks;
                                std::vector<const std::vector<std::int32_t> *> liveEmbarkFwds;
                                keptEmbarks.reserve(embarks.size());
                                liveEmbarkFwds.reserve(embarks.size());
                                std::vector<std::uint8_t> domEm(embarks.size(), 0);
                                for (std::size_t i = 0; i < embarks.size(); ++i)
                                {
                                    if (domEm[i] != 0)
                                        continue;
                                    const auto * ef = getTileForward(lTmpl.gridId, embarks[i].tile);
                                    keptEmbarks.push_back(embarks[i]);
                                    liveEmbarkFwds.push_back(ef);
                                    if (ef == nullptr || ef->size() < cells)
                                        continue;
                                    for (std::size_t j = i + 1; j < embarks.size(); ++j)
                                    {
                                        if (domEm[j] != 0 || embarks[j].meetT <= embarks[i].meetT)
                                            continue;
                                        const std::int32_t sailDelta = exactMoveTurns(
                                            lTmpl.gridId, embarks[i].tile, cellIdxOf(embarks[j].tile), liveTrMove, ef);
                                        if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                            continue;
                                        if (embarks[i].meetT + sailDelta <= embarks[j].meetT)
                                            domEm[j] = 1;
                                    }
                                }
                                embarks = std::move(keptEmbarks);
                                // Already-built stranded combat units on the same island queue ahead of a newly spawned build.
                                std::int32_t islandStrandedAhead = 0;
                                for (std::size_t li = 0; li < m_input.friendlyPassengers.size(); ++li)
                                {
                                    if (passengerAssignedToLiveTr[li] != 0 || ctx.livePassengerHasFerry[li] == 0)
                                        continue;
                                    const auto & lp = m_input.friendlyPassengers[li];
                                    if (lp.canCapture || !lp.hasWeapons || lp.gridId < 0 ||
                                        lp.gridId >= static_cast<int>(gridCount) || lp.tile == INVALID_TILE ||
                                        !canTransportCarryTemplate(lTmpl, lp.templateIndex))
                                    {
                                        continue;
                                    }
                                    const auto * lpFwd = getTileForward(lp.gridId, lp.tile);
                                    if (lpFwd == nullptr || lpFwd->size() < cells)
                                        continue;
                                    for (const auto & em : embarks)
                                    {
                                        if ((*lpFwd)[cellIdxOf(em.tile)] < std::numeric_limits<std::int32_t>::max())
                                        {
                                            ++islandStrandedAhead;
                                            break;
                                        }
                                    }
                                }
                                const std::int32_t extraRoundTrips =
                                    openCombatSlots > 0 ? (islandStrandedAhead / openCombatSlots) : 0;
                                const std::int32_t minR = std::max<std::int32_t>(1, cTmpl.minRange);
                                const std::int32_t maxR = std::max<std::int32_t>(minR, cTmpl.maxRange);
                                const auto * dropsPtr = getCombatTransportDrops(
                                    ctx, trTi, cTmpl.gridId, minR, maxR, cTmpl.movementPoints, cTmpl.canMoveAndFire);
                                if (dropsPtr == nullptr)
                                    continue;
                                const auto & drops = *dropsPtr;
                                const std::size_t fStKey = fsi * tmplCount + static_cast<std::size_t>(cti);
                                if (fStKey < fast.sc->siteTmplPrecomputed.size() && fast.sc->siteTmplPrecomputed[fStKey] == 0)
                                    ensureSiteTmplPrecomputed(static_cast<int>(fsi), cti);
                                const std::size_t fFlatBase = fStKey * enemyCount;
                                for (const std::size_t ei : ctx.liveCombatEnemies)
                                {
                                    if (ei >= cTmpl.baseDamageVsEnemy.size() || cTmpl.baseDamageVsEnemy[ei] <= 0.0 ||
                                        drops[ei].empty())
                                    {
                                        continue;
                                    }
                                    const std::int32_t landMoveT = (fFlatBase + ei < fast.sc->siteToEnemyMoveTurns.size())
                                        ? fast.sc->siteToEnemyMoveTurns[fFlatBase + ei]
                                        : UNIFIED_PROD_UNREACHABLE_TURNS;
                                    std::int32_t bestBoardMove = UNIFIED_PROD_UNREACHABLE_TURNS;
                                    TilePoint bestBoardUnload = INVALID_TILE;
                                    bool bestBoardNeedsSetup = false;
                                    for (std::size_t emi = 0; emi < embarks.size(); ++emi)
                                    {
                                        const auto & em = embarks[emi];
                                        const auto * ef = liveEmbarkFwds[emi];
                                        if (ef == nullptr)
                                            continue;
                                        for (const auto & dop : drops[ei])
                                        {
                                            const std::size_t dIdx = cellIdxOf(dop.dropTile);
                                            const std::int32_t rawSail = exactMoveTurns(
                                                lTmpl.gridId, em.tile, dIdx, lTmpl.movementPoints, ef);
                                            if (rawSail >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                                continue;
                                            const std::int32_t sailT = std::max<std::int32_t>(1, rawSail);
                                            const std::int32_t queueDelay = extraRoundTrips * (sailT * 2);
                                            const std::int32_t walkDirect =
                                                std::max<std::int32_t>(0, dop.walkTurns - 1);
                                            const std::int32_t walkIndMove = dop.walkTurns;
                                            const bool indSetup = !cTmpl.canMoveAndFire && dop.walkTurns > 0;
                                            const std::int32_t boardMove =
                                                em.meetT + queueDelay + sailT + 1 + (cTmpl.canMoveAndFire ? walkDirect : walkIndMove);
                                            if (boardMove < bestBoardMove)
                                            {
                                                bestBoardMove = boardMove;
                                                bestBoardUnload = dop.unloadTile;
                                                bestBoardNeedsSetup = indSetup;
                                            }
                                        }
                                    }
                                    if (bestBoardMove < landMoveT && 1 + bestBoardMove < m_input.horizonTurns)
                                    {
                                        const TilePoint bestSq = tileToEnemyMoveAndSquare(bestBoardUnload, cTmpl, ei).second;
                                        upsertWaitingCombatTransportLeg(
                                            fStKey, cti, ei, bestBoardMove, bestBoardUnload, bestSq,
                                            bestBoardNeedsSetup, -1, false);
                                    }
                                }
                            }
                        }
                    }
    }

    MilliFunds UnifiedProductionModel::liveFerryPropValue(std::size_t pi, std::int32_t ownTurn) const
    {
        const auto & dyn = m_fast->snap();
        const std::size_t propCount = m_input.properties.size();
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);
        if (pi >= propCount || ownTurn >= H || m_input.properties[pi].blocked)
            return 0;
        const std::size_t idx =
            pi * static_cast<std::size_t>(H) + static_cast<std::size_t>(std::max<std::int32_t>(0, ownTurn));
        MilliFunds val = idx < dyn.propStreamByTurn.size() ? dyn.propStreamByTurn[idx] : 0;
        const auto & prop = m_input.properties[pi];
        if (prop.hqEliminationValue > 0 && isPropHqBlocked(pi, dyn.baseEnemyCoverage))
            val -= (prop.hqEliminationValue * static_cast<MilliFunds>(H - ownTurn)) / H;
        return std::max<MilliFunds>(0, val);
    }

    const std::vector<std::vector<std::pair<TilePoint, std::int32_t>>> *
    UnifiedProductionModel::getCapperTransportDrops(
        LiveCapperFerryCtx & ctx, std::size_t trTi, int capGridId, std::int32_t capMove, bool keepAlternativeDocks) const
    {
        auto & fast = *m_fast;
        const std::size_t tmplCount = fast.tmplCount;
        const std::size_t propCount = m_input.properties.size();
        const std::size_t gridCount = m_input.grids.size();
        const std::size_t cells =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        const auto cellIdxOf = [&](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                   static_cast<std::size_t>(t.x);
        };
        if (trTi >= tmplCount || capGridId < 0 || capGridId >= static_cast<int>(gridCount) || capMove <= 0)
            return nullptr;
        if (!keepAlternativeDocks && trTi < fast.sc->bestCapTiByTrTmpl.size() && fast.sc->bestCapTiByTrTmpl[trTi] >= 0 &&
            trTi < fast.sc->propDropsByTrTmpl.size() && !fast.sc->propDropsByTrTmpl[trTi].empty())
        {
            const auto & repCap = m_input.templates[static_cast<std::size_t>(fast.sc->bestCapTiByTrTmpl[trTi])];
            if (repCap.gridId == capGridId && repCap.movementPoints == capMove)
                return &fast.sc->propDropsByTrTmpl[trTi];
        }
        const std::tuple<std::size_t, int, std::int32_t> key{trTi, capGridId, capMove};
        auto & cache = keepAlternativeDocks ? fast.editSnap().paidFerryDocks : ctx.dynCapDrops;
        if (const auto it = cache.find(key); it != cache.end())
            return &it->second;
        const std::pair<int, std::int32_t> revKey{capGridId, capMove};
        auto revIt = ctx.dynPropRevTurnsByGridMp.find(revKey);
        if (revIt == ctx.dynPropRevTurnsByGridMp.end())
        {
            std::vector<std::vector<std::int32_t>> table(propCount);
            for (std::size_t pi = 0; pi < propCount; ++pi)
            {
                const std::array<TilePoint, 1> pt{m_input.properties[pi].tile};
                table[pi] = buildReverseTurnSteppedTurns(capGridId, pt, 0, 0, capMove);
            }
            revIt = ctx.dynPropRevTurnsByGridMp.emplace(revKey, std::move(table)).first;
        }
        const auto & revTable = revIt->second;
        const auto & lTmpl = m_input.templates[trTi];
        const auto & trGrid = m_input.grids[static_cast<std::size_t>(lTmpl.gridId)];
        const auto & cGrid = m_input.grids[static_cast<std::size_t>(capGridId)];
        const std::int32_t trMove = std::max<std::int32_t>(1, lTmpl.movementPoints);
        std::vector<std::vector<std::pair<TilePoint, std::int32_t>>> drops(propCount);
        for (int y = 0; y < m_input.height; ++y)
        {
            for (int x = 0; x < m_input.width; ++x)
            {
                const TilePoint d{x, y};
                if (!tileEnterable(trGrid, d) || !tileEnterable(cGrid, d))
                    continue;
                const std::size_t dIdx = cellIdxOf(d);
                const auto occupied = [&](std::size_t cell) {
                    return keepAlternativeDocks && cell < m_input.immobileFerryOccupancy.size() &&
                        m_input.immobileFerryOccupancy[cell] != FerryOccupant::Empty;
                };
                if (occupied(dIdx) || (!lTmpl.canUnloadAtCell.empty() &&
                    (dIdx >= lTmpl.canUnloadAtCell.size() || lTmpl.canUnloadAtCell[dIdx] == 0)))
                {
                    continue;
                }
                std::array<std::size_t, ENTRY_DIRECTION_COUNT> validU{};
                int validCount = 0;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector sv = entryStep(dir);
                    const TilePoint u{x + sv.dx, y + sv.dy};
                    if (u.x >= 0 && u.x < m_input.width && u.y >= 0 && u.y < m_input.height &&
                        tileEnterable(cGrid, u) && !occupied(cellIdxOf(u)) &&
                        (!keepAlternativeDocks || cGrid.cost(u.x, u.y, dir) > 0))
                    {
                        validU[static_cast<std::size_t>(validCount++)] = cellIdxOf(u);
                    }
                }
                if (validCount == 0)
                    continue;
                for (std::size_t pi = 0; pi < propCount; ++pi)
                {
                    const auto & rev = revTable[pi];
                    std::int32_t minWalkTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                    for (int k = 0; k < validCount; ++k)
                    {
                        const std::size_t uIdx = validU[static_cast<std::size_t>(k)];
                        if (uIdx < rev.size() && rev[uIdx] < minWalkTurns)
                            minWalkTurns = rev[uIdx];
                    }
                    if (minWalkTurns < UNIFIED_PROD_UNREACHABLE_TURNS &&
                        (!keepAlternativeDocks || minWalkTurns < m_input.horizonTurns))
                    {
                        const std::int32_t wt = std::max<std::int32_t>(0, minWalkTurns - 1);
                        drops[pi].emplace_back(d, wt);
                    }
                }
            }
        }
        std::map<std::size_t, std::vector<std::int32_t>> trRevByDrop;
        for (auto & list : drops)
        {
            if (list.size() <= 1)
                continue;
            std::ranges::sort(list, [](const auto & a, const auto & b) {
                return std::tuple{a.second, a.first.x, a.first.y} <
                       std::tuple{b.second, b.first.x, b.first.y};
            });
            if (keepAlternativeDocks)
                continue;
            std::vector<std::uint8_t> dom(list.size(), 0);
            std::vector<std::pair<TilePoint, std::int32_t>> kept;
            kept.reserve(list.size());
            for (std::size_t i = 0; i < list.size(); ++i)
            {
                if (dom[i] != 0)
                    continue;
                kept.push_back(list[i]);
                bool anyHigher = false;
                for (std::size_t j = i + 1; j < list.size(); ++j)
                {
                    if (dom[j] == 0 && list[j].second > list[i].second)
                    {
                        anyHigher = true;
                        break;
                    }
                }
                if (!anyHigher)
                    continue;
                const std::size_t iCell = cellIdxOf(list[i].first);
                auto rIt = trRevByDrop.find(iCell);
                if (rIt == trRevByDrop.end())
                {
                    const std::array<TilePoint, 1> pt{list[i].first};
                    rIt = trRevByDrop.emplace(
                        iCell, buildReverseTurnSteppedTurns(lTmpl.gridId, pt, 0, 0, trMove)).first;
                }
                const auto & d1Rev = rIt->second;
                if (d1Rev.size() < cells)
                    continue;
                for (std::size_t j = i + 1; j < list.size(); ++j)
                {
                    if (dom[j] != 0 || list[j].second <= list[i].second)
                        continue;
                    const std::int32_t sailDelta = d1Rev[cellIdxOf(list[j].first)];
                    if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    if (list[i].second + sailDelta <= list[j].second)
                        dom[j] = 1;
                }
            }
            list = std::move(kept);
        }
        return &cache.emplace(key, std::move(drops)).first->second;
    }

    void UnifiedProductionModel::chainLiveFerryCapperCaptures(
        LiveCapperFerryCtx & ctx, int startProp, std::int32_t startOwn,
        int capGrid, std::int32_t capMove, std::int32_t capRate)
    {
        auto & fast = *m_fast;
        FastCache::DynamicSnapshot & dyn = fast.editSnap();
        const std::size_t propCount = m_input.properties.size();
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);
        if (startProp < 0 || capGrid < 0 ||
            static_cast<std::size_t>(capGrid) >= fast.sc->propToPropByGrid.size() ||
            fast.sc->propToPropByGrid[static_cast<std::size_t>(capGrid)].empty())
        {
            return;
        }
        const auto & p2p = fast.sc->propToPropByGrid[static_cast<std::size_t>(capGrid)];
        const std::int32_t capTurns = std::max<std::int32_t>(
            1, (m_input.capturePointsToCapture + capRate - 1) / std::max<std::int32_t>(1, capRate));
        std::int32_t curT = startOwn;
        int curP = startProp;
        while (curT < H)
        {
            int nextP = -1;
            MilliFunds nextMarginal = 0;
            std::int32_t nextOwn = UNIFIED_PROD_UNREACHABLE_TURNS;
            for (std::size_t pi = 0; pi < propCount; ++pi)
            {
                const auto & pr = m_input.properties[pi];
                if (pr.blocked || isPropGuardedUncovered(pi, dyn.baseEnemyCoverage))
                    continue;
                const std::int32_t c = p2p[static_cast<std::size_t>(curP)][pi];
                if (c >= std::numeric_limits<std::int32_t>::max())
                    continue;
                const std::size_t prCell =
                    static_cast<std::size_t>(pr.tile.y) * static_cast<std::size_t>(m_input.width) +
                    static_cast<std::size_t>(pr.tile.x);
                const std::int32_t mt = exactMoveTurns(
                    capGrid, m_input.properties[static_cast<std::size_t>(curP)].tile,
                    prCell, std::max<std::int32_t>(1, capMove));
                if (mt >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    continue;
                const std::int32_t wt = std::max<std::int32_t>(0, mt - 1);
                const std::int32_t arrT = curT + wt;
                if (pr.owner == OwnerSign::Neutral && pr.enemyCapperTurn < UNIFIED_PROD_UNREACHABLE_TURNS &&
                    pr.enemyCapperTurn + 1 < arrT)
                {
                    continue;
                }
                const std::int32_t ownT = arrT + capTurns;
                const std::int32_t baseClaim = std::min(dyn.liveTransportClaimTurns[pi], ctx.liveWalkFloor[pi]);
                if (ownT >= H || ownT >= baseClaim)
                    continue;
                const MilliFunds m = std::max<MilliFunds>(
                    0, liveFerryPropValue(pi, ownT) - liveFerryPropValue(pi, baseClaim));
                if (m > nextMarginal || (m == nextMarginal && m > 0 && ownT < nextOwn))
                {
                    nextMarginal = m;
                    nextOwn = ownT;
                    nextP = static_cast<int>(pi);
                }
            }
            if (nextP < 0 || nextMarginal <= 0)
                break;
            dyn.liveTransportClaimTurns[static_cast<std::size_t>(nextP)] = nextOwn;
            curT = nextOwn;
            curP = nextP;
        }
    }

    void UnifiedProductionModel::recomputeDynPhaseLiveCapperFerry()
    {
        const std::size_t propCount = m_input.properties.size();
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);
        const auto & fast = *m_fast;

        // Pre-tabulate property streams before simulating live transport claims so existing transports conserve top targets.
        rebuildPropStreamTable(H);
        bool hasPrecomputedLiveClaims = false;
        for (const auto & prop : m_input.properties)
        {
            if (!prop.blocked && prop.claimedTurn < m_input.horizonTurns)
            {
                hasPrecomputedLiveClaims = true;
                break;
            }
        }
        LiveCapperFerryCtx ctx;
        ctx.liveWalkFloor.assign(propCount, H);
        for (std::size_t pi = 0; pi < propCount; ++pi)
        {
            std::int32_t wf = m_input.properties[pi].claimedTurn;
            if (wf >= m_input.horizonTurns)
                wf = H;
            if (!hasPrecomputedLiveClaims && pi < fast.liveCapperWalkFloor.size())
                wf = std::min(wf, fast.liveCapperWalkFloor[pi]);
            else if (wf >= m_input.horizonTurns && pi < fast.liveCapperWalkFloor.size() &&
                     fast.liveCapperWalkFloor[pi] < H)
            {
                wf = std::min(wf, std::max(m_input.horizonTurns, fast.liveCapperWalkFloor[pi]));
            }
            if (pi < fast.ownSiteCapperWalkFloorBase.size() &&
                fast.ownSiteCapperWalkFloorBase[pi] < UNIFIED_PROD_UNREACHABLE_TURNS)
            {
                wf = std::min(wf, fast.ownSiteCapperWalkFloorBase[pi]);
            }
            ctx.liveWalkFloor[pi] = wf;
        }

        // Exact multi-domain live transport delivery + conserved waiting/relay boarding slots for newly built cappers.
        ctx.liveCapperAssigned.assign(m_input.friendlyPassengers.size(), 0);
        for (std::size_t li = 0; li < m_input.friendlyPassengers.size(); ++li)
        {
            if (!m_input.friendlyPassengers[li].canCapture || m_input.friendlyPassengers[li].claimedOnFoot)
                ctx.liveCapperAssigned[li] = 1;
        }
        ctx.remainingLegacyCappers =
            m_input.friendlyPassengers.empty() ? std::max<std::int32_t>(0, m_input.friendlyCapperCount) : 0;

        // Process loaded transports first so their immediate cargo claims precede empty/relay allocation.
        std::vector<std::size_t> trOrder(m_input.friendlyTransports.size());
        for (std::size_t idx = 0; idx < trOrder.size(); ++idx)
            trOrder[idx] = idx;
        std::ranges::stable_sort(trOrder, [&](std::size_t a, std::size_t b) {
            const bool aLoaded = m_input.friendlyTransports[a].loadedCount > 0;
            const bool bLoaded = m_input.friendlyTransports[b].loadedCount > 0;
            return aLoaded > bLoaded;
        });

        for (const std::size_t trIdx : trOrder)
            processLiveTransportCapperFerry(ctx, trIdx);
        recomputeDynPhaseWaitingAndBoughtCappers(ctx);
    }

    void UnifiedProductionModel::processLiveTransportCapperFerry(
        LiveCapperFerryCtx & ctx, std::size_t trIdx)
    {
        auto & fast = *m_fast;
        FastCache::DynamicSnapshot & dyn = fast.editSnap();
        const std::size_t siteCount = fast.siteCount;
        const std::size_t tmplCount = fast.tmplCount;
        const std::size_t propCount = m_input.properties.size();
        const std::size_t gridCount = m_input.grids.size();
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);
        const std::size_t cells =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        const auto cellIdxOf = [&](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                   static_cast<std::size_t>(t.x);
        };
        const auto & liveTr = m_input.friendlyTransports[trIdx];
        if (liveTr.templateIndex < 0 || liveTr.templateIndex >= static_cast<int>(tmplCount) ||
            liveTr.loadingPlace <= 0)
        {
            return;
        }
        const std::size_t trTi = static_cast<std::size_t>(liveTr.templateIndex);
        const auto & lTmpl = m_input.templates[trTi];
        if (!lTmpl.isTransporter || lTmpl.movementPoints <= 0 ||
            lTmpl.gridId < 0 || lTmpl.gridId >= static_cast<int>(gridCount))
        {
            return;
        }
        const auto & trGrid = m_input.grids[static_cast<std::size_t>(lTmpl.gridId)];
        const std::int32_t trMove = std::max<std::int32_t>(1, lTmpl.movementPoints);
        const auto canLoadCellLive = [&](TilePoint t) -> bool {
            if (!tileEnterable(trGrid, t))
                return false;
            const std::size_t idx = cellIdxOf(t);
            return lTmpl.canLoadAtCell.empty() ||
                   (idx < lTmpl.canLoadAtCell.size() && lTmpl.canLoadAtCell[idx] != 0);
        };
        const std::vector<std::int32_t> * trFromLivePtr = nullptr;
        TilePoint effTrTile = liveTr.tile;
        if (effTrTile != INVALID_TILE && effTrTile.x >= 0 && effTrTile.x < m_input.width &&
            effTrTile.y >= 0 && effTrTile.y < m_input.height)
        {
            trFromLivePtr = getTileForward(lTmpl.gridId, effTrTile);
        }
        if (trFromLivePtr == nullptr || trFromLivePtr->size() < cells)
            return;
                const auto & trFromLive = *trFromLivePtr;

                const std::int32_t repCapTi =
                    trTi < fast.sc->bestCapTiByTrTmpl.size() ? fast.sc->bestCapTiByTrTmpl[trTi] : -1;
                const std::int32_t loadedCappers = (liveTr.loadedCapperCount >= 0)
                    ? std::min<std::int32_t>(std::max<std::int32_t>(0, liveTr.loadedCount), liveTr.loadedCapperCount)
                    : std::max<std::int32_t>(0, liveTr.loadedCount);
                const std::int32_t freeSlots = std::max<std::int32_t>(0, liveTr.loadingPlace - liveTr.loadedCount);

                struct MatchedPassenger
                {
                    int capGridId{-1};
                    std::int32_t capMove{1};
                    std::int32_t capRate{static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP)};
                    std::vector<std::tuple<TilePoint, const std::vector<std::int32_t> *, std::int32_t>> departFwds;
                };
                std::vector<MatchedPassenger> matchedOnMap;
                if (freeSlots > 0 && !m_input.friendlyPassengers.empty())
                {
                    struct PassCand
                    {
                        std::size_t li{0};
                        std::int32_t bestSailBase{UNIFIED_PROD_UNREACHABLE_TURNS};
                        std::vector<std::pair<TilePoint, std::int32_t>> embarks;
                    };
                    std::vector<PassCand> cands;
                    for (std::size_t li = 0; li < m_input.friendlyPassengers.size(); ++li)
                    {
                        if (ctx.liveCapperAssigned[li] != 0)
                            continue;
                        const auto & lp = m_input.friendlyPassengers[li];
                        if (!lp.canCapture || lp.gridId < 0 || lp.gridId >= static_cast<int>(gridCount) ||
                            lp.movementPoints <= 0 || lp.tile == INVALID_TILE)
                        {
                            continue;
                        }
                        if (lp.templateIndex >= 0 && !canTransportCarryTemplate(lTmpl, lp.templateIndex))
                            continue;
                        const auto * pFwdPtr = getTileForward(lp.gridId, lp.tile);
                        if (pFwdPtr == nullptr || pFwdPtr->size() < cells)
                            continue;
                        const auto & pFwd = *pFwdPtr;
                        const auto & pGrid = m_input.grids[static_cast<std::size_t>(lp.gridId)];
                        const std::int32_t pMove = std::max<std::int32_t>(1, lp.movementPoints);
                        PassCand pc;
                        pc.li = li;
                        for (int y = 0; y < m_input.height; ++y)
                        {
                            for (int x = 0; x < m_input.width; ++x)
                            {
                                const TilePoint e{x, y};
                                if (!canLoadCellLive(e) || !tileEnterable(pGrid, e))
                                    continue;
                                const std::size_t eIdx = cellIdxOf(e);
                                const std::int32_t trMoveToE = exactMoveTurns(
                                    lTmpl.gridId, liveTr.tile, eIdx, trMove, &trFromLive);
                                const std::int32_t rawCapToE = exactMoveTurns(
                                    lp.gridId, lp.tile, eIdx, pMove, &pFwd);
                                if (trMoveToE >= UNIFIED_PROD_UNREACHABLE_TURNS ||
                                    rawCapToE >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                {
                                    continue;
                                }
                                const std::int32_t capMoveToE = std::max<std::int32_t>(1, rawCapToE);
                                const std::int32_t boardDay = std::max(trMoveToE, capMoveToE);
                                const bool trMovedOnBoard = (trMoveToE > 0 && trMoveToE == boardDay);
                                const std::int32_t sailBase = boardDay + (trMovedOnBoard ? 1 : 0);
                                if (sailBase < H)
                                {
                                    pc.embarks.emplace_back(e, sailBase);
                                    pc.bestSailBase = std::min(pc.bestSailBase, sailBase);
                                }
                            }
                        }
                        if (!pc.embarks.empty())
                            cands.push_back(std::move(pc));
                    }
                    std::ranges::sort(cands, [](const PassCand & a, const PassCand & b) {
                        return std::tuple{a.bestSailBase, a.li} < std::tuple{b.bestSailBase, b.li};
                    });
                    for (auto & pc : cands)
                    {
                        if (static_cast<std::int32_t>(matchedOnMap.size()) >= freeSlots)
                            break;
                        ctx.liveCapperAssigned[pc.li] = 1;
                        std::ranges::sort(pc.embarks, [](const auto & a, const auto & b) {
                            return std::tuple{a.second, a.first.x, a.first.y} <
                                   std::tuple{b.second, b.first.x, b.first.y};
                        });
                        MatchedPassenger mp;
                        const auto & lp = m_input.friendlyPassengers[pc.li];
                        mp.capGridId = lp.gridId;
                        mp.capMove = std::max<std::int32_t>(1, lp.movementPoints);
                        mp.capRate = std::max<std::int32_t>(
                            1, lp.captureRate > 0 ? lp.captureRate : static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP));
                        std::vector<std::uint8_t> dom(pc.embarks.size(), 0);
                        for (std::size_t i = 0; i < pc.embarks.size(); ++i)
                        {
                            if (dom[i] != 0)
                                continue;
                            const auto * ef = getTileForward(lTmpl.gridId, pc.embarks[i].first);
                            if (ef == nullptr || ef->size() < cells)
                                continue;
                            mp.departFwds.emplace_back(pc.embarks[i].first, ef, pc.embarks[i].second);
                            for (std::size_t j = i + 1; j < pc.embarks.size(); ++j)
                            {
                                if (dom[j] != 0 || pc.embarks[j].second <= pc.embarks[i].second)
                                    continue;
                                const std::int32_t sailDelta = exactMoveTurns(
                                    lTmpl.gridId, pc.embarks[i].first, cellIdxOf(pc.embarks[j].first), trMove, ef);
                                if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                if (pc.embarks[i].second + sailDelta <= pc.embarks[j].second)
                                    dom[j] = 1;
                            }
                        }
                        if (!mp.departFwds.empty())
                            matchedOnMap.push_back(std::move(mp));
                    }
                }
                const std::int32_t legacyFill =
                    (m_input.friendlyPassengers.empty() && freeSlots > 0)
                        ? std::min<std::int32_t>(freeSlots, ctx.remainingLegacyCappers)
                        : 0;
                ctx.remainingLegacyCappers = std::max<std::int32_t>(0, ctx.remainingLegacyCappers - legacyFill);
                const std::int32_t onMapFill = static_cast<std::int32_t>(matchedOnMap.size()) + legacyFill;
                const std::int32_t unfilledSlots = std::max<std::int32_t>(0, freeSlots - onMapFill);

                std::int32_t maxDischargeUnloadDay = 0;
                TilePoint lastDropTile = INVALID_TILE;

                // 1) Deliver already-loaded cappers directly from liveTr.tile (fresh on Day 1), preserving distinct cargo profiles.
                if (loadedCappers > 0)
                {
                    std::vector<ProductionLoadedCapperProfile> cargoProfiles;
                    if (!liveTr.loadedCappers.empty())
                    {
                        cargoProfiles = liveTr.loadedCappers;
                    }
                    else
                    {
                        int capGrid = liveTr.loadedCapperGridId;
                        std::int32_t capMove = liveTr.loadedCapperMove;
                        std::int32_t capRate = liveTr.loadedCapperRate;
                        if ((capGrid < 0 || capMove <= 0) && repCapTi >= 0)
                        {
                            const auto & rep = m_input.templates[static_cast<std::size_t>(repCapTi)];
                            capGrid = rep.gridId;
                            capMove = std::max<std::int32_t>(1, rep.movementPoints);
                            capRate = std::max<std::int32_t>(
                                1, rep.captureRate > 0 ? rep.captureRate : static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP));
                        }
                        cargoProfiles.assign(
                            static_cast<std::size_t>(loadedCappers),
                            ProductionLoadedCapperProfile{capGrid, capMove, capRate});
                    }
                    for (const auto & prof : cargoProfiles)
                    {
                        int capGrid = prof.gridId;
                        std::int32_t capMove = prof.movementPoints;
                        std::int32_t capRate = prof.captureRate;
                        if ((capGrid < 0 || capMove <= 0) && repCapTi >= 0)
                        {
                            const auto & rep = m_input.templates[static_cast<std::size_t>(repCapTi)];
                            capGrid = rep.gridId;
                            capMove = std::max<std::int32_t>(1, rep.movementPoints);
                            capRate = std::max<std::int32_t>(
                                1, rep.captureRate > 0 ? rep.captureRate : static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP));
                        }
                        const auto * dropsPtr = getCapperTransportDrops(ctx, trTi, capGrid, capMove);
                        if (dropsPtr == nullptr)
                            continue;
                        const auto & drops = *dropsPtr;
                        const std::int32_t capTurns = std::max<std::int32_t>(
                            1, (m_input.capturePointsToCapture + capRate - 1) / std::max<std::int32_t>(1, capRate));
                        {
                            int bestPi = -1;
                            MilliFunds bestMarginal = 0;
                            std::int32_t bestOwn = UNIFIED_PROD_UNREACHABLE_TURNS;
                            std::int32_t bestUnloadDay = 0;
                            TilePoint bestDrop = INVALID_TILE;
                            for (std::size_t pi = 0; pi < propCount; ++pi)
                            {
                                const auto & pr = m_input.properties[pi];
                                if (pr.blocked || drops[pi].empty() ||
                                    isPropGuardedUncovered(pi, dyn.baseEnemyCoverage))
                                {
                                    continue;
                                }
                                std::int32_t bestPropArr = UNIFIED_PROD_UNREACHABLE_TURNS;
                                std::int32_t propUnloadDay = 0;
                                TilePoint propDrop = INVALID_TILE;
                                for (const auto & [dTile, walkTurns] : drops[pi])
                                {
                                    const std::size_t dIdx = cellIdxOf(dTile);
                                    const std::int32_t rawSail = exactMoveTurns(
                                        lTmpl.gridId, liveTr.tile, dIdx, trMove, &trFromLive);
                                    if (rawSail >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    {
                                        continue;
                                    }
                                    const std::int32_t sailT = std::max<std::int32_t>(1, rawSail);
                                    const std::int32_t arrT = sailT + 1 + walkTurns;
                                    if (arrT < bestPropArr)
                                    {
                                        bestPropArr = arrT;
                                        propUnloadDay = sailT;
                                        propDrop = dTile;
                                    }
                                }
                                if (bestPropArr >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                if (pr.owner == OwnerSign::Neutral &&
                                    pr.enemyCapperTurn < UNIFIED_PROD_UNREACHABLE_TURNS &&
                                    pr.enemyCapperTurn + 1 < bestPropArr)
                                {
                                    continue;
                                }
                                const std::int32_t ownT = bestPropArr + capTurns;
                                const std::int32_t baseClaim =
                                    std::min(dyn.liveTransportClaimTurns[pi], ctx.liveWalkFloor[pi]);
                                if (ownT >= H || ownT >= baseClaim)
                                    continue;
                                const MilliFunds marginal = std::max<MilliFunds>(
                                    0, liveFerryPropValue(pi, ownT) - liveFerryPropValue(pi, baseClaim));
                                if (marginal > bestMarginal || (marginal == bestMarginal && marginal > 0 && ownT < bestOwn))
                                {
                                    bestMarginal = marginal;
                                    bestOwn = ownT;
                                    bestPi = static_cast<int>(pi);
                                    bestUnloadDay = propUnloadDay;
                                    bestDrop = propDrop;
                                }
                            }
                            if (bestPi < 0 || bestMarginal <= 0)
                                break;
                            dyn.liveTransportClaimTurns[static_cast<std::size_t>(bestPi)] = bestOwn;
                            if (bestUnloadDay >= maxDischargeUnloadDay)
                            {
                                maxDischargeUnloadDay = bestUnloadDay;
                                lastDropTile = bestDrop;
                            }
                            chainLiveFerryCapperCaptures(ctx, bestPi, bestOwn, capGrid, capMove, capRate);
                        }
                    }
                }

                // 2) Deliver unassigned on-map live cappers matched to liveTr.
                for (const auto & mp : matchedOnMap)
                {
                    const auto * dropsPtr = getCapperTransportDrops(ctx, trTi, mp.capGridId, mp.capMove);
                    if (dropsPtr == nullptr)
                        continue;
                    const auto & drops = *dropsPtr;
                    const std::int32_t capTurns = std::max<std::int32_t>(
                        1, (m_input.capturePointsToCapture + mp.capRate - 1) / std::max<std::int32_t>(1, mp.capRate));
                    int bestPi = -1;
                    MilliFunds bestMarginal = 0;
                    std::int32_t bestOwn = UNIFIED_PROD_UNREACHABLE_TURNS;
                    std::int32_t bestUnloadDay = 0;
                    TilePoint bestDrop = INVALID_TILE;
                    for (std::size_t pi = 0; pi < propCount; ++pi)
                    {
                        const auto & pr = m_input.properties[pi];
                        if (pr.blocked || drops[pi].empty() ||
                            isPropGuardedUncovered(pi, dyn.baseEnemyCoverage))
                        {
                            continue;
                        }
                        std::int32_t bestPropArr = UNIFIED_PROD_UNREACHABLE_TURNS;
                        std::int32_t propUnloadDay = 0;
                        TilePoint propDrop = INVALID_TILE;
                        for (const auto & [emTile, ef, sailBase] : mp.departFwds)
                        {
                            for (const auto & [dTile, walkTurns] : drops[pi])
                            {
                                const std::size_t dIdx = cellIdxOf(dTile);
                                const std::int32_t rawSail = exactMoveTurns(
                                    lTmpl.gridId, emTile, dIdx, trMove, ef);
                                if (rawSail >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                const std::int32_t sailT = std::max<std::int32_t>(1, rawSail);
                                const std::int32_t arrT = sailBase + sailT + walkTurns;
                                if (arrT < bestPropArr)
                                {
                                    bestPropArr = arrT;
                                    propUnloadDay = sailBase + sailT - 1;
                                    propDrop = dTile;
                                }
                            }
                        }
                        if (bestPropArr >= UNIFIED_PROD_UNREACHABLE_TURNS)
                            continue;
                        if (pr.owner == OwnerSign::Neutral &&
                            pr.enemyCapperTurn < UNIFIED_PROD_UNREACHABLE_TURNS &&
                            pr.enemyCapperTurn + 1 < bestPropArr)
                        {
                            continue;
                        }
                        const std::int32_t ownT = bestPropArr + capTurns;
                        const std::int32_t baseClaim =
                            std::min(dyn.liveTransportClaimTurns[pi], ctx.liveWalkFloor[pi]);
                        if (ownT >= H || ownT >= baseClaim)
                            continue;
                        const MilliFunds marginal = std::max<MilliFunds>(
                            0, liveFerryPropValue(pi, ownT) - liveFerryPropValue(pi, baseClaim));
                        if (marginal > bestMarginal || (marginal == bestMarginal && marginal > 0 && ownT < bestOwn))
                        {
                            bestMarginal = marginal;
                            bestOwn = ownT;
                            bestPi = static_cast<int>(pi);
                            bestUnloadDay = propUnloadDay;
                            bestDrop = propDrop;
                        }
                    }
                    if (bestPi < 0 || bestMarginal <= 0)
                        continue;
                    dyn.liveTransportClaimTurns[static_cast<std::size_t>(bestPi)] = bestOwn;
                    if (bestUnloadDay >= maxDischargeUnloadDay)
                    {
                        maxDischargeUnloadDay = bestUnloadDay;
                        lastDropTile = bestDrop;
                    }
                    chainLiveFerryCapperCaptures(ctx, bestPi, bestOwn, mp.capGridId, mp.capMove, mp.capRate);
                }

                // 3) Legacy synthetic fallback when friendlyPassengers is empty (only friendlyCapperCount set).
                if (legacyFill > 0 && repCapTi >= 0)
                {
                    int bestSite = -1;
                    std::int32_t bestLegs = 0;
                    for (std::size_t si = 0; si < siteCount; ++si)
                    {
                        if (m_input.sites[si].owner != OwnerSign::Ours)
                            continue;
                        const auto & tsd = dyn.transportBySiteTmpl[si * tmplCount + trTi];
                        if (static_cast<std::int32_t>(tsd.capperLegs.size()) > bestLegs)
                        {
                            bestLegs = static_cast<std::int32_t>(tsd.capperLegs.size());
                            bestSite = static_cast<int>(si);
                        }
                    }
                    if (bestSite >= 0)
                    {
                        const auto & tsd = dyn.transportBySiteTmpl[static_cast<std::size_t>(bestSite) * tmplCount + trTi];
                        for (std::int32_t trip = 0; trip < legacyFill; ++trip)
                        {
                            int bestPi = -1;
                            MilliFunds bestMarginal = 0;
                            std::int32_t bestOwn = UNIFIED_PROD_UNREACHABLE_TURNS;
                            int bestCapGrid = -1;
                            std::int32_t bestCapMove = 1;
                            std::int32_t bestCapRate = static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP);
                            for (const auto & leg : tsd.capperLegs)
                            {
                                const std::size_t pi = static_cast<std::size_t>(leg.propIdx);
                                if (pi >= propCount || m_input.properties[pi].blocked ||
                                    isPropGuardedUncovered(pi, dyn.baseEnemyCoverage))
                                {
                                    continue;
                                }
                                const std::int32_t capTurns = std::max<std::int32_t>(
                                    1, (m_input.capturePointsToCapture + leg.capperRate - 1) / leg.capperRate);
                                const std::int32_t ownT = std::max<std::int32_t>(1, leg.arriveTurns - 1) + capTurns;
                                const std::int32_t baseClaim =
                                    std::min(dyn.liveTransportClaimTurns[pi], ctx.liveWalkFloor[pi]);
                                if (ownT >= H || ownT >= baseClaim)
                                    continue;
                                const MilliFunds marginal = std::max<MilliFunds>(
                                    0, liveFerryPropValue(pi, ownT) - liveFerryPropValue(pi, baseClaim));
                                if (marginal > bestMarginal || (marginal == bestMarginal && marginal > 0 && ownT < bestOwn))
                                {
                                    bestMarginal = marginal;
                                    bestOwn = ownT;
                                    bestPi = leg.propIdx;
                                    bestCapGrid = leg.capperGridId;
                                    bestCapMove = leg.capperMove;
                                    bestCapRate = leg.capperRate;
                                }
                            }
                            if (bestPi < 0 || bestMarginal <= 0)
                                break;
                            dyn.liveTransportClaimTurns[static_cast<std::size_t>(bestPi)] = bestOwn;
                            chainLiveFerryCapperCaptures(ctx, bestPi, bestOwn, bestCapGrid, bestCapMove, bestCapRate);
                        }
                    }
                }

                // 4) Register conserved waiting or post-discharge relay slots for newly built cappers across all domains.
                TilePoint boardStartTile = INVALID_TILE;
                std::int32_t boardStartDelay = 0;
                std::int32_t boardSlots = 0;
                if (unfilledSlots > 0 && liveTr.loadedCount == 0 && onMapFill == 0)
                {
                    boardStartTile = effTrTile;
                    boardStartDelay = 0;
                    boardSlots = unfilledSlots;
                }
                else if (maxDischargeUnloadDay > 0 && maxDischargeUnloadDay < H - 2 &&
                         lastDropTile != INVALID_TILE)
                {
                    boardStartTile = lastDropTile;
                    boardStartDelay = maxDischargeUnloadDay;
                    boardSlots = liveTr.loadingPlace;
                }
                else if (unfilledSlots > 0)
                {
                    if (liveTr.loadedCount <= 0)
                    {
                        boardStartTile = effTrTile;
                        boardStartDelay = 0;
                        boardSlots = unfilledSlots;
                    }
                    else
                    {
                        const NearestUnloadDrop drop = findNearestUnloadDrop(
                            *this, m_input, lTmpl, trGrid, effTrTile, trFromLive);
                        if (drop.tile != INVALID_TILE && drop.outTurns < H)
                        {
                            boardStartTile = drop.tile;
                            boardStartDelay = drop.outTurns;
                            boardSlots = unfilledSlots;
                        }
                    }
                }
                if (boardSlots > 0 && boardStartTile != INVALID_TILE)
                {
                    const int slotStart = dyn.totalWaitingLiveTransportSlots;
                    const int slotCount = boardSlots;
                    dyn.totalWaitingLiveTransportSlots += boardSlots;
                    ctx.waitingLiveSources.push_back(LiveCapperFerryCtx::WaitingSource{
                        trTi, boardStartTile, boardStartDelay, slotStart, slotCount});
                }
    }

    void UnifiedProductionModel::recomputeDynPhaseWaitingAndBoughtCappers(LiveCapperFerryCtx & ctx)
    {
        auto & fast = *m_fast;
        FastCache::DynamicSnapshot & dyn = fast.editSnap();
        const std::size_t siteCount = fast.siteCount;
        const std::size_t tmplCount = fast.tmplCount;
        const std::size_t propCount = m_input.properties.size();
        const std::size_t gridCount = m_input.grids.size();
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);
        const std::size_t cells =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        const auto cellIdxOf = [&](TilePoint t) -> std::size_t {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                   static_cast<std::size_t>(t.x);
        };

            const auto quoteBoardingLegs = [&](const LiveCapperFerryCtx::WaitingSource & wt,
                                               bool purchased, bool sourceOwned) {
                bool added = false;
                const auto & lTmpl = m_input.templates[wt.trTmplIdx];
                const auto & trGrid = m_input.grids[static_cast<std::size_t>(lTmpl.gridId)];
                const std::int32_t trMove = std::max<std::int32_t>(1, lTmpl.movementPoints);
                const auto * trFwdPtr = getTileForward(lTmpl.gridId, wt.startTile);
                if (trFwdPtr == nullptr || trFwdPtr->size() < cells)
                    return false;
                const auto & trFwd = *trFwdPtr;
                const auto canLoadCellWt = [&](TilePoint t) -> bool {
                    if (!tileEnterable(trGrid, t))
                        return false;
                    const std::size_t idx = cellIdxOf(t);
                    return lTmpl.canLoadAtCell.empty() ||
                           (idx < lTmpl.canLoadAtCell.size() && lTmpl.canLoadAtCell[idx] != 0);
                };
                for (std::size_t si = 0; si < siteCount; ++si)
                {
                    const auto & ownSite = m_input.sites[si];
                    if ((ownSite.owner != OwnerSign::Ours && (!purchased || !sourceOwned)) ||
                        (purchased && ownSite.tile == wt.startTile))
                        continue;
                    for (const int cti : ownSite.buildableTemplateIndices)
                    {
                        if (cti < 0 || cti >= static_cast<int>(tmplCount))
                            continue;
                        const auto & cTmpl = m_input.templates[static_cast<std::size_t>(cti)];
                        if (!cTmpl.canCapture || cTmpl.gridId < 0 || cTmpl.gridId >= static_cast<int>(gridCount) ||
                            cTmpl.movementPoints <= 0 || !canTransportCarryTemplate(lTmpl, cti))
                        {
                            continue;
                        }
                        const auto * cFwdPtr = getSiteForward(cTmpl.gridId, static_cast<int>(si));
                        if (cFwdPtr == nullptr || cFwdPtr->size() < cells)
                            continue;
                        const auto & cFwd = *cFwdPtr;
                        const auto & cGrid = m_input.grids[static_cast<std::size_t>(cTmpl.gridId)];
                        const std::int32_t capMove = std::max<std::int32_t>(1, cTmpl.movementPoints);
                        const std::int32_t capRate = std::max<std::int32_t>(
                            1, cTmpl.captureRate > 0 ? cTmpl.captureRate : static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP));
                        const std::int32_t capTurns = std::max<std::int32_t>(
                            1, (m_input.capturePointsToCapture + capRate - 1) / capRate);
                        const auto * dropsPtr = getCapperTransportDrops(ctx, wt.trTmplIdx, cTmpl.gridId, capMove, purchased);
                        if (dropsPtr == nullptr)
                            continue;
                        const auto & drops = *dropsPtr;

                        struct WtEmbark
                        {
                            TilePoint tile{INVALID_TILE};
                            std::int32_t sailBase{UNIFIED_PROD_UNREACHABLE_TURNS};
                        };
                        std::vector<WtEmbark> embarks;
                        for (int y = 0; y < m_input.height; ++y)
                        {
                            for (int x = 0; x < m_input.width; ++x)
                            {
                                const TilePoint e{x, y};
                                if (!canLoadCellWt(e) || !tileEnterable(cGrid, e))
                                    continue;
                                const std::size_t eIdx = cellIdxOf(e);
                                if (purchased && eIdx < m_input.immobileFerryOccupancy.size() &&
                                    m_input.immobileFerryOccupancy[eIdx] != FerryOccupant::Empty)
                                    continue;
                                const std::int32_t rawTrToE = exactMoveTurns(
                                    lTmpl.gridId, wt.startTile, eIdx, trMove, &trFwd);
                                const std::int32_t rawCapToE = exactMoveTurns(
                                    cTmpl.gridId, ownSite.tile, eIdx, capMove, &cFwd);
                                if (rawTrToE >= UNIFIED_PROD_UNREACHABLE_TURNS ||
                                    rawCapToE >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                {
                                    continue;
                                }
                                const std::int32_t trMoveToE = wt.startDelay + rawTrToE;
                                const std::int32_t capMoveToE = std::max<std::int32_t>(1, rawCapToE);
                                const std::int32_t boardDay = std::max(trMoveToE, capMoveToE);
                                const bool trMovedOnBoard = (trMoveToE > 0 && trMoveToE == boardDay);
                                const std::int32_t sailBase = boardDay + (trMovedOnBoard ? 1 : 0);
                                if (sailBase + !purchased < H)
                                    embarks.push_back({e, sailBase});
                            }
                        }
                        if (embarks.empty())
                            continue;
                        std::ranges::sort(embarks, [](const WtEmbark & a, const WtEmbark & b) {
                            return std::tuple{a.sailBase, a.tile.x, a.tile.y} <
                                   std::tuple{b.sailBase, b.tile.x, b.tile.y};
                        });
                        std::vector<std::tuple<TilePoint, const std::vector<std::int32_t> *, std::int32_t>> departFwds;
                        FastCache::DynamicSnapshot::FerryStopRow paidEmbarks;
                        std::vector<PaidFerryDockLabel> paidArrival;
                        if (purchased)
                        {
                            paidEmbarks.reserve(embarks.size());
                            for (const auto & embark : embarks)
                                paidEmbarks.emplace_back(embark.tile, embark.sailBase);
                            paidArrival = buildOptimisticPaidFerryDockField(trGrid, paidEmbarks, trMove, H);
                        }
                        else
                        {
                            departFwds.reserve(embarks.size());
                            std::vector<std::uint8_t> dom(embarks.size(), 0);
                            for (std::size_t i = 0; i < embarks.size(); ++i)
                            {
                                if (dom[i] != 0)
                                    continue;
                                const auto * ef = getTileForward(lTmpl.gridId, embarks[i].tile);
                                if (ef == nullptr || ef->size() < cells)
                                    continue;
                                departFwds.emplace_back(embarks[i].tile, ef, embarks[i].sailBase);
                                for (std::size_t j = i + 1; j < embarks.size(); ++j)
                                {
                                    if (dom[j] != 0 || embarks[j].sailBase <= embarks[i].sailBase)
                                        continue;
                                    const std::int32_t sailDelta = exactMoveTurns(
                                        lTmpl.gridId, embarks[i].tile, cellIdxOf(embarks[j].tile), trMove, ef);
                                    if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                        continue;
                                    if (embarks[i].sailBase + sailDelta <= embarks[j].sailBase)
                                        dom[j] = 1;
                                }
                            }
                            if (departFwds.empty())
                                continue;
                        }
                        auto & boarding = purchased ? dyn.boughtTransportBySiteCapTmpl : dyn.waitingTransportBySiteCapTmpl;
                        auto & outLegs = boarding[si * tmplCount + static_cast<std::size_t>(cti)];
                        auto paidEmbarksRow = std::numeric_limits<std::size_t>::max();
                        for (std::size_t pi = 0; pi < propCount; ++pi)
                        {
                            const auto & claim = m_input.properties[pi];
                            if (claim.blocked || (claim.owner == OwnerSign::Ours && !claim.singleTurnStepActivate) || drops[pi].empty())
                                continue;
                            std::int32_t bestArrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                            TilePoint bestEmbark = INVALID_TILE;
                            TilePoint bestDock = INVALID_TILE;
                            if (purchased)
                            {
                                for (const auto & [dock, walk] : drops[pi])
                                {
                                    const auto & dockLabel = paidArrival[cellIdxOf(dock)];
                                    if (dockLabel.unloadLowerBound >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                        continue;
                                    const auto arrive = dockLabel.unloadLowerBound + 1 + walk;
                                    if (arrive < bestArrive)
                                    {
                                        bestArrive = arrive;
                                        bestEmbark = dockLabel.embark;
                                        bestDock = dock;
                                    }
                                }
                            }
                            for (const auto & [emTile, ef, sailBase] : departFwds)
                            {
                                for (const auto & [dTile, walkTurns] : drops[pi])
                                {
                                    const std::size_t dIdx = cellIdxOf(dTile);
                                    const std::int32_t rawSail = exactMoveTurns(
                                        lTmpl.gridId, emTile, dIdx, trMove, ef);
                                    if (rawSail >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                        continue;
                                    const std::int32_t sailT = std::max<std::int32_t>(1, rawSail);
                                    const auto arrive = sailBase + sailT + walkTurns;
                                    if (arrive < bestArrive)
                                    {
                                        bestArrive = arrive;
                                        bestEmbark = emTile;
                                        bestDock = dTile;
                                    }
                                }
                            }
                            const auto & prop = m_input.properties[pi];
                            const auto arriveLowerBound = bestArrive -
                                (purchased && lTmpl.refreshesTransportPassengersAtDawn &&
                                 cTmpl.preservesPassengerActivationAtDawn);
                            const auto ownTurn = arriveLowerBound + (prop.singleTurnStepActivate ? 0 : capTurns);
                            if (bestArrive >= UNIFIED_PROD_UNREACHABLE_TURNS || ownTurn >= H)
                                continue;
                            const std::int32_t footMv = travelTurnsSiteToProp(static_cast<int>(si), static_cast<int>(pi), cTmpl);
                            const std::int32_t footArrive = footMv >= UNIFIED_PROD_UNREACHABLE_TURNS
                                ? UNIFIED_PROD_UNREACHABLE_TURNS : std::max<std::int32_t>(1, footMv);
                            if (purchased || arriveLowerBound < footArrive)
                            {
                                if (purchased && paidEmbarksRow == std::numeric_limits<std::size_t>::max())
                                {
                                    paidEmbarksRow = dyn.paidFerryEmbarks.size();
                                    dyn.paidFerryEmbarks.push_back(std::move(paidEmbarks));
                                }
                                outLegs.push_back(FastCache::WaitingTransportBoardingLeg{
                                    static_cast<std::int32_t>(pi), bestArrive, cTmpl.gridId, capMove,
                                    wt.slotStart, wt.slotCount, purchased ? static_cast<int>(wt.trTmplIdx) : -1,
                                    wt.startTile, bestEmbark, bestDock, paidEmbarksRow});
                                added = true;
                            }
                        }
                    }
                }
                return added;
            };
            for (const auto & source : ctx.waitingLiveSources)
                quoteBoardingLegs(source, false, true);

            // An opening purchase uses its own hull and capper paths to a shared embark tile.
            auto nextBoughtCapperSourceBit = static_cast<std::ptrdiff_t>(dyn.totalWaitingLiveTransportSlots);
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                const auto & site = m_input.sites[si];
                if (site.tile == INVALID_TILE)
                    continue;
                for (const int ti : site.buildableTemplateIndices)
                {
                    if (ti < 0 || static_cast<std::size_t>(ti) >= tmplCount)
                        continue;
                    const auto & unit = m_input.templates[static_cast<std::size_t>(ti)];
                    if (!unit.isTransporter || unit.loadingPlace <= 0 || unit.movementPoints <= 0 ||
                        unit.gridId < 0 || static_cast<std::size_t>(unit.gridId) >= gridCount)
                        continue;
                    const auto seats = static_cast<int>(std::min<std::size_t>(unit.loadingPlace, siteCount - 1));
                    if (seats == 0)
                        continue;
                    const LiveCapperFerryCtx::WaitingSource source{
                        static_cast<std::size_t>(ti), site.tile, 0, nextBoughtCapperSourceBit + 1, seats};
                    if (!quoteBoardingLegs(source, true, site.owner == OwnerSign::Ours))
                        continue;
                    auto & route = dyn.transportBySiteTmpl[si * tmplCount + static_cast<std::size_t>(ti)];
                    route.boughtCapperSourceBit = nextBoughtCapperSourceBit;
                    route.boughtCapperSeatCount = seats;
                    nextBoughtCapperSourceBit += 1 + static_cast<std::ptrdiff_t>(seats);
                }
            }
    }

    bool UnifiedProductionInternalAccess::surplusWorkExhausted(const UnifiedProductionModel & m) noexcept
    {
        return m.m_fast != nullptr && m.m_fast->surplusWorkExhausted;
    }

    std::int64_t UnifiedProductionInternalAccess::surplusMinWorkBudget(const UnifiedProductionModel & m) noexcept
    {
        return m.m_fast != nullptr ? m.m_fast->surplusMinWorkBudget : 0;
    }

    MilliFunds UnifiedProductionInternalAccess::evaluateSitesSurplusWith(
        const UnifiedProductionModel & m, std::span<const int> sites, MilliFunds budget,
        const std::vector<double> & cov, const std::vector<std::int32_t> & claims,
        std::int64_t workBudget, std::int64_t * workUsedOut, bool * budgetExhaustedOut)
    {
        if (sites.empty() || budget <= 0)
            return 0;
        const auto initOutcome = m.initialProductionState(budget, cov, claims);
        const auto st = m.searchStateFromOutcome(initOutcome);
        return m.evaluateSingleTurnGreedy(
                    sites, budget, 0, st, true, true, true, false, workBudget, budgetExhaustedOut, workUsedOut)
            .utility;
    }

    MilliFunds UnifiedProductionInternalAccess::evaluateSitesMultiWavePerWaveSurplus(
        const UnifiedProductionModel & m, std::span<const int> sites, MilliFunds waveBudget,
        std::int32_t maxWaves, const std::vector<double> & cov, const std::vector<std::int32_t> & claims,
        std::int64_t workBudget, std::int64_t * workUsedOut, bool * budgetExhaustedOut)
    {
        if (sites.empty() || waveBudget <= 0 || maxWaves <= 0)
            return 0;
        const std::int32_t H = std::max<std::int32_t>(1, m.m_input.horizonTurns);
        const std::int32_t numWaves = std::clamp<std::int32_t>(maxWaves, 1, std::max<std::int32_t>(1, H - 1));
        auto outcome = m.initialProductionState(0, cov, claims);
        MilliFunds weightedSum = 0;
        MilliFunds weightSum = 0;
        std::int64_t localUsed = 0;
        for (std::int32_t w = 0; w < numWaves; ++w)
        {
            const std::int32_t remTurns = std::max<std::int32_t>(1, H - w);
            const MilliFunds budgetW = outcome.remainingFunds + waveBudget;
            const auto st = m.searchStateFromOutcome(outcome);
            const std::int64_t waveShare = workBudget > 0
                ? std::max<std::int64_t>(0, workBudget - localUsed) : 0;
            if (workBudget > 0 && waveShare <= 0)
            {
                if (budgetExhaustedOut != nullptr)
                    *budgetExhaustedOut = true;
                break;
            }
            bool waveExhausted = false;
            auto waveOut = m.evaluateSingleTurnGreedy(
                sites, budgetW, w, st, false, true, false, true, waveShare, &waveExhausted, &localUsed);
            if (waveExhausted && budgetExhaustedOut != nullptr)
                *budgetExhaustedOut = true;
            if (w > 0 && waveOut.utility <= 0 && m.m_fast && budgetW >= m.m_fast->maxOwnBuildableCost)
                break;
            weightedSum += waveOut.utility;
            weightSum += remTurns;
            outcome = std::move(waveOut);
        }
        if (workUsedOut != nullptr)
            *workUsedOut += localUsed;
        if (weightSum <= 0)
            return 0;
        return static_cast<MilliFunds>((static_cast<__int128>(weightedSum) * H) / weightSum);
    }

    namespace
    {
        std::int64_t remainingSurplusShare(std::int64_t share, std::int64_t used) noexcept
        {
            return share > used ? (share - used) : 0;
        }

        void buildCandidateCaptureProbeClaims(
            const UnifiedProductionModel & m, int si,
            const UnifiedProductionInternalAccess::SiteCaptureSurplusContext & ctx,
            std::vector<std::int32_t> & candProbeClaims, bool & anyRestored)
        {
            const auto & input = UnifiedProductionInternalAccess::input(m);
            const std::size_t tmplCount = UnifiedProductionInternalAccess::fast(m).tmplCount;
            const std::size_t propCount = input.properties.size();
            const std::int32_t H = std::max<std::int32_t>(1, input.horizonTurns);
            const auto & candSite = input.sites[static_cast<std::size_t>(si)];
            std::int32_t sitePropIdx = -1;
            for (std::size_t pi = 0; pi < propCount; ++pi)
            {
                if (input.properties[pi].tile == candSite.tile)
                {
                    sitePropIdx = static_cast<std::int32_t>(pi);
                    break;
                }
            }
            candProbeClaims = ctx.baseClaimed;
            std::int32_t candClaimT = 1;
            anyRestored = false;
            if (sitePropIdx >= 0)
            {
                const std::size_t spi = static_cast<std::size_t>(sitePropIdx);
                if (candProbeClaims[spi] > 0 && candProbeClaims[spi] < H)
                    candClaimT = candProbeClaims[spi];
                if (candProbeClaims[spi] != 0)
                {
                    candProbeClaims[spi] = 0;
                    anyRestored = true;
                }
            }
            const auto & snap = UnifiedProductionInternalAccess::fast(m).snap();
            const std::int32_t capPtsProbe = std::max<std::int32_t>(1, input.capturePointsToCapture);
            for (std::size_t pi = 0; pi < propCount; ++pi)
            {
                if (static_cast<std::int32_t>(pi) == sitePropIdx || input.properties[pi].blocked ||
                    input.properties[pi].owner != OwnerSign::Neutral ||
                    candProbeClaims[pi] <= candClaimT || candProbeClaims[pi] >= H)
                {
                    continue;
                }
                for (const int ti : candSite.buildableTemplateIndices)
                {
                    if (ti < 0 || static_cast<std::size_t>(ti) >= tmplCount)
                        continue;
                    const auto & t = input.templates[static_cast<std::size_t>(ti)];
                    if (t.canCapture && t.captureRate > 0 && t.movementPoints > 0)
                    {
                        const std::int32_t candWalkT =
                            UnifiedProductionInternalAccess::travelTurnsSiteToProp(m, si, static_cast<int>(pi), t);
                        if (candWalkT < UNIFIED_PROD_UNREACHABLE_TURNS)
                        {
                            std::int32_t bestOwnWalkT = UNIFIED_PROD_UNREACHABLE_TURNS;
                            for (const int osi : ctx.ownSites)
                            {
                                bestOwnWalkT = std::min(
                                    bestOwnWalkT,
                                    UnifiedProductionInternalAccess::travelTurnsSiteToProp(m, osi, static_cast<int>(pi), t));
                            }
                            if (candWalkT < bestOwnWalkT)
                            {
                                const std::int32_t capT = (capPtsProbe + t.captureRate - 1) / t.captureRate;
                                const std::int32_t homeClaimT = bestOwnWalkT >= UNIFIED_PROD_UNREACHABLE_TURNS
                                    ? H
                                    : std::min<std::int32_t>(H, 1 + std::max<std::int32_t>(1, bestOwnWalkT) + capT - 1);
                                if (homeClaimT > candProbeClaims[pi])
                                {
                                    candProbeClaims[pi] = homeClaimT;
                                    anyRestored = true;
                                }
                            }
                        }
                    }
                    else if (t.isTransporter && t.loadingPlace > 0 && t.movementPoints > 0 && snap.transportTablesReady)
                    {
                        const auto minFerryArriveFor = [&](int sIdx) -> std::int32_t {
                            const std::size_t stKey = static_cast<std::size_t>(sIdx) * tmplCount + static_cast<std::size_t>(ti);
                            if (stKey >= snap.transportBySiteTmpl.size())
                                return UNIFIED_PROD_UNREACHABLE_TURNS;
                            std::int32_t bestArr = UNIFIED_PROD_UNREACHABLE_TURNS;
                            for (const auto & leg : snap.transportBySiteTmpl[stKey].capperLegs)
                            {
                                if (leg.propIdx == pi)
                                    bestArr = std::min(bestArr, leg.arriveTurns);
                            }
                            return bestArr;
                        };
                        const std::int32_t candArr = minFerryArriveFor(si);
                        if (candArr < UNIFIED_PROD_UNREACHABLE_TURNS)
                        {
                            std::int32_t bestOwnArr = UNIFIED_PROD_UNREACHABLE_TURNS;
                            for (const int osi : ctx.ownSites)
                                bestOwnArr = std::min(bestOwnArr, minFerryArriveFor(osi));
                            if (candArr < bestOwnArr)
                            {
                                const std::int32_t capT = std::max<std::int32_t>(
                                    1, (capPtsProbe + UNIT_HP_STEPS - 1) / UNIT_HP_STEPS);
                                const std::int32_t homeClaimT = bestOwnArr >= UNIFIED_PROD_UNREACHABLE_TURNS
                                    ? H
                                    : std::min<std::int32_t>(H, 1 + bestOwnArr + capT - 1);
                                if (homeClaimT > candProbeClaims[pi])
                                {
                                    candProbeClaims[pi] = homeClaimT;
                                    anyRestored = true;
                                }
                            }
                        }
                    }
                }
            }
        }
    } // namespace

    void UnifiedProductionInternalAccess::evaluateSingleSiteCaptureSurplus(
        const UnifiedProductionModel & m, int si, const SiteCaptureSurplusContext & ctx)
    {
        const auto & input = m.m_input;
        const std::size_t propCount = input.properties.size();
        const std::int32_t rolloutWaves = ctx.incWaves;
        const auto & candSite = input.sites[static_cast<std::size_t>(si)];
        const bool isOwnSite = candSite.owner == OwnerSign::Ours;
        const bool hasPool = !ctx.siteWorkShares.empty();
        const std::int64_t siteShare = static_cast<std::size_t>(si) < ctx.siteWorkShares.size()
            ? ctx.siteWorkShares[static_cast<std::size_t>(si)] : 0;
        if (hasPool && siteShare <= 0)
        {
            if (ctx.siteWorkExhausted != nullptr && static_cast<std::size_t>(si) < ctx.siteWorkExhausted->size())
                (*ctx.siteWorkExhausted)[static_cast<std::size_t>(si)] = 1;
            return;
        }
        std::int64_t localUsed = 0;
        bool localExhausted = false;
        const auto probeSingle = [&](std::span<const int> sites, MilliFunds budget,
                                     const std::vector<double> & cov,
                                     const std::vector<std::int32_t> & claims) -> MilliFunds {
            const std::int64_t rem = remainingSurplusShare(siteShare, localUsed);
            if (hasPool && rem <= 0)
            {
                localExhausted = true;
                return 0;
            }
            return evaluateSitesSurplusWith(m, sites, budget, cov, claims, rem, &localUsed, &localExhausted);
        };
        const auto probeMulti = [&](std::span<const int> sites, MilliFunds budget,
                                    const std::vector<double> & cov,
                                    const std::vector<std::int32_t> & claims) -> MilliFunds {
            const std::int64_t rem = remainingSurplusShare(siteShare, localUsed);
            if (hasPool && rem <= 0)
            {
                localExhausted = true;
                return 0;
            }
            return evaluateSitesMultiWavePerWaveSurplus(
                m, sites, budget, rolloutWaves, cov, claims, rem, &localUsed, &localExhausted);
        };
        MilliFunds liveSurplus = 0;
        MilliFunds futureSurplus = 0;
        MilliFunds growthFutureSurplus = 0;
        if (isOwnSite)
        {
            std::vector<int> refSites;
            refSites.reserve(ctx.ownSites.size());
            for (const int osi : ctx.ownSites)
            {
                if (osi != si)
                    refSites.push_back(osi);
            }
            const MilliFunds withoutLive = probeSingle(refSites, ctx.steadyBudget, ctx.baseCoverage, ctx.baseClaimed);
            liveSurplus = std::max<MilliFunds>(0, ctx.baselineLive - withoutLive);
            if (ctx.growthBudget > 0)
            {
                const MilliFunds withoutFuture = probeMulti(
                    refSites, ctx.steadyBudget, ctx.futureCoverage, ctx.futureClaimed);
                futureSurplus = std::max<MilliFunds>(0, ctx.baselineFuture - withoutFuture);
                growthFutureSurplus = ctx.growthBudget > ctx.steadyBudget
                    ? std::max<MilliFunds>(0, ctx.baselineGrowth - probeMulti(
                          refSites, ctx.growthBudget, ctx.futureCoverage, ctx.futureClaimed))
                    : futureSurplus;
            }
        }
        else
        {
            std::vector<int> augmented = ctx.ownSites;
            augmented.push_back(si);
            const MilliFunds withSiteLive = probeSingle(augmented, ctx.steadyBudget, ctx.baseCoverage, ctx.baseClaimed);
            liveSurplus = std::max<MilliFunds>(0, withSiteLive - ctx.baselineLive);
            if (candSite.tile != INVALID_TILE && propCount > 0)
            {
                std::vector<std::int32_t> candProbeClaims;
                bool anyRestored = false;
                buildCandidateCaptureProbeClaims(m, si, ctx, candProbeClaims, anyRestored);
                if (anyRestored)
                {
                    const MilliFunds baselineProbe = probeSingle(
                        ctx.ownSites, ctx.steadyBudget, ctx.baseCoverage, candProbeClaims);
                    const MilliFunds withSiteProbe = probeSingle(
                        augmented, ctx.steadyBudget, ctx.baseCoverage, candProbeClaims);
                    liveSurplus = std::max(liveSurplus, std::max<MilliFunds>(0, withSiteProbe - baselineProbe));
                }
            }
            if (ctx.growthBudget > 0)
            {
                const MilliFunds withSiteFuture = probeMulti(
                    augmented, ctx.steadyBudget, ctx.futureCoverage, ctx.futureClaimed);
                futureSurplus = std::max<MilliFunds>(0, withSiteFuture - ctx.baselineFuture);
                growthFutureSurplus = ctx.growthBudget > ctx.steadyBudget
                    ? std::max<MilliFunds>(0, probeMulti(
                          augmented, ctx.growthBudget, ctx.futureCoverage, ctx.futureClaimed) - ctx.baselineGrowth)
                    : futureSurplus;
            }
        }
        MilliFunds recurringSiteWave = std::max(futureSurplus, growthFutureSurplus);
        // Multi-turn banked income unlocks sites whose cheapest build exceeds single-wave income.
        if (recurringSiteWave <= 0 && static_cast<std::size_t>(si) < m.m_fast->siteMinBuildableCost.size())
        {
            const MilliFunds candMinCost = m.m_fast->siteMinBuildableCost[static_cast<std::size_t>(si)];
            if (candMinCost > ctx.growthBudget &&
                static_cast<__int128>(candMinCost) <= static_cast<__int128>(ctx.growthBudget) * ctx.incWaves)
            {
                std::vector<int> altSites;
                if (isOwnSite)
                {
                    for (const int osi : ctx.ownSites)
                        if (osi != si) altSites.push_back(osi);
                }
                else
                {
                    altSites = ctx.ownSites;
                    altSites.push_back(si);
                }
                const MilliFunds ownBank = probeSingle(ctx.ownSites, candMinCost, ctx.futureCoverage, ctx.futureClaimed);
                const MilliFunds altBank = probeSingle(altSites, candMinCost, ctx.futureCoverage, ctx.futureClaimed);
                const MilliFunds bankDelta = isOwnSite
                    ? std::max<MilliFunds>(0, ownBank - altBank)
                    : std::max<MilliFunds>(0, altBank - ownBank);
                recurringSiteWave = static_cast<MilliFunds>(
                    (static_cast<__int128>(bankDelta) * ctx.growthBudget) / candMinCost);
            }
        }
        if (ctx.siteWorkUsed != nullptr && static_cast<std::size_t>(si) < ctx.siteWorkUsed->size())
            (*ctx.siteWorkUsed)[static_cast<std::size_t>(si)] = localUsed;
        if (ctx.siteWorkExhausted != nullptr && static_cast<std::size_t>(si) < ctx.siteWorkExhausted->size() &&
            (localExhausted || (hasPool && localUsed >= siteShare)))
        {
            (*ctx.siteWorkExhausted)[static_cast<std::size_t>(si)] = 1;
        }
        const MilliFunds oneTimeCapperWave = std::max<MilliFunds>(0, liveSurplus - recurringSiteWave);
        if (isOwnSite)
        {
            ctx.computedOwnLoss[static_cast<std::size_t>(si)] = recurringSiteWave;
            ctx.computedOwnOneTime[static_cast<std::size_t>(si)] = oneTimeCapperWave;
        }
        else
        {
            ctx.computedSurplus[static_cast<std::size_t>(si)] = recurringSiteWave;
            ctx.computedOneTime[static_cast<std::size_t>(si)] = oneTimeCapperWave;
        }
    }

    void UnifiedProductionModel::computeSiteCaptureSurpluses(
        const std::vector<std::tuple<std::size_t, std::size_t, std::int32_t>> & threatenedOwnPropEnemies)
    {
        if (m_fast)
        {
            m_fast->surplusWorkExhausted = false;
            m_fast->surplusMinWorkBudget = 0;
        }
        if (!valid() || !m_fast || !m_fast->mutableDynSnap || !m_input.computeOwnSiteSurpluses)
            return;
        auto & fast = *m_fast;
        const auto clearTransientSurplusOpts = qScopeGuard([&]() {
            fast.surplusSkipUnthreatenedOwnSites = false;
            fast.surplusSkipAllOwnSites = false;
            fast.surplusNonOwnSiteMask.clear();
        });
        auto & dyn = fast.editSnap();
        const std::size_t siteCount = fast.siteCount;
        const std::size_t tmplCount = fast.tmplCount;
        const std::size_t propCount = m_input.properties.size();
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);
        std::vector<int> ownSites;
        for (int i = 0; i < static_cast<int>(siteCount); ++i)
        {
            if (m_input.sites[static_cast<std::size_t>(i)].owner == OwnerSign::Ours)
                ownSites.push_back(i);
        }
        const auto baseClaimed = buildClaimedTurns({});
        const auto baseCoverage = buildInitialCoverage();
        const MilliFunds netOwnIncome = std::max<MilliFunds>(0, m_input.nextTurnIncome - m_input.nextTurnRepairBill);

        std::vector<std::int32_t> simClaims = baseClaimed;
        std::vector<int> ownSiteCapTmpl(ownSites.size(), -1);
        for (std::size_t k = 0; k < ownSites.size(); ++k)
        {
            MilliFunds bestCapCost = std::numeric_limits<MilliFunds>::max();
            for (const int ti : m_input.sites[static_cast<std::size_t>(ownSites[k])].buildableTemplateIndices)
            {
                if (ti < 0 || static_cast<std::size_t>(ti) >= tmplCount)
                    continue;
                const auto & t = m_input.templates[static_cast<std::size_t>(ti)];
                if (t.canCapture && t.captureRate > 0 && t.movementPoints > 0 &&
                    t.cost > 0 && t.cost < bestCapCost)
                {
                    bestCapCost = t.cost;
                    ownSiteCapTmpl[k] = ti;
                }
            }
        }
        std::vector<std::uint8_t> siteExhausted(ownSites.size(), 0);
        for (std::int32_t w = 0; w < H - 1; ++w)
        {
            bool anyClaimed = false;
            for (std::size_t k = 0; k < ownSites.size(); ++k)
            {
                if (siteExhausted[k] != 0 || ownSiteCapTmpl[k] < 0)
                    continue;
                const MilliFunds g = evaluateCapperGain(
                    ownSites[k], ownSiteCapTmpl[k], w, 0, simClaims,
                    baseCoverage, 0, {}, nullptr, nullptr);
                if (g > 0)
                    anyClaimed = true;
                else
                    siteExhausted[k] = 1;
            }
            if (!anyClaimed)
                break;
        }
        if (fast.anyTransportTemplate && !dyn.minCapperFerryArrive.empty())
        {
            const std::int32_t capRate = std::max<std::int32_t>(1, fast.bestOwnCapperRate);
            const std::int32_t capTurns =
                std::max<std::int32_t>(1, (m_input.capturePointsToCapture + capRate - 1) / capRate);
            for (std::size_t pi = 0; pi < propCount && pi < simClaims.size() && pi < dyn.minCapperFerryArrive.size(); ++pi)
            {
                const auto & prop = m_input.properties[pi];
                if (prop.blocked || prop.owner != OwnerSign::Neutral || prop.income <= 0)
                    continue;
                if (simClaims[pi] < H || dyn.minCapperFerryArrive[pi] >= H)
                    continue;
                const std::int32_t ownT = dyn.minCapperFerryArrive[pi] + capTurns;
                if (ownT < H)
                    simClaims[pi] = ownT;
            }
        }
        const std::int32_t incWaves = std::max<std::int32_t>(1, H - 1);
        MilliFunds sumHorizonIncome = 0;
        MilliFunds peakHorizonIncome = 0;
        for (std::int32_t w = 1; w <= incWaves; ++w)
        {
            MilliFunds repBill = (w == 2) ? m_input.wave2RepairBill : 0;
            if (w == 1)
                repBill = m_input.nextTurnRepairBill;
            const MilliFunds waveNet = std::max<MilliFunds>(0, scheduledIncomeForWave(w, simClaims) - repBill);
            sumHorizonIncome += waveNet;
            peakHorizonIncome = std::max(peakHorizonIncome, waveNet);
        }
        const MilliFunds avgHorizonIncome = sumHorizonIncome / static_cast<MilliFunds>(incWaves);
        // Conserve recurring Class-3 production surplus against future income without current-cash leakage.
        const MilliFunds steadyBudget = std::max(netOwnIncome, avgHorizonIncome);
        const MilliFunds growthBudget = std::max(steadyBudget, peakHorizonIncome);
        const bool strandedInitialFunds = growthBudget <= 0 && ownSites.empty() && m_input.currentFunds > 0;
        if (growthBudget <= 0 && !strandedInitialFunds)
            return;
        const MilliFunds liveProbeBudget = strandedInitialFunds ? m_input.currentFunds : steadyBudget;

        const bool hasMask = !m_input.siteSurplusMask.empty();
        bool anyOwnActive = false;
        std::vector<std::uint8_t> siteNeedsProbe(siteCount, 1);
        for (std::size_t si = 0; si < siteCount; ++si)
        {
            const auto & s = m_input.sites[si];
            if (hasMask && (si >= m_input.siteSurplusMask.size() || m_input.siteSurplusMask[si] == 0))
            {
                siteNeedsProbe[si] = 0;
                continue;
            }
            if (s.owner == OwnerSign::Ours)
                anyOwnActive = true;
            if (s.buildableTemplateIndices.empty())
            {
                siteNeedsProbe[si] = 0;
                continue;
            }
            if (s.owner == OwnerSign::Ours)
            {
                if (fast.surplusSkipAllOwnSites)
                {
                    siteNeedsProbe[si] = 0;
                }
                else if (fast.surplusSkipUnthreatenedOwnSites)
                {
                    const bool hasPadHold =
                        si < fast.siteHasE0PadEvent.size() && fast.siteHasE0PadEvent[si] != 0 && s.overrunHoldValue <= 0;
                    const bool isThreatenedProp = !hasPadHold && std::ranges::any_of(
                        threatenedOwnPropEnemies, [&](const auto & entry) {
                            const std::size_t oi = std::get<1>(entry);
                            return oi < m_input.ownProperties.size() && m_input.ownProperties[oi].tile == s.tile;
                        });
                    if (!hasPadHold && !isThreatenedProp)
                        siteNeedsProbe[si] = 0;
                }
            }
            else if (!fast.surplusNonOwnSiteMask.empty() &&
                     (si >= fast.surplusNonOwnSiteMask.size() || fast.surplusNonOwnSiteMask[si] == 0))
            {
                siteNeedsProbe[si] = 0;
            }
        }
        // Dispatch heavier non-own augmented site probes before lighter own-site leave-one-out probes (LPT).
        std::vector<int> siteDispatchOrder;
        siteDispatchOrder.reserve(siteCount);
        for (int si = 0; si < static_cast<int>(siteCount); ++si)
        {
            if (siteNeedsProbe[static_cast<std::size_t>(si)] != 0 &&
                m_input.sites[static_cast<std::size_t>(si)].owner != OwnerSign::Ours)
            {
                siteDispatchOrder.push_back(si);
            }
        }
        for (int si = 0; si < static_cast<int>(siteCount); ++si)
        {
            if (siteNeedsProbe[static_cast<std::size_t>(si)] != 0 &&
                m_input.sites[static_cast<std::size_t>(si)].owner == OwnerSign::Ours)
            {
                siteDispatchOrder.push_back(si);
            }
        }

        if (m_input.horizonTurns > 1)
        {
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                for (const int ti : m_input.sites[si].buildableTemplateIndices)
                {
                    if (ti >= 0 && static_cast<std::size_t>(ti) < tmplCount)
                    {
                        ensureSiteTmplPrecomputed(static_cast<int>(si), ti);
                        ensureDynSiteTmplCombat(static_cast<int>(si), ti);
                    }
                }
            }
        }

        // Publish prewarmed zero-surplus snapshot + warm master baseT1Cache before freezing StaticCache.
        fast.dynSnap = fast.mutableDynSnap;
        if (!fast.isParallelWorker && !siteDispatchOrder.empty() && !m_input.enemies.empty())
        {
            const auto prewarmState = initialProductionState(liveProbeBudget, baseCoverage, baseClaimed);
            std::vector<int> prewarmSites;
            prewarmSites.reserve(ownSites.size() + siteDispatchOrder.size());
            std::vector<std::uint8_t> seenPrewarm(siteCount, 0);
            for (const int si : ownSites)
            {
                if (si >= 0 && static_cast<std::size_t>(si) < siteCount && seenPrewarm[static_cast<std::size_t>(si)] == 0)
                {
                    seenPrewarm[static_cast<std::size_t>(si)] = 1;
                    prewarmSites.push_back(si);
                }
            }
            for (const int si : siteDispatchOrder)
            {
                if (si >= 0 && static_cast<std::size_t>(si) < siteCount && seenPrewarm[static_cast<std::size_t>(si)] == 0)
                {
                    seenPrewarm[static_cast<std::size_t>(si)] = 1;
                    prewarmSites.push_back(si);
                }
            }
            const std::int32_t prewarmWaves = std::min<std::int32_t>(incWaves, 2);
            for (std::int32_t w = 0; w < prewarmWaves; ++w)
            {
                for (const int sIdx : prewarmSites)
                {
                    for (const int ti : m_input.sites[static_cast<std::size_t>(sIdx)].buildableTemplateIndices)
                    {
                        if (ti < 0 || static_cast<std::size_t>(ti) >= tmplCount)
                            continue;
                        const auto & tmpl = m_input.templates[static_cast<std::size_t>(ti)];
                        if (tmpl.hasWeapons && tmpl.canMoveAndFire && tmpl.minRange <= 1)
                            (void)quotePurchaseReadOnly(sIdx, ti, w, prewarmState);
                    }
                }
            }
        }
        FastCache::StaticCache::ScopedFreeze scFreeze(fast.sc.get());

        std::vector<MilliFunds> computedSurplus(siteCount, 0);
        std::vector<MilliFunds> computedOneTime(siteCount, 0);
        std::vector<MilliFunds> computedOwnLoss(siteCount, 0);
        std::vector<MilliFunds> computedOwnOneTime(siteCount, 0);
        const std::size_t activeSiteCount = siteDispatchOrder.size();
        if (activeSiteCount > 0)
        {
            std::int64_t * parentSurplusWork = !detail::threadLocalInUnifiedPool() ? m_input.workLeft : nullptr;
            const bool hasExplicitPool = parentSurplusWork != nullptr || m_input.planWorkBudget > 0;
            const auto currentAvailPool = [&]() noexcept -> std::int64_t {
                std::int64_t p = parentSurplusWork != nullptr
                    ? std::max<std::int64_t>(0, *parentSurplusWork) : m_input.planWorkBudget;
                if (m_input.planWorkBudget > 0)
                    p = std::min(p, m_input.planWorkBudget);
                return p;
            };
            // Let the multi-wave rollout itself claim properties and cover enemies turn-by-turn from true physical state.
            const std::vector<std::int32_t> & futureClaimed = baseClaimed;
            const std::vector<double> & futureCoverage = baseCoverage;
            const std::int32_t rolloutWaves = incWaves;
            const bool needGrowthBaseline = growthBudget > steadyBudget;
            static constexpr std::size_t SURPLUS_BASE_TASKS_WITH_GROWTH = 3;
            const std::size_t baseTaskCount = needGrowthBaseline ? SURPLUS_BASE_TASKS_WITH_GROWTH : 2;
            std::array<MilliFunds, SURPLUS_BASE_TASKS_WITH_GROWTH> baseResults{0, 0, 0};
            std::array<std::int64_t, SURPLUS_BASE_TASKS_WITH_GROWTH> baseUsed{0, 0, 0};
            std::array<std::int64_t, SURPLUS_BASE_TASKS_WITH_GROWTH> baseShares{0, 0, 0};
            std::array<std::uint8_t, SURPLUS_BASE_TASKS_WITH_GROWTH> baseExhausted{0, 0, 0};
            if (hasExplicitPool)
            {
                const std::int64_t basePool = currentAvailPool();
                for (std::size_t bi = 0; bi < baseTaskCount; ++bi)
                    baseShares[bi] = deterministicTaskWorkShare(basePool, bi, baseTaskCount);
            }
            const auto runBaselineTask = [&](const UnifiedProductionModel & mdl, std::size_t bi) {
                const std::int64_t share = baseShares[bi];
                if (hasExplicitPool && share <= 0) { baseExhausted[bi] = 1; return; }
                bool taskExhausted = false;
                const MilliFunds waveBudget = (bi == 1) ? steadyBudget : growthBudget;
                baseResults[bi] = (bi == 0)
                    ? UnifiedProductionInternalAccess::evaluateSitesSurplusWith(
                          mdl, ownSites, liveProbeBudget, baseCoverage, baseClaimed, share, &baseUsed[0], &taskExhausted)
                    : UnifiedProductionInternalAccess::evaluateSitesMultiWavePerWaveSurplus(
                          mdl, ownSites, waveBudget, rolloutWaves, futureCoverage, futureClaimed,
                          share, &baseUsed[bi], &taskExhausted);
                if (taskExhausted || (hasExplicitPool && baseUsed[bi] >= share))
                    baseExhausted[bi] = 1;
            };

            const int poolThreads = resolvedUnifiedThreadCount();
            const bool canParallelSurplus =
                !fast.isParallelWorker && poolThreads > 1 && !detail::threadLocalInUnifiedPool();
            std::vector<UnifiedProductionModel> workers;
            if (!fast.isParallelWorker)
            {
                const std::size_t siteWorkersTarget = canParallelSurplus
                    ? std::min<std::size_t>(static_cast<std::size_t>(poolThreads), activeSiteCount)
                    : 1;
                const std::size_t workerCount = std::max(baseTaskCount, siteWorkersTarget);
                workers.reserve(workerCount);
                for (std::size_t wi = 0; wi < workerCount; ++wi)
                {
                    workers.push_back(cloneForParallelWorker());
                    UnifiedProductionInternalAccess::bindWorkerMasterReadCaches(workers.back(), *this);
                }
                if (canParallelSurplus)
                {
                    const int baseWorkers = std::min<int>(poolThreads, static_cast<int>(baseTaskCount));
                    UnifiedThreadPool::instance().parallelFor(
                        static_cast<int>(baseTaskCount), baseWorkers, [&](int, int idx) {
                            runBaselineTask(workers[static_cast<std::size_t>(idx)], static_cast<std::size_t>(idx));
                        });
                }
                else
                {
                    for (std::size_t bi = 0; bi < baseTaskCount; ++bi)
                        runBaselineTask(workers[bi], bi);
                }
                // Merge parallel baseline caches in deterministic order so site probes and planBuilds inherit warm master caches.
                UnifiedProductionInternalAccess::mergeWorkerReadCachesIntoMaster(
                    *this, std::span<UnifiedProductionModel>(workers.data(), baseTaskCount));
            }
            else
            {
                for (std::size_t bi = 0; bi < baseTaskCount; ++bi)
                    runBaselineTask(*this, bi);
            }
            if (parentSurplusWork != nullptr)
            {
                for (std::size_t bi = 0; bi < baseTaskCount; ++bi)
                    *parentSurplusWork = std::max<std::int64_t>(0, *parentSurplusWork - baseUsed[bi]);
            }
            const MilliFunds baselineLive = baseResults[0];
            const MilliFunds baselineFuture = baseResults[1];
            const MilliFunds baselineGrowth = needGrowthBaseline ? baseResults[2] : baselineFuture;

            std::vector<std::int64_t> siteWorkShares;
            std::vector<std::int64_t> siteWorkUsed(siteCount, 0);
            std::vector<std::uint8_t> siteWorkExhausted(siteCount, 0);
            if (hasExplicitPool)
            {
                const std::int64_t availPool = currentAvailPool();
                siteWorkShares.resize(siteCount, 0);
                if (availPool > 0)
                {
                    for (std::size_t ord = 0; ord < activeSiteCount; ++ord)
                    {
                        const std::size_t si = static_cast<std::size_t>(siteDispatchOrder[ord]);
                        siteWorkShares[si] = deterministicTaskWorkShare(availPool, ord, activeSiteCount);
                    }
                }
            }

            const UnifiedProductionInternalAccess::SiteCaptureSurplusContext surplusCtx{
                ownSites, liveProbeBudget, growthBudget, incWaves, baseCoverage, futureCoverage, baseClaimed, futureClaimed,
                baselineLive, baselineFuture, baselineGrowth,
                siteWorkShares, &siteWorkUsed, &siteWorkExhausted,
                computedSurplus, computedOneTime, computedOwnLoss, computedOwnOneTime,
            };

            // Site probes use disjoint site-keyed carryover/tomorrow keys and clear greedyMemo internally, so keep worker caches warm.
            if (canParallelSurplus && activeSiteCount > 1)
            {
                const int siteWorkers = std::min<int>(static_cast<int>(workers.size()), static_cast<int>(activeSiteCount));
                UnifiedThreadPool::instance().parallelFor(
                    static_cast<int>(activeSiteCount), siteWorkers, [&](int wi, int dIdx) {
                        const int si = siteDispatchOrder[static_cast<std::size_t>(dIdx)];
                        auto & w = workers[static_cast<std::size_t>(wi)];
                        UnifiedProductionInternalAccess::evaluateSingleSiteCaptureSurplus(w, si, surplusCtx);
                    });
            }
            else if (!fast.isParallelWorker && activeSiteCount > 1)
            {
                auto & seqWorker = workers[0];
                for (const int si : siteDispatchOrder)
                {
                    if (!detail::threadLocalInUnifiedPool())
                        pumpUiEventsIfDue();
                    UnifiedProductionInternalAccess::evaluateSingleSiteCaptureSurplus(seqWorker, si, surplusCtx);
                }
            }
            else
            {
                for (const int si : siteDispatchOrder)
                {
                    if (!detail::threadLocalInUnifiedPool())
                        pumpUiEventsIfDue();
                    UnifiedProductionInternalAccess::evaluateSingleSiteCaptureSurplus(*this, si, surplusCtx);
                }
            }
            if (!fast.isParallelWorker && !workers.empty())
                UnifiedProductionInternalAccess::mergeWorkerBaseT1CachesIntoMaster(*this, workers);
            if (parentSurplusWork != nullptr)
            {
                for (const std::int64_t u : siteWorkUsed)
                    *parentSurplusWork = std::max<std::int64_t>(0, *parentSurplusWork - u);
            }
            if (hasExplicitPool)
            {
                bool anyExh = parentSurplusWork != nullptr && *parentSurplusWork <= 0;
                std::int64_t minBasePool = 0;
                std::int64_t baseUsedSum = 0;
                for (std::size_t bi = 0; bi < baseTaskCount; ++bi)
                {
                    baseUsedSum += baseUsed[bi];
                    if (baseShares[bi] <= 0 || baseExhausted[bi] != 0 || baseUsed[bi] >= baseShares[bi])
                        anyExh = true;
                    else
                        minBasePool = std::max(minBasePool, (baseUsed[bi] + 1) * static_cast<std::int64_t>(baseTaskCount));
                }
                std::int64_t minSitePool = 0;
                for (const int si : siteDispatchOrder)
                {
                    const std::size_t usi = static_cast<std::size_t>(si);
                    if (usi >= siteWorkShares.size() || siteWorkShares[usi] <= 0 ||
                        siteWorkExhausted[usi] != 0 || siteWorkUsed[usi] >= siteWorkShares[usi])
                    {
                        anyExh = true;
                    }
                    else
                    {
                        minSitePool = std::max(
                            minSitePool, (siteWorkUsed[usi] + 1) * static_cast<std::int64_t>(activeSiteCount));
                    }
                }
                fast.surplusWorkExhausted = anyExh;
                fast.surplusMinWorkBudget = anyExh ? 0 : std::max(minBasePool, baseUsedSum + minSitePool);
            }
        }

        dyn.siteCaptureSurplusByIdx = std::move(computedSurplus);
        dyn.siteCaptureOneTimeSurplusByIdx = std::move(computedOneTime);
        dyn.ownSiteLossSurplusByIdx = std::move(computedOwnLoss);
        dyn.ownSiteLossOneTimeSurplusByIdx = std::move(computedOwnOneTime);
        if (!hasMask || anyOwnActive)
        {
            for (const int osi : ownSites)
            {
                const auto & s = m_input.sites[static_cast<std::size_t>(osi)];
                if (s.overrunHoldValue > 0)
                    continue;
                const MilliFunds oneTurnStrat = H > 1
                    ? std::max<MilliFunds>(
                          0, ownStrategicCaptureLoss(s.tile, 0, H) - ownStrategicCaptureLoss(s.tile, 1, H))
                    : 0;
                dyn.siteOneTurnHoldValue[static_cast<std::size_t>(osi)] = oneTurnStrat;
            }
            std::vector<MilliFunds> tiedCountByOi(m_input.ownProperties.size(), 0);
            for (const auto & [bIdx, oi, bestInterruptTurn] : threatenedOwnPropEnemies)
            {
                (void)bIdx;
                (void)bestInterruptTurn;
                if (oi < tiedCountByOi.size())
                    ++tiedCountByOi[oi];
            }
            bool enemyThreatChanged = false;
            for (const auto & [bIdx, oi, bestInterruptTurn] : threatenedOwnPropEnemies)
            {
                const auto & op = m_input.ownProperties[oi];
                const std::int32_t finishTurn = std::min<std::int32_t>(H, bestInterruptTurn + 1);
                const MilliFunds stratLoss = ownStrategicCaptureLoss(op.tile, finishTurn, H);
                const MilliFunds incLoss = op.income > 0
                    ? scalePaybackToRelevanceHorizon(
                          2 * op.income * static_cast<MilliFunds>(std::max<std::int32_t>(0, H - finishTurn)), H)
                    : 0;
                const MilliFunds divisor = (oi < tiedCountByOi.size() && tiedCountByOi[oi] > 0)
                    ? tiedCountByOi[oi] : 1;
                const MilliFunds stake = (stratLoss + incLoss) / divisor;
                if (stake <= 0)
                    continue;
                for (std::int32_t ft = 1; ft <= bestInterruptTurn && ft < H; ++ft)
                {
                    auto & dst = m_enemyThreatFromTurn[bIdx][static_cast<std::size_t>(ft)];
                    if (stake > dst)
                    {
                        dst = stake;
                        enemyThreatChanged = true;
                    }
                }
            }
            if (enemyThreatChanged)
                fast.baseT1Cache.clear();
        }
        fast.capperCache.clear();
        fast.capperClaimsArena.clear();
        fast.transportCache.clear();
    }

} // namespace Coordinator
