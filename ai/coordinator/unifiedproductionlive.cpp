#include "ai/coordinator/unifiedproductionlive.h"
#include "ai/coordinator/unifiedproductionlive_internal.h"
#include "ai/coordinator/unifiedproduction_internal.h"
#include "ai/coordinator/unifiedthreadpool.h"
#include "game/building.h"
#include "game/gamemap.h"
#include "game/gamerules.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"
#include "game/victoryrule.h"
#include <QFile>
#include <QtLogging>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <tuple>
#include <vector>

namespace Coordinator
{
    namespace
    {
        using namespace ProdLiveInternal;
        constexpr double PROD_LIVE_NS_TO_MS = 1'000'000.0;

        struct ProfTimer
        {
            using Clock = std::chrono::steady_clock;
            bool enabled{false};
            Clock::time_point last{Clock::now()};

            double lapMs() noexcept
            {
                if (!enabled)
                    return 0.0;
                const Clock::time_point now = Clock::now();
                const double ms = static_cast<double>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(now - last).count()) / PROD_LIVE_NS_TO_MS;
                last = now;
                return ms;
            }
        };

        void collectImmobileFerryOccupancy(ProductionModelInput & input, GameMap & map,
                                            const BattlefieldKnowledge & knowledge, Player & viewer)
        {
            for (const auto & unit : knowledge.units())
            {
                if (unit.carrier != KnownUnit::NO_CARRIER || unit.hpRounded <= 0 || unit.movementPoints > 0 ||
                    !map.onMap(unit.x, unit.y))
                    continue;
                auto * live = map.getTerrain(unit.x, unit.y)->getUnit();
                if (live == nullptr || live->getOwner() == nullptr || live->getOwner()->getPlayerID() != unit.ownerId ||
                    live->isStealthed(&viewer) || live->getBaseMovementPoints() > 0 ||
                    live->getMovementpoints(QPoint(unit.x, unit.y)) > 0)
                    continue;
                if (input.immobileFerryOccupancy.empty())
                    input.immobileFerryOccupancy.resize(static_cast<std::size_t>(input.width) * input.height);
                auto * owner = unit.ownerId >= 0 && unit.ownerId < map.getPlayerCount()
                    ? map.getPlayer(unit.ownerId) : nullptr;
                const auto cell = static_cast<std::size_t>(unit.y) * input.width + unit.x;
                if (owner == nullptr)
                    input.immobileFerryOccupancy[cell] = FerryOccupant::UnknownSide;
                else
                    input.immobileFerryOccupancy[cell] = viewer.isEnemy(owner) ? FerryOccupant::Hostile : FerryOccupant::Allied;
            }
        }

        void resolveHorizonAndRules(
            GameMap & map, const PropertyStockField & stockField, ProductionModelInput & outInput)
        {
            outInput.capturePointsToCapture = stockField.capturePointsToCapture() > 0
                ? stockField.capturePointsToCapture() : UNIFIED_PROD_DEFAULT_CAP_POINTS;
            std::int32_t turnLimitMaxHorizon = std::numeric_limits<std::int32_t>::max();
            bool hasActiveTurnLimit = false;
            if (GameRules * pRules = map.getGameRules(); pRules != nullptr)
            {
                outInput.useAdvanceWars4DamageFormula =
                    (pRules->getDamageFormula() == GameEnums::DamageFormula_AdvanceWars4);
                outInput.terrainDefensePerStarPct = static_cast<double>(pRules->getTerrainDefense());
                outInput.hpDefenseReduction = pRules->getHpDefenseReduction();
                for (const char * ruleName : {VICTORYRULE_TURNLIMIT_MAX,
                                              VICTORYRULE_TURNLIMIT_CAPTURE_RACE,
                                              VICTORYRULE_TURNLIMIT_SCORE_RACE})
                {
                    if (VictoryRule * pTl = pRules->getVictoryRule(QLatin1String(ruleName)))
                    {
                        const qint32 lim = pTl->getRuleValue(0);
                        if (lim > 0)
                        {
                            hasActiveTurnLimit = true;
                            turnLimitMaxHorizon = std::min<std::int32_t>(
                                turnLimitMaxHorizon, std::max<std::int32_t>(1, lim - map.getCurrentDay() + 1));
                        }
                    }
                }
            }
            if (stockField.horizonTurns() > 0)
                outInput.horizonTurns = std::min(stockField.horizonTurns(), turnLimitMaxHorizon);
            else if (hasActiveTurnLimit)
                outInput.horizonTurns = turnLimitMaxHorizon;
            else
                outInput.horizonTurns = UNIFIED_PROD_DEFAULT_HORIZON;
        }

        ProductionEnemyUnit makeProjectedEnemyUnit(
            LiveBoardFactCache & ctx, SideUnitRoster & ownRoster, Player & enemyOwner,
            const ProductionUnitTemplate & tmpl, TilePoint spawnTile,
            MilliFunds cost, MilliFunds survivingCapital, std::int32_t delayWave,
            bool enemyHasActivePower)
        {
            Unit & probe = ctx.getDetachedProbe(enemyOwner, tmpl.unitId);
            const QPoint pos(spawnTile.x, spawnTile.y);
            ProductionEnemyUnit eu;
            eu.knowledgeUnitIndex = NO_UNIT;
            eu.templateIndex = ownRoster.templateById.contains(tmpl.unitId)
                ? ownRoster.templateById[tmpl.unitId] : -1;
            eu.tile = spawnTile;
            eu.replacementCost = cost;
            eu.hp = UNIFIED_PROD_FULL_HP * static_cast<double>(survivingCapital) / static_cast<double>(cost);
            if (delayWave > 0 && enemyHasActivePower)
            {
                const ScopedUnpoweredCos unpowered(enemyOwner);
                eu.movementPoints = std::max<qint32>(0, probe.getMovementpoints(pos));
            }
            else
            {
                eu.movementPoints = std::max<qint32>(0, probe.getMovementpoints(pos));
            }
            eu.defenseBonusPct = ctx.effectiveUnitDefenseBonusNoTerrain(
                probe, pos, ownRoster.input.terrainDefensePerStarPct, ownRoster.input.hpDefenseReduction);
            eu.minRange = std::max<qint32>(1, probe.getMinRange(pos));
            eu.maxRange = std::max<qint32>(1, probe.getMaxRange(pos));
            eu.canMoveAndFire = probe.canMoveAndFire(pos);
            eu.canCounterOnRangeAttacks = ctx.queryCanCounterOnRangeAttacks(enemyOwner, probe);
            eu.canCapture = probe.canCapture();
            eu.captureRate = eu.canCapture ? std::max<std::int32_t>(0, probe.getCaptureRate(pos)) : 0;
            eu.unitType = probe.getUnitType();
            eu.spawnDelayTurns = delayWave;
            eu.bypassesGroundScreen = !probe.useTerrainDefense();
            eu.ignoresCollision = probe.getIgnoreUnitCollision();
            eu.isStealthCapable = tmpl.isStealthCapable;
            eu.isProjected = true;
            eu.repairsOnTile = false;
            if (eu.movementPoints > 0)
            {
                eu.gridId = ctx.ensureInputGrid(
                    enemyOwner, tmpl.unitId, ownRoster.input, ownRoster.canonToLocal, ownRoster.localToCanon);
            }
            if (!eu.bypassesGroundScreen && ctx.map.onMap(spawnTile.x, spawnTile.y))
            {
                if (Terrain * pT = ctx.map.getTerrain(spawnTile.x, spawnTile.y))
                    eu.defenseStars = std::max<qint32>(0, pT->getDefense(&probe));
            }
            return eu;
        }

        enum class BlkJobKind : std::uint8_t
        {
            OpenWave0Without,
            OccupiedWave0With,
            Wave1Without,
        };

        struct BlkJob
        {
            TilePoint sTile{INVALID_TILE};
            BlkJobKind kind{BlkJobKind::OpenWave0Without};
            std::vector<TilePoint> siteList;
        };

        bool anyFriendlyNearSite(LiveBoardFactCache & ctx, const SideUnitRoster & ownRoster, TilePoint sTile)
        {
            for (std::size_t fi = 0; fi < ownRoster.ownLiveUnits.size() && fi < ownRoster.ownLiveUnitKis.size(); ++fi)
            {
                Unit * pFriendly = ownRoster.ownLiveUnits[fi];
                const int ki = ownRoster.ownLiveUnitKis[fi];
                if (pFriendly == nullptr || pFriendly->getHp() <= 0.0 ||
                    ki < 0 || static_cast<std::size_t>(ki) >= ctx.knowledge.units().size())
                {
                    continue;
                }
                const auto & fk = ctx.knowledge.units()[static_cast<std::size_t>(ki)];
                const TilePoint fTile{fk.x, fk.y};
                if (fTile == sTile)
                    return true;
                const std::int32_t fMp = std::max<std::int32_t>(1, fk.movementPoints);
                if (manhattanDistance(fTile, sTile) > fMp + 1)
                    continue;
                const int fCanon = ctx.ensurePlayerUnitCanonGrid(ownRoster.viewer, pFriendly->getUnitID());
                if (ctx.liveMoveTurnsBetween(fCanon, fTile, fMp, sTile) <= 1)
                    return true;
                if (pFriendly->getLoadingPlace() > 0 && pFriendly->getLoadedUnitCount() > 0)
                {
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const StepVector step = entryStep(dir);
                        if (ctx.liveMoveTurnsBetween(fCanon, fTile, fMp, {sTile.x + step.dx, sTile.y + step.dy}) <= 1)
                            return true;
                    }
                }
            }
            return false;
        }

        constexpr std::uint8_t BLOCK_SITE_FLAG_NEAR_FRIENDLY = 1;
        constexpr std::uint8_t BLOCK_SITE_FLAG_OCC_VACATE_WAVE0 = 2;

        std::vector<std::uint8_t> buildBlockDenialSiteFlags(
            LiveBoardFactCache & ctx, const SideUnitRoster & ownRoster, const SideUnitRoster & enemyRoster)
        {
            std::vector<std::uint8_t> flags;
            flags.reserve(enemyRoster.ownSiteTiles.size());
            for (const TilePoint sTile : enemyRoster.ownSiteTiles)
            {
                std::uint8_t mask = 0;
                if (anyFriendlyNearSite(ctx, ownRoster, sTile))
                {
                    mask |= BLOCK_SITE_FLAG_NEAR_FRIENDLY;
                    const bool isOpenWave0 =
                        std::ranges::find(enemyRoster.openWave0Tiles, sTile) != enemyRoster.openWave0Tiles.end();
                    if (!isOpenWave0)
                    {
                        Unit * pOcc = (ctx.map.onMap(sTile.x, sTile.y) && ctx.map.getTerrain(sTile.x, sTile.y) != nullptr)
                            ? ctx.map.getTerrain(sTile.x, sTile.y)->getUnit() : nullptr;
                        const bool occCanVacateWave0 = pOcc != nullptr && pOcc->getOwner() != nullptr &&
                            (ctx.knowledge.relation(pOcc->getOwner()->getPlayerID()) == Relation::Own ||
                             (pOcc->getOwner() == &enemyRoster.viewer && pOcc->getMovementpoints(QPoint(sTile.x, sTile.y)) > 0));
                        if (occCanVacateWave0)
                            mask |= BLOCK_SITE_FLAG_OCC_VACATE_WAVE0;
                    }
                }
                flags.push_back(mask);
            }
            return flags;
        }

        MilliFunds evalEnemyBlockJob(
            const BlkJob & job, const UnifiedProductionModel & mdl0, const UnifiedProductionModel * mdl1,
            const ProductionPlan & ePlan0, const ProductionPlan & ePlan1,
            std::span<const TilePoint> openWave0Tiles, std::span<const TilePoint> ownSiteTiles,
            MilliFunds eWave0Budget, MilliFunds eWave1Budget,
            bool hasParentPool, std::int64_t jobBudget, std::int64_t & jobWorkUsedOut,
            std::uint8_t & jobExhaustedOut)
        {
            const auto tileBuilt = [](const ProductionPlan & plan, TilePoint t) {
                return std::ranges::any_of(plan.orders, [t](const ProductionBuildOrder & o) { return o.tile == t; });
            };
            std::int64_t jobWork = std::max<std::int64_t>(0, jobBudget);
            std::int64_t * jobWorkPtr = hasParentPool ? &jobWork : nullptr;
            jobExhaustedOut = 0;
            if (job.kind == BlkJobKind::OpenWave0Without)
            {
                if (job.siteList.empty())
                    return std::max<MilliFunds>(0, ePlan0.totalValue - ePlan0.saveOnlyValue);
                MilliFunds certifiedWithout = 0;
                if (UnifiedProductionInternalAccess::tryLookupCertifiedLeaveOneOut(
                        mdl0, openWave0Tiles, job.sTile, eWave0Budget, certifiedWithout))
                {
                    jobWorkUsedOut = 1;
                    return std::max<MilliFunds>(0, ePlan0.totalValue - certifiedWithout);
                }
                const ProductionPlan p = mdl0.planBuilds(job.siteList, eWave0Budget, {}, jobWorkPtr);
                jobWorkUsedOut = p.workUsed;
                if (p.budgetExhausted || (hasParentPool && jobWork <= 0))
                    jobExhaustedOut = 1;
                return std::max<MilliFunds>(0, ePlan0.totalValue - p.totalValue);
            }
            if (job.kind == BlkJobKind::OccupiedWave0With)
            {
                const ProductionPlan planWith = mdl0.planBuilds(job.siteList, eWave0Budget, {}, jobWorkPtr);
                jobWorkUsedOut = planWith.workUsed;
                if (planWith.budgetExhausted || (hasParentPool && jobWork <= 0))
                    jobExhaustedOut = 1;
                if (!tileBuilt(planWith, job.sTile))
                    return 0;
                const MilliFunds baseVal = openWave0Tiles.empty() ? planWith.saveOnlyValue : ePlan0.totalValue;
                return std::max<MilliFunds>(0, planWith.totalValue - baseVal);
            }
            if (mdl1 == nullptr)
                return 0;
            if (job.siteList.empty())
                return std::max<MilliFunds>(0, ePlan1.totalValue - ePlan1.saveOnlyValue);
            MilliFunds certifiedWithout1 = 0;
            if (UnifiedProductionInternalAccess::tryLookupCertifiedLeaveOneOut(
                    *mdl1, ownSiteTiles, job.sTile, eWave1Budget, certifiedWithout1))
            {
                jobWorkUsedOut = 1;
                return std::max<MilliFunds>(0, ePlan1.totalValue - certifiedWithout1);
            }
            const ProductionPlan p1 = mdl1->planBuilds(job.siteList, eWave1Budget, {}, jobWorkPtr);
            jobWorkUsedOut = p1.workUsed;
            if (p1.budgetExhausted || (hasParentPool && jobWork <= 0))
                jobExhaustedOut = 1;
            return std::max<MilliFunds>(0, ePlan1.totalValue - p1.totalValue);
        }

        void runEnemyBlockDenialForSide(
            LiveBoardFactCache & ctx, const SideUnitRoster & ownRoster, const SideUnitRoster & enemyRoster,
            const UnifiedProductionModel & eModel0, const UnifiedProductionModel * eModel1,
            const ProductionPlan & ePlan0, const ProductionPlan & ePlan1,
            MilliFunds eWave0Budget, MilliFunds eWave1Budget,
            std::map<std::pair<int, int>, MilliFunds> & enemyBlockDenialByTile,
            std::vector<std::pair<TilePoint, MilliFunds>> * localEntriesOut = nullptr,
            bool * anyJobExhaustedOut = nullptr)
        {
            const auto tileBuilt = [](const ProductionPlan & plan, TilePoint t) {
                return std::ranges::any_of(plan.orders, [t](const ProductionBuildOrder & o) { return o.tile == t; });
            };
            std::vector<BlkJob> blkJobs;
            blkJobs.reserve(enemyRoster.ownSiteTiles.size() * 2);
            bool anyWave1Blk = false;
            for (const TilePoint sTile : enemyRoster.ownSiteTiles)
            {
                if (!anyFriendlyNearSite(ctx, ownRoster, sTile))
                    continue;
                const bool isOpenWave0 =
                    std::ranges::find(enemyRoster.openWave0Tiles, sTile) != enemyRoster.openWave0Tiles.end();
                if (isOpenWave0)
                {
                    if (!tileBuilt(ePlan0, sTile))
                        continue;
                    BlkJob job{sTile, BlkJobKind::OpenWave0Without, {}};
                    for (const TilePoint t : enemyRoster.openWave0Tiles)
                    {
                        if (t != sTile)
                            job.siteList.push_back(t);
                    }
                    blkJobs.push_back(std::move(job));
                }
                else
                {
                    Unit * pOcc = (ctx.map.onMap(sTile.x, sTile.y) && ctx.map.getTerrain(sTile.x, sTile.y) != nullptr)
                        ? ctx.map.getTerrain(sTile.x, sTile.y)->getUnit() : nullptr;
                    const bool occCanVacateWave0 = pOcc != nullptr && pOcc->getOwner() != nullptr &&
                        (ctx.knowledge.relation(pOcc->getOwner()->getPlayerID()) == Relation::Own ||
                         (pOcc->getOwner() == &enemyRoster.viewer && pOcc->getMovementpoints(QPoint(sTile.x, sTile.y)) > 0));
                    if (occCanVacateWave0)
                    {
                        BlkJob job{sTile, BlkJobKind::OccupiedWave0With, enemyRoster.openWave0Tiles};
                        job.siteList.push_back(sTile);
                        blkJobs.push_back(std::move(job));
                    }
                    if (!occCanVacateWave0 && eModel1 != nullptr && tileBuilt(ePlan1, sTile))
                    {
                        BlkJob job{sTile, BlkJobKind::Wave1Without, {}};
                        for (const TilePoint t : enemyRoster.ownSiteTiles)
                        {
                            if (t != sTile)
                                job.siteList.push_back(t);
                        }
                        anyWave1Blk = true;
                        blkJobs.push_back(std::move(job));
                    }
                }
            }
            if (blkJobs.empty())
                return;

            std::vector<MilliFunds> blkVals(blkJobs.size(), 0);
            std::vector<std::int64_t> blkWorkUsed(blkJobs.size(), 0);
            std::vector<std::uint8_t> blkExhausted(blkJobs.size(), 0);
            std::int64_t * parentWork = ownRoster.input.workLeft;
            const bool hasParentPool = parentWork != nullptr;
            std::vector<std::int64_t> jobBudgets(blkJobs.size(), 0);
            if (hasParentPool)
            {
                const std::int64_t avail = std::max<std::int64_t>(0, *parentWork);
                for (std::size_t jIdx = 0; jIdx < blkJobs.size(); ++jIdx)
                    jobBudgets[jIdx] = deterministicTaskWorkShare(avail, jIdx, blkJobs.size());
            }
            const int blkThreads = resolvedUnifiedThreadCount();
            if (blkJobs.size() >= 2 && blkThreads > 1 && !detail::threadLocalInUnifiedPool())
            {
                const int numWorkers = std::min(blkThreads, static_cast<int>(blkJobs.size()));
                std::vector<UnifiedProductionModel> wModels0;
                std::vector<UnifiedProductionModel> wModels1;
                wModels0.reserve(static_cast<std::size_t>(numWorkers));
                for (int w = 0; w < numWorkers; ++w)
                {
                    wModels0.push_back(eModel0.cloneForParallelWorker());
                    UnifiedProductionInternalAccess::bindWorkerMasterReadCaches(wModels0.back(), eModel0);
                }
                if (anyWave1Blk && eModel1 != nullptr)
                {
                    wModels1.reserve(static_cast<std::size_t>(numWorkers));
                    for (int w = 0; w < numWorkers; ++w)
                    {
                        wModels1.push_back(eModel1->cloneForParallelWorker());
                        UnifiedProductionInternalAccess::bindWorkerMasterReadCaches(wModels1.back(), *eModel1);
                    }
                }
                UnifiedThreadPool::instance().parallelFor(
                    static_cast<int>(blkJobs.size()), numWorkers,
                    [&](int workerIdx, int jIdx) {
                        auto & w0 = wModels0[static_cast<std::size_t>(workerIdx)];
                        UnifiedProductionInternalAccess::resetWorkerSearchCaches(w0);
                        UnifiedProductionModel * m1Ptr = nullptr;
                        if (static_cast<std::size_t>(workerIdx) < wModels1.size())
                        {
                            m1Ptr = &wModels1[static_cast<std::size_t>(workerIdx)];
                            UnifiedProductionInternalAccess::resetWorkerSearchCaches(*m1Ptr);
                        }
                        blkVals[static_cast<std::size_t>(jIdx)] = evalEnemyBlockJob(
                            blkJobs[static_cast<std::size_t>(jIdx)], w0,
                            m1Ptr, ePlan0, ePlan1, enemyRoster.openWave0Tiles, enemyRoster.ownSiteTiles,
                            eWave0Budget, eWave1Budget,
                            hasParentPool, jobBudgets[static_cast<std::size_t>(jIdx)],
                            blkWorkUsed[static_cast<std::size_t>(jIdx)],
                            blkExhausted[static_cast<std::size_t>(jIdx)]);
                    });
            }
            else
            {
                UnifiedProductionModel seq0 = eModel0.cloneForParallelWorker();
                UnifiedProductionInternalAccess::bindWorkerMasterReadCaches(seq0, eModel0);
                std::optional<UnifiedProductionModel> seq1;
                if (anyWave1Blk && eModel1 != nullptr)
                {
                    seq1.emplace(eModel1->cloneForParallelWorker());
                    UnifiedProductionInternalAccess::bindWorkerMasterReadCaches(*seq1, *eModel1);
                }
                for (std::size_t jIdx = 0; jIdx < blkJobs.size(); ++jIdx)
                {
                    UnifiedProductionInternalAccess::resetWorkerSearchCaches(seq0);
                    if (seq1.has_value())
                        UnifiedProductionInternalAccess::resetWorkerSearchCaches(*seq1);
                    blkVals[jIdx] = evalEnemyBlockJob(
                        blkJobs[jIdx], seq0, seq1 ? &*seq1 : nullptr, ePlan0, ePlan1,
                        enemyRoster.openWave0Tiles, enemyRoster.ownSiteTiles, eWave0Budget, eWave1Budget,
                        hasParentPool, jobBudgets[jIdx], blkWorkUsed[jIdx], blkExhausted[jIdx]);
                }
            }
            if (anyJobExhaustedOut != nullptr)
            {
                *anyJobExhaustedOut = std::ranges::any_of(blkExhausted, [](std::uint8_t v) { return v != 0; });
            }
            if (parentWork != nullptr)
            {
                for (const std::int64_t u : blkWorkUsed)
                    *parentWork = std::max<std::int64_t>(0, *parentWork - u);
            }
            for (std::size_t jIdx = 0; jIdx < blkJobs.size(); ++jIdx)
            {
                if (blkVals[jIdx] > 0)
                {
                    auto & dst = enemyBlockDenialByTile[std::pair{blkJobs[jIdx].sTile.x, blkJobs[jIdx].sTile.y}];
                    dst = std::max(dst, blkVals[jIdx]);
                    if (localEntriesOut != nullptr)
                    {
                        bool updated = false;
                        for (auto & entry : *localEntriesOut)
                        {
                            if (entry.first == blkJobs[jIdx].sTile)
                            {
                                entry.second = std::max(entry.second, blkVals[jIdx]);
                                updated = true;
                                break;
                            }
                        }
                        if (!updated)
                            localEntriesOut->emplace_back(blkJobs[jIdx].sTile, blkVals[jIdx]);
                    }
                }
            }
        }

        constexpr std::uint64_t ROLLOUT_HASH_INC = 0x9e3779b97f4a7c15ULL;
        constexpr std::uint64_t ROLLOUT_HASH_MUL1 = 0xbf58476d1ce4e5b9ULL;
        constexpr std::uint64_t ROLLOUT_HASH_MUL2 = 0x94d049bb133111ebULL;
        constexpr int ROLLOUT_HASH_SHIFT_A = 30;
        constexpr int ROLLOUT_HASH_SHIFT_B = 27;
        constexpr int ROLLOUT_HASH_SHIFT_C = 31;

        std::uint64_t mixRolloutHash(std::uint64_t acc, std::uint64_t value) noexcept
        {
            std::uint64_t z = acc ^ (value + ROLLOUT_HASH_INC);
            z = (z ^ (z >> ROLLOUT_HASH_SHIFT_A)) * ROLLOUT_HASH_MUL1;
            z = (z ^ (z >> ROLLOUT_HASH_SHIFT_B)) * ROLLOUT_HASH_MUL2;
            return z ^ (z >> ROLLOUT_HASH_SHIFT_C);
        }

        std::uint64_t fingerprintEnemyRolloutInput(
            qint32 ownerId, const ProductionModelInput & eInp,
            const std::vector<TilePoint> & openWave0Tiles,
            const std::vector<TilePoint> & ownSiteTiles,
            MilliFunds wave0Budget, MilliFunds income) noexcept
        {
            std::uint64_t h = mixRolloutHash(0, static_cast<std::uint64_t>(static_cast<std::uint32_t>(ownerId)));
            h = mixRolloutHash(h, static_cast<std::uint64_t>(eInp.width));
            h = mixRolloutHash(h, static_cast<std::uint64_t>(eInp.height));
            h = mixRolloutHash(h, static_cast<std::uint64_t>(eInp.horizonTurns));
            h = mixRolloutHash(h, static_cast<std::uint64_t>(wave0Budget));
            h = mixRolloutHash(h, static_cast<std::uint64_t>(income));
            h = mixRolloutHash(h, static_cast<std::uint64_t>(eInp.nextTurnRepairBill));
            h = mixRolloutHash(h, static_cast<std::uint64_t>(eInp.wave2RepairBill));
            h = mixRolloutHash(h, static_cast<std::uint64_t>(eInp.totalFriendlyCombatCapital));
            h = mixRolloutHash(h, static_cast<std::uint64_t>(eInp.totalEnemyCombatCapital));
            h = mixRolloutHash(h, static_cast<std::uint64_t>(eInp.templates.size()));
            h = mixRolloutHash(h, static_cast<std::uint64_t>(eInp.enemies.size()));
            h = mixRolloutHash(h, static_cast<std::uint64_t>(eInp.sites.size()));
            h = mixRolloutHash(h, static_cast<std::uint64_t>(eInp.properties.size()));
            h = mixRolloutHash(h, static_cast<std::uint64_t>(eInp.friendlyCombatUnits.size()));
            h = mixRolloutHash(h, static_cast<std::uint64_t>(openWave0Tiles.size()));
            h = mixRolloutHash(h, static_cast<std::uint64_t>(ownSiteTiles.size()));
            h = mixRolloutHash(h, static_cast<std::uint64_t>(eInp.computeOwnSiteSurpluses ? 1 : 0));
            for (const auto & e : eInp.enemies)
            {
                h = mixRolloutHash(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(e.tile.x)));
                h = mixRolloutHash(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(e.tile.y)));
                h = mixRolloutHash(h, static_cast<std::uint64_t>(std::llround(e.hp * UNIFIED_PROD_PERCENT_SCALE)));
            }
            for (const auto & fu : eInp.friendlyCombatUnits)
            {
                h = mixRolloutHash(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(fu.tile.x)));
                h = mixRolloutHash(h, static_cast<std::uint64_t>(static_cast<std::uint32_t>(fu.tile.y)));
                h = mixRolloutHash(h, static_cast<std::uint64_t>(fu.liveCapital));
            }
            return h;
        }

        void appendProjectedEnemyWave0Spawns(
            LiveBoardFactCache & ctx, SideUnitRoster & ownRoster, SideUnitRoster & enemyRoster,
            Player & enemyPlayer, const ProductionModelInput & eInp, const ProductionPlan & ePlan0)
        {
            if (ePlan0.orders.empty())
                return;
            std::vector<ProjectedProductionSpawn> enemySpawns = buildProjectedSpawnsForOrders(
                ctx, enemyPlayer, eInp, ePlan0, enemyRoster.templateProbes,
                enemyRoster.hostileLiveUnits, enemyRoster.hostileLiveUnitKis, true);
            for (auto & ps : enemySpawns)
            {
                ps.siteIdx = -1;
                for (std::size_t si = 0; si < ownRoster.input.sites.size(); ++si)
                {
                    if (ownRoster.input.sites[si].tile == ps.tile)
                    {
                        ps.siteIdx = static_cast<int>(si);
                        break;
                    }
                }
                ps.gridId = ps.movementPoints > 0
                    ? ctx.ensureInputGrid(enemyPlayer, ps.unitId, ownRoster.input, ownRoster.canonToLocal, ownRoster.localToCanon)
                    : -1;
                ownRoster.input.projectedEnemySpawns.push_back(std::move(ps));
            }
        }

        void projectWaveOrdersIntoInput(
            LiveBoardFactCache & ctx, SideUnitRoster & ownRoster,
            Player & enemyPlayer, const ProductionModelInput & eInp,
            const ProductionPlan & wavePlan, std::int32_t delayWave, bool enemyHasActivePower);

        UnifiedProductionModel buildOrReuseProductionModel(
            const std::optional<UnifiedProductionModel> & reusableStatic,
            const ProductionModelInput & input,
            std::vector<UnifiedProductionModel::PrecomputedForwardGrid> fwd,
            const UnifiedProductionInternalAccess::SurplusPrecomputeOptions & opts)
        {
            if (reusableStatic.has_value() && reusableStatic->input().grids.size() == input.grids.size())
            {
                return UnifiedProductionInternalAccess::cloneForNextWaveWithSurplusOptions(
                    *reusableStatic, input, opts);
            }
            return UnifiedProductionInternalAccess::buildModelWithSurplusOptions(input, std::move(fwd), opts);
        }

        void installAndPrewarmEnemyModels(
            UnifiedProductionModel & builtModel,
            std::vector<std::pair<std::int32_t, std::shared_ptr<UnifiedProductionModel>>> & reusedEnemyModels,
            bool computeEnemySiteSurpluses, std::int64_t * workLeft)
        {
            if (reusedEnemyModels.size() == 1)
                builtModel.installPrecomputedEnemyModel(std::move(reusedEnemyModels.front().second), workLeft);
            else if (reusedEnemyModels.size() >= 2)
                builtModel.installPrecomputedEnemyModels(std::move(reusedEnemyModels), workLeft);
            if (computeEnemySiteSurpluses)
                builtModel.prewarmForParallelEval(true, workLeft);
        }

        void rolloutSingleEnemyAndProject(
            LiveBoardFactCache & ctx, SideUnitRoster & ownRoster, Player & enemyPlayer,
            bool computeEnemyBlockDenial, const std::vector<MilliFunds> & ownFutureCombatCap,
            std::size_t ownProdSiteCnt, MilliFunds liveSiloSwingOwn, MilliFunds liveSiloSwingEnemy,
            std::vector<MilliFunds> & totalEnemyFutureCombatCap, std::size_t & totalEnemyProdSiteCnt,
            std::map<std::pair<int, int>, MilliFunds> & enemyBlockDenialByTile,
            double & plS3Prep, double & plS3Em0, double & plS3Em1, double & plS3Blk, ProfTimer & timer,
            std::shared_ptr<UnifiedProductionModel> * reusedEnemyModelOut = nullptr,
            EnemyProdRolloutCache * pEnemyRolloutCache = nullptr)
        {
            const qint32 unitLimit = ctx.pRules != nullptr ? ctx.pRules->getUnitLimit() : 0;
            if (unitLimit > 0 && ctx.ownerUnitCount(enemyPlayer) >= unitLimit)
                return;
            const MilliFunds eIncome = ctx.ownerIncome(enemyPlayer);
            const MilliFunds eRawWave0Budget = ctx.ownerFunds(enemyPlayer) + eIncome;
            const auto ownerId = enemyPlayer.getPlayerID();
            const auto publishDawnFinance = [&](MilliFunds funds, MilliFunds firstRepair, MilliFunds secondRepair) {
                for (std::size_t i = 0; i < ownRoster.siteEnemyOwnerId.size(); ++i)
                    if (ownRoster.siteEnemyOwnerId[i] == ownerId)
                        ownRoster.input.sites[i].ownerDawnFinance = ProductionDawnFinance{
                            funds, eIncome, firstRepair, secondRepair, ownerId};
            };
            if (eRawWave0Budget <= 0 && eIncome <= 0)
            {
                publishDawnFinance(0, 0, 0);
                return;
            }

            ProductionModelInput eInp;
            eInp.width = ownRoster.input.width;
            eInp.height = ownRoster.input.height;
            eInp.horizonTurns = ownRoster.input.horizonTurns;
            eInp.capturePointsToCapture = ownRoster.input.capturePointsToCapture;
            eInp.useAdvanceWars4DamageFormula = ownRoster.input.useAdvanceWars4DamageFormula;
            eInp.terrainDefensePerStarPct = ownRoster.input.terrainDefensePerStarPct;
            eInp.hpDefenseReduction = ownRoster.input.hpDefenseReduction;
            eInp.currentFunds = eRawWave0Budget;
            eInp.nextTurnIncome = eIncome;
            eInp.enemyRolloutPreprojected = true;
            collectImmobileFerryOccupancy(eInp, ctx.map, ctx.knowledge, enemyPlayer);
            eInp.computeEnemySiteSurpluses = false;
            eInp.computeOwnSiteSurpluses = true;
            eInp.workLeft = ownRoster.input.workLeft;
            eInp.planWorkBudget = ownRoster.input.planWorkBudget;

            SideUnitRoster enemyRoster{.viewer = enemyPlayer, .input = eInp};
            collectSitesForSide(ctx, enemyRoster, &ownRoster.input);
            collectOwnUnitsForSide(ctx, enemyRoster);
            const MilliFunds eWave0Budget = std::max<MilliFunds>(0, eRawWave0Budget - enemyRoster.repairWave0);
            eInp.currentFunds = eWave0Budget;
            eInp.nextTurnRepairBill = std::min(eWave0Budget + eIncome, enemyRoster.repairWave1);
            eInp.wave2RepairBill = std::min(eIncome, enemyRoster.repairWave2);
            publishDawnFinance(eWave0Budget, eInp.nextTurnRepairBill, eInp.wave2RepairBill);
            if (eWave0Budget <= 0 && eIncome <= 0)
                return;

            collectHostileUnitsForSide(ctx, enemyRoster);
            populateTransportAndSpatialTemplates(ctx, enemyPlayer, eInp.templates, enemyRoster.templateProbes, enemyRoster.templateById);
            populateFuelEndangeredUnits(ctx, enemyPlayer, enemyRoster.ownLiveUnits, eInp.horizonTurns, eInp.fuelEndangeredUnits);
            adjustOperationalCostsForSide(ctx, eInp, enemyRoster.hostileLiveUnits, enemyPlayer, enemyRoster.ownLiveUnits, enemyRoster.templateProbes);
            measureDomainCorridorWidths(ctx, eInp, nullptr, &enemyRoster.hostileLiveUnits, enemyRoster.hostileLiveUnits.size());

            std::vector<LiveFriendlyPlan> eOrder;
            std::vector<std::vector<PositiveEnemyTrade>> eTrades;
            applyLiveSideCoverage(ctx, enemyRoster, eOrder, eTrades, enemyRoster.deferredCapperCovOrder);
            applyFfaRivalCoverage(ctx, eInp, enemyRoster.hostileLiveUnits, enemyRoster.hostileLiveUnits.size(), enemyRoster.ownSiteTiles);
            QPoint eSamplePos(0, 0);
            if (!enemyRoster.ownSiteTiles.empty())
                eSamplePos = QPoint(enemyRoster.ownSiteTiles.front().x, enemyRoster.ownSiteTiles.front().y);
            else if (!enemyRoster.homeTargets.empty())
                eSamplePos = QPoint(enemyRoster.homeTargets.front().x, enemyRoster.homeTargets.front().y);
            fillTemplateDamageMatrix(ctx, eInp, enemyPlayer, enemyRoster.templateProbes, enemyRoster.hostileLiveUnits, eSamplePos);

            std::size_t eOwnProdSiteCnt = 0;
            const MilliFunds eSiteMaxCapSum = computeSiteMaxCapSum(eInp.sites, eInp.templates, OwnerSign::Ours, eOwnProdSiteCnt);
            totalEnemyProdSiteCnt += eOwnProdSiteCnt;
            const std::vector<MilliFunds> eProjectedIncome =
                projectSideCaptureIncomeCurve(ctx, enemyRoster, eIncome, eInp.horizonTurns);
            eInp.futureCombatCapByTurn = buildProjectedCombatCapCurve(
                eInp.totalFriendlyCombatCapital, eWave0Budget, eIncome, eSiteMaxCapSum, eInp.horizonTurns, eProjectedIncome);
            eInp.enemyFutureCombatCapByTurn = ownFutureCombatCap;
            collectVictoryAndPropertiesForSide(ctx, enemyRoster, eInp.futureCombatCapByTurn, ownFutureCombatCap);
            reserveEnemyConnectedGroundSites(ctx, enemyRoster);
            computeEnemyPerTurnThreats(ctx, enemyRoster, enemyRoster.hostileLiveUnits);
            std::vector<std::uint8_t> eThreatMask;
            computeImmediateThreatMaskForSide(ctx, eInp, enemyPlayer, enemyRoster.hostileLiveUnits, enemyRoster.ownLiveUnits, enemyRoster.ownLiveUnitKis, eThreatMask);
            std::optional<UnifiedProductionModel> reusableEnemyStatic;
            runThreatAndTerritoryPassForSide(
                ctx, enemyRoster, eThreatMask, eOwnProdSiteCnt, ownProdSiteCnt,
                eInp.futureCombatCapByTurn, ownFutureCombatCap,
                liveSiloSwingEnemy, liveSiloSwingOwn, eOrder, eTrades, &reusableEnemyStatic);
            plS3Prep += timer.lapMs();

            std::int64_t * const sideWork = ownRoster.input.workLeft;
            const bool hasSideWork = sideWork != nullptr;
            const std::int64_t sideStart = hasSideWork ? std::max<std::int64_t>(0, *sideWork) : 0;
            const bool enemyHasActivePower = ctx.playerHasActivePower(enemyPlayer);
            const qint32 viewerId = ownRoster.viewer.getPlayerID();
            const std::vector<std::uint8_t> curBlockSiteFlags =
                (pEnemyRolloutCache != nullptr && computeEnemyBlockDenial)
                ? buildBlockDenialSiteFlags(ctx, ownRoster, enemyRoster)
                : std::vector<std::uint8_t>{};
            const std::uint64_t inputFingerprint = pEnemyRolloutCache != nullptr
                ? fingerprintEnemyRolloutInput(ownerId, eInp, enemyRoster.openWave0Tiles,
                                               enemyRoster.ownSiteTiles, eWave0Budget, eIncome)
                : 0;
            if (pEnemyRolloutCache != nullptr)
            {
                eInp.workLeft = nullptr;
                for (const CachedEnemyProdSnapshot & snap : pEnemyRolloutCache->entries())
                {
                    if (snap.viewerPlayerId != viewerId || snap.enemyPlayerId != ownerId ||
                        snap.inputFingerprint != inputFingerprint ||
                        snap.wave0Budget != eWave0Budget || snap.income != eIncome ||
                        snap.hasSideWork != hasSideWork ||
                        snap.openWave0Tiles != enemyRoster.openWave0Tiles ||
                        snap.ownSiteTiles != enemyRoster.ownSiteTiles)
                    {
                        continue;
                    }
                    const bool waveBudgetOk = (sideStart == snap.cachedSideBudget) ||
                        (!snap.anyWaveBudgetExhausted && sideStart >= snap.requiredWaveSideBudget);
                    const bool blockBudgetOk = !computeEnemyBlockDenial ||
                        (snap.hasBlockDenial && snap.blockDenialSiteFlags == curBlockSiteFlags &&
                         ((sideStart == snap.cachedSideBudget) ||
                          (!snap.blockDenialBudgetExhausted && sideStart >= snap.requiredBlockSideBudget)));
                    if (!waveBudgetOk || !blockBudgetOk || !(snap.input == eInp))
                        continue;
                    if (hasSideWork)
                    {
                        const std::int64_t totalUsed = snap.waveWorkUsed +
                            (computeEnemyBlockDenial ? snap.blockDenialWorkUsed : 0);
                        *sideWork = std::max<std::int64_t>(0, *sideWork - totalUsed);
                    }
                    if (reusedEnemyModelOut != nullptr)
                        *reusedEnemyModelOut = snap.model0;
                    projectWaveOrdersIntoInput(ctx, ownRoster, enemyPlayer, eInp, snap.plan0, 0, enemyHasActivePower);
                    if (computeEnemyBlockDenial)
                        appendProjectedEnemyWave0Spawns(ctx, ownRoster, enemyRoster, enemyPlayer, eInp, snap.plan0);
                    plS3Em0 += timer.lapMs();
                    for (std::size_t k = 0; k < snap.tauPlans.size(); ++k)
                    {
                        projectWaveOrdersIntoInput(
                            ctx, ownRoster, enemyPlayer, eInp, snap.tauPlans[k],
                            static_cast<std::int32_t>(k + 1), enemyHasActivePower);
                    }
                    for (std::size_t tau = 0; tau < totalEnemyFutureCombatCap.size() && tau < snap.rolledCap.size(); ++tau)
                        totalEnemyFutureCombatCap[tau] += std::max<MilliFunds>(0, snap.rolledCap[tau] - snap.liveBase);
                    plS3Em1 += timer.lapMs();
                    if (computeEnemyBlockDenial)
                    {
                        for (const auto & [tile, val] : snap.blockDenialEntries)
                        {
                            auto & dst = enemyBlockDenialByTile[std::pair{tile.x, tile.y}];
                            dst = std::max(dst, val);
                        }
                        plS3Blk += timer.lapMs();
                    }
                    return;
                }
                eInp.workLeft = sideWork;
            }

            const std::int64_t workBeforePre = hasSideWork ? std::max<std::int64_t>(0, *sideWork) : 0;
            const bool canReuseEnemyStatic = reusableEnemyStatic.has_value() &&
                reusableEnemyStatic->input().grids.size() == eInp.grids.size();
            auto eFwd0 = canReuseEnemyStatic
                ? std::vector<UnifiedProductionModel::PrecomputedForwardGrid>{}
                : ctx.collectPrecomputedForward(enemyRoster.canonToLocal, false);
            const UnifiedProductionInternalAccess::SurplusPrecomputeOptions enemySurplusOpts{
                .skipUnthreatenedOwnSites = !computeEnemyBlockDenial};
            std::shared_ptr<UnifiedProductionModel> eModel0Ptr;
            runOffMainThreadWithUiPump([&]() {
                eModel0Ptr = std::make_shared<UnifiedProductionModel>(
                    buildOrReuseProductionModel(reusableEnemyStatic, eInp, std::move(eFwd0), enemySurplusOpts));
                eModel0Ptr->clearStoredWorkPointer();
            });
            UnifiedProductionModel & eModel0 = *eModel0Ptr;
            const std::int64_t workAfterPre = hasSideWork ? std::max<std::int64_t>(0, *sideWork) : 0;
            const std::int64_t preUsed = std::max<std::int64_t>(0, workBeforePre - workAfterPre);
            bool anyWaveExhausted = hasSideWork && preUsed > 0 && workAfterPre <= 0;

            const std::int64_t sideBudget = workAfterPre;
            const std::int64_t wave0Share = sideBudget / 2;
            std::int64_t wave0Work = wave0Share;
            ProductionPlan ePlan0{.remainingFunds = eWave0Budget};
            if (!enemyRoster.openWave0Tiles.empty())
            {
                runOffMainThreadWithUiPump([&]() {
                    ePlan0 = eModel0.planBuilds(enemyRoster.openWave0Tiles, eWave0Budget, {},
                                                hasSideWork ? &wave0Work : nullptr);
                });
            }
            constexpr std::int64_t UNSAFE_SINGLE_PASS_MIN_BUDGET = std::numeric_limits<std::int64_t>::max();
            std::int64_t used0 = 0;
            std::int64_t wave0MinBudget = 0;
            if (hasSideWork)
            {
                used0 = std::max<std::int64_t>(0, wave0Share - std::max<std::int64_t>(0, wave0Work));
                *sideWork = std::max<std::int64_t>(0, *sideWork - used0);
                if (ePlan0.budgetExhausted ||
                    (!enemyRoster.openWave0Tiles.empty() &&
                     (wave0Work <= 0 || ePlan0.exactSinglePassMinBudget == UNSAFE_SINGLE_PASS_MIN_BUDGET)))
                {
                    anyWaveExhausted = true;
                }
                else if (!enemyRoster.openWave0Tiles.empty())
                {
                    wave0MinBudget = std::max(used0 + 1, ePlan0.exactSinglePassMinBudget);
                }
            }
            if (reusedEnemyModelOut != nullptr)
                *reusedEnemyModelOut = eModel0Ptr;
            projectWaveOrdersIntoInput(ctx, ownRoster, enemyPlayer, eInp, ePlan0, 0, enemyHasActivePower);
            if (computeEnemyBlockDenial)
                appendProjectedEnemyWave0Spawns(ctx, ownRoster, enemyRoster, enemyPlayer, eInp, ePlan0);
            plS3Em0 += timer.lapMs();

            const std::int32_t eRollH = std::max<std::int32_t>(1, eInp.horizonTurns);
            const MilliFunds eLiveBase = eInp.totalFriendlyCombatCapital;
            std::vector<MilliFunds> eRolledCap(static_cast<std::size_t>(eRollH), eLiveBase);
            MilliFunds eAccCap = eLiveBase;
            for (const auto & ord : ePlan0.orders)
            {
                if (ord.templateIndex >= 0 && static_cast<std::size_t>(ord.templateIndex) < eInp.templates.size() &&
                    eInp.templates[static_cast<std::size_t>(ord.templateIndex)].hasWeapons)
                {
                    eAccCap += std::max<MilliFunds>(0, ord.survivingCapital);
                }
            }
            eRolledCap[0] = eAccCap;

            struct TauWorkStep
            {
                std::int64_t carryUsed{0};
                std::int64_t tauUsed{0};
                std::int64_t minBudget{0};
                std::int32_t remWaves{1};
            };
            std::vector<TauWorkStep> tauWorkSteps;
            std::vector<ProductionPlan> recordedTauPlans;
            std::optional<UnifiedProductionModel> eModel1;
            ProductionPlan ePlan1;
            const MilliFunds eWave1Budget = std::max<MilliFunds>(0, ePlan0.remainingFunds + eIncome - eInp.nextTurnRepairBill);
            {
                ProductionModelInput curEInp = eModel0.input();
                const UnifiedProductionModel * curModelPtr = &eModel0;
                std::optional<UnifiedProductionModel> rollingModel;
                ProductionPlan prevPlan = ePlan0;
                std::int32_t rolledUpTo = 0;
                for (std::int32_t tau = 1; tau < eRollH - 1; ++tau)
                {
                    const MilliFunds repairTau = curModelPtr->input().nextTurnRepairBill;
                    curEInp.horizonTurns = std::max<std::int32_t>(2, eRollH - tau);
                    curEInp.computeOwnSiteSurpluses = false;
                    const std::int64_t beforeCarry = hasSideWork ? std::max<std::int64_t>(0, *sideWork) : 0;
                    if (!curModelPtr->carryPurchasesForward(curEInp, prevPlan, true, ownRoster.input.workLeft))
                    {
                        if (hasSideWork)
                            anyWaveExhausted = true;
                        break;
                    }
                    const std::int64_t afterCarry = hasSideWork ? std::max<std::int64_t>(0, *sideWork) : 0;
                    const std::int64_t carryUsed = std::max<std::int64_t>(0, beforeCarry - afterCarry);
                    const MilliFunds waveBudget = std::max<MilliFunds>(
                        0, prevPlan.remainingFunds + curEInp.nextTurnIncome - repairTau);
                    const bool hasPendingClaimIncome = std::ranges::any_of(
                        curEInp.properties, [&](const ProductionCapturableProperty & cp) {
                            return cp.income > 0 && cp.claimedTurn > 0 && cp.claimedTurn < curEInp.horizonTurns;
                        });
                    if (waveBudget <= 0 && curEInp.nextTurnIncome <= 0 && !hasPendingClaimIncome)
                        break;
                    const std::int32_t remWaves = std::max<std::int32_t>(1, (eRollH - 1) - tau);
                    const std::int64_t curRem = hasSideWork ? std::max<std::int64_t>(0, *sideWork) : 0;
                    const std::int64_t tauShare = curRem / static_cast<std::int64_t>(remWaves);
                    std::int64_t tauWork = tauShare;
                    curEInp.currentFunds = waveBudget;
                    curEInp.workLeft = hasSideWork ? &tauWork : nullptr;
                    std::optional<UnifiedProductionModel> nextMdlOpt;
                    ProductionPlan tauPlan;
                    runOffMainThreadWithUiPump([&]() {
                        nextMdlOpt.emplace(curModelPtr->cloneForNextWave(curEInp));
                        nextMdlOpt->clearStoredWorkPointer();
                        tauPlan = nextMdlOpt->planBuilds(
                            enemyRoster.ownSiteTiles, waveBudget, {}, hasSideWork ? &tauWork : nullptr);
                    });
                    UnifiedProductionModel & nextMdl = *nextMdlOpt;
                    std::int64_t tauUsed = 0;
                    std::int64_t tauMinBudget = 0;
                    if (hasSideWork)
                    {
                        tauUsed = std::max<std::int64_t>(0, tauShare - std::max<std::int64_t>(0, tauWork));
                        *sideWork = std::max<std::int64_t>(0, *sideWork - tauUsed);
                        if (tauPlan.budgetExhausted || tauWork <= 0 ||
                            tauPlan.exactSinglePassMinBudget == UNSAFE_SINGLE_PASS_MIN_BUDGET)
                        {
                            anyWaveExhausted = true;
                        }
                        else
                        {
                            tauMinBudget = std::max(tauUsed + 1, tauPlan.exactSinglePassMinBudget);
                        }
                    }
                    tauWorkSteps.push_back(TauWorkStep{carryUsed, tauUsed, tauMinBudget, remWaves});
                    if (pEnemyRolloutCache != nullptr)
                        recordedTauPlans.push_back(tauPlan);
                    if (tau == 1)
                    {
                        ePlan1 = tauPlan;
                        eModel1.emplace(nextMdl);
                    }
                    projectWaveOrdersIntoInput(ctx, ownRoster, enemyPlayer, eInp, tauPlan, tau, enemyHasActivePower);
                    for (const auto & ord : tauPlan.orders)
                    {
                        if (ord.templateIndex < 0 || static_cast<std::size_t>(ord.templateIndex) >= eInp.templates.size())
                            continue;
                        const auto & et = eInp.templates[static_cast<std::size_t>(ord.templateIndex)];
                        if (et.hasWeapons)
                            eAccCap += std::max<MilliFunds>(0, ord.survivingCapital);
                    }
                    eRolledCap[static_cast<std::size_t>(tau)] = eAccCap;
                    rolledUpTo = tau;
                    prevPlan = tauPlan;
                    rollingModel.emplace(std::move(nextMdl));
                    curModelPtr = &(*rollingModel);
                }
                for (std::int32_t tau = rolledUpTo + 1; tau < eRollH; ++tau)
                    eRolledCap[static_cast<std::size_t>(tau)] = eAccCap;
            }
            for (std::size_t tau = 0; tau < totalEnemyFutureCombatCap.size() && tau < eRolledCap.size(); ++tau)
                totalEnemyFutureCombatCap[tau] += std::max<MilliFunds>(0, eRolledCap[tau] - eLiveBase);
            plS3Em1 += timer.lapMs();

            const std::int64_t workAfterWaves = hasSideWork ? std::max<std::int64_t>(0, *sideWork) : 0;
            const std::int64_t waveWorkUsed = std::max<std::int64_t>(0, sideStart - workAfterWaves);
            std::vector<std::pair<TilePoint, MilliFunds>> localBlockEntries;
            std::int64_t blockDenialWorkUsed = 0;
            bool blockDenialExhausted = false;
            if (computeEnemyBlockDenial)
            {
                bool anyBlockJobExhausted = false;
                runEnemyBlockDenialForSide(
                    ctx, ownRoster, enemyRoster, eModel0, eModel1 ? &(*eModel1) : nullptr,
                    ePlan0, ePlan1, eWave0Budget, eWave1Budget, enemyBlockDenialByTile,
                    pEnemyRolloutCache != nullptr ? &localBlockEntries : nullptr,
                    &anyBlockJobExhausted);
                const std::int64_t workAfterBlk = hasSideWork ? std::max<std::int64_t>(0, *sideWork) : 0;
                blockDenialWorkUsed = std::max<std::int64_t>(0, workAfterWaves - workAfterBlk);
                blockDenialExhausted = anyBlockJobExhausted || (hasSideWork && workAfterBlk <= 0);
                plS3Blk += timer.lapMs();
            }

            if (pEnemyRolloutCache != nullptr)
            {
                const bool waveRequiresExactBudget =
                    anyWaveExhausted || UnifiedProductionInternalAccess::surplusWorkExhausted(eModel0);
                std::int64_t reqWave = 0;
                if (waveRequiresExactBudget)
                {
                    reqWave = sideStart;
                }
                else
                {
                    for (std::size_t rev = tauWorkSteps.size(); rev > 0; --rev)
                    {
                        const auto & step = tauWorkSteps[rev - 1];
                        const std::int64_t minForShare =
                            step.minBudget * static_cast<std::int64_t>(step.remWaves);
                        reqWave = std::max(reqWave + step.tauUsed, minForShare) + step.carryUsed;
                    }
                    const std::int64_t waveAfterPreReq = std::max(reqWave + used0, wave0MinBudget * 2);
                    reqWave = std::max(
                        UnifiedProductionInternalAccess::surplusMinWorkBudget(eModel0),
                        waveAfterPreReq + preUsed);
                }
                CachedEnemyProdSnapshot snap;
                snap.viewerPlayerId = viewerId;
                snap.enemyPlayerId = ownerId;
                snap.inputFingerprint = inputFingerprint;
                snap.input = eInp;
                snap.input.workLeft = nullptr;
                snap.openWave0Tiles = enemyRoster.openWave0Tiles;
                snap.ownSiteTiles = enemyRoster.ownSiteTiles;
                snap.wave0Budget = eWave0Budget;
                snap.income = eIncome;
                snap.hasSideWork = hasSideWork;
                snap.cachedSideBudget = sideStart;
                snap.requiredWaveSideBudget = reqWave;
                snap.anyWaveBudgetExhausted = waveRequiresExactBudget;
                snap.waveWorkUsed = waveWorkUsed;
                snap.model0 = eModel0Ptr;
                snap.plan0 = ePlan0;
                snap.tauPlans = std::move(recordedTauPlans);
                snap.rolledCap = std::move(eRolledCap);
                snap.liveBase = eLiveBase;
                snap.hasBlockDenial = computeEnemyBlockDenial;
                snap.blockDenialBudgetExhausted = blockDenialExhausted;
                snap.requiredBlockSideBudget = sideStart;
                snap.blockDenialWorkUsed = blockDenialWorkUsed;
                if (computeEnemyBlockDenial)
                {
                    snap.blockDenialSiteFlags = curBlockSiteFlags;
                    snap.blockDenialEntries = std::move(localBlockEntries);
                }
                auto & entries = pEnemyRolloutCache->entries();
                bool replaced = false;
                for (auto & existing : entries)
                {
                    if (existing.viewerPlayerId == viewerId && existing.enemyPlayerId == ownerId)
                    {
                        existing = std::move(snap);
                        replaced = true;
                        break;
                    }
                }
                if (!replaced)
                    entries.push_back(std::move(snap));
            }
        }

        void populateEnemySiteCountersAndBlockDenial(
            LiveBoardFactCache & ctx, SideUnitRoster & ownRoster,
            const std::map<std::pair<int, int>, MilliFunds> & enemyBlockDenialByTile)
        {
            struct EnemySpawnProbe
            {
                Unit * unit{nullptr};
                int gridId{-1};
                MilliFunds cost{0};
                std::int32_t move{0};
                std::int32_t minR{1};
                std::int32_t maxR{1};
                bool canMoveAndFire{true};
            };
            using EnemySpawnSigEntry = std::tuple<QString, int, MilliFunds, std::int32_t, std::int32_t, std::int32_t, bool>;
            std::map<std::pair<int, std::vector<EnemySpawnSigEntry>>, std::vector<std::pair<int, EnemySiteCounterThreat>>> cacheBySig;

            for (const auto & prop : ctx.properties)
            {
                if (!prop.canProduce || ctx.knowledge.relation(prop.ownerId) != Relation::Enemy || !ctx.map.onMap(prop.x, prop.y))
                    continue;
                Building * pBuilding = ctx.map.getTerrain(prop.x, prop.y)->getBuilding();
                Player * pEnemy = (prop.ownerId >= 0 && prop.ownerId < ctx.map.getPlayerCount()) ? ctx.map.getPlayer(prop.ownerId) : nullptr;
                if (pBuilding == nullptr || pEnemy == nullptr)
                    continue;
                const TilePoint siteTile{prop.x, prop.y};
                if (const auto bIt = enemyBlockDenialByTile.find(std::pair{siteTile.x, siteTile.y});
                    bIt != enemyBlockDenialByTile.end() && bIt->second > 0)
                {
                    ownRoster.input.enemySiteBlockValue.emplace(std::pair{siteTile.x, siteTile.y}, bIt->second);
                }

                const MilliFunds enemyBudget = ctx.ownerFunds(*pEnemy) + ctx.ownerIncome(*pEnemy);
                const QStringList & enemyAllowed = ctx.ownerBuildList(*pEnemy);
                const QPoint pos(prop.x, prop.y);
                std::vector<EnemySpawnProbe> spawns;
                std::vector<EnemySpawnSigEntry> spawnSig;
                for (const QString & unitId : pBuilding->getConstructionList())
                {
                    if (!isAllowedForPlayer(unitId, enemyAllowed))
                        continue;
                    Unit & probe = ctx.getDetachedProbe(*pEnemy, unitId);
                    if (!probe.hasWeapons())
                        continue;
                    const MilliFunds cost = ctx.queryPlayerUnitCost(*pEnemy, unitId, pos, probe);
                    if (cost <= 0 || cost > enemyBudget)
                        continue;
                    const bool canMoveFire = probe.canMoveAndFire(pos);
                    if (!canMoveFire)
                        continue;
                    const std::int32_t move = std::max<qint32>(0, probe.getMovementpoints(pos));
                    const auto [rawMinR, rawMaxR] = probe.getAttackRangeBounds(pos);
                    const std::int32_t minR = std::max<qint32>(1, rawMinR);
                    const std::int32_t maxR = std::max(minR, static_cast<std::int32_t>(rawMaxR));
                    const int spGridId = move > 0
                        ? ctx.ensureInputGrid(*pEnemy, unitId, ownRoster.input, ownRoster.canonToLocal, ownRoster.localToCanon)
                        : -1;
                    spawns.push_back({&probe, spGridId, cost, move, minR, maxR, canMoveFire});
                    spawnSig.emplace_back(unitId, spGridId, cost, move, minR, maxR, canMoveFire);
                }
                if (spawns.empty())
                    continue;

                const auto sigKey = std::pair{prop.ownerId, std::move(spawnSig)};
                auto sigIt = cacheBySig.find(sigKey);
                if (sigIt == cacheBySig.end())
                {
                    std::vector<std::pair<int, EnemySiteCounterThreat>> computed;
                    computed.reserve(ownRoster.ownLiveUnits.size());
                    for (std::size_t fi = 0; fi < ownRoster.ownLiveUnits.size() && fi < ownRoster.ownLiveUnitKis.size(); ++fi)
                    {
                        Unit * pFriendly = ownRoster.ownLiveUnits[fi];
                        const int ki = ownRoster.ownLiveUnitKis[fi];
                        if (pFriendly == nullptr || ki < 0 || static_cast<std::size_t>(ki) >= ctx.knowledge.units().size())
                            continue;
                        const auto & known = ctx.knowledge.units()[static_cast<std::size_t>(ki)];
                        Player & fOwner = pFriendly->getOwner() != nullptr ? *pFriendly->getOwner() : ownRoster.viewer;
                        const QPoint fPt(known.x, known.y);
                        const MilliFunds fCost = (static_cast<std::size_t>(ki) < ctx.liveUnitCostByKi.size() &&
                                                  ctx.liveUnitCostByKi[static_cast<std::size_t>(ki)] >= 0)
                            ? ctx.liveUnitCostByKi[static_cast<std::size_t>(ki)]
                            : ctx.queryPlayerUnitCost(fOwner, known.unitId, fPt, *pFriendly);
                        const double fHp = std::max(0.0, static_cast<double>(pFriendly->getHp()));
                        const double fDefBonus = (static_cast<std::size_t>(ki) < ctx.liveUnitDefNoTerrainByKi.size() &&
                                                  !std::isnan(ctx.liveUnitDefNoTerrainByKi[static_cast<std::size_t>(ki)]))
                            ? ctx.liveUnitDefNoTerrainByKi[static_cast<std::size_t>(ki)]
                            : ctx.effectiveUnitDefenseBonusNoTerrain(*pFriendly, fPt, ownRoster.input.terrainDefensePerStarPct, ownRoster.input.hpDefenseReduction);
                        const qint32 fDefStars = (static_cast<std::size_t>(ki) < ctx.liveUnitDefStarsByKi.size() &&
                                                  ctx.liveUnitDefStarsByKi[static_cast<std::size_t>(ki)] >= 0)
                            ? ctx.liveUnitDefStarsByKi[static_cast<std::size_t>(ki)] : 0;
                        const double fDefFactor = UnifiedProductionModel::combatDefenseFactor(
                            fDefBonus, fDefStars, fHp, !pFriendly->useTerrainDefense(),
                            ownRoster.input.useAdvanceWars4DamageFormula, ownRoster.input.terrainDefensePerStarPct, ownRoster.input.hpDefenseReduction);
                        EnemySiteCounterThreat bestThreat;
                        double bestTrade = 0.0;
                        double bestRawDmg = 0.0;
                        for (const auto & sp : spawns)
                        {
                            const double rawDmg = ctx.oracle.baseDamageWithAmmo(*sp.unit, *pFriendly, sp.minR, sp.minR, sp.maxR);
                            if (rawDmg <= 0.0)
                                continue;
                            const double offScale = ctx.queryAttackOffenseScale(
                                *pEnemy, *sp.unit, pos, &fOwner, pFriendly, fPt, false, true, false);
                            const double scaledDmg = rawDmg * offScale * fDefFactor;
                            const double dealtHp = std::min(fHp, scaledDmg / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                            const double fAfterHp = std::max(0.0, fHp - dealtHp);
                            const std::int32_t fMinR = std::max<std::int32_t>(1, known.minRange);
                            const std::int32_t fMaxR = std::max(fMinR, static_cast<std::int32_t>(known.maxRange));
                            double rawRet = 0.0;
                            double scaledRet = 0.0;
                            if (fAfterHp > 0.0 && known.hasWeapons &&
                                canCounterAtDist(sp.minR, fMinR, fMaxR, ctx.queryCanCounterOnRangeAttacks(fOwner, *pFriendly)))
                            {
                                rawRet = std::max(0.0, ctx.oracle.baseDamageWithAmmo(*pFriendly, *sp.unit, sp.minR, fMinR, fMaxR));
                                if (rawRet > 0.0)
                                {
                                    scaledRet = rawRet * ctx.queryAttackOffenseScale(
                                        fOwner, *pFriendly, fPt, pEnemy, sp.unit, pos, true, false, true);
                                }
                            }
                            const double retHp = fAfterHp > 0.0
                                ? std::min(UNIFIED_PROD_FULL_HP,
                                           (scaledRet * (fAfterHp / UNIFIED_PROD_FULL_HP)) / UNIFIED_PROD_HP_PERCENT_PER_STEP)
                                : 0.0;
                            const double netTrade = (static_cast<double>(fCost) * dealtHp) / UNIFIED_PROD_FULL_HP -
                                (static_cast<double>(sp.cost) * retHp) / UNIFIED_PROD_FULL_HP;
                            if (netTrade > bestTrade || (netTrade == bestTrade && rawDmg > bestRawDmg))
                            {
                                bestTrade = netTrade;
                                bestRawDmg = rawDmg;
                                bestThreat = EnemySiteCounterThreat{
                                    .gridId = sp.gridId,
                                    .movementPoints = sp.move,
                                    .minRange = sp.minR,
                                    .maxRange = sp.maxR,
                                    .canMoveAndFire = sp.canMoveAndFire,
                                    .cost = sp.cost,
                                    .baseDamageVsFriendly = rawDmg * offScale,
                                    .friendlyReturnDamage = scaledRet,
                                };
                            }
                        }
                        if (bestRawDmg > 0.0 && bestTrade > 0.0)
                            computed.emplace_back(ki, bestThreat);
                    }
                    sigIt = cacheBySig.emplace(sigKey, std::move(computed)).first;
                }
                for (const auto & [ki, threat] : sigIt->second)
                    ownRoster.input.enemySiteCounters.emplace(std::tuple{siteTile.x, siteTile.y, ki}, threat);
            }
        }

        void writeProfileTiming(
            const QString & profilePath, double plS1, double plS2, double plS3Prep, double plS3Em0,
            double plS3Em1, double plS3Blk, double plS45, double plS6, double plS7, double plS8, double plPre)
        {
            if (profilePath.isEmpty())
                return;
            QFile f(profilePath);
            if (!f.open(QIODevice::Append | QIODevice::Text))
            {
                qWarning("UnifiedProductionLive: failed to open profile log '%s': %s",
                         qPrintable(profilePath), qPrintable(f.errorString()));
                return;
            }
            const QByteArray line = QStringLiteral(
                "pl_s1=%1 pl_s2=%2 pl_s3_prep=%3 pl_s3_em0=%4 pl_s3_em1=%5 pl_s3_blk=%6 "
                "pl_s45=%7 pl_s6=%8 pl_s7=%9 pl_s8=%10 pl_pre=%11\n")
                                        .arg(plS1, 0, 'f', 1)
                                        .arg(plS2, 0, 'f', 1)
                                        .arg(plS3Prep, 0, 'f', 1)
                                        .arg(plS3Em0, 0, 'f', 1)
                                        .arg(plS3Em1, 0, 'f', 1)
                                        .arg(plS3Blk, 0, 'f', 1)
                                        .arg(plS45, 0, 'f', 1)
                                        .arg(plS6, 0, 'f', 1)
                                        .arg(plS7, 0, 'f', 1)
                                        .arg(plS8, 0, 'f', 1)
                                        .arg(plPre, 0, 'f', 1)
                                        .toUtf8();
            if (f.write(line) < 0)
            {
                qWarning("UnifiedProductionLive: failed writing profile log '%s': %s",
                         qPrintable(profilePath), qPrintable(f.errorString()));
            }
        }
        void projectWaveOrdersIntoInput(
            LiveBoardFactCache & ctx, SideUnitRoster & ownRoster,
            Player & enemyPlayer, const ProductionModelInput & eInp,
            const ProductionPlan & wavePlan, std::int32_t delayWave, bool enemyHasActivePower)
        {
            for (const auto & ord : wavePlan.orders)
            {
                if (ord.survivingCapital <= 0 || ord.cost <= 0 || ord.templateIndex < 0 ||
                    static_cast<std::size_t>(ord.templateIndex) >= eInp.templates.size())
                {
                    continue;
                }
                const auto & tmpl = eInp.templates[static_cast<std::size_t>(ord.templateIndex)];
                ProductionEnemyUnit eu = makeProjectedEnemyUnit(
                    ctx, ownRoster, enemyPlayer, tmpl, ord.tile, ord.cost, ord.survivingCapital, delayWave, enemyHasActivePower);
                if (tmpl.hasWeapons)
                {
                    const std::int32_t eH = std::max<std::int32_t>(1, eInp.horizonTurns);
                    const MilliFunds timeScaledCap = delayWave == 0
                        ? ord.survivingCapital
                        : (ord.survivingCapital * static_cast<MilliFunds>(std::max<std::int32_t>(0, eH - delayWave))) / eH;
                    if (delayWave == 0 && eu.bypassesGroundScreen)
                        ownRoster.input.enemyAirCapital += ord.survivingCapital;
                    if (delayWave == 0 && eu.isStealthCapable)
                        ownRoster.input.enemySubCapital += ord.survivingCapital;
                    if ((eu.unitType & GameEnums::UnitType_Naval) != 0 && eu.canMoveAndFire)
                        ownRoster.input.enemyNavalDirectCapital += timeScaledCap;
                    if (eu.canMoveAndFire && !eu.canCapture && !eu.bypassesGroundScreen)
                    {
                        ownRoster.input.enemyDirectCapital += timeScaledCap;
                        if (delayWave == 0)
                            ++ownRoster.input.enemyDirectCount;
                    }
                }
                ownRoster.input.enemies.push_back(std::move(eu));
                ownRoster.hostileLiveUnits.push_back(&ctx.getDetachedProbe(enemyPlayer, tmpl.unitId));
                ownRoster.hostileLiveUnitKis.push_back(NO_UNIT);
            }
        }
    } // namespace

    void EnemyProdRolloutCache::clear()
    {
        m_entries.clear();
    }

    bool EnemyProdRolloutCache::empty() const
    {
        return m_entries.empty();
    }

    std::vector<CachedEnemyProdSnapshot> & EnemyProdRolloutCache::entries()
    {
        return m_entries;
    }

    const std::vector<CachedEnemyProdSnapshot> & EnemyProdRolloutCache::entries() const
    {
        return m_entries;
    }

    UnifiedProductionModel buildLiveUnifiedProductionModel(
        GameMap & map, Player & player, const BattlefieldKnowledge & knowledge,
        MobilityFieldCache & mobilityFields, DamageOracle & oracle,
        std::span<const PropertyFacts> properties, const PropertyStockField & stockField,
        bool computeEnemyBlockDenial,
        std::span<const RememberedStealthEnemy> rememberedStealthEnemies,
        std::int64_t * workLeft,
        EnemyProdRolloutCache * pEnemyRolloutCache)
    {
        const MobilityFieldCache::ScopedFreeze freezeMobility(mobilityFields, map);
        const QString profilePath = qEnvironmentVariable("COW_UNIFIED_PROFILE");
        ProfTimer timer{!profilePath.isEmpty()};
        double plS1 = 0.0, plS2 = 0.0, plS3Prep = 0.0, plS3Em0 = 0.0, plS3Em1 = 0.0, plS3Blk = 0.0;
        double plS45 = 0.0, plS6 = 0.0, plS7 = 0.0, plS8 = 0.0, plPre = 0.0;
        Q_ASSERT(workLeft != nullptr);

        ProductionModelInput input;
        input.width = knowledge.width();
        input.height = knowledge.height();
        input.enemyRolloutPreprojected = true;
        input.workLeft = workLeft;
        resolveHorizonAndRules(map, stockField, input);
        collectImmobileFerryOccupancy(input, map, knowledge, player);

        LiveBoardFactCache ctx(map, player, knowledge, mobilityFields, oracle, properties, stockField);
        input.currentFunds = ctx.ownerFunds(player);
        input.nextTurnIncome = ctx.ownerIncome(player);

        SideUnitRoster ownRoster{.viewer = player, .input = input};
        collectSitesForSide(ctx, ownRoster);
        if (input.sites.empty() && input.templates.empty() && ctx.unfiredSiloTiles.empty())
        {
            if (!computeEnemyBlockDenial)
            {
                plS1 += timer.lapMs();
                UnifiedProductionModel emptyModel(std::move(input), {});
                emptyModel.clearStoredWorkPointer();
                writeProfileTiming(profilePath, plS1, plS2, plS3Prep, plS3Em0, plS3Em1, plS3Blk, plS45, plS6, plS7, plS8, plPre);
                return emptyModel;
            }
            collectOwnUnitsForSide(ctx, ownRoster);
            input.nextTurnRepairBill = std::min(input.currentFunds + input.nextTurnIncome, ownRoster.repairWave1);
            input.wave2RepairBill = std::min(input.nextTurnIncome, ownRoster.repairWave2);
            plS1 += timer.lapMs();
            collectHostileUnitsForSide(ctx, ownRoster, rememberedStealthEnemies);
            plS2 += timer.lapMs();
            const std::size_t hSz = static_cast<std::size_t>(std::max<std::int32_t>(1, input.horizonTurns));
            input.futureCombatCapByTurn.assign(hSz, std::max<MilliFunds>(0, input.totalFriendlyCombatCapital));
            input.enemyFutureCombatCapByTurn.assign(hSz, std::max<MilliFunds>(0, input.totalEnemyCombatCapital));
            collectVictoryAndPropertiesForSide(ctx, ownRoster, input.futureCombatCapByTurn, input.enemyFutureCombatCapByTurn);
            plS7 += timer.lapMs();
            UnifiedProductionModel builtModel(std::move(input), {});
            builtModel.clearStoredWorkPointer();
            plPre += timer.lapMs();
            writeProfileTiming(profilePath, plS1, plS2, plS3Prep, plS3Em0, plS3Em1, plS3Blk, plS45, plS6, plS7, plS8, plPre);
            return builtModel;
        }
        collectOwnUnitsForSide(ctx, ownRoster);
        input.nextTurnRepairBill = std::min(input.currentFunds + input.nextTurnIncome, ownRoster.repairWave1);
        input.wave2RepairBill = std::min(input.nextTurnIncome, ownRoster.repairWave2);
        plS1 += timer.lapMs();
        pumpUiEventsIfDue();

        collectHostileUnitsForSide(ctx, ownRoster, rememberedStealthEnemies);
        const std::size_t baseLiveHostileCnt = ownRoster.hostileLiveUnits.size();
        plS2 += timer.lapMs();
        pumpUiEventsIfDue();

        std::size_t ownProdSiteCnt = 0;
        const MilliFunds ownSiteMaxCapSum = computeSiteMaxCapSum(input.sites, input.templates, OwnerSign::Ours, ownProdSiteCnt);
        const std::vector<MilliFunds> ownProjectedIncome =
            projectSideCaptureIncomeCurve(ctx, ownRoster, input.nextTurnIncome, input.horizonTurns);
        const std::vector<MilliFunds> ownFutureCombatCap = buildProjectedCombatCapCurve(
            input.totalFriendlyCombatCapital, input.currentFunds, input.nextTurnIncome, ownSiteMaxCapSum,
            input.horizonTurns, ownProjectedIncome);
        std::vector<MilliFunds> totalEnemyFutureCombatCap(
            static_cast<std::size_t>(std::max<std::int32_t>(1, input.horizonTurns)), input.totalEnemyCombatCapital);
        const MilliFunds liveSiloSwingOwn = computeLiveSiloSwing(
            ctx, false, ownRoster.ownLiveUnits, ownRoster.ownLiveUnitKis, input);
        const MilliFunds liveSiloSwingEnemy = computeLiveSiloSwing(
            ctx, true, ownRoster.ownLiveUnits, ownRoster.ownLiveUnitKis, input);

        std::set<int> enemyOwnerIds;
        for (const int oid : ownRoster.siteEnemyOwnerId)
        {
            if (oid != NO_OWNER)
                enemyOwnerIds.insert(oid);
        }
        std::size_t totalEnemyProdSiteCnt = 0;
        std::map<std::pair<int, int>, MilliFunds> enemyBlockDenialByTile;
        std::vector<std::pair<std::int32_t, std::shared_ptr<UnifiedProductionModel>>> reusedEnemyModels;
        const bool canReuseEnemyModels = computeEnemyBlockDenial && !enemyOwnerIds.empty() && input.computeEnemySiteSurpluses;
        // Partition half of *workLeft deterministically across enemies so own prewarm/plan0 are never starved.
        const std::int64_t enemyPool = std::max<std::int64_t>(0, *workLeft) / 2;
        const std::size_t enemyCount = enemyOwnerIds.size();
        std::size_t enemyOrd = 0;
        for (const int oid : enemyOwnerIds)
        {
            const std::int64_t baseShare = enemyCount > 0 ? (enemyPool / static_cast<std::int64_t>(enemyCount)) : 0;
            const std::int64_t remShare = enemyCount > 0 ? (enemyPool % static_cast<std::int64_t>(enemyCount)) : 0;
            const std::int64_t enemyShare = baseShare + (static_cast<std::int64_t>(enemyOrd) < remShare ? 1 : 0);
            ++enemyOrd;
            Player * pEnemy = (oid >= 0 && oid < map.getPlayerCount()) ? map.getPlayer(oid) : nullptr;
            if (pEnemy != nullptr)
            {
                std::int64_t enemyWork = enemyShare;
                ownRoster.input.workLeft = &enemyWork;
                std::shared_ptr<UnifiedProductionModel> reusedForOwner;
                rolloutSingleEnemyAndProject(
                    ctx, ownRoster, *pEnemy, computeEnemyBlockDenial, ownFutureCombatCap,
                    ownProdSiteCnt, liveSiloSwingOwn, liveSiloSwingEnemy,
                    totalEnemyFutureCombatCap, totalEnemyProdSiteCnt, enemyBlockDenialByTile,
                    plS3Prep, plS3Em0, plS3Em1, plS3Blk, timer,
                    canReuseEnemyModels ? &reusedForOwner : nullptr,
                    pEnemyRolloutCache);
                if (reusedForOwner != nullptr)
                    reusedEnemyModels.emplace_back(static_cast<std::int32_t>(oid), std::move(reusedForOwner));
                ownRoster.input.workLeft = workLeft;
                const std::int64_t enemyUsed = std::max<std::int64_t>(0, enemyShare - std::max<std::int64_t>(0, enemyWork));
                *workLeft = std::max<std::int64_t>(0, *workLeft - enemyUsed);
            }
        }

        populateTransportAndSpatialTemplates(ctx, player, input.templates, ownRoster.templateProbes, ownRoster.templateById);
        populateFuelEndangeredUnits(ctx, player, ownRoster.ownLiveUnits, input.horizonTurns, input.fuelEndangeredUnits);
        adjustOperationalCostsForSide(ctx, input, ownRoster.hostileLiveUnits, player, ownRoster.ownLiveUnits, ownRoster.templateProbes);
        measureDomainCorridorWidths(ctx, input, &ownRoster.siteEnemyOwnerId, &ownRoster.hostileLiveUnits, baseLiveHostileCnt);

        std::vector<LiveFriendlyPlan> friendlyOrder;
        std::vector<std::vector<PositiveEnemyTrade>> friendlyPositiveTrades;
        applyLiveSideCoverage(ctx, ownRoster, friendlyOrder, friendlyPositiveTrades, ownRoster.deferredCapperCovOrder);
        applyFfaRivalCoverage(ctx, input, ownRoster.hostileLiveUnits, baseLiveHostileCnt, ownRoster.ownSiteTiles);
        QPoint samplePos(0, 0);
        if (!ownRoster.ownSiteTiles.empty())
            samplePos = QPoint(ownRoster.ownSiteTiles.front().x, ownRoster.ownSiteTiles.front().y);
        else if (!ownRoster.homeTargets.empty())
            samplePos = QPoint(ownRoster.homeTargets.front().x, ownRoster.homeTargets.front().y);
        fillTemplateDamageMatrix(ctx, input, player, ownRoster.templateProbes, ownRoster.hostileLiveUnits, samplePos);
        plS45 += timer.lapMs();
        pumpUiEventsIfDue();

        if (computeEnemyBlockDenial)
            populateEnemySiteCountersAndBlockDenial(ctx, ownRoster, enemyBlockDenialByTile);
        plS6 += timer.lapMs();
        pumpUiEventsIfDue();

        input.futureCombatCapByTurn = ownFutureCombatCap;
        input.enemyFutureCombatCapByTurn = totalEnemyFutureCombatCap;
        collectVictoryAndPropertiesForSide(ctx, ownRoster, ownFutureCombatCap, totalEnemyFutureCombatCap);
        plS7 += timer.lapMs();
        pumpUiEventsIfDue();

        reserveEnemyConnectedGroundSites(ctx, ownRoster);
        computeEnemyPerTurnThreats(ctx, ownRoster, ownRoster.hostileLiveUnits);
        std::vector<std::uint8_t> enemyThreatMask;
        computeImmediateThreatMaskForSide(
            ctx, input, player, ownRoster.hostileLiveUnits, ownRoster.ownLiveUnits, ownRoster.ownLiveUnitKis, enemyThreatMask);
        std::optional<UnifiedProductionModel> reusableOwnStatic;
        runThreatAndTerritoryPassForSide(
            ctx, ownRoster, enemyThreatMask, ownProdSiteCnt, totalEnemyProdSiteCnt,
            ownFutureCombatCap, totalEnemyFutureCombatCap, liveSiloSwingOwn, liveSiloSwingEnemy,
            friendlyOrder, friendlyPositiveTrades, &reusableOwnStatic);
        plS8 += timer.lapMs();

        const bool canReuseOwnStatic = reusableOwnStatic.has_value() &&
            reusableOwnStatic->input().grids.size() == input.grids.size();
        auto ownFwd = canReuseOwnStatic
            ? std::vector<UnifiedProductionModel::PrecomputedForwardGrid>{}
            : ctx.collectPrecomputedForward(ownRoster.canonToLocal, true);
        const UnifiedProductionInternalAccess::SurplusPrecomputeOptions ownSurplusOpts{
            .skipUnthreatenedOwnSites = !computeEnemyBlockDenial};
        const qint32 ownUnitLimit = ctx.pRules != nullptr ? ctx.pRules->getUnitLimit() : 0;
        const bool wantOwnPlan0 = computeEnemyBlockDenial && !ownRoster.ownSiteTiles.empty() &&
            (ownUnitLimit <= 0 || ctx.ownerUnitCount(player) < ownUnitLimit);
        std::optional<UnifiedProductionModel> builtModelOpt;
        ProductionPlan ownPlan0;
        runOffMainThreadWithUiPump([&]() {
            builtModelOpt.emplace(buildOrReuseProductionModel(
                reusableOwnStatic, input, std::move(ownFwd), ownSurplusOpts));
            if (computeEnemyBlockDenial)
                installAndPrewarmEnemyModels(*builtModelOpt, reusedEnemyModels, input.computeEnemySiteSurpluses, workLeft);
            builtModelOpt->clearStoredWorkPointer();
            if (wantOwnPlan0)
                ownPlan0 = builtModelOpt->planBuilds(ownRoster.ownSiteTiles, builtModelOpt->currentFunds(), {}, workLeft);
        });
        UnifiedProductionModel builtModel = std::move(*builtModelOpt);
        if (wantOwnPlan0)
        {
            builtModel.setProjectedOwnSpawns(buildProjectedSpawnsForOrders(
                ctx, player, builtModel.input(), ownPlan0, ownRoster.templateProbes,
                ownRoster.hostileLiveUnits, ownRoster.hostileLiveUnitKis, true));
        }
        plPre += timer.lapMs();
        writeProfileTiming(profilePath, plS1, plS2, plS3Prep, plS3Em0, plS3Em1, plS3Blk, plS45, plS6, plS7, plS8, plPre);
        return builtModel;
    }
}
