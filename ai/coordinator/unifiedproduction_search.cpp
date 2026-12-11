#include "ai/coordinator/unifiedproduction_internal.h"
#include "ai/coordinator/unifiedteamvalue.h"
#include <QScopeGuard>
#include <QtGlobal>
#include <numeric>
#include <set>

namespace Coordinator
{
    namespace
    {
        using Access = UnifiedProductionInternalAccess;
        using FastCache = Access::FastCache;
        using CandidateScore = Access::CandidateScore;
        using GreedyTurnOutcome = Access::GreedyTurnOutcome;
        using CachedTemplateScore = Access::CachedTemplateScore;
        using GreedyScalarSnapshot = Access::GreedyScalarSnapshot;
        using IncrementalDirtyFlags = Access::IncrementalDirtyFlags;
        using NavalState = Access::NavalState;
        using ProductionRole = Access::ProductionRole;
        using AssignmentVecHash = ProdInternal::AssignmentVecHash;

        constexpr std::size_t PROD_EXACT_CACHE_MAX_ENTRIES = 8192;
        constexpr std::int32_t MIN_HORIZON_FOR_WAVE2_SPAWN = 3;
        constexpr std::int64_t UNBOUNDED_PROD_WORK_BUDGET = std::numeric_limits<std::int64_t>::max() / 4;
        constexpr std::uint64_t ZOBRIST_MIX_C1 = 0xbf58476d1ce4e5b9ULL;
        constexpr std::uint64_t ZOBRIST_MIX_C2 = 0x94d049bb133111ebULL;
        constexpr std::uint64_t ZOBRIST_SEED_STEP = 0x9e3779b97f4a7c15ULL;
        constexpr int ZOBRIST_SHIFT_A = 30;
        constexpr int ZOBRIST_SHIFT_B = 27;
        constexpr int ZOBRIST_SHIFT_C = 31;
        constexpr std::size_t MIN_ZOBRIST_TRIAL_SLOTS = 64;

        std::uint64_t splitMix64(std::uint64_t z) noexcept
        {
            z += ZOBRIST_SEED_STEP;
            z = (z ^ (z >> ZOBRIST_SHIFT_A)) * ZOBRIST_MIX_C1;
            z = (z ^ (z >> ZOBRIST_SHIFT_B)) * ZOBRIST_MIX_C2;
            return z ^ (z >> ZOBRIST_SHIFT_C);
        }

        // Measured cost per uncached template evaluation (~319 ns) matches one tactical work unit (~245-757 ns) 1:1 with zero tariff.
        constexpr std::int64_t elementaryProdEvalCost(const ProductionModelInput &) noexcept
        {
            return 1;
        }

        std::int64_t resolveCallerProdWorkBudget(
            const ProductionModelInput & input,
            std::int64_t * explicitWorkLeft,
            std::int64_t overrideBudget,
            bool & missingBudgetOut) noexcept
        {
            missingBudgetOut = false;
            std::int64_t * effPtr = explicitWorkLeft != nullptr
                ? explicitWorkLeft
                : (!detail::threadLocalInUnifiedPool() ? input.workLeft : nullptr);
            const bool hasCaller = overrideBudget > 0 || input.planWorkBudget > 0 || effPtr != nullptr;
            Q_ASSERT(hasCaller);
            if (!hasCaller)
            {
                missingBudgetOut = true;
                return 0;
            }
            std::int64_t budget = UNBOUNDED_PROD_WORK_BUDGET;
            if (overrideBudget > 0)
                budget = std::min(budget, overrideBudget);
            if (input.planWorkBudget > 0)
                budget = std::min(budget, input.planWorkBudget);
            if (effPtr != nullptr)
                budget = std::min(budget, std::max<std::int64_t>(0, *effPtr));
            return budget;
        }

        bool bitMaskContainsAll(const DynamicBitMask & superMask, const DynamicBitMask & subMask) noexcept
        {
            if ((subMask.lo & ~superMask.lo) != 0)
                return false;
            for (std::size_t i = 0; i < subMask.hi.size(); ++i)
            {
                const std::uint64_t superWord = i < superMask.hi.size() ? superMask.hi[i] : 0;
                if ((subMask.hi[i] & ~superWord) != 0)
                    return false;
            }
            return true;
        }

        std::vector<CandidateScore> sortedPositiveCandidates(std::vector<CandidateScore> scored)
        {
            std::ranges::sort(scored, [](const CandidateScore & a, const CandidateScore & b) {
                if (a.utility != b.utility)
                    return a.utility > b.utility;
                if (a.cost != b.cost)
                    return a.cost < b.cost;
                return a.templateIndex < b.templateIndex;
            });
            return scored;
        }

        void sortCandidatesByEfficiency(std::vector<CandidateScore> & cands)
        {
            std::ranges::sort(cands, [](const CandidateScore & a, const CandidateScore & b) {
                const MilliFunds cA = std::max<MilliFunds>(1, a.cost);
                const MilliFunds cB = std::max<MilliFunds>(1, b.cost);
                const __int128 lhs = static_cast<__int128>(a.utility) * cB;
                const __int128 rhs = static_cast<__int128>(b.utility) * cA;
                if (lhs != rhs)
                    return lhs > rhs;
                if (a.utility != b.utility)
                    return a.utility > b.utility;
                if (a.cost != b.cost)
                    return a.cost < b.cost;
                return a.templateIndex < b.templateIndex;
            });
        }

        bool strictlyDominatesExactCandidate(
            const UnifiedProductionModel & mdl, int siteIdx,
            const CandidateScore & a, const CandidateScore & b)
        {
            if (a.templateIndex < 0 || b.templateIndex < 0 ||
                a.cost > b.cost || a.utility < b.utility)
            {
                return false;
            }
            if (a.role != b.role || a.role == ProductionRole::Transport || a.role == ProductionRole::Resupply ||
                a.usedCombatTransport || b.usedCombatTransport ||
                a.usedBoughtCapperTransport || b.usedBoughtCapperTransport ||
                a.usedCapperFerrySeat >= 0 || b.usedCapperFerrySeat >= 0 ||
                a.usedResidualScreen || b.usedResidualScreen ||
                a.usedResidualCombat || b.usedResidualCombat ||
                !bitMaskContainsAll(a.absorbedE0StrikerMask, b.absorbedE0StrikerMask))
            {
                return false;
            }
            const auto & input = Access::input(mdl);
            const auto & fast = Access::fast(mdl);
            const auto & snap = fast.snap();
            const std::size_t nTmpls = input.templates.size();
            if (static_cast<std::size_t>(a.templateIndex) >= nTmpls ||
                static_cast<std::size_t>(b.templateIndex) >= nTmpls)
            {
                return false;
            }
            const auto & tA = input.templates[static_cast<std::size_t>(a.templateIndex)];
            const auto & tB = input.templates[static_cast<std::size_t>(b.templateIndex)];
            // A partner can change a template's best role, so its route must survive even if its current quote is combat.
            const auto hasFerryRoute = [&](int ti) {
                const auto key = static_cast<std::size_t>(siteIdx) * nTmpls + static_cast<std::size_t>(ti);
                return (key < snap.transportBySiteTmpl.size() &&
                        snap.transportBySiteTmpl[key].boughtCapperSourceBit >= 0) ||
                    (key < snap.boughtTransportBySiteCapTmpl.size() &&
                     !snap.boughtTransportBySiteCapTmpl[key].empty()) ||
                    (key < snap.waitingTransportBySiteCapTmpl.size() &&
                     !snap.waitingTransportBySiteCapTmpl[key].empty());
            };
            if (hasFerryRoute(a.templateIndex) || hasFerryRoute(b.templateIndex))
                return false;
            if ((tB.canCapture && !tA.canCapture) ||
                (tB.isTransporter && !tA.isTransporter) ||
                (tB.canResupplyUnits && !tA.canResupplyUnits) ||
                (tB.isStealthCapable && !tA.isStealthCapable) ||
                (tB.ignoresCollision && !tA.ignoresCollision) ||
                (tB.canCounterOnRangeAttacks && !tA.canCounterOnRangeAttacks) ||
                (tB.canMoveAndFire != tA.canMoveAndFire) ||
                (tB.maxRange > 1 && tA.maxRange < tB.maxRange))
            {
                return false;
            }
            const bool aNaval = ProdInternal::isNavalUnitType(tA.unitType);
            const bool bNaval = ProdInternal::isNavalUnitType(tB.unitType);
            if (bNaval && !aNaval)
                return false;
            const bool aDirectVeh = tA.hasWeapons && tA.canMoveAndFire && !tA.canCapture &&
                ProdInternal::isGroundDomainUnit(tA.unitType, tA.bypassesGroundDefense);
            const bool bDirectVeh = tB.hasWeapons && tB.canMoveAndFire && !tB.canCapture &&
                ProdInternal::isGroundDomainUnit(tB.unitType, tB.bypassesGroundDefense);
            if (bDirectVeh != aDirectVeh)
                return false;
            const bool aBlockingBody = !tA.ignoresCollision && tA.canMoveAndFire && tA.movementPoints > 0;
            const bool bBlockingBody = !tB.ignoresCollision && tB.canMoveAndFire && tB.movementPoints > 0;
            if (bBlockingBody && !aBlockingBody)
                return false;
            if (a.templateIndex != b.templateIndex && tB.hasWeapons && b.survivingCapital > 0 &&
                static_cast<std::size_t>(b.templateIndex) < fast.tmplCanDeterEnemySite.size() &&
                fast.tmplCanDeterEnemySite[static_cast<std::size_t>(b.templateIndex)] != 0)
            {
                return false;
            }
            const bool survMatters = tB.hasWeapons || aDirectVeh || snap.frontHasOvermatchMask.any() ||
                (static_cast<std::size_t>(siteIdx) < snap.siteHasOvermatchFront.size() &&
                 snap.siteHasOvermatchFront[static_cast<std::size_t>(siteIdx)] != 0) ||
                bNaval || tB.isStealthCapable;
            if (survMatters && a.survivingCapital < b.survivingCapital)
                return false;
            if (b.role == ProductionRole::Capture)
            {
                if (tA.gridId != tB.gridId || tA.movementPoints < tB.movementPoints ||
                    tA.captureRate < tB.captureRate || a.arrivalTurns > b.arrivalTurns ||
                    tB.hasWeapons || !b.effectiveClaimedCoverage().empty())
                {
                    return false;
                }
                return true;
            }
            if (b.role == ProductionRole::Combat)
            {
                const auto covA = a.effectiveClaimedCoverage();
                const auto covB = b.effectiveClaimedCoverage();
                const auto hasRelief = [](const auto & claims) {
                    return std::ranges::any_of(claims, [](const auto & claim) { return claim.acceleratesCoveredRelief(); });
                };
                if (hasRelief(covA) || hasRelief(covB))
                    return false;
                for (const auto & bClaim : covB)
                {
                    if (!std::ranges::any_of(covA, [&](const auto & aClaim) {
                        return aClaim.enemyIdx == bClaim.enemyIdx && aClaim.frac >= bClaim.frac &&
                               aClaim.stopTurn <= bClaim.stopTurn;
                    }))
                        return false;
                }
                return true;
            }
            return b.role == ProductionRole::Screen && b.effectiveClaimedCoverage().empty();
        }

        void pruneExactDominatedCandidates(
            const UnifiedProductionModel & mdl, int siteIdx, std::vector<CandidateScore> & sorted)
        {
            if (sorted.size() < 2)
                return;
            std::vector<CandidateScore> kept;
            kept.reserve(sorted.size());
            for (const auto & cand : sorted)
            {
                bool dominated = false;
                for (const auto & prev : kept)
                {
                    if (strictlyDominatesExactCandidate(mdl, siteIdx, prev, cand))
                    {
                        dominated = true;
                        break;
                    }
                }
                if (!dominated)
                    kept.push_back(cand);
            }
            sorted = std::move(kept);
        }

        bool canStageCombatFerryHelper(const UnifiedProductionModel & mdl, int siteIdx, int tmplIdx,
                                       std::int32_t spawnTurn, const GreedyTurnOutcome & st,
                                       const CandidateScore & sc)
        {
            const auto & input = Access::input(mdl);
            const auto & fast = Access::fast(mdl);
            const auto & snap = fast.snap();
            if (!snap.transportTablesReady || !fast.anyCombatTransportTemplate ||
                snap.totalLiveIdleCombatTransportCount > 0 || st.combatTransportSlots > 0 ||
                sc.survivingCapital <= 0)
            {
                return false;
            }
            const std::size_t stKey =
                static_cast<std::size_t>(siteIdx) * input.templates.size() + static_cast<std::size_t>(tmplIdx);
            if (stKey >= snap.transportBySiteTmpl.size())
                return false;
            const auto & tsd = snap.transportBySiteTmpl[stKey];
            return !tsd.factoryCombatLegs.empty() &&
                tsd.maxInterceptLoss < Access::templateCostFor(mdl, siteIdx, tmplIdx, spawnTurn);
        }

        void prewarmWaveSites(
            const UnifiedProductionModel & mdl, std::span<const int> waveSites,
            std::int32_t wave, const GreedyTurnOutcome & rootState)
        {
            const auto & input = Access::input(mdl);
            for (const int sIdx : waveSites)
            {
                if (sIdx < 0 || static_cast<std::size_t>(sIdx) >= input.sites.size())
                    continue;
                for (const int ti : input.sites[static_cast<std::size_t>(sIdx)].buildableTemplateIndices)
                {
                    if (ti < 0 || static_cast<std::size_t>(ti) >= input.templates.size())
                        continue;
                    Access::ensureSiteTmplPrecomputed(mdl, sIdx, ti);
                    Access::ensureDynSiteTmplCombat(mdl, sIdx, ti);
                    const auto & tmpl = input.templates[static_cast<std::size_t>(ti)];
                    // Prewarm master baseT1Cache once before freeze so parallel workers avoid cold T1 duplication.
                    if (tmpl.hasWeapons && tmpl.canMoveAndFire && tmpl.minRange <= 1 && !input.enemies.empty())
                        (void)Access::quotePurchaseReadOnly(mdl, sIdx, ti, wave, rootState);
                }
            }
        }

        void prewarmFutureSitesBeforeFreeze(
            const UnifiedProductionModel & mdl, std::span<const int> todaySites,
            std::span<const int> futureSites, const GreedyTurnOutcome & rootState)
        {
            prewarmWaveSites(mdl, todaySites, 0, rootState);
            prewarmWaveSites(mdl, futureSites, 1, rootState);
        }

        struct TomorrowEntryRef
        {
            const FastCache::TomorrowArenaKey * key{nullptr};
            FastCache::TomorrowValue * val{nullptr};
            std::span<const int> sites;
            std::span<const std::uint64_t> qcov;
            std::span<const std::int32_t> claims;
            std::span<const std::int32_t> stops;
            std::span<const MilliFunds> frontCap;
        };

        bool compareTomorrowEntryRef(const TomorrowEntryRef & a, const TomorrowEntryRef & b) noexcept
        {
            const auto & ka = *a.key;
            const auto & kb = *b.key;
            const auto keyFields = [](const FastCache::TomorrowArenaKey & k) noexcept {
                return std::tie(
                    k.startWave, k.tomorrowFunds, k.directCapital, k.directVehicles,
                    k.combatCount, k.screenBodies, k.screenVehicles, k.indirectCount,
                    k.capperCount, k.naval, k.projectedClaims,
                    k.combatTransportSlots, k.boughtCombatTransportSlots,
                    k.boughtCapperTransportSlots, k.boughtTotalCapperTransportSlots,
                    k.boughtCombatTrSiteMask.lo, k.boughtCombatTrSiteMask.hi,
                    k.supportReservationMask.lo, k.supportReservationMask.hi,
                    k.capperFerrySeatState.lo, k.capperFerrySeatState.hi,
                    k.absorbedE0StrikerMask.lo, k.absorbedE0StrikerMask.hi);
            };
            const auto ta = keyFields(ka);
            const auto tb = keyFields(kb);
            if (ta != tb)
                return ta < tb;
            if (!std::ranges::equal(a.sites, b.sites))
                return std::ranges::lexicographical_compare(a.sites, b.sites);
            if (!std::ranges::equal(a.claims, b.claims))
                return std::ranges::lexicographical_compare(a.claims, b.claims);
            if (!std::ranges::equal(a.qcov, b.qcov))
                return std::ranges::lexicographical_compare(a.qcov, b.qcov);
            if (!std::ranges::equal(a.stops, b.stops))
                return std::ranges::lexicographical_compare(a.stops, b.stops);
            return std::ranges::lexicographical_compare(a.frontCap, b.frontCap);
        }

        void insertTomorrowCashInterval(FastCache::TomorrowValue & dst, FastCache::TomorrowCashInterval iv);

        constexpr std::size_t PROD_WORKER_CARRY_MERGE_FULL_MAX = 4096;

        struct WorkerTomorrowSnapshot
        {
            std::vector<std::pair<FastCache::TomorrowArenaKey, FastCache::TomorrowValue>> entries;
            std::vector<int> siteArena;
            std::vector<std::uint64_t> qcovArena;
            std::vector<std::int32_t> claimsArena;
            std::vector<std::int32_t> stopArena;
            std::vector<MilliFunds> frontCapArena;
        };

        WorkerTomorrowSnapshot extractWorkerTomorrowSnapshot(FastCache & workerFast)
        {
            WorkerTomorrowSnapshot out;
            if (workerFast.tomorrowCache.empty())
                return out;
            std::vector<TomorrowEntryRef> sortedEntries;
            sortedEntries.reserve(workerFast.tomorrowCache.size());
            for (auto & [wKey, wVal] : workerFast.tomorrowCache)
            {
                sortedEntries.push_back(TomorrowEntryRef{
                    &wKey, &wVal,
                    resolveArenaSpan(workerFast.tomorrowSiteArena, wKey.sitesSpan),
                    resolveArenaSpan(workerFast.tomorrowQcovArena, wKey.qcovSpan),
                    resolveArenaSpan(workerFast.tomorrowClaimsArena, wKey.claimsSpan),
                    resolveArenaSpan(workerFast.tomorrowStopArena, wKey.stopSpan),
                    resolveArenaSpan(workerFast.tomorrowFrontCapArena, wKey.frontCapSpan)});
            }
            std::ranges::sort(sortedEntries, compareTomorrowEntryRef);
            out.entries.reserve(sortedEntries.size());
            for (const auto & e : sortedEntries)
                out.entries.emplace_back(*e.key, std::move(*e.val));
            out.siteArena = std::move(workerFast.tomorrowSiteArena);
            out.qcovArena = std::move(workerFast.tomorrowQcovArena);
            out.claimsArena = std::move(workerFast.tomorrowClaimsArena);
            out.stopArena = std::move(workerFast.tomorrowStopArena);
            out.frontCapArena = std::move(workerFast.tomorrowFrontCapArena);
            workerFast.tomorrowCache.clear();
            return out;
        }

        void mergeTomorrowSnapshotIntoMaster(FastCache & dst, WorkerTomorrowSnapshot & snap)
        {
            if (snap.entries.empty() || dst.tomorrowCache.size() >= PROD_TMRW_CACHE_MAX_ENTRIES)
                return;
            for (auto & [wKey, wVal] : snap.entries)
            {
                if (dst.tomorrowCache.size() >= PROD_TMRW_CACHE_MAX_ENTRIES)
                    break;
                const auto sites = resolveArenaSpan(snap.siteArena, wKey.sitesSpan);
                const auto qcov = resolveArenaSpan(snap.qcovArena, wKey.qcovSpan);
                const auto claims = resolveArenaSpan(snap.claimsArena, wKey.claimsSpan);
                const auto stops = resolveArenaSpan(snap.stopArena, wKey.stopSpan);
                const auto frontCap = resolveArenaSpan(snap.frontCapArena, wKey.frontCapSpan);
                const FastCache::TomorrowCacheKeyView wView{
                    wKey.startWave, wKey.tomorrowFunds,
                    wKey.directCapital, wKey.directVehicles, wKey.combatCount,
                    wKey.screenBodies, wKey.screenVehicles, wKey.indirectCount, wKey.capperCount,
                    wKey.naval, wKey.projectedClaims,
                    wKey.combatTransportSlots, wKey.boughtCombatTransportSlots,
                    wKey.boughtCapperTransportSlots, wKey.boughtTotalCapperTransportSlots,
                    wKey.boughtCombatTrSiteMask.view(), wKey.supportReservationMask.view(),
                    wKey.capperFerrySeatState.view(), wKey.absorbedE0StrikerMask.view(),
                    sites, qcov, claims, stops, frontCap};
                if (const auto found = dst.tomorrowCache.find(wView); found != dst.tomorrowCache.end())
                {
                    insertTomorrowCashInterval(found->second, {wVal.value, wVal.minFunds, wVal.maxFunds});
                    for (const auto & iv : wVal.extra)
                        insertTomorrowCashInterval(found->second, iv);
                    continue;
                }
                FastCache::TomorrowArenaKey mKey = std::move(wKey);
                mKey.sitesSpan = appendToArena(dst.tomorrowSiteArena, sites);
                mKey.qcovSpan = appendToArena(dst.tomorrowQcovArena, qcov);
                mKey.claimsSpan = appendToArena(dst.tomorrowClaimsArena, claims);
                mKey.stopSpan = appendToArena(dst.tomorrowStopArena, stops);
                mKey.frontCapSpan = appendToArena(dst.tomorrowFrontCapArena, frontCap);
                dst.tomorrowCache.emplace(std::move(mKey), std::move(wVal));
            }
        }

        NavalState normalizeCacheNaval(const FastCache * fast, NavalState naval) noexcept
        {
            if (fast == nullptr)
                return naval;
            NavalState eff = fast->hasOwnNavalSite ? naval : NavalState{};
            eff.stealthCapital = fast->hasAnyStealthTemplate ? naval.stealthCapital : 0;
            return eff;
        }

        struct CarryEntryRef
        {
            const FastCache::CarryoverLpKey * key{nullptr};
            FastCache::CarryoverLpCurve * val{nullptr};
            std::span<const int> sites;
            std::span<const std::uint64_t> cov;
            std::span<const std::int32_t> claims;
            std::span<const std::int32_t> stops;
            std::span<const MilliFunds> frontCap;
        };

        struct WorkerCarrySnapshot
        {
            std::vector<std::pair<FastCache::CarryoverLpKey, FastCache::CarryoverLpCurve>> entries;
            std::vector<int> siteArena;
            std::vector<std::uint64_t> covArena;
            std::vector<std::int32_t> claimsArena;
            std::vector<std::int32_t> stopArena;
            std::vector<MilliFunds> frontCapArena;
        };

        bool compareCarryEntryRef(const CarryEntryRef & a, const CarryEntryRef & b) noexcept
        {
            const auto & ka = *a.key;
            const auto & kb = *b.key;
            const auto keyFields = [](const FastCache::CarryoverLpKey & k) noexcept {
                return std::tie(
                    k.nextWave, k.directCapital, k.directVehicles, k.combatCount,
                    k.screenBodies, k.screenVehicles, k.indirectCount, k.capperCount,
                    k.naval, k.projectedClaims,
                    k.combatTransportSlots, k.boughtCombatTransportSlots,
                    k.boughtCapperTransportSlots, k.boughtTotalCapperTransportSlots,
                    k.boughtCombatTrSiteMask.lo, k.boughtCombatTrSiteMask.hi,
                    k.supportReservationMask.lo, k.supportReservationMask.hi,
                    k.capperFerrySeatState.lo, k.capperFerrySeatState.hi,
                    k.absorbedE0StrikerMask.lo, k.absorbedE0StrikerMask.hi);
            };
            const auto ta = keyFields(ka);
            const auto tb = keyFields(kb);
            if (ta != tb)
                return ta < tb;
            if (!std::ranges::equal(a.sites, b.sites))
                return std::ranges::lexicographical_compare(a.sites, b.sites);
            if (!std::ranges::equal(a.cov, b.cov))
                return std::ranges::lexicographical_compare(a.cov, b.cov);
            if (!std::ranges::equal(a.claims, b.claims))
                return std::ranges::lexicographical_compare(a.claims, b.claims);
            if (!std::ranges::equal(a.stops, b.stops))
                return std::ranges::lexicographical_compare(a.stops, b.stops);
            return std::ranges::lexicographical_compare(a.frontCap, b.frontCap);
        }

        WorkerCarrySnapshot extractWorkerCarrySnapshot(FastCache & workerFast, bool wave1OnlyIfLarge = false)
        {
            WorkerCarrySnapshot out;
            if (workerFast.carryoverLpCache.empty())
                return out;
            const bool filterWave1 =
                wave1OnlyIfLarge && workerFast.carryoverLpCache.size() > PROD_WORKER_CARRY_MERGE_FULL_MAX;
            std::vector<CarryEntryRef> sortedEntries;
            sortedEntries.reserve(filterWave1 ? PROD_WORKER_CARRY_MERGE_FULL_MAX : workerFast.carryoverLpCache.size());
            for (auto & [wKey, wVal] : workerFast.carryoverLpCache)
            {
                if (!wVal.exhausted && wVal.solvedUpTo <= 0)
                    continue;
                if (filterWave1 && wKey.nextWave != 1)
                    continue;
                sortedEntries.push_back(CarryEntryRef{
                    &wKey, &wVal,
                    resolveArenaSpan(workerFast.carrySiteArena, wKey.sitesSpan),
                    resolveArenaSpan(workerFast.carryCovArena, wKey.covSpan),
                    resolveArenaSpan(workerFast.carryClaimsArena, wKey.claimsSpan),
                    resolveArenaSpan(workerFast.carryStopArena, wKey.stopSpan),
                    resolveArenaSpan(workerFast.carryFrontCapArena, wKey.frontCapSpan)});
            }
            if (sortedEntries.empty())
                return out;
            std::ranges::sort(sortedEntries, compareCarryEntryRef);
            out.entries.reserve(sortedEntries.size());
            for (const auto & e : sortedEntries)
                out.entries.emplace_back(*e.key, std::move(*e.val));
            out.siteArena = std::move(workerFast.carrySiteArena);
            out.covArena = std::move(workerFast.carryCovArena);
            out.claimsArena = std::move(workerFast.carryClaimsArena);
            out.stopArena = std::move(workerFast.carryStopArena);
            out.frontCapArena = std::move(workerFast.carryFrontCapArena);
            workerFast.carryoverLpCache.clear();
            return out;
        }

        void mergeCarrySnapshotIntoMaster(FastCache & dst, WorkerCarrySnapshot & snap)
        {
            if (snap.entries.empty() || dst.carryoverLpCache.size() >= PROD_CARRY_CACHE_MAX_ENTRIES)
                return;
            for (auto & [wKey, wVal] : snap.entries)
            {
                if (dst.carryoverLpCache.size() >= PROD_CARRY_CACHE_MAX_ENTRIES)
                    break;
                const auto sites = resolveArenaSpan(snap.siteArena, wKey.sitesSpan);
                const auto cov = resolveArenaSpan(snap.covArena, wKey.covSpan);
                const auto claims = resolveArenaSpan(snap.claimsArena, wKey.claimsSpan);
                const auto stops = resolveArenaSpan(snap.stopArena, wKey.stopSpan);
                const auto frontCap = resolveArenaSpan(snap.frontCapArena, wKey.frontCapSpan);
                const FastCache::CarryoverLpKeyView wView{
                    wKey.nextWave, wKey.directCapital, wKey.directVehicles, wKey.combatCount,
                    wKey.screenBodies, wKey.screenVehicles, wKey.indirectCount, wKey.capperCount,
                    wKey.naval, wKey.projectedClaims,
                    wKey.combatTransportSlots, wKey.boughtCombatTransportSlots,
                    wKey.boughtCapperTransportSlots, wKey.boughtTotalCapperTransportSlots,
                    wKey.boughtCombatTrSiteMask.view(), wKey.supportReservationMask.view(),
                    wKey.capperFerrySeatState.view(), wKey.absorbedE0StrikerMask.view(),
                    sites, cov, claims, stops, frontCap};
                if (const auto found = dst.carryoverLpCache.find(wView); found != dst.carryoverLpCache.end())
                {
                    const bool better = (!found->second.exhausted && wVal.exhausted) ||
                        (found->second.exhausted == wVal.exhausted && wVal.solvedUpTo > found->second.solvedUpTo);
                    if (better)
                        found->second = std::move(wVal);
                    continue;
                }
                FastCache::CarryoverLpKey mKey = std::move(wKey);
                mKey.sitesSpan = appendToArena(dst.carrySiteArena, sites);
                mKey.covSpan = appendToArena(dst.carryCovArena, cov);
                mKey.claimsSpan = appendToArena(dst.carryClaimsArena, claims);
                mKey.stopSpan = appendToArena(dst.carryStopArena, stops);
                mKey.frontCapSpan = appendToArena(dst.carryFrontCapArena, frontCap);
                dst.carryoverLpCache.emplace(std::move(mKey), std::move(wVal));
            }
        }

        // Clears work-sensitive caches between tasks while keeping pure combat/screen/geometry memos warm.
        void resetWorkerTaskWorkCaches(FastCache & f)
        {
            f.tomorrowCache.clear();
            f.tomorrowSiteArena.clear();
            f.tomorrowQcovArena.clear();
            f.tomorrowClaimsArena.clear();
            f.tomorrowStopArena.clear();
            f.tomorrowFrontCapArena.clear();
            f.clearSubtreeCaches();
            f.carryoverLpCache.clear();
            f.carryRootQuotes.clear();
            f.carryCoverageReads.clear();
            f.carrySiteArena.clear();
            f.carryCovArena.clear();
            f.carryClaimsArena.clear();
            f.carryStopArena.clear();
            f.carryFrontCapArena.clear();
            f.capperCache.clear();
            f.capperClaimsArena.clear();
            f.transportCache.clear();
            f.greedyMemo.clear();
            f.greedyMemoSiteArena.clear();
            f.greedyMemoCovArena.clear();
            f.greedyMemoClaimsArena.clear();
            f.greedyMemoStopArena.clear();
            f.greedyMemoFrontCapArena.clear();
            f.paidFerryTurnFields.clear();
            f.paidFerryFuelByPrefix.clear();
            f.paidFerryPassengerLoadCache.clear();
            f.exactSubsetPlanCache.clear();
            f.exactSubsetSupersetBuckets.clear();
        }

        void finalizeWorkerTaskCaches(
            FastCache & workerFast, bool taskExhausted,
            WorkerTomorrowSnapshot & tomorrowOut,
            WorkerCarrySnapshot & carryOut)
        {
            tomorrowOut = extractWorkerTomorrowSnapshot(workerFast);
            carryOut = extractWorkerCarrySnapshot(workerFast, !taskExhausted);
            resetWorkerTaskWorkCaches(workerFast);
        }

        ExactSubsetPlanKey makeExactPlanKey(MilliFunds funds, bool projectActiveClaims,
                                            std::span<const int> sites,
                                            std::span<const std::int32_t> claimedTurns)
        {
            return ExactSubsetPlanKey{
                funds,
                projectActiveClaims,
                std::vector<int>(sites.begin(), sites.end()),
                std::vector<std::int32_t>(claimedTurns.begin(), claimedTurns.end())};
        }

        struct GreedyMemoHelperState
        {
            const UnifiedProductionModel & mdl;
            std::span<const int> siteIndices;
            std::int32_t spawnTurn{0};
            bool trySeeds{true};
            bool projectActiveClaims{true};
            bool exactIfSmall{false};
            std::size_t waveBkt{0};
            bool hasFrontOvermatch{false};
        };

        FastCache::GreedyMemoKeyView buildGreedyMemoKeyViewHelper(
            const GreedyMemoHelperState & h, const DynamicBitMask & usedMask, const GreedyTurnOutcome & st)
        {
            const auto & input = Access::input(h.mdl);
            auto & fast = Access::fast(h.mdl);
            const auto & scRef = *fast.sc;
            const auto & snap = fast.snap();
            const auto & waveCovEnemies = snap.ownCovRelevantEnemiesByWave[h.waveBkt];
            const auto & waveStopEnemies = snap.ownStopRelevantEnemiesByWave[h.waveBkt];
            auto & covBits = fast.scratchCoverageBits;
            covBits.resize(waveCovEnemies.size());
            for (std::size_t i = 0; i < waveCovEnemies.size(); ++i)
            {
                const std::size_t ei = waveCovEnemies[i];
                const double c = (ei < st.coverage.size() && st.coverage[ei] > 0.0) ? st.coverage[ei] : 0.0;
                covBits[i] = std::bit_cast<std::uint64_t>(c);
            }
            const std::int32_t horizon = input.horizonTurns;
            const auto & threat = Access::enemyPerTurnThreat(h.mdl);
            auto & stopBuf = fast.scratchStopTurns;
            stopBuf.resize(waveStopEnemies.size());
            for (std::size_t i = 0; i < waveStopEnemies.size(); ++i)
            {
                const std::size_t ei = waveStopEnemies[i];
                const double c = ei < st.coverage.size() ? st.coverage[ei] : 0.0;
                const bool hasThreat = ei < threat.size() && threat[ei] > 0;
                stopBuf[i] = (c > 0.0 && hasThreat && ei < st.threatStopTurns.size())
                    ? st.threatStopTurns[ei] : horizon;
            }
            appendCoveredReliefKey(stopBuf, st.coveredRelief);
            appendBoughtDeterrentsKey(stopBuf, st.boughtDeterrents);
            NavalState effNaval = fast.hasOwnNavalSite ? st.naval : NavalState{};
            effNaval.stealthCapital = fast.hasAnyStealthTemplate ? st.naval.stealthCapital : 0;
            const std::span<const MilliFunds> frontCapSpan =
                h.hasFrontOvermatch ? std::span<const MilliFunds>(st.frontBoughtCap) : std::span<const MilliFunds>{};
            static const DynamicBitMask emptyMask;
            return FastCache::GreedyMemoKeyView{
                h.spawnTurn,
                h.trySeeds,
                h.projectActiveClaims,
                h.exactIfSmall,
                usedMask.view(),
                st.remainingFunds,
                st.directCapital,
                st.directVehicles,
                (st.directCapital > 0 || st.combatCount > 0 || input.totalFriendlyCombatCapital > 0) ? 1 : 0,
                st.screens.additionalBodies,
                st.screens.assignedVehicles,
                st.indirectCount,
                (fast.anyTransportTemplate || snap.totalWaitingLiveTransportSlots > 0) ? st.capperCount : 0,
                effNaval,
                fast.anyCombatTransportTemplate ? st.combatTransportSlots : 0,
                fast.anyCombatTransportTemplate ? st.boughtCombatTransportSlots : 0,
                fast.anyTransportTemplate ? st.boughtCapperTransportSlots : 0,
                fast.anyTransportTemplate ? st.boughtTotalCapperTransportSlots : 0,
                fast.anyCombatTransportTemplate ? st.boughtCombatTrSiteMask.view() : emptyMask.view(),
                st.supportReservationMask.view(),
                st.capperFerrySeatState.view(),
                (h.spawnTurn == 0) ? st.absorbedE0StrikerMask.view() : emptyMask.view(),
                h.siteIndices,
                covBits,
                // A memo hit restores the entire winning outcome, including its claims.
                st.claims,
                stopBuf,
                frontCapSpan,
                std::span<const ProductionFerryBoarding>(st.ferryBoardings)};
        }

        FastCache::GreedyMemoArenaKey commitGreedyMemoKeyHelper(
            FastCache & fast, const FastCache::GreedyMemoKeyView & v)
        {
            FastCache::GreedyMemoArenaKey k;
            k.spawnTurn = v.spawnTurn;
            k.trySeeds = v.trySeeds;
            k.projectActiveClaims = v.projectActiveClaims;
            k.exactIfSmall = v.exactIfSmall;
            k.usedMask = DynamicBitMask::fromView(v.usedMask);
            k.remainingFunds = v.remainingFunds;
            k.directCapital = v.directCapital;
            k.directVehicles = v.directVehicles;
            k.combatFlag = v.combatFlag;
            k.screenBodies = v.screenBodies;
            k.screenVehicles = v.screenVehicles;
            k.indirectCount = v.indirectCount;
            k.capperCount = v.capperCount;
            k.naval = v.naval;
            k.combatTransportSlots = v.combatTransportSlots;
            k.boughtCombatTransportSlots = v.boughtCombatTransportSlots;
            k.boughtCapperTransportSlots = v.boughtCapperTransportSlots;
            k.boughtTotalCapperTransportSlots = v.boughtTotalCapperTransportSlots;
            k.boughtCombatTrSiteMask = DynamicBitMask::fromView(v.boughtCombatTrSiteMask);
            k.supportReservationMask = DynamicBitMask::fromView(v.supportReservationMask);
            k.capperFerrySeatState = DynamicBitMask::fromView(v.capperFerrySeatState);
            k.absorbedE0StrikerMask = DynamicBitMask::fromView(v.absorbedE0StrikerMask);
            k.sitesSpan = appendToArena(fast.greedyMemoSiteArena, v.sites);
            k.covSpan = appendToArena(fast.greedyMemoCovArena, v.covBits);
            k.claimsSpan = appendToArena(fast.greedyMemoClaimsArena, v.claims);
            k.stopSpan = appendToArena(fast.greedyMemoStopArena, v.stopTurns);
            k.frontCapSpan = appendToArena(fast.greedyMemoFrontCapArena, v.frontBoughtCap);
            k.ferryBoardings.assign(v.ferryBoardings.begin(), v.ferryBoardings.end());
            return k;
        }

        void storeGreedyMemoEntries(
            FastCache & fast,
            std::vector<std::pair<FastCache::GreedyMemoArenaKey, MilliFunds>> & pendingMemo,
            const GreedyTurnOutcome & finalOutcome, MilliFunds totalUtility, MilliFunds carryTail,
            const std::vector<int> & finalChoices)
        {
            if (pendingMemo.empty())
                return;
            if (fast.greedyMemo.size() + pendingMemo.size() >= PROD_GREEDY_MEMO_MAX_ENTRIES)
            {
                fast.greedyMemo.clear();
                fast.greedyMemoSiteArena.clear();
                fast.greedyMemoCovArena.clear();
                fast.greedyMemoClaimsArena.clear();
                fast.greedyMemoStopArena.clear();
                fast.greedyMemoFrontCapArena.clear();
                return;
            }
            for (auto & [pk, baseU] : pendingMemo)
            {
                GreedyTurnOutcome memoOut = finalOutcome;
                memoOut.utility = totalUtility - baseU;
                fast.greedyMemo.emplace(
                    std::move(pk),
                    FastCache::GreedyMemoVal{totalUtility - baseU, carryTail, std::move(memoOut), finalChoices});
            }
        }

        using LpSlopeSeg = ProdInternal::LpSlopeSeg;

        MilliFunds evalLpSlopeCeiling(std::span<const LpSlopeSeg> segs, MilliFunds budget) noexcept
        {
            if (budget <= 0 || segs.empty())
                return 0;
            MilliFunds rem = budget;
            MilliFunds total = 0;
            for (const auto & s : segs)
            {
                if (rem <= 0)
                    break;
                if (rem >= s.dC)
                {
                    total += s.dU;
                    rem -= s.dC;
                }
                else
                {
                    total += static_cast<MilliFunds>(
                        (static_cast<__int128>(rem) * s.dU + s.dC - 1) / s.dC);
                    break;
                }
            }
            return total;
        }

        struct GreedySearchCtx
        {
            const UnifiedProductionModel & mdl;
            std::span<const int> siteIndices;
            MilliFunds budget{0};
            std::int32_t spawnTurn{0};
            bool projectActiveClaims{true};
            bool useCarryTail{false};
            bool useGreedyMemo{false};
            bool useIncremental{false};
            bool profOn{false};
            GreedyMemoHelperState memoHelper;
            const GreedyTurnOutcome & emptyOut;
            const std::vector<std::vector<CandidateScore>> & initScores;
            const std::vector<std::vector<CachedTemplateScore>> & initSlots;
            std::vector<std::vector<CachedTemplateScore>> & curSlots;
            std::vector<std::uint8_t> & used;
            const GreedyTurnOutcome & best;
            MilliFunds bestScore{-1};
            MilliFunds emptyOutScore{-1};
            bool boundsDisabled{false};
            std::int64_t & workRemaining;
            bool & budgetExhausted;
        };

        template <typename Quote>
        CandidateScore quoteWithGreedyFerryWork(GreedySearchCtx & ctx, Quote quote)
        {
            std::int64_t used = 0;
            const ProductionFerryWork work{used, ctx.workRemaining};
            const auto score = quote(&work);
            ctx.workRemaining -= used;
            ctx.budgetExhausted |= work.exhausted;
            return score;
        }

        MilliFunds scoreGreedyStateValue(GreedySearchCtx & ctx, const GreedyTurnOutcome & st)
        {
            if (ctx.useCarryTail && st.remainingFunds > 0)
            {
                if (ctx.workRemaining <= 0)
                {
                    ctx.budgetExhausted = true;
                    return st.utility;
                }
                std::int64_t carryWork = 0;
                const MilliFunds val = st.utility + Access::evaluateWaveCarryoverLp(
                    ctx.mdl, ctx.siteIndices, st, ctx.spawnTurn + 1, ctx.projectActiveClaims, &carryWork,
                    ctx.workRemaining, &ctx.budgetExhausted);
                ctx.workRemaining = std::max<std::int64_t>(0, ctx.workRemaining - carryWork);
                return val;
            }
            return st.utility;
        }

        void invalidateGreedyPickSlots(
            GreedySearchCtx & ctx, bool & curSlotsReady,
            const GreedyScalarSnapshot & before,
            const GreedyTurnOutcome & out, const CandidateScore & sc)
        {
            if (!ctx.useIncremental)
                return;
            if (!curSlotsReady)
            {
                ctx.curSlots = ctx.initSlots;
                curSlotsReady = true;
            }
            const auto & input = Access::input(ctx.mdl);
            const auto & fast = Access::fast(ctx.mdl);
            const auto dirty = Access::computeDirtyFlags(ctx.mdl, before, out, sc);
            const DynamicBitMask cBoardMask = Access::makeCombatBoardMask(
                out.combatTransportSlots, out.boughtCombatTransportSlots, out.boughtCombatTrSiteMask);
            for (std::size_t s = 0; s < ctx.siteIndices.size(); ++s)
            {
                if (ctx.used[s] != 0)
                    continue;
                const int siteIdx = ctx.siteIndices[s];
                if (out.remainingFunds < fast.siteMinBuildableCost[static_cast<std::size_t>(siteIdx)])
                    continue;
                const auto & buildables = input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices;
                for (std::size_t bi = 0; bi < buildables.size(); ++bi)
                {
                    if (ctx.curSlots[s][bi].validMask == 0)
                        continue;
                    const int ti = buildables[bi];
                    if (ti < 0 || static_cast<std::size_t>(ti) >= input.templates.size() ||
                        Access::templateCostFor(ctx.mdl, siteIdx, ti, ctx.spawnTurn) > out.remainingFunds)
                    {
                        continue;
                    }
                    ctx.curSlots[s][bi].validMask &= ~Access::dirtyComponentMask(
                        ctx.mdl, siteIdx, ti, ctx.spawnTurn, dirty, cBoardMask);
                }
            }
        }

        MilliFunds runGreedySequence(
            GreedySearchCtx & ctx, int forcedSite, int forcedTmpl, bool packByRawUtility,
            GreedyTurnOutcome & out, std::vector<int> & outChoices,
            int * recordedFirstSite = nullptr, int * recordedFirstTmpl = nullptr,
            int * recordedPickCount = nullptr)
        {
            const auto & input = Access::input(ctx.mdl);
            FastCache * fast = ctx.useIncremental || ctx.useGreedyMemo
                ? const_cast<FastCache *>(&Access::fast(ctx.mdl)) : nullptr;
            const std::size_t nSites = ctx.siteIndices.size();
            const std::size_t nTmpls = input.templates.size();
            outChoices.assign(nSites, -1);
            out = ctx.emptyOut;
            std::fill(ctx.used.begin(), ctx.used.end(), 0);
            DynamicBitMask usedMask;
            int pickCount = 0;
            bool curSlotsReady = false;
            const bool allowMemo = ctx.useGreedyMemo && !packByRawUtility && fast != nullptr;
            std::vector<std::pair<FastCache::GreedyMemoArenaKey, MilliFunds>> pendingMemo;

            ctx.workRemaining = std::max<std::int64_t>(0, ctx.workRemaining - static_cast<std::int64_t>(nSites));
            MilliFunds bestRunScore = ctx.emptyOutScore >= 0 ? ctx.emptyOutScore : scoreGreedyStateValue(ctx, out);
            MilliFunds lastOutScore = bestRunScore;
            int lastScoredPickCount = 0;
            GreedyTurnOutcome bestRunOut = out;
            std::vector<int> bestRunChoices = outChoices;

            if (forcedSite >= 0 && forcedTmpl >= 0)
            {
                const int forcedSiteIdx = ctx.siteIndices[static_cast<std::size_t>(forcedSite)];
                const CandidateScore * cachedForced = nullptr;
                for (const auto & cand : ctx.initScores[static_cast<std::size_t>(forcedSite)])
                {
                    if (cand.templateIndex == forcedTmpl)
                    {
                        cachedForced = &cand;
                        break;
                    }
                }
                const auto before = Access::snapshotScalars(out);
                CandidateScore committedSc;
                bool forcedIsStaging = false;
                if (cachedForced != nullptr && cachedForced->cost <= out.remainingFunds &&
                    cachedForced->utility > 0)
                {
                    committedSc = *cachedForced;
                }
                else if (fast != nullptr && fast->anyCombatTransportTemplate &&
                         fast->snap().totalLiveIdleCombatTransportCount == 0 && out.combatTransportSlots == 0 &&
                         Access::templateCostFor(ctx.mdl, forcedSiteIdx, forcedTmpl, ctx.spawnTurn) <= out.remainingFunds)
                {
                    ctx.workRemaining = std::max<std::int64_t>(0, ctx.workRemaining - elementaryProdEvalCost(input));
                    committedSc = quoteWithGreedyFerryWork(ctx, [&](const ProductionFerryWork * work) {
                        return Access::quotePurchase(ctx.mdl, forcedSiteIdx, forcedTmpl, ctx.spawnTurn, out, true, nullptr, work);
                    });
                    forcedIsStaging = canStageCombatFerryHelper(
                        ctx.mdl, forcedSiteIdx, forcedTmpl, ctx.spawnTurn, out, committedSc) ||
                        Access::canStageCapperFerryBase(ctx.mdl, forcedSiteIdx, forcedTmpl,
                            out, committedSc, static_cast<std::int32_t>(ctx.siteIndices.size() - 1), ctx.spawnTurn);
                }
                if (committedSc.templateIndex < 0 || committedSc.cost > out.remainingFunds ||
                    (committedSc.utility <= 0 && !forcedIsStaging))
                {
                    out = ctx.emptyOut;
                    if (recordedPickCount != nullptr)
                        *recordedPickCount = 0;
                    return ctx.emptyOutScore >= 0 ? ctx.emptyOutScore : scoreGreedyStateValue(ctx, out);
                }
                if (!forcedIsStaging &&
                    (input.templates[static_cast<std::size_t>(forcedTmpl)].canCapture ||
                     input.templates[static_cast<std::size_t>(forcedTmpl)].isTransporter ||
                     committedSc.usedCombatTransport ||
                     (committedSc.role == ProductionRole::Combat && fast != nullptr &&
                      !fast->snap().guardedFerryEnemyList.empty())))
                {
                    committedSc = quoteWithGreedyFerryWork(ctx, [&](const ProductionFerryWork * work) {
                        return Access::quotePurchase(ctx.mdl, forcedSiteIdx, forcedTmpl, ctx.spawnTurn, out, true, nullptr, work);
                    });
                    if (committedSc.cost > out.remainingFunds || committedSc.utility <= 0)
                    {
                        out = ctx.emptyOut;
                        if (recordedPickCount != nullptr)
                            *recordedPickCount = 0;
                        return ctx.emptyOutScore >= 0 ? ctx.emptyOutScore : scoreGreedyStateValue(ctx, out);
                    }
                }
                Access::advancePurchase(ctx.mdl, out, committedSc, forcedSiteIdx, ctx.spawnTurn);
                outChoices[static_cast<std::size_t>(forcedSite)] = committedSc.templateIndex;
                ctx.used[static_cast<std::size_t>(forcedSite)] = 1;
                usedMask.set(static_cast<std::size_t>(forcedSite));
                ++pickCount;
                const MilliFunds postForcedScore = scoreGreedyStateValue(ctx, out);
                lastOutScore = postForcedScore;
                lastScoredPickCount = pickCount;
                if (std::tie(postForcedScore, out.remainingFunds, out.utility) >
                    std::tie(bestRunScore, bestRunOut.remainingFunds, bestRunOut.utility))
                {
                    bestRunScore = postForcedScore;
                    bestRunOut = out;
                    bestRunChoices = outChoices;
                }
                if (allowMemo && pickCount < static_cast<int>(nSites))
                {
                    const auto mv = buildGreedyMemoKeyViewHelper(ctx.memoHelper, usedMask, out);
                    if (const auto it = fast->greedyMemo.find(mv); it != fast->greedyMemo.end())
                    {
                        if (ctx.profOn)
                            ++fast->prof.greedyMemoHit;
                        const MilliFunds finalUtil = out.utility + it->second.deltaUtility;
                        const MilliFunds finalScore = finalUtil + it->second.carryTail;
                        if (ctx.bestScore < 0 ||
                            std::tie(finalScore, it->second.finalOutcome.remainingFunds, finalUtil) >
                                std::tie(ctx.bestScore, ctx.best.remainingFunds, ctx.best.utility))
                        {
                            out = it->second.finalOutcome;
                            out.utility = finalUtil;
                            for (std::size_t s = 0; s < nSites && s < it->second.choices.size(); ++s)
                            {
                                if (outChoices[s] < 0)
                                    outChoices[s] = it->second.choices[s];
                            }
                        }
                        else
                        {
                            out.utility = finalUtil;
                        }
                        if (finalScore >= bestRunScore)
                            return finalScore;
                        out = bestRunOut;
                        outChoices = bestRunChoices;
                        return bestRunScore;
                    }
                    pendingMemo.emplace_back(commitGreedyMemoKeyHelper(*fast, mv), out.utility);
                }
                invalidateGreedyPickSlots(ctx, curSlotsReady, before, out, committedSc);
            }

            bool firstPick = true;
            for (;;)
            {
                int bestS = -1;
                CandidateScore bestCand;
                std::optional<double> bestEfficiency;
                const bool useInitScores = firstPick && forcedSite < 0;
                for (int s = 0; s < static_cast<int>(nSites); ++s)
                {
                    if (ctx.used[static_cast<std::size_t>(s)] != 0)
                        continue;
                    if (useInitScores)
                    {
                        for (const auto & sc : ctx.initScores[static_cast<std::size_t>(s)])
                        {
                            if (sc.cost > out.remainingFunds || sc.utility <= 0)
                                continue;
                            const double eff = packByRawUtility
                                ? static_cast<double>(sc.utility)
                                : (static_cast<double>(sc.utility) /
                                   static_cast<double>(std::max<MilliFunds>(1, sc.cost)));
                            if (!bestEfficiency.has_value() || eff > *bestEfficiency ||
                                (eff == *bestEfficiency && sc.utility > bestCand.utility))
                            {
                                bestEfficiency = eff;
                                bestCand = sc;
                                bestS = s;
                            }
                        }
                        continue;
                    }
                    const int siteIdx = ctx.siteIndices[static_cast<std::size_t>(s)];
                    if (fast != nullptr && static_cast<std::size_t>(siteIdx) < fast->siteMinBuildableCost.size() &&
                        out.remainingFunds < fast->siteMinBuildableCost[static_cast<std::size_t>(siteIdx)])
                    {
                        continue;
                    }
                    const auto & buildables = input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices;
                    for (std::size_t bi = 0; bi < buildables.size(); ++bi)
                    {
                        const int ti = buildables[bi];
                        if (ti < 0 || static_cast<std::size_t>(ti) >= nTmpls)
                            continue;
                        if (Access::templateCostFor(ctx.mdl, siteIdx, ti, ctx.spawnTurn) > out.remainingFunds)
                            continue;
                        CandidateScore sc;
                        if (ctx.useIncremental && curSlotsReady)
                        {
                            auto & slot = ctx.curSlots[static_cast<std::size_t>(s)][bi];
                            if (slot.validMask == CachedTemplateScore::VALID_ALL)
                            {
                                if (ctx.profOn)
                                    ++fast->prof.incHit;
                                sc = slot.finalized;
                            }
                            else
                            {
                                if (ctx.profOn)
                                    ++fast->prof.incMiss;
                                ctx.workRemaining = std::max<std::int64_t>(
                                    0, ctx.workRemaining - elementaryProdEvalCost(input));
                                sc = quoteWithGreedyFerryWork(ctx, [&](const ProductionFerryWork * work) {
                                    return Access::scoreSiteTemplateIncremental(ctx.mdl, siteIdx, ti, ctx.spawnTurn, out, slot, work);
                                });
                            }
                        }
                        else
                        {
                            if (ctx.profOn && fast != nullptr)
                                ++fast->prof.incMiss;
                            ctx.workRemaining = std::max<std::int64_t>(
                                0, ctx.workRemaining - elementaryProdEvalCost(input));
                            sc = quoteWithGreedyFerryWork(ctx, [&](const ProductionFerryWork * work) {
                                return Access::quotePurchaseReadOnly(ctx.mdl, siteIdx, ti, ctx.spawnTurn, out, work);
                            });
                        }
                        if (sc.utility <= 0)
                            continue;
                        const double eff = packByRawUtility
                            ? static_cast<double>(sc.utility)
                            : (static_cast<double>(sc.utility) /
                               static_cast<double>(std::max<MilliFunds>(1, sc.cost)));
                        if (!bestEfficiency.has_value() || eff > *bestEfficiency ||
                            (eff == *bestEfficiency && sc.utility > bestCand.utility))
                        {
                            bestEfficiency = eff;
                            bestCand = sc;
                            bestS = s;
                        }
                    }
                }
                if (bestS < 0 || bestCand.utility <= 0)
                    break;
                if (firstPick && recordedFirstSite != nullptr && recordedFirstTmpl != nullptr)
                {
                    *recordedFirstSite = bestS;
                    *recordedFirstTmpl = bestCand.templateIndex;
                }
                firstPick = false;
                const auto before = Access::snapshotScalars(out);
                CandidateScore committedSc = bestCand;
                const int bestSiteIdx = ctx.siteIndices[static_cast<std::size_t>(bestS)];
                if (input.templates[static_cast<std::size_t>(bestCand.templateIndex)].canCapture ||
                    input.templates[static_cast<std::size_t>(bestCand.templateIndex)].isTransporter ||
                    committedSc.usedCombatTransport ||
                    (committedSc.role == ProductionRole::Combat && fast != nullptr &&
                     !fast->snap().guardedFerryEnemyList.empty()))
                {
                    committedSc = quoteWithGreedyFerryWork(ctx, [&](const ProductionFerryWork * work) {
                        return Access::quotePurchase(ctx.mdl, bestSiteIdx, bestCand.templateIndex, ctx.spawnTurn, out, true, nullptr, work);
                    });
                    if (committedSc.utility <= 0)
                        break;
                }
                Access::advancePurchase(ctx.mdl, out, committedSc, bestSiteIdx, ctx.spawnTurn);
                outChoices[static_cast<std::size_t>(bestS)] = committedSc.templateIndex;
                ctx.used[static_cast<std::size_t>(bestS)] = 1;
                usedMask.set(static_cast<std::size_t>(bestS));
                ++pickCount;
                const auto postPickScore = scoreGreedyStateValue(ctx, out);
                lastOutScore = postPickScore;
                lastScoredPickCount = pickCount;
                if (std::tie(postPickScore, out.remainingFunds, out.utility) >
                    std::tie(bestRunScore, bestRunOut.remainingFunds, bestRunOut.utility))
                {
                    bestRunScore = postPickScore;
                    bestRunOut = out;
                    bestRunChoices = outChoices;
                }
                if (allowMemo && pickCount < static_cast<int>(nSites))
                {
                    const auto mv = buildGreedyMemoKeyViewHelper(ctx.memoHelper, usedMask, out);
                    if (const auto it = fast->greedyMemo.find(mv); it != fast->greedyMemo.end())
                    {
                        if (ctx.profOn)
                            ++fast->prof.greedyMemoHit;
                        const MilliFunds finalUtil = out.utility + it->second.deltaUtility;
                        const MilliFunds finalScore = finalUtil + it->second.carryTail;
                        out = it->second.finalOutcome;
                        out.utility = finalUtil;
                        for (std::size_t s = 0; s < nSites && s < it->second.choices.size(); ++s)
                        {
                            if (outChoices[s] < 0)
                                outChoices[s] = it->second.choices[s];
                        }
                        if (recordedPickCount != nullptr)
                            *recordedPickCount = pickCount;
                        storeGreedyMemoEntries(*fast, pendingMemo, out, finalUtil, it->second.carryTail, outChoices);
                        if (finalScore >= bestRunScore)
                            return finalScore;
                        out = bestRunOut;
                        outChoices = bestRunChoices;
                        return bestRunScore;
                    }
                    pendingMemo.emplace_back(commitGreedyMemoKeyHelper(*fast, mv), out.utility);
                }
                invalidateGreedyPickSlots(ctx, curSlotsReady, before, out, committedSc);
            }
            if (recordedPickCount != nullptr)
                *recordedPickCount = pickCount;
            const MilliFunds finalScore = (pickCount == lastScoredPickCount)
                ? lastOutScore
                : scoreGreedyStateValue(ctx, out);
            const MilliFunds carryTail = finalScore - out.utility;
            if (allowMemo && !ctx.budgetExhausted)
                storeGreedyMemoEntries(*fast, pendingMemo, out, out.utility, carryTail, outChoices);
            if (bestRunScore > finalScore ||
                (bestRunScore == finalScore &&
                 std::tie(bestRunOut.remainingFunds, bestRunOut.utility) > std::tie(out.remainingFunds, out.utility)))
            {
                out = std::move(bestRunOut);
                outChoices = std::move(bestRunChoices);
                return bestRunScore;
            }
            return finalScore;
        }

        bool steeperLpSlope(const LpSlopeSeg & a, const LpSlopeSeg & b) noexcept
        {
            const __int128 lhs = static_cast<__int128>(a.dU) * b.dC;
            const __int128 rhs = static_cast<__int128>(b.dU) * a.dC;
            if (lhs != rhs)
                return lhs > rhs;
            return a.dU > b.dU;
        }

        void buildOrderedCarrySiteHull(
            MilliFunds anchorCost, MilliFunds anchorUtil,
            std::span<const FastCache::CarryoverLpSiteHullItem> candidates,
            std::vector<FastCache::CarryoverLpSiteHullItem> & hullOut)
        {
            hullOut.clear();
            hullOut.push_back({-1, anchorCost, anchorUtil});
            for (std::size_t begin = 0; begin < candidates.size();)
            {
                auto item = candidates[begin++];
                while (begin < candidates.size() && candidates[begin].cost == item.cost)
                {
                    const auto & other = candidates[begin++];
                    if (std::tie(other.util, item.tmplIdx) > std::tie(item.util, other.tmplIdx))
                        item = other;
                }
                if (item.cost <= anchorCost || item.util <= hullOut.back().util)
                    continue;
                if (item.cost == hullOut.back().cost)
                    continue;
                while (hullOut.size() >= 2)
                {
                    const auto & p1 = hullOut[hullOut.size() - 2];
                    const auto & p2 = hullOut.back();
                    const __int128 dU2 = item.util - p2.util;
                    const __int128 dC2 = item.cost - p2.cost;
                    const __int128 dU1 = p2.util - p1.util;
                    const __int128 dC1 = p2.cost - p1.cost;
                    if (dU2 * dC1 < dU1 * dC2)
                        break;
                    hullOut.pop_back();
                }
                hullOut.push_back(item);
            }
        }

        void buildCarrySiteConcaveHull(
            MilliFunds anchorCost, MilliFunds anchorUtil,
            std::vector<FastCache::CarryoverLpSiteHullItem> & candidates,
            std::vector<FastCache::CarryoverLpSiteHullItem> & hullOut)
        {
            std::ranges::sort(candidates, {}, &FastCache::CarryoverLpSiteHullItem::cost);
            buildOrderedCarrySiteHull(anchorCost, anchorUtil, candidates, hullOut);
        }

        std::vector<LpSlopeSeg> hullToSlopeSegments(std::span<const FastCache::CarryoverLpSiteHullItem> hull)
        {
            std::vector<LpSlopeSeg> out;
            if (hull.size() < 2)
                return out;
            out.reserve(hull.size() - 1);
            for (std::size_t i = 1; i < hull.size(); ++i)
            {
                const MilliFunds dC = hull[i].cost - hull[i - 1].cost;
                const MilliFunds dU = hull[i].util - hull[i - 1].util;
                if (dC > 0 && dU > 0)
                    out.push_back({dU, dC});
            }
            return out;
        }

        std::vector<LpSlopeSeg> mergeTwoSlopeLists(
            std::span<const LpSlopeSeg> a, std::span<const LpSlopeSeg> b)
        {
            std::vector<LpSlopeSeg> out;
            out.reserve(a.size() + b.size());
            std::size_t i = 0;
            std::size_t j = 0;
            while (i < a.size() && j < b.size())
            {
                if (steeperLpSlope(a[i], b[j]))
                    out.push_back(a[i++]);
                else
                    out.push_back(b[j++]);
            }
            while (i < a.size())
                out.push_back(a[i++]);
            while (j < b.size())
                out.push_back(b[j++]);
            return out;
        }

        MilliFunds evalMergedLpSlopeCeiling(
            std::span<const LpSlopeSeg> a, std::span<const LpSlopeSeg> b, MilliFunds budget) noexcept
        {
            if (budget <= 0 || (a.empty() && b.empty()))
                return 0;
            MilliFunds rem = budget;
            MilliFunds total = 0;
            std::size_t i = 0;
            std::size_t j = 0;
            while (rem > 0 && (i < a.size() || j < b.size()))
            {
                const LpSlopeSeg & s = (j >= b.size() || (i < a.size() && steeperLpSlope(a[i], b[j])))
                    ? a[i++] : b[j++];
                if (rem >= s.dC)
                {
                    total += s.dU;
                    rem -= s.dC;
                }
                else
                {
                    total += static_cast<MilliFunds>(
                        (static_cast<__int128>(rem) * s.dU + s.dC - 1) / s.dC);
                    break;
                }
            }
            return total;
        }

        struct OptimisticCornerStates
        {
            static constexpr int NO_SITE = -1;
            GreedyTurnOutcome directCombat;
            GreedyTurnOutcome indirectCombat;
            GreedyTurnOutcome screenAndTr;
            GreedyTurnOutcome capperUnlocked;
            MilliFunds paidFerryBestScreen{0};
            MilliFunds paidFerryCaptureCeiling{0};
            MilliFunds minCapperTrCost{std::numeric_limits<MilliFunds>::max()};
            MilliFunds secondMinCapperTrCost{std::numeric_limits<MilliFunds>::max()};
            int minCapperTrSite{NO_SITE};

            MilliFunds minOtherCapperTrCost(int siteIdx) const noexcept
            {
                return (siteIdx == minCapperTrSite) ? secondMinCapperTrCost : minCapperTrCost;
            }
        };

        MilliFunds paidFerryBestScreenCeiling(const UnifiedProductionModel & mdl, const FastCache & fast)
        {
            const auto & input = Access::input(mdl);
            const auto & baseThreats = Access::enemyPerTurnThreat(mdl);
            MilliFunds bestScreen = 0;
            const auto maxFunds = std::numeric_limits<MilliFunds>::max();
            for (std::size_t ei = 0; ei < input.enemies.size(); ++ei)
            {
                const auto & enemy = input.enemies[ei];
                auto threat = ei < baseThreats.size() ? baseThreats[ei] : 0;
                for (const auto & mode : fast.snap().screenThreatByEnemy)
                {
                    if (ei >= mode.size())
                        continue;
                    for (const auto & choice : mode[ei])
                        threat = std::max(threat, choice.threat);
                }
                const auto potential = std::ceil(static_cast<double>(threat) * std::max(0.0, enemy.hp / UNIFIED_PROD_FULL_HP));
                if (potential > 0)
                {
                    bestScreen = std::max(bestScreen, potential >= static_cast<double>(maxFunds)
                        ? maxFunds : static_cast<MilliFunds>(potential));
                }
            }
            return bestScreen;
        }

        MilliFunds paidFerryCaptureCeiling(const UnifiedProductionModel & mdl, const FastCache & fast, MilliFunds bestScreen)
        {
            const auto & input = Access::input(mdl);
            // Fallback ceiling across all properties when future movement differs from base grid p2p.
            __int128 stocks = 0;
            for (const auto & property : input.properties)
            {
                if (property.blocked)
                    continue;
                MilliFunds most = 0;
                for (std::int32_t turn = 1; turn < input.horizonTurns; ++turn)
                    most = std::max(most, Access::propertyStreamValue(mdl, property, turn));
                stocks += most;
            }
            const auto maxFunds = std::numeric_limits<MilliFunds>::max();
            return static_cast<MilliFunds>(std::min<__int128>(maxFunds, stocks + bestScreen));
        }

        MilliFunds paidFerryCaptureChainCeilingForSiteTmpl(
            const UnifiedProductionModel & mdl, const FastCache & fast,
            int siteIdx, int tmplIdx, std::int32_t wave,
            const GreedyTurnOutcome & base, MilliFunds fallbackChainCeiling)
        {
            const auto & input = Access::input(mdl);
            const auto & tmpl = input.templates[static_cast<std::size_t>(tmplIdx)];
            if (tmpl.captureRate <= 0 || tmpl.gridId < 0)
                return 0;
            if (wave > 0 && tmpl.futureMovementPoints != tmpl.movementPoints)
                return fallbackChainCeiling;
            const auto & legs = fast.snap().boughtTransportBySiteCapTmpl;
            const std::size_t key = static_cast<std::size_t>(siteIdx) * input.templates.size() +
                static_cast<std::size_t>(tmplIdx);
            if (key >= legs.size() || legs[key].empty())
                return 0;
            const std::int32_t horizon = input.horizonTurns;
            const std::int32_t capPts = std::max<std::int32_t>(1, input.capturePointsToCapture);
            const std::int32_t capTurns = std::max<std::int32_t>(1, (capPts + tmpl.captureRate - 1) / tmpl.captureRate);
            const std::size_t propCount = input.properties.size();
            const bool hasP2p = static_cast<std::size_t>(tmpl.gridId) < fast.sc->propToPropByGrid.size() &&
                fast.sc->propToPropByGrid[static_cast<std::size_t>(tmpl.gridId)].size() == propCount;
            const auto baseValAt = [&](std::size_t pi) -> MilliFunds {
                if (pi >= base.claims.size() || base.claims[pi] <= 0 || base.claims[pi] >= horizon)
                    return 0;
                return Access::propertyStreamValue(mdl, input.properties[pi], base.claims[pi]);
            };
            const auto origClaimAt = [&](std::size_t pi) -> std::int32_t {
                return (pi < base.claims.size() && base.claims[pi] > 0) ? base.claims[pi] : horizon;
            };
            MilliFunds bestChain = 0;
            ProdInternal::SlotAssignmentScratch slotScratch;
            std::vector<std::size_t> reach;
            reach.reserve(propCount);
            for (const auto & leg : legs[key])
            {
                const std::size_t prop = static_cast<std::size_t>(leg.propIdx);
                if (prop >= propCount || input.properties[prop].blocked)
                    continue;
                const auto & pr0 = input.properties[prop];
                const auto & vessel = input.templates[static_cast<std::size_t>(leg.hullTemplate)];
                const bool canRefresh = vessel.refreshesTransportPassengersAtDawn && tmpl.preservesPassengerActivationAtDawn;
                const std::int32_t optArr = wave + leg.arriveTurns - (canRefresh ? 1 : 0);
                const std::int32_t own0 = optArr + (pr0.singleTurnStepActivate ? 0 : capTurns);
                if (own0 >= horizon || own0 >= origClaimAt(prop))
                    continue;
                const MilliFunds v0 = Access::propertyStreamValue(mdl, pr0, own0);
                const MilliFunds bv0 = baseValAt(prop);
                const MilliFunds g0 = v0 > bv0 ? (v0 - bv0) : 0;
                if (g0 <= 0)
                    continue;
                MilliFunds tail = 0;
                if (hasP2p)
                {
                    const auto & p2p = fast.sc->propToPropByGrid[static_cast<std::size_t>(tmpl.gridId)];
                    const std::int32_t free0 = pr0.singleTurnStepActivate ? (optArr + 1) : own0;
                    bool anySingle = false;
                    reach.clear();
                    for (std::size_t pi = 0; pi < propCount; ++pi)
                    {
                        if (pi == prop || input.properties[pi].blocked)
                            continue;
                        if (input.properties[pi].owner == OwnerSign::Ours && !input.properties[pi].singleTurnStepActivate)
                            continue;
                        if (p2p[prop][pi] < std::numeric_limits<std::int32_t>::max())
                        {
                            reach.push_back(pi);
                            if (input.properties[pi].singleTurnStepActivate)
                                anySingle = true;
                        }
                    }
                    if (!reach.empty())
                    {
                        const std::int32_t minStep = anySingle ? 1 : capTurns;
                        const std::int32_t firstNext = free0 + (anySingle ? 0 : minStep);
                        if (firstNext < horizon)
                        {
                            const std::size_t rCount = static_cast<std::size_t>(
                                (horizon - 1 - free0) / minStep + (anySingle ? 1 : 0));
                            auto & active = slotScratch.active;
                            auto & fastTop = slotScratch.fastTop;
                            active.clear();
                            fastTop.clear();
                            for (const std::size_t pi : reach)
                            {
                                if (firstNext >= origClaimAt(pi))
                                    continue;
                                const MilliFunds av = Access::propertyStreamValue(mdl, input.properties[pi], firstNext);
                                const MilliFunds bv = baseValAt(pi);
                                if (av > bv)
                                {
                                    active.push_back(pi);
                                    fastTop.push_back(av - bv);
                                }
                            }
                            if (rCount == 1 || active.size() == 1)
                            {
                                for (const MilliFunds g : fastTop)
                                    tail = std::max(tail, g);
                            }
                            else if (!active.empty())
                            {
                                const MilliFunds needTail = bestChain - g0;
                                bool canBeatBest = true;
                                if (needTail >= 0)
                                {
                                    const std::size_t takeFast = std::min(rCount, fastTop.size());
                                    if (fastTop.size() > takeFast)
                                    {
                                        std::nth_element(fastTop.begin(),
                                                         fastTop.begin() + static_cast<std::ptrdiff_t>(takeFast),
                                                         fastTop.end(), std::greater<MilliFunds>{});
                                    }
                                    __int128 fastSum = 0;
                                    for (std::size_t i = 0; i < takeFast; ++i)
                                        fastSum += fastTop[i];
                                    if (fastSum <= needTail)
                                        canBeatBest = false;
                                }
                                if (canBeatBest)
                                {
                                    auto & cols = slotScratch.cols;
                                    cols.clear();
                                    if (active.size() <= rCount)
                                    {
                                        cols.assign(active.begin(), active.end());
                                    }
                                    else
                                    {
                                        auto & ranked = slotScratch.ranked;
                                        if (slotScratch.colStamp.size() < propCount)
                                            slotScratch.colStamp.resize(propCount, 0);
                                        ++slotScratch.colGen;
                                        if (slotScratch.colGen == 0)
                                        {
                                            std::fill(slotScratch.colStamp.begin(), slotScratch.colStamp.end(), 0);
                                            slotScratch.colGen = 1;
                                        }
                                        const std::uint32_t gen = slotScratch.colGen;
                                        __int128 rowMaxSum = 0;
                                        for (std::size_t k = 0; k < rCount; ++k)
                                        {
                                            const std::int32_t tk = firstNext + static_cast<std::int32_t>(k) * minStep;
                                            if (tk >= horizon)
                                                break;
                                            ranked.clear();
                                            MilliFunds rowBest = 0;
                                            for (const std::size_t pi : active)
                                            {
                                                if (tk >= origClaimAt(pi))
                                                    continue;
                                                const MilliFunds av = Access::propertyStreamValue(mdl, input.properties[pi], tk);
                                                const MilliFunds bv = baseValAt(pi);
                                                if (av > bv)
                                                {
                                                    const MilliFunds g = av - bv;
                                                    rowBest = std::max(rowBest, g);
                                                    ranked.emplace_back(g, pi);
                                                }
                                            }
                                            if (ranked.empty())
                                                break;
                                            rowMaxSum += rowBest;
                                            const std::size_t take = std::min(rCount, ranked.size());
                                            if (ranked.size() > take)
                                            {
                                                std::nth_element(ranked.begin(),
                                                                 ranked.begin() + static_cast<std::ptrdiff_t>(take),
                                                                 ranked.end(), [](const auto & a, const auto & b) {
                                                                     return a.first != b.first ? (a.first > b.first) : (a.second < b.second);
                                                                 });
                                            }
                                            for (std::size_t i = 0; i < take; ++i)
                                            {
                                                const std::size_t pi = ranked[i].second;
                                                if (slotScratch.colStamp[pi] != gen)
                                                {
                                                    slotScratch.colStamp[pi] = gen;
                                                    cols.push_back(pi);
                                                }
                                            }
                                        }
                                        if (needTail >= 0 && rowMaxSum <= needTail)
                                            cols.clear();
                                    }
                                    if (!cols.empty())
                                    {
                                        auto & weights = slotScratch.weights;
                                        weights.assign(rCount * cols.size(), 0);
                                        for (std::size_t k = 0; k < rCount; ++k)
                                        {
                                            const std::int32_t tk = firstNext + static_cast<std::int32_t>(k) * minStep;
                                            if (tk >= horizon)
                                                break;
                                            for (std::size_t c = 0; c < cols.size(); ++c)
                                            {
                                                const std::size_t pi = cols[c];
                                                if (tk >= origClaimAt(pi))
                                                    continue;
                                                const MilliFunds av = Access::propertyStreamValue(mdl, input.properties[pi], tk);
                                                const MilliFunds bv = baseValAt(pi);
                                                if (av > bv)
                                                    weights[k * cols.size() + c] = av - bv;
                                            }
                                        }
                                        tail = ProdInternal::exactSlotAssignmentUpperBound(
                                            rCount, cols.size(), weights, slotScratch);
                                    }
                                }
                            }
                        }
                    }
                }
                bestChain = std::max(bestChain, g0 + tail);
            }
            return bestChain;
        }

        constexpr std::int32_t LAG_Q16_ONE = 65536;
        constexpr std::int32_t LAG_Q16_QUARTER = 16384;
        constexpr std::int32_t LAG_Q16_HALF = 32768;
        constexpr std::int32_t LAG_Q16_THREE_QUARTERS = 49152;
        constexpr std::int32_t LAG_BISECT_INIT_STEP_Q16 = 8192;
        constexpr int LAG_BISECT_ROUNDS = 2;

        struct OptimisticSiteItemParts
        {
            int tmplIdx{-1};
            MilliFunds cost{0};
            MilliFunds totalUtil{0};
            MilliFunds capOnlyUtil{0};
            MilliFunds capExtraUtil{0};
            MilliFunds nonCapUtil{0};
            MilliFunds e0Bonus{0};
        };

        struct CostCapHullBucket
        {
            MilliFunds capCost{0};
            std::vector<LpSlopeSeg> hull;
        };

        MilliFunds evalLagItemUtilQ16(const OptimisticSiteItemParts & p, std::int32_t lamQ16) noexcept
        {
            if (lamQ16 <= 0)
                return p.totalUtil;
            const std::int32_t keepQ16 = LAG_Q16_ONE - lamQ16;
            const MilliFunds scaledCap = (p.capOnlyUtil > 0 && keepQ16 > 0)
                ? static_cast<MilliFunds>(
                      (static_cast<__int128>(p.capOnlyUtil) * keepQ16 + (LAG_Q16_ONE - 1)) / LAG_Q16_ONE)
                : 0;
            const __int128 capSide = static_cast<__int128>(scaledCap) + p.capExtraUtil;
            const __int128 roleSide = std::max<__int128>(capSide, p.nonCapUtil);
            const __int128 total = roleSide + p.e0Bonus;
            return static_cast<MilliFunds>(std::min<__int128>(total, std::numeric_limits<MilliFunds>::max()));
        }

        MilliFunds evalLagPoolPenaltyQ16(MilliFunds capPool, std::int32_t lamQ16) noexcept
        {
            if (capPool <= 0 || lamQ16 <= 0)
                return 0;
            const __int128 prod = static_cast<__int128>(capPool) * lamQ16 + (LAG_Q16_ONE - 1);
            return static_cast<MilliFunds>(std::min<__int128>(prod / LAG_Q16_ONE, std::numeric_limits<MilliFunds>::max()));
        }

        MilliFunds computeTotalCapperPool(const UnifiedProductionModel & mdl, const GreedyTurnOutcome & base)
        {
            const auto & input = Access::input(mdl);
            __int128 total = 0;
            for (std::size_t pi = 0; pi < input.properties.size(); ++pi)
            {
                const auto & pr = input.properties[pi];
                if (pr.blocked || (pr.owner == OwnerSign::Ours && !pr.singleTurnStepActivate))
                    continue;
                const std::int32_t earliestOwn = pr.singleTurnStepActivate ? 0 : 1;
                const std::int32_t baseClaim = (pi < base.claims.size() && base.claims[pi] > 0)
                    ? base.claims[pi] : input.horizonTurns;
                if (earliestOwn >= input.horizonTurns || earliestOwn >= baseClaim)
                    continue;
                const MilliFunds maxV = Access::propertyStreamValue(mdl, pr, earliestOwn);
                MilliFunds baseV = 0;
                if (baseClaim < input.horizonTurns)
                {
                    baseV = Access::propertyStreamValue(mdl, pr, baseClaim);
                    if (Access::isPropHqBlocked(mdl, pi, base.coverage) &&
                        pr.hqEliminationValue > 0 && input.horizonTurns > 0)
                    {
                        const MilliFunds hqPart =
                            (pr.hqEliminationValue * static_cast<MilliFunds>(input.horizonTurns - baseClaim)) /
                            input.horizonTurns;
                        baseV = std::max<MilliFunds>(0, baseV - hqPart);
                    }
                }
                if (maxV > baseV)
                    total += (maxV - baseV);
            }
            return static_cast<MilliFunds>(std::min<__int128>(total, std::numeric_limits<MilliFunds>::max()));
        }

        std::vector<CostCapHullBucket> buildSiteCostCapHulls(
            std::span<const FastCache::CarryoverLpSiteHullItem> items, MilliFunds maxItemCost)
        {
            std::vector<MilliFunds> distinctCosts;
            distinctCosts.reserve(items.size());
            for (const auto & it : items)
            {
                if (it.cost > 0 && it.cost < maxItemCost)
                    distinctCosts.push_back(it.cost);
            }
            std::ranges::sort(distinctCosts);
            distinctCosts.erase(std::unique(distinctCosts.begin(), distinctCosts.end()), distinctCosts.end());
            std::vector<CostCapHullBucket> buckets;
            buckets.reserve(distinctCosts.size());
            std::vector<FastCache::CarryoverLpSiteHullItem> filtered;
            std::vector<FastCache::CarryoverLpSiteHullItem> hull;
            for (const MilliFunds capC : distinctCosts)
            {
                filtered.clear();
                for (const auto & it : items)
                {
                    if (it.cost <= capC)
                        filtered.push_back(it);
                }
                if (filtered.empty())
                    continue;
                buildCarrySiteConcaveHull(0, 0, filtered, hull);
                buckets.push_back({capC, hullToSlopeSegments(hull)});
            }
            return buckets;
        }

        std::span<const LpSlopeSeg> lookupSiteCostCapHull(
            std::span<const CostCapHullBucket> buckets, std::span<const LpSlopeSeg> fullHull,
            MilliFunds maxItemCost, MilliFunds maxAffordable) noexcept
        {
            if (maxAffordable <= 0 || fullHull.empty())
                return {};
            if (maxAffordable >= maxItemCost)
                return fullHull;
            for (std::size_t i = buckets.size(); i-- > 0;)
            {
                if (buckets[i].capCost <= maxAffordable)
                    return buckets[i].hull;
            }
            return {};
        }

        void mergeKWaySlopeSpansInto(
            const FastCache & fast, std::vector<LpSlopeSeg> & out)
        {
            const auto & spans = fast.scratchKWaySpans;
            out.clear();
            if (spans.empty())
                return;
            if (spans.size() == 1)
            {
                out.assign(spans[0].begin(), spans[0].end());
                return;
            }
            std::size_t totalSegs = 0;
            for (const auto sp : spans)
                totalSegs += sp.size();
            out.reserve(totalSegs);
            auto & idx = fast.scratchKWayIdx;
            idx.assign(spans.size(), 0);
            for (std::size_t emitted = 0; emitted < totalSegs; ++emitted)
            {
                std::size_t bestK = spans.size();
                for (std::size_t k = 0; k < spans.size(); ++k)
                {
                    if (idx[k] >= spans[k].size())
                        continue;
                    if (bestK == spans.size() || steeperLpSlope(spans[k][idx[k]], spans[bestK][idx[bestK]]))
                        bestK = k;
                }
                if (bestK == spans.size())
                    break;
                out.push_back(spans[bestK][idx[bestK]++]);
            }
        }

        void applyOptimisticCombatBoost(
            GreedyTurnOutcome & s, MilliFunds maxSpend, std::int32_t kSites, std::int32_t maxSlots,
            const DynamicBitMask & allTrSiteMask, const DynamicBitMask & allAbsorbedE0, std::size_t compCnt)
        {
            s.remainingFunds = maxSpend;
            s.directCapital += maxSpend;
            s.combatCount += kSites;
            s.naval.directCapital += maxSpend;
            s.combatTransportSlots += maxSlots;
            s.boughtCombatTransportSlots += maxSlots;
            s.boughtCombatTrSiteMask = allTrSiteMask;
            // Paid-ferry capper bounds are added explicitly via paidFerryCaptureChainCeilingForSiteTmpl.
            s.boughtCapperTransportSlots = 0;
            s.absorbedE0StrikerMask = allAbsorbedE0;
            if (compCnt > 0)
                s.frontBoughtCap.assign(compCnt, maxSpend);
        }

        void accumulateSiteTransportSlots(
            const ProductionModelInput & input, std::span<const int> sites,
            std::int32_t & maxSlots, DynamicBitMask & allTrSiteMask)
        {
            for (const int si : sites)
            {
                if (si < 0 || static_cast<std::size_t>(si) >= input.sites.size())
                    continue;
                std::int32_t siteMaxCap = 0;
                for (const int ti : input.sites[static_cast<std::size_t>(si)].buildableTemplateIndices)
                {
                    if (ti >= 0 && static_cast<std::size_t>(ti) < input.templates.size() &&
                        input.templates[static_cast<std::size_t>(ti)].isTransporter)
                    {
                        siteMaxCap = std::max(siteMaxCap, input.templates[static_cast<std::size_t>(ti)].loadingPlace);
                    }
                }
                if (siteMaxCap > 0)
                {
                    maxSlots += siteMaxCap;
                    allTrSiteMask.set(static_cast<std::size_t>(si));
                }
            }
        }

        void accumulateSiteMinCapperTrCost(
            const UnifiedProductionModel & mdl, std::span<const int> sites,
            std::span<const int> skipSites, OptimisticCornerStates & out)
        {
            const auto & input = Access::input(mdl);
            for (const int si : sites)
            {
                if (si < 0 || static_cast<std::size_t>(si) >= input.sites.size() ||
                    std::ranges::find(skipSites, si) != skipSites.end())
                    continue;
                MilliFunds siteMinTr = std::numeric_limits<MilliFunds>::max();
                for (const int ti : input.sites[static_cast<std::size_t>(si)].buildableTemplateIndices)
                {
                    if (ti < 0 || static_cast<std::size_t>(ti) >= input.templates.size())
                        continue;
                    const auto & t = input.templates[static_cast<std::size_t>(ti)];
                    if (!t.isTransporter || t.loadingPlace <= 0)
                        continue;
                    const MilliFunds c0 = Access::templateCostFor(mdl, si, ti, 0);
                    const MilliFunds c1 = Access::templateCostFor(mdl, si, ti, 1);
                    const MilliFunds cMin = (c0 > 0 && c1 > 0) ? std::min(c0, c1) : std::max(c0, c1);
                    if (cMin > 0)
                        siteMinTr = std::min(siteMinTr, cMin);
                }
                if (siteMinTr < out.minCapperTrCost)
                {
                    out.secondMinCapperTrCost = out.minCapperTrCost;
                    out.minCapperTrCost = siteMinTr;
                    out.minCapperTrSite = si;
                }
                else if (siteMinTr < out.secondMinCapperTrCost)
                {
                    out.secondMinCapperTrCost = siteMinTr;
                }
            }
        }

        OptimisticCornerStates buildOptimisticCornerStates(
            const UnifiedProductionModel & mdl, std::span<const int> sites,
            MilliFunds maxSpend, const GreedyTurnOutcome & base,
            std::span<const int> extraSites = {})
        {
            const auto & input = Access::input(mdl);
            const auto * fast = Access::fastPtr(mdl);
            const std::int32_t kSites =
                static_cast<std::int32_t>(sites.size() + extraSites.size());
            std::int32_t maxSlots = 0;
            DynamicBitMask allTrSiteMask = base.boughtCombatTrSiteMask;
            accumulateSiteTransportSlots(input, sites, maxSlots, allTrSiteMask);
            accumulateSiteTransportSlots(input, extraSites, maxSlots, allTrSiteMask);
            DynamicBitMask allAbsorbedE0 = base.absorbedE0StrikerMask;
            for (std::size_t ei = 0; ei < input.enemies.size(); ++ei)
                allAbsorbedE0.set(ei);

            OptimisticCornerStates out{base, base, base, base};
            const std::size_t compCnt = fast != nullptr ? fast->snap().frontCompCount : 0;
            applyOptimisticCombatBoost(
                out.directCombat, maxSpend, kSites, maxSlots, allTrSiteMask, allAbsorbedE0, compCnt);
            applyOptimisticCombatBoost(
                out.indirectCombat, maxSpend, kSites, maxSlots, allTrSiteMask, allAbsorbedE0, compCnt);
            out.indirectCombat.directVehicles += kSites;
            out.indirectCombat.naval.directCount += kSites;
            out.indirectCombat.screens.additionalBodies += kSites;

            const MilliFunds capPerSite = std::max(maxSpend, base.directCapital);
            out.screenAndTr.remainingFunds = maxSpend;
            out.screenAndTr.directCapital += capPerSite * std::max<std::int32_t>(1, kSites);
            out.screenAndTr.directVehicles += kSites;
            out.screenAndTr.combatCount += kSites;
            out.screenAndTr.indirectCount += kSites;
            out.screenAndTr.capperCount += kSites;
            out.screenAndTr.boughtCapperTransportSlots = 0;
            // Do not inflate boughtTotalCapperTransportSlots: evaluateTransportGain subtracts it from compatible cappers.
            out.screenAndTr.absorbedE0StrikerMask = allAbsorbedE0;
            out.directCombat.optimisticNoOtherEnemyCounter = true;
            out.indirectCombat.optimisticNoOtherEnemyCounter = true;
            out.screenAndTr.optimisticNoOtherEnemyCounter = true;
            out.capperUnlocked = out.screenAndTr;
            out.capperUnlocked.coverage.assign(input.enemies.size(), 1.0);
            if ((maxSlots > 0 || base.boughtCapperTransportSlots > 0) && fast != nullptr && fast->snap().transportTablesReady &&
                std::ranges::any_of(fast->snap().boughtTransportBySiteCapTmpl, [](const auto & legs) { return !legs.empty(); }))
            {
                out.paidFerryBestScreen = paidFerryBestScreenCeiling(mdl, *fast);
                out.paidFerryCaptureCeiling = paidFerryCaptureCeiling(mdl, *fast, out.paidFerryBestScreen);
                accumulateSiteMinCapperTrCost(mdl, sites, {}, out);
                accumulateSiteMinCapperTrCost(mdl, extraSites, sites, out);
            }
            return out;
        }

        MilliFunds optimisticResidualCombatCeiling(
            const UnifiedProductionModel & mdl, int siteIdx, int tmplIdx,
            std::int32_t wave, std::int32_t minStartTurn, const GreedyTurnOutcome & base,
            bool allowFerryShortcut = true, std::int32_t effCapTurns = 1)
        {
            const auto & input = Access::input(mdl);
            const auto * fast = Access::fastPtr(mdl);
            const std::int32_t H = input.horizonTurns;
            if (fast == nullptr || input.enemies.empty() || minStartTurn >= H ||
                siteIdx < 0 || tmplIdx < 0 ||
                static_cast<std::size_t>(siteIdx) >= input.sites.size() ||
                static_cast<std::size_t>(tmplIdx) >= input.templates.size())
            {
                return 0;
            }
            const auto & tmpl = input.templates[static_cast<std::size_t>(tmplIdx)];
            if (!tmpl.canCapture || !tmpl.hasWeapons || tmpl.movementPoints <= 0)
                return 0;
            const auto & sc = *fast->sc;
            const auto & snap = fast->snap();
            const std::size_t stKey =
                static_cast<std::size_t>(siteIdx) * input.templates.size() + static_cast<std::size_t>(tmplIdx);
            if (stKey >= sc.siteTmplCombatMeta.size() || stKey >= snap.dynSiteTmplCombat.size() ||
                !snap.dynSiteTmplCombat[stKey].ready)
            {
                return 0;
            }
            const auto & meta = sc.siteTmplCombatMeta[stKey];
            const auto & dyn = snap.dynSiteTmplCombat[stKey];
            const std::size_t turnBucket = static_cast<std::size_t>(
                std::clamp<std::int32_t>(wave, 0, static_cast<std::int32_t>(PROD_WAVE_BUCKETS - 1)));
            const auto & waveTargetIdxList = dyn.waveTargetIndices[turnBucket];
            if (waveTargetIdxList.empty())
                return 0;
            const bool hasFerryLegs = allowFerryShortcut &&
                ((stKey < snap.waitingTransportBySiteCapTmpl.size() && !snap.waitingTransportBySiteCapTmpl[stKey].empty()) ||
                 (stKey < snap.boughtTransportBySiteCapTmpl.size() && !snap.boughtTransportBySiteCapTmpl[stKey].empty()));
            const auto & threatsByTurn = Access::enemyThreatFromTurn(mdl);
            const auto & perTurnThreats = Access::enemyPerTurnThreat(mdl);
            const MilliFunds unitCost = Access::templateCostFor(mdl, siteIdx, tmplIdx, wave);
            const bool hasSplitAmmo = !tmpl.weaponSlotVsEnemy.empty() && (tmpl.maxAmmo1 >= 0 || tmpl.maxAmmo2 >= 0);
            const MilliFunds maxFunds = std::numeric_limits<MilliFunds>::max();
            static constexpr double MIN_RESIDUAL_HP_NORM = 1e-9;
            // Unit fires at most 1 shot per turn across t in [minStartTurn, H); each enemy's threat is paid at most once.
            struct ResidualShotToken
            {
                std::int32_t minTurn{0};
                MilliFunds value{0};
            };
            std::vector<ResidualShotToken> tokens;
            tokens.reserve(waveTargetIdxList.size() * 2);
            for (const std::uint16_t teIdx : waveTargetIdxList)
            {
                const auto & te = meta.targetableEnemies[teIdx];
                const bool skipWalkTriangle = hasFerryLegs || (wave > 0 && tmpl.futureMovementPoints > tmpl.movementPoints);
                // Without ferries or future-wave MP boosts, turn-stepped triangle inequality bounds post-capture fireTurn.
                const std::int32_t walkLb = skipWalkTriangle
                    ? minStartTurn
                    : (wave + 1 + std::max<std::int32_t>(0, te.firstMoveTurns + effCapTurns - 2));
                const std::int32_t effT = std::max({minStartTurn, walkLb, te.earliestEngage});
                if (effT >= H)
                    continue;
                const std::size_t ei = static_cast<std::size_t>(te.ei);
                if (ei >= input.enemies.size())
                    continue;
                const auto & enemy = input.enemies[ei];
                if (enemy.isProjected || enemy.hp <= 0.0 || enemy.replacementCost <= 0 || te.baseDmg <= 0.0)
                    continue;
                std::int32_t slotAmmo = tmpl.maxAmmo > 0 ? tmpl.maxAmmo : H;
                if (hasSplitAmmo && ei < tmpl.weaponSlotVsEnemy.size())
                {
                    const std::uint8_t sl = tmpl.weaponSlotVsEnemy[ei];
                    if (sl == 1)
                        slotAmmo = tmpl.maxAmmo1 > 0 ? tmpl.maxAmmo1 : H;
                    else if (sl == 2)
                        slotAmmo = tmpl.maxAmmo2 > 0 ? tmpl.maxAmmo2 : H;
                }
                const double maxDefF = std::max({
                    1.0,
                    Access::modelDefenderFactor(mdl, enemy, UNIFIED_PROD_FULL_HP),
                    Access::modelDefenderFactor(mdl, enemy, UNIFIED_NONLETHAL_MIN_REAL_HP)});
                const double shotHp = std::min(enemy.hp, (te.baseDmg * maxDefF) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                if (shotHp <= 0.0)
                    continue;
                const std::int32_t shotsToKill = static_cast<std::int32_t>(std::ceil(enemy.hp / shotHp));
                const std::int32_t maxShots = (te.openFieldMobile || te.fasterFleeingEnemy)
                    ? 1 : std::min({H - effT, slotAmmo, std::max<std::int32_t>(1, shotsToKill)});
                if (maxShots <= 0)
                    continue;
                const double perTurnThreat = ei < perTurnThreats.size() ? static_cast<double>(perTurnThreats[ei]) : 0.0;
                const double baseCov = ei < base.coverage.size() ? std::clamp(base.coverage[ei], 0.0, 1.0) : 0.0;
                const bool nonCapEnemy = !enemy.canCapture || enemy.captureRate <= 0;
                const double thrAtEff =
                    (ei < threatsByTurn.size() && effT > 0 && static_cast<std::size_t>(effT) < threatsByTurn[ei].size())
                    ? static_cast<double>(threatsByTurn[ei][static_cast<std::size_t>(effT)]) : 0.0;
                const bool canAlwaysDirectCtr = tmpl.canMoveAndFire && tmpl.minRange == 1 && tmpl.maxRange == 1 &&
                    enemy.minRange <= 1 && enemy.maxRange >= 1 && te.retDmg > 0.0 && unitCost > 0;
                const double minOurDefF = std::min({
                    1.0,
                    Access::modelUnitDefenseFactor(mdl, tmpl, 0, UNIFIED_PROD_FULL_HP),
                    Access::modelUnitDefenseFactor(mdl, tmpl, 0, UNIFIED_NONLETHAL_MIN_REAL_HP)});
                bool reliefImpossible = false;
                if (canAlwaysDirectCtr && nonCapEnemy && thrAtEff <= 0.0)
                {
                    const double afterE = std::max(0.0, enemy.hp - shotHp);
                    const double retHp = afterE > 0.0
                        ? std::min(UNIFIED_PROD_FULL_HP,
                                   (te.retDmg * (afterE / UNIFIED_PROD_FULL_HP) * minOurDefF) / UNIFIED_PROD_HP_PERCENT_PER_STEP)
                        : 0.0;
                    const double eLoss = (static_cast<double>(enemy.replacementCost) * shotHp) / UNIFIED_PROD_FULL_HP;
                    const double uLoss = (static_cast<double>(unitCost) * retHp) / UNIFIED_PROD_FULL_HP;
                    if (eLoss <= uLoss)
                        reliefImpossible = true;
                }
                double remHpPool = enemy.hp;
                for (std::int32_t s = 0; s < maxShots && remHpPool > 0.0; ++s)
                {
                    const std::int32_t t = effT + s;
                    const double dHp = std::min(remHpPool, shotHp);
                    remHpPool -= dHp;
                    const double bf = H > 0
                        ? static_cast<double>(H - std::max<std::int32_t>(0, t - 1)) / static_cast<double>(H)
                        : 1.0;
                    const double fullMat =
                        ((static_cast<double>(enemy.replacementCost) * enemy.hp) / UNIFIED_PROD_FULL_HP) * bf;
                    const double shotMat =
                        ((static_cast<double>(enemy.replacementCost) * dHp) / UNIFIED_PROD_FULL_HP) * bf;
                    const double thrT =
                        (ei < threatsByTurn.size() && t > 0 && static_cast<std::size_t>(t) < threatsByTurn[ei].size())
                        ? static_cast<double>(threatsByTurn[ei][static_cast<std::size_t>(t)]) : 0.0;
                    const double fracMat = std::min(1.0, dHp / std::max(MIN_RESIDUAL_HP_NORM, enemy.hp));
                    const double fracFull = std::min(1.0, dHp / UNIFIED_PROD_FULL_HP);
                    double thrS = 0.0;
                    double uncovThrCap = 0.0;
                    if (nonCapEnemy)
                    {
                        thrS = thrT * fracMat;
                        uncovThrCap = thrT * fracFull;
                    }
                    else if (s == 0)
                    {
                        thrS = thrT;
                        uncovThrCap = thrT;
                    }
                    const double rSlope = reliefImpossible
                        ? 0.0
                        : std::min(shotMat + thrS, thrS + perTurnThreat * bf * fracMat);
                    const double uncovThrCoeff = (nonCapEnemy || s == 0) ? thrT : 0.0;
                    const std::array testCovs{
                        baseCov,
                        1.0,
                        std::clamp(1.0 - fracMat, baseCov, 1.0),
                        std::clamp(1.0 - fracFull, baseCov, 1.0)};
                    double bestS = 0.0;
                    for (const double c : testCovs)
                    {
                        const double rem = std::max(0.0, 1.0 - c);
                        const double uMat = std::min(rem * fullMat, shotMat);
                        const double uThr = std::min(rem * uncovThrCoeff, uncovThrCap);
                        bestS = std::max(bestS, uMat + uThr + c * rSlope);
                    }
                    if (bestS > 0.0)
                    {
                        const double r = std::ceil(bestS);
                        tokens.push_back({t, r >= static_cast<double>(maxFunds) ? maxFunds : static_cast<MilliFunds>(r)});
                    }
                }
            }
            if (tokens.empty())
                return 0;
            std::ranges::sort(tokens, [](const ResidualShotToken & a, const ResidualShotToken & b) {
                if (a.value != b.value)
                    return a.value > b.value;
                return a.minTurn < b.minTurn;
            });
            std::int32_t totalAmmoCap = H;
            if (hasSplitAmmo)
            {
                const std::int32_t a1 = tmpl.maxAmmo1 > 0 ? tmpl.maxAmmo1 : H;
                const std::int32_t a2 = tmpl.maxAmmo2 > 0 ? tmpl.maxAmmo2 : H;
                totalAmmoCap = std::min(H, a1 + a2);
            }
            else if (tmpl.maxAmmo > 0)
            {
                totalAmmoCap = tmpl.maxAmmo;
            }
            std::vector<std::uint8_t> turnUsed(static_cast<std::size_t>(H), 0);
            std::int32_t shotsUsed = 0;
            __int128 sum = 0;
            for (const auto & tok : tokens)
            {
                if (shotsUsed >= totalAmmoCap)
                    break;
                for (std::int32_t t = tok.minTurn; t < H; ++t)
                {
                    if (turnUsed[static_cast<std::size_t>(t)] == 0)
                    {
                        turnUsed[static_cast<std::size_t>(t)] = 1;
                        sum += tok.value;
                        ++shotsUsed;
                        break;
                    }
                }
            }
            return static_cast<MilliFunds>(std::min<__int128>(maxFunds, sum));
        }

        void accumulateOptimisticQuoteParts(const CandidateScore & sc, OptimisticSiteItemParts & out) noexcept
        {
            out.totalUtil = std::max(out.totalUtil, sc.utility);
            const MilliFunds capExtra = std::max<MilliFunds>(0, std::max(sc.residualScreenGain, sc.residualCombatGain));
            const MilliFunds capOnly = std::max<MilliFunds>(0, sc.capperGain - capExtra);
            const MilliFunds nonCap = std::max({sc.combatGain, sc.screenGain, sc.transportGain, sc.resupplyGain});
            const MilliFunds bestRole = std::max(sc.capperGain, nonCap);
            const MilliFunds extraE0 = sc.utility > bestRole ? (sc.utility - bestRole) : 0;
            out.capOnlyUtil = std::max(out.capOnlyUtil, capOnly);
            out.capExtraUtil = std::max(out.capExtraUtil, capExtra);
            out.nonCapUtil = std::max(out.nonCapUtil, nonCap);
            out.e0Bonus = std::max(out.e0Bonus, extraE0);
        }

        std::vector<OptimisticSiteItemParts> buildOptimisticSiteItemParts(
            const UnifiedProductionModel & mdl, int siteIdx, std::int32_t wave,
            MilliFunds maxSpend, const GreedyTurnOutcome & base,
            const OptimisticCornerStates & corners)
        {
            const auto & input = Access::input(mdl);
            const auto * fast = Access::fastPtr(mdl);
            const bool hasPadE0 = wave == 0 && fast != nullptr &&
                static_cast<std::size_t>(siteIdx) < fast->siteHasE0PadEvent.size() &&
                fast->siteHasE0PadEvent[static_cast<std::size_t>(siteIdx)] != 0;
            MilliFunds padHoldPad = 0;
            if (hasPadE0 && static_cast<std::size_t>(siteIdx) < fast->snap().siteOneTurnHoldValue.size())
                padHoldPad = fast->snap().siteOneTurnHoldValue[static_cast<std::size_t>(siteIdx)];
            std::vector<OptimisticSiteItemParts> items;
            const auto & buildables = input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices;
            items.reserve(buildables.size());
            const MilliFunds fallbackChain = corners.paidFerryCaptureCeiling > corners.paidFerryBestScreen
                ? (corners.paidFerryCaptureCeiling - corners.paidFerryBestScreen) : 0;
            const bool anySingleTurnProp = std::ranges::any_of(
                input.properties, [](const auto & p) { return !p.blocked && p.singleTurnStepActivate; });
            for (const int ti : buildables)
            {
                if (ti < 0 || static_cast<std::size_t>(ti) >= input.templates.size())
                    continue;
                const MilliFunds c = Access::templateCostFor(mdl, siteIdx, ti, wave);
                if (c <= 0 || c > maxSpend)
                    continue;
                const auto & tmpl = input.templates[static_cast<std::size_t>(ti)];
                const bool noEnemies = input.enemies.empty();
                if (noEnemies && !tmpl.canCapture && !tmpl.isTransporter &&
                    (!tmpl.canResupplyUnits || input.fuelEndangeredUnits.empty()))
                {
                    continue;
                }
                OptimisticSiteItemParts part;
                part.tmplIdx = ti;
                part.cost = c;
                const bool skipBasePaidFerry = tmpl.canCapture && base.boughtCapperTransportSlots > 0 &&
                    corners.paidFerryCaptureCeiling > 0 && fast != nullptr;
                GreedyTurnOutcome baseNoPfStorage;
                const GreedyTurnOutcome & baseForQuote = [&]() -> const GreedyTurnOutcome & {
                    if (skipBasePaidFerry)
                    {
                        baseNoPfStorage = base;
                        baseNoPfStorage.boughtCapperTransportSlots = 0;
                        return baseNoPfStorage;
                    }
                    return base;
                }();
                CachedTemplateScore baseSlot;
                const bool baseOverrun = wave > 0 && fast != nullptr &&
                    Access::isSiteOverrunAt(
                        mdl, siteIdx, wave, baseForQuote.coverage,
                        ProdInternal::frontBoughtCapAt(fast->snap().siteFrontComp, siteIdx, baseForQuote.frontBoughtCap));
                accumulateOptimisticQuoteParts(
                    Access::scoreSiteTemplateIncremental(mdl, siteIdx, ti, wave, baseForQuote, baseSlot), part);
                if (baseOverrun)
                    baseSlot.validMask = 0;
                const bool keepCapAcrossSameCov = !baseOverrun && baseForQuote.boughtCapperTransportSlots == 0;
                const bool padCanVary = wave == 0 && hasPadE0;
                std::uint8_t baseKeepMask = 0;
                if (!baseOverrun)
                {
                    baseKeepMask |= CachedTemplateScore::VALID_RESUP;
                    if (!tmpl.canCapture || keepCapAcrossSameCov)
                        baseKeepMask |= CachedTemplateScore::VALID_CAP;
                    if (!tmpl.hasWeapons)
                        baseKeepMask |= CachedTemplateScore::VALID_CBT;
                    if (!tmpl.isTransporter)
                        baseKeepMask |= CachedTemplateScore::VALID_TR;
                    if (!padCanVary)
                        baseKeepMask |= CachedTemplateScore::VALID_E0;
                }
                if (noEnemies)
                {
                    // With no enemies, combat/screen/E0 are zero and screenAndTr dominates directCombat/indirectCombat/capperUnlocked.
                    CachedTemplateScore scrSlot = baseSlot;
                    scrSlot.validMask &= baseKeepMask;
                    accumulateOptimisticQuoteParts(
                        Access::scoreSiteTemplateIncremental(mdl, siteIdx, ti, wave, corners.screenAndTr, scrSlot), part);
                }
                else
                {
                    CachedTemplateScore scrSlot = baseSlot;
                    scrSlot.validMask &= baseKeepMask;
                    if (tmpl.hasWeapons || (baseOverrun && !tmpl.canCapture && !tmpl.isTransporter))
                    {
                        CachedTemplateScore dirSlot = baseSlot;
                        dirSlot.validMask &= baseKeepMask;
                        accumulateOptimisticQuoteParts(
                            Access::scoreSiteTemplateIncremental(mdl, siteIdx, ti, wave, corners.directCombat, dirSlot), part);
                        const bool isIndirect = tmpl.minRange > 1 || tmpl.maxRange > 1;
                        const bool groundChokeNonMonotone =
                            tmpl.canMoveAndFire && tmpl.minRange == 1 &&
                            ProdInternal::isGroundDomainUnit(tmpl.unitType, tmpl.bypassesGroundDefense) &&
                            Access::totalFrontDirectSlots(mdl) > 0 && base.directVehicles > 0;
                        if (tmpl.hasWeapons &&
                            (isIndirect || ProdInternal::isNavalUnitType(tmpl.unitType) || groundChokeNonMonotone))
                        {
                            CachedTemplateScore indSlot = dirSlot;
                            indSlot.validMask &= static_cast<std::uint8_t>(
                                ~(CachedTemplateScore::VALID_CBT | CachedTemplateScore::VALID_SCR));
                            accumulateOptimisticQuoteParts(
                                Access::scoreSiteTemplateIncremental(mdl, siteIdx, ti, wave, corners.indirectCombat, indSlot), part);
                        }
                        if (!baseOverrun && padCanVary)
                        {
                            scrSlot.e0 = dirSlot.e0;
                            scrSlot.validMask |= CachedTemplateScore::VALID_E0;
                        }
                    }
                    accumulateOptimisticQuoteParts(
                        Access::scoreSiteTemplateIncremental(mdl, siteIdx, ti, wave, corners.screenAndTr, scrSlot), part);
                    if (tmpl.canCapture || tmpl.isTransporter)
                    {
                        CachedTemplateScore capSlot = scrSlot;
                        if (baseOverrun)
                        {
                            capSlot.validMask = 0;
                        }
                        else
                        {
                            std::uint8_t capKeep = CachedTemplateScore::VALID_RESUP;
                            if (!tmpl.canCapture)
                                capKeep |= CachedTemplateScore::VALID_CAP;
                            if (!tmpl.hasWeapons)
                                capKeep |= CachedTemplateScore::VALID_CBT;
                            if (!tmpl.isTransporter)
                                capKeep |= CachedTemplateScore::VALID_TR;
                            if (!padCanVary)
                                capKeep |= CachedTemplateScore::VALID_E0;
                            capSlot.validMask &= capKeep;
                        }
                        accumulateOptimisticQuoteParts(
                            Access::scoreSiteTemplateIncremental(mdl, siteIdx, ti, wave, corners.capperUnlocked, capSlot), part);
                    }
                }
                if (tmpl.canCapture && corners.paidFerryCaptureCeiling > 0 && fast != nullptr)
                {
                    const bool hullAvail = (base.boughtCapperTransportSlots > 0) ||
                        (corners.minOtherCapperTrCost(siteIdx) <= maxSpend - c);
                    if (hullAvail)
                    {
                        const MilliFunds chainUb = paidFerryCaptureChainCeilingForSiteTmpl(
                            mdl, *fast, siteIdx, ti, wave, base, fallbackChain);
                        if (chainUb > 0)
                        {
                            part.capOnlyUtil = std::max(part.capOnlyUtil, chainUb);
                            part.capExtraUtil = std::max(part.capExtraUtil, corners.paidFerryBestScreen);
                            const __int128 ferryTot = static_cast<__int128>(chainUb) + corners.paidFerryBestScreen;
                            const MilliFunds siteFerryUb = static_cast<MilliFunds>(
                                std::min<__int128>(std::numeric_limits<MilliFunds>::max(), ferryTot));
                            part.totalUtil = std::max(part.totalUtil, siteFerryUb);
                        }
                    }
                }
                if (tmpl.canCapture && tmpl.hasWeapons && tmpl.movementPoints > 0 && part.capOnlyUtil > 0)
                {
                    const std::int32_t capTurns = tmpl.captureRate > 0
                        ? std::max<std::int32_t>(1, (input.capturePointsToCapture + tmpl.captureRate - 1) / tmpl.captureRate)
                        : 1;
                    const std::int32_t effCapTurns = anySingleTurnProp ? 1 : capTurns;
                    const std::int32_t minDoneTurn = wave + 1 + effCapTurns;
                    const MilliFunds resCbtUb = optimisticResidualCombatCeiling(
                        mdl, siteIdx, ti, wave, minDoneTurn, base, true, effCapTurns);
                    if (resCbtUb > part.capExtraUtil)
                    {
                        part.capExtraUtil = resCbtUb;
                        const __int128 capTot = static_cast<__int128>(part.capOnlyUtil) + part.capExtraUtil;
                        part.totalUtil = std::max(part.totalUtil, static_cast<MilliFunds>(
                            std::min<__int128>(std::numeric_limits<MilliFunds>::max(), capTot)));
                    }
                }
                if (hasPadE0)
                {
                    const auto e0Root = Access::computeE0PadOutcome(
                        mdl, siteIdx, ti, wave, base.coverage, base.absorbedE0StrikerMask);
                    const __int128 padExtra = static_cast<__int128>(padHoldPad) +
                        e0Root.enemyCounterLoss + e0Root.absorbedAltThreat;
                    part.e0Bonus = static_cast<MilliFunds>(std::min<__int128>(
                        std::numeric_limits<MilliFunds>::max(), static_cast<__int128>(part.e0Bonus) + padExtra));
                    const __int128 sum = static_cast<__int128>(part.totalUtil) + padExtra;
                    part.totalUtil = static_cast<MilliFunds>(std::min<__int128>(std::numeric_limits<MilliFunds>::max(), sum));
                }
                if (part.totalUtil > 0)
                    items.push_back(part);
            }
            return items;
        }

        std::vector<FastCache::CarryoverLpSiteHullItem> buildOptimisticSiteHullItems(
            const UnifiedProductionModel & mdl, int siteIdx, std::int32_t wave,
            MilliFunds maxSpend, const GreedyTurnOutcome & base,
            const OptimisticCornerStates & corners)
        {
            const auto parts = buildOptimisticSiteItemParts(mdl, siteIdx, wave, maxSpend, base, corners);
            std::vector<FastCache::CarryoverLpSiteHullItem> items;
            items.reserve(parts.size());
            for (const auto & p : parts)
                items.push_back({p.tmplIdx, p.cost, p.totalUtil});
            return items;
        }

        std::vector<LpSlopeSeg> buildOptimisticSiteSlopeHull(
            const UnifiedProductionModel & mdl, int siteIdx, std::int32_t wave,
            MilliFunds maxSpend, const GreedyTurnOutcome & base,
            const OptimisticCornerStates & corners)
        {
            auto items = buildOptimisticSiteHullItems(mdl, siteIdx, wave, maxSpend, base, corners);
            std::vector<FastCache::CarryoverLpSiteHullItem> hull;
            buildCarrySiteConcaveHull(0, 0, items, hull);
            return hullToSlopeSegments(hull);
        }

        void runSingleTurnExactMckpVisit(
            GreedySearchCtx & ctx, std::size_t pos, const GreedyTurnOutcome & state,
            std::span<const std::vector<LpSlopeSeg>> suffixTodaySlopes,
            GreedyTurnOutcome & exactBest, MilliFunds & exactBestScore)
        {
            if (ctx.workRemaining <= 0)
            {
                ctx.budgetExhausted = true;
                return;
            }
            --ctx.workRemaining;
            const std::size_t nSites = ctx.siteIndices.size();
            if (pos >= nSites)
            {
                const MilliFunds scVal = scoreGreedyStateValue(ctx, state);
                if (std::tie(scVal, state.remainingFunds, state.utility) >
                    std::tie(exactBestScore, exactBest.remainingFunds, exactBest.utility))
                {
                    exactBest = state;
                    exactBestScore = scVal;
                }
                return;
            }
            if (!ctx.boundsDisabled && !ctx.useCarryTail && exactBestScore >= 0)
            {
                const auto ubRem = evalLpSlopeCeiling(suffixTodaySlopes[pos], state.remainingFunds);
                if (state.utility + ubRem < exactBestScore ||
                    (ubRem <= 0 && state.utility == exactBestScore && state.remainingFunds <= exactBest.remainingFunds))
                {
                    return;
                }
            }
            const int siteIdx = ctx.siteIndices[pos];
            const auto & input = Access::input(ctx.mdl);
            const FastCache * fast = &Access::fast(ctx.mdl);
            if (fast == nullptr || static_cast<std::size_t>(siteIdx) >= fast->siteMinBuildableCost.size() ||
                state.remainingFunds >= fast->siteMinBuildableCost[static_cast<std::size_t>(siteIdx)])
            {
                std::vector<CandidateScore> scored;
                std::vector<CandidateScore> stagedTr;
                if (pos == 0)
                {
                    scored = ctx.initScores[0];
                    if (fast != nullptr && fast->snap().transportTablesReady && fast->anyCombatTransportTemplate &&
                        fast->snap().totalLiveIdleCombatTransportCount == 0 && state.combatTransportSlots == 0)
                    {
                        for (const int ti : input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices)
                        {
                            if (ti < 0 || static_cast<std::size_t>(ti) >= input.templates.size() ||
                                Access::templateCostFor(ctx.mdl, siteIdx, ti, ctx.spawnTurn) > state.remainingFunds)
                            {
                                continue;
                            }
                            const CandidateScore sc = Access::quotePurchaseReadOnly(ctx.mdl, siteIdx, ti, ctx.spawnTurn, state);
                            if (sc.utility <= 0 &&
                                canStageCombatFerryHelper(ctx.mdl, siteIdx, ti, ctx.spawnTurn, state, sc))
                            {
                                stagedTr.push_back(sc);
                            }
                        }
                    }
                }
                else
                {
                    const auto & buildables = input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices;
                    scored.reserve(buildables.size());
                    ctx.workRemaining -= static_cast<std::int64_t>(buildables.size()) * elementaryProdEvalCost(input);
                    for (const int ti : buildables)
                    {
                        if (ti < 0 || static_cast<std::size_t>(ti) >= input.templates.size() ||
                            Access::templateCostFor(ctx.mdl, siteIdx, ti, ctx.spawnTurn) > state.remainingFunds)
                        {
                            continue;
                        }
                        const CandidateScore sc = Access::quotePurchaseReadOnly(ctx.mdl, siteIdx, ti, ctx.spawnTurn, state);
                        if (sc.utility > 0)
                            scored.push_back(sc);
                        else if (canStageCombatFerryHelper(ctx.mdl, siteIdx, ti, ctx.spawnTurn, state, sc))
                            stagedTr.push_back(sc);
                    }
                }
                auto candidates = sortedPositiveCandidates(std::move(scored));
                pruneExactDominatedCandidates(ctx.mdl, siteIdx, candidates);
                sortCandidatesByEfficiency(candidates);
                for (const auto & stSc : stagedTr)
                    candidates.push_back(stSc);
                for (const auto & preSc : candidates)
                {
                    const int ti = preSc.templateIndex;
                    if (ti < 0 || static_cast<std::size_t>(ti) >= input.templates.size() ||
                        Access::templateCostFor(ctx.mdl, siteIdx, ti, ctx.spawnTurn) > state.remainingFunds)
                    {
                        continue;
                    }
                    GreedyTurnOutcome next = state;
                    CandidateScore committed = preSc;
                    const bool needsCommit = input.templates[static_cast<std::size_t>(ti)].canCapture ||
                        input.templates[static_cast<std::size_t>(ti)].isTransporter ||
                        preSc.usedCombatTransport ||
                        (preSc.role == ProductionRole::Combat && fast != nullptr &&
                         !fast->snap().guardedFerryEnemyList.empty());
                    if (needsCommit)
                    {
                        committed = quoteWithGreedyFerryWork(ctx, [&](const ProductionFerryWork * work) {
                            return Access::quotePurchase(ctx.mdl, siteIdx, ti, ctx.spawnTurn, next, true, nullptr, work);
                        });
                        if (committed.utility <= 0 &&
                            !canStageCombatFerryHelper(ctx.mdl, siteIdx, ti, ctx.spawnTurn, state, committed))
                        {
                            continue;
                        }
                    }
                    Access::advancePurchase(ctx.mdl, next, committed, siteIdx, ctx.spawnTurn);
                    runSingleTurnExactMckpVisit(
                        ctx, pos + 1, next, suffixTodaySlopes, exactBest, exactBestScore);
                }
            }
            runSingleTurnExactMckpVisit(
                ctx, pos + 1, state, suffixTodaySlopes, exactBest, exactBestScore);
        }

        void runSingleTurnExactMckp(
            GreedySearchCtx & ctx, GreedyTurnOutcome & exactBest, MilliFunds & exactBestScore)
        {
            const std::size_t nSites = ctx.siteIndices.size();
            if (nSites == 0)
                return;
            if (ctx.workRemaining <= 0)
            {
                ctx.budgetExhausted = true;
                return;
            }
            std::vector<std::vector<LpSlopeSeg>> suffixTodaySlopes(nSites + 1);
            if (!ctx.boundsDisabled && !ctx.useCarryTail)
            {
                const auto corners = buildOptimisticCornerStates(
                    ctx.mdl, ctx.siteIndices, ctx.emptyOut.remainingFunds, ctx.emptyOut);
                for (std::size_t p = nSites; p-- > 0;)
                {
                    const auto siteSegs = buildOptimisticSiteSlopeHull(
                        ctx.mdl, ctx.siteIndices[p], ctx.spawnTurn,
                        ctx.emptyOut.remainingFunds, ctx.emptyOut, corners);
                    suffixTodaySlopes[p] = mergeTwoSlopeLists(siteSegs, suffixTodaySlopes[p + 1]);
                }
                const FastCache * fastCheck = Access::fastPtr(ctx.mdl);
                if (suffixTodaySlopes[0].empty() && (fastCheck == nullptr || !fastCheck->anyCombatTransportTemplate))
                    return;
            }
            runSingleTurnExactMckpVisit(
                ctx, 0, ctx.emptyOut, suffixTodaySlopes, exactBest, exactBestScore);
        }

        struct CarryHeapEntry
        {
            MilliFunds dU{0};
            MilliFunds dC{1};
            int k{-1};
            std::uint32_t gen{0};
        };

        bool carryHeapLess(const CarryHeapEntry & a, const CarryHeapEntry & b) noexcept
        {
            const __int128 lhs = static_cast<__int128>(a.dU) * b.dC;
            const __int128 rhs = static_cast<__int128>(b.dU) * a.dC;
            if (lhs != rhs)
                return lhs < rhs;
            if (a.dU != b.dU)
                return a.dU < b.dU;
            return a.k > b.k;
        }

        void commitCarryOffer(const UnifiedProductionModel & mdl, int site, int offer, std::int32_t wave,
                              GreedyTurnOutcome & state)
        {
            std::vector<std::int32_t> claims;
            const auto purchase = Access::scoreSiteTemplate(
                mdl, site, offer, wave, Access::searchStateFromOutcome(mdl, state, site), &claims);
            // Late pad-only outcomes cannot earn positive credit. A hit can
            // leave fractional HP and still round surviving capital to zero;
            // native role selection then reserves none of its claimed gain.
            if (wave >= 2 && purchase.survivingCapital <= 0)
                return;
            if (purchase.utility <= 0 && !canStageCombatFerryHelper(mdl, site, offer, wave, state, purchase))
                return;
            if (!claims.empty())
                state.claims = std::move(claims);
            Access::advancePurchase(mdl, state, purchase, site, wave);
        }

        using CarryPriceOrder = std::vector<std::vector<std::pair<MilliFunds, std::size_t>>>;

        std::shared_ptr<const CarryPriceOrder> carryPriceOrder(
            const UnifiedProductionModel & mdl, std::span<const int> sites, std::int32_t wave)
        {
            const auto & input = Access::input(mdl);
            auto prices = std::make_shared<CarryPriceOrder>();
            prices->reserve(sites.size());
            for (const auto site : sites)
            {
                const auto & buildables = input.sites[static_cast<std::size_t>(site)].buildableTemplateIndices;
                auto & row = prices->emplace_back();
                for (std::size_t bi = 0; bi < buildables.size(); ++bi)
                {
                    const auto ti = buildables[bi];
                    if (ti >= 0 && static_cast<std::size_t>(ti) < input.templates.size())
                    {
                        const auto cost = Access::templateCostFor(mdl, site, ti, wave);
                        if (cost > 0)
                            row.emplace_back(cost, bi);
                    }
                }
                std::ranges::sort(row);
            }
            return prices;
        }

        struct CarrySlopeBuilder
        {
            const UnifiedProductionModel & mdl;
            std::span<const int> allOwnSites;
            std::int32_t wave{0};
            FastCache * fast{nullptr};
            FastCache::CarryoverLpCurve & curve;
            const GreedyTurnOutcome & initState;
            const CarryPriceOrder & prices;
            std::vector<GreedyTurnOutcome> & prefixState;
            std::vector<std::size_t> prefixOwner;
            GreedyTurnOutcome & replayBuf;
            std::vector<std::vector<CachedTemplateScore>> & siteSlots;
            std::vector<std::uint8_t> & siteHasPrevBase;
            std::vector<std::uint8_t> & sitePrevWasCur;
            std::vector<GreedyTurnOutcome> & prevActiveBase;
            GreedyTurnOutcome & prevCurState;
            std::vector<CarryHeapEntry> slopeHeap;
            std::vector<std::uint32_t> siteHullGen;
            std::vector<FastCache::CarryoverLpSiteHullItem> candBuf;
            int lastActiveSite{-1};
            bool scratchReady{false};
            bool hasPrevCurState{false};
            std::int64_t & workUsed;
            std::int64_t workBudget;

            bool chargeOneEval() noexcept
            {
                const auto cost = elementaryProdEvalCost(Access::input(mdl));
                if (cost > workBudget - workUsed)
                    return false;
                workUsed += cost;
                return true;
            }

            const GreedyTurnOutcome & prefixAt(std::size_t pos) const
            {
                return prefixState[prefixOwner[pos]];
            }

            bool updatePrefixFrom(std::size_t startIdx)
            {
                for (std::size_t j = startIdx; j < allOwnSites.size(); ++j)
                {
                    if (curve.curTmpl[j] < 0)
                    {
                        prefixOwner[j + 1] = prefixOwner[j];
                        continue;
                    }
                    if (!chargeOneEval())
                        return false;
                    prefixState[j + 1] = prefixAt(j);
                    commitCarryOffer(mdl, allOwnSites[j], curve.curTmpl[j], wave, prefixState[j + 1]);
                    prefixOwner[j + 1] = j + 1;
                }
                return true;
            }

            bool replayWithout(std::size_t excludedIdx)
            {
                replayBuf = prefixAt(excludedIdx);
                for (std::size_t j = excludedIdx + 1; j < allOwnSites.size(); ++j)
                {
                    if (curve.curTmpl[j] < 0)
                        continue;
                    if (!chargeOneEval())
                        return false;
                    commitCarryOffer(mdl, allOwnSites[j], curve.curTmpl[j], wave, replayBuf);
                }
                return true;
            }

            void pushSiteHead(std::size_t k)
            {
                const std::size_t pos = curve.siteHullPos[k];
                if (pos >= curve.siteHulls[k].size())
                    return;
                const auto & nxt = curve.siteHulls[k][pos];
                const MilliFunds dC = nxt.cost - curve.curCost[k];
                const MilliFunds dU = nxt.util - curve.curUtil[k];
                if (dC > 0 && dU > 0)
                {
                    slopeHeap.push_back({dU, dC, static_cast<int>(k), siteHullGen[k]});
                    std::push_heap(slopeHeap.begin(), slopeHeap.end(), carryHeapLess);
                }
            }

            bool restoreRootQuotes(FastCache::CarryRootQuotes & root)
            {
                if (root.sites.size() != allOwnSites.size() || !std::ranges::equal(root.sites, allOwnSites) ||
                    root.base.coverage.size() != initState.coverage.size() ||
                    root.base.threatStopTurns.size() != initState.threatStopTurns.size() ||
                    root.scores.size() != allOwnSites.size())
                    return false;
                siteSlots = root.scores;
                prevActiveBase.resize(allOwnSites.size());
                prevCurState = root.base;
                hasPrevCurState = true;
                siteHasPrevBase.assign(allOwnSites.size(), 1);
                sitePrevWasCur.assign(allOwnSites.size(), 1);
                curve.siteHulls = root.hulls;
                return true;
            }

            bool ensureScratchReady(bool initializedQuotes = false)
            {
                if (scratchReady)
                    return true;
                const auto & input = Access::input(mdl);
                const std::size_t siteCount = allOwnSites.size();
                prefixOwner.resize(siteCount + 1);
                prefixOwner[0] = 0;
                if (!updatePrefixFrom(0))
                    return false;
                if (fast != nullptr && !initializedQuotes)
                {
                    siteSlots.resize(siteCount);
                    for (std::size_t k = 0; k < siteCount; ++k)
                    {
                        const int site = allOwnSites[k];
                        siteSlots[k].assign(
                            input.sites[static_cast<std::size_t>(site)].buildableTemplateIndices.size(),
                            CachedTemplateScore{});
                    }
                    siteHasPrevBase.assign(siteCount, 0);
                    sitePrevWasCur.assign(siteCount, 0);
                    prevActiveBase.resize(siteCount);
                }
                scratchReady = true;
                return true;
            }

            bool buildSiteHullAt(std::size_t k, const IncrementalDirtyFlags * optCurDiff)
            {
                const auto & input = Access::input(mdl);
                const std::size_t siteCount = allOwnSites.size();
                const int site = allOwnSites[k];
                if (fast != nullptr && static_cast<std::size_t>(site) < fast->siteMaxBuildableCost.size() &&
                    curve.curCost[k] >= fast->siteMaxBuildableCost[static_cast<std::size_t>(site)])
                {
                    ++siteHullGen[k];
                    curve.siteHulls[k].clear();
                    curve.siteHullPos[k] = 1;
                    return true;
                }
                const auto & buildables = input.sites[static_cast<std::size_t>(site)].buildableTemplateIndices;
                const GreedyTurnOutcome & curState = prefixAt(siteCount);
                const GreedyTurnOutcome * baseForK = nullptr;
                if (curve.curTmpl[k] < 0)
                    baseForK = &curState;
                else if (curve.activeSiteCount <= 1)
                    baseForK = &initState;
                else if (static_cast<int>(k) >= lastActiveSite)
                    baseForK = &prefixAt(k);
                else
                {
                    if (!replayWithout(k))
                        return false;
                    baseForK = &replayBuf;
                }
                if (wave > 0 && fast != nullptr)
                {
                    const MilliFunds fbCap = ProdInternal::frontBoughtCapAt(
                        fast->snap().siteFrontComp, site, baseForK->frontBoughtCap);
                    if (Access::isSiteOverrunAt(mdl, site, wave, baseForK->coverage, fbCap))
                    {
                        siteHasPrevBase[k] = 0;
                        // Clearing siteHasPrevBase skips diff invalidation later, so drop stale restored slots.
                        for (auto & slot : siteSlots[k])
                            slot.validMask = 0;
                        ++siteHullGen[k];
                        curve.siteHulls[k].clear();
                        curve.siteHullPos[k] = 1;
                        return true;
                    }
                }
                candBuf.clear();
                if (fast != nullptr)
                {
                    bool anyDirtyOrCold = siteHasPrevBase[k] == 0;
                    if (siteHasPrevBase[k] != 0)
                    {
                        const IncrementalDirtyFlags localDiff =
                            (curve.curTmpl[k] < 0 && sitePrevWasCur[k] != 0 && optCurDiff != nullptr)
                                ? *optCurDiff
                                : Access::computeStateDiff(
                                      mdl, (sitePrevWasCur[k] != 0) ? prevCurState : prevActiveBase[k], *baseForK);
                        const DynamicBitMask bMask = Access::makeCombatBoardMask(
                            baseForK->combatTransportSlots, baseForK->boughtCombatTransportSlots,
                            baseForK->boughtCombatTrSiteMask);
                        for (const auto & [cost, bi] : prices[k])
                        {
                            if (cost <= curve.curCost[k])
                                continue;
                            const int ti = buildables[bi];
                            const auto clr = Access::dirtyComponentMask(mdl, site, ti, wave, localDiff, bMask);
                            if ((siteSlots[k][bi].validMask & clr) != 0)
                            {
                                siteSlots[k][bi].validMask &= ~clr;
                                anyDirtyOrCold = true;
                            }
                            else if (siteSlots[k][bi].validMask != CachedTemplateScore::VALID_ALL)
                            {
                                anyDirtyOrCold = true;
                            }
                        }
                    }
                    if (curve.curTmpl[k] < 0)
                    {
                        siteHasPrevBase[k] = 1;
                        sitePrevWasCur[k] = 1;
                    }
                    else
                    {
                        prevActiveBase[k] = *baseForK;
                        siteHasPrevBase[k] = 1;
                        sitePrevWasCur[k] = 0;
                    }
                    // Clean quotes give the same hull. If this site previously
                    // advanced, the remaining hull is its suffix at the selected
                    // vertex, which is also the hull rooted at that vertex.
                    if (!anyDirtyOrCold)
                        return true;
                    const bool prevSkip = fast->skipClaimedCopy;
                    fast->skipClaimedCopy = true;
                    for (const auto & [c, bi] : prices[k])
                    {
                        const int ti = buildables[bi];
                        if (c <= curve.curCost[k])
                            continue;
                        auto & slot = siteSlots[k][bi];
                        if (slot.validMask != CachedTemplateScore::VALID_ALL)
                        {
                            if (!chargeOneEval())
                            {
                                fast->skipClaimedCopy = prevSkip;
                                return false;
                            }
                            Access::scoreSiteTemplateIncremental(mdl, site, ti, wave, *baseForK, slot);
                        }
                        if (slot.finalized.utility > curve.curUtil[k])
                            candBuf.push_back({ti, c, slot.finalized.utility});
                    }
                    fast->skipClaimedCopy = prevSkip;
                }
                else
                {
                    for (const auto & [c, bi] : prices[k])
                    {
                        const int ti = buildables[bi];
                        if (c <= curve.curCost[k])
                            continue;
                        if (!chargeOneEval())
                            return false;
                        const MilliFunds u = Access::quotePurchaseReadOnly(mdl, site, ti, wave, *baseForK).utility;
                        if (u > curve.curUtil[k])
                            candBuf.push_back({ti, c, u});
                    }
                }
                ++siteHullGen[k];
                curve.siteHullPos[k] = 1;
                // Prices already form a sorted stream. Walk the clean and
                // refreshed quotes together to rebuild only this hull.
                buildOrderedCarrySiteHull(curve.curCost[k], curve.curUtil[k], candBuf, curve.siteHulls[k]);
                pushSiteHead(k);
                return true;
            }
        };

        bool lookupCarryCoverageReadMask(const UnifiedProductionModel & mdl,
                                         std::span<const int> sites, std::int32_t wave,
                                         DynamicBitMask & outMask)
        {
            const auto & input = Access::input(mdl);
            auto * fast = const_cast<FastCache *>(Access::fastPtr(mdl));
            if (fast == nullptr || input.disableSearchBounds)
                return false;
            for (const auto & row : fast->carryCoverageReads)
            {
                if (row.wave == wave && std::ranges::equal(row.sites, sites))
                {
                    if (row.observesAll)
                        return false;
                    outMask = row.observed;
                    return true;
                }
            }
            const auto & snap = fast->snap();
            DynamicBitMask observed = snap.guardedFerryEnemyMask;
            observed.orWith(snap.hqGuardEnemyMask);
            observed.orWith(fast->neutralContestEnemyMask);
            observed.orWith(snap.capperDoomEnemyMask);
            bool observesAll = false;
            const auto bucket = static_cast<std::size_t>(std::clamp<std::int32_t>(wave, 0, PROD_WAVE_BUCKETS - 1));
            for (const int site : sites)
            {
                const auto sIdx = static_cast<std::size_t>(site);
                if (sIdx < snap.siteOverrunTurn.size() && snap.siteOverrunTurn[sIdx] <= wave &&
                    sIdx < snap.siteOverrunEnemies.size())
                    for (const auto ei : snap.siteOverrunEnemies[sIdx])
                        observed.set(ei);
                if (sIdx < fast->siteHasE0PadEvent.size() && fast->siteHasE0PadEvent[sIdx] != 0)
                {
                    observed.orWith(fast->sc->siteE0StrikerMask[sIdx]);
                    if (wave == 1)
                        observed.orWith(fast->sc->siteE1CapperMask[sIdx]);
                }
                for (const int ti : input.sites[sIdx].buildableTemplateIndices)
                {
                    if (ti < 0 || static_cast<std::size_t>(ti) >= input.templates.size())
                        continue;
                    const auto tIdx = static_cast<std::size_t>(ti);
                    const auto & unit = input.templates[tIdx];
                    const auto key = sIdx * input.templates.size() + tIdx;
                    if (unit.isTransporter && key < snap.transportBySiteTmpl.size())
                        observed.orWith(snap.transportBySiteTmpl[key].combatCovMask);
                    if (unit.canMoveAndFire && unit.movementPoints > 0 && !unit.ignoresCollision &&
                        tIdx < fast->groundEnemyStrikersByTmpl.size() && fast->groundEnemyStrikersByTmpl[tIdx] > 0)
                        observed.orWith(fast->liveGroundMobileMask);
                    if (!unit.hasWeapons || unit.movementPoints <= 0)
                        continue;
                    const bool canBoard = snap.transportTablesReady &&
                        ((key < snap.waitingTransportCombatBySiteTmpl.size() &&
                          !snap.waitingTransportCombatBySiteTmpl[key].empty()) ||
                         (key < snap.boughtTransportCombatBySiteTmpl.size() &&
                          !snap.boughtTransportCombatBySiteTmpl[key].empty()));
                    if (canBoard)
                    {
                        if (key >= snap.boardCombatCovMask.size() || !snap.boardCombatCovMask[key].any())
                        {
                            observesAll = true;
                            break;
                        }
                        observed.orWith(snap.boardCombatCovMask[key]);
                    }
                    if (Access::combatMoveTurns(mdl)[sIdx][tIdx] >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    if (key >= snap.dynSiteTmplCombat.size() || !snap.dynSiteTmplCombat[key].ready)
                    {
                        // The next query may have completed native prewarming.
                        return false;
                    }
                    const auto & combat = snap.dynSiteTmplCombat[key];
                    observed.orWith(combat.activeCovMaskUnion[bucket]);
                    for (const auto ei : combat.waveStopEnemyIds[bucket])
                        observed.set(ei);
                }
                if (observesAll)
                    break;
            }
            if (fast->carryCoverageReads.size() >= PROD_CARRY_COV_READS_MAX_ENTRIES)
                fast->carryCoverageReads.clear();
            if (!observesAll)
                outMask = observed;
            fast->carryCoverageReads.push_back(
                {wave, std::vector<int>(sites.begin(), sites.end()), std::move(observed), observesAll});
            return !observesAll;
        }

        const DynamicBitMask * buildFutureCarryCoverageReadMask(
            const UnifiedProductionModel & mdl, std::span<const int> sites,
            std::int32_t startWave, DynamicBitMask & outMask)
        {
            const auto & input = Access::input(mdl);
            const auto * fast = Access::fastPtr(mdl);
            if (fast == nullptr || input.disableSearchBounds)
                return nullptr;
            if (!lookupCarryCoverageReadMask(mdl, sites, startWave, outMask))
                return nullptr;
            const bool needWave2 = startWave < 2 && input.horizonTurns > MIN_HORIZON_FOR_WAVE2_SPAWN;
            if (needWave2)
            {
                DynamicBitMask m2;
                if (!lookupCarryCoverageReadMask(mdl, sites, 2, m2))
                    return nullptr;
                outMask.orWith(m2);
            }
            const auto & snap = fast->snap();
            for (const int site : sites)
            {
                const auto sIdx = static_cast<std::size_t>(site);
                if (sIdx < snap.siteOverrunTurn.size() &&
                    snap.siteOverrunTurn[sIdx] < input.horizonTurns - 1 &&
                    sIdx < snap.siteOverrunEnemies.size())
                {
                    for (const auto ei : snap.siteOverrunEnemies[sIdx])
                        outMask.set(ei);
                }
            }
            return &outMask;
        }

        DynamicBitMask keepLiveFerrySeats(const DynamicBitMask & seats, std::int32_t liveSlotCount)
        {
            DynamicBitMask out;
            const std::size_t nLive = liveSlotCount > 0 ? static_cast<std::size_t>(liveSlotCount) : 0;
            for (std::size_t b = 0; b < nLive; ++b)
            {
                if (seats.test(b))
                    out.set(b);
            }
            return out;
        }

        const FastCache::CarryoverLpCurve & ensureWaveCarryoverCurve(
            const UnifiedProductionModel & mdl, std::span<const int> allOwnSites,
            const GreedyTurnOutcome & postWave, std::int32_t wave, MilliFunds targetFunds,
            FastCache::CarryoverLpCurve & localCurve,
            std::int64_t & workUsed, std::int64_t workBudget, bool & interrupted,
            const DynamicBitMask * observed, std::int64_t rootLane = 0)
        {
            const auto & input = Access::input(mdl);
            FastCache * fast = const_cast<FastCache *>(&Access::fast(mdl));
            const bool profOn = fast != nullptr && fast->prof.enabled;
            const std::size_t siteCount = allOwnSites.size();
            FastCache::CarryoverLpCurve * curvePtr = &localCurve;
            std::span<const std::int32_t> datedClaims = postWave.claims;
            std::span<const double> datedCoverage = postWave.coverage;
            std::span<const std::int32_t> datedStops = postWave.threatStopTurns;
            if (fast != nullptr)
            {
                if (observed != nullptr)
                {
                    auto & coverage = fast->scratchDatedCoverage;
                    auto & stops = fast->scratchDatedStops;
                    coverage.assign(datedCoverage.begin(), datedCoverage.end());
                    stops.assign(datedStops.begin(), datedStops.end());
                    for (std::size_t i = 0; i < coverage.size(); ++i)
                        if (!observed->test(i))
                            coverage[i] = 0.0;
                    for (std::size_t i = 0; i < stops.size(); ++i)
                        if (!observed->test(i))
                            stops[i] = input.horizonTurns;
                    datedCoverage = coverage;
                    datedStops = stops;
                }
                if (wave > 0 && !allOwnSites.empty())
                {
                    bool allOverrun = true;
                    for (const int s : allOwnSites)
                    {
                        if (!Access::isSiteOverrunAt(mdl, s, wave, datedCoverage, 0))
                        {
                            allOverrun = false;
                            break;
                        }
                    }
                    if (allOverrun)
                    {
                        // frontBoughtCap resets to 0 each wave, so an all-overrun wave can never score.
                        localCurve = {};
                        localCurve.exhausted = true;
                        localCurve.solvedUpTo = std::numeric_limits<MilliFunds>::max();
                        return localCurve;
                    }
                }
                auto & covBits = fast->scratchCoverageBits;
                covBits.resize(datedCoverage.size());
                std::ranges::transform(datedCoverage, covBits.begin(), [](double value) {
                    return std::bit_cast<std::uint64_t>(value);
                });
                if (!input.disableSearchBounds)
                {
                    auto & normalized = fast->scratchDatedClaims;
                    normalized.resize(datedClaims.size());
                    const bool canClampWalkFloor = !fast->anyTransportTemplate &&
                        fast->snap().totalWaitingLiveTransportSlots <= 0 &&
                        fast->snap().guardedFerryEnemyList.empty() &&
                        std::ranges::none_of(input.templates, [](const auto & t) {
                            return t.canCapture && t.futureMovementPoints > t.movementPoints;
                        });
                    for (std::size_t i = 0; i < datedClaims.size(); ++i)
                    {
                        const std::int32_t claim = datedClaims[i];
                        if (claim <= 0)
                        {
                            normalized[i] = claim;
                            continue;
                        }
                        std::int32_t floorT = wave;
                        if (canClampWalkFloor && i < input.properties.size() &&
                            i < fast->ownSiteCapperWalkFloorBase.size() &&
                            !input.properties[i].singleTurnStepActivate)
                        {
                            const std::int32_t wf = fast->ownSiteCapperWalkFloorBase[i];
                            floorT = wf >= UNIFIED_PROD_UNREACHABLE_TURNS
                                ? input.horizonTurns
                                : std::min<std::int32_t>(input.horizonTurns, wave + wf - 1);
                            if (i < fast->indirectZoneMinMoveByProp.size() &&
                                fast->indirectZoneMinMoveByProp[i] < UNIFIED_PROD_UNREACHABLE_TURNS)
                            {
                                // Indirect zone denial compares claim against arrival - 1 = wave + 1 + moveTurn.
                                const std::int32_t zoneFloor = static_cast<std::int32_t>(std::min<std::int64_t>(
                                    input.horizonTurns,
                                    static_cast<std::int64_t>(wave) + 1 + fast->indirectZoneMinMoveByProp[i]));
                                floorT = std::min(floorT, zoneFloor);
                            }
                        }
                        normalized[i] = claim < floorT ? floorT : claim;
                    }
                    datedClaims = normalized;
                }
                auto & stopKey = fast->scratchStopTurns;
                stopKey.assign(datedStops.begin(), datedStops.end());
                appendCoveredReliefKey(stopKey, postWave.coveredRelief, observed);
                if (wave == 0)
                    appendBoughtDeterrentsKey(stopKey, postWave.boughtDeterrents);
                const std::int32_t normCombatCnt =
                    (postWave.directCapital > 0 || postWave.combatCount > 0 || input.totalFriendlyCombatCapital > 0) ? 1 : 0;
                const std::int32_t normCapperCnt =
                    (fast->anyTransportTemplate || fast->snap().totalWaitingLiveTransportSlots > 0)
                        ? postWave.capperCount : 0;
                const std::int32_t waveBoughtCapperSlots = (wave > 0) ? 0 : postWave.boughtCapperTransportSlots;
                const DynamicBitMask waveFerrySeats = (wave > 0 && fast->snap().transportTablesReady)
                    ? keepLiveFerrySeats(postWave.capperFerrySeatState, fast->snap().totalWaitingLiveTransportSlots)
                    : postWave.capperFerrySeatState;
                static const DynamicBitMask emptyCarryMask;
                const NavalState normNaval = normalizeCacheNaval(fast, postWave.naval);
                const DynamicBitMaskView normAbsorbedE0 =
                    wave > 0 ? emptyCarryMask.view() : postWave.absorbedE0StrikerMask.view();
                const FastCache::CarryoverLpKeyView view{
                    wave, postWave.directCapital, postWave.directVehicles, normCombatCnt,
                    postWave.screens.additionalBodies, postWave.screens.assignedVehicles,
                    postWave.indirectCount, normCapperCnt, normNaval, false,
                    postWave.combatTransportSlots, postWave.boughtCombatTransportSlots,
                    waveBoughtCapperSlots, postWave.boughtTotalCapperTransportSlots,
                    postWave.boughtCombatTrSiteMask.view(), postWave.supportReservationMask.view(),
                    waveFerrySeats.view(), normAbsorbedE0,
                    allOwnSites, covBits, datedClaims, stopKey, {}};
                // Wave > 0 clears bought ferry boardings/slots so the carryover curve is invariant to wave-0 collision relaxation.
                const bool useCarryCache = (wave > 0) || !fast->relaxPaidFerryPassengerCollisions;
                auto it = useCarryCache ? fast->carryoverLpCache.find(view) : fast->carryoverLpCache.end();
                if (useCarryCache && it == fast->carryoverLpCache.end() && fast->masterCarryReadCache != nullptr)
                {
                    if (const auto mIt = fast->masterCarryReadCache->carryoverLpCache.find(view);
                        mIt != fast->masterCarryReadCache->carryoverLpCache.end() &&
                        (mIt->second.exhausted || targetFunds <= mIt->second.solvedUpTo))
                    {
                        if (profOn)
                            ++fast->prof.carryHit;
                        return mIt->second;
                    }
                }
                if (!useCarryCache)
                {
                    curvePtr = &localCurve;
                }
                else
                {
                    if (it == fast->carryoverLpCache.end())
                    {
                        if (fast->carryoverLpCache.size() >= PROD_CARRY_CACHE_MAX_ENTRIES)
                        {
                            fast->carryoverLpCache.clear();
                            fast->carrySiteArena.clear();
                            fast->carryCovArena.clear();
                            fast->carryClaimsArena.clear();
                            fast->carryStopArena.clear();
                            fast->carryFrontCapArena.clear();
                        }
                        FastCache::CarryoverLpKey key;
                        key.nextWave = view.nextWave;
                        key.directCapital = view.directCapital;
                        key.directVehicles = view.directVehicles;
                        key.combatCount = view.combatCount;
                        key.screenBodies = view.screenBodies;
                        key.screenVehicles = view.screenVehicles;
                        key.indirectCount = view.indirectCount;
                        key.capperCount = view.capperCount;
                        key.naval = view.naval;
                        key.projectedClaims = view.projectedClaims;
                        key.combatTransportSlots = view.combatTransportSlots;
                        key.boughtCombatTransportSlots = view.boughtCombatTransportSlots;
                        key.boughtCapperTransportSlots = view.boughtCapperTransportSlots;
                        key.boughtTotalCapperTransportSlots = view.boughtTotalCapperTransportSlots;
                        key.boughtCombatTrSiteMask = DynamicBitMask::fromView(view.boughtCombatTrSiteMask);
                        key.supportReservationMask = DynamicBitMask::fromView(view.supportReservationMask);
                        key.capperFerrySeatState = DynamicBitMask::fromView(view.capperFerrySeatState);
                        key.absorbedE0StrikerMask = DynamicBitMask::fromView(view.absorbedE0StrikerMask);
                        key.sitesSpan = appendToArena(fast->carrySiteArena, view.sites);
                        key.covSpan = appendToArena(fast->carryCovArena, view.coverageBits);
                        key.claimsSpan = appendToArena(fast->carryClaimsArena, view.claims);
                        key.stopSpan = appendToArena(fast->carryStopArena, view.threatStopTurns);
                        key.frontCapSpan = appendToArena(fast->carryFrontCapArena, view.frontBoughtCap);
                        it = fast->carryoverLpCache.emplace(std::move(key), FastCache::CarryoverLpCurve{}).first;
                    }
                    curvePtr = &it->second;
                }
            }
            const auto abortCurve = [&]() -> const FastCache::CarryoverLpCurve & {
                // Drop partially refreshed hulls. Keep the empty entry so
                // its key still counts toward eviction of the backing arenas.
                *curvePtr = {};
                interrupted = true;
                return localCurve;
            };
            auto & curve = *curvePtr;
            if (profOn)
            {
                if (!curve.exhausted && targetFunds > curve.solvedUpTo)
                    ++fast->prof.carryMiss;
                else
                    ++fast->prof.carryHit;
            }
            if (!curve.exhausted && targetFunds > curve.solvedUpTo)
            {
                if (curve.curTmpl.size() != siteCount)
                {
                    curve.curTmpl.assign(siteCount, -1);
                    curve.curCost.assign(siteCount, 0);
                    curve.curUtil.assign(siteCount, 0);
                    curve.siteHulls.clear();
                    curve.siteHullPos.clear();
                    curve.pendingRepriceSite.reset();
                    curve.activeSiteCount = 0;
                    curve.spent = 0;
                }
                GreedyTurnOutcome initState = postWave;
                if (wave > 0)
                {
                    initState.boughtCapperTransportSlots = 0;
                    initState.ferryBoardings.clear();
                    initState.absorbedE0StrikerMask = {};
                    if (fast != nullptr && fast->snap().transportTablesReady)
                    {
                        initState.capperFerrySeatState = keepLiveFerrySeats(
                            initState.capperFerrySeatState, fast->snap().totalWaitingLiveTransportSlots);
                    }
                }
                initState.claims.assign(datedClaims.begin(), datedClaims.end());
                initState.coverage.assign(datedCoverage.begin(), datedCoverage.end());
                initState.threatStopTurns.assign(datedStops.begin(), datedStops.end());
                if (observed)
                    std::erase_if(initState.coveredRelief, [&](const auto & band) { return !observed->test(band.enemyIdx); });
                initState.utility = 0;
                // Portfolio quote physics never reads this wallet. Its
                // negative balance records the actual committed debit.
                initState.remainingFunds = 0;
                initState.frontBoughtCap.assign(fast != nullptr ? fast->snap().frontCompCount : 0, 0);
                std::vector<GreedyTurnOutcome> localPrefix;
                GreedyTurnOutcome localReplay;
                std::vector<std::vector<CachedTemplateScore>> localSlots;
                std::vector<std::uint8_t> localHasPrevBase;
                std::vector<std::uint8_t> localPrevWasCur;
                std::vector<GreedyTurnOutcome> localPrevBase;
                GreedyTurnOutcome localPrevCurState;
                auto & prefixState = fast != nullptr ? fast->scratchCarryPrefix : localPrefix;
                prefixState.resize(siteCount + 1);
                prefixState[0] = initState;
                // Keep the comparable deferred, ordinary and continuation
                // roots distinct. A settled tail at this date must not evict
                // the ordinary-prefix base reused by the next portfolio.
                const auto laneIndex = static_cast<__int128>(rootLane) * input.horizonTurns + wave;
                const bool canWarmRoot = fast != nullptr && ((wave > 0) || !fast->relaxPaidFerryPassengerCollisions) &&
                    !input.disableSearchBounds &&
                    laneIndex >= 0 && laneIndex <= std::numeric_limits<std::int32_t>::max();
                const auto laneKey = canWarmRoot ? static_cast<std::int32_t>(laneIndex) : 0;
                FastCache::CarryRootQuotes * previous = nullptr;
                if (canWarmRoot)
                {
                    const auto it = fast->carryRootQuotes.find(laneKey);
                    if (it != fast->carryRootQuotes.end() && std::ranges::equal(it->second.sites, allOwnSites))
                        previous = &it->second;
                }
                const auto priceOrder = previous != nullptr ? previous->priceOrder : carryPriceOrder(mdl, allOwnSites, wave);
                CarrySlopeBuilder builder{
                    mdl, allOwnSites, wave, fast, curve, initState, *priceOrder,
                    prefixState, {},
                    fast != nullptr ? fast->scratchCarryReplay : localReplay,
                    fast != nullptr ? fast->scratchCarrySlots : localSlots,
                    fast != nullptr ? fast->scratchCarryHasPrevBase : localHasPrevBase,
                    fast != nullptr ? fast->scratchCarryPrevWasCur : localPrevWasCur,
                    fast != nullptr ? fast->scratchCarryPrevBase : localPrevBase,
                    fast != nullptr ? fast->scratchCarryPrevCurState : localPrevCurState,
                    {}, std::vector<std::uint32_t>(siteCount, 0), {}, -1, false, false, workUsed, workBudget};
                builder.slopeHeap.reserve(siteCount * 2);
                for (int j = static_cast<int>(siteCount) - 1; j >= 0; --j)
                {
                    if (curve.curTmpl[static_cast<std::size_t>(j)] >= 0)
                    {
                        builder.lastActiveSite = j;
                        break;
                    }
                }
                if (curve.siteHulls.size() != siteCount)
                {
                    curve.siteHulls.resize(siteCount);
                    curve.siteHullPos.assign(siteCount, 1);
                    if (previous != nullptr && !builder.restoreRootQuotes(*previous))
                        previous = nullptr;
                    if (!builder.ensureScratchReady(previous != nullptr))
                        return abortCurve();
                    const auto dirty = previous != nullptr
                        ? Access::computeStateDiff(mdl, previous->base, initState) : IncrementalDirtyFlags{};
                    for (std::size_t k = 0; k < siteCount; ++k)
                    {
                        if (!builder.buildSiteHullAt(k, previous != nullptr ? &dirty : nullptr))
                            return abortCurve();
                        // A clean row has kept its earlier hull, so publish
                        // its head alongside any heads rebuilt above.
                        if (previous != nullptr && builder.siteHullGen[k] == 0)
                            builder.pushSiteHead(k);
                    }
                    if (canWarmRoot)
                    {
                        fast->carryRootQuotes.insert_or_assign(laneKey, FastCache::CarryRootQuotes{
                            std::vector<int>(allOwnSites.begin(), allOwnSites.end()), initState,
                            builder.siteSlots, curve.siteHulls, priceOrder});
                    }
                }
                else if (curve.pendingRepriceSite.has_value())
                {
                    // The previous budget stopped after this choice. Reprice its
                    // peers against the committed prefix before extending the curve.
                    const std::size_t chosenSite = *curve.pendingRepriceSite;
                    if (!builder.ensureScratchReady())
                        return abortCurve();
                    for (std::size_t k = 0; k < siteCount; ++k)
                    {
                        if (k == chosenSite)
                            builder.pushSiteHead(k);
                        else if (!builder.buildSiteHullAt(k, nullptr))
                            return abortCurve();
                    }
                    curve.pendingRepriceSite.reset();
                }
                else
                {
                    for (std::size_t k = 0; k < siteCount; ++k)
                        builder.pushSiteHead(k);
                }

                while (curve.spent < targetFunds)
                {
                    int bestK = -1;
                    while (!builder.slopeHeap.empty())
                    {
                        std::pop_heap(builder.slopeHeap.begin(), builder.slopeHeap.end(), carryHeapLess);
                        const CarryHeapEntry top = builder.slopeHeap.back();
                        builder.slopeHeap.pop_back();
                        const std::size_t uk = static_cast<std::size_t>(top.k);
                        if (top.gen == builder.siteHullGen[uk] && curve.siteHullPos[uk] < curve.siteHulls[uk].size())
                        {
                            bestK = top.k;
                            break;
                        }
                    }
                    if (bestK < 0)
                    {
                        curve.exhausted = true;
                        break;
                    }
                    const std::size_t bk = static_cast<std::size_t>(bestK);
                    const auto chosen = curve.siteHulls[bk][curve.siteHullPos[bk]++];
                    const MilliFunds bestDC = chosen.cost - curve.curCost[bk];
                    // Once an upgrade exceeds representable cash, no caller
                    // can afford that segment or any continuation through it.
                    if (bestDC > std::numeric_limits<MilliFunds>::max() - curve.spent)
                    {
                        curve.exhausted = true;
                        break;
                    }
                    const MilliFunds nextSpent = curve.spent + bestDC;
                    curve.prices.push_back(nextSpent);
                    if (curve.curTmpl[bk] < 0)
                        ++curve.activeSiteCount;
                    curve.curTmpl[bk] = chosen.tmplIdx;
                    curve.curCost[bk] = chosen.cost;
                    curve.curUtil[bk] = chosen.util;
                    curve.spent = nextSpent;
                    curve.solvedUpTo = nextSpent;
                    if (!builder.ensureScratchReady())
                        return abortCurve();
                    if (fast != nullptr)
                    {
                        builder.prevCurState = builder.prefixAt(siteCount);
                        builder.hasPrevCurState = true;
                        if (builder.sitePrevWasCur[bk] != 0)
                        {
                            builder.prevActiveBase[bk] = builder.prevCurState;
                            builder.sitePrevWasCur[bk] = 0;
                        }
                    }
                    if (bestK > builder.lastActiveSite)
                        builder.lastActiveSite = bestK;
                    if (!builder.updatePrefixFrom(bk))
                        return abortCurve();
                    const auto & realized = builder.prefixAt(siteCount);
                    // Every stored vertex is the best realized whole plan at
                    // this nominal threshold. An earlier equal witness wins
                    // unless this one commits less actual cash.
                    // Tomorrow's forecast compares each whole endpoint.
                    // For greedy later waves only direct-score record highs
                    // can be selected by the settled slope policy.
                    const auto curEndpoints = curve.endpoints();
                    const bool record = wave == 1 ? realized.remainingFunds < 0 :
                        realized.utility > 0 && (curEndpoints.empty() ||
                        std::tie(realized.utility, realized.remainingFunds) >
                        std::tie(curEndpoints.back().outcome.utility, curEndpoints.back().outcome.remainingFunds));
                    if (record)
                    {
                        curve.ensureEndpoints().push_back({nextSpent, realized});
                    }
                    if (nextSpent >= targetFunds)
                    {
                        curve.pendingRepriceSite = bk;
                        break;
                    }
                    builder.pushSiteHead(bk);
                    const IncrementalDirtyFlags curDiff =
                        (fast != nullptr && builder.hasPrevCurState)
                            ? Access::computeStateDiff(mdl, builder.prevCurState, realized)
                            : IncrementalDirtyFlags{};
                    for (std::size_t k = 0; k < siteCount; ++k)
                    {
                        if (k != bk && !builder.buildSiteHullAt(k, builder.hasPrevCurState ? &curDiff : nullptr))
                            return abortCurve();
                    }
                }
            }
            return curve;
        }

        GreedyTurnOutcome carryPortfolioAt(const FastCache::CarryoverLpCurve & curve,
                                          const GreedyTurnOutcome & state, MilliFunds funds, std::int32_t wave,
                                          const DynamicBitMask * observed)
        {
            const auto endpoints = curve.endpoints();
            const auto end = std::ranges::upper_bound(endpoints, funds, {},
                                                       &FastCache::CarryoverLpEndpoint::nominalCost);
            if (end == endpoints.begin())
            {
                auto defer = state;
                defer.utility = 0;
                defer.remainingFunds = funds;
                return defer;
            }
            auto winner = std::prev(end);
            if (wave == 1)
                winner = std::max_element(endpoints.begin(), end, [](const auto & a, const auto & b) {
                    return std::tie(a.outcome.utility, a.outcome.remainingFunds) <
                        std::tie(b.outcome.utility, b.outcome.remainingFunds);
                });
            if (winner->outcome.utility <= 0)
            {
                auto defer = state;
                defer.utility = 0;
                defer.remainingFunds = funds;
                return defer;
            }
            auto chosen = winner->outcome;
            chosen.remainingFunds += funds;
            // Sub-floor claims cannot be advanced by a new build; recover real dates for scheduled income.
            for (std::size_t i = 0; i < chosen.claims.size() && i < state.claims.size(); ++i)
                if (state.claims[i] > 0)
                    chosen.claims[i] = std::min(chosen.claims[i], state.claims[i]);
            if (observed != nullptr)
            {
                for (std::size_t i = 0; i < chosen.coverage.size() && i < state.coverage.size(); ++i)
                    if (!observed->test(i))
                        chosen.coverage[i] = state.coverage[i];
                for (std::size_t i = 0; i < chosen.threatStopTurns.size() && i < state.threatStopTurns.size(); ++i)
                    if (!observed->test(i))
                        chosen.threatStopTurns[i] = state.threatStopTurns[i];
                std::vector<CoveredReliefBand> unread;
                std::ranges::copy_if(state.coveredRelief, std::back_inserter(unread),
                    [&](const auto & band) { return !observed->test(band.enemyIdx); });
                if (!unread.empty())
                {
                    std::vector<CoveredReliefBand> merged;
                    merged.reserve(chosen.coveredRelief.size() + unread.size());
                    std::ranges::merge(chosen.coveredRelief, unread, std::back_inserter(merged), {},
                                       &CoveredReliefBand::enemyIdx, &CoveredReliefBand::enemyIdx);
                    chosen.coveredRelief = std::move(merged);
                }
            }
            return chosen;
        }

        enum class SpawnCanonTier : std::uint8_t
        {
            Transport = 0,
            Direct = 1,
            Capper = 2,
            Indirect = 3,
            Other = 4
        };

        SpawnCanonTier spawnCanonTierOf(const ProductionUnitTemplate & t) noexcept
        {
            if (t.isTransporter)
                return SpawnCanonTier::Transport;
            if (t.hasWeapons && t.canMoveAndFire && !t.canCapture)
                return SpawnCanonTier::Direct;
            if (t.canCapture)
                return SpawnCanonTier::Capper;
            if (t.hasWeapons && !t.canMoveAndFire && !t.canCapture)
                return SpawnCanonTier::Indirect;
            return SpawnCanonTier::Other;
        }

        bool compareCanonSiteOrderPair(
            const UnifiedProductionModel & mdl, const std::vector<MilliFunds> & rootUtilBySiteTmpl,
            std::size_t nRootTmpls, std::span<const std::pair<int, int>> localOrderSiteTmpl,
            std::size_t a, std::size_t b)
        {
            const auto & input = Access::input(mdl);
            const auto [sa, ta] = localOrderSiteTmpl[a];
            const auto [sb, tb] = localOrderSiteTmpl[b];
            const SpawnCanonTier tierA = spawnCanonTierOf(input.templates[static_cast<std::size_t>(ta)]);
            const SpawnCanonTier tierB = spawnCanonTierOf(input.templates[static_cast<std::size_t>(tb)]);
            const MilliFunds costA = (tierA == SpawnCanonTier::Direct || tierA == SpawnCanonTier::Indirect)
                ? -Access::templateCostFor(mdl, sa, ta, 0) : 0;
            const MilliFunds costB = (tierB == SpawnCanonTier::Direct || tierB == SpawnCanonTier::Indirect)
                ? -Access::templateCostFor(mdl, sb, tb, 0) : 0;
            const MilliFunds rootUtilA = (tierA == SpawnCanonTier::Direct || tierA == SpawnCanonTier::Indirect)
                ? -rootUtilBySiteTmpl[static_cast<std::size_t>(sa) * nRootTmpls + static_cast<std::size_t>(ta)] : 0;
            const MilliFunds rootUtilB = (tierB == SpawnCanonTier::Direct || tierB == SpawnCanonTier::Indirect)
                ? -rootUtilBySiteTmpl[static_cast<std::size_t>(sb) * nRootTmpls + static_cast<std::size_t>(tb)] : 0;
            const std::int32_t arrA = (tierA == SpawnCanonTier::Capper) ? Access::siteMinCaptureArrival(mdl, sa) : 0;
            const std::int32_t arrB = (tierB == SpawnCanonTier::Capper) ? Access::siteMinCaptureArrival(mdl, sb) : 0;
            return std::tuple{tierA, costA, rootUtilA, arrA, a} < std::tuple{tierB, costB, rootUtilB, arrB, b};
        }

        void mergePlanByValue(ProductionPlan & dst, const ProductionPlan & cand)
        {
            const bool anyExhausted = dst.budgetExhausted || cand.budgetExhausted;
            const std::int64_t combinedWork = dst.workUsed + cand.workUsed;
            if (std::tie(cand.totalValue, cand.remainingFunds, cand.todayUtility) >
                std::tie(dst.totalValue, dst.remainingFunds, dst.todayUtility))
            {
                dst = cand;
            }
            dst.budgetExhausted = anyExhausted;
            dst.workUsed = combinedWork;
        }

        struct MckpWave0BoundTable
        {
            std::vector<std::vector<FastCache::CarryoverLpSiteHullItem>> siteOptItems;
            std::vector<MilliFunds> siteMaxCost;
            std::vector<std::vector<LpSlopeSeg>> siteSlopeHulls;
            std::vector<std::vector<CostCapHullBucket>> siteCostCapHulls;
            std::vector<std::vector<LpSlopeSeg>> suffixSlopeHulls;
            std::vector<std::vector<LpSlopeSeg>> refillSiteSlopeHulls;
            std::vector<std::uint8_t> suffixCanUnlockRefill;
            bool hasTomorrowBound{false};
            MilliFunds wave1MaxIncome{0};
            std::vector<LpSlopeSeg> wave1SlopeHull;
            std::vector<LpSlopeSeg> jointW1CarryHull;
            std::vector<std::pair<MilliFunds, MilliFunds>> carryWaveBounds;
            std::vector<LpSlopeSeg> carryAboveOrdMergedHull;
            std::vector<LpSlopeSeg> allCarryMergedHull;
            std::vector<LpSlopeSeg> allFutureHull;
            std::vector<LpSlopeSeg> tailWave1Hull;
            std::vector<LpSlopeSeg> tailJointHull;
            std::vector<LpSlopeSeg> tailAllFutureHull;
            MilliFunds wave1BaseU{0};
            MilliFunds jointBaseU{0};
            MilliFunds allFutureBaseU{0};
            MilliFunds paidFerryBestScreen{0};
            MilliFunds carryWaveSum{0};
            MilliFunds carrySynergyAndJumpAllowance{0};
            MilliFunds allCarryCumOrd{0};
            bool hasCarryOrdSubBound{false};
            UnifiedProductionModel::ProdCarryBoundHint carryHint;
            std::int32_t lagCapLamQ16{0};
            std::vector<std::vector<FastCache::CarryoverLpSiteHullItem>> lagSiteOptItems;
            std::vector<MilliFunds> lagSiteMaxCost;
            std::vector<std::vector<LpSlopeSeg>> lagSiteSlopeHulls;
            std::vector<std::vector<CostCapHullBucket>> lagSiteCostCapHulls;
            std::vector<std::vector<LpSlopeSeg>> lagSuffixSlopeHulls;
            std::vector<std::vector<LpSlopeSeg>> lagRefillSiteSlopeHulls;
            std::vector<LpSlopeSeg> lagWave1SlopeHull;
            std::vector<LpSlopeSeg> lagJointW1CarryHull;
            std::vector<LpSlopeSeg> lagAllFutureHull;
            std::vector<LpSlopeSeg> lagTailWave1Hull;
            std::vector<LpSlopeSeg> lagTailJointHull;
            std::vector<LpSlopeSeg> lagTailAllFutureHull;
            MilliFunds lagWave1BaseU{0};
            MilliFunds lagJointBaseU{0};
            MilliFunds lagAllFutureBaseU{0};
        };

        struct LeaveOneOutTracker
        {
            std::vector<MilliFunds> bestWithout;
            std::vector<MilliFunds> maxPrunedUb;
            bool valid{false};

            void init(std::size_t nSites, MilliFunds saveOnlyValue)
            {
                bestWithout.assign(nSites, saveOnlyValue);
                maxPrunedUb.assign(nSites, 0);
                valid = true;
            }

            void recordLeaf(const ProductionModelInput & input, std::span<const int> sites,
                            std::span<const ProductionBuildOrder> orders, MilliFunds totalVal)
            {
                if (!valid)
                    return;
                for (std::size_t p = 0; p < sites.size() && p < bestWithout.size(); ++p)
                {
                    const TilePoint tile = input.sites[static_cast<std::size_t>(sites[p])].tile;
                    const bool used = std::ranges::any_of(orders, [tile](const ProductionBuildOrder & o) {
                        return o.tile == tile;
                    });
                    if (!used && totalVal > bestWithout[p])
                        bestWithout[p] = totalVal;
                }
            }

            void recordPrunedOrders(const ProductionModelInput & input, std::span<const int> sites,
                                    std::span<const ProductionBuildOrder> orders, MilliFunds ubVal)
            {
                if (!valid)
                    return;
                for (std::size_t p = 0; p < sites.size() && p < maxPrunedUb.size(); ++p)
                {
                    const TilePoint tile = input.sites[static_cast<std::size_t>(sites[p])].tile;
                    const bool used = std::ranges::any_of(orders, [tile](const ProductionBuildOrder & o) {
                        return o.tile == tile;
                    });
                    if (!used && ubVal > maxPrunedUb[p])
                        maxPrunedUb[p] = ubVal;
                }
            }

            void recordPrunedUsedMask(std::span<const std::uint8_t> usedSites, MilliFunds ubVal)
            {
                if (!valid)
                    return;
                for (std::size_t p = 0; p < usedSites.size() && p < maxPrunedUb.size(); ++p)
                {
                    if (usedSites[p] == 0 && ubVal > maxPrunedUb[p])
                        maxPrunedUb[p] = ubVal;
                }
            }

            void mergeFrom(const LeaveOneOutTracker & other)
            {
                if (!valid || !other.valid || bestWithout.size() != other.bestWithout.size())
                    return;
                for (std::size_t p = 0; p < bestWithout.size(); ++p)
                {
                    bestWithout[p] = std::max(bestWithout[p], other.bestWithout[p]);
                    maxPrunedUb[p] = std::max(maxPrunedUb[p], other.maxPrunedUb[p]);
                }
            }
        };

        struct ExactSearchCtx
        {
            const UnifiedProductionModel & rootMdl;
            std::span<const int> sites;
            std::span<const int> futureSites;
            MilliFunds funds{0};
            const GreedyTurnOutcome & rootState;
            bool projectActiveClaims{true};
            bool cacheSubsets{false};
            const std::vector<std::uint8_t> & laterSiteHasCapperTransport;
            const std::vector<MilliFunds> & laterMinEmbarkCapperCost;
            const std::vector<std::int32_t> & laterEmbarkCapperSites;
            const std::vector<MilliFunds> & rootUtilBySiteTmpl;
            const MckpWave0BoundTable * boundTable{nullptr};
            MilliFunds seedFloor{0};
            std::int64_t branchWorkBudget{UNBOUNDED_PROD_WORK_BUDGET};
            MilliFunds minWave1CapperTransportCost{std::numeric_limits<MilliFunds>::max()};
            LeaveOneOutTracker * leaveOneOut{nullptr};
        };

        bool canStageExactCapperFerry(const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
                                     std::size_t pos, int siteIdx, int tmplIdx,
                                     const GreedyTurnOutcome & st, const CandidateScore & sc)
        {
            if (pos + 1 >= ctx.laterMinEmbarkCapperCost.size() ||
                !Access::canStageCapperFerryBase(mdl, siteIdx, tmplIdx, st, sc, ctx.laterEmbarkCapperSites[pos + 1]))
            {
                return false;
            }
            const MilliFunds trCost = Access::templateCostFor(mdl, siteIdx, tmplIdx, 0);
            const bool hasPaidCapper = st.capperCount > Access::input(mdl).friendlyCapperCount;
            return hasPaidCapper || ctx.laterMinEmbarkCapperCost[pos + 1] <= st.remainingFunds - trCost;
        }

        bool canStageWave0Capper(const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
                                 std::size_t pos, int siteIdx, int tmplIdx,
                                 const GreedyTurnOutcome & st, const CandidateScore & sc)
        {
            const auto & input = Access::input(mdl);
            const auto & fast = Access::fast(mdl);
            const auto & snap = fast.snap();
            if (!snap.transportTablesReady || !fast.anyTransportTemplate ||
                sc.survivingCapital <= 0 ||
                !input.templates[static_cast<std::size_t>(tmplIdx)].canCapture)
            {
                return false;
            }
            const bool hasLaterW0Tr =
                pos + 1 < ctx.laterSiteHasCapperTransport.size() && ctx.laterSiteHasCapperTransport[pos + 1] != 0;
            const bool hasAffordableW1Tr =
                ctx.minWave1CapperTransportCost < std::numeric_limits<MilliFunds>::max() &&
                st.remainingFunds - sc.cost + input.nextTurnIncome >= ctx.minWave1CapperTransportCost;
            if (!hasLaterW0Tr && !hasAffordableW1Tr)
                return false;
            const std::size_t stKey =
                static_cast<std::size_t>(siteIdx) * input.templates.size() + static_cast<std::size_t>(tmplIdx);
            return stKey < snap.boughtTransportBySiteCapTmpl.size() &&
                !snap.boughtTransportBySiteCapTmpl[stKey].empty();
        }

        std::vector<CandidateScore> buildExactSiteCandidates(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl, std::size_t pos, int siteIdx,
            const GreedyTurnOutcome & st, std::vector<CachedTemplateScore> * incSlots,
            std::int64_t & workSpent)
        {
            const auto & input = Access::input(mdl);
            const auto & siteInfo = input.sites[static_cast<std::size_t>(siteIdx)];
            std::vector<CandidateScore> scored;
            scored.reserve(siteInfo.buildableTemplateIndices.size());
            std::vector<CandidateScore> staged;
            const auto & fast = Access::fast(mdl);
            const ProductionFerryWork work{workSpent, ctx.branchWorkBudget, false, fast.paidFerryCollisionSink, fast.relaxPaidFerryPassengerCollisions};
            for (std::size_t bi = 0; bi < siteInfo.buildableTemplateIndices.size(); ++bi)
            {
                const int ti = siteInfo.buildableTemplateIndices[bi];
                if (ti < 0 || ti >= static_cast<int>(input.templates.size()))
                    continue;
                if (Access::templateCostFor(mdl, siteIdx, ti, 0) > st.remainingFunds)
                    continue;
                const bool slotCached = incSlots != nullptr && (*incSlots)[bi].validMask == CachedTemplateScore::VALID_ALL;
                if (!slotCached && !work.charge(elementaryProdEvalCost(input)))
                    break;
                const CandidateScore sc = incSlots != nullptr
                    ? Access::scoreSiteTemplateIncremental(mdl, siteIdx, ti, 0, st, (*incSlots)[bi], &work)
                    : Access::quotePurchaseReadOnly(mdl, siteIdx, ti, 0, st, &work);
                if (work.exhausted)
                    break;
                if (sc.utility > 0)
                    scored.push_back(sc);
                else if (canStageCombatFerryHelper(mdl, siteIdx, ti, 0, st, sc) ||
                         canStageExactCapperFerry(ctx, mdl, pos, siteIdx, ti, st, sc) ||
                         canStageWave0Capper(ctx, mdl, pos, siteIdx, ti, st, sc))
                    staged.push_back(sc);
            }
            auto combined = sortedPositiveCandidates(std::move(scored));
            pruneExactDominatedCandidates(mdl, siteIdx, combined);
            sortCandidatesByEfficiency(combined);
            // Cost and seat count do not dominate an unquoted partner route.
            sortCandidatesByEfficiency(staged);
            combined.insert(combined.end(), staged.begin(), staged.end());
            return combined;
        }

        constexpr MilliFunds NO_CARRY_OVERRIDE = -1;

        void buildCarryWaveBoundsForState(
            const UnifiedProductionModel & mdl, std::span<const int> futureSites,
            std::span<const int> extraSites, MilliFunds maxW1Budget,
            const GreedyTurnOutcome & baseState,
            std::vector<LpSlopeSeg> & carryAboveOrdMergedHullOut,
            std::vector<LpSlopeSeg> & allCarryMergedHullOut,
            MilliFunds & carryWaveSumOut, MilliFunds & carryAllowanceOut,
            MilliFunds & allCarryCumOrdOut,
            std::vector<std::pair<MilliFunds, MilliFunds>> * carryWaveBoundsOut = nullptr);

        const FastCache::StateBoundEntry * findOrFillStateBoundEntry(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            std::size_t pos, const GreedyTurnOutcome & state);
        MilliFunds evalTomorrowUpperBoundAtBudget(
            const MckpWave0BoundTable & bt,
            std::span<const LpSlopeSeg> wave1Hull,
            std::span<const LpSlopeSeg> jointHull,
            std::span<const LpSlopeSeg> allFutureHull,
            MilliFunds maxSavedFunds,
            MilliFunds carryWaveSumOverride = NO_CARRY_OVERRIDE,
            MilliFunds carryAllowOverride = NO_CARRY_OVERRIDE,
            MilliFunds allCarryCumOrdOverride = NO_CARRY_OVERRIDE);

        MilliFunds evalCarryUbWithHint(const UnifiedProductionModel::ProdCarryBoundHint * carryHint,
                                         bool disableBounds, MilliFunds rem2)
        {
            if (rem2 <= 0)
                return 0;
            constexpr auto maxF = std::numeric_limits<MilliFunds>::max();
            if (carryHint == nullptr || disableBounds)
                return maxF;
            MilliFunds cap = carryHint->carryWaveSum;
            if (carryHint->hasOrdSubBound)
            {
                const MilliFunds marg = evalLpSlopeCeiling(carryHint->aboveOrdMergedHull, rem2);
                const __int128 sum = static_cast<__int128>(marg) + carryHint->synergyAndJumpAllowance;
                if (sum < cap)
                    cap = static_cast<MilliFunds>(sum);
            }
            if (!carryHint->allCarryMergedHull.empty())
            {
                const MilliFunds allBudget = static_cast<MilliFunds>(std::min<__int128>(
                    maxF, static_cast<__int128>(carryHint->allCarryCumOrd) + rem2));
                const MilliFunds allCap = evalLpSlopeCeiling(carryHint->allCarryMergedHull, allBudget);
                if (allCap < cap)
                    cap = allCap;
            }
            return cap;
        }

        MilliFunds saturatingAddFunds(MilliFunds a, MilliFunds b) noexcept
        {
            const __int128 sum = static_cast<__int128>(a) + b;
            return static_cast<MilliFunds>(std::clamp<__int128>(sum, 0, std::numeric_limits<MilliFunds>::max()));
        }

        MilliFunds relaxedExtraBudget(const FastCache & fast) noexcept
        {
            if (!fast.relaxPaidFerryPassengerCollisions || fast.paidFerryRelaxedExtraIncomeByWave.size() <= 1)
                return 0;
            __int128 total = 0;
            for (std::size_t w = 1; w < fast.paidFerryRelaxedExtraIncomeByWave.size(); ++w)
                total += std::max<MilliFunds>(0, fast.paidFerryRelaxedExtraIncomeByWave[w]);
            return static_cast<MilliFunds>(std::min<__int128>(total, std::numeric_limits<MilliFunds>::max()));
        }

        bool tryProbeTomorrowCacheReadOnly(
            const UnifiedProductionModel & mdl, std::span<const int> futureSites,
            const GreedyTurnOutcome & state, bool projectActiveClaims, MilliFunds & valueOut)
        {
            const auto & input = Access::input(mdl);
            const auto * fast = Access::fastPtr(mdl);
            if (fast == nullptr || relaxedExtraBudget(*fast) != 0 ||
                input.horizonTurns <= 2 || futureSites.empty())
            {
                return false;
            }
            const MilliFunds waveFunds = std::max<MilliFunds>(
                0, state.remainingFunds + Access::scheduledIncomeForWave(mdl, 1, state.claims) - input.nextTurnRepairBill);
            const bool reuseCashRange = !input.disableSearchBounds;
            const std::size_t enemyCount = input.enemies.size();
            std::vector<std::int32_t> fallbackStops;
            const bool hasValidStops = state.threatStopTurns.size() == enemyCount;
            if (!hasValidStops)
                fallbackStops.assign(enemyCount, input.horizonTurns);
            const std::span<const std::int32_t> initStopTurns = hasValidStops
                ? std::span<const std::int32_t>(state.threatStopTurns)
                : std::span<const std::int32_t>(fallbackStops);
            const DynamicBitMask liveDawnSeats = fast->snap().transportTablesReady
                ? keepLiveFerrySeats(state.capperFerrySeatState, fast->snap().totalWaitingLiveTransportSlots)
                : state.capperFerrySeatState;
            DynamicBitMask futureObsMask;
            const DynamicBitMask * observedFuture =
                buildFutureCarryCoverageReadMask(mdl, futureSites, 1, futureObsMask);
            auto & mutFast = const_cast<FastCache &>(*fast);
            auto & coverageBits = mutFast.scratchProjectedCovBits;
            auto & stopKey = mutFast.scratchProjectedStopKey;
            coverageBits.resize(state.coverage.size());
            if (observedFuture != nullptr)
            {
                for (std::size_t i = 0; i < state.coverage.size(); ++i)
                    coverageBits[i] = observedFuture->test(i) ? std::bit_cast<std::uint64_t>(state.coverage[i]) : 0;
                stopKey.resize(initStopTurns.size());
                for (std::size_t i = 0; i < initStopTurns.size(); ++i)
                    stopKey[i] = observedFuture->test(i) ? initStopTurns[i] : input.horizonTurns;
                appendCoveredReliefKey(stopKey, state.coveredRelief, observedFuture);
            }
            else
            {
                stopKey.assign(initStopTurns.begin(), initStopTurns.end());
                appendCoveredReliefKey(stopKey, state.coveredRelief);
                std::ranges::transform(state.coverage, coverageBits.begin(), [](double value) {
                    return std::bit_cast<std::uint64_t>(value);
                });
            }
            const std::int32_t normCombatCnt =
                (state.directCapital > 0 || state.combatCount > 0 || input.totalFriendlyCombatCapital > 0) ? 1 : 0;
            const std::int32_t normCapperCnt =
                (fast->anyTransportTemplate || fast->snap().totalWaitingLiveTransportSlots > 0)
                    ? state.capperCount : 0;
            const NavalState normNaval = normalizeCacheNaval(fast, state.naval);
            const FastCache::TomorrowCacheKeyView view{
                1, reuseCashRange ? 0 : waveFunds, state.directCapital, state.directVehicles, normCombatCnt,
                state.screens.additionalBodies, state.screens.assignedVehicles, state.indirectCount,
                normCapperCnt, normNaval, projectActiveClaims, state.combatTransportSlots,
                state.boughtCombatTransportSlots, 0, state.boughtTotalCapperTransportSlots,
                state.boughtCombatTrSiteMask.view(), state.supportReservationMask.view(), liveDawnSeats.view(), {},
                futureSites, coverageBits, state.claims, stopKey, {}};
            if (const auto it = fast->tomorrowCache.find(view); it != fast->tomorrowCache.end())
            {
                if (const auto hit = reuseCashRange
                    ? it->second.find(waveFunds)
                    : std::optional<FastCache::TomorrowCashInterval>{{it->second.value, it->second.minFunds, it->second.maxFunds}})
                {
                    valueOut = hit->value;
                    return true;
                }
            }
            if (fast->masterTomorrowReadCache != nullptr)
            {
                if (const auto it = fast->masterTomorrowReadCache->tomorrowCache.find(view);
                    it != fast->masterTomorrowReadCache->tomorrowCache.end())
                {
                    if (const auto hit = reuseCashRange
                        ? it->second.find(waveFunds)
                        : std::optional<FastCache::TomorrowCashInterval>{{it->second.value, it->second.minFunds, it->second.maxFunds}})
                    {
                        valueOut = hit->value;
                        return true;
                    }
                }
            }
            return false;
        }

        void considerExactLeaf(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            const GreedyTurnOutcome & leafState, const std::vector<ProductionBuildOrder> & leafOrders,
            std::int64_t & workSpent, ProductionPlan & localBest)
        {
            if (workSpent >= ctx.branchWorkBudget)
            {
                localBest.budgetExhausted = true;
                return;
            }
            ++workSpent;
            const auto & fast = Access::fast(mdl);
            if (fast.prof.enabled)
                ++const_cast<FastCache &>(fast).prof.exactLeaves;
            const std::int64_t remSubBudget = std::max<std::int64_t>(1, ctx.branchWorkBudget - workSpent);
            bool tmrwExhausted = false;
            std::int64_t tmrwWork = 0;
            const MilliFunds bestFloor = std::max(localBest.totalValue, ctx.seedFloor);
            const MilliFunds floorHint = (ctx.boundTable != nullptr && bestFloor > leafState.utility)
                ? (bestFloor - leafState.utility) : 0;
            const UnifiedProductionModel::ProdCarryBoundHint * carryHint = nullptr;
            const FastCache::StateBoundEntry * leafSbPtr = nullptr;
            UnifiedProductionModel::ProdCarryBoundHint leafCarryHint;
            const auto & input = Access::input(mdl);
            const auto recordPrunedLeaf = [&](MilliFunds ubTotal) {
                if (ctx.leaveOneOut != nullptr && !fast.relaxPaidFerryPassengerCollisions)
                    ctx.leaveOneOut->recordPrunedOrders(input, ctx.sites, leafOrders, ubTotal);
            };
            if (ctx.boundTable != nullptr)
            {
                if (floorHint > 0)
                {
                    if (!ctx.boundTable->hasTomorrowBound)
                    {
                        recordPrunedLeaf(leafState.utility);
                        return;
                    }
                    const MilliFunds effRemFunds = saturatingAddFunds(leafState.remainingFunds, relaxedExtraBudget(fast));
                    const MilliFunds rootTmrwUb = evalTomorrowUpperBoundAtBudget(
                        *ctx.boundTable, ctx.boundTable->wave1SlopeHull, ctx.boundTable->jointW1CarryHull,
                        ctx.boundTable->allFutureHull, effRemFunds);
                    if (rootTmrwUb < floorHint)
                    {
                        recordPrunedLeaf(saturatingAddFunds(leafState.utility, rootTmrwUb));
                        return;
                    }
                    MilliFunds probedTomorrow = 0;
                    const bool hitTomorrowCache = !leafOrders.empty() &&
                        tryProbeTomorrowCacheReadOnly(mdl, ctx.futureSites, leafState, ctx.projectActiveClaims, probedTomorrow);
                    if (hitTomorrowCache)
                    {
                        if (probedTomorrow < floorHint)
                        {
                            // probedTomorrow is an exact cached value, so record it as a leaf to preserve cold==warm LOO certification.
                            if (ctx.leaveOneOut != nullptr && !fast.relaxPaidFerryPassengerCollisions)
                                ctx.leaveOneOut->recordLeaf(input, ctx.sites, leafOrders, saturatingAddFunds(leafState.utility, probedTomorrow));
                            return;
                        }
                    }
                    else if (!leafOrders.empty())
                    {
                        leafSbPtr = findOrFillStateBoundEntry(ctx, mdl, ctx.sites.size(), leafState);
                    }
                    if (leafSbPtr != nullptr)
                    {
                        const MilliFunds sbTmrwUb = evalTomorrowUpperBoundAtBudget(
                            *ctx.boundTable, leafSbPtr->wave1Hull, leafSbPtr->jointW1CarryHull,
                            leafSbPtr->allFutureHull, effRemFunds, leafSbPtr->carryWaveSum,
                            leafSbPtr->carrySynergyAndJumpAllowance, leafSbPtr->allCarryCumOrd);
                        if (sbTmrwUb < floorHint)
                        {
                            recordPrunedLeaf(saturatingAddFunds(leafState.utility, sbTmrwUb));
                            return;
                        }
                    }
                }
                if (!fast.relaxPaidFerryPassengerCollisions &&
                    ctx.boundTable->hasTomorrowBound && !ctx.boundTable->carryWaveBounds.empty())
                {
                    if (leafSbPtr != nullptr)
                    {
                        leafCarryHint = UnifiedProductionModel::ProdCarryBoundHint{
                            leafSbPtr->carryAboveOrdMergedHull,
                            leafSbPtr->carrySynergyAndJumpAllowance,
                            leafSbPtr->carryWaveSum,
                            ctx.boundTable->hasCarryOrdSubBound,
                            leafSbPtr->allCarryMergedHull,
                            leafSbPtr->allCarryCumOrd};
                        carryHint = &leafCarryHint;
                    }
                    else
                    {
                        carryHint = &ctx.boundTable->carryHint;
                    }
                }
            }
            bool prunedByFloor = false;
            const MilliFunds tomorrow = Access::tomorrowAfter(
                mdl, ctx.futureSites, leafState, ctx.projectActiveClaims, remSubBudget,
                &tmrwExhausted, &tmrwWork, floorHint, &prunedByFloor, carryHint);
            workSpent += tmrwWork;
            if (tmrwExhausted)
                localBest.budgetExhausted = true;
            if (prunedByFloor && leafState.utility + tomorrow < bestFloor)
            {
                recordPrunedLeaf(bestFloor);
                return;
            }
            const MilliFunds total = leafState.utility + tomorrow;
            if (ctx.leaveOneOut != nullptr && !fast.relaxPaidFerryPassengerCollisions && !tmrwExhausted)
                ctx.leaveOneOut->recordLeaf(input, ctx.sites, leafOrders, total);
            if (std::tie(total, leafState.remainingFunds, leafState.utility) >
                std::tie(localBest.totalValue, localBest.remainingFunds, localBest.todayUtility))
            {
                localBest.orders = leafOrders;
                localBest.totalValue = total;
                localBest.todayUtility = leafState.utility;
                localBest.tomorrowUtility = tomorrow;
                localBest.remainingFunds = leafState.remainingFunds;
                localBest.spentFunds = ctx.funds - leafState.remainingFunds;
            }
        }

        bool canVisitPaidFerryChoices(const UnifiedProductionModel & mdl, int site, int ti,
                                      const GreedyTurnOutcome & state)
        {
            const auto & input = Access::input(mdl);
            if (state.boughtCapperTransportSlots <= 0 || ti < 0 ||
                static_cast<std::size_t>(ti) >= input.templates.size() || !input.templates[ti].canCapture ||
                Access::templateCostFor(mdl, site, ti, 0) > state.remainingFunds)
                return false;
            const auto & legs = Access::fast(mdl).snap().boughtTransportBySiteCapTmpl;
            const auto index = static_cast<std::size_t>(site) * input.templates.size() + static_cast<std::size_t>(ti);
            return index < legs.size() && !legs[index].empty();
        }

        struct ScopedPaidFerryCollisionWatch
        {
            const FastCache & fast;
            bool * prevSink{nullptr};
            bool collided{false};

            explicit ScopedPaidFerryCollisionWatch(const FastCache & f) noexcept
                : fast(f), prevSink(f.paidFerryCollisionSink)
            {
                fast.paidFerryCollisionSink = &collided;
            }

            ~ScopedPaidFerryCollisionWatch() noexcept
            {
                fast.paidFerryCollisionSink = prevSink;
                if (collided && prevSink != nullptr)
                    *prevSink = true;
            }
        };

        MilliFunds paidFerryMaxExtraOverGain(
            const UnifiedProductionModel & mdl, const FastCache & fast,
            int site, int ti, const GreedyTurnOutcome & state, MilliFunds bestScreen)
        {
            MilliFunds extra = bestScreen;
            const auto sIdx = static_cast<std::size_t>(site);
            if (sIdx < fast.siteHasE0PadEvent.size() && fast.siteHasE0PadEvent[sIdx] != 0)
            {
                const MilliFunds padHold = sIdx < fast.snap().siteOneTurnHoldValue.size()
                    ? fast.snap().siteOneTurnHoldValue[sIdx] : 0;
                const auto e0 = Access::computeE0PadOutcome(mdl, site, ti, 0, state.coverage, state.absorbedE0StrikerMask);
                const __int128 sum = static_cast<__int128>(extra) + padHold + e0.enemyCounterLoss + e0.absorbedAltThreat;
                extra = static_cast<MilliFunds>(std::min<__int128>(std::numeric_limits<MilliFunds>::max(), sum));
            }
            return extra;
        }

        struct ScopedPaidFerryRelaxGuard
        {
            const FastCache & fast;
            bool prevRelax{false};
            std::span<const MilliFunds> prevExtraInc;

            explicit ScopedPaidFerryRelaxGuard(
                const FastCache & f,
                std::span<const MilliFunds> extraIncByWave = {}) noexcept
                : fast(f), prevRelax(f.relaxPaidFerryPassengerCollisions),
                  prevExtraInc(f.paidFerryRelaxedExtraIncomeByWave)
            {
                fast.relaxPaidFerryPassengerCollisions = true;
                fast.paidFerryRelaxedExtraIncomeByWave = extraIncByWave;
            }

            ~ScopedPaidFerryRelaxGuard() noexcept
            {
                fast.relaxPaidFerryPassengerCollisions = prevRelax;
                fast.paidFerryRelaxedExtraIncomeByWave = prevExtraInc;
            }
        };

        struct PaidFerryHullFilter
        {
            std::ptrdiff_t hull{0};
            TilePoint dock{INVALID_TILE};
            std::int32_t unloadTurn{0};
        };

        struct PaidFerryPropBounds
        {
            std::vector<std::int32_t> minOwn;
            std::vector<std::int32_t> minDone;
            std::int32_t globalMinOwn{0};
            bool anySingleTurn{false};
        };

        PaidFerryPropBounds computePaidFerryPropBounds(
            const UnifiedProductionModel & mdl, int site, int ti,
            const PaidFerryHullFilter * hullFilter = nullptr)
        {
            const auto & input = Access::input(mdl);
            const auto & fast = Access::fast(mdl);
            const std::int32_t H = input.horizonTurns;
            const std::size_t propCount = input.properties.size();
            PaidFerryPropBounds out;
            out.minOwn.assign(propCount, H);
            out.minDone.assign(propCount, H);
            out.globalMinOwn = H;
            if (H <= 2 || ti < 0 || static_cast<std::size_t>(ti) >= input.templates.size())
                return out;
            const auto & tmpl = input.templates[static_cast<std::size_t>(ti)];
            if (tmpl.captureRate <= 0 || tmpl.movementPoints <= 0)
                return out;
            const std::size_t bKey = static_cast<std::size_t>(site) * input.templates.size() + static_cast<std::size_t>(ti);
            const auto & legsByKey = fast.snap().boughtTransportBySiteCapTmpl;
            if (bKey >= legsByKey.size() || legsByKey[bKey].empty())
                return out;
            const std::int32_t capTurns = (input.capturePointsToCapture + tmpl.captureRate - 1) / tmpl.captureRate;
            const std::int32_t effMp = std::max<std::int32_t>(1, Access::templateMovePointsFor(mdl, ti, 0));
            const auto recordProp = [&](std::size_t p, std::int32_t own, std::int32_t done, bool singleTurn) {
                if (own < out.minOwn[p])
                    out.minOwn[p] = own;
                if (done < out.minDone[p])
                    out.minDone[p] = done;
                if (own < out.globalMinOwn)
                    out.globalMinOwn = own;
                if (singleTurn)
                    out.anySingleTurn = true;
            };
            if (hullFilter != nullptr)
            {
                std::optional<int> hullTmplIdx;
                for (const auto & leg : legsByKey[bKey])
                {
                    if (leg.slotStart - 1 == hullFilter->hull)
                    {
                        hullTmplIdx = leg.hullTemplate;
                        break;
                    }
                }
                if (!hullTmplIdx.has_value() || *hullTmplIdx < 0 ||
                    static_cast<std::size_t>(*hullTmplIdx) >= input.templates.size() ||
                    tmpl.gridId < 0 || static_cast<std::size_t>(tmpl.gridId) >= input.grids.size())
                    return out;
                const auto & vessel = input.templates[static_cast<std::size_t>(*hullTmplIdx)];
                const int refresh = (vessel.refreshesTransportPassengersAtDawn && tmpl.preservesPassengerActivationAtDawn) ? 1 : 0;
                const auto & capperGrid = input.grids[static_cast<std::size_t>(tmpl.gridId)];
                ProductionUnitTemplate moveTmpl = tmpl;
                moveTmpl.movementPoints = effMp;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector step = entryStep(dir);
                    const TilePoint landing{hullFilter->dock.x + step.dx, hullFilter->dock.y + step.dy};
                    if (!capperGrid.onGrid(landing.x, landing.y) || capperGrid.cost(landing.x, landing.y, dir) <= 0)
                        continue;
                    const std::size_t landCell =
                        static_cast<std::size_t>(landing.y) * static_cast<std::size_t>(input.width) +
                        static_cast<std::size_t>(landing.x);
                    if (landCell < input.immobileFerryOccupancy.size() &&
                        input.immobileFerryOccupancy[landCell] != FerryOccupant::Empty)
                        continue;
                    for (std::size_t p = 0; p < propCount; ++p)
                    {
                        const auto & pr = input.properties[p];
                        if (pr.blocked || (pr.owner == OwnerSign::Ours && !pr.singleTurnStepActivate))
                            continue;
                        const std::size_t pCell =
                            static_cast<std::size_t>(pr.tile.y) * static_cast<std::size_t>(input.width) +
                            static_cast<std::size_t>(pr.tile.x);
                        const std::int32_t walk = Access::exactPaidFerryMoveTurns(mdl, moveTmpl, landing, pCell, nullptr);
                        if (walk >= UNIFIED_PROD_UNREACHABLE_TURNS)
                            continue;
                        const std::int32_t arr = hullFilter->unloadTurn + std::max<std::int32_t>(0, walk - 1) + (1 - refresh);
                        const std::int32_t own = arr + (pr.singleTurnStepActivate ? 0 : capTurns);
                        const std::int32_t done = pr.singleTurnStepActivate ? (own + 1) : own;
                        recordProp(p, own, done, pr.singleTurnStepActivate);
                    }
                }
                return out;
            }
            const bool hasP2p = tmpl.gridId >= 0 &&
                static_cast<std::size_t>(tmpl.gridId) < fast.sc->propToPropByGrid.size() &&
                fast.sc->propToPropByGrid[static_cast<std::size_t>(tmpl.gridId)].size() == propCount;
            for (const auto & leg : legsByKey[bKey])
            {
                const std::size_t p = static_cast<std::size_t>(leg.propIdx);
                if (p >= propCount)
                    continue;
                const auto & pr = input.properties[p];
                if (pr.blocked || (pr.owner == OwnerSign::Ours && !pr.singleTurnStepActivate))
                    continue;
                const auto & vessel = input.templates[static_cast<std::size_t>(leg.hullTemplate)];
                const int refresh = (vessel.refreshesTransportPassengersAtDawn && tmpl.preservesPassengerActivationAtDawn) ? 1 : 0;
                const std::int32_t optOwn = leg.arriveTurns - refresh + (pr.singleTurnStepActivate ? 0 : capTurns);
                const std::int32_t optDone = pr.singleTurnStepActivate ? (optOwn + 1) : optOwn;
                recordProp(p, optOwn, optDone, pr.singleTurnStepActivate);
                if (hasP2p)
                {
                    const auto & row = fast.sc->propToPropByGrid[static_cast<std::size_t>(tmpl.gridId)][p];
                    for (std::size_t q = 0; q < propCount; ++q)
                    {
                        if (q == p || row[q] >= std::numeric_limits<std::int32_t>::max())
                            continue;
                        const auto & prQ = input.properties[q];
                        if (prQ.blocked || (prQ.owner == OwnerSign::Ours && !prQ.singleTurnStepActivate))
                            continue;
                        const std::int32_t minMove = (row[q] + effMp - 1) / effMp;
                        const std::int32_t arrQ = optDone + std::max<std::int32_t>(0, minMove - 1);
                        const std::int32_t ownQ = arrQ + (prQ.singleTurnStepActivate ? 0 : capTurns);
                        const std::int32_t doneQ = prQ.singleTurnStepActivate ? (ownQ + 1) : ownQ;
                        recordProp(q, ownQ, doneQ, prQ.singleTurnStepActivate);
                    }
                }
                else
                {
                    for (std::size_t q = 0; q < propCount; ++q)
                    {
                        const auto & prQ = input.properties[q];
                        if (prQ.blocked || (prQ.owner == OwnerSign::Ours && !prQ.singleTurnStepActivate))
                            continue;
                        recordProp(q, optOwn, optDone, prQ.singleTurnStepActivate);
                    }
                }
            }
            return out;
        }

        void computePaidFerryExtraIncomeByWave(
            const UnifiedProductionModel & mdl, int site, int ti,
            const GreedyTurnOutcome & state,
            std::vector<MilliFunds> & extraOut,
            const PaidFerryHullFilter * hullFilter = nullptr)
        {
            const auto & input = Access::input(mdl);
            const std::int32_t H = input.horizonTurns;
            extraOut.assign(static_cast<std::size_t>(std::max<std::int32_t>(0, H)), 0);
            if (H <= 2 || ti < 0 || static_cast<std::size_t>(ti) >= input.templates.size())
                return;
            const auto & tmpl = input.templates[static_cast<std::size_t>(ti)];
            if (tmpl.captureRate <= 0)
                return;
            const auto bounds = computePaidFerryPropBounds(mdl, site, ti, hullFilter);
            if (bounds.globalMinOwn >= H)
                return;
            const std::int32_t capTurns = (input.capturePointsToCapture + tmpl.captureRate - 1) / tmpl.captureRate;
            const std::int32_t minOwn = std::max<std::int32_t>(1, bounds.globalMinOwn);
            const std::int32_t minStep = bounds.anySingleTurn ? 1 : std::max<std::int32_t>(1, capTurns);
            const std::size_t propCount = input.properties.size();
            std::vector<MilliFunds> waveIncomes;
            waveIncomes.reserve(propCount);
            for (std::int32_t w = minOwn; w < H; ++w)
            {
                waveIncomes.clear();
                for (std::size_t p = 0; p < propCount; ++p)
                {
                    if (bounds.minOwn[p] > w)
                        continue;
                    const auto & pr = input.properties[p];
                    if (pr.income <= 0 || pr.blocked || pr.owner == OwnerSign::Ours)
                        continue;
                    const std::int32_t origClaim =
                        (p < state.claims.size() && state.claims[p] > 0) ? state.claims[p] : H;
                    if (w < origClaim)
                        waveIncomes.push_back(pr.income);
                }
                if (waveIncomes.empty())
                    continue;
                std::sort(waveIncomes.begin(), waveIncomes.end(), std::greater<MilliFunds>{});
                const std::size_t maxCaps = static_cast<std::size_t>(1 + (w - minOwn) / minStep);
                MilliFunds maxInc = 0;
                for (std::size_t k = 0; k < maxCaps && k < waveIncomes.size(); ++k)
                    maxInc += waveIncomes[k];
                extraOut[static_cast<std::size_t>(w)] = maxInc;
            }
        }

        struct PaidFerryResidualSlack
        {
            MilliFunds maxSlack{0};
            bool anyResidualCombat{false};
        };

        PaidFerryResidualSlack computePaidFerryResidualSlack(
            const UnifiedProductionModel & mdl, int site, int ti, const GreedyTurnOutcome & state,
            const PaidFerryHullFilter * hullFilter = nullptr)
        {
            PaidFerryResidualSlack out;
            const auto & input = Access::input(mdl);
            const std::int32_t H = input.horizonTurns;
            if (input.enemies.empty() || H <= 2 || ti < 0 || static_cast<std::size_t>(ti) >= input.templates.size())
                return out;
            const auto & tmpl = input.templates[static_cast<std::size_t>(ti)];
            if (tmpl.movementPoints <= 0 || tmpl.cost <= 0 || tmpl.captureRate <= 0)
                return out;
            const auto bounds = computePaidFerryPropBounds(mdl, site, ti, hullFilter);
            if (bounds.globalMinOwn >= H)
                return out;
            const auto * fast = Access::fastPtr(mdl);
            const std::size_t stKey =
                static_cast<std::size_t>(site) * input.templates.size() + static_cast<std::size_t>(ti);
            const bool canCheckCombat = tmpl.hasWeapons && fast != nullptr &&
                stKey < fast->sc->siteTmplCombatMeta.size() &&
                stKey < fast->snap().dynSiteTmplCombat.size() &&
                fast->snap().dynSiteTmplCombat[stKey].ready &&
                !fast->snap().dynSiteTmplCombat[stKey].waveTargetIndices[0].empty();
            const bool canCheckScreen = tmpl.canMoveAndFire && !tmpl.ignoresCollision;
            const std::size_t propCount = input.properties.size();
            const std::int32_t screenBodies = state.screens.additionalBodies + state.screens.assignedVehicles;
            std::int32_t minCombatDone = H;
            for (std::size_t p = 0; p < propCount; ++p)
            {
                if (bounds.minDone[p] >= H)
                    continue;
                const std::int32_t origClaim =
                    (p < state.claims.size() && state.claims[p] > 0) ? state.claims[p] : H;
                if (bounds.minOwn[p] >= origClaim)
                    continue;
                const auto & pr = input.properties[p];
                if (pr.blocked || (pr.owner == OwnerSign::Ours && !pr.singleTurnStepActivate))
                    continue;
                const std::int32_t effDone = std::max<std::int32_t>(1, bounds.minDone[p]);
                if (canCheckScreen)
                {
                    const MilliFunds rs = Access::evaluateScreenGainFrom(
                        mdl, site, ti, 0, pr.tile, effDone, true, state.directCapital,
                        state.directVehicles, state.indirectCount, screenBodies, state.coverage);
                    if (rs > out.maxSlack)
                        out.maxSlack = rs;
                }
                if (canCheckCombat && effDone < minCombatDone)
                {
                    const auto & meta = fast->sc->siteTmplCombatMeta[stKey];
                    for (const std::uint16_t teIdx : fast->snap().dynSiteTmplCombat[stKey].waveTargetIndices[0])
                    {
                        const auto & te = meta.targetableEnemies[teIdx];
                        if (static_cast<std::size_t>(te.ei) >= input.enemies.size() ||
                            input.enemies[static_cast<std::size_t>(te.ei)].isProjected)
                            continue;
                        const std::int32_t mt = Access::moveTurnsTileToEnemy(mdl, pr.tile, tmpl, static_cast<std::size_t>(te.ei));
                        if (mt >= UNIFIED_PROD_UNREACHABLE_TURNS)
                            continue;
                        const std::int32_t setupTurn = (!tmpl.canMoveAndFire && mt > 0) ? 1 : 0;
                        const std::int32_t fireT = std::max(
                            effDone + std::max<std::int32_t>(0, mt - 1) + setupTurn,
                            te.earliestEngage + setupTurn);
                        if (fireT < H)
                        {
                            out.anyResidualCombat = true;
                            minCombatDone = effDone;
                            break;
                        }
                    }
                }
            }
            if (out.anyResidualCombat && minCombatDone < H)
                out.maxSlack = std::max(out.maxSlack, optimisticResidualCombatCeiling(mdl, site, ti, 0, minCombatDone, state));
            return out;
        }

        MilliFunds computePaidFerryResidualScreenSlack(
            const UnifiedProductionModel & mdl, int site, int ti, const GreedyTurnOutcome & state,
            const PaidFerryHullFilter * hullFilter = nullptr)
        {
            return computePaidFerryResidualSlack(mdl, site, ti, state, hullFilter).maxSlack;
        }

        MilliFunds unscaledPaidFerryCaptureGain(const CandidateScore & sc) noexcept
        {
            if (sc.capperGain <= 0)
                return 0;
            const double frac = sc.coveredReliefShare;
            const MilliFunds rawTotal = (frac > 0.0 && frac < 1.0)
                ? static_cast<MilliFunds>(std::ceil(static_cast<double>(sc.capperGain + 1) / frac))
                : sc.capperGain;
            return std::max<MilliFunds>(0, rawTotal - std::max(sc.residualScreenGain, sc.residualCombatGain));
        }

        struct CollidingPaidFerryOffer
        {
            int templateIndex{-1};
            ProductionFerryBoarding boarding;
            MilliFunds gain{0};
            bool collided{false};
        };

        void recordCollidedLeg(std::vector<PaidFerryLegFilter> & legs, const ProductionFerryBoarding & boarding)
        {
            const PaidFerryLegFilter lf{
                boarding.hull, boarding.embark, boarding.dock,
                boarding.landing, boarding.boardTurn, boarding.unloadTurn};
            if (std::ranges::find(legs, lf) == legs.end())
                legs.push_back(lf);
        }

        MilliFunds tightenPaidFerryMinGain(
            MilliFunds curMin, MilliFunds preferredGain, MilliFunds prefUtility, double prefFrac,
            MilliFunds relaxedTotal, MilliFunds floor) noexcept
        {
            if (preferredGain <= 0 || relaxedTotal <= floor)
                return curMin;
            constexpr MilliFunds PAID_FERRY_FRAC_ROUNDING_PAD = 3;
            const MilliFunds gap = relaxedTotal - floor;
            if (prefFrac < 1.0 && gap >= prefUtility)
                return curMin;
            const MilliFunds allowedDrop = (prefFrac > 0.0 && prefFrac < 1.0)
                ? static_cast<MilliFunds>(std::ceil(static_cast<double>(gap + PAID_FERRY_FRAC_ROUNDING_PAD) / prefFrac))
                : gap;
            const MilliFunds tight = preferredGain > allowedDrop ? (preferredGain - allowedDrop) : 0;
            return std::max(curMin, tight);
        }

        struct PaidFerryRelaxState
        {
            bool hasBound{false};
            bool isExact{false};
            bool canTighten{true};
            MilliFunds boundVal{0};
            MilliFunds refGain{0};
            MilliFunds refUtil{0};
            double refFrac{1.0};
        };

        template <typename VisitRelaxed>
        bool runPaidFerryRelaxedProbe(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl, int site, int ti,
            const GreedyTurnOutcome & state, const ProductionFerryBoarding & boarding, MilliFunds gain,
            MilliFunds screenSlack, bool clearSched, const std::int64_t & workSpent,
            const ProductionPlan & localBest, VisitRelaxed & applyRelaxed, MilliFunds & relaxedTotalOut)
        {
            std::vector<MilliFunds> extraIncByWave;
            computePaidFerryExtraIncomeByWave(mdl, site, ti, state, extraIncByWave);
            const MilliFunds curFloor = std::max(localBest.totalValue, ctx.seedFloor);
            ProductionPlan relaxedBest = localBest;
            relaxedBest.totalValue = curFloor;
            relaxedBest.budgetExhausted = false;
            {
                ScopedPaidFerryRelaxGuard relax(Access::fast(mdl), extraIncByWave);
                applyRelaxed(boarding, gain, relaxedBest, screenSlack, clearSched);
            }
            if (relaxedBest.budgetExhausted || workSpent >= ctx.branchWorkBudget)
                return false;
            relaxedTotalOut = relaxedBest.totalValue;
            return true;
        }

        template <typename Visit, typename VisitRelaxed, typename RecordPrune>
        bool stepLastCompactPaidFerryOffer(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl, int site, int ti,
            const GreedyTurnOutcome & state, const std::optional<ProductionFerryBoarding> & preferred,
            MilliFunds screenSlack, bool noE0Pad, const std::int64_t & workSpent,
            const ProductionPlan & localBest, Visit & apply, VisitRelaxed & applyRelaxed,
            RecordPrune & recordFerryPrune, bool & checkedRelax, bool & prunedRelax,
            PaidFerryRelaxState & relaxState, MilliFunds & effMinReqGain,
            std::vector<ProductionFerryBoarding> & triedLastCompact,
            const ProductionFerryBoarding & boarding, MilliFunds gain)
        {
            if (workSpent >= ctx.branchWorkBudget || gain <= 0)
                return false;
            if (!checkedRelax && !boarding.captures.empty())
            {
                checkedRelax = true;
                MilliFunds relaxedVal = 0;
                if (runPaidFerryRelaxedProbe(ctx, mdl, site, ti, state, boarding, gain, screenSlack,
                                             false, workSpent, localBest, applyRelaxed, relaxedVal))
                {
                    relaxState = {true, true, noE0Pad, relaxedVal, gain, gain, 1.0};
                    const MilliFunds curFloor = std::max(localBest.totalValue, ctx.seedFloor);
                    if (relaxState.boundVal <= curFloor)
                    {
                        recordFerryPrune(curFloor);
                        prunedRelax = true;
                        return false;
                    }
                    if (noE0Pad)
                    {
                        effMinReqGain = tightenPaidFerryMinGain(
                            effMinReqGain, gain, gain, 1.0, relaxState.boundVal, curFloor);
                        if (effMinReqGain > 0)
                            recordFerryPrune(curFloor);
                    }
                }
            }
            const MilliFunds curFloorNow = std::max(localBest.totalValue, ctx.seedFloor);
            if (relaxState.hasBound && relaxState.boundVal <= curFloorNow)
            {
                recordFerryPrune(curFloorNow);
                prunedRelax = true;
                return false;
            }
            if (relaxState.hasBound && relaxState.canTighten)
            {
                effMinReqGain = tightenPaidFerryMinGain(
                    effMinReqGain, relaxState.refGain, relaxState.refUtil, relaxState.refFrac,
                    relaxState.boundVal, curFloorNow);
            }
            if (gain < effMinReqGain)
            {
                recordFerryPrune(curFloorNow);
                return false;
            }
            if (preferred != boarding)
            {
                triedLastCompact.push_back(boarding);
                apply(boarding, gain);
            }
            return workSpent < ctx.branchWorkBudget;
        }

        template <typename Visit, typename VisitRelaxed, typename RecordPrune>
        bool stepStage1CompactPaidFerryOffer(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl, int site, int ti,
            const GreedyTurnOutcome & state, const std::optional<ProductionFerryBoarding> & preferred,
            MilliFunds screenSlack, bool noE0Pad, const std::int64_t & workSpent,
            const ProductionPlan & localBest, Visit & apply, VisitRelaxed & applyRelaxed,
            RecordPrune & recordFerryPrune, bool & checkedCompactMaxRelax,
            PaidFerryRelaxState & globalRelax, MilliFunds & dynCompactMinGain,
            std::vector<ProductionFerryBoarding> & triedCompact,
            std::vector<PaidFerryLegFilter> & stage1CollidedLegs,
            std::vector<CollidingPaidFerryOffer> & stage2Candidates,
            const ProductionFerryBoarding & boarding, MilliFunds gain)
        {
            if (workSpent >= ctx.branchWorkBudget || gain <= 0)
                return false;
            if (!checkedCompactMaxRelax && !boarding.captures.empty())
            {
                checkedCompactMaxRelax = true;
                if (!globalRelax.hasBound || (!globalRelax.isExact && gain < globalRelax.refGain))
                {
                    MilliFunds relaxedVal = 0;
                    if (runPaidFerryRelaxedProbe(ctx, mdl, site, ti, state, boarding, gain, screenSlack,
                                                 true, workSpent, localBest, applyRelaxed, relaxedVal))
                    {
                        globalRelax = {true, true, noE0Pad, relaxedVal, gain, gain, 1.0};
                        const MilliFunds curFloor = std::max(localBest.totalValue, ctx.seedFloor);
                        if (globalRelax.boundVal <= curFloor)
                        {
                            recordFerryPrune(curFloor);
                            return false;
                        }
                    }
                }
            }
            const MilliFunds curFloorNow = std::max(localBest.totalValue, ctx.seedFloor);
            if (globalRelax.hasBound && globalRelax.boundVal <= curFloorNow)
            {
                recordFerryPrune(curFloorNow);
                return false;
            }
            if (globalRelax.hasBound && globalRelax.canTighten)
            {
                dynCompactMinGain = tightenPaidFerryMinGain(
                    dynCompactMinGain, globalRelax.refGain, globalRelax.refUtil, globalRelax.refFrac,
                    globalRelax.boundVal, curFloorNow);
            }
            // Offers arrive sorted descending by exact gain, so the first sub-threshold offer ends Stage 1.
            if (gain < dynCompactMinGain)
            {
                recordFerryPrune(curFloorNow);
                return false;
            }
            if (preferred != boarding)
            {
                triedCompact.push_back(boarding);
                ScopedPaidFerryCollisionWatch watch(Access::fast(mdl));
                apply(boarding, gain);
                if (watch.collided)
                    recordCollidedLeg(stage1CollidedLegs, boarding);
                if (watch.collided || !boarding.captures.empty())
                    stage2Candidates.push_back({ti, boarding, gain, watch.collided});
            }
            return workSpent < ctx.branchWorkBudget;
        }

        template <typename Visit, typename VisitRelaxed>
        void visitExactPaidFerryChoices(const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
                                        int site, int ti, const GreedyTurnOutcome & state,
                                        const std::optional<ProductionFerryBoarding> & preferred,
                                        MilliFunds preferredGain,
                                        std::span<const ProductionBuildOrder> purchased, std::int64_t & workSpent,
                                        ProductionPlan & localBest,
                                        Visit apply, VisitRelaxed applyRelaxed, MilliFunds minRequiredGain = 0,
                                        std::span<const CollidingPaidFerryOffer> preCollidingOffers = {},
                                        double prefFrac = 1.0, MilliFunds prefUtility = 0,
                                        std::optional<MilliFunds> precomputedScreenSlack = std::nullopt)
        {
            const auto markExhaustedOnExit = qScopeGuard([&] {
                if (workSpent >= ctx.branchWorkBudget)
                    localBest.budgetExhausted = true;
            });
            if (workSpent >= ctx.branchWorkBudget || !canVisitPaidFerryChoices(mdl, site, ti, state))
                return;
            const auto & input = Access::input(mdl);
            const auto & fast = Access::fast(mdl);
            const auto recordFerryPrune = [&](MilliFunds floorVal) {
                if (ctx.leaveOneOut != nullptr && !fast.relaxPaidFerryPassengerCollisions)
                    ctx.leaveOneOut->recordPrunedOrders(input, ctx.sites, purchased, floorVal);
            };
            const ProductionFerryWork work{workSpent, ctx.branchWorkBudget, false, fast.paidFerryCollisionSink, fast.relaxPaidFerryPassengerCollisions};
            const auto fundsAfterPurchase = state.remainingFunds - Access::templateCostFor(mdl, site, ti, 0);
            const auto & legs = fast.snap().boughtTransportBySiteCapTmpl;
            const auto templateCount = input.templates.size();
            bool anotherPaidRiderPossible = false;
            for (const int other : ctx.sites)
            {
                if (!work.charge())
                    return;
                if (other == site || fast.siteMinBuildableCost[other] > fundsAfterPurchase)
                    continue;
                const auto & siteInfo = input.sites[other];
                if (!work.charge(static_cast<std::int64_t>(purchased.size())))
                    return;
                if (std::ranges::find(purchased, siteInfo.tile, &ProductionBuildOrder::tile) != purchased.end())
                    continue;
                for (const int candidate : siteInfo.buildableTemplateIndices)
                {
                    if (!work.charge())
                        return;
                    if (candidate < 0 || static_cast<std::size_t>(candidate) >= templateCount)
                        continue;
                    const auto & rider = input.templates[candidate];
                    const auto key = static_cast<std::size_t>(other) * templateCount + candidate;
                    if (!rider.canCapture || rider.captureRate <= 0 || rider.movementPoints <= 0 ||
                        key >= legs.size() || legs[key].empty())
                        continue;
                    const auto cost = Access::templateCostFor(mdl, other, candidate, 0);
                    if (cost > 0 && cost <= fundsAfterPurchase)
                    {
                        anotherPaidRiderPossible = true;
                        break;
                    }
                }
                if (anotherPaidRiderPossible)
                    break;
            }
            const PaidFerryResidualSlack slackInfo = computePaidFerryResidualSlack(mdl, site, ti, state);
            if (input.disableSearchBounds || slackInfo.anyResidualCombat)
            {
                const ProductionFerryOfferVisitor visit = [&](const ProductionFerryBoarding & boarding, MilliFunds gain) {
                    if (preferred != boarding)
                        apply(boarding, gain);
                    return workSpent < ctx.branchWorkBudget;
                };
                const ProductionFerryEnumeration enumerate{work, visit, anotherPaidRiderPossible, false, 0, nullptr};
                Access::visitPaidFerryCaptures(mdl, site, ti, state, enumerate);
                return;
            }
            const MilliFunds screenSlack = precomputedScreenSlack.has_value()
                ? *precomputedScreenSlack
                : slackInfo.maxSlack;
            const bool noE0Pad = site >= 0 && static_cast<std::size_t>(site) < fast.siteHasE0PadEvent.size() &&
                fast.siteHasE0PadEvent[static_cast<std::size_t>(site)] == 0;
            MilliFunds effMinReqGain = minRequiredGain;
            if (fast.relaxPaidFerryPassengerCollisions)
            {
                // Inside a parent relaxed probe, a single upper-bound relaxed step bounds all paid-ferry choices here.
                std::optional<ProductionFerryBoarding> bestBoarding =
                    (preferred.has_value() && !preferred->captures.empty() && preferredGain > 0)
                    ? preferred : std::nullopt;
                MilliFunds bestGain = bestBoarding.has_value() ? preferredGain : 0;
                if (!bestBoarding.has_value())
                {
                    std::optional<ProductionFerryBoarding> fastSolo;
                    const MilliFunds fastUb = Access::probePaidFerryFastSoloAndUpperBound(
                        mdl, site, ti, state, &work, fastSolo);
                    if (workSpent >= ctx.branchWorkBudget || fastUb <= 0 || fastUb < effMinReqGain)
                        return;
                    if (fastSolo.has_value() && !fastSolo->captures.empty())
                    {
                        bestBoarding = std::move(fastSolo);
                        bestGain = fastUb;
                    }
                    else
                    {
                        const ProductionFerryOfferVisitor pickMax = [&](const ProductionFerryBoarding & boarding, MilliFunds gain) {
                            if (gain > bestGain && !boarding.captures.empty())
                            {
                                bestGain = gain;
                                bestBoarding = boarding;
                            }
                            return workSpent < ctx.branchWorkBudget;
                        };
                        const ProductionFerryEnumeration compactPick{work, pickMax, false, true, effMinReqGain, nullptr};
                        Access::visitPaidFerryCaptures(mdl, site, ti, state, compactPick);
                    }
                }
                if (bestBoarding.has_value() && bestGain > 0 && workSpent < ctx.branchWorkBudget)
                {
                    std::vector<MilliFunds> extraIncByWave;
                    computePaidFerryExtraIncomeByWave(mdl, site, ti, state, extraIncByWave);
                    for (std::size_t w = 0; w < extraIncByWave.size() && w < fast.paidFerryRelaxedExtraIncomeByWave.size(); ++w)
                        extraIncByWave[w] += fast.paidFerryRelaxedExtraIncomeByWave[w];
                    ScopedPaidFerryRelaxGuard relax(fast, extraIncByWave);
                    applyRelaxed(*bestBoarding, bestGain, localBest, screenSlack, anotherPaidRiderPossible);
                }
                return;
            }
            if (!anotherPaidRiderPossible)
            {
                // For the last paid rider, a single claim-relaxed probe certifies whether any alternative chain can beat curFloor.
                if (preferred.has_value() && !preferred->captures.empty() && preferredGain > 0)
                {
                    std::vector<MilliFunds> extraIncByWave;
                    computePaidFerryExtraIncomeByWave(mdl, site, ti, state, extraIncByWave);
                    const MilliFunds curFloor = std::max(localBest.totalValue, ctx.seedFloor);
                    ProductionPlan relaxedBest = localBest;
                    relaxedBest.totalValue = curFloor;
                    relaxedBest.budgetExhausted = false;
                    {
                        ScopedPaidFerryRelaxGuard relax(fast, extraIncByWave);
                        applyRelaxed(*preferred, preferredGain, relaxedBest, screenSlack, false);
                    }
                    if (!relaxedBest.budgetExhausted)
                    {
                        if (relaxedBest.totalValue <= curFloor)
                        {
                            recordFerryPrune(curFloor);
                            return;
                        }
                        effMinReqGain = tightenPaidFerryMinGain(
                            effMinReqGain, preferredGain, prefUtility, prefFrac, relaxedBest.totalValue, curFloor);
                        if (effMinReqGain > 0)
                            recordFerryPrune(curFloor);
                    }
                }
                else
                {
                    // Probe fast solo route with optimistic chain UB before scanning all embark/dock pairs.
                    std::optional<ProductionFerryBoarding> fastSolo;
                    const MilliFunds fastUb = Access::probePaidFerryFastSoloAndUpperBound(
                        mdl, site, ti, state, &work, fastSolo);
                    if (workSpent >= ctx.branchWorkBudget || fastUb <= 0 || fastUb < effMinReqGain)
                    {
                        if (fastUb > 0 && fastUb < effMinReqGain)
                            recordFerryPrune(std::max(localBest.totalValue, ctx.seedFloor));
                        return;
                    }
                    bool solvedRelaxPre = false;
                    if (fastSolo.has_value() && !fastSolo->captures.empty())
                    {
                        std::vector<MilliFunds> extraIncByWave;
                        computePaidFerryExtraIncomeByWave(mdl, site, ti, state, extraIncByWave);
                        const MilliFunds curFloor = std::max(localBest.totalValue, ctx.seedFloor);
                        ProductionPlan relaxedBest = localBest;
                        relaxedBest.totalValue = curFloor;
                        relaxedBest.budgetExhausted = false;
                        {
                            ScopedPaidFerryRelaxGuard relax(fast, extraIncByWave);
                            applyRelaxed(*fastSolo, fastUb, relaxedBest, screenSlack, false);
                        }
                        if (!relaxedBest.budgetExhausted && workSpent < ctx.branchWorkBudget)
                        {
                            solvedRelaxPre = true;
                            if (relaxedBest.totalValue <= curFloor)
                            {
                                recordFerryPrune(curFloor);
                                return;
                            }
                            if (noE0Pad)
                            {
                                effMinReqGain = tightenPaidFerryMinGain(
                                    effMinReqGain, fastUb, fastUb, 1.0, relaxedBest.totalValue, curFloor);
                                if (effMinReqGain > 0)
                                    recordFerryPrune(curFloor);
                                if (effMinReqGain > fastUb)
                                    return;
                            }
                        }
                    }
                    if (!solvedRelaxPre)
                    {
                        // Compact Stage 1 emits itineraries sorted descending by exact gain; certify max gain before applying any offer.
                        bool checkedLastRelax = false;
                        bool prunedLastRelax = false;
                        PaidFerryRelaxState lastRelax;
                        std::vector<ProductionFerryBoarding> triedLastCompact;
                        const ProductionFerryOfferVisitor visitLastCompact = [&](const ProductionFerryBoarding & boarding, MilliFunds gain) {
                            return stepLastCompactPaidFerryOffer(
                                ctx, mdl, site, ti, state, preferred, screenSlack, noE0Pad, workSpent, localBest,
                                apply, applyRelaxed, recordFerryPrune, checkedLastRelax, prunedLastRelax,
                                lastRelax, effMinReqGain, triedLastCompact, boarding, gain);
                        };
                        const ProductionFerryEnumeration compactEnum{work, visitLastCompact, false, true, effMinReqGain, nullptr};
                        Access::visitPaidFerryCaptures(mdl, site, ti, state, compactEnum);
                        if (prunedLastRelax || !checkedLastRelax || workSpent >= ctx.branchWorkBudget)
                            return;
                        const MilliFunds curFloorAfter = std::max(localBest.totalValue, ctx.seedFloor);
                        if (lastRelax.hasBound && lastRelax.boundVal <= curFloorAfter)
                        {
                            recordFerryPrune(curFloorAfter);
                            return;
                        }
                        if (lastRelax.hasBound && lastRelax.canTighten)
                        {
                            effMinReqGain = tightenPaidFerryMinGain(
                                effMinReqGain, lastRelax.refGain, lastRelax.refUtil, lastRelax.refFrac,
                                lastRelax.boundVal, curFloorAfter);
                            if (effMinReqGain > 0)
                                recordFerryPrune(curFloorAfter);
                        }
                        const ProductionFerryOfferVisitor visitRest = [&](const ProductionFerryBoarding & boarding, MilliFunds gain) {
                            if (preferred != boarding && std::ranges::find(triedLastCompact, boarding) == triedLastCompact.end())
                                apply(boarding, gain);
                            return workSpent < ctx.branchWorkBudget;
                        };
                        const ProductionFerryEnumeration restEnum{work, visitRest, false, false, effMinReqGain, nullptr};
                        Access::visitPaidFerryCaptures(mdl, site, ti, state, restEnum);
                        return;
                    }
                }
                const ProductionFerryOfferVisitor visit = [&](const ProductionFerryBoarding & boarding, MilliFunds gain) {
                    if (preferred != boarding)
                        apply(boarding, gain);
                    return workSpent < ctx.branchWorkBudget;
                };
                const ProductionFerryEnumeration enumerate{work, visit, false, false, effMinReqGain, nullptr};
                Access::visitPaidFerryCaptures(mdl, site, ti, state, enumerate);
                return;
            }
            // Global hull-relaxed upper-bound probe certifies whether any alternative itinerary can beat curFloor.
            PaidFerryRelaxState globalRelax{false, false, true, 0, preferredGain, prefUtility, prefFrac};
            if (preferred.has_value() && !preferred->captures.empty() && preferredGain > 0)
            {
                MilliFunds relaxedVal = 0;
                if (runPaidFerryRelaxedProbe(ctx, mdl, site, ti, state, *preferred, preferredGain, screenSlack,
                                             true, workSpent, localBest, applyRelaxed, relaxedVal))
                {
                    globalRelax.hasBound = true;
                    globalRelax.isExact = true;
                    globalRelax.boundVal = relaxedVal;
                    const MilliFunds curFloor = std::max(localBest.totalValue, ctx.seedFloor);
                    if (globalRelax.boundVal <= curFloor)
                    {
                        recordFerryPrune(curFloor);
                        return;
                    }
                    effMinReqGain = tightenPaidFerryMinGain(
                        effMinReqGain, preferredGain, prefUtility, prefFrac, globalRelax.boundVal, curFloor);
                    if (effMinReqGain > 0)
                        recordFerryPrune(curFloor);
                }
            }
            else
            {
                std::optional<ProductionFerryBoarding> fastSolo;
                const MilliFunds fastUb = Access::probePaidFerryFastSoloAndUpperBound(
                    mdl, site, ti, state, &work, fastSolo);
                if (workSpent >= ctx.branchWorkBudget || fastUb <= 0 || fastUb < effMinReqGain)
                {
                    if (fastUb > 0 && fastUb < effMinReqGain)
                        recordFerryPrune(std::max(localBest.totalValue, ctx.seedFloor));
                    return;
                }
                if (fastSolo.has_value() && !fastSolo->captures.empty())
                {
                    MilliFunds relaxedVal = 0;
                    if (runPaidFerryRelaxedProbe(ctx, mdl, site, ti, state, *fastSolo, fastUb, screenSlack,
                                                 true, workSpent, localBest, applyRelaxed, relaxedVal))
                    {
                        globalRelax = {true, false, noE0Pad, relaxedVal, fastUb, fastUb, 1.0};
                        const MilliFunds curFloor = std::max(localBest.totalValue, ctx.seedFloor);
                        if (globalRelax.boundVal <= curFloor)
                        {
                            recordFerryPrune(curFloor);
                            return;
                        }
                        if (noE0Pad)
                        {
                            effMinReqGain = tightenPaidFerryMinGain(
                                effMinReqGain, fastUb, fastUb, 1.0, globalRelax.boundVal, curFloor);
                            if (effMinReqGain > 0)
                                recordFerryPrune(curFloor);
                            if (effMinReqGain > fastUb)
                                return;
                        }
                    }
                }
            }
            // True Lazy CBS: Stage 1 solves best chain per hull itinerary, Stage 2 verifies each itinerary via relaxed upper bound.
            std::vector<CollidingPaidFerryOffer> stage2Candidates;
            std::vector<PaidFerryLegFilter> stage1CollidedLegs;
            for (const auto & offer : preCollidingOffers)
            {
                if (offer.templateIndex != ti)
                    continue;
                stage2Candidates.push_back(offer);
                if (offer.collided)
                    recordCollidedLeg(stage1CollidedLegs, offer.boarding);
            }
            std::vector<ProductionFerryBoarding> triedCompact;
            bool checkedCompactMaxRelax = false;
            MilliFunds dynCompactMinGain = effMinReqGain;
            const ProductionFerryOfferVisitor visitCompact = [&](const ProductionFerryBoarding & boarding, MilliFunds gain) {
                return stepStage1CompactPaidFerryOffer(
                    ctx, mdl, site, ti, state, preferred, screenSlack, noE0Pad, workSpent, localBest,
                    apply, applyRelaxed, recordFerryPrune, checkedCompactMaxRelax, globalRelax, dynCompactMinGain,
                    triedCompact, stage1CollidedLegs, stage2Candidates, boarding, gain);
            };
            const ProductionFerryEnumeration compactEnum{work, visitCompact, false, true, effMinReqGain, nullptr};
            Access::visitPaidFerryCaptures(mdl, site, ti, state, compactEnum);
            if (stage2Candidates.empty() || workSpent >= ctx.branchWorkBudget)
                return;
            const MilliFunds curFloor2 = std::max(localBest.totalValue, ctx.seedFloor);
            if (globalRelax.hasBound && globalRelax.boundVal <= curFloor2)
            {
                recordFerryPrune(curFloor2);
                return;
            }
            MilliFunds stage2MinGain = (globalRelax.hasBound && globalRelax.canTighten)
                ? tightenPaidFerryMinGain(
                      dynCompactMinGain, globalRelax.refGain, globalRelax.refUtil, globalRelax.refFrac,
                      globalRelax.boundVal, curFloor2)
                : dynCompactMinGain;
            if (stage2MinGain > 0)
                recordFerryPrune(curFloor2);
            if (!globalRelax.hasBound && workSpent < ctx.branchWorkBudget)
            {
                // When preferred was non-paid (e.g. live boat), use Stage 1's max-gain paid chain for the global hull-relaxed bound.
                const auto bestIt = std::ranges::max_element(stage2Candidates, {}, &CollidingPaidFerryOffer::gain);
                if (bestIt != stage2Candidates.end() && bestIt->gain > 0 && !bestIt->boarding.captures.empty())
                {
                    std::vector<MilliFunds> globalExtraInc;
                    computePaidFerryExtraIncomeByWave(mdl, site, ti, state, globalExtraInc);
                    ProductionPlan relaxedBest = localBest;
                    relaxedBest.totalValue = curFloor2;
                    relaxedBest.budgetExhausted = false;
                    {
                        ScopedPaidFerryRelaxGuard relax(fast, globalExtraInc);
                        applyRelaxed(bestIt->boarding, bestIt->gain, relaxedBest, screenSlack, true);
                    }
                    if (!relaxedBest.budgetExhausted)
                    {
                        if (relaxedBest.totalValue <= curFloor2)
                        {
                            recordFerryPrune(curFloor2);
                            return;
                        }
                        if (noE0Pad)
                        {
                            stage2MinGain = tightenPaidFerryMinGain(
                                stage2MinGain, bestIt->gain, bestIt->gain, 1.0, relaxedBest.totalValue, curFloor2);
                            if (stage2MinGain > 0)
                                recordFerryPrune(curFloor2);
                        }
                    }
                }
            }
            std::stable_sort(stage2Candidates.begin(), stage2Candidates.end(),
                [](const CollidingPaidFerryOffer & a, const CollidingPaidFerryOffer & b) {
                    return a.gain > b.gain;
                });
            using HullRelaxKey = std::tuple<std::ptrdiff_t, int, int, int, int, std::int32_t, std::int32_t>;
            struct HullRelaxInfo
            {
                bool exhausted{false};
                MilliFunds maxTotal{0};
                MilliFunds refGain{0};
            };
            struct VerifiedPaidFerryLeg
            {
                PaidFerryLegFilter lf;
                HullRelaxKey rKey;
            };
            std::map<HullRelaxKey, HullRelaxInfo> checkedHullRelax;
            std::vector<VerifiedPaidFerryLeg> verifiedLegs;
            std::vector<MilliFunds> extraIncByWave;
            for (const auto & offer : stage2Candidates)
            {
                if (workSpent >= ctx.branchWorkBudget)
                    break;
                if (offer.gain < stage2MinGain)
                    continue;
                const PaidFerryLegFilter lf{
                    offer.boarding.hull, offer.boarding.embark, offer.boarding.dock,
                    offer.boarding.landing, offer.boarding.boardTurn, offer.boarding.unloadTurn};
                const bool seenLeg = std::ranges::any_of(verifiedLegs, [&](const VerifiedPaidFerryLeg & v) {
                    return v.lf == lf;
                });
                if (seenLeg)
                    continue;
                const HullRelaxKey rKey{
                    offer.boarding.hull, offer.boarding.embark.x, offer.boarding.embark.y,
                    offer.boarding.dock.x, offer.boarding.dock.y, offer.boarding.boardTurn, offer.boarding.unloadTurn};
                const MilliFunds curFloor = std::max(localBest.totalValue, ctx.seedFloor);
                HullRelaxInfo info;
                if (const auto hit = checkedHullRelax.find(rKey); hit != checkedHullRelax.end())
                {
                    info = hit->second;
                }
                else
                {
                    const PaidFerryHullFilter hFilter{
                        offer.boarding.hull, offer.boarding.dock, offer.boarding.unloadTurn};
                    computePaidFerryExtraIncomeByWave(mdl, site, ti, state, extraIncByWave, &hFilter);
                    const MilliFunds legScreenSlack =
                        computePaidFerryResidualScreenSlack(mdl, site, ti, state, &hFilter);
                    ProductionPlan relaxedBest = localBest;
                    relaxedBest.totalValue = curFloor;
                    relaxedBest.budgetExhausted = false;
                    {
                        ScopedPaidFerryRelaxGuard relax(fast, extraIncByWave);
                        applyRelaxed(offer.boarding, offer.gain, relaxedBest, legScreenSlack, false);
                    }
                    info = {relaxedBest.budgetExhausted, relaxedBest.totalValue, offer.gain};
                    checkedHullRelax.emplace(rKey, info);
                }
                if (info.exhausted || info.maxTotal > curFloor)
                    verifiedLegs.push_back({lf, rKey});
                else
                    recordFerryPrune(curFloor);
            }
            if (verifiedLegs.empty() || workSpent >= ctx.branchWorkBudget)
                return;
            const ProductionFerryOfferVisitor visitFallback = [&](const ProductionFerryBoarding & boarding, MilliFunds gain) {
                if (preferred != boarding && std::ranges::find(triedCompact, boarding) == triedCompact.end())
                    apply(boarding, gain);
                return workSpent < ctx.branchWorkBudget;
            };
            // Stage 2a expands claim schedules; Stage 2b expands alternate footprints only if a tile collision occurred.
            for (const auto & vLeg : verifiedLegs)
            {
                if (workSpent >= ctx.branchWorkBudget)
                    break;
                const MilliFunds curFloor = std::max(localBest.totalValue, ctx.seedFloor);
                const auto & info = checkedHullRelax[vLeg.rKey];
                if (!info.exhausted && info.maxTotal <= curFloor)
                {
                    recordFerryPrune(curFloor);
                    continue;
                }
                MilliFunds legMinGain = stage2MinGain;
                if (!info.exhausted && noE0Pad)
                {
                    legMinGain = tightenPaidFerryMinGain(
                        stage2MinGain, info.refGain, info.refGain, 1.0, info.maxTotal, curFloor);
                    if (legMinGain > 0)
                        recordFerryPrune(curFloor);
                }
                bool legCollided = std::ranges::find(stage1CollidedLegs, vLeg.lf) != stage1CollidedLegs.end();
                {
                    ScopedPaidFerryCollisionWatch watch(fast);
                    const ProductionFerryEnumeration schedEnum{work, visitFallback, false, false, legMinGain, &vLeg.lf};
                    Access::visitPaidFerryCaptures(mdl, site, ti, state, schedEnum);
                    if (watch.collided)
                        legCollided = true;
                }
                if (legCollided && workSpent < ctx.branchWorkBudget)
                {
                    const ProductionFerryEnumeration exactEnum{work, visitFallback, true, false, legMinGain, &vLeg.lf};
                    Access::visitPaidFerryCaptures(mdl, site, ti, state, exactEnum);
                }
            }
        }

        void refillEarlierExactSites(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            const std::vector<std::size_t> & openEarlier, std::size_t idx,
            const GreedyTurnOutcome & st, std::vector<ProductionBuildOrder> & ord,
            bool addedAny, std::int64_t & workSpent, ProductionPlan & localBest)
        {
            if (workSpent >= ctx.branchWorkBudget)
            {
                localBest.budgetExhausted = true;
                return;
            }
            if (idx >= openEarlier.size())
            {
                if (addedAny)
                    considerExactLeaf(ctx, mdl, st, ord, workSpent, localBest);
                return;
            }
            ++workSpent;
            refillEarlierExactSites(ctx, mdl, openEarlier, idx + 1, st, ord, addedAny, workSpent, localBest);
            const std::size_t p = openEarlier[idx];
            const int fillSite = ctx.sites[p];
            const auto & input = Access::input(mdl);
            const auto & fast = Access::fast(mdl);
            if (static_cast<std::size_t>(fillSite) < fast.siteMinBuildableCost.size() &&
                st.remainingFunds < fast.siteMinBuildableCost[static_cast<std::size_t>(fillSite)])
            {
                return;
            }
            const std::size_t nRootTmpls = input.templates.size();
            std::vector<CandidateScore> scoredEarlier;
            for (const int ti : input.sites[static_cast<std::size_t>(fillSite)].buildableTemplateIndices)
            {
                if (ti < 0 || ti >= static_cast<int>(nRootTmpls))
                    continue;
                const MilliFunds tc = Access::templateCostFor(mdl, fillSite, ti, 0);
                if (tc <= 0 || tc > st.remainingFunds)
                    continue;
                if (ctx.rootUtilBySiteTmpl[static_cast<std::size_t>(fillSite) * nRootTmpls + static_cast<std::size_t>(ti)] > 0)
                    continue;
                const ProductionFerryWork work{workSpent, ctx.branchWorkBudget, false, fast.paidFerryCollisionSink, fast.relaxPaidFerryPassengerCollisions};
                if (!work.charge(elementaryProdEvalCost(input)))
                {
                    localBest.budgetExhausted = true;
                    return;
                }
                const CandidateScore sc = Access::quotePurchaseReadOnly(mdl, fillSite, ti, 0, st, &work);
                if (work.exhausted)
                {
                    localBest.budgetExhausted = true;
                    return;
                }
                if (sc.utility > 0)
                    scoredEarlier.push_back(sc);
            }
            auto candidates = sortedPositiveCandidates(std::move(scoredEarlier));
            pruneExactDominatedCandidates(mdl, fillSite, candidates);
            const auto applyTo = [&](int ti, const ProductionFerryBoarding * boarding, ProductionPlan & targetBest,
                                     bool allowPaidFerry = true,
                                     std::optional<MilliFunds> enumeratedCaptureGain = std::nullopt,
                                     bool keepStateClaims = false, MilliFunds relaxScreenSlack = 0,
                                     bool clearFerrySchedule = false) {
                const ProductionFerryWork work{workSpent, ctx.branchWorkBudget, false, fast.paidFerryCollisionSink, fast.relaxPaidFerryPassengerCollisions};
                if (!work.charge(elementaryProdEvalCost(input)))
                    return;
                GreedyTurnOutcome next = st;
                auto sc = Access::quotePurchase(mdl, fillSite, ti, 0, next, true, boarding, &work, allowPaidFerry, enumeratedCaptureGain);
                const MilliFunds extraScreen = std::max<MilliFunds>(
                    0, relaxScreenSlack - std::max(sc.residualScreenGain, sc.residualCombatGain));
                if (keepStateClaims && extraScreen > 0)
                {
                    const __int128 sum = static_cast<__int128>(sc.utility) + extraScreen;
                    sc.utility = static_cast<MilliFunds>(std::min<__int128>(std::numeric_limits<MilliFunds>::max(), sum));
                }
                if (work.exhausted || sc.utility <= 0 || (boarding != nullptr && sc.ferryBoarding != *boarding))
                    return;
                Access::advancePurchase(mdl, next, sc, fillSite);
                if (keepStateClaims)
                {
                    next.claims = st.claims;
                    next.screens = st.screens;
                    if (clearFerrySchedule)
                    {
                        next.ferryBoardings = st.ferryBoardings;
                        if (next.boughtCapperTransportSlots > 0)
                            next.capperFerrySeatState = st.capperFerrySeatState;
                    }
                }
                ord.push_back(Access::purchaseOrder(mdl, fillSite, sc));
                refillEarlierExactSites(ctx, mdl, openEarlier, idx + 1, next, ord, true, workSpent, targetBest);
                ord.pop_back();
            };
            std::vector<CollidingPaidFerryOffer> prefCollided;
            for (const auto & score : candidates)
            {
                if (score.ferryBoarding)
                {
                    ScopedPaidFerryCollisionWatch watch(fast);
                    applyTo(score.templateIndex, nullptr, localBest);
                    if (watch.collided || !score.ferryBoarding->captures.empty())
                        prefCollided.push_back({score.templateIndex, *score.ferryBoarding,
                            unscaledPaidFerryCaptureGain(score), watch.collided});
                }
                else
                {
                    applyTo(score.templateIndex, nullptr, localBest);
                }
            }
            for (const int ti : input.sites[fillSite].buildableTemplateIndices)
            {
                const auto candidate = std::ranges::find(candidates, ti, &CandidateScore::templateIndex);
                const auto preferred = candidate == candidates.end() ? std::nullopt : candidate->ferryBoarding;
                const MilliFunds prefGain = candidate == candidates.end() ? 0 :
                    unscaledPaidFerryCaptureGain(*candidate);
                const double prefFrac = candidate == candidates.end() ? 1.0 : candidate->coveredReliefShare;
                const MilliFunds prefUtility = candidate == candidates.end() ? 0 : candidate->utility;
                if (preferred)
                    applyTo(ti, nullptr, localBest, false);
                if (!canVisitPaidFerryChoices(mdl, fillSite, ti, st))
                    continue;
                const MilliFunds tiScreenSlack = computePaidFerryResidualScreenSlack(mdl, fillSite, ti, st);
                visitExactPaidFerryChoices(ctx, mdl, fillSite, ti, st, preferred, prefGain, ord, workSpent, localBest,
                    [&](const auto & boarding, MilliFunds gain) { applyTo(ti, &boarding, localBest, true, gain); },
                    [&](const auto & boarding, MilliFunds gain, ProductionPlan & rBest, MilliFunds slack, bool clearSched) {
                        applyTo(ti, &boarding, rBest, true, gain, true, slack, clearSched);
                    },
                    0, prefCollided, prefFrac, prefUtility, tiScreenSlack);
            }
            if (workSpent >= ctx.branchWorkBudget)
                localBest.budgetExhausted = true;
        }

        void extendEarlierExactSites(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl, const GreedyTurnOutcome & leaf,
            const std::vector<ProductionBuildOrder> & orders, std::span<const std::uint8_t> usedSites,
            std::int64_t & workSpent, ProductionPlan & localBest)
        {
            const auto & input = Access::input(mdl);
            const auto & fast = Access::fast(mdl);
            const bool laterUnlock = leaf.directCapital > ctx.rootState.directCapital ||
                leaf.boughtCapperTransportSlots > ctx.rootState.boughtCapperTransportSlots ||
                leaf.boughtCombatTransportSlots > ctx.rootState.boughtCombatTransportSlots ||
                !fast.snap().guardedFerryEnemyList.empty();
            if (!laterUnlock || leaf.remainingFunds <= 0)
                return;
            std::size_t maxUsedPos = 0;
            for (std::size_t p = 0; p < usedSites.size(); ++p)
            {
                if (usedSites[p] != 0)
                    maxUsedPos = p;
            }
            std::vector<std::size_t> openEarlier;
            const auto tmplCount = input.templates.size();
            const ProductionFerryWork work{workSpent, ctx.branchWorkBudget, false, fast.paidFerryCollisionSink, fast.relaxPaidFerryPassengerCollisions};
            for (std::size_t p = 0; p < maxUsedPos; ++p)
            {
                if (usedSites[p] != 0)
                    continue;
                const int site = ctx.sites[p];
                const auto canExtend = [&](int ti) {
                    if (ti < 0 || static_cast<std::size_t>(ti) >= tmplCount)
                        return false;
                    if (canVisitPaidFerryChoices(mdl, site, ti, leaf))
                        return true;
                    const auto cost = Access::templateCostFor(mdl, site, ti, 0);
                    if (cost <= 0 || cost > leaf.remainingFunds ||
                        ctx.rootUtilBySiteTmpl[static_cast<std::size_t>(site) * tmplCount + ti] > 0 ||
                        !work.charge(elementaryProdEvalCost(input)))
                        return false;
                    return Access::quotePurchaseReadOnly(mdl, site, ti, 0, leaf, &work).utility > 0;
                };
                if (std::ranges::any_of(input.sites[site].buildableTemplateIndices, canExtend))
                    openEarlier.push_back(p);
                if (work.exhausted)
                {
                    localBest.budgetExhausted = true;
                    return;
                }
            }
            if (!openEarlier.empty())
            {
                auto fillOrders = orders;
                refillEarlierExactSites(ctx, mdl, openEarlier, 0, leaf, fillOrders, false, workSpent, localBest);
            }
        }

        void replayExactLeafOrder(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            std::span<const std::pair<int, int>> localOrderSiteTmpl, std::span<const std::size_t> order,
            std::size_t pos, const GreedyTurnOutcome & leaf, bool pending, bool directLeaf,
            const GreedyTurnOutcome & directState, std::span<const std::uint8_t> usedSites,
            std::int32_t capperOrders, std::vector<ProductionBuildOrder> & canonOrders,
            std::int64_t & workSpent, ProductionPlan & localBest);

        struct CanonStepResult
        {
            std::optional<ProductionFerryBoarding> boarding;
            MilliFunds capperGain{0};
            double coveredReliefShare{1.0};
            MilliFunds utility{0};
        };

        CanonStepResult advanceCanonOrderStep(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            std::span<const std::pair<int, int>> localOrderSiteTmpl, std::span<const std::size_t> order,
            std::size_t pos, const GreedyTurnOutcome & leaf, bool pending, bool directLeaf,
            const GreedyTurnOutcome & directState, std::span<const std::uint8_t> usedSites,
            std::int32_t capperOrders, std::vector<ProductionBuildOrder> & canonOrders,
            std::int64_t & workSpent, ProductionPlan & localBest,
            const ProductionFerryBoarding * boarding, bool allowPaidFerry,
            std::optional<MilliFunds> enumeratedCaptureGain, bool keepStateClaims = false,
            MilliFunds relaxScreenSlack = 0, bool clearFerrySchedule = false)
        {
            const auto & input = Access::input(mdl);
            const auto & fast = Access::fast(mdl);
            const auto [site, ti] = localOrderSiteTmpl[order[pos]];
            const ProductionFerryWork work{workSpent, ctx.branchWorkBudget, false, fast.paidFerryCollisionSink, fast.relaxPaidFerryPassengerCollisions};
            if (!work.charge(elementaryProdEvalCost(input)))
                return {};
            GreedyTurnOutcome next = leaf;
            auto sc = Access::quotePurchase(mdl, site, ti, 0, next, true, boarding, &work, allowPaidFerry, enumeratedCaptureGain);
            const MilliFunds extraScreen = std::max<MilliFunds>(
                0, relaxScreenSlack - std::max(sc.residualScreenGain, sc.residualCombatGain));
            if (keepStateClaims && extraScreen > 0)
            {
                const __int128 sum = static_cast<__int128>(sc.utility) + extraScreen;
                sc.utility = static_cast<MilliFunds>(std::min<__int128>(std::numeric_limits<MilliFunds>::max(), sum));
            }
            if (work.exhausted || (boarding != nullptr && sc.ferryBoarding != *boarding))
                return {};
            const bool stagedCombatTr = sc.utility <= 0 && canStageCombatFerryHelper(mdl, site, ti, 0, leaf, sc);
            const bool stagedCapTr = sc.utility <= 0 && !stagedCombatTr && capperOrders > 0 &&
                Access::canStageCapperFerryBase(mdl, site, ti, leaf, sc, capperOrders);
            if (sc.utility <= 0 && !stagedCombatTr && !stagedCapTr)
                return {};
            Access::advancePurchase(mdl, next, sc, site);
            if (keepStateClaims)
            {
                next.claims = leaf.claims;
                next.screens = leaf.screens;
                if (clearFerrySchedule)
                {
                    next.ferryBoardings = leaf.ferryBoardings;
                    if (next.boughtCapperTransportSlots > 0)
                        next.capperFerrySeatState = leaf.capperFerrySeatState;
                }
            }
            canonOrders.push_back(Access::purchaseOrder(mdl, site, sc));
            replayExactLeafOrder(ctx, mdl, localOrderSiteTmpl, order, pos + 1, next,
                (pending || stagedCapTr) && !sc.usedBoughtCapperTransport, directLeaf,
                directState, usedSites, capperOrders, canonOrders, workSpent, localBest);
            canonOrders.pop_back();
            return {sc.ferryBoarding, unscaledPaidFerryCaptureGain(sc), sc.coveredReliefShare, sc.utility};
        }

        void replayExactLeafOrder(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            std::span<const std::pair<int, int>> localOrderSiteTmpl, std::span<const std::size_t> order,
            std::size_t pos, const GreedyTurnOutcome & leaf, bool pending, bool directLeaf,
            const GreedyTurnOutcome & directState, std::span<const std::uint8_t> usedSites,
            std::int32_t capperOrders, std::vector<ProductionBuildOrder> & canonOrders,
            std::int64_t & workSpent, ProductionPlan & localBest)
        {
            if (workSpent >= ctx.branchWorkBudget)
            {
                localBest.budgetExhausted = true;
                return;
            }
            if (pos == order.size())
            {
                if (!pending && (!directLeaf || leaf != directState))
                {
                    considerExactLeaf(ctx, mdl, leaf, canonOrders, workSpent, localBest);
                    extendEarlierExactSites(ctx, mdl, leaf, canonOrders, usedSites, workSpent, localBest);
                }
                return;
            }
            const auto & fast = Access::fast(mdl);
            const auto [site, ti] = localOrderSiteTmpl[order[pos]];
            std::vector<CollidingPaidFerryOffer> prefCollided;
            CanonStepResult prefRes;
            {
                ScopedPaidFerryCollisionWatch watch(fast);
                prefRes = advanceCanonOrderStep(ctx, mdl, localOrderSiteTmpl, order, pos, leaf, pending,
                    directLeaf, directState, usedSites, capperOrders, canonOrders, workSpent, localBest, nullptr, true, std::nullopt);
                if (prefRes.boarding && (watch.collided || !prefRes.boarding->captures.empty()))
                    prefCollided.push_back({ti, *prefRes.boarding, prefRes.capperGain, watch.collided});
            }
            if (prefRes.boarding)
                advanceCanonOrderStep(ctx, mdl, localOrderSiteTmpl, order, pos, leaf, pending,
                    directLeaf, directState, usedSites, capperOrders, canonOrders, workSpent, localBest, nullptr, false, std::nullopt);
            if (!canVisitPaidFerryChoices(mdl, site, ti, leaf))
                return;
            const MilliFunds tiScreenSlack = computePaidFerryResidualScreenSlack(mdl, site, ti, leaf);
            visitExactPaidFerryChoices(ctx, mdl, site, ti, leaf, prefRes.boarding, prefRes.capperGain, canonOrders, workSpent, localBest,
                [&](const auto & boarding, MilliFunds gain) {
                    advanceCanonOrderStep(ctx, mdl, localOrderSiteTmpl, order, pos, leaf, pending,
                        directLeaf, directState, usedSites, capperOrders, canonOrders, workSpent, localBest, &boarding, true, gain);
                },
                [&](const auto & boarding, MilliFunds gain, ProductionPlan & rBest, MilliFunds slack, bool clearSched) {
                    advanceCanonOrderStep(ctx, mdl, localOrderSiteTmpl, order, pos, leaf, pending,
                        directLeaf, directState, usedSites, capperOrders, canonOrders, workSpent, rBest, &boarding, true, gain, true, slack, clearSched);
                },
                0, prefCollided, prefRes.coveredReliefShare, prefRes.utility, tiScreenSlack);
        }

        void evaluateExactLeafClosure(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            const GreedyTurnOutcome & state, const std::vector<ProductionBuildOrder> & localOrders,
            const std::vector<std::pair<int, int>> & localOrderSiteTmpl, std::span<const std::uint8_t> usedSites,
            bool hasStagedCapper, bool stagedCapTrPending, std::int64_t & workSpent, ProductionPlan & localBest,
            std::set<std::vector<std::pair<int, int>>> * replayedCanonOrders)
        {
            if (localOrders.empty())
                return;
            const bool allowWave1StagedLeaf = hasStagedCapper && !stagedCapTrPending &&
                ctx.minWave1CapperTransportCost < std::numeric_limits<MilliFunds>::max();
            const bool directLeaf = (!hasStagedCapper && !stagedCapTrPending) || allowWave1StagedLeaf;
            const auto & input = Access::input(mdl);
            const auto & fast = Access::fast(mdl);
            if (directLeaf)
                considerExactLeaf(ctx, mdl, state, localOrders, workSpent, localBest);
            if (localOrderSiteTmpl.size() < 2)
            {
                if (directLeaf)
                    extendEarlierExactSites(ctx, mdl, state, localOrders, usedSites, workSpent, localBest);
                return;
            }
            const std::size_t nRootTmpls = input.templates.size();
            const auto capperOrders = static_cast<std::int32_t>(std::ranges::count_if(localOrderSiteTmpl, [&](const auto & order) {
                return input.templates[order.second].canCapture;
            }));
            std::vector<std::size_t> order(localOrderSiteTmpl.size());
            std::iota(order.begin(), order.end(), 0);
            std::ranges::sort(order, [&](std::size_t a, std::size_t b) {
                return compareCanonSiteOrderPair(mdl, ctx.rootUtilBySiteTmpl, nRootTmpls, localOrderSiteTmpl, a, b);
            });
            // Canonical replay starts from rootState and explores all ferry choices for the sorted (site, tmpl) multiset once.
            if (!std::ranges::is_sorted(order))
            {
                bool shouldReplay = true;
                if (!fast.relaxPaidFerryPassengerCollisions && replayedCanonOrders != nullptr)
                {
                    std::vector<std::pair<int, int>> canonSiteTmpl;
                    canonSiteTmpl.reserve(order.size());
                    for (const std::size_t idx : order)
                        canonSiteTmpl.push_back(localOrderSiteTmpl[idx]);
                    shouldReplay = replayedCanonOrders->insert(std::move(canonSiteTmpl)).second;
                }
                if (shouldReplay)
                {
                    std::vector<ProductionBuildOrder> canonOrders;
                    canonOrders.reserve(order.size());
                    replayExactLeafOrder(ctx, mdl, localOrderSiteTmpl, order, 0, ctx.rootState, false,
                        directLeaf, state, usedSites, capperOrders, canonOrders, workSpent, localBest);
                }
            }
            if (directLeaf)
                extendEarlierExactSites(ctx, mdl, state, localOrders, usedSites, workSpent, localBest);
        }

        using ExactScoreFrame = std::vector<std::vector<CachedTemplateScore>>;

        MilliFunds evalStateWave1UpperBound(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            std::size_t pos, const GreedyTurnOutcome & state, MilliFunds wave1Budget,
            std::vector<LpSlopeSeg> & scratchHull)
        {
            scratchHull.clear();
            if (wave1Budget <= 0 || ctx.futureSites.empty())
                return 0;
            const auto corners = buildOptimisticCornerStates(
                mdl, ctx.futureSites, wave1Budget, state, ctx.sites.subspan(pos));
            for (const int fs : ctx.futureSites)
            {
                auto segs = buildOptimisticSiteSlopeHull(mdl, fs, 1, wave1Budget, state, corners);
                scratchHull = mergeTwoSlopeLists(scratchHull, segs);
            }
            return evalLpSlopeCeiling(scratchHull, wave1Budget);
        }

        FastCache::TomorrowArenaKey makeTomorrowArenaKey(
            FastCache & fast, const FastCache::TomorrowCacheKeyView & view, bool useSubCacheArena = false);
        void clearTomorrowCachesAndArenas(FastCache & fast);
        void populateCarryTomorrowKeyView(const UnifiedProductionModel & mdl, const GreedyTurnOutcome & state,
                                          std::span<const int> sites, std::int32_t cacheWave,
                                          std::vector<std::uint64_t> & coverageBits,
                                          std::vector<std::int32_t> & stopKey,
                                          FastCache::TomorrowCacheKeyView & view,
                                          const DynamicBitMask * observed = nullptr);

        bool anyFutureSiteOverrun(
            const UnifiedProductionModel & mdl, const GreedyTurnOutcome & state,
            std::span<const int> futureSites)
        {
            const auto & fast = Access::fast(mdl);
            const auto & snap = fast.snap();
            for (const int fs : futureSites)
            {
                const MilliFunds fbCap = ProdInternal::frontBoughtCapAt(snap.siteFrontComp, fs, state.frontBoughtCap);
                if (Access::isSiteOverrunAt(mdl, fs, 1, state.coverage, fbCap))
                    return true;
            }
            return false;
        }

        void buildCarryWaveBoundsForState(
            const UnifiedProductionModel & mdl, std::span<const int> futureSites,
            std::span<const int> extraSites, MilliFunds maxW1Budget,
            const GreedyTurnOutcome & baseState,
            std::vector<LpSlopeSeg> & carryAboveOrdMergedHullOut,
            MilliFunds & carryWaveSumOut, MilliFunds & carryAllowanceOut,
            std::vector<std::pair<MilliFunds, MilliFunds>> * carryWaveBoundsOut = nullptr);

        std::vector<LpSlopeSeg> trimHullPrefix(std::span<const LpSlopeSeg> segs, MilliFunds skipCost);

        void populateProjectedSubtreeKeyView(
            const UnifiedProductionModel & mdl, const GreedyTurnOutcome & state,
            std::span<const int> keySites, std::int32_t cacheWave,
            std::span<const int> w0ReadSites, std::span<const int> futureSites,
            bool includeWave2, bool projectActiveClaims,
            std::vector<std::uint64_t> & covBitsOut,
            std::vector<std::int32_t> & stopKeyOut,
            std::vector<std::int32_t> & claimsOut,
            FastCache::TomorrowCacheKeyView & viewOut)
        {
            const auto & input = Access::input(mdl);
            const auto * fast = Access::fastPtr(mdl);
            if (fast == nullptr || input.disableSearchBounds)
            {
                populateCarryTomorrowKeyView(mdl, state, keySites, cacheWave, covBitsOut, stopKeyOut, viewOut);
                viewOut.projectedClaims = projectActiveClaims;
                return;
            }
            DynamicBitMask obsMask;
            DynamicBitMask tmpMask;
            bool canProjectCov = true;
            if (!w0ReadSites.empty())
            {
                if (lookupCarryCoverageReadMask(mdl, w0ReadSites, 0, tmpMask))
                    obsMask.orWith(tmpMask);
                else
                    canProjectCov = false;
            }
            const bool needW1 = input.horizonTurns > 2 && !futureSites.empty();
            if (canProjectCov && needW1)
            {
                if (lookupCarryCoverageReadMask(mdl, futureSites, 1, tmpMask))
                    obsMask.orWith(tmpMask);
                else
                    canProjectCov = false;
            }
            const bool needW2 = includeWave2 && input.horizonTurns > MIN_HORIZON_FOR_WAVE2_SPAWN && !futureSites.empty();
            if (canProjectCov && needW2)
            {
                if (lookupCarryCoverageReadMask(mdl, futureSites, 2, tmpMask))
                    obsMask.orWith(tmpMask);
                else
                    canProjectCov = false;
            }
            if (canProjectCov && needW2)
            {
                const auto & snap = fast->snap();
                for (const int fSite : futureSites)
                {
                    const auto sIdx = static_cast<std::size_t>(fSite);
                    if (sIdx < snap.siteOverrunTurn.size() &&
                        snap.siteOverrunTurn[sIdx] < input.horizonTurns - 1 &&
                        sIdx < snap.siteOverrunEnemies.size())
                    {
                        for (const auto ei : snap.siteOverrunEnemies[sIdx])
                            obsMask.set(ei);
                    }
                }
            }
            const std::int32_t normCombatCnt =
                (state.directCapital > 0 || state.combatCount > 0 || input.totalFriendlyCombatCapital > 0) ? 1 : 0;
            const std::int32_t normCapperCnt =
                (fast->anyTransportTemplate || fast->snap().totalWaitingLiveTransportSlots > 0)
                    ? state.capperCount : 0;
            covBitsOut.resize(state.coverage.size());
            if (canProjectCov)
            {
                for (std::size_t i = 0; i < state.coverage.size(); ++i)
                    covBitsOut[i] = obsMask.test(i) ? std::bit_cast<std::uint64_t>(state.coverage[i]) : 0;
                stopKeyOut.resize(state.threatStopTurns.size());
                for (std::size_t i = 0; i < state.threatStopTurns.size(); ++i)
                    stopKeyOut[i] = obsMask.test(i) ? state.threatStopTurns[i] : input.horizonTurns;
                appendCoveredReliefKey(stopKeyOut, state.coveredRelief, &obsMask);
                appendBoughtDeterrentsKey(stopKeyOut, state.boughtDeterrents);
            }
            else
            {
                std::ranges::transform(state.coverage, covBitsOut.begin(), [](double coverage) {
                    return std::bit_cast<std::uint64_t>(coverage);
                });
                stopKeyOut.assign(state.threatStopTurns.begin(), state.threatStopTurns.end());
                appendCoveredReliefKey(stopKeyOut, state.coveredRelief);
                appendBoughtDeterrentsKey(stopKeyOut, state.boughtDeterrents);
            }
            if (projectActiveClaims)
            {
                claimsOut.clear();
                claimsOut.reserve(fast->futureMemoClaimProps.size());
                for (const int pi : fast->futureMemoClaimProps)
                {
                    const auto uPi = static_cast<std::size_t>(pi);
                    claimsOut.push_back(uPi < state.claims.size() ? state.claims[uPi] : 0);
                }
            }
            else
            {
                claimsOut.assign(state.claims.begin(), state.claims.end());
            }
            static const DynamicBitMask emptySubMask;
            const NavalState normNaval = normalizeCacheNaval(fast, state.naval);
            const DynamicBitMaskView normAbsorbedE0 =
                w0ReadSites.empty() ? emptySubMask.view() : state.absorbedE0StrikerMask.view();
            viewOut = FastCache::TomorrowCacheKeyView{
                cacheWave, state.remainingFunds, state.directCapital, state.directVehicles,
                normCombatCnt, state.screens.additionalBodies, state.screens.assignedVehicles,
                state.indirectCount, normCapperCnt, normNaval, projectActiveClaims,
                state.combatTransportSlots, state.boughtCombatTransportSlots,
                state.boughtCapperTransportSlots, state.boughtTotalCapperTransportSlots,
                state.boughtCombatTrSiteMask.view(), state.supportReservationMask.view(),
                state.capperFerrySeatState.view(), normAbsorbedE0,
                keySites, covBitsOut, claimsOut, stopKeyOut, state.frontBoughtCap};
        }

        bool stateMatchesRootWave1Inputs(const GreedyTurnOutcome & a, const GreedyTurnOutcome & b) noexcept
        {
            return a.directCapital == b.directCapital && a.directVehicles == b.directVehicles &&
                a.combatCount == b.combatCount && a.indirectCount == b.indirectCount &&
                a.capperCount == b.capperCount &&
                a.screens.additionalBodies == b.screens.additionalBodies &&
                a.screens.assignedVehicles == b.screens.assignedVehicles &&
                a.naval == b.naval &&
                a.combatTransportSlots == b.combatTransportSlots &&
                a.boughtCombatTransportSlots == b.boughtCombatTransportSlots &&
                a.boughtCapperTransportSlots == b.boughtCapperTransportSlots &&
                a.boughtTotalCapperTransportSlots == b.boughtTotalCapperTransportSlots &&
                a.boughtCombatTrSiteMask == b.boughtCombatTrSiteMask &&
                a.supportReservationMask == b.supportReservationMask &&
                a.capperFerrySeatState == b.capperFerrySeatState &&
                a.absorbedE0StrikerMask == b.absorbedE0StrikerMask &&
                a.coverage == b.coverage && a.claims == b.claims &&
                a.threatStopTurns == b.threatStopTurns &&
                a.coveredRelief == b.coveredRelief &&
                a.frontBoughtCap == b.frontBoughtCap;
        }

        const FastCache::StateBoundEntry * findOrFillStateBoundEntry(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            std::size_t pos, const GreedyTurnOutcome & state)
        {
            if (anyFutureSiteOverrun(mdl, state, ctx.futureSites))
                return nullptr;
            const auto & bt = *ctx.boundTable;
            auto & fast = const_cast<FastCache &>(Access::fast(mdl));
            if (fast.relaxPaidFerryPassengerCollisions)
                return nullptr;
            FastCache::TomorrowCacheKeyView view;
            populateProjectedSubtreeKeyView(
                mdl, state, ctx.futureSites, static_cast<std::int32_t>(pos), ctx.sites.subspan(pos), ctx.futureSites,
                false, ctx.projectActiveClaims,
                fast.scratchProjectedCovBits, fast.scratchProjectedStopKey, fast.scratchProjectedClaims, view);
            view.tomorrowFunds = bt.wave1MaxIncome + ctx.funds;
            if (const auto it = fast.stateBoundCache.find(view); it != fast.stateBoundCache.end())
                return &it->second;
            if (fast.masterTomorrowReadCache != nullptr)
            {
                if (const auto mIt = fast.masterTomorrowReadCache->stateBoundCache.find(view);
                    mIt != fast.masterTomorrowReadCache->stateBoundCache.end())
                    return &mIt->second;
            }
            FastCache::StateBoundEntry entry;
            if (pos < ctx.sites.size())
            {
                const auto w0RemSites = ctx.sites.subspan(pos);
                const auto w0Corners = buildOptimisticCornerStates(mdl, w0RemSites, ctx.funds, state);
                for (const int sIdx : w0RemSites)
                {
                    auto segs = buildOptimisticSiteSlopeHull(mdl, sIdx, 0, ctx.funds, state, w0Corners);
                    entry.wave0SuffixHull = mergeTwoSlopeLists(entry.wave0SuffixHull, segs);
                }
            }
            const MilliFunds maxW1Budget = bt.wave1MaxIncome + ctx.funds;
            if (stateMatchesRootWave1Inputs(state, ctx.rootState))
                entry.wave1Hull = bt.wave1SlopeHull;
            else
                evalStateWave1UpperBound(ctx, mdl, pos, state, maxW1Budget, entry.wave1Hull);
            entry.carryAboveOrdMergedHull = bt.carryAboveOrdMergedHull;
            entry.allCarryMergedHull = bt.allCarryMergedHull;
            entry.carryWaveSum = bt.carryWaveSum;
            entry.carrySynergyAndJumpAllowance = bt.carrySynergyAndJumpAllowance;
            entry.allCarryCumOrd = bt.allCarryCumOrd;
            entry.jointW1CarryHull = bt.hasCarryOrdSubBound
                ? mergeTwoSlopeLists(entry.wave1Hull, entry.carryAboveOrdMergedHull)
                : entry.wave1Hull;
            entry.allFutureHull = entry.allCarryMergedHull.empty()
                ? entry.wave1Hull
                : mergeTwoSlopeLists(entry.wave1Hull, entry.allCarryMergedHull);
            if (pos < ctx.sites.size())
            {
                const MilliFunds fixedFutureBudget = static_cast<MilliFunds>(std::min<__int128>(
                    std::numeric_limits<MilliFunds>::max(),
                    static_cast<__int128>(bt.wave1MaxIncome) + entry.allCarryCumOrd));
                entry.wave1BaseU = evalLpSlopeCeiling(entry.wave1Hull, bt.wave1MaxIncome);
                entry.tailWave1Hull = trimHullPrefix(entry.wave1Hull, bt.wave1MaxIncome);
                entry.jointBaseU = evalLpSlopeCeiling(entry.jointW1CarryHull, bt.wave1MaxIncome);
                entry.tailJointHull = trimHullPrefix(entry.jointW1CarryHull, bt.wave1MaxIncome);
                entry.allFutureBaseU = evalLpSlopeCeiling(entry.allFutureHull, fixedFutureBudget);
                entry.tailAllFutureHull = trimHullPrefix(entry.allFutureHull, fixedFutureBudget);
            }
            if (fast.stateBoundCache.size() >= PROD_EXACT_CACHE_MAX_ENTRIES)
                fast.clearSubtreeCaches();
            const auto [insIt, _] = fast.stateBoundCache.emplace(makeTomorrowArenaKey(fast, view, true), std::move(entry));
            return &insIt->second;
        }

        std::vector<LpSlopeSeg> trimHullPrefix(std::span<const LpSlopeSeg> segs, MilliFunds skipCost)
        {
            std::vector<LpSlopeSeg> out;
            MilliFunds remSkip = std::max<MilliFunds>(0, skipCost);
            for (const auto & s : segs)
            {
                if (s.dC <= remSkip)
                {
                    remSkip -= s.dC;
                    continue;
                }
                if (remSkip > 0)
                {
                    const __int128 remC = s.dC - remSkip;
                    const MilliFunds remU = static_cast<MilliFunds>(
                        (static_cast<__int128>(s.dU) * remC + s.dC - 1) / s.dC);
                    out.push_back({remU, static_cast<MilliFunds>(remC)});
                    remSkip = 0;
                }
                else
                    out.push_back(s);
            }
            return out;
        }

        MilliFunds evalTomorrowUpperBoundAtBudget(
            const MckpWave0BoundTable & bt,
            std::span<const LpSlopeSeg> wave1Hull,
            std::span<const LpSlopeSeg> jointHull,
            std::span<const LpSlopeSeg> allFutureHull,
            MilliFunds maxSavedFunds,
            MilliFunds carryWaveSumOverride,
            MilliFunds carryAllowOverride,
            MilliFunds allCarryCumOrdOverride)
        {
            if (!bt.hasTomorrowBound)
                return 0;
            const MilliFunds w1Budget = bt.wave1MaxIncome + std::max<MilliFunds>(0, maxSavedFunds);
            const MilliFunds w1Full = evalLpSlopeCeiling(wave1Hull, w1Budget);
            if (bt.carryWaveBounds.empty())
                return w1Full;
            const MilliFunds effCarrySum = carryWaveSumOverride >= 0 ? carryWaveSumOverride : bt.carryWaveSum;
            const MilliFunds effCarryAllow = carryAllowOverride >= 0 ? carryAllowOverride : bt.carrySynergyAndJumpAllowance;
            const MilliFunds effCumOrd = allCarryCumOrdOverride >= 0 ? allCarryCumOrdOverride : bt.allCarryCumOrd;
            // Conserve w1Budget = s1 + c2 in O(|hull|) across w1Hull and jointHull.
            const __int128 rawCap = static_cast<__int128>(w1Full) + effCarrySum;
            MilliFunds upper = static_cast<MilliFunds>(std::min<__int128>(
                std::numeric_limits<MilliFunds>::max(), rawCap));
            if (bt.hasCarryOrdSubBound)
            {
                const MilliFunds joint = evalLpSlopeCeiling(jointHull, w1Budget);
                const __int128 ordBound = static_cast<__int128>(joint) + effCarryAllow;
                if (ordBound < upper)
                    upper = static_cast<MilliFunds>(ordBound);
            }
            if (!allFutureHull.empty())
            {
                const MilliFunds totalFutBudget = static_cast<MilliFunds>(std::min<__int128>(
                    std::numeric_limits<MilliFunds>::max(),
                    static_cast<__int128>(w1Budget) + effCumOrd));
                const MilliFunds futCap = evalLpSlopeCeiling(allFutureHull, totalFutBudget);
                if (futCap < upper)
                    upper = futCap;
            }
            return upper;
        }

        struct Wave0HullEvalView
        {
            std::span<const MilliFunds> siteMaxCost;
            std::span<const std::vector<LpSlopeSeg>> siteSlopeHulls;
            std::span<const std::vector<CostCapHullBucket>> siteCostCapHulls;
            std::span<const std::vector<LpSlopeSeg>> suffixSlopeHulls;
            std::span<const std::vector<LpSlopeSeg>> refillSiteSlopeHulls;
            std::span<const LpSlopeSeg> tailWave1;
            std::span<const LpSlopeSeg> tailJoint;
            std::span<const LpSlopeSeg> tailAllFuture;
            MilliFunds wave1BaseU{0};
            MilliFunds jointBaseU{0};
            MilliFunds allFutureBaseU{0};
            MilliFunds carryWaveSum{0};
            MilliFunds carryAllowance{0};
            bool hasTomorrowBound{false};
            bool hasCarryOrdSubBound{false};
            bool hasAllFuture{false};
        };

        MilliFunds evalWave0HullViewBound(
            const FastCache & fast, std::size_t pos, std::size_t nSites,
            std::span<const std::uint8_t> usedSites,
            bool needRefill, MilliFunds remFunds,
            const Wave0HullEvalView & hv,
            std::span<const LpSlopeSeg> stateW0Hull)
        {
            bool needCustomMerge = needRefill;
            if (!needCustomMerge)
            {
                for (std::size_t p = pos; p < nSites; ++p)
                {
                    if (remFunds < hv.siteMaxCost[p])
                    {
                        needCustomMerge = true;
                        break;
                    }
                }
            }
            std::span<const LpSlopeSeg> activeToday = hv.suffixSlopeHulls[pos];
            if (needCustomMerge)
            {
                fast.scratchKWaySpans.clear();
                for (std::size_t p = pos; p < nSites; ++p)
                {
                    const auto sp = lookupSiteCostCapHull(
                        hv.siteCostCapHulls[p], hv.siteSlopeHulls[p], hv.siteMaxCost[p], remFunds);
                    if (!sp.empty())
                        fast.scratchKWaySpans.push_back(sp);
                }
                if (needRefill)
                {
                    for (std::size_t p = 0; p < pos; ++p)
                    {
                        if (usedSites[p] == 0 && !hv.refillSiteSlopeHulls[p].empty())
                            fast.scratchKWaySpans.push_back(hv.refillSiteSlopeHulls[p]);
                    }
                }
                mergeKWaySlopeSpansInto(fast, fast.scratchCustomToday);
                activeToday = fast.scratchCustomToday;
            }
            const bool useStateW0 = !stateW0Hull.empty() && !needRefill;
            if (!hv.hasTomorrowBound)
            {
                const MilliFunds uRoot = evalLpSlopeCeiling(activeToday, remFunds);
                return useStateW0 ? std::min(uRoot, evalLpSlopeCeiling(stateW0Hull, remFunds)) : uRoot;
            }
            const auto evalJointPretrimmed = [&](std::span<const LpSlopeSeg> todayHull,
                                                 std::span<const LpSlopeSeg> tailHull,
                                                 MilliFunds baseU, MilliFunds extraOffset) {
                const __int128 sum = static_cast<__int128>(evalMergedLpSlopeCeiling(todayHull, tailHull, remFunds)) +
                    baseU + extraOffset;
                return static_cast<MilliFunds>(std::min<__int128>(std::numeric_limits<MilliFunds>::max(), sum));
            };
            MilliFunds cap = evalJointPretrimmed(activeToday, hv.tailWave1, hv.wave1BaseU, hv.carryWaveSum);
            if (hv.hasCarryOrdSubBound)
                cap = std::min(cap, evalJointPretrimmed(activeToday, hv.tailJoint, hv.jointBaseU, hv.carryAllowance));
            if (hv.hasAllFuture)
                cap = std::min(cap, evalJointPretrimmed(activeToday, hv.tailAllFuture, hv.allFutureBaseU, 0));
            if (useStateW0)
            {
                cap = std::min(cap, evalJointPretrimmed(stateW0Hull, hv.tailWave1, hv.wave1BaseU, hv.carryWaveSum));
                if (hv.hasCarryOrdSubBound)
                    cap = std::min(cap, evalJointPretrimmed(stateW0Hull, hv.tailJoint, hv.jointBaseU, hv.carryAllowance));
                if (hv.hasAllFuture)
                    cap = std::min(cap, evalJointPretrimmed(stateW0Hull, hv.tailAllFuture, hv.allFutureBaseU, 0));
            }
            return cap;
        }

        MilliFunds evalWave0LagBodyUpperBound(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            std::size_t pos, const GreedyTurnOutcome & state,
            std::span<const std::uint8_t> usedSites,
            bool skippedEarlierSite, MilliFunds remFunds,
            bool allowRefillFromCurrentPos = false)
        {
            const auto & bt = *ctx.boundTable;
            const auto & fast = Access::fast(mdl);
            const std::size_t refillCheckPos =
                (allowRefillFromCurrentPos && pos > 0) ? (pos - 1) : pos;
            const bool canUnlockRefill = refillCheckPos < bt.suffixCanUnlockRefill.size() &&
                (bt.suffixCanUnlockRefill[refillCheckPos] != 0 ||
                 state.directCapital > ctx.rootState.directCapital ||
                 state.boughtCapperTransportSlots > ctx.rootState.boughtCapperTransportSlots ||
                 state.boughtCombatTransportSlots > ctx.rootState.boughtCombatTransportSlots ||
                 !fast.snap().guardedFerryEnemyList.empty());
            const Wave0HullEvalView hv{
                bt.lagSiteMaxCost, bt.lagSiteSlopeHulls, bt.lagSiteCostCapHulls,
                bt.lagSuffixSlopeHulls, bt.lagRefillSiteSlopeHulls,
                bt.lagTailWave1Hull, bt.lagTailJointHull, bt.lagTailAllFutureHull,
                bt.lagWave1BaseU, bt.lagJointBaseU, bt.lagAllFutureBaseU,
                bt.carryWaveSum, bt.carrySynergyAndJumpAllowance,
                bt.hasTomorrowBound, bt.hasCarryOrdSubBound, !bt.lagAllFutureHull.empty()};
            return evalWave0HullViewBound(
                fast, pos, ctx.sites.size(), usedSites, skippedEarlierSite && canUnlockRefill, remFunds, hv, {});
        }

        MilliFunds evalWave0SubtreeUpperBound(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            std::size_t pos, const GreedyTurnOutcome & state,
            std::span<const std::uint8_t> usedSites,
            bool skippedEarlierSite, MilliFunds remFunds,
            const FastCache::StateBoundEntry * stateBoundOverride = nullptr,
            bool allowRefillFromCurrentPos = false)
        {
            const auto & bt = *ctx.boundTable;
            const auto & fast = Access::fast(mdl);
            const std::size_t refillCheckPos =
                (allowRefillFromCurrentPos && pos > 0) ? (pos - 1) : pos;
            const bool canUnlockRefill = refillCheckPos < bt.suffixCanUnlockRefill.size() &&
                (bt.suffixCanUnlockRefill[refillCheckPos] != 0 ||
                 state.directCapital > ctx.rootState.directCapital ||
                 state.boughtCapperTransportSlots > ctx.rootState.boughtCapperTransportSlots ||
                 state.boughtCombatTransportSlots > ctx.rootState.boughtCombatTransportSlots ||
                 !fast.snap().guardedFerryEnemyList.empty());
            const std::span<const LpSlopeSeg> tailW1 = stateBoundOverride != nullptr
                ? std::span<const LpSlopeSeg>(stateBoundOverride->tailWave1Hull)
                : std::span<const LpSlopeSeg>(bt.tailWave1Hull);
            const std::span<const LpSlopeSeg> tailJoint = stateBoundOverride != nullptr
                ? std::span<const LpSlopeSeg>(stateBoundOverride->tailJointHull)
                : std::span<const LpSlopeSeg>(bt.tailJointHull);
            const std::span<const LpSlopeSeg> tailAllFuture = stateBoundOverride != nullptr
                ? std::span<const LpSlopeSeg>(stateBoundOverride->tailAllFutureHull)
                : std::span<const LpSlopeSeg>(bt.tailAllFutureHull);
            const MilliFunds w1BaseU = stateBoundOverride != nullptr ? stateBoundOverride->wave1BaseU : bt.wave1BaseU;
            const MilliFunds jointBaseU = stateBoundOverride != nullptr ? stateBoundOverride->jointBaseU : bt.jointBaseU;
            const MilliFunds allFutBaseU = stateBoundOverride != nullptr ? stateBoundOverride->allFutureBaseU : bt.allFutureBaseU;
            const bool hasAllFuture = stateBoundOverride != nullptr
                ? !stateBoundOverride->allFutureHull.empty() : !bt.allFutureHull.empty();
            const MilliFunds effCarrySum =
                stateBoundOverride != nullptr ? stateBoundOverride->carryWaveSum : bt.carryWaveSum;
            const MilliFunds effCarryAllow =
                stateBoundOverride != nullptr ? stateBoundOverride->carrySynergyAndJumpAllowance : bt.carrySynergyAndJumpAllowance;
            const std::span<const LpSlopeSeg> stateW0 = stateBoundOverride != nullptr
                ? std::span<const LpSlopeSeg>(stateBoundOverride->wave0SuffixHull)
                : std::span<const LpSlopeSeg>{};
            const Wave0HullEvalView hv{
                bt.siteMaxCost, bt.siteSlopeHulls, bt.siteCostCapHulls,
                bt.suffixSlopeHulls, bt.refillSiteSlopeHulls,
                tailW1, tailJoint, tailAllFuture,
                w1BaseU, jointBaseU, allFutBaseU,
                effCarrySum, effCarryAllow,
                bt.hasTomorrowBound, bt.hasCarryOrdSubBound, hasAllFuture};
            MilliFunds cap = evalWave0HullViewBound(
                fast, pos, ctx.sites.size(), usedSites, skippedEarlierSite && canUnlockRefill, remFunds, hv, stateW0);
            // Relaxed paid-ferry probes freeze claims across riders, so cap-pool conservation applies only outside relaxed probes.
            if (bt.lagCapLamQ16 > 0 && !fast.relaxPaidFerryPassengerCollisions)
            {
                const MilliFunds lagBody = evalWave0LagBodyUpperBound(
                    ctx, mdl, pos, state, usedSites, skippedEarlierSite, remFunds, allowRefillFromCurrentPos);
                const MilliFunds lagPen = evalLagPoolPenaltyQ16(computeTotalCapperPool(mdl, state), bt.lagCapLamQ16);
                cap = std::min(cap, saturatingAddFunds(lagBody, lagPen));
            }
            return cap;
        }

        int siteIndexForOrderTile(
            const ProductionModelInput & input, std::span<const int> sites, TilePoint tile)
        {
            for (const int sIdx : sites)
            {
                if (sIdx >= 0 && static_cast<std::size_t>(sIdx) < input.sites.size() &&
                    input.sites[static_cast<std::size_t>(sIdx)].tile == tile)
                {
                    return sIdx;
                }
            }
            return -1;
        }

        bool suffixOrdersCanonicalAfterPrefix(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl, std::size_t pos,
            std::span<const std::pair<int, int>> prefixSiteTmpl,
            std::span<const ProductionBuildOrder> suffixOrders)
        {
            const auto & input = Access::input(mdl);
            const std::size_t nRootTmpls = input.templates.size();
            const auto suffixSites = ctx.sites.subspan(pos);
            for (const auto & ord : suffixOrders)
            {
                const int sIdx = siteIndexForOrderTile(input, suffixSites, ord.tile);
                if (sIdx < 0)
                    return false;
                if (!prefixSiteTmpl.empty())
                {
                    const std::array<std::pair<int, int>, 2> pair{{prefixSiteTmpl.back(), {sIdx, ord.templateIndex}}};
                    if (compareCanonSiteOrderPair(mdl, ctx.rootUtilBySiteTmpl, nRootTmpls, pair, 1, 0))
                        return false;
                }
            }
            return true;
        }

        bool ordersMatchPrefix(
            std::span<const ProductionBuildOrder> fullOrders,
            std::span<const ProductionBuildOrder> prefixOrders)
        {
            if (fullOrders.size() < prefixOrders.size())
                return false;
            for (std::size_t i = 0; i < prefixOrders.size(); ++i)
            {
                if (fullOrders[i].tile != prefixOrders[i].tile ||
                    fullOrders[i].templateIndex != prefixOrders[i].templateIndex ||
                    fullOrders[i].cost != prefixOrders[i].cost ||
                    fullOrders[i].ferryBoarding != prefixOrders[i].ferryBoarding)
                {
                    return false;
                }
            }
            return true;
        }

        struct ExactSubtreeKeyScratch
        {
            std::vector<int> usedPrefixSites;
            std::vector<std::uint64_t> subCovBits;
            std::vector<std::int32_t> subStopKey;
            std::vector<std::int32_t> subClaims;
        };

        void runExactSubtreeVisit(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            std::size_t pos, const GreedyTurnOutcome & state, std::span<std::uint8_t> usedSites,
            std::size_t frameDepth, bool hasStagedCapper, bool stagedCapTrPending,
            std::int64_t & workSpent,
            std::vector<ExactScoreFrame> & scoreStack,
            std::vector<ExactSubtreeKeyScratch> & keyScratchStack,
            std::vector<ProductionBuildOrder> & localOrders,
            std::vector<std::pair<int, int>> & localOrderSiteTmpl,
            ProductionPlan & localBest,
            std::set<std::vector<std::pair<int, int>>> * replayedCanonOrders)
        {
            if (workSpent >= ctx.branchWorkBudget)
            {
                localBest.budgetExhausted = true;
                return;
            }
            ++workSpent;
            if (!detail::threadLocalInUnifiedPool())
                pumpUiEventsIfDue();
            const std::size_t nSites = ctx.sites.size();
            if (pos == nSites)
            {
                evaluateExactLeafClosure(
                    ctx, mdl, state, localOrders, localOrderSiteTmpl, usedSites,
                    hasStagedCapper, stagedCapTrPending, workSpent, localBest, replayedCanonOrders);
                return;
            }
            const auto & input = Access::input(mdl);
            const auto & fast = Access::fast(mdl);
            const MilliFunds relaxBudgetBoost = relaxedExtraBudget(fast);
            const MilliFunds bestFloor = std::max(localBest.totalValue, ctx.seedFloor);
            const int site = ctx.sites[pos];
            const bool canAffordSite = static_cast<std::size_t>(site) >= fast.siteMinBuildableCost.size() ||
                state.remainingFunds >= fast.siteMinBuildableCost[static_cast<std::size_t>(site)];
            const FastCache::StateBoundEntry * stateBoundPtr = nullptr;
            if (ctx.boundTable != nullptr && bestFloor > 0 && !hasStagedCapper && !stagedCapTrPending)
            {
                const MilliFunds effRem = saturatingAddFunds(state.remainingFunds, relaxBudgetBoost);
                const MilliFunds ubFast = evalWave0SubtreeUpperBound(
                    ctx, mdl, pos, state, usedSites, localOrders.size() < pos, effRem);
                if (state.utility + ubFast < bestFloor)
                {
                    if (ctx.leaveOneOut != nullptr && !fast.relaxPaidFerryPassengerCollisions)
                        ctx.leaveOneOut->recordPrunedUsedMask(usedSites, saturatingAddFunds(state.utility, ubFast));
                    return;
                }
                // Root-gap guard: skip StateBoundEntry construction when state matches root or already clears bestFloor.
                if (pos >= 2 && !localOrders.empty() && bestFloor > state.utility)
                {
                    stateBoundPtr = findOrFillStateBoundEntry(ctx, mdl, pos, state);
                    if (stateBoundPtr != nullptr)
                    {
                        const MilliFunds ubTight = evalWave0SubtreeUpperBound(
                            ctx, mdl, pos, state, usedSites, localOrders.size() < pos, effRem,
                            stateBoundPtr);
                        if (state.utility + ubTight < bestFloor)
                        {
                            if (ctx.leaveOneOut != nullptr && !fast.relaxPaidFerryPassengerCollisions)
                                ctx.leaveOneOut->recordPrunedUsedMask(usedSites, saturatingAddFunds(state.utility, ubTight));
                            return;
                        }
                    }
                }
            }
            const auto & snap = fast.snap();
            auto & mutFast = const_cast<FastCache &>(fast);
            const bool canMemoSubtree = pos >= 1 && !hasStagedCapper && !stagedCapTrPending &&
                !fast.relaxPaidFerryPassengerCollisions &&
                state.ferryBoardings.empty() &&
                state.boughtCapperTransportSlots == ctx.rootState.boughtCapperTransportSlots &&
                state.boughtCombatTransportSlots == ctx.rootState.boughtCombatTransportSlots;
            auto & keyScratch = keyScratchStack[pos];
            auto & usedPrefixSites = keyScratch.usedPrefixSites;
            auto & subCovBits = keyScratch.subCovBits;
            auto & subStopKey = keyScratch.subStopKey;
            auto & subClaims = keyScratch.subClaims;
            FastCache::TomorrowCacheKeyView subView;
            const std::size_t baseOrderCount = localOrders.size();
            const MilliFunds beforeTotal = localBest.totalValue;
            const MilliFunds beforeRem = localBest.remainingFunds;
            const MilliFunds beforeToday = localBest.todayUtility;
            const bool beforeExh = localBest.budgetExhausted;
            bool canonPrefixSorted = true;
            if (canMemoSubtree && localOrderSiteTmpl.size() >= 2)
            {
                const std::size_t nRootTmpls = input.templates.size();
                for (std::size_t i = 1; i < localOrderSiteTmpl.size(); ++i)
                {
                    if (compareCanonSiteOrderPair(mdl, ctx.rootUtilBySiteTmpl, nRootTmpls, localOrderSiteTmpl, i, i - 1))
                    {
                        canonPrefixSorted = false;
                        break;
                    }
                }
            }
            if (canMemoSubtree && canonPrefixSorted)
            {
                // Include full ctx.sites so exactSubtreeCache never collides across distinct open-site subsets.
                usedPrefixSites.clear();
                usedPrefixSites.reserve(nSites + pos);
                for (const int s : ctx.sites)
                    usedPrefixSites.push_back(s);
                for (std::size_t p = 0; p < pos; ++p)
                    usedPrefixSites.push_back(usedSites[p] != 0 ? 1 : 0);
                populateProjectedSubtreeKeyView(
                    mdl, state, usedPrefixSites, PROD_EXACT_SUBTREE_KEY_TAG_BASE - static_cast<std::int32_t>(pos),
                    ctx.sites, ctx.futureSites, true, ctx.projectActiveClaims, subCovBits, subStopKey, subClaims, subView);
                if (const auto subIt = mutFast.exactSubtreeCache.find(subView); subIt != mutFast.exactSubtreeCache.end())
                {
                    const auto & entry = subIt->second;
                    if (entry.exactSolved &&
                        suffixOrdersCanonicalAfterPrefix(ctx, mdl, pos, localOrderSiteTmpl, entry.suffixOrders))
                    {
                        if (mutFast.prof.enabled)
                            ++mutFast.prof.submaskHits;
                        const MilliFunds candTotal = state.utility + entry.bestLeafTotal;
                        const MilliFunds candToday = state.utility + entry.bestTodayUtility;
                        if (ctx.leaveOneOut != nullptr)
                        {
                            for (std::size_t p = 0; p < nSites; ++p)
                            {
                                if (usedSites[p] != 0)
                                    continue;
                                const TilePoint pTile = input.sites[static_cast<std::size_t>(ctx.sites[p])].tile;
                                const bool usedInSuf = std::ranges::any_of(entry.suffixOrders, [pTile](const ProductionBuildOrder & o) {
                                    return o.tile == pTile;
                                });
                                if (!usedInSuf && candTotal > ctx.leaveOneOut->bestWithout[p])
                                    ctx.leaveOneOut->bestWithout[p] = candTotal;
                                if (candTotal > ctx.leaveOneOut->maxPrunedUb[p])
                                    ctx.leaveOneOut->maxPrunedUb[p] = candTotal;
                            }
                        }
                        if (std::tie(candTotal, entry.bestRemainingFunds, candToday) >
                            std::tie(localBest.totalValue, localBest.remainingFunds, localBest.todayUtility))
                        {
                            localBest.orders = localOrders;
                            localBest.orders.insert(
                                localBest.orders.end(), entry.suffixOrders.begin(), entry.suffixOrders.end());
                            localBest.totalValue = candTotal;
                            localBest.todayUtility = candToday;
                            localBest.tomorrowUtility = candTotal - candToday;
                            localBest.remainingFunds = entry.bestRemainingFunds;
                            localBest.spentFunds = ctx.funds - entry.bestRemainingFunds;
                        }
                        return;
                    }
                    if (!entry.exactSolved && bestFloor >= state.utility + entry.upperFloor)
                    {
                        if (mutFast.prof.enabled)
                            ++mutFast.prof.submaskHits;
                        if (ctx.leaveOneOut != nullptr)
                            ctx.leaveOneOut->recordPrunedUsedMask(usedSites, bestFloor);
                        return;
                    }
                }
            }
            if (canAffordSite)
            {
                usedSites[pos] = 1;
                const auto combined = buildExactSiteCandidates(
                    ctx, mdl, pos, site, state, &scoreStack[frameDepth][pos], workSpent);
                const auto visitPurchaseTo = [&](const CandidateScore & preSc, const ProductionFerryBoarding * required,
                                                 ProductionPlan & targetBest, bool allowPaidFerry = true,
                                                 std::optional<MilliFunds> enumeratedCaptureGain = std::nullopt,
                                                 bool keepStateClaims = false, MilliFunds relaxScreenSlack = 0,
                                                 bool clearFerrySchedule = false,
                                                 std::optional<MilliFunds> cachedScreenSlack = std::nullopt) {
                    if (workSpent >= ctx.branchWorkBudget)
                        return;
                    const int ti = preSc.templateIndex;
                    if (ti < 0 || ti >= static_cast<int>(input.templates.size()))
                        return;
                    const MilliFunds tCost = Access::templateCostFor(mdl, site, ti, 0);
                    if (tCost <= 0 || tCost > state.remainingFunds)
                        return;
                    const MilliFunds curFloor = std::max(targetBest.totalValue, ctx.seedFloor);
                    if (ctx.boundTable != nullptr && curFloor > 0 && !hasStagedCapper &&
                        (!stagedCapTrPending || enumeratedCaptureGain.has_value()) &&
                        (required == nullptr || enumeratedCaptureGain.has_value()))
                    {
                        MilliFunds optItemU = preSc.utility;
                        if (enumeratedCaptureGain.has_value())
                        {
                            const MilliFunds effSlack = cachedScreenSlack.has_value()
                                ? *cachedScreenSlack
                                : computePaidFerryResidualScreenSlack(mdl, site, ti, state);
                            const MilliFunds extra = paidFerryMaxExtraOverGain(mdl, fast, site, ti, state, effSlack);
                            const __int128 sum = static_cast<__int128>(*enumeratedCaptureGain) + extra +
                                (keepStateClaims ? relaxScreenSlack : 0);
                            optItemU = static_cast<MilliFunds>(std::min<__int128>(std::numeric_limits<MilliFunds>::max(), sum));
                        }
                        else
                        {
                            for (const auto & item : ctx.boundTable->siteOptItems[pos])
                            {
                                if (item.tmplIdx == ti)
                                {
                                    optItemU = std::max(optItemU, item.util);
                                    break;
                                }
                            }
                        }
                        const MilliFunds effAfterFunds =
                            saturatingAddFunds(state.remainingFunds - tCost, relaxBudgetBoost);
                        const MilliFunds ubAfter = evalWave0SubtreeUpperBound(
                            ctx, mdl, pos + 1, state, usedSites, localOrders.size() < pos,
                            effAfterFunds, stateBoundPtr, true);
                        const MilliFunds itemTotalUb = saturatingAddFunds(state.utility, saturatingAddFunds(optItemU, ubAfter));
                        if (itemTotalUb < curFloor)
                        {
                            if (ctx.leaveOneOut != nullptr && !fast.relaxPaidFerryPassengerCollisions)
                                ctx.leaveOneOut->recordPrunedUsedMask(usedSites, itemTotalUb);
                            return;
                        }
                        // Joint Lagrangian RCVF shares one capture pool across (pos, ti), suffix sites, and Wave 1.
                        if (ctx.boundTable->lagCapLamQ16 > 0 && !fast.relaxPaidFerryPassengerCollisions)
                        {
                            const std::int32_t lamQ16 = ctx.boundTable->lagCapLamQ16;
                            MilliFunds lagItemU = 0;
                            if (enumeratedCaptureGain.has_value())
                            {
                                const MilliFunds effSlack = cachedScreenSlack.has_value()
                                    ? *cachedScreenSlack
                                    : computePaidFerryResidualScreenSlack(mdl, site, ti, state);
                                const MilliFunds extra = paidFerryMaxExtraOverGain(mdl, fast, site, ti, state, effSlack);
                                const std::int32_t keepQ16 = LAG_Q16_ONE - lamQ16;
                                const MilliFunds scaledCap = (*enumeratedCaptureGain > 0 && keepQ16 > 0)
                                    ? static_cast<MilliFunds>(
                                          (static_cast<__int128>(*enumeratedCaptureGain) * keepQ16 + (LAG_Q16_ONE - 1)) /
                                          LAG_Q16_ONE)
                                    : 0;
                                lagItemU = saturatingAddFunds(scaledCap, extra);
                            }
                            else
                            {
                                MilliFunds preLagU = preSc.utility;
                                const MilliFunds preCapExtra = std::max(preSc.residualScreenGain, preSc.residualCombatGain);
                                if (preSc.role == ProductionRole::Capture && preSc.capperGain > preCapExtra)
                                {
                                    const MilliFunds preCapRaw = preSc.capperGain - preCapExtra;
                                    const MilliFunds preDisc = static_cast<MilliFunds>(
                                        (static_cast<__int128>(preCapRaw) * lamQ16) / LAG_Q16_ONE);
                                    preLagU = std::max<MilliFunds>(0, preSc.utility - preDisc);
                                }
                                lagItemU = preLagU;
                                for (const auto & item : ctx.boundTable->lagSiteOptItems[pos])
                                {
                                    if (item.tmplIdx == ti)
                                    {
                                        lagItemU = std::max(lagItemU, item.util);
                                        break;
                                    }
                                }
                            }
                            const MilliFunds lagBodyAfter = evalWave0LagBodyUpperBound(
                                ctx, mdl, pos + 1, state, usedSites, localOrders.size() < pos, effAfterFunds, true);
                            const MilliFunds lagPen = evalLagPoolPenaltyQ16(computeTotalCapperPool(mdl, state), lamQ16);
                            const MilliFunds lagTotalUb = saturatingAddFunds(
                                state.utility, saturatingAddFunds(lagItemU, saturatingAddFunds(lagBodyAfter, lagPen)));
                            if (lagTotalUb < curFloor)
                            {
                                if (ctx.leaveOneOut != nullptr)
                                    ctx.leaveOneOut->recordPrunedUsedMask(usedSites, lagTotalUb);
                                return;
                            }
                        }
                    }
                    auto next = state;
                    CandidateScore committedSc = preSc;
                    bool stagedCap = false;
                    bool stagedCapTr = false;
                    if (input.templates[static_cast<std::size_t>(ti)].canCapture ||
                        input.templates[static_cast<std::size_t>(ti)].isTransporter ||
                        preSc.usedCombatTransport ||
                        (preSc.role == ProductionRole::Combat && !snap.guardedFerryEnemyList.empty()))
                    {
                        const ProductionFerryWork quoteWork{workSpent, ctx.branchWorkBudget, false, fast.paidFerryCollisionSink, fast.relaxPaidFerryPassengerCollisions};
                        if (!quoteWork.charge(elementaryProdEvalCost(input)))
                            return;
                        committedSc = Access::quotePurchase(mdl, site, ti, 0, next, true, required, &quoteWork, allowPaidFerry, enumeratedCaptureGain);
                        const MilliFunds extraScreen = std::max<MilliFunds>(
                            0, relaxScreenSlack - std::max(committedSc.residualScreenGain, committedSc.residualCombatGain));
                        if (keepStateClaims && extraScreen > 0)
                        {
                            const __int128 sum = static_cast<__int128>(committedSc.utility) + extraScreen;
                            committedSc.utility = static_cast<MilliFunds>(std::min<__int128>(std::numeric_limits<MilliFunds>::max(), sum));
                        }
                        if (quoteWork.exhausted || (required != nullptr && committedSc.ferryBoarding != *required))
                            return;
                        stagedCap = committedSc.utility <= 0 && canStageWave0Capper(ctx, mdl, pos, site, ti, state, committedSc);
                        const bool stagedCombatTr =
                            committedSc.utility <= 0 && canStageCombatFerryHelper(mdl, site, ti, 0, state, committedSc);
                        stagedCapTr = committedSc.utility <= 0 && !stagedCombatTr &&
                            canStageExactCapperFerry(ctx, mdl, pos, site, ti, state, committedSc);
                        if (committedSc.utility <= 0 && !stagedCombatTr && !stagedCapTr && !stagedCap)
                            return;
                    }
                    Access::advancePurchase(mdl, next, committedSc, site);
                    if (keepStateClaims)
                    {
                        next.claims = state.claims;
                        next.screens = state.screens;
                        if (clearFerrySchedule)
                        {
                            next.ferryBoardings = state.ferryBoardings;
                            if (next.boughtCapperTransportSlots > 0)
                                next.capperFerrySeatState = state.capperFerrySeatState;
                        }
                    }
                    localOrders.push_back(Access::purchaseOrder(mdl, site, committedSc));
                    localOrderSiteTmpl.emplace_back(site, ti);
                    std::size_t childDepth = frameDepth;
                    if (pos + 1 < nSites)
                    {
                        childDepth = frameDepth + 1;
                        const auto dirty = Access::computeDirtyFlags(mdl, Access::snapshotScalars(state), next, committedSc);
                        const DynamicBitMask boardMask = Access::makeCombatBoardMask(
                            next.combatTransportSlots, next.boughtCombatTransportSlots, next.boughtCombatTrSiteMask);
                        for (std::size_t p = pos + 1; p < nSites; ++p)
                        {
                            const int fSite = ctx.sites[p];
                            const auto & fBuild = input.sites[static_cast<std::size_t>(fSite)].buildableTemplateIndices;
                            scoreStack[childDepth][p] = scoreStack[frameDepth][p];
                            for (std::size_t bi = 0; bi < fBuild.size(); ++bi)
                            {
                                if (scoreStack[childDepth][p][bi].validMask == 0)
                                    continue;
                                const int fTi = fBuild[bi];
                                if (fTi >= 0 && fTi < static_cast<int>(input.templates.size()))
                                {
                                    scoreStack[childDepth][p][bi].validMask &=
                                        ~Access::dirtyComponentMask(mdl, fSite, fTi, 0, dirty, boardMask);
                                }
                            }
                        }
                    }
                    const bool nextStagedCapTrPending =
                        (stagedCapTrPending || stagedCapTr) && !committedSc.usedBoughtCapperTransport;
                    runExactSubtreeVisit(
                        ctx, mdl, pos + 1, next, usedSites, childDepth,
                        hasStagedCapper || stagedCap, nextStagedCapTrPending,
                        workSpent, scoreStack, keyScratchStack,
                        localOrders, localOrderSiteTmpl, targetBest, replayedCanonOrders);
                    localOrderSiteTmpl.pop_back();
                    localOrders.pop_back();
                };
                std::vector<CollidingPaidFerryOffer> prefCollided;
                for (const auto & score : combined)
                {
                    if (score.ferryBoarding)
                    {
                        ScopedPaidFerryCollisionWatch watch(fast);
                        visitPurchaseTo(score, nullptr, localBest);
                        if (watch.collided || !score.ferryBoarding->captures.empty())
                            prefCollided.push_back({score.templateIndex, *score.ferryBoarding,
                                unscaledPaidFerryCaptureGain(score), watch.collided});
                    }
                    else
                    {
                        visitPurchaseTo(score, nullptr, localBest);
                    }
                }

                for (const int ti : input.sites[site].buildableTemplateIndices)
                {
                    const auto entry = std::ranges::find(combined, ti, &CandidateScore::templateIndex);
                    const auto preferred = entry == combined.end() ? std::nullopt : entry->ferryBoarding;
                    const MilliFunds prefGain = entry == combined.end() ? 0 :
                        unscaledPaidFerryCaptureGain(*entry);
                    const double prefFrac = entry == combined.end() ? 1.0 : entry->coveredReliefShare;
                    const MilliFunds prefUtility = entry == combined.end() ? 0 : entry->utility;
                    if (preferred)
                        visitPurchaseTo(*entry, nullptr, localBest, false);
                    if (!canVisitPaidFerryChoices(mdl, site, ti, state))
                        continue;
                    const MilliFunds tiScreenSlack = computePaidFerryResidualScreenSlack(mdl, site, ti, state);
                    MilliFunds minReqGain = 0;
                    const MilliFunds curFloor = std::max(localBest.totalValue, ctx.seedFloor);
                    const MilliFunds tCost = (ti >= 0 && ti < static_cast<int>(input.templates.size()))
                        ? Access::templateCostFor(mdl, site, ti, 0) : 0;
                    if (!input.disableSearchBounds && !fast.relaxPaidFerryPassengerCollisions &&
                        ctx.boundTable != nullptr && curFloor > 0 && !hasStagedCapper &&
                        tCost > 0 && tCost <= state.remainingFunds)
                    {
                        const MilliFunds ubAfter = evalWave0SubtreeUpperBound(
                            ctx, mdl, pos + 1, state, usedSites, localOrders.size() < pos,
                            saturatingAddFunds(state.remainingFunds - tCost, relaxBudgetBoost), stateBoundPtr, true);
                        const MilliFunds extra = paidFerryMaxExtraOverGain(mdl, fast, site, ti, state, tiScreenSlack);
                        const __int128 cover = static_cast<__int128>(state.utility) + ubAfter + extra;
                        if (static_cast<__int128>(curFloor) > cover)
                        {
                            minReqGain = static_cast<MilliFunds>(static_cast<__int128>(curFloor) - cover);
                            if (ctx.leaveOneOut != nullptr)
                                ctx.leaveOneOut->recordPrunedUsedMask(usedSites, curFloor);
                        }
                    }
                    visitExactPaidFerryChoices(ctx, mdl, site, ti, state, preferred, prefGain, localOrders, workSpent, localBest,
                        [&](const auto & boarding, MilliFunds gain) {
                            CandidateScore requested;
                            requested.templateIndex = ti;
                            visitPurchaseTo(requested, &boarding, localBest, true, gain, false, 0, false, tiScreenSlack);
                        },
                        [&](const auto & boarding, MilliFunds gain, ProductionPlan & rBest, MilliFunds slack, bool clearSched) {
                            CandidateScore requested;
                            requested.templateIndex = ti;
                            visitPurchaseTo(requested, &boarding, rBest, true, gain, true, slack, clearSched, tiScreenSlack);
                        },
                        minReqGain, prefCollided, prefFrac, prefUtility, tiScreenSlack);
                }
                usedSites[pos] = 0;
            }
            runExactSubtreeVisit(
                ctx, mdl, pos + 1, state, usedSites, frameDepth, hasStagedCapper,
                stagedCapTrPending, workSpent, scoreStack, keyScratchStack,
                localOrders, localOrderSiteTmpl, localBest, replayedCanonOrders);
            if (canMemoSubtree && canonPrefixSorted && !localBest.budgetExhausted && !beforeExh)
            {
                const bool improved =
                    std::tie(localBest.totalValue, localBest.remainingFunds, localBest.todayUtility) >
                    std::tie(beforeTotal, beforeRem, beforeToday);
                FastCache::ExactSubtreeEntry entry;
                if (improved && localBest.totalValue >= bestFloor &&
                    ordersMatchPrefix(localBest.orders, localOrders))
                {
                    if (baseOrderCount <= localBest.orders.size())
                        entry.suffixOrders.assign(
                            localBest.orders.begin() + static_cast<std::ptrdiff_t>(baseOrderCount),
                            localBest.orders.end());
                    if (suffixOrdersCanonicalAfterPrefix(ctx, mdl, pos, localOrderSiteTmpl, entry.suffixOrders) &&
                        mutFast.exactSubtreeCache.size() < PROD_EXACT_CACHE_MAX_ENTRIES)
                    {
                        entry.exactSolved = true;
                        entry.bestLeafTotal = localBest.totalValue - state.utility;
                        entry.bestTodayUtility = localBest.todayUtility - state.utility;
                        entry.bestRemainingFunds = localBest.remainingFunds;
                        mutFast.exactSubtreeCache.insert_or_assign(
                            makeTomorrowArenaKey(mutFast, subView, true), std::move(entry));
                    }
                }
                else if (!improved && bestFloor > state.utility &&
                         mutFast.exactSubtreeCache.size() < PROD_EXACT_CACHE_MAX_ENTRIES)
                {
                    // No suffix improved on bestFloor; store upperFloor strictly for failed queries.
                    const bool lostTieAtFloor = localBest.totalValue == bestFloor;
                    entry.upperFloor = (bestFloor - state.utility) + (lostTieAtFloor ? 1 : 0);
                    mutFast.exactSubtreeCache.insert_or_assign(
                        makeTomorrowArenaKey(mutFast, subView, true), std::move(entry));
                }
            }
        }

        void runExactSubtree(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            std::size_t startPos, const GreedyTurnOutcome & startState,
            std::vector<ProductionBuildOrder> initOrders,
            std::vector<std::pair<int, int>> initOrderSiteTmpl,
            bool initStagedCapper, bool initStagedCapTrPending,
            ProductionPlan & localBest, std::int64_t * workUsedOut = nullptr)
        {
            const std::size_t nSites = ctx.sites.size();
            const auto & input = Access::input(mdl);
            std::vector<ExactScoreFrame> scoreStack(nSites + 1);
            for (std::size_t d = 0; d <= nSites; ++d)
            {
                scoreStack[d].resize(nSites);
                for (std::size_t p = 0; p < nSites; ++p)
                {
                    const std::size_t bSz =
                        input.sites[static_cast<std::size_t>(ctx.sites[p])].buildableTemplateIndices.size();
                    scoreStack[d][p].resize(bSz);
                }
            }
            std::vector<std::uint8_t> usedSites(nSites, 0);
            const auto prefix = ctx.sites.first(startPos);
            for (const auto & order : initOrderSiteTmpl)
            {
                const auto hit = std::ranges::find(prefix, order.first);
                Q_ASSERT(hit != prefix.end());
                if (hit != prefix.end())
                    usedSites[static_cast<std::size_t>(hit - prefix.begin())] = 1;
            }
            std::vector<ProductionBuildOrder> localOrders = std::move(initOrders);
            std::vector<std::pair<int, int>> localOrderSiteTmpl = std::move(initOrderSiteTmpl);
            std::set<std::vector<std::pair<int, int>>> replayedCanonOrders;
            std::vector<ExactSubtreeKeyScratch> keyScratchStack(nSites + 1);
            std::int64_t workSpent = 0;
            runExactSubtreeVisit(
                ctx, mdl, startPos, startState, usedSites, 0,
                initStagedCapper, initStagedCapTrPending, workSpent,
                scoreStack, keyScratchStack, localOrders, localOrderSiteTmpl, localBest, &replayedCanonOrders);
            localBest.workUsed += workSpent;
            if (workUsedOut != nullptr)
                *workUsedOut = workSpent;
        }

        struct ZobristTrialSet
        {
            struct Bucket
            {
                std::uint64_t hash{0};
                std::uint32_t arenaOffset{0};
                bool occupied{false};
            };
            std::size_t elemLen{0};
            std::size_t count{0};
            std::vector<Bucket> buckets;
            std::vector<int> arena;

            void init(std::size_t len)
            {
                elemLen = len;
                count = 0;
                buckets.assign(MIN_ZOBRIST_TRIAL_SLOTS, Bucket{});
                arena.clear();
                arena.reserve(MIN_ZOBRIST_TRIAL_SLOTS * std::max<std::size_t>(1, len));
            }

            void rehash(std::size_t newCap)
            {
                std::vector<Bucket> next(newCap, Bucket{});
                const std::size_t mask = newCap - 1;
                for (const auto & b : buckets)
                {
                    if (!b.occupied)
                        continue;
                    std::size_t idx = static_cast<std::size_t>(b.hash) & mask;
                    while (next[idx].occupied)
                        idx = (idx + 1) & mask;
                    next[idx] = b;
                }
                buckets = std::move(next);
            }

            bool insert(std::uint64_t hash, std::span<const int> ch)
            {
                if (count * 2 >= buckets.size())
                    rehash(buckets.size() * 2);
                const std::size_t mask = buckets.size() - 1;
                std::size_t idx = static_cast<std::size_t>(hash) & mask;
                while (buckets[idx].occupied)
                {
                    if (buckets[idx].hash == hash &&
                        std::equal(ch.begin(), ch.end(), arena.data() + buckets[idx].arenaOffset))
                    {
                        return false;
                    }
                    idx = (idx + 1) & mask;
                }
                const std::uint32_t off = static_cast<std::uint32_t>(arena.size());
                arena.insert(arena.end(), ch.begin(), ch.end());
                buckets[idx] = Bucket{hash, off, true};
                ++count;
                return true;
            }
        };

        void buildBasePrefixStates(
            GreedySearchCtx & ctx, std::span<const int> siteIndices, std::int32_t spawnTurn,
            const GreedyTurnOutcome & emptyOut, std::span<const int> baseChoices,
            std::vector<GreedyTurnOutcome> & prefixStates, std::size_t & validLenOut)
        {
            const std::size_t nSites = siteIndices.size();
            prefixStates.resize(nSites + 1);
            prefixStates[0] = emptyOut;
            validLenOut = nSites;
            for (std::size_t s = 0; s < nSites; ++s)
            {
                prefixStates[s + 1] = prefixStates[s];
                const int ti = baseChoices[s];
                if (ti < 0)
                    continue;
                const int sIdx = siteIndices[s];
                const MilliFunds c = Access::templateCostFor(ctx.mdl, sIdx, ti, spawnTurn);
                if (c <= 0 || c > prefixStates[s + 1].remainingFunds)
                {
                    validLenOut = s;
                    return;
                }
                ctx.workRemaining = std::max<std::int64_t>(
                    0, ctx.workRemaining - elementaryProdEvalCost(Access::input(ctx.mdl)));
                const CandidateScore sc = Access::quotePurchase(ctx.mdl, sIdx, ti, spawnTurn, prefixStates[s + 1], true);
                if (sc.utility <= 0 && !canStageCombatFerryHelper(ctx.mdl, sIdx, ti, spawnTurn, prefixStates[s + 1], sc))
                {
                    validLenOut = s;
                    return;
                }
                Access::advancePurchase(ctx.mdl, prefixStates[s + 1], sc, sIdx, spawnTurn);
            }
        }

        MilliFunds replaySingleTurnChoicesFrom(
            GreedySearchCtx & ctx, std::span<const int> siteIndices, std::int32_t spawnTurn,
            const GreedyTurnOutcome & prefixInit, std::size_t startSite,
            std::span<const int> ch, GreedyTurnOutcome & outState)
        {
            const std::int64_t evalCost = elementaryProdEvalCost(Access::input(ctx.mdl));
            outState = prefixInit;
            for (std::size_t s = startSite; s < siteIndices.size(); ++s)
            {
                const int ti = ch[s];
                if (ti < 0)
                    continue;
                const int sIdx = siteIndices[s];
                const MilliFunds c = Access::templateCostFor(ctx.mdl, sIdx, ti, spawnTurn);
                if (c <= 0 || c > outState.remainingFunds)
                    return -1;
                ctx.workRemaining = std::max<std::int64_t>(0, ctx.workRemaining - evalCost);
                const CandidateScore sc = Access::quotePurchase(ctx.mdl, sIdx, ti, spawnTurn, outState, true);
                if (sc.utility <= 0 && !canStageCombatFerryHelper(ctx.mdl, sIdx, ti, spawnTurn, outState, sc))
                    return -1;
                Access::advancePurchase(ctx.mdl, outState, sc, sIdx, spawnTurn);
            }
            return scoreGreedyStateValue(ctx, outState);
        }

        FastCache::TomorrowArenaKey makeTomorrowArenaKey(
            FastCache & fast, const FastCache::TomorrowCacheKeyView & view, bool useSubCacheArena)
        {
            FastCache::TomorrowArenaKey key;
            key.startWave = view.startWave;
            key.tomorrowFunds = view.tomorrowFunds;
            key.directCapital = view.directCapital;
            key.directVehicles = view.directVehicles;
            key.combatCount = view.combatCount;
            key.screenBodies = view.screenBodies;
            key.screenVehicles = view.screenVehicles;
            key.indirectCount = view.indirectCount;
            key.capperCount = view.capperCount;
            key.naval = view.naval;
            key.projectedClaims = view.projectedClaims;
            key.combatTransportSlots = view.combatTransportSlots;
            key.boughtCombatTransportSlots = view.boughtCombatTransportSlots;
            key.boughtCapperTransportSlots = view.boughtCapperTransportSlots;
            key.boughtTotalCapperTransportSlots = view.boughtTotalCapperTransportSlots;
            key.boughtCombatTrSiteMask = DynamicBitMask::fromView(view.boughtCombatTrSiteMask);
            key.supportReservationMask = DynamicBitMask::fromView(view.supportReservationMask);
            key.capperFerrySeatState = DynamicBitMask::fromView(view.capperFerrySeatState);
            key.absorbedE0StrikerMask = DynamicBitMask::fromView(view.absorbedE0StrikerMask);
            auto & siteArena = useSubCacheArena ? fast.subCacheSiteArena : fast.tomorrowSiteArena;
            auto & qcovArena = useSubCacheArena ? fast.subCacheQcovArena : fast.tomorrowQcovArena;
            auto & claimsArena = useSubCacheArena ? fast.subCacheClaimsArena : fast.tomorrowClaimsArena;
            auto & stopArena = useSubCacheArena ? fast.subCacheStopArena : fast.tomorrowStopArena;
            auto & frontCapArena = useSubCacheArena ? fast.subCacheFrontCapArena : fast.tomorrowFrontCapArena;
            key.sitesSpan = appendToArena(siteArena, view.sites);
            key.qcovSpan = appendToArena(qcovArena, view.quantizedCoverage);
            key.claimsSpan = appendToArena(claimsArena, view.claims);
            key.stopSpan = appendToArena(stopArena, view.threatStopTurns);
            key.frontCapSpan = appendToArena(frontCapArena, view.frontBoughtCap);
            return key;
        }

        void clearTomorrowCachesAndArenas(FastCache & fast)
        {
            fast.tomorrowCache.clear();
            fast.tomorrowSiteArena.clear();
            fast.tomorrowQcovArena.clear();
            fast.tomorrowClaimsArena.clear();
            fast.tomorrowStopArena.clear();
            fast.tomorrowFrontCapArena.clear();
        }

        void insertTomorrowCashInterval(FastCache::TomorrowValue & dst, FastCache::TomorrowCashInterval iv)
        {
            if (iv.value == dst.value &&
                iv.minFunds <= static_cast<__int128>(dst.maxFunds) + 1 &&
                dst.minFunds <= static_cast<__int128>(iv.maxFunds) + 1)
            {
                dst.minFunds = std::min(dst.minFunds, iv.minFunds);
                dst.maxFunds = std::max(dst.maxFunds, iv.maxFunds);
                return;
            }
            for (auto & prev : dst.extra)
            {
                if (iv.value == prev.value &&
                    iv.minFunds <= static_cast<__int128>(prev.maxFunds) + 1 &&
                    prev.minFunds <= static_cast<__int128>(iv.maxFunds) + 1)
                {
                    prev.minFunds = std::min(prev.minFunds, iv.minFunds);
                    prev.maxFunds = std::max(prev.maxFunds, iv.maxFunds);
                    return;
                }
            }
            if (dst.extra.size() < PROD_MAX_TOMORROW_EXTRA_INTERVALS)
                dst.extra.push_back(iv);
            else
            {
                dst.value = iv.value;
                dst.minFunds = iv.minFunds;
                dst.maxFunds = iv.maxFunds;
            }
        }

        void storeTomorrowValue(FastCache & fast, const FastCache::TomorrowCacheKeyView & view,
                                FastCache::TomorrowValue value)
        {
            if (const auto found = fast.tomorrowCache.find(view); found != fast.tomorrowCache.end())
            {
                insertTomorrowCashInterval(found->second, {value.value, value.minFunds, value.maxFunds});
                for (const auto & iv : value.extra)
                    insertTomorrowCashInterval(found->second, iv);
                return;
            }
            if (fast.tomorrowCache.size() >= PROD_TMRW_CACHE_MAX_ENTRIES)
                clearTomorrowCachesAndArenas(fast);
            fast.tomorrowCache.emplace(makeTomorrowArenaKey(fast, view), std::move(value));
        }

        void populateCarryTomorrowKeyView(const UnifiedProductionModel & mdl, const GreedyTurnOutcome & state,
                                          std::span<const int> sites, std::int32_t cacheWave,
                                          std::vector<std::uint64_t> & coverageBits,
                                          std::vector<std::int32_t> & stopKey,
                                          FastCache::TomorrowCacheKeyView & view,
                                          const DynamicBitMask * observed)
        {
            const auto & input = Access::input(mdl);
            const auto * fast = Access::fastPtr(mdl);
            const std::int32_t normCombatCnt =
                (state.directCapital > 0 || state.combatCount > 0 || input.totalFriendlyCombatCapital > 0) ? 1 : 0;
            const std::int32_t normCapperCnt =
                (fast == nullptr || fast->anyTransportTemplate || fast->snap().totalWaitingLiveTransportSlots > 0)
                    ? state.capperCount : 0;
            coverageBits.resize(state.coverage.size());
            if (observed != nullptr)
            {
                for (std::size_t i = 0; i < state.coverage.size(); ++i)
                    coverageBits[i] = observed->test(i) ? std::bit_cast<std::uint64_t>(state.coverage[i]) : 0;
                stopKey.resize(state.threatStopTurns.size());
                for (std::size_t i = 0; i < state.threatStopTurns.size(); ++i)
                    stopKey[i] = observed->test(i) ? state.threatStopTurns[i] : input.horizonTurns;
                appendCoveredReliefKey(stopKey, state.coveredRelief, observed);
            }
            else
            {
                std::ranges::transform(state.coverage, coverageBits.begin(), [](double coverage) {
                    return std::bit_cast<std::uint64_t>(coverage);
                });
                stopKey.assign(state.threatStopTurns.begin(), state.threatStopTurns.end());
                appendCoveredReliefKey(stopKey, state.coveredRelief);
            }
            static const DynamicBitMask emptyCarryTmrwMask;
            const NavalState normNaval = normalizeCacheNaval(fast, state.naval);
            const DynamicBitMaskView normAbsorbedE0 =
                cacheWave > 0 ? emptyCarryTmrwMask.view() : state.absorbedE0StrikerMask.view();
            view = FastCache::TomorrowCacheKeyView{
                cacheWave, state.remainingFunds, state.directCapital, state.directVehicles,
                normCombatCnt, state.screens.additionalBodies, state.screens.assignedVehicles,
                state.indirectCount, normCapperCnt, normNaval, false,
                state.combatTransportSlots, state.boughtCombatTransportSlots,
                state.boughtCapperTransportSlots, state.boughtTotalCapperTransportSlots,
                state.boughtCombatTrSiteMask.view(), state.supportReservationMask.view(),
                state.capperFerrySeatState.view(), normAbsorbedE0,
                sites, coverageBits, state.claims, stopKey, state.frontBoughtCap};
        }

        void buildCarryWaveBoundsForState(
            const UnifiedProductionModel & mdl, std::span<const int> futureSites,
            std::span<const int> extraSites, MilliFunds maxW1Budget,
            const GreedyTurnOutcome & baseState,
            std::vector<LpSlopeSeg> & carryAboveOrdMergedHullOut,
            std::vector<LpSlopeSeg> & allCarryMergedHullOut,
            MilliFunds & carryWaveSumOut, MilliFunds & carryAllowanceOut,
            MilliFunds & allCarryCumOrdOut,
            std::vector<std::pair<MilliFunds, MilliFunds>> * carryWaveBoundsOut)
        {
            carryAboveOrdMergedHullOut.clear();
            allCarryMergedHullOut.clear();
            carryWaveSumOut = 0;
            carryAllowanceOut = 0;
            allCarryCumOrdOut = 0;
            if (carryWaveBoundsOut != nullptr)
                carryWaveBoundsOut->clear();
            const auto & input = Access::input(mdl);
            if (input.horizonTurns <= MIN_HORIZON_FOR_WAVE2_SPAWN || futureSites.empty())
                return;

            const std::size_t nProps = input.properties.size();
            std::vector<std::int32_t> allClaimed1(nProps, 1);
            MilliFunds cumOrd = 0;
            __int128 totalCarrySum = 0;
            __int128 tailSum = 0;
            bool foundStartWave = false;
            MilliFunds startWaveMaxItem = 0;
            MilliFunds startWaveCumOrd = 0;
            std::vector<LpSlopeSeg> startWaveHull;

            for (std::int32_t w = 2; w < input.horizonTurns - 1; ++w)
            {
                const MilliFunds rep = w == 2 ? input.wave2RepairBill : 0;
                const MilliFunds minOrdW = std::max<MilliFunds>(
                    0, Access::scheduledIncomeForWave(mdl, w, baseState.claims) - rep);
                const MilliFunds ordW = std::max<MilliFunds>(
                    0, Access::scheduledIncomeForWave(mdl, w, allClaimed1) - rep);
                cumOrd = static_cast<MilliFunds>(std::min<__int128>(
                    std::numeric_limits<MilliFunds>::max(), static_cast<__int128>(cumOrd) + ordW));
                const MilliFunds maxWBudget = static_cast<MilliFunds>(std::min<__int128>(
                    std::numeric_limits<MilliFunds>::max(), static_cast<__int128>(maxW1Budget) + cumOrd));
                const auto wCorners = buildOptimisticCornerStates(
                    mdl, futureSites, maxWBudget, baseState, extraSites);

                std::vector<LpSlopeSeg> wHull;
                MilliFunds wMaxItem = 0;
                __int128 maxSiteCostSum = 0;
                for (const int fs : futureSites)
                {
                    auto items = buildOptimisticSiteHullItems(mdl, fs, w, maxWBudget, baseState, wCorners);
                    if (items.empty())
                        continue;
                    MilliFunds siteMaxCost = 0;
                    for (const auto & it : items)
                    {
                        wMaxItem = std::max(wMaxItem, it.util);
                        siteMaxCost = std::max(siteMaxCost, it.cost);
                    }
                    maxSiteCostSum += siteMaxCost;
                    std::vector<FastCache::CarryoverLpSiteHullItem> hull;
                    buildCarrySiteConcaveHull(0, 0, items, hull);
                    wHull = mergeTwoSlopeLists(wHull, hullToSlopeSegments(hull));
                }
                const MilliFunds wMaxUtil = evalLpSlopeCeiling(wHull, maxWBudget);
                if (carryWaveBoundsOut != nullptr)
                    carryWaveBoundsOut->emplace_back(ordW, wMaxUtil);
                if (wMaxUtil <= 0)
                    continue;
                // Conserve cross-wave cash across all active carry waves for bestFunded upper bound.
                allCarryMergedHullOut = mergeTwoSlopeLists(allCarryMergedHullOut, wHull);
                // Before divergence, funded and ordinary share claims and curve; if minOrdW settles all sites, delta is 0.
                if (!foundStartWave && static_cast<__int128>(minOrdW) >= maxSiteCostSum)
                    continue;
                totalCarrySum += wMaxUtil;
                if (!foundStartWave)
                {
                    foundStartWave = true;
                    startWaveMaxItem = wMaxItem;
                    startWaveCumOrd = cumOrd;
                    startWaveHull = std::move(wHull);
                }
                else
                {
                    tailSum += wMaxUtil;
                }
            }
            allCarryCumOrdOut = cumOrd;
            carryWaveSumOut = static_cast<MilliFunds>(
                std::min<__int128>(std::numeric_limits<MilliFunds>::max(), totalCarrySum));
            if (!foundStartWave)
                return;
            if (futureSites.size() == 1)
            {
                const __int128 rawAllow = static_cast<__int128>(startWaveMaxItem) + tailSum;
                if (rawAllow >= totalCarrySum)
                {
                    carryAllowanceOut = carryWaveSumOut;
                }
                else
                {
                    carryAllowanceOut = static_cast<MilliFunds>(
                        std::min<__int128>(std::numeric_limits<MilliFunds>::max(), rawAllow));
                    carryAboveOrdMergedHullOut = std::move(startWaveHull);
                }
            }
            else
            {
                // Multi-site admissible decomposition: U_fun(w*) <= wHull(startWaveCumOrd) + trim(wHull, startWaveCumOrd)(rem2).
                const MilliFunds startWaveBaseOrd = evalLpSlopeCeiling(startWaveHull, startWaveCumOrd);
                const __int128 multiAllow = static_cast<__int128>(startWaveBaseOrd) + tailSum;
                if (multiAllow >= totalCarrySum)
                {
                    carryAllowanceOut = carryWaveSumOut;
                }
                else
                {
                    carryAllowanceOut = static_cast<MilliFunds>(
                        std::min<__int128>(std::numeric_limits<MilliFunds>::max(), multiAllow));
                    carryAboveOrdMergedHullOut = trimHullPrefix(startWaveHull, startWaveCumOrd);
                }
            }
        }

        MilliFunds evalLagRootUpperBoundAtQ16(
            const MckpWave0BoundTable & table,
            std::span<const std::vector<OptimisticSiteItemParts>> w0Parts,
            std::span<const std::vector<OptimisticSiteItemParts>> w1Parts,
            MilliFunds funds, MilliFunds capPoolRoot, std::int32_t lamQ16)
        {
            std::vector<LpSlopeSeg> w0Hull;
            std::vector<FastCache::CarryoverLpSiteHullItem> tmpItems;
            std::vector<FastCache::CarryoverLpSiteHullItem> tmpHull;
            for (const auto & siteParts : w0Parts)
            {
                tmpItems.clear();
                for (const auto & pt : siteParts)
                {
                    const MilliFunds u = evalLagItemUtilQ16(pt, lamQ16);
                    if (u > 0)
                        tmpItems.push_back({pt.tmplIdx, pt.cost, u});
                }
                if (tmpItems.empty())
                    continue;
                buildCarrySiteConcaveHull(0, 0, tmpItems, tmpHull);
                w0Hull = mergeTwoSlopeLists(w0Hull, hullToSlopeSegments(tmpHull));
            }
            const MilliFunds pen = evalLagPoolPenaltyQ16(capPoolRoot, lamQ16);
            if (!table.hasTomorrowBound)
                return saturatingAddFunds(evalLpSlopeCeiling(w0Hull, funds), pen);
            std::vector<LpSlopeSeg> w1Hull;
            for (const auto & fParts : w1Parts)
            {
                tmpItems.clear();
                for (const auto & pt : fParts)
                {
                    const MilliFunds u = evalLagItemUtilQ16(pt, lamQ16);
                    if (u > 0)
                        tmpItems.push_back({pt.tmplIdx, pt.cost, u});
                }
                if (tmpItems.empty())
                    continue;
                buildCarrySiteConcaveHull(0, 0, tmpItems, tmpHull);
                w1Hull = mergeTwoSlopeLists(w1Hull, hullToSlopeSegments(tmpHull));
            }
            const MilliFunds w1Base = evalLpSlopeCeiling(w1Hull, table.wave1MaxIncome);
            const auto tailW1 = trimHullPrefix(w1Hull, table.wave1MaxIncome);
            MilliFunds cap = saturatingAddFunds(
                evalMergedLpSlopeCeiling(w0Hull, tailW1, funds), saturatingAddFunds(w1Base, table.carryWaveSum));
            if (table.hasCarryOrdSubBound)
            {
                const auto joint = mergeTwoSlopeLists(w1Hull, table.carryAboveOrdMergedHull);
                const MilliFunds jBase = evalLpSlopeCeiling(joint, table.wave1MaxIncome);
                const auto tailJ = trimHullPrefix(joint, table.wave1MaxIncome);
                cap = std::min(cap, saturatingAddFunds(
                    evalMergedLpSlopeCeiling(w0Hull, tailJ, funds),
                    saturatingAddFunds(jBase, table.carrySynergyAndJumpAllowance)));
            }
            if (!table.allCarryMergedHull.empty() || !w1Hull.empty())
            {
                const auto allF = table.allCarryMergedHull.empty()
                    ? w1Hull : mergeTwoSlopeLists(w1Hull, table.allCarryMergedHull);
                const MilliFunds fixedFut = saturatingAddFunds(table.wave1MaxIncome, table.allCarryCumOrd);
                const MilliFunds aBase = evalLpSlopeCeiling(allF, fixedFut);
                const auto tailA = trimHullPrefix(allF, fixedFut);
                cap = std::min(cap, saturatingAddFunds(evalMergedLpSlopeCeiling(w0Hull, tailA, funds), aBase));
            }
            return saturatingAddFunds(cap, pen);
        }

        void populateLagBoundTableAtQ16(
            const UnifiedProductionModel & mdl, std::span<const int> sites,
            std::span<const MilliFunds> rootUtilBySiteTmpl,
            std::span<const std::vector<OptimisticSiteItemParts>> w0Parts,
            std::span<const std::vector<OptimisticSiteItemParts>> w1Parts,
            std::int32_t lamQ16, MckpWave0BoundTable & table)
        {
            const auto & input = Access::input(mdl);
            const auto * fast = Access::fastPtr(mdl);
            const std::size_t nSites = sites.size();
            const std::size_t nRootTmpls = input.templates.size();
            const auto emptyLegs = decltype(fast->snap().boughtTransportBySiteCapTmpl){};
            const auto & legs = fast != nullptr ? fast->snap().boughtTransportBySiteCapTmpl : emptyLegs;
            table.lagCapLamQ16 = lamQ16;
            table.lagSiteOptItems.resize(nSites);
            table.lagSiteMaxCost.assign(nSites, 0);
            table.lagSiteSlopeHulls.resize(nSites);
            table.lagSiteCostCapHulls.resize(nSites);
            table.lagSuffixSlopeHulls.resize(nSites + 1);
            table.lagRefillSiteSlopeHulls.resize(nSites);
            for (std::size_t p = nSites; p-- > 0;)
            {
                const int sIdx = sites[p];
                std::vector<FastCache::CarryoverLpSiteHullItem> items;
                std::vector<FastCache::CarryoverLpSiteHullItem> refillItems;
                MilliFunds maxC = 0;
                for (const auto & pt : w0Parts[p])
                {
                    const MilliFunds u = evalLagItemUtilQ16(pt, lamQ16);
                    if (u <= 0)
                        continue;
                    const FastCache::CarryoverLpSiteHullItem it{pt.tmplIdx, pt.cost, u};
                    items.push_back(it);
                    maxC = std::max(maxC, pt.cost);
                    const std::size_t stKey =
                        static_cast<std::size_t>(sIdx) * nRootTmpls + static_cast<std::size_t>(pt.tmplIdx);
                    const bool isRefill = rootUtilBySiteTmpl[stKey] <= 0 ||
                        (input.templates[static_cast<std::size_t>(pt.tmplIdx)].canCapture &&
                         stKey < legs.size() && !legs[stKey].empty());
                    if (isRefill)
                        refillItems.push_back(it);
                }
                std::vector<FastCache::CarryoverLpSiteHullItem> hull;
                buildCarrySiteConcaveHull(0, 0, items, hull);
                table.lagSiteSlopeHulls[p] = hullToSlopeSegments(hull);
                table.lagSiteCostCapHulls[p] = buildSiteCostCapHulls(items, maxC);
                table.lagSuffixSlopeHulls[p] = mergeTwoSlopeLists(
                    table.lagSiteSlopeHulls[p], table.lagSuffixSlopeHulls[p + 1]);
                table.lagSiteOptItems[p] = std::move(items);
                table.lagSiteMaxCost[p] = maxC;
                if (!refillItems.empty())
                {
                    std::vector<FastCache::CarryoverLpSiteHullItem> rHull;
                    buildCarrySiteConcaveHull(0, 0, refillItems, rHull);
                    table.lagRefillSiteSlopeHulls[p] = hullToSlopeSegments(rHull);
                }
            }
            if (!table.hasTomorrowBound)
                return;
            std::vector<FastCache::CarryoverLpSiteHullItem> tmpItems;
            std::vector<FastCache::CarryoverLpSiteHullItem> tmpHull;
            for (const auto & fParts : w1Parts)
            {
                tmpItems.clear();
                for (const auto & pt : fParts)
                {
                    const MilliFunds u = evalLagItemUtilQ16(pt, lamQ16);
                    if (u > 0)
                        tmpItems.push_back({pt.tmplIdx, pt.cost, u});
                }
                if (tmpItems.empty())
                    continue;
                buildCarrySiteConcaveHull(0, 0, tmpItems, tmpHull);
                table.lagWave1SlopeHull = mergeTwoSlopeLists(table.lagWave1SlopeHull, hullToSlopeSegments(tmpHull));
            }
            if (!table.hasCarryOrdSubBound)
            {
                table.lagJointW1CarryHull = table.lagWave1SlopeHull;
                table.lagAllFutureHull = table.lagWave1SlopeHull;
                table.lagWave1BaseU = evalLpSlopeCeiling(table.lagWave1SlopeHull, table.wave1MaxIncome);
                table.lagTailWave1Hull = trimHullPrefix(table.lagWave1SlopeHull, table.wave1MaxIncome);
                table.lagJointBaseU = table.lagWave1BaseU;
                table.lagTailJointHull = table.lagTailWave1Hull;
                table.lagAllFutureBaseU = table.lagWave1BaseU;
                table.lagTailAllFutureHull = table.lagTailWave1Hull;
                return;
            }
            table.lagJointW1CarryHull = mergeTwoSlopeLists(table.lagWave1SlopeHull, table.carryAboveOrdMergedHull);
            table.lagAllFutureHull = table.allCarryMergedHull.empty()
                ? table.lagWave1SlopeHull
                : mergeTwoSlopeLists(table.lagWave1SlopeHull, table.allCarryMergedHull);
            const MilliFunds fixedFut = saturatingAddFunds(table.wave1MaxIncome, table.allCarryCumOrd);
            table.lagWave1BaseU = evalLpSlopeCeiling(table.lagWave1SlopeHull, table.wave1MaxIncome);
            table.lagTailWave1Hull = trimHullPrefix(table.lagWave1SlopeHull, table.wave1MaxIncome);
            table.lagJointBaseU = evalLpSlopeCeiling(table.lagJointW1CarryHull, table.wave1MaxIncome);
            table.lagTailJointHull = trimHullPrefix(table.lagJointW1CarryHull, table.wave1MaxIncome);
            table.lagAllFutureBaseU = evalLpSlopeCeiling(table.lagAllFutureHull, fixedFut);
            table.lagTailAllFutureHull = trimHullPrefix(table.lagAllFutureHull, fixedFut);
        }

        void optimizeLagrangianCapMultiplier(
            const UnifiedProductionModel & mdl, std::span<const int> sites,
            MilliFunds funds, const GreedyTurnOutcome & rootState,
            std::span<const MilliFunds> rootUtilBySiteTmpl,
            std::span<const std::vector<OptimisticSiteItemParts>> w0Parts,
            std::span<const std::vector<OptimisticSiteItemParts>> w1Parts,
            MckpWave0BoundTable & table)
        {
            bool anyCapPart = false;
            for (const auto & sp : w0Parts)
            {
                for (const auto & pt : sp)
                {
                    if (pt.capOnlyUtil > 0)
                    {
                        anyCapPart = true;
                        break;
                    }
                }
                if (anyCapPart)
                    break;
            }
            if (!anyCapPart)
                return;
            const MilliFunds capPoolRoot = computeTotalCapperPool(mdl, rootState);
            const MilliFunds baseUb = evalLagRootUpperBoundAtQ16(table, w0Parts, w1Parts, funds, capPoolRoot, 0);
            std::int32_t bestLam = 0;
            MilliFunds bestUb = baseUb;
            constexpr std::array<std::int32_t, 4> GRID_Q16{
                LAG_Q16_QUARTER, LAG_Q16_HALF, LAG_Q16_THREE_QUARTERS, LAG_Q16_ONE};
            for (const std::int32_t candLam : GRID_Q16)
            {
                const MilliFunds u = evalLagRootUpperBoundAtQ16(table, w0Parts, w1Parts, funds, capPoolRoot, candLam);
                if (u < bestUb)
                {
                    bestUb = u;
                    bestLam = candLam;
                }
            }
            std::int32_t step = LAG_BISECT_INIT_STEP_Q16;
            for (int r = 0; r < LAG_BISECT_ROUNDS; ++r)
            {
                const std::array<std::int32_t, 2> neighbors{
                    std::max<std::int32_t>(0, bestLam - step),
                    std::min<std::int32_t>(LAG_Q16_ONE, bestLam + step)};
                for (const std::int32_t candLam : neighbors)
                {
                    if (candLam == bestLam)
                        continue;
                    const MilliFunds u = evalLagRootUpperBoundAtQ16(table, w0Parts, w1Parts, funds, capPoolRoot, candLam);
                    if (u < bestUb)
                    {
                        bestUb = u;
                        bestLam = candLam;
                    }
                }
                step /= 2;
            }
            if (bestLam > 0 && bestUb < baseUb)
                populateLagBoundTableAtQ16(mdl, sites, rootUtilBySiteTmpl, w0Parts, w1Parts, bestLam, table);
        }

        void buildMckpWave0BoundTable(
            const UnifiedProductionModel & mdl, std::span<const int> sites, std::span<const int> futureSites,
            MilliFunds funds, const GreedyTurnOutcome & rootState,
            std::span<const MilliFunds> rootUtilBySiteTmpl, MckpWave0BoundTable & table)
        {
            const auto & input = Access::input(mdl);
            const auto * fast = Access::fastPtr(mdl);
            const std::size_t nSites = sites.size();
            const std::size_t nRootTmpls = input.templates.size();
            table.siteOptItems.resize(nSites);
            table.siteMaxCost.assign(nSites, 0);
            table.siteSlopeHulls.resize(nSites);
            table.siteCostCapHulls.resize(nSites);
            table.suffixSlopeHulls.resize(nSites + 1);
            table.refillSiteSlopeHulls.resize(nSites);
            table.suffixCanUnlockRefill.assign(nSites + 1, 0);
            const auto corners = buildOptimisticCornerStates(mdl, sites, funds, rootState);
            table.paidFerryBestScreen = corners.paidFerryBestScreen;
            const bool hasGuarded = fast != nullptr && !fast->snap().guardedFerryEnemyList.empty();
            bool anySuffixUnlock = hasGuarded;
            const auto emptyLegs = decltype(fast->snap().boughtTransportBySiteCapTmpl){};
            const auto & legs = fast != nullptr ? fast->snap().boughtTransportBySiteCapTmpl : emptyLegs;
            std::vector<std::vector<OptimisticSiteItemParts>> w0Parts(nSites);
            for (std::size_t p = nSites; p-- > 0;)
            {
                const int sIdx = sites[p];
                w0Parts[p] = buildOptimisticSiteItemParts(mdl, sIdx, 0, funds, rootState, corners);
                std::vector<FastCache::CarryoverLpSiteHullItem> items;
                items.reserve(w0Parts[p].size());
                MilliFunds maxC = 0;
                std::vector<FastCache::CarryoverLpSiteHullItem> refillItems;
                for (const auto & pt : w0Parts[p])
                {
                    const FastCache::CarryoverLpSiteHullItem it{pt.tmplIdx, pt.cost, pt.totalUtil};
                    items.push_back(it);
                    maxC = std::max(maxC, it.cost);
                    const std::size_t stKey =
                        static_cast<std::size_t>(sIdx) * nRootTmpls + static_cast<std::size_t>(it.tmplIdx);
                    const bool isRefill = rootUtilBySiteTmpl[stKey] <= 0 ||
                        (input.templates[static_cast<std::size_t>(it.tmplIdx)].canCapture &&
                         stKey < legs.size() && !legs[stKey].empty());
                    if (isRefill)
                        refillItems.push_back(it);
                }
                for (const int ti : input.sites[static_cast<std::size_t>(sIdx)].buildableTemplateIndices)
                {
                    if (ti < 0 || static_cast<std::size_t>(ti) >= nRootTmpls)
                        continue;
                    const auto & t = input.templates[static_cast<std::size_t>(ti)];
                    if (Access::templateCostFor(mdl, sIdx, ti, 0) <= funds &&
                        ((t.hasWeapons && !t.isTransporter && t.minRange <= 1) || t.isTransporter))
                    {
                        anySuffixUnlock = true;
                    }
                }
                table.suffixCanUnlockRefill[p] = anySuffixUnlock ? 1 : 0;
                std::vector<FastCache::CarryoverLpSiteHullItem> hull;
                buildCarrySiteConcaveHull(0, 0, items, hull);
                table.siteSlopeHulls[p] = hullToSlopeSegments(hull);
                table.siteCostCapHulls[p] = buildSiteCostCapHulls(items, maxC);
                table.suffixSlopeHulls[p] = mergeTwoSlopeLists(
                    table.siteSlopeHulls[p], table.suffixSlopeHulls[p + 1]);
                table.siteOptItems[p] = std::move(items);
                table.siteMaxCost[p] = maxC;
                if (!refillItems.empty())
                {
                    std::vector<FastCache::CarryoverLpSiteHullItem> rHull;
                    buildCarrySiteConcaveHull(0, 0, refillItems, rHull);
                    table.refillSiteSlopeHulls[p] = hullToSlopeSegments(rHull);
                }
            }
            std::vector<std::vector<OptimisticSiteItemParts>> w1Parts;
            if (input.horizonTurns <= 2 || futureSites.empty())
            {
                optimizeLagrangianCapMultiplier(mdl, sites, funds, rootState, rootUtilBySiteTmpl, w0Parts, w1Parts, table);
                return;
            }

            table.hasTomorrowBound = true;
            MilliFunds maxExtraTurn1Inc = 0;
            for (std::size_t pi = 0; pi < input.properties.size(); ++pi)
            {
                const auto & prop = input.properties[pi];
                if (prop.income <= 0 || (pi < rootState.claims.size() && rootState.claims[pi] > 0 && rootState.claims[pi] <= 1))
                    continue;
                for (const int sIdx : sites)
                {
                    const TilePoint sTile = input.sites[static_cast<std::size_t>(sIdx)].tile;
                    const int dist = manhattanDistance(sTile, prop.tile);
                    bool reachable = false;
                    for (const int ti : input.sites[static_cast<std::size_t>(sIdx)].buildableTemplateIndices)
                    {
                        if (ti >= 0 && static_cast<std::size_t>(ti) < nRootTmpls &&
                            input.templates[static_cast<std::size_t>(ti)].canCapture &&
                            dist <= input.templates[static_cast<std::size_t>(ti)].movementPoints &&
                            Access::templateCostFor(mdl, sIdx, ti, 0) <= funds)
                        {
                            reachable = true;
                            break;
                        }
                    }
                    if (reachable)
                    {
                        maxExtraTurn1Inc += prop.income;
                        break;
                    }
                }
            }
            table.wave1MaxIncome = std::max<MilliFunds>(
                0, Access::scheduledIncomeForWave(mdl, 1, rootState.claims) - input.nextTurnRepairBill + maxExtraTurn1Inc);
            const MilliFunds maxW1Budget = funds + table.wave1MaxIncome;
            const auto fCorners = buildOptimisticCornerStates(mdl, futureSites, maxW1Budget, rootState, sites);
            w1Parts.reserve(futureSites.size());
            for (const int fs : futureSites)
            {
                auto parts = buildOptimisticSiteItemParts(mdl, fs, 1, maxW1Budget, rootState, fCorners);
                std::vector<FastCache::CarryoverLpSiteHullItem> items;
                items.reserve(parts.size());
                for (const auto & pt : parts)
                    items.push_back({pt.tmplIdx, pt.cost, pt.totalUtil});
                std::vector<FastCache::CarryoverLpSiteHullItem> hull;
                buildCarrySiteConcaveHull(0, 0, items, hull);
                table.wave1SlopeHull = mergeTwoSlopeLists(table.wave1SlopeHull, hullToSlopeSegments(hull));
                w1Parts.push_back(std::move(parts));
            }
            if (input.horizonTurns <= MIN_HORIZON_FOR_WAVE2_SPAWN)
            {
                table.jointW1CarryHull = table.wave1SlopeHull;
                table.allFutureHull = table.wave1SlopeHull;
                table.wave1BaseU = evalLpSlopeCeiling(table.wave1SlopeHull, table.wave1MaxIncome);
                table.tailWave1Hull = trimHullPrefix(table.wave1SlopeHull, table.wave1MaxIncome);
                table.jointBaseU = table.wave1BaseU;
                table.tailJointHull = table.tailWave1Hull;
                table.allFutureBaseU = table.wave1BaseU;
                table.tailAllFutureHull = table.tailWave1Hull;
                optimizeLagrangianCapMultiplier(mdl, sites, funds, rootState, rootUtilBySiteTmpl, w0Parts, w1Parts, table);
                return;
            }
            buildCarryWaveBoundsForState(
                mdl, futureSites, sites, maxW1Budget, rootState,
                table.carryAboveOrdMergedHull, table.allCarryMergedHull,
                table.carryWaveSum, table.carrySynergyAndJumpAllowance,
                table.allCarryCumOrd, &table.carryWaveBounds);
            table.hasCarryOrdSubBound = true;
            table.jointW1CarryHull = mergeTwoSlopeLists(table.wave1SlopeHull, table.carryAboveOrdMergedHull);
            table.allFutureHull = table.allCarryMergedHull.empty()
                ? table.wave1SlopeHull
                : mergeTwoSlopeLists(table.wave1SlopeHull, table.allCarryMergedHull);
            const MilliFunds fixedFutureBudget = static_cast<MilliFunds>(std::min<__int128>(
                std::numeric_limits<MilliFunds>::max(),
                static_cast<__int128>(table.wave1MaxIncome) + table.allCarryCumOrd));
            table.wave1BaseU = evalLpSlopeCeiling(table.wave1SlopeHull, table.wave1MaxIncome);
            table.tailWave1Hull = trimHullPrefix(table.wave1SlopeHull, table.wave1MaxIncome);
            table.jointBaseU = evalLpSlopeCeiling(table.jointW1CarryHull, table.wave1MaxIncome);
            table.tailJointHull = trimHullPrefix(table.jointW1CarryHull, table.wave1MaxIncome);
            table.allFutureBaseU = evalLpSlopeCeiling(table.allFutureHull, fixedFutureBudget);
            table.tailAllFutureHull = trimHullPrefix(table.allFutureHull, fixedFutureBudget);
            table.carryHint = UnifiedProductionModel::ProdCarryBoundHint{
                table.carryAboveOrdMergedHull,
                table.carrySynergyAndJumpAllowance,
                table.carryWaveSum,
                table.hasCarryOrdSubBound,
                table.allCarryMergedHull,
                table.allCarryCumOrd};
            optimizeLagrangianCapMultiplier(mdl, sites, funds, rootState, rootUtilBySiteTmpl, w0Parts, w1Parts, table);
        }

        bool tryFindCachedExactOrSupersetPlan(
            const FastCache & cache, const ExactSubsetPlanKey & exactKey,
            std::span<const int> openSiteIndices, ProductionPlan & outPlan)
        {
            if (const auto it = cache.exactSubsetPlanCache.find(exactKey);
                it != cache.exactSubsetPlanCache.end() && it->second.ready)
            {
                outPlan = it->second.plan;
                return true;
            }
            const ExactSubsetSupersetBucketKey bucketKey{
                exactKey.funds, exactKey.projectActiveClaims, exactKey.claimedTurns};
            const auto bIt = cache.exactSubsetSupersetBuckets.find(bucketKey);
            if (bIt == cache.exactSubsetSupersetBuckets.end() || bIt->second.empty())
                return false;
            std::vector<int> sortedQuery(openSiteIndices.begin(), openSiteIndices.end());
            std::ranges::sort(sortedQuery);
            for (const auto & candKey : bIt->second)
            {
                const auto it = cache.exactSubsetPlanCache.find(candKey);
                if (it == cache.exactSubsetPlanCache.end() || !it->second.ready || it->second.plan.budgetExhausted)
                    continue;
                // Exact superset dominance: if optimal P* for S_big only uses U <= S_sub <= S_big, P* is optimal for S_sub.
                if (std::ranges::includes(it->second.sortedOpenSites, sortedQuery) &&
                    std::ranges::includes(sortedQuery, it->second.sortedUsedSites))
                {
                    outPlan = it->second.plan;
                    return true;
                }
            }
            return false;
        }

        MilliFunds findCachedLeaveOneOutSeedFloor(
            const FastCache & cache, MilliFunds funds, bool projectActiveClaims,
            std::span<const int> sites, const std::vector<std::int32_t> & claims)
        {
            const ExactSubsetSupersetBucketKey bucketKey{funds, projectActiveClaims, claims};
            const auto bIt = cache.exactSubsetSupersetBuckets.find(bucketKey);
            if (bIt == cache.exactSubsetSupersetBuckets.end() || bIt->second.empty())
                return 0;
            std::vector<int> sortedQuery(sites.begin(), sites.end());
            std::ranges::sort(sortedQuery);
            MilliFunds bestFloor = 0;
            for (const auto & candKey : bIt->second)
            {
                const auto it = cache.exactSubsetPlanCache.find(candKey);
                if (it == cache.exactSubsetPlanCache.end() || !it->second.ready || it->second.plan.budgetExhausted)
                    continue;
                if (it->second.sortedOpenSites.size() != sortedQuery.size() + 1 ||
                    !std::ranges::includes(it->second.sortedOpenSites, sortedQuery))
                {
                    continue;
                }
                int excluded = -1;
                for (const int s : it->second.sortedOpenSites)
                {
                    if (!std::ranges::binary_search(sortedQuery, s))
                    {
                        excluded = s;
                        break;
                    }
                }
                if (excluded < 0)
                    continue;
                for (const auto & lo : it->second.leaveOneOut)
                {
                    if (lo.siteIdx == excluded)
                    {
                        bestFloor = std::max(bestFloor, lo.bestWithout);
                        break;
                    }
                }
            }
            return bestFloor;
        }

        bool tryFindCachedCertifiedLeaveOneOutMarginal(
            const FastCache & cache, MilliFunds funds, bool projectActiveClaims,
            std::span<const int> sites, const std::vector<std::int32_t> & claims,
            MilliFunds & outMarginal)
        {
            const ExactSubsetSupersetBucketKey bucketKey{funds, projectActiveClaims, claims};
            const auto bIt = cache.exactSubsetSupersetBuckets.find(bucketKey);
            if (bIt == cache.exactSubsetSupersetBuckets.end() || bIt->second.empty())
                return false;
            std::vector<int> sortedQuery(sites.begin(), sites.end());
            std::ranges::sort(sortedQuery);
            for (const auto & candKey : bIt->second)
            {
                const auto it = cache.exactSubsetPlanCache.find(candKey);
                if (it == cache.exactSubsetPlanCache.end() || !it->second.ready || it->second.plan.budgetExhausted)
                    continue;
                if (it->second.sortedOpenSites.size() != sortedQuery.size() + 1 ||
                    !std::ranges::includes(it->second.sortedOpenSites, sortedQuery))
                {
                    continue;
                }
                int excluded = -1;
                for (const int s : it->second.sortedOpenSites)
                {
                    if (!std::ranges::binary_search(sortedQuery, s))
                    {
                        excluded = s;
                        break;
                    }
                }
                if (excluded < 0)
                    continue;
                for (const auto & lo : it->second.leaveOneOut)
                {
                    if (lo.siteIdx == excluded && lo.bestWithout >= lo.maxPrunedUb)
                    {
                        outMarginal = std::max<MilliFunds>(0, lo.bestWithout - it->second.plan.saveOnlyValue);
                        return true;
                    }
                }
            }
            return false;
        }

        void deductCachedProdLookupWork(const ProductionModelInput & input, std::int64_t * liveWorkLeft) noexcept
        {
            if (liveWorkLeft != nullptr)
                *liveWorkLeft = std::max<std::int64_t>(0, *liveWorkLeft - 1);
            else if (input.workLeft != nullptr && !detail::threadLocalInUnifiedPool())
                *input.workLeft = std::max<std::int64_t>(0, *input.workLeft - 1);
        }

    } // namespace

    std::vector<int> UnifiedProductionInternalAccess::collectSortedActiveOpenSites(
        const UnifiedProductionModel & mdl, std::span<const TilePoint> openFriendlySites,
        MilliFunds spendableFunds)
    {
        const auto & input = mdl.m_input;
        const auto * fast = mdl.m_fast.get();
        std::vector<int> openSiteIndices;
        openSiteIndices.reserve(openFriendlySites.size());
        for (const TilePoint t : openFriendlySites)
        {
            const int idx = mdl.findSiteIndex(t, OwnerSign::Ours);
                if (idx < 0 || std::ranges::find(openSiteIndices, idx) != openSiteIndices.end())
                    continue;
                if (fast != nullptr && static_cast<std::size_t>(idx) < fast->siteMinBuildableCost.size() &&
                    spendableFunds < fast->siteMinBuildableCost[static_cast<std::size_t>(idx)])
                {
                    continue;
                }
                openSiteIndices.push_back(idx);
            }
            if (fast != nullptr && !openSiteIndices.empty() && spendableFunds > 0)
            {
                const auto & snap = fast->snap();
                std::vector<int> activeOpen;
                activeOpen.reserve(openSiteIndices.size());
                const std::size_t nTmpls = input.templates.size();
                for (const int idx : openSiteIndices)
                {
                    const std::size_t sIdx = static_cast<std::size_t>(idx);
                    bool mayBuild = (sIdx < fast->siteHasE0PadEvent.size() && fast->siteHasE0PadEvent[sIdx] != 0);
                    if (!mayBuild)
                    {
                        const auto & buildables = input.sites[sIdx].buildableTemplateIndices;
                        for (const int ti : buildables)
                        {
                            if (ti < 0 || static_cast<std::size_t>(ti) >= nTmpls)
                                continue;
                            const MilliFunds tc = Access::templateCostFor(mdl, idx, ti, 0);
                            if (tc <= 0 || tc > spendableFunds)
                                continue;
                            const auto & t = input.templates[static_cast<std::size_t>(ti)];
                            if (t.canCapture || (t.canResupplyUnits && !input.fuelEndangeredUnits.empty()))
                            {
                                mayBuild = true;
                                break;
                            }
                            const std::size_t stKey = sIdx * nTmpls + static_cast<std::size_t>(ti);
                            if (t.isTransporter && t.loadingPlace > 0 && snap.transportTablesReady &&
                                stKey < snap.transportBySiteTmpl.size())
                            {
                                const auto & tsd = snap.transportBySiteTmpl[stKey];
                                if (tsd.boughtCapperSourceBit >= 0 || !tsd.capperLegs.empty() || !tsd.factoryCombatLegs.empty() ||
                                    !tsd.liveCombatLegs.empty())
                                {
                                    mayBuild = true;
                                    break;
                                }
                            }
                            if (t.hasWeapons && t.movementPoints > 0)
                            {
                                const bool hasBoard =
                                    (stKey < snap.waitingTransportCombatBySiteTmpl.size() &&
                                     !snap.waitingTransportCombatBySiteTmpl[stKey].empty()) ||
                                    (stKey < snap.boughtTransportCombatBySiteTmpl.size() &&
                                     !snap.boughtTransportCombatBySiteTmpl[stKey].empty());
                                if (hasBoard)
                                {
                                    mayBuild = true;
                                    break;
                                }
                                if (stKey < snap.dynSiteTmplCombat.size() && snap.dynSiteTmplCombat[stKey].ready)
                                {
                                    if (!snap.dynSiteTmplCombat[stKey].waveTargetIndices[0].empty())
                                    {
                                        mayBuild = true;
                                        break;
                                    }
                                }
                                else
                                {
                                    mayBuild = true;
                                    break;
                                }
                            }
                            if (!t.ignoresCollision && t.canMoveAndFire && t.movementPoints > 0 &&
                                static_cast<std::size_t>(ti) < fast->groundEnemyStrikersByTmpl.size() &&
                                fast->groundEnemyStrikersByTmpl[static_cast<std::size_t>(ti)] > 0)
                            {
                                mayBuild = true;
                                break;
                            }
                        }
                    }
                    if (mayBuild)
                        activeOpen.push_back(idx);
                }
                openSiteIndices.swap(activeOpen);
            }
            if (!openSiteIndices.empty() && spendableFunds > 0)
            {
                if (fast != nullptr && fast->anyCombatTransportTemplate)
                {
                    const auto siteBuildsCombatTransport = [&](int si) -> bool {
                        for (const int ti : input.sites[static_cast<std::size_t>(si)].buildableTemplateIndices)
                        {
                            if (ti >= 0 && static_cast<std::size_t>(ti) < fast->tmplCarriesCombat.size() &&
                                fast->tmplCarriesCombat[static_cast<std::size_t>(ti)] != 0)
                            {
                                return true;
                            }
                        }
                        return false;
                    };
                    std::ranges::sort(openSiteIndices, [&](int a, int b) {
                        return std::tuple{!siteBuildsCombatTransport(a), mdl.siteMinArrival(a),
                                          mdl.siteBuildsOnlyAir(a), a} <
                            std::tuple{!siteBuildsCombatTransport(b), mdl.siteMinArrival(b),
                                       mdl.siteBuildsOnlyAir(b), b};
                    });
                }
                else
                {
                    std::ranges::sort(openSiteIndices, [&](int a, int b) {
                        return std::tuple{mdl.siteMinArrival(a), mdl.siteBuildsOnlyAir(a), a} <
                            std::tuple{mdl.siteMinArrival(b), mdl.siteBuildsOnlyAir(b), b};
                    });
                }
            }
            return openSiteIndices;
        }

    bool UnifiedProductionInternalAccess::tryLookupCachedExactPlan(
        const UnifiedProductionModel & m, std::span<const TilePoint> openFriendlySites,
        MilliFunds spendableFunds, std::int64_t * liveWorkLeft, ProductionPlan & outPlan)
    {
        if (!m.valid() || m.m_fast == nullptr || m.m_input.templates.empty() || m.m_input.horizonTurns <= 1 ||
            openFriendlySites.empty() || spendableFunds <= 0)
        {
            return false;
        }
        bool missingBudget = false;
        const std::int64_t effWorkBudget = resolveCallerProdWorkBudget(m.m_input, liveWorkLeft, 0, missingBudget);
        if (missingBudget || effWorkBudget <= 0)
            return false;
        const std::vector<int> openSiteIndices = collectSortedActiveOpenSites(m, openFriendlySites, spendableFunds);
        if (openSiteIndices.empty())
            return false;
        const std::vector<std::int32_t> baseClaimed = m.buildClaimedTurns({});
        const ExactSubsetPlanKey key = makeExactPlanKey(spendableFunds, true, openSiteIndices, baseClaimed);
        std::shared_lock<std::shared_mutex> readLock;
        if (m.m_marginalCacheMutex)
            readLock = std::shared_lock<std::shared_mutex>(*m.m_marginalCacheMutex);
        if (tryFindCachedExactOrSupersetPlan(*m.m_fast, key, openSiteIndices, outPlan) ||
            (m.m_fast->masterExactPlanReadCache != nullptr &&
             tryFindCachedExactOrSupersetPlan(*m.m_fast->masterExactPlanReadCache, key, openSiteIndices, outPlan)))
        {
            outPlan.workUsed = 1;
            deductCachedProdLookupWork(m.m_input, liveWorkLeft);
            return true;
        }
        return false;
    }

    bool UnifiedProductionInternalAccess::tryLookupCachedMarginalOpenSites(
        const UnifiedProductionModel & m, std::span<const TilePoint> openFriendlySites,
        MilliFunds spendableFunds, std::span<const std::int32_t> claimedTurnOverride,
        std::int64_t * liveWorkLeft, bool * budgetExhausted, MilliFunds & outMarginal)
    {
        if (!m.valid() || m.m_fast == nullptr || m.m_input.templates.empty() || m.m_input.horizonTurns <= 1 ||
            openFriendlySites.empty() || spendableFunds <= 0)
        {
            return false;
        }
        bool missingBudget = false;
        const std::int64_t effWorkBudget = resolveCallerProdWorkBudget(m.m_input, liveWorkLeft, 0, missingBudget);
        if (missingBudget)
        {
            if (budgetExhausted != nullptr)
                *budgetExhausted = true;
            outMarginal = 0;
            return true;
        }
        if (effWorkBudget <= 0)
            return false;
        const std::vector<int> openSiteIndices = collectSortedActiveOpenSites(m, openFriendlySites, spendableFunds);
        if (openSiteIndices.empty())
            return false;
        const std::vector<std::int32_t> baseClaimed = m.buildClaimedTurns(claimedTurnOverride);
        const bool projectClaimsFlag = claimedTurnOverride.empty();
        const ExactSubsetPlanKey key =
            makeExactPlanKey(spendableFunds, projectClaimsFlag, openSiteIndices, baseClaimed);
        std::shared_lock<std::shared_mutex> readLock;
        if (m.m_marginalCacheMutex)
            readLock = std::shared_lock<std::shared_mutex>(*m.m_marginalCacheMutex);
        ProductionPlan hitPlan;
        if (tryFindCachedExactOrSupersetPlan(*m.m_fast, key, openSiteIndices, hitPlan) ||
            (m.m_fast->masterExactPlanReadCache != nullptr &&
             tryFindCachedExactOrSupersetPlan(*m.m_fast->masterExactPlanReadCache, key, openSiteIndices, hitPlan)))
        {
            deductCachedProdLookupWork(m.m_input, liveWorkLeft);
            if (budgetExhausted != nullptr)
                *budgetExhausted = hitPlan.budgetExhausted;
            outMarginal = std::max<MilliFunds>(0, hitPlan.totalValue - hitPlan.saveOnlyValue);
            return true;
        }
        if (!m.m_input.disableSearchBounds &&
            (tryFindCachedCertifiedLeaveOneOutMarginal(
                 *m.m_fast, spendableFunds, projectClaimsFlag, openSiteIndices, baseClaimed, outMarginal) ||
             (m.m_fast->masterExactPlanReadCache != nullptr &&
              tryFindCachedCertifiedLeaveOneOutMarginal(
                  *m.m_fast->masterExactPlanReadCache, spendableFunds, projectClaimsFlag,
                  openSiteIndices, baseClaimed, outMarginal))))
        {
            deductCachedProdLookupWork(m.m_input, liveWorkLeft);
            if (budgetExhausted != nullptr)
                *budgetExhausted = false;
            return true;
        }
        return false;
    }

    bool UnifiedProductionInternalAccess::tryLookupCertifiedLeaveOneOut(
        const UnifiedProductionModel & m, std::span<const TilePoint> fullOpenSites,
        TilePoint excludedTile, MilliFunds spendableFunds, MilliFunds & outVal)
    {
        if (!m.valid() || m.m_fast == nullptr || m.m_input.disableSearchBounds || spendableFunds <= 0)
            return false;
        const int excludedIdx = m.findSiteIndex(excludedTile, OwnerSign::Ours);
        if (excludedIdx < 0)
            return false;
        const std::vector<int> openSiteIndices = collectSortedActiveOpenSites(m, fullOpenSites, spendableFunds);
        if (openSiteIndices.empty())
            return false;
        const std::vector<std::int32_t> baseClaimed = m.buildClaimedTurns({});
        const ExactSubsetPlanKey key = makeExactPlanKey(spendableFunds, true, openSiteIndices, baseClaimed);
        const auto probeCache = [&](const FastCache & cache) -> bool {
            const auto it = cache.exactSubsetPlanCache.find(key);
            if (it == cache.exactSubsetPlanCache.end() || !it->second.ready || it->second.plan.budgetExhausted)
                return false;
            for (const auto & lo : it->second.leaveOneOut)
            {
                if (lo.siteIdx == excludedIdx && lo.bestWithout >= lo.maxPrunedUb)
                {
                    outVal = lo.bestWithout;
                    return true;
                }
            }
            return false;
        };
        std::shared_lock<std::shared_mutex> readLock;
        if (m.m_marginalCacheMutex)
            readLock = std::shared_lock<std::shared_mutex>(*m.m_marginalCacheMutex);
        if (probeCache(*m.m_fast))
            return true;
        return m.m_fast->masterExactPlanReadCache != nullptr && probeCache(*m.m_fast->masterExactPlanReadCache);
    }

    ProductionPlan UnifiedProductionModel::planBuilds(std::span<const TilePoint> openFriendlySites,
                          MilliFunds spendableFunds,
                          std::span<const std::int32_t> claimedTurnOverride,
                          std::int64_t * liveWorkLeft) const
    {
        ProductionPlan result;
        result.remainingFunds = std::max<MilliFunds>(0, spendableFunds);
        if (!valid() || m_input.templates.empty() || m_input.horizonTurns <= 1)
            return result;

        bool missingBudget = false;
        const std::int64_t effWorkBudget =
            resolveCallerProdWorkBudget(m_input, liveWorkLeft, 0, missingBudget);
        if (missingBudget)
        {
            result.budgetExhausted = true;
            result.exactSinglePassMinBudget = std::numeric_limits<std::int64_t>::max();
            return result;
        }
        const auto deductEffWork = [&](std::int64_t used) {
            if (used <= 0)
                return;
            if (liveWorkLeft != nullptr)
                *liveWorkLeft = std::max<std::int64_t>(0, *liveWorkLeft - used);
            else if (m_input.workLeft != nullptr && !detail::threadLocalInUnifiedPool())
                *m_input.workLeft = std::max<std::int64_t>(0, *m_input.workLeft - used);
        };

        std::vector<int> openSiteIndices =
            Access::collectSortedActiveOpenSites(*this, openFriendlySites, spendableFunds);

        const bool canCacheExact = m_fast != nullptr;
        const std::vector<std::int32_t> baseClaimed = buildClaimedTurns(claimedTurnOverride);
        const bool projectClaimsFlag = claimedTurnOverride.empty();
        if (!openSiteIndices.empty() && spendableFunds > 0)
        {
            if (canCacheExact && m_marginalCacheMutex && effWorkBudget > 0)
            {
                const ExactSubsetPlanKey key =
                    makeExactPlanKey(spendableFunds, projectClaimsFlag, openSiteIndices, baseClaimed);
                std::shared_lock<std::shared_mutex> readLock(*m_marginalCacheMutex);
                ProductionPlan hitPlan;
                if (tryFindCachedExactOrSupersetPlan(*m_fast, key, openSiteIndices, hitPlan))
                {
                    hitPlan.workUsed = 1;
                    hitPlan.exactSinglePassMinBudget = 1;
                    deductEffWork(1);
                    return hitPlan;
                }
            }
        }

        if (m_fast && !m_fast->isParallelWorker && detail::threadLocalInUnifiedPool())
        {
            // Hold shared_lock across worker.planBuilds so read-only master cache lookups cannot race a unique_lock writer.
            std::shared_lock<std::shared_mutex> readLock;
            if (m_marginalCacheMutex)
                readLock = std::shared_lock<std::shared_mutex>(*m_marginalCacheMutex);
            UnifiedProductionModel worker = cloneForParallelWorker();
            Access::bindWorkerMasterReadCaches(worker, *this);
            if (effWorkBudget < UNBOUNDED_PROD_WORK_BUDGET)
            {
                worker.m_input.planWorkBudget = worker.m_input.planWorkBudget > 0
                    ? std::min(worker.m_input.planWorkBudget, effWorkBudget)
                    : effWorkBudget;
            }
            return worker.planBuilds(openFriendlySites, spendableFunds, claimedTurnOverride, liveWorkLeft);
        }

        std::unique_lock<std::shared_mutex> cacheLock;
        if (m_marginalCacheMutex)
            cacheLock = std::unique_lock<std::shared_mutex>(*m_marginalCacheMutex);
        const bool profOn = m_fast && m_fast->prof.enabled;
        if (profOn)
            ++m_fast->prof.planCalls;
        FastCache::ScopedTimer planTimer(profOn, m_fast ? &m_fast->prof.planNs : nullptr);

        std::vector<int> allOwnSiteIndices;
        for (int i = 0; i < static_cast<int>(m_input.sites.size()); ++i)
        {
            if (m_input.sites[static_cast<std::size_t>(i)].owner == OwnerSign::Ours)
                allOwnSiteIndices.push_back(i);
        }

        if (!openSiteIndices.empty() && spendableFunds > 0 && canCacheExact && effWorkBudget > 0)
        {
            const ExactSubsetPlanKey key =
                makeExactPlanKey(spendableFunds, projectClaimsFlag, openSiteIndices, baseClaimed);
            ProductionPlan hitPlan;
            const bool localHit = tryFindCachedExactOrSupersetPlan(*m_fast, key, openSiteIndices, hitPlan);
            const bool masterHit = !localHit && m_fast->masterExactPlanReadCache != nullptr &&
                tryFindCachedExactOrSupersetPlan(*m_fast->masterExactPlanReadCache, key, openSiteIndices, hitPlan);
            if (localHit || masterHit)
            {
                if (profOn)
                    ++m_fast->prof.submaskHits;
                hitPlan.workUsed = 1;
                hitPlan.exactSinglePassMinBudget = 1;
                deductEffWork(1);
                return hitPlan;
            }
        }

        const std::vector<double> baseCoverage = buildInitialCoverage();
        const GreedyTurnOutcome saveBaseState = initialProductionState(spendableFunds, baseCoverage, baseClaimed);
        bool saveExhausted = false;
        const MilliFunds saveOnlyTomorrow = (m_input.horizonTurns <= 2)
            ? 0
            : evaluateTomorrowBest(
                  allOwnSiteIndices,
                  std::max<MilliFunds>(0, spendableFunds + scheduledIncomeForWave(1, baseClaimed) - m_input.nextTurnRepairBill),
                  searchStateFromOutcome(saveBaseState), 1, projectClaimsFlag, effWorkBudget,
                  &saveExhausted, &result.workUsed);
        result.saveOnlyValue = saveOnlyTomorrow;
        result.tomorrowUtility = saveOnlyTomorrow;
        result.totalValue = saveOnlyTomorrow;
        result.choseSave = true;
        result.budgetExhausted = saveExhausted;

        if (openSiteIndices.empty() || spendableFunds <= 0)
        {
            result.exactSinglePassMinBudget = saveExhausted
                ? std::numeric_limits<std::int64_t>::max()
                : (result.workUsed + 1);
            deductEffWork(result.workUsed);
            return result;
        }

        searchExactToday(openSiteIndices, allOwnSiteIndices, spendableFunds, baseCoverage, baseClaimed,
                         result, projectClaimsFlag, canCacheExact, effWorkBudget);
        result.choseSave = result.orders.empty() && result.saveOnlyValue > 0;
        deductEffWork(result.workUsed);
        if (result.budgetExhausted)
        {
            qWarning("UnifiedProductionModel::planBuilds exhausted work budget (openSites=%zu, spendable=%lld, workUsed=%lld)",
                     openSiteIndices.size(), static_cast<long long>(spendableFunds),
                     static_cast<long long>(result.workUsed));
        }
        return result;
    }

    bool UnifiedProductionModel::carryPurchasesForward(
        ProductionModelInput & next, const ProductionPlan & plan, bool advanceWaveHorizon, std::int64_t * liveWorkLeft) const
    {
        std::unique_lock<std::shared_mutex> cacheLock;
        if (m_marginalCacheMutex)
            cacheLock = std::unique_lock<std::shared_mutex>(*m_marginalCacheMutex);
        std::int64_t replayWork = 0;
        const ProductionFerryWork work{replayWork, liveWorkLeft != nullptr ? std::max<std::int64_t>(0, *liveWorkLeft) : 0};
        const auto chargeReplay = qScopeGuard([&] {
            if (liveWorkLeft != nullptr)
                *liveWorkLeft -= replayWork;
        });
        if (plan.spentFunds < 0 || plan.remainingFunds < 0 ||
            plan.spentFunds > std::numeric_limits<MilliFunds>::max() - plan.remainingFunds)
            return false;
        auto state = initialProductionState(plan.remainingFunds + plan.spentFunds, buildInitialCoverage(), buildClaimedTurns({}));
        std::vector<MilliFunds> survivingCapital;
        survivingCapital.reserve(plan.orders.size());
        std::vector<std::uint8_t> usedSites(m_input.sites.size(), 0);
        for (const auto & order : plan.orders)
        {
            const int site = findSiteIndex(order.tile, OwnerSign::Ours);
            if (site < 0 || usedSites[site] || order.cost <= 0 || order.cost > state.remainingFunds)
                return false;
            const auto & menu = m_input.sites[site].buildableTemplateIndices;
            if (order.templateIndex < 0 || static_cast<std::size_t>(order.templateIndex) >= m_input.templates.size() ||
                std::ranges::find(menu, order.templateIndex) == menu.end())
                return false;
            if (order.unitId != m_input.templates[order.templateIndex].unitId ||
                (liveWorkLeft != nullptr && !work.charge()))
                return false;
            const auto sc = quotePurchase(site, order.templateIndex, 0, state, true,
                order.ferryBoarding ? &*order.ferryBoarding : nullptr,
                liveWorkLeft != nullptr ? &work : nullptr, order.ferryBoarding.has_value());
            if (work.exhausted || sc.cost != order.cost || sc.ferryBoarding != order.ferryBoarding)
                return false;
            advancePurchase(state, sc, site);
            usedSites[site] = 1;
            survivingCapital.push_back(sc.survivingCapital);
        }
        if (state.remainingFunds != plan.remainingFunds)
            return false;

        const bool hadLiveCombatUnits = !next.friendlyCombatUnits.empty();
        for (std::size_t i = 0; i < plan.orders.size(); ++i)
        {
            const auto & order = plan.orders[i];
            const auto & boughtTmpl = m_input.templates[order.templateIndex];
            const auto capital = survivingCapital[i];
            if (boughtTmpl.hasWeapons)
            {
                next.totalFriendlyCombatCapital += capital;
                if (hadLiveCombatUnits && capital > 0 && !boughtTmpl.ignoresCollision)
                {
                    next.friendlyCombatUnits.push_back(ProductionFriendlyCombatUnit{
                        .tile = order.tile,
                        .gridId = boughtTmpl.gridId,
                        .movementPoints = boughtTmpl.movementPoints,
                        .minRange = std::max<std::int32_t>(1, boughtTmpl.minRange),
                        .maxRange = std::max<std::int32_t>(1, boughtTmpl.maxRange),
                        .canMoveAndFire = boughtTmpl.canMoveAndFire,
                        .canCapture = boughtTmpl.canCapture,
                        .bypassesGroundDefense = boughtTmpl.bypassesGroundDefense,
                        .ignoresCollision = boughtTmpl.ignoresCollision,
                        .unitType = boughtTmpl.unitType,
                        .liveCapital = capital,
                        .replacementCost = boughtTmpl.cost,
                        .templateIndex = static_cast<int>(order.templateIndex),
                    });
                }
                if (!boughtTmpl.canMoveAndFire && boughtTmpl.maxRange > 1 &&
                    !ProdInternal::isNavalUnitType(boughtTmpl.unitType))
                {
                    next.friendlyIndirectCapital += capital;
                }
            }
        }
        next.friendlyDirectCapital = state.directCapital;
        next.friendlyDirectVehicleCount = state.directVehicles;
        next.friendlyCombatUnitCount = state.combatCount;
        next.friendlyScreenBodies = state.screens.additionalBodies;
        next.friendlyVehicleScreens = state.screens.assignedVehicles;
        next.friendlyIndirectCount = state.indirectCount;
        next.friendlyCapperCount = state.capperCount;
        next.friendlyNavalDirectCapital = state.naval.directCapital;
        next.friendlyNavalDirectCount = state.naval.directCount;
        next.friendlyNavalIndirectCount = state.naval.indirectCount;
        next.friendlyStealthCapital = state.naval.stealthCapital;
        for (std::size_t i = 0; i < state.coverage.size() && i < next.enemies.size(); ++i)
        {
            next.enemies[i].initialFriendlyCoverage = state.coverage[i];
            if (i < state.threatStopTurns.size())
                next.enemies[i].initialThreatStopTurn = state.threatStopTurns[i];
            next.enemies[i].initialCoveredRelief.clear();
        }
        for (const auto & band : state.coveredRelief)
            if (band.enemyIdx < next.enemies.size())
                next.enemies[band.enemyIdx].initialCoveredRelief.push_back(band);
        const std::int32_t prevH = std::max<std::int32_t>(1, m_input.horizonTurns);
        if (advanceWaveHorizon)
            next.horizonTurns = std::max<std::int32_t>(1, std::min<std::int32_t>(next.horizonTurns, prevH - 1));
        for (std::size_t i = 0; i < state.claims.size() && i < next.properties.size(); ++i)
        {
            if (!advanceWaveHorizon)
            {
                next.properties[i].claimedTurn = state.claims[i];
                continue;
            }
            const std::int32_t cT = state.claims[i];
            if (cT > 0 && cT <= 1)
            {
                if (next.properties[i].owner != OwnerSign::Ours && next.properties[i].income > 0)
                    next.nextTurnIncome += next.properties[i].income;
                next.properties[i].owner = OwnerSign::Ours;
                next.properties[i].claimedTurn = 0;
            }
            else if (cT >= prevH)
            {
                next.properties[i].claimedTurn = next.horizonTurns;
            }
            else
            {
                next.properties[i].claimedTurn = std::max<std::int32_t>(0, cT - 1);
            }
            const std::int32_t eT = next.properties[i].enemyCapperTurn;
            if (eT > 0 && eT <= 1)
            {
                if (next.properties[i].owner == OwnerSign::Ours && next.properties[i].income > 0)
                    next.nextTurnIncome = std::max<MilliFunds>(0, next.nextTurnIncome - next.properties[i].income);
                next.properties[i].owner = OwnerSign::Enemy;
                next.properties[i].enemyCapperTurn = 0;
            }
            else if (eT >= UNIFIED_PROD_UNREACHABLE_TURNS || eT >= prevH)
            {
                next.properties[i].enemyCapperTurn = UNIFIED_PROD_UNREACHABLE_TURNS;
            }
            else
            {
                next.properties[i].enemyCapperTurn = std::max<std::int32_t>(0, eT - 1);
            }
        }
        if (advanceWaveHorizon)
        {
            for (auto & e : next.enemies)
            {
                if (e.spawnDelayTurns > 0)
                    --e.spawnDelayTurns;
                e.initialThreatStopTurn = (e.initialThreatStopTurn >= prevH)
                    ? next.horizonTurns
                    : std::max<std::int32_t>(1, e.initialThreatStopTurn - 1);
                for (auto & band : e.initialCoveredRelief)
                    band.stopTurn = band.stopTurn >= prevH ? next.horizonTurns
                                                           : std::max<std::int32_t>(1, band.stopTurn - 1);
            }
            if (next.futureCombatCapByTurn.size() > 1)
                next.futureCombatCapByTurn.erase(next.futureCombatCapByTurn.begin());
            if (next.enemyFutureCombatCapByTurn.size() > 1)
                next.enemyFutureCombatCapByTurn.erase(next.enemyFutureCombatCapByTurn.begin());
            next.nextTurnRepairBill = next.wave2RepairBill;
            next.wave2RepairBill = 0;
        }
        for (std::size_t passenger = 0; passenger < next.friendlyPassengers.size() &&
             passenger < m_input.friendlyPassengers.size(); ++passenger)
        {
            if (state.supportReservationMask.test(ferryPassengerReservation(m_input, passenger)))
                next.friendlyPassengers[passenger].committedToTransport = true;
        }
        if (!next.fuelEndangeredUnits.empty())
        {
            std::vector<ProductionFuelEndangeredUnit> remaining;
            remaining.reserve(next.fuelEndangeredUnits.size());
            for (std::size_t ui = 0; ui < next.fuelEndangeredUnits.size(); ++ui)
            {
                if (state.supportReservationMask.test(ui))
                    continue;
                auto u = next.fuelEndangeredUnits[ui];
                if (u.crashDay > 1)
                {
                    --u.crashDay;
                    remaining.push_back(u);
                }
            }
            next.fuelEndangeredUnits = std::move(remaining);
        }
        return true;
    }

    MilliFunds UnifiedProductionModel::marginalOpenSitesValue(std::span<const TilePoint> openFriendlySites,
                                  MilliFunds spendableFunds,
                                  std::span<const std::int32_t> claimedTurnOverride,
                                  std::int64_t * liveWorkLeft, bool * budgetExhausted) const
    {
        if (budgetExhausted != nullptr)
            *budgetExhausted = false;
        if (openFriendlySites.empty() || spendableFunds <= 0 || !valid())
            return 0;
        MilliFunds cachedMarginal = 0;
        if (Access::tryLookupCachedMarginalOpenSites(
                *this, openFriendlySites, spendableFunds, claimedTurnOverride,
                liveWorkLeft, budgetExhausted, cachedMarginal))
        {
            return cachedMarginal;
        }
        const ProductionPlan plan = planBuilds(openFriendlySites, spendableFunds, claimedTurnOverride, liveWorkLeft);
        if (budgetExhausted != nullptr)
            *budgetExhausted = plan.budgetExhausted;
        return std::max<MilliFunds>(0, plan.totalValue - plan.saveOnlyValue);
    }

    void UnifiedProductionModel::advancePurchase(GreedyTurnOutcome & state, const CandidateScore & sc,
                                                    int siteIdx, std::int32_t spawnTurn) const
    {
        const bool profOn = m_fast && m_fast->prof.enabled;
        FastCache::ScopedTimer applyTimer(profOn, m_fast ? &m_fast->prof.applyNs : nullptr);
        state.remainingFunds -= sc.cost;
        state.utility += sc.utility;
        if (sc.absorbedE0StrikerMask.any())
            state.absorbedE0StrikerMask.orWith(sc.absorbedE0StrikerMask);
        if (sc.survivingCapital <= 0)
            return;
        const auto & tmpl = m_input.templates[sc.templateIndex];
        MilliFunds claimedCap = 0;
        if ((sc.role == ProductionRole::Combat || sc.role == ProductionRole::Transport ||
             (sc.role == ProductionRole::Capture && sc.usedResidualCombat)) &&
            !sc.effectiveClaimedCoverage().empty())
        {
            applyClaimedCoverage(sc.templateIndex, sc.effectiveClaimedCoverage(), state.coverage,
                                 state.threatStopTurns, state.coveredRelief, sc.coveredReliefShare);
            for (const auto & claim : sc.effectiveClaimedCoverage())
            {
                if (claim.enemyIdx >= m_input.enemies.size() || claim.frac <= 0.0)
                    continue;
                const auto & enemy = m_input.enemies[claim.enemyIdx];
                const double liveCap = (static_cast<double>(enemy.replacementCost) * enemy.hp) / UNIFIED_PROD_FULL_HP;
                if (liveCap > 0.0)
                    claimedCap += static_cast<MilliFunds>(std::llround(claim.frac * liveCap));
            }
        }
        const auto * snapPtr = m_fast ? &m_fast->snap() : nullptr;
        // Only credit unclaimed surviving capital to frontBoughtCap so coverage and frontBoughtCap never double-count.
        if (tmpl.hasWeapons && snapPtr != nullptr && siteIdx >= 0 &&
            static_cast<std::size_t>(siteIdx) < snapPtr->siteFrontComp.size())
        {
            const int comp = snapPtr->siteFrontComp[static_cast<std::size_t>(siteIdx)];
            if (comp >= 0)
            {
                const MilliFunds unclaimedCap = std::max<MilliFunds>(0, sc.survivingCapital - claimedCap);
                if (unclaimedCap > 0)
                {
                    const std::size_t uComp = static_cast<std::size_t>(comp);
                    if (uComp >= state.frontBoughtCap.size())
                        state.frontBoughtCap.resize(uComp + 1, 0);
                    state.frontBoughtCap[uComp] += unclaimedCap;
                }
            }
        }
        const auto picked = sc.supportReservationMask.view();
        auto combatSeats = sc.role == ProductionRole::Transport ? std::popcount(picked.lo) : 0;
        if (sc.role == ProductionRole::Transport)
            for (const auto word : picked.hi)
                combatSeats += std::popcount(word);
        const auto freeSeats = std::max(0, tmpl.loadingPlace - combatSeats - sc.transportCapperSeats);
        if ((sc.role == ProductionRole::Transport || sc.role == ProductionRole::None) && m_fast &&
            static_cast<std::size_t>(sc.templateIndex) < m_fast->tmplCarriesCombat.size() &&
            m_fast->tmplCarriesCombat[static_cast<std::size_t>(sc.templateIndex)] != 0)
        {
            const auto freeCombatSlots = freeSeats;
            if (freeCombatSlots > 0)
            {
                state.combatTransportSlots += freeCombatSlots;
                state.boughtCombatTransportSlots += freeCombatSlots;
                if (siteIdx >= 0)
                    state.boughtCombatTrSiteMask.set(static_cast<std::size_t>(siteIdx));
            }
        }
        else if (sc.role == ProductionRole::Combat && sc.usedCombatTransport && state.combatTransportSlots > 0)
        {
            --state.combatTransportSlots;
            if (sc.usedBoughtCombatTransport && state.boughtCombatTransportSlots > 0)
                --state.boughtCombatTransportSlots;
        }
        if (sc.role == ProductionRole::Capture)
        {
            if (sc.usedCapperFerrySeat >= 0)
                state.capperFerrySeatState.set(static_cast<std::size_t>(sc.usedCapperFerrySeat));
            if (sc.ferryBoarding)
                state.ferryBoardings.push_back(*sc.ferryBoarding);
        }
        if ((sc.role == ProductionRole::Transport || sc.role == ProductionRole::None) &&
            tmpl.isTransporter && tmpl.loadingPlace > 0 && snapPtr != nullptr && siteIdx >= 0)
        {
            const std::size_t trKey =
                static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(sc.templateIndex);
            if (trKey < snapPtr->transportBySiteTmpl.size())
            {
                const auto & route = snapPtr->transportBySiteTmpl[trKey];
                if (route.boughtCapperSourceBit >= 0)
                {
                    const auto sourceBit = static_cast<std::size_t>(route.boughtCapperSourceBit);
                    state.capperFerrySeatState.set(sourceBit);
                    for (int seat = freeSeats; seat < route.boughtCapperSeatCount; ++seat)
                        state.capperFerrySeatState.set(sourceBit + 1 + static_cast<std::size_t>(seat));
                    state.boughtCapperTransportSlots += std::min(freeSeats, route.boughtCapperSeatCount);
                }
                else if (spawnTurn > 0 && !route.capperLegs.empty())
                {
                    state.boughtCapperTransportSlots += freeSeats;
                }
                if (!route.capperLegs.empty() || route.boughtCapperSourceBit >= 0)
                    state.boughtTotalCapperTransportSlots += std::max(0, tmpl.loadingPlace - combatSeats);
            }
        }
        if (sc.role == ProductionRole::Resupply || sc.role == ProductionRole::Transport)
            state.supportReservationMask.orWith(sc.supportReservationMask);
        const bool isNavalTmpl = ProdInternal::isNavalUnitType(tmpl.unitType);
        const bool isDirectVehicle =
            tmpl.hasWeapons && tmpl.canMoveAndFire && !tmpl.canCapture &&
            ProdInternal::isGroundDomainUnit(tmpl.unitType, tmpl.bypassesGroundDefense);
        const bool isAnyBlockingMobileBody =
            !tmpl.ignoresCollision && tmpl.canMoveAndFire && tmpl.movementPoints > 0;
        if (sc.role == ProductionRole::Screen)
        {
            if (isDirectVehicle)
                ++state.screens.assignedVehicles;
            else if (isAnyBlockingMobileBody)
                ++state.screens.additionalBodies;
        }
        else if (sc.role == ProductionRole::Combat && isAnyBlockingMobileBody && !isDirectVehicle)
        {
            ++state.screens.additionalBodies;
        }
        else if (sc.role == ProductionRole::Capture && sc.usedResidualScreen && isAnyBlockingMobileBody && !isDirectVehicle)
        {
            ++state.screens.additionalBodies;
        }
        if (tmpl.canCapture)
            ++state.capperCount;
        if (tmpl.hasWeapons)
        {
            if (siteIdx >= 0 && m_fast &&
                static_cast<std::size_t>(sc.templateIndex) < m_fast->tmplCanDeterEnemySite.size() &&
                m_fast->tmplCanDeterEnemySite[static_cast<std::size_t>(sc.templateIndex)] != 0)
            {
                const BoughtDeterrentUnit entry{siteIdx, sc.templateIndex, spawnTurn, sc.survivingCapital};
                const auto pos = std::ranges::lower_bound(
                    state.boughtDeterrents, entry, [](const BoughtDeterrentUnit & a, const BoughtDeterrentUnit & b) {
                        return std::tie(a.siteIdx, a.tmplIdx, a.spawnTurn, a.survivingCapital) <
                            std::tie(b.siteIdx, b.tmplIdx, b.spawnTurn, b.survivingCapital);
                    });
                state.boughtDeterrents.insert(pos, entry);
            }
            ++state.combatCount;
            if (tmpl.isStealthCapable)
                state.naval.stealthCapital += sc.survivingCapital;
            if (isNavalTmpl)
            {
                if (tmpl.canMoveAndFire && !tmpl.canCapture)
                {
                    state.naval.directCapital += sc.survivingCapital;
                    ++state.naval.directCount;
                }
                else if (!tmpl.canMoveAndFire && tmpl.maxRange > 1)
                {
                    ++state.naval.indirectCount;
                }
            }
            else if (isDirectVehicle)
            {
                state.directCapital += sc.survivingCapital;
                ++state.directVehicles;
            }
            else if (!tmpl.canMoveAndFire && tmpl.maxRange > 1)
            {
                ++state.indirectCount;
            }
        }
    }

    UnifiedProductionModel::CandidateScore UnifiedProductionModel::quotePurchase(
        int site, int ti, int wave, GreedyTurnOutcome & state, bool commit,
        const ProductionFerryBoarding * requiredBoarding, const ProductionFerryWork * ferryWork, bool allowPaidFerry,
        std::optional<MilliFunds> enumeratedCaptureGain) const
    {
        auto evalState = searchStateFromOutcome(state, site, ferryWork);
        evalState.allowPaidFerry = allowPaidFerry;
        return scoreSiteTemplate(site, ti, wave, evalState, commit ? &state.claims : nullptr, requiredBoarding,
            enumeratedCaptureGain);
    }

    UnifiedProductionModel::CandidateScore UnifiedProductionModel::quotePurchaseReadOnly(
        int site, int ti, int wave, const GreedyTurnOutcome & state, const ProductionFerryWork * ferryWork) const
    {
        return scoreSiteTemplate(site, ti, wave, searchStateFromOutcome(state, site, ferryWork), nullptr);
    }

    UnifiedProductionModel::GreedyTurnOutcome UnifiedProductionModel::evaluateSingleTurnGreedy(
        std::span<const int> siteIndices, MilliFunds budget,
        std::int32_t spawnTurn, const ProductionSearchState & initState,
        bool trySeeds, bool projectActiveClaims, bool exactIfSmall, bool allowCarryTail,
        std::int64_t workBudgetOverride, bool * budgetExhaustedOut,
        std::int64_t * workUsedOut) const
    {
        const bool profOn = m_fast && m_fast->prof.enabled;
        if (profOn)
            ++m_fast->prof.greedyCalls;
        FastCache::ScopedTimer greedyTimer(profOn, m_fast ? &m_fast->prof.greedyNs : nullptr);
        const std::size_t enemyCount = m_input.enemies.size();
        std::vector<std::int32_t> threatStopTurns(initState.threatStopTurns.begin(), initState.threatStopTurns.end());
        if (threatStopTurns.size() != enemyCount)
            threatStopTurns.assign(enemyCount, m_input.horizonTurns);
        const NavalState initNaval = initState.navalState != nullptr ? *initState.navalState : initialNavalState();
        const DynamicBitMask emptyBitMask;
        const DynamicBitMask initSeatsRaw = initState.capperFerrySeatState ? *initState.capperFerrySeatState : emptyBitMask;
        const DynamicBitMask initSeatsWave = (spawnTurn > 0 && m_fast && m_fast->snap().transportTablesReady)
            ? keepLiveFerrySeats(initSeatsRaw, m_fast->snap().totalWaitingLiveTransportSlots)
            : initSeatsRaw;
        GreedyTurnOutcome emptyOut{
            0, std::max<MilliFunds>(0, budget),
            std::vector<double>(initState.coverage.begin(), initState.coverage.end()),
            std::vector<std::int32_t>(initState.claimedTurns.begin(), initState.claimedTurns.end()),
            initState.directCapital, initState.directVehicles, initState.combatCount,
            initState.screens, initState.indirectCount, initState.capperCount,
            std::move(threatStopTurns), initNaval, initState.combatTransportSlots,
            initState.supportReservationMask ? *initState.supportReservationMask : emptyBitMask,
            {}, spawnTurn > 0 ? 0 : initState.boughtCapperTransportSlots,
            initState.absorbedE0StrikerMask ? *initState.absorbedE0StrikerMask : emptyBitMask,
            initState.boughtTotalCapperTransportSlots, initState.boughtCombatTransportSlots,
            initState.boughtCombatTrSiteMask ? *initState.boughtCombatTrSiteMask : emptyBitMask,
            initSeatsWave,
            {initState.coveredRelief.begin(), initState.coveredRelief.end()},
            spawnTurn > 0 ? std::vector<ProductionFerryBoarding>{}
                          : std::vector<ProductionFerryBoarding>{initState.ferryBoardings.begin(), initState.ferryBoardings.end()},
            spawnTurn > 0 ? std::vector<BoughtDeterrentUnit>{}
                          : std::vector<BoughtDeterrentUnit>{initState.boughtDeterrents.begin(), initState.boughtDeterrents.end()}};
        if (siteIndices.empty() || budget <= 0)
            return emptyOut;

        const std::size_t nSites = siteIndices.size();
        const std::size_t nTmpls = m_input.templates.size();
        const bool useIncremental = m_fast != nullptr;
        std::vector<std::vector<CandidateScore>> initScores(nSites);
        std::vector<std::vector<CachedTemplateScore>> initSlots(nSites);
        std::int64_t scoredAffordableTemplates = 0;
        for (std::size_t s = 0; s < nSites; ++s)
        {
            const int siteIdx = siteIndices[s];
            const auto & buildables = m_input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices;
            if (useIncremental)
                initSlots[s].resize(buildables.size());
            if (m_fast && static_cast<std::size_t>(siteIdx) < m_fast->siteMinBuildableCost.size() &&
                budget < m_fast->siteMinBuildableCost[static_cast<std::size_t>(siteIdx)])
            {
                continue;
            }
            initScores[s].reserve(buildables.size());
            for (std::size_t bi = 0; bi < buildables.size(); ++bi)
            {
                const int ti = buildables[bi];
                if (ti < 0 || static_cast<std::size_t>(ti) >= nTmpls)
                    continue;
                if (templateCostFor(siteIdx, ti, spawnTurn) > budget)
                    continue;
                ++scoredAffordableTemplates;
                const CandidateScore sc = useIncremental
                    ? scoreSiteTemplateIncremental(siteIdx, ti, spawnTurn, emptyOut, initSlots[s][bi])
                    : scoreSiteTemplate(siteIdx, ti, spawnTurn, searchStateFromOutcome(emptyOut, siteIdx), nullptr);
                if (sc.utility > 0)
                    initScores[s].push_back(sc);
            }
        }

        const bool useCarryTail = allowCarryTail && (trySeeds || spawnTurn >= 1) &&
            spawnTurn + 1 < m_input.horizonTurns - 1;
        const bool useGreedyMemo = trySeeds && m_fast != nullptr && !useCarryTail;
        if (useGreedyMemo)
        {
            m_fast->greedyMemo.clear();
            m_fast->greedyMemoSiteArena.clear();
            m_fast->greedyMemoCovArena.clear();
            m_fast->greedyMemoClaimsArena.clear();
            m_fast->greedyMemoStopArena.clear();
            m_fast->greedyMemoFrontCapArena.clear();
        }
        const std::size_t waveBkt = static_cast<std::size_t>(
            std::clamp<std::int32_t>(spawnTurn, 0, static_cast<std::int32_t>(PROD_WAVE_BUCKETS - 1)));
        const bool hasFrontOvermatch = m_fast && m_fast->snap().frontHasOvermatchMask.any();

        std::vector<std::uint8_t> used(nSites, 0);
        std::vector<std::vector<CachedTemplateScore>> curSlots;
        if (useIncremental)
            curSlots.resize(nSites);
        GreedyTurnOutcome best;
        MilliFunds bestScore = -1;
        bool missingGreedyBudget = false;
        std::int64_t workRemaining =
            resolveCallerProdWorkBudget(m_input, nullptr, workBudgetOverride, missingGreedyBudget);
        if (missingGreedyBudget)
        {
            if (budgetExhaustedOut != nullptr)
                *budgetExhaustedOut = true;
            return emptyOut;
        }
        const std::int64_t initialWork = workRemaining;
        const std::int64_t initEvalCost = elementaryProdEvalCost(m_input);
        const std::int64_t initScanWork =
            static_cast<std::int64_t>(nSites) + scoredAffordableTemplates * initEvalCost;
        workRemaining = std::max<std::int64_t>(0, workRemaining - initScanWork);
        bool localExhausted = false;
        GreedySearchCtx ctx{
            *this, siteIndices, budget, spawnTurn, projectActiveClaims, useCarryTail,
            useGreedyMemo, useIncremental, profOn,
            GreedyMemoHelperState{*this, siteIndices, spawnTurn, trySeeds, projectActiveClaims,
                                  exactIfSmall, waveBkt, hasFrontOvermatch},
            emptyOut, initScores, initSlots, curSlots, used, best, bestScore, -1,
            m_input.disableSearchBounds, workRemaining, localExhausted};
        const MilliFunds saveWaveScore = scoreGreedyStateValue(ctx, emptyOut);
        ctx.emptyOutScore = saveWaveScore;

        int effFirstSite = -1;
        int effFirstTmpl = -1;
        int topSite = -1;
        int topTmpl = -1;
        GreedyTurnOutcome scratchOut;
        std::vector<int> scratchChoices(nSites, -1);
        std::vector<int> bestChoices(nSites, -1);

        bestScore = runGreedySequence(ctx, -1, -1, false, best, bestChoices, &effFirstSite, &effFirstTmpl);
        ctx.bestScore = bestScore;
        {
            if (saveWaveScore > bestScore ||
                (saveWaveScore == bestScore && emptyOut.remainingFunds >= best.remainingFunds))
            {
                best = emptyOut;
                bestChoices.assign(nSites, -1);
                bestScore = saveWaveScore;
                ctx.bestScore = bestScore;
            }
        }
        int rawPackPickCount = 0;
        const MilliFunds rawScore = runGreedySequence(
            ctx, -1, -1, true, scratchOut, scratchChoices, &topSite, &topTmpl, &rawPackPickCount);
        if (std::tie(rawScore, scratchOut.remainingFunds, scratchOut.utility) >
            std::tie(bestScore, best.remainingFunds, best.utility))
        {
            std::swap(best, scratchOut);
            std::swap(bestChoices, scratchChoices);
            bestScore = rawScore;
            ctx.bestScore = bestScore;
        }
        if (!trySeeds)
        {
            if (exactIfSmall)
                runSingleTurnExactMckp(ctx, best, bestScore);
            if (budgetExhaustedOut != nullptr && localExhausted)
                *budgetExhaustedOut = true;
            if (workUsedOut != nullptr)
                *workUsedOut += std::max<std::int64_t>(0, initialWork - std::max<std::int64_t>(0, workRemaining));
            return best;
        }

        std::vector<std::vector<CandidateScore>> prunedInit(nSites);
        std::vector<int> bestSiteForTmpl(nTmpls, -1);
        std::vector<MilliFunds> bestUtilForTmpl(nTmpls, 0);
        std::vector<MilliFunds> bestCostForTmpl(nTmpls, std::numeric_limits<MilliFunds>::max());
        for (std::size_t s = 0; s < nSites; ++s)
        {
            prunedInit[s] = sortedPositiveCandidates(initScores[s]);
            pruneExactDominatedCandidates(*this, siteIndices[s], prunedInit[s]);
            for (const auto & sc : prunedInit[s])
            {
                const std::size_t uti = static_cast<std::size_t>(sc.templateIndex);
                if (uti < nTmpls &&
                    std::tie(sc.utility, bestCostForTmpl[uti]) > std::tie(bestUtilForTmpl[uti], sc.cost))
                {
                    bestSiteForTmpl[uti] = static_cast<int>(s);
                    bestUtilForTmpl[uti] = sc.utility;
                    bestCostForTmpl[uti] = sc.cost;
                }
            }
        }

        std::vector<int> seedSites;
        seedSites.reserve(nSites);
        if (topSite >= 0)
            seedSites.push_back(topSite);
        for (int s = 0; s < static_cast<int>(nSites); ++s)
        {
            if (s != topSite)
                seedSites.push_back(s);
        }
        for (const int seedS : seedSites)
        {
            std::vector<int> seedTemplates;
            seedTemplates.reserve(prunedInit[static_cast<std::size_t>(seedS)].size() + 2);
            for (const auto & sc : prunedInit[static_cast<std::size_t>(seedS)])
            {
                const std::size_t uti = static_cast<std::size_t>(sc.templateIndex);
                if (seedS == topSite || (uti < nTmpls && bestSiteForTmpl[uti] == seedS))
                    seedTemplates.push_back(sc.templateIndex);
            }
            if (seedS == topSite && topTmpl >= 0 &&
                std::ranges::find(seedTemplates, topTmpl) == seedTemplates.end())
            {
                seedTemplates.push_back(topTmpl);
            }
            if (m_fast && m_fast->snap().transportTablesReady && m_fast->anyTransportTemplate)
            {
                const int sSiteIdx = siteIndices[static_cast<std::size_t>(seedS)];
                const auto & snap = m_fast->snap();
                const bool stagesCombat = m_fast->anyCombatTransportTemplate &&
                    snap.totalLiveIdleCombatTransportCount == 0 && emptyOut.combatTransportSlots == 0;
                for (const int cti : m_input.sites[static_cast<std::size_t>(sSiteIdx)].buildableTemplateIndices)
                {
                    if (cti < 0 || static_cast<std::size_t>(cti) >= nTmpls)
                        continue;
                    const auto & ct = m_input.templates[static_cast<std::size_t>(cti)];
                    const MilliFunds ctCost = templateCostFor(sSiteIdx, cti, spawnTurn);
                    if (!ct.isTransporter || ct.loadingPlace <= 0 || ctCost <= 0 || ctCost > budget)
                        continue;
                    const std::size_t stKey =
                        static_cast<std::size_t>(sSiteIdx) * nTmpls + static_cast<std::size_t>(cti);
                    if (stKey >= snap.transportBySiteTmpl.size())
                        continue;
                    const auto & route = snap.transportBySiteTmpl[stKey];
                    const bool stagesCapper = nSites > 1 && route.boughtCapperSourceBit >= 0;
                    if ((stagesCapper || (stagesCombat && !route.factoryCombatLegs.empty())) &&
                        route.maxInterceptLoss < ctCost && std::ranges::find(seedTemplates, cti) == seedTemplates.end())
                    {
                        seedTemplates.push_back(cti);
                    }
                }
            }
            for (const int ti : seedTemplates)
            {
                if (seedS == effFirstSite && ti == effFirstTmpl)
                    continue;
                if (rawPackPickCount <= 1 && seedS == topSite && ti == topTmpl)
                    continue;
                const MilliFunds altScore = runGreedySequence(ctx, seedS, ti, false, scratchOut, scratchChoices);
                if (std::tie(altScore, scratchOut.remainingFunds, scratchOut.utility) >
                    std::tie(bestScore, best.remainingFunds, best.utility))
                {
                    std::swap(best, scratchOut);
                    std::swap(bestChoices, scratchChoices);
                    bestScore = altScore;
                    ctx.bestScore = bestScore;
                }
            }
        }
        if (nSites >= 2)
        {
            const std::size_t zobStride = nTmpls + 1;
            std::vector<std::uint64_t> zobTable(nSites * zobStride, 0);
            for (std::size_t s = 0; s < nSites; ++s)
            {
                for (std::size_t c = 0; c < zobStride; ++c)
                {
                    zobTable[s * zobStride + c] = splitMix64(
                        static_cast<std::uint64_t>(s + 1) * ZOBRIST_MIX_C1 ^
                        static_cast<std::uint64_t>(c + 1) * ZOBRIST_MIX_C2);
                }
            }
            const auto zobAt = [&](std::size_t s, int ti) noexcept -> std::uint64_t {
                const std::size_t col = (ti >= 0 && static_cast<std::size_t>(ti) < nTmpls)
                    ? static_cast<std::size_t>(ti + 1) : 0;
                return zobTable[s * zobStride + col];
            };
            const auto hashChoices = [&](std::span<const int> ch) noexcept -> std::uint64_t {
                std::uint64_t h = 0;
                for (std::size_t s = 0; s < ch.size(); ++s)
                    h ^= zobAt(s, ch[s]);
                return h;
            };

            std::vector<std::vector<int>> candidatesBySite(nSites);
            for (std::size_t s = 0; s < nSites; ++s)
            {
                candidatesBySite[s].reserve(prunedInit[s].size());
                for (const auto & sc : prunedInit[s])
                    candidatesBySite[s].push_back(sc.templateIndex);
            }
            ZobristTrialSet seenTrial;
            seenTrial.init(nSites);
            seenTrial.insert(hashChoices(bestChoices), bestChoices);
            const auto choiceCost = [&](std::size_t s, int ti) -> MilliFunds {
                return ti < 0 ? 0 : templateCostFor(siteIndices[s], ti, spawnTurn);
            };
            std::vector<GreedyTurnOutcome> basePrefixStates;
            std::vector<int> start;
            std::vector<int> base;
            std::vector<int> trial(nSites, -1);
            std::vector<int> alts;
            bool hitTrialCap = false;
            for (; !hitTrialCap;)
            {
                start = bestChoices;
                bool prefixDirty = true;
                std::uint64_t baseHash = 0;
                std::size_t validPrefixLen = 0;
                for (std::size_t s = 0; s < nSites && !hitTrialCap; ++s)
                {
                    if (prefixDirty)
                    {
                        base = bestChoices;
                        baseHash = hashChoices(base);
                        buildBasePrefixStates(ctx, siteIndices, spawnTurn, emptyOut, base, basePrefixStates, validPrefixLen);
                        prefixDirty = false;
                    }
                    trial = base;
                    const MilliFunds baseRemFunds = best.remainingFunds;
                    const MilliFunds oldC = choiceCost(s, base[s]);
                    const MilliFunds maxSiteB = baseRemFunds + oldC;
                    alts = candidatesBySite[s];
                    alts.push_back(-1);
                    for (const int ti : alts)
                    {
                        if (workRemaining <= 0)
                        {
                            localExhausted = true;
                            hitTrialCap = true;
                            break;
                        }
                        if (ti == base[s])
                            continue;
                        const MilliFunds newC = choiceCost(s, ti);
                        if (newC > maxSiteB)
                            continue;
                        trial[s] = ti;
                        const std::uint64_t h1 = baseHash ^ zobAt(s, base[s]) ^ zobAt(s, ti);
                        if (seenTrial.insert(h1, trial))
                        {
                            --workRemaining;
                            const std::size_t start1 = std::min(s, validPrefixLen);
                            const MilliFunds trScore = replaySingleTurnChoicesFrom(
                                ctx, siteIndices, spawnTurn, basePrefixStates[start1], start1, trial, scratchOut);
                            if (std::tie(trScore, scratchOut.remainingFunds, scratchOut.utility) >
                                std::tie(bestScore, best.remainingFunds, best.utility))
                            {
                                bestScore = trScore;
                                ctx.bestScore = bestScore;
                                best = scratchOut;
                                bestChoices = trial;
                                prefixDirty = true;
                            }
                        }
                        if (newC >= oldC)
                        {
                            trial[s] = base[s];
                            continue;
                        }
                        const MilliFunds remAfter = baseRemFunds + oldC - newC;
                        for (std::size_t o = 0; o < nSites && !hitTrialCap; ++o)
                        {
                            if (o == s)
                                continue;
                            const MilliFunds oOldCost = choiceCost(o, base[o]);
                            const MilliFunds oldOBudget = baseRemFunds + oOldCost;
                            const MilliFunds newOBudget = remAfter + oOldCost;
                            const std::size_t start2 = std::min(std::min(s, o), validPrefixLen);
                            for (const int oti : candidatesBySite[o])
                            {
                                if (workRemaining <= 0)
                                {
                                    localExhausted = true;
                                    hitTrialCap = true;
                                    break;
                                }
                                if (oti == base[o])
                                    continue;
                                const MilliFunds oCost = choiceCost(o, oti);
                                if (oCost <= oldOBudget || oCost > newOBudget)
                                    continue;
                                trial[o] = oti;
                                const std::uint64_t h2 = h1 ^ zobAt(o, base[o]) ^ zobAt(o, oti);
                                if (seenTrial.insert(h2, trial))
                                {
                                    --workRemaining;
                                    const MilliFunds pScore = replaySingleTurnChoicesFrom(
                                        ctx, siteIndices, spawnTurn, basePrefixStates[start2], start2, trial, scratchOut);
                                    if (std::tie(pScore, scratchOut.remainingFunds, scratchOut.utility) >
                                        std::tie(bestScore, best.remainingFunds, best.utility))
                                    {
                                        bestScore = pScore;
                                        ctx.bestScore = bestScore;
                                        best = scratchOut;
                                        bestChoices = trial;
                                        prefixDirty = true;
                                    }
                                }
                            }
                            trial[o] = base[o];
                        }
                        trial[s] = base[s];
                    }
                }
                if (bestChoices == start)
                    break;
            }
        }
        if (exactIfSmall)
            runSingleTurnExactMckp(ctx, best, bestScore);
        if (budgetExhaustedOut != nullptr && localExhausted)
            *budgetExhaustedOut = true;
        if (workUsedOut != nullptr)
            *workUsedOut += std::max<std::int64_t>(0, initialWork - std::max<std::int64_t>(0, workRemaining));
        return best;
    }

    namespace
    {
        struct QuoteAtDawn
        {
            GreedyTurnOutcome funded;
            GreedyTurnOutcome ordinary;
            bool fundedSettled{false};
            bool ordinarySettled{false};
        };

        struct CarryoverLpEvalState
        {
            const UnifiedProductionModel & mdl;
            std::span<const int> allOwnSites;
            bool reuseCashRange{true};
            std::int64_t workBudget{0};
            std::int64_t carryMissWork{0};
            bool unfinished{false};
            MilliFunds cheaperBy{0};
            MilliFunds richerBy{0};
            MilliFunds bestFunded{0};
            MilliFunds bestOrdinary{0};
        };

        MilliFunds accrueCarryWaveFunds(const UnifiedProductionModel & mdl, MilliFunds cash,
                                        std::int32_t wave, std::span<const std::int32_t> claims)
        {
            const auto & input = Access::input(mdl);
            constexpr auto maxFunds = std::numeric_limits<MilliFunds>::max();
            MilliFunds repair = 0;
            if (wave == 1)
                repair = input.nextTurnRepairBill;
            else if (wave == 2)
                repair = input.wave2RepairBill;
            const auto updated = static_cast<__int128>(cash) + Access::scheduledIncomeForWave(mdl, wave, claims) - repair;
            return static_cast<MilliFunds>(std::clamp<__int128>(updated, 0, maxFunds));
        }

        bool chargeCarryWave(CarryoverLpEvalState & st) noexcept
        {
            if (st.carryMissWork >= st.workBudget)
                st.unfinished = true;
            if (st.unfinished)
                return false;
            ++st.carryMissWork;
            return true;
        }

        MilliFunds sumCarryGain(MilliFunds current, MilliFunds gain) noexcept
        {
            constexpr auto maxFunds = std::numeric_limits<MilliFunds>::max();
            return static_cast<MilliFunds>(std::min<__int128>(maxFunds, static_cast<__int128>(current) + gain));
        }

        QuoteAtDawn quoteCarryDawn(CarryoverLpEvalState & st,
                                   const GreedyTurnOutcome & physical,
                                   std::int32_t wave, MilliFunds fundedCash, MilliFunds ordinaryCash,
                                   std::int64_t rootLane)
        {
            constexpr auto maxFunds = std::numeric_limits<MilliFunds>::max();
            FastCache::CarryoverLpCurve local;
            const auto probe = fundedCash < maxFunds ? fundedCash + 1 : maxFunds;
            DynamicBitMask obsMask;
            const DynamicBitMask * observed =
                lookupCarryCoverageReadMask(st.mdl, st.allOwnSites, wave, obsMask) ? &obsMask : nullptr;
            const auto & curve = ensureWaveCarryoverCurve(
                st.mdl, st.allOwnSites, physical, wave, probe,
                local, st.carryMissWork, st.workBudget, st.unfinished, observed, rootLane);
            const bool complete = curve.exhausted || fundedCash == maxFunds;
            if (st.reuseCashRange && !st.unfinished)
            {
                const auto next = std::ranges::upper_bound(curve.prices, fundedCash);
                const auto floor = next == curve.prices.begin() ? 0 : *std::prev(next);
                const auto ceiling = next == curve.prices.end() ? maxFunds : *next - 1;
                st.cheaperBy = std::min(st.cheaperBy, fundedCash - floor);
                st.richerBy = std::min(st.richerBy, ceiling - fundedCash);
            }
            return QuoteAtDawn{carryPortfolioAt(curve, physical, fundedCash, wave, observed),
                carryPortfolioAt(curve, physical, ordinaryCash, wave, observed),
                complete && curve.spent <= fundedCash, complete && curve.spent <= ordinaryCash};
        }

        void finishCarryLaunch(CarryoverLpEvalState & st, QuoteAtDawn quote, std::int32_t wave,
                               MilliFunds prefixValue, bool nextLaunchHasSamePrefix, bool fromOrdinaryPrefix)
        {
            const auto & input = Access::input(st.mdl);
            const std::int64_t lane = 2 + 2LL * wave + fromOrdinaryPrefix;
            bool ordinaryActive = true;
            auto fundedValue = prefixValue;
            auto ordinaryValue = prefixValue;
            for (;;)
            {
                fundedValue = sumCarryGain(fundedValue, quote.funded.utility);
                st.bestFunded = std::max(st.bestFunded, fundedValue);
                if (ordinaryActive)
                {
                    ordinaryValue = sumCarryGain(ordinaryValue, quote.ordinary.utility);
                    st.bestOrdinary = std::max(st.bestOrdinary, ordinaryValue);
                }
                if (nextLaunchHasSamePrefix || !quote.fundedSettled || ++wave >= input.horizonTurns - 1 || !chargeCarryWave(st))
                    break;
                nextLaunchHasSamePrefix = false;
                ordinaryActive = ordinaryActive && quote.ordinarySettled;
                const auto totalFunded = accrueCarryWaveFunds(st.mdl, quote.funded.remainingFunds, wave, quote.funded.claims);
                const auto totalOrdinary = ordinaryActive
                    ? accrueCarryWaveFunds(st.mdl, quote.ordinary.remainingFunds, wave, quote.ordinary.claims) : 0;
                quote = quoteCarryDawn(st, quote.funded, wave, totalFunded, totalOrdinary, lane);
            }
        }

        MilliFunds evaluateWaveCarryoverLpImpl(
            const UnifiedProductionModel & mdl, std::span<const int> allOwnSites,
            const GreedyTurnOutcome & postWave, MilliFunds openingCash,
            std::int32_t nextWave, std::int64_t * workUsedOut, std::int64_t workBudgetOverride,
            bool * budgetExhaustedOut, std::pair<MilliFunds, MilliFunds> * cashRangeOut,
            bool * prunedByFloorOut)
        {
            const auto & input = Access::input(mdl);
            auto * fast = const_cast<FastCache *>(Access::fastPtr(mdl));
            if (prunedByFloorOut != nullptr)
                *prunedByFloorOut = false;
            const bool profOn = fast != nullptr && fast->prof.enabled;
            FastCache::ScopedTimer carryTimer(profOn, fast != nullptr ? &fast->prof.carryNs : nullptr);
            constexpr auto maxCarryFunds = std::numeric_limits<MilliFunds>::max();
            if (allOwnSites.empty() || nextWave <= 0 || nextWave >= input.horizonTurns - 1)
            {
                if (cashRangeOut != nullptr)
                    *cashRangeOut = {0, maxCarryFunds};
                return 0;
            }
            if (openingCash <= 0)
            {
                if (cashRangeOut != nullptr)
                    *cashRangeOut = {0, 0};
                return 0;
            }

            const bool reuseCashRange = !input.disableSearchBounds;
            std::vector<std::uint64_t> coverageBits;
            std::vector<std::int32_t> stopKey;
            DynamicBitMask liveCarrySeats;
            DynamicBitMask futureObsMask;
            const DynamicBitMask * observedCarry =
                buildFutureCarryCoverageReadMask(mdl, allOwnSites, nextWave, futureObsMask);
            FastCache::TomorrowCacheKeyView view;
            const bool useCarryTmrwCache = fast != nullptr && relaxedExtraBudget(*fast) == 0;
            if (useCarryTmrwCache)
            {
                populateCarryTomorrowKeyView(mdl, postWave, allOwnSites, -nextWave, coverageBits, stopKey, view, observedCarry);
                // Wave >= 1 carryover clears wave-0 bought capper slots, bought ferry seats, E0 striker mask, and frontBoughtCap.
                view.boughtCapperTransportSlots = 0;
                liveCarrySeats = fast->snap().transportTablesReady
                    ? keepLiveFerrySeats(postWave.capperFerrySeatState, fast->snap().totalWaitingLiveTransportSlots)
                    : postWave.capperFerrySeatState;
                view.capperFerrySeatState = liveCarrySeats.view();
                view.absorbedE0StrikerMask = {};
                view.frontBoughtCap = {};
                view.tomorrowFunds = reuseCashRange ? 0 : openingCash;
                const auto cachedAt = [&](const FastCache & source) -> std::optional<FastCache::TomorrowCashInterval> {
                    const auto it = source.tomorrowCache.find(view);
                    if (it != source.tomorrowCache.end())
                        return it->second.find(openingCash);
                    return std::nullopt;
                };
                const auto local = cachedAt(*fast);
                const auto cached = local || fast->masterTomorrowReadCache == nullptr
                    ? local : cachedAt(*fast->masterTomorrowReadCache);
                if (cached)
                {
                    if (profOn)
                        ++fast->prof.tmrwHit;
                    if (cashRangeOut != nullptr)
                        *cashRangeOut = {cached->minFunds, cached->maxFunds};
                    return cached->value;
                }
                if (profOn)
                    ++fast->prof.tmrwMiss;
            }
            bool missingBudget = false;
            const auto workBudget = resolveCallerProdWorkBudget(input, nullptr, workBudgetOverride, missingBudget);
            constexpr auto maxFunds = std::numeric_limits<MilliFunds>::max();
            // Intersect observed cash cells along every evaluated launch to certify the same final forecast.
            CarryoverLpEvalState st{
                mdl, allOwnSites, reuseCashRange, workBudget, 0,
                missingBudget || workBudget <= 0, openingCash, maxFunds - openingCash, 0, 0};

            auto backbone = postWave;
            backbone.remainingFunds = 0;
            backbone.utility = 0;
            MilliFunds backboneValue = 0;
            MilliFunds backboneAvailable = openingCash;
            MilliFunds deferredCash = 0;
            MilliFunds deferredAvailable = openingCash;
            for (auto wave = nextWave; wave < input.horizonTurns - 1 && chargeCarryWave(st); ++wave)
            {
                deferredCash = accrueCarryWaveFunds(mdl, deferredCash, wave, postWave.claims);
                deferredAvailable = accrueCarryWaveFunds(mdl, deferredAvailable, wave, postWave.claims);
                if (backboneValue == 0)
                {
                    auto quote = quoteCarryDawn(st, postWave, wave, deferredAvailable, deferredCash, 0);
                    const auto paid = deferredCash - quote.ordinary.remainingFunds;
                    auto paidState = quote.funded;
                    paidState.remainingFunds -= deferredAvailable - deferredCash;
                    const bool sameStep = paidState == quote.ordinary;
                    backbone = quote.ordinary;
                    backboneAvailable = deferredAvailable - paid;
                    backboneValue = backbone.utility;
                    finishCarryLaunch(st, std::move(quote), wave, 0, sameStep, false);
                    continue;
                }
                auto deferred = quoteCarryDawn(st, postWave, wave, deferredAvailable, deferredCash, 0);
                const bool deferredAgain = deferred.funded.utility == 0 && deferred.ordinary.utility == 0;
                finishCarryLaunch(st, std::move(deferred), wave, 0, deferredAgain, false);
                if (st.unfinished)
                    break;
                const auto ordinaryDawn = accrueCarryWaveFunds(mdl, backbone.remainingFunds, wave, backbone.claims);
                backboneAvailable = accrueCarryWaveFunds(mdl, backboneAvailable, wave, backbone.claims);
                auto quote = quoteCarryDawn(st, backbone, wave, backboneAvailable, ordinaryDawn, 1);
                auto paidState = quote.funded;
                paidState.remainingFunds -= backboneAvailable - ordinaryDawn;
                const bool sameStep = paidState == quote.ordinary;
                backboneAvailable -= ordinaryDawn - quote.ordinary.remainingFunds;
                const auto prefix = backboneValue;
                backbone = quote.ordinary;
                backboneValue = sumCarryGain(backboneValue, backbone.utility);
                finishCarryLaunch(st, std::move(quote), wave, prefix, sameStep, true);
            }
            const auto bestValue = std::max<MilliFunds>(0, st.bestFunded - st.bestOrdinary);
            if (workUsedOut != nullptr)
                *workUsedOut += st.carryMissWork;
            if (st.unfinished)
            {
                if (budgetExhaustedOut != nullptr)
                    *budgetExhaustedOut = true;
                return 0;
            }
            const MilliFunds rangeMin = reuseCashRange ? (openingCash - st.cheaperBy) : openingCash;
            const MilliFunds rangeMax = reuseCashRange ? (openingCash + st.richerBy) : openingCash;
            if (cashRangeOut != nullptr)
                *cashRangeOut = {rangeMin, rangeMax};
            if (useCarryTmrwCache)
                storeTomorrowValue(*fast, view, {bestValue, rangeMin, rangeMax});
            return bestValue;
        }
    } // namespace

    MilliFunds UnifiedProductionModel::evaluateWaveCarryoverLp(
        std::span<const int> allOwnSites, const GreedyTurnOutcome & postWave, std::int32_t nextWave,
        bool, std::int64_t * workUsedOut, std::int64_t workBudgetOverride, bool * budgetExhaustedOut,
        std::pair<MilliFunds, MilliFunds> * cashRangeOut,
        MilliFunds floorHint, bool * prunedByFloorOut) const
    {
        (void)floorHint;
        return evaluateWaveCarryoverLpImpl(
            *this, allOwnSites, postWave, postWave.remainingFunds, nextWave,
            workUsedOut, workBudgetOverride, budgetExhaustedOut, cashRangeOut, prunedByFloorOut);
    }

    namespace
    {
        void compareTomorrowOutcome(
            const UnifiedProductionModel & mdl, std::span<const int> allOwnSites,
            bool reuseCashRange, MilliFunds waveFunds,
            const GreedyTurnOutcome & out, MilliFunds epRemFunds, MilliFunds epCost, std::int64_t budget,
            std::int64_t & subWork, bool & subExhausted, MilliFunds & cashFloor,
            MilliFunds & cashCeiling, MilliFunds & totalFuture)
        {
            if (subWork >= budget)
            {
                subExhausted = true;
                return;
            }
            ++subWork;
            constexpr auto maxRangeFunds = std::numeric_limits<MilliFunds>::max();
            __int128 total = out.utility;
            if (epRemFunds > 0 && mdl.input().horizonTurns > MIN_HORIZON_FOR_WAVE2_SPAWN)
            {
                if (subWork == budget)
                {
                    subExhausted = true;
                    return;
                }
                std::pair<MilliFunds, MilliFunds> epRange{epRemFunds, epRemFunds};
                total += evaluateWaveCarryoverLpImpl(
                    mdl, allOwnSites, out, epRemFunds, 2,
                    &subWork, budget - subWork, &subExhausted, reuseCashRange ? &epRange : nullptr, nullptr);
                if (reuseCashRange && !subExhausted)
                {
                    cashFloor = std::max(cashFloor, epCost + epRange.first);
                    cashCeiling = std::min(cashCeiling,
                        epRange.second > maxRangeFunds - epCost ? maxRangeFunds : (epCost + epRange.second));
                }
            }
            else if (reuseCashRange && epRemFunds <= 0 && mdl.input().horizonTurns > MIN_HORIZON_FOR_WAVE2_SPAWN)
                cashCeiling = std::min(cashCeiling, waveFunds);
            if (!subExhausted)
                totalFuture = std::max(totalFuture, static_cast<MilliFunds>(std::min<__int128>(maxRangeFunds, total)));
        }
    } // namespace

    MilliFunds UnifiedProductionModel::evaluateTomorrowBest(
        std::span<const int> allOwnSites, MilliFunds tomorrowFunds,
        const ProductionSearchState & state, std::int32_t startWave,
        bool projectActiveClaims, std::int64_t workBudgetOverride,
        bool * budgetExhaustedOut, std::int64_t * workUsedOut,
        MilliFunds floorHint, bool * prunedByFloorOut,
        const ProdCarryBoundHint * carryHint) const
    {
        if (prunedByFloorOut != nullptr)
            *prunedByFloorOut = false;
        const bool profOn = m_fast && m_fast->prof.enabled;
        const bool outerTmrw = profOn && m_fast->prof.tmrwDepth == 0;
        if (profOn)
            ++m_fast->prof.tmrwDepth;
        struct DepthGuard
        {
            std::int32_t * d{nullptr};
            ~DepthGuard() noexcept { if (d != nullptr) --(*d); }
        } depthGuard{profOn ? &m_fast->prof.tmrwDepth : nullptr};
        FastCache::ScopedTimer tmrwTimer(outerTmrw, m_fast ? &m_fast->prof.tmrwNs : nullptr);
        if (allOwnSites.empty() || startWave <= 0)
            return 0;
        const MilliFunds waveFunds = std::max<MilliFunds>(0, tomorrowFunds);
        if (startWave >= m_input.horizonTurns - 1)
            return 0;
        const std::size_t enemyCount = m_input.enemies.size();
        std::vector<std::int32_t> fallbackStops;
        const bool hasValidStops = state.threatStopTurns.size() == enemyCount;
        if (!hasValidStops)
            fallbackStops.assign(enemyCount, m_input.horizonTurns);
        const std::span<const std::int32_t> initStopTurns = hasValidStops
            ? state.threatStopTurns : std::span<const std::int32_t>(fallbackStops);
        const NavalState initNaval = state.navalState != nullptr ? *state.navalState : initialNavalState();
        const DynamicBitMask emptyTmrwMask;
        const auto & boughtCombatSiteMask = state.boughtCombatTrSiteMask ? *state.boughtCombatTrSiteMask : emptyTmrwMask;
        const auto & supportReservationMask = state.supportReservationMask ? *state.supportReservationMask : emptyTmrwMask;
        const DynamicBitMask & ferrySeatState = state.capperFerrySeatState ? *state.capperFerrySeatState : emptyTmrwMask;
        const DynamicBitMask liveDawnSeats = (m_fast != nullptr && m_fast->snap().transportTablesReady)
            ? keepLiveFerrySeats(ferrySeatState, m_fast->snap().totalWaitingLiveTransportSlots)
            : ferrySeatState;
        std::vector<std::uint64_t> coverageBits;
        std::vector<std::int32_t> stopKey;
        DynamicBitMask futureObsMask;
        const DynamicBitMask * observedFuture =
            buildFutureCarryCoverageReadMask(*this, allOwnSites, startWave, futureObsMask);
        FastCache::TomorrowCacheKeyView view;
        const bool reuseCashRange = !m_input.disableSearchBounds && startWave == 1;
        const bool useTomorrowCache = m_fast != nullptr && relaxedExtraBudget(*m_fast) == 0;
        if (useTomorrowCache)
        {
            coverageBits.resize(state.coverage.size());
            if (observedFuture != nullptr)
            {
                for (std::size_t i = 0; i < state.coverage.size(); ++i)
                    coverageBits[i] = observedFuture->test(i) ? std::bit_cast<std::uint64_t>(state.coverage[i]) : 0;
                stopKey.resize(initStopTurns.size());
                for (std::size_t i = 0; i < initStopTurns.size(); ++i)
                    stopKey[i] = observedFuture->test(i) ? initStopTurns[i] : m_input.horizonTurns;
                appendCoveredReliefKey(stopKey, state.coveredRelief, observedFuture);
            }
            else
            {
                stopKey.assign(initStopTurns.begin(), initStopTurns.end());
                appendCoveredReliefKey(stopKey, state.coveredRelief);
                std::ranges::transform(state.coverage, coverageBits.begin(), [](double value) {
                    return std::bit_cast<std::uint64_t>(value);
                });
            }
            const std::int32_t normCombatCnt =
                (state.directCapital > 0 || state.combatCount > 0 || m_input.totalFriendlyCombatCapital > 0) ? 1 : 0;
            const std::int32_t normCapperCnt =
                (m_fast->anyTransportTemplate || m_fast->snap().totalWaitingLiveTransportSlots > 0)
                    ? state.capperCount : 0;
            const NavalState normNaval = normalizeCacheNaval(m_fast.get(), initNaval);
            view = FastCache::TomorrowCacheKeyView{
                startWave, reuseCashRange ? 0 : waveFunds, state.directCapital, state.directVehicles, normCombatCnt,
                state.screens.additionalBodies, state.screens.assignedVehicles, state.indirectCount,
                normCapperCnt, normNaval, projectActiveClaims, state.combatTransportSlots,
                state.boughtCombatTransportSlots, 0, state.boughtTotalCapperTransportSlots,
                boughtCombatSiteMask.view(), supportReservationMask.view(), liveDawnSeats.view(), {},
                allOwnSites, coverageBits, state.claimedTurns, stopKey, {}};
            if (const auto it = m_fast->tomorrowCache.find(view); it != m_fast->tomorrowCache.end())
            {
                if (const auto hit = reuseCashRange
                    ? it->second.find(waveFunds)
                    : std::optional<FastCache::TomorrowCashInterval>{{it->second.value, it->second.minFunds, it->second.maxFunds}})
                {
                    if (profOn)
                        ++m_fast->prof.tmrwHit;
                    return hit->value;
                }
            }
            if (m_fast->masterTomorrowReadCache != nullptr)
            {
                if (const auto it = m_fast->masterTomorrowReadCache->tomorrowCache.find(view);
                    it != m_fast->masterTomorrowReadCache->tomorrowCache.end())
                {
                    if (const auto hit = reuseCashRange
                        ? it->second.find(waveFunds)
                        : std::optional<FastCache::TomorrowCashInterval>{{it->second.value, it->second.minFunds, it->second.maxFunds}})
                    {
                        if (profOn)
                            ++m_fast->prof.tmrwHit;
                        return hit->value;
                    }
                }
            }
            if (profOn)
                ++m_fast->prof.tmrwMiss;
        }

        bool subExhausted = false;
        bool prunedByFloor = false;
        std::int64_t subWork = 0;
        MilliFunds totalFuture = 0;
        constexpr auto maxRangeFunds = std::numeric_limits<MilliFunds>::max();
        MilliFunds cashFloor = waveFunds;
        MilliFunds cashCeiling = waveFunds;
        if (startWave == 1)
        {
            bool missingBudget = false;
            const auto budget = resolveCallerProdWorkBudget(m_input, nullptr, workBudgetOverride, missingBudget);
            subExhausted = missingBudget || budget <= 0;
            const DynamicBitMask dawnSeats = (m_fast && m_fast->snap().transportTablesReady)
                ? keepLiveFerrySeats(ferrySeatState, m_fast->snap().totalWaitingLiveTransportSlots)
                : ferrySeatState;
            const GreedyTurnOutcome dawn{0, 0,
                std::vector<double>(state.coverage.begin(), state.coverage.end()),
                std::vector<std::int32_t>(state.claimedTurns.begin(), state.claimedTurns.end()),
                state.directCapital, state.directVehicles, state.combatCount, state.screens,
                state.indirectCount, state.capperCount,
                std::vector<std::int32_t>(initStopTurns.begin(), initStopTurns.end()),
                initNaval, state.combatTransportSlots, supportReservationMask, {}, 0,
                emptyTmrwMask, state.boughtTotalCapperTransportSlots, state.boughtCombatTransportSlots,
                boughtCombatSiteMask, dawnSeats, {state.coveredRelief.begin(), state.coveredRelief.end()}};
            cashFloor = 0;
            cashCeiling = maxRangeFunds;
            const auto compare = [&](const GreedyTurnOutcome & out, MilliFunds epRem, MilliFunds epCost) {
                compareTomorrowOutcome(*this, allOwnSites, reuseCashRange, waveFunds,
                    out, epRem, epCost, budget, subWork, subExhausted, cashFloor, cashCeiling, totalFuture);
            };
            if (!subExhausted)
            {
                FastCache::CarryoverLpCurve local;
                const MilliFunds probeFunds = (reuseCashRange && waveFunds < maxRangeFunds)
                    ? (waveFunds + 1) : waveFunds;
                const auto & curve = ensureWaveCarryoverCurve(*this, allOwnSites, dawn, startWave, probeFunds,
                    local, subWork, budget, subExhausted, observedFuture);
                // Pin endpoint storage via shared_ptr so carryoverLpCache eviction during wave-2 probes stays safe with zero copies.
                const auto endpointsPin = curve.bestEndpoints;
                const auto endpoints = endpointsPin
                    ? std::span<const FastCache::CarryoverLpEndpoint>(*endpointsPin)
                    : std::span<const FastCache::CarryoverLpEndpoint>{};
                const auto end = std::ranges::upper_bound(endpoints, waveFunds, {},
                                                           &FastCache::CarryoverLpEndpoint::nominalCost);
                if (reuseCashRange)
                {
                    cashFloor = (end == endpoints.begin()) ? 0 : std::prev(end)->nominalCost;
                    if (end != endpoints.end())
                        cashCeiling = std::min(cashCeiling, end->nominalCost - 1);
                    else if (!curve.exhausted)
                        cashCeiling = std::min(cashCeiling, waveFunds);
                }
                const auto endpointCount = end - endpoints.begin();
                const auto allowed = std::min<__int128>(endpointCount,
                    std::max<std::int64_t>(0, budget - subWork - 1));
                const auto affordable = endpoints.first(static_cast<std::size_t>(allowed));
                bool skippedRem2ByCarryBound = false;
                auto tryEndpoint = [&](const GreedyTurnOutcome & outcome, MilliFunds epCost, MilliFunds rem2) {
                    const MilliFunds carryUb = evalCarryUbWithHint(carryHint, m_input.disableSearchBounds, rem2);
                    const MilliFunds maxTot = carryUb > maxRangeFunds - outcome.utility
                        ? maxRangeFunds : (outcome.utility + carryUb);
                    if (maxTot < totalFuture) { if (rem2 > 0) skippedRem2ByCarryBound = true; return; }
                    if (floorHint > totalFuture && !m_input.disableSearchBounds && maxTot < floorHint) { prunedByFloor = true; return; }
                    compare(outcome, outcome.remainingFunds + waveFunds, epCost);
                };
                for (std::size_t i = affordable.size(); i-- > 0;)
                {
                    if (subExhausted)
                        break;
                    tryEndpoint(affordable[i].outcome, affordable[i].nominalCost, waveFunds - affordable[i].nominalCost);
                }
                if (!subExhausted)
                    tryEndpoint(dawn, 0, waveFunds);
                if (reuseCashRange && skippedRem2ByCarryBound)
                {
                    cashFloor = waveFunds;
                    cashCeiling = waveFunds;
                }
                if (allowed < endpointCount)
                    subExhausted = true;
            }
        }
        else
        {
            const bool canAffordAny = waveFunds > 0 && (!m_fast || waveFunds >= m_fast->sc->minOwnBuildableCost);
            const DynamicBitMask waveSeats = (startWave > 0 && m_fast && m_fast->snap().transportTablesReady)
                ? keepLiveFerrySeats(ferrySeatState, m_fast->snap().totalWaitingLiveTransportSlots)
                : ferrySeatState;
            GreedyTurnOutcome out = canAffordAny
                ? evaluateSingleTurnGreedy(allOwnSites, waveFunds, startWave, state,
                                           startWave == 1, projectActiveClaims, false, true,
                                           workBudgetOverride, &subExhausted, &subWork)
                : GreedyTurnOutcome{0, waveFunds,
                                    std::vector<double>(state.coverage.begin(), state.coverage.end()),
                                    std::vector<std::int32_t>(state.claimedTurns.begin(), state.claimedTurns.end()),
                                    state.directCapital, state.directVehicles, state.combatCount, state.screens,
                                    state.indirectCount, state.capperCount,
                                    std::vector<std::int32_t>(initStopTurns.begin(), initStopTurns.end()),
                                    initNaval, state.combatTransportSlots, supportReservationMask,
                                    {}, startWave > 0 ? 0 : state.boughtCapperTransportSlots, emptyTmrwMask,
                                    state.boughtTotalCapperTransportSlots, state.boughtCombatTransportSlots,
                                    boughtCombatSiteMask, waveSeats, {state.coveredRelief.begin(), state.coveredRelief.end()}};

            totalFuture = out.utility;
            const std::int32_t nextWave = startWave + 1;
            if (!subExhausted && out.remainingFunds > 0 && nextWave < m_input.horizonTurns - 1)
            {
                const auto remaining = workBudgetOverride > 0 ? workBudgetOverride - subWork : 0;
                if (workBudgetOverride > 0 && remaining <= 0)
                    subExhausted = true;
                else
                {
                    std::int64_t carryWork = 0;
                    totalFuture += evaluateWaveCarryoverLp(allOwnSites, out, nextWave, projectActiveClaims,
                                                          &carryWork, remaining, &subExhausted);
                    subWork += carryWork;
                }
            }
        }
        if (workUsedOut != nullptr)
            *workUsedOut += subWork;
        if (budgetExhaustedOut != nullptr && subExhausted)
            *budgetExhaustedOut = true;

        if (prunedByFloorOut != nullptr && prunedByFloor)
            *prunedByFloorOut = true;
        if (useTomorrowCache && !subExhausted && !prunedByFloor)
            storeTomorrowValue(*m_fast, view, reuseCashRange
                ? FastCache::TomorrowValue{totalFuture, cashFloor, std::max(cashFloor, cashCeiling)}
                : FastCache::TomorrowValue{totalFuture});
        return totalFuture;
    }

    UnifiedProductionModel::GreedyTurnOutcome UnifiedProductionModel::initialProductionState(
        MilliFunds funds, const std::vector<double> & coverage, const std::vector<std::int32_t> & claims) const
    {
        std::vector<std::int32_t> initStops(m_input.enemies.size(), m_input.horizonTurns);
        std::vector<CoveredReliefBand> relief;
        for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
        {
            const auto & enemy = m_input.enemies[ei];
            if (enemy.initialThreatStopTurn < initStops[ei])
                initStops[ei] = std::max<std::int32_t>(1, enemy.initialThreatStopTurn);
            if (ei >= coverage.size() || coverage[ei] <= 0.0)
                continue;
            const auto covered = coverage[ei];
            if (enemy.initialCoveredRelief.empty())
            {
                relief.push_back({ei, 0.0, covered, initStops[ei]});
                continue;
            }
            struct Event
            {
                double at;
                std::int32_t stop;
                bool opens;
            };
            std::vector<Event> events;
            for (const auto & band : enemy.initialCoveredRelief)
            {
                if (!std::isfinite(band.begin) || !std::isfinite(band.end))
                    continue;
                const auto begin = std::clamp(band.begin, 0.0, covered);
                const auto end = std::clamp(band.end, begin, covered);
                if (begin == end)
                    continue;
                const auto stop = std::clamp(band.stopTurn, 1, m_input.horizonTurns);
                events.push_back({begin, stop, true});
                events.push_back({end, stop, false});
            }
            std::ranges::sort(events, {}, &Event::at);
            std::multiset<std::int32_t> active;
            std::vector<CoveredReliefBand> imported;
            double cursor = 0.0;
            const auto add = [&](double end) {
                if (cursor < end)
                    imported.push_back({ei, cursor, end, active.empty() ? initStops[ei] : *active.begin()});
                cursor = end;
            };
            for (const auto & event : events)
            {
                add(event.at);
                if (event.opens)
                    active.insert(event.stop);
                else
                    active.erase(active.find(event.stop));
            }
            add(covered);
            canonicalizeCoveredReliefDates(imported, covered);
            relief.insert(relief.end(), imported.begin(), imported.end());
        }
        DynamicBitMask support;
        for (std::size_t passenger = 0; passenger < m_input.friendlyPassengers.size(); ++passenger)
            if (m_input.friendlyPassengers[passenger].committedToTransport)
                support.set(ferryPassengerReservation(m_input, passenger));
        const std::int32_t liveSlots = m_fast ? m_fast->snap().totalWaitingLiveCombatTransportSlots : 0;
        return {0, funds, coverage, claims, m_input.friendlyDirectCapital, effectiveDirectVehicles(),
                m_input.friendlyCombatUnitCount, initialScreens(), m_input.friendlyIndirectCount,
                m_input.friendlyCapperCount,
                std::move(initStops),
                initialNavalState(),
                liveSlots,
                std::move(support), {}, 0, {}, 0, 0, {}, {}, std::move(relief)};
    }

    MilliFunds UnifiedProductionModel::tomorrowAfter(std::span<const int> sites, const GreedyTurnOutcome & state,
                                                     bool projectActiveClaims, std::int64_t workBudgetOverride,
                                                     bool * budgetExhaustedOut, std::int64_t * workUsedOut,
                                                     MilliFunds floorHint, bool * prunedByFloorOut,
                                                     const ProdCarryBoundHint * carryHint) const
    {
        if (prunedByFloorOut != nullptr)
            *prunedByFloorOut = false;
        if (m_input.horizonTurns <= 2)
            return 0;
        const MilliFunds tomorrowFunds = std::max<MilliFunds>(
            0, state.remainingFunds + scheduledIncomeForWave(1, state.claims) - m_input.nextTurnRepairBill);
        return evaluateTomorrowBest(
            sites, tomorrowFunds, searchStateFromOutcome(state), 1, projectActiveClaims,
            workBudgetOverride, budgetExhaustedOut, workUsedOut, floorHint, prunedByFloorOut, carryHint);
    }

    ProductionBuildOrder UnifiedProductionModel::purchaseOrder(int site, const CandidateScore & sc) const
    {
        return {.tile = m_input.sites[site].tile, .unitId = m_input.templates[sc.templateIndex].unitId,
                .templateIndex = sc.templateIndex, .cost = sc.cost, .survivingCapital = sc.survivingCapital, .utility = sc.utility,
                .capperGain = sc.capperGain, .combatGain = sc.combatGain, .transportGain = sc.transportGain,
                .resupplyGain = sc.resupplyGain, .rescuedFuelMask = sc.role == ProductionRole::Resupply ? sc.supportReservationMask.lo : 0,
                .arrivalTurns = sc.arrivalTurns, .ferryBoarding = sc.ferryBoarding};
    }

    void UnifiedProductionModel::searchExactToday(
        std::span<const int> sites, std::span<const int> futureSites,
        MilliFunds funds, const std::vector<double> & coverage,
        const std::vector<std::int32_t> & claims, ProductionPlan & best,
        bool projectActiveClaims, bool cacheSubsets, std::int64_t workBudgetOverride) const
    {
        const bool profOn = m_fast && m_fast->prof.enabled;
        if (profOn)
            ++m_fast->prof.exactCalls;
        FastCache::ScopedTimer exactTimer(profOn, m_fast ? &m_fast->prof.exactNs : nullptr);
        if (m_fast)
            m_fast->clearSubtreeCaches();
        const auto clearSubCachesGuard = qScopeGuard([&] {
            if (m_fast)
                m_fast->clearSubtreeCaches();
        });
        // Early budget exits still contribute to total exact wall time.
        auto phaseStart = profOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        const auto finishPhase = [&](std::int64_t FastCache::ProdProfileStats::* duration) {
            if (profOn)
            {
                const auto now = std::chrono::steady_clock::now();
                m_fast->prof.*duration += std::chrono::duration_cast<std::chrono::nanoseconds>(now - phaseStart).count();
                phaseStart = now;
            }
        };
        const GreedyTurnOutcome rootState = initialProductionState(funds, coverage, claims);
        const std::size_t nSites = sites.size();

        std::vector<std::uint8_t> laterSiteHasCapperTransport(nSites + 1, 0);
        std::vector<MilliFunds> laterMinEmbarkCapperCost(nSites + 1, std::numeric_limits<MilliFunds>::max());
        std::vector<std::int32_t> laterEmbarkCapperSites(nSites + 1, 0);
        if (m_fast && m_fast->snap().transportTablesReady && m_fast->anyTransportTemplate)
        {
            const auto & snap = m_fast->snap();
            for (std::size_t p = nSites; p-- > 0;)
            {
                bool hasTr = laterSiteHasCapperTransport[p + 1] != 0;
                MilliFunds minCapCost = laterMinEmbarkCapperCost[p + 1];
                bool siteHasEmbarkCap = false;
                const int sIdx = sites[p];
                for (const int ti : m_input.sites[static_cast<std::size_t>(sIdx)].buildableTemplateIndices)
                {
                    if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                        continue;
                    const auto & t = m_input.templates[static_cast<std::size_t>(ti)];
                    const std::size_t stKey =
                        static_cast<std::size_t>(sIdx) * m_input.templates.size() + static_cast<std::size_t>(ti);
                    if (t.isTransporter && t.loadingPlace > 0 &&
                        stKey < snap.transportBySiteTmpl.size() &&
                        snap.transportBySiteTmpl[stKey].boughtCapperSourceBit >= 0)
                    {
                        hasTr = true;
                    }
                    if (t.canCapture && stKey < snap.boughtTransportBySiteCapTmpl.size() &&
                        !snap.boughtTransportBySiteCapTmpl[stKey].empty())
                    {
                        siteHasEmbarkCap = true;
                        const MilliFunds cCost = templateCostFor(sIdx, ti, 0);
                        if (cCost > 0 && cCost < minCapCost)
                            minCapCost = cCost;
                    }
                }
                laterSiteHasCapperTransport[p] = hasTr ? 1 : 0;
                laterMinEmbarkCapperCost[p] = minCapCost;
                laterEmbarkCapperSites[p] =
                    laterEmbarkCapperSites[p + 1] + (siteHasEmbarkCap ? 1 : 0);
            }
        }
        const std::size_t nRootTmpls = m_input.templates.size();
        std::vector<MilliFunds> rootUtilBySiteTmpl(m_input.sites.size() * nRootTmpls, 0);
        for (const int sIdx : sites)
        {
            for (const int ti : m_input.sites[static_cast<std::size_t>(sIdx)].buildableTemplateIndices)
            {
                if (ti < 0 || static_cast<std::size_t>(ti) >= nRootTmpls)
                    continue;
                const MilliFunds tc = templateCostFor(sIdx, ti, 0);
                if (tc <= 0 || tc > rootState.remainingFunds)
                    continue;
                rootUtilBySiteTmpl[static_cast<std::size_t>(sIdx) * nRootTmpls + static_cast<std::size_t>(ti)] =
                    quotePurchaseReadOnly(sIdx, ti, 0, rootState).utility;
            }
        }

        MckpWave0BoundTable boundTableStorage;
        const MckpWave0BoundTable * boundTablePtr = nullptr;
        ProductionPlan greedyFallback = best;
        MilliFunds seedFloor = best.totalValue;
        LeaveOneOutTracker rootLoo;
        if (cacheSubsets && m_fast != nullptr && nSites >= 2)
            rootLoo.init(nSites, best.saveOnlyValue);
        if (!m_input.disableSearchBounds && m_fast != nullptr && !sites.empty())
        {
            MilliFunds looFloor = findCachedLeaveOneOutSeedFloor(*m_fast, funds, projectActiveClaims, sites, claims);
            if (m_fast->masterExactPlanReadCache != nullptr)
            {
                looFloor = std::max(
                    looFloor,
                    findCachedLeaveOneOutSeedFloor(
                        *m_fast->masterExactPlanReadCache, funds, projectActiveClaims, sites, claims));
            }
            // Lift by looFloor - 1 so an optimal plan at value == looFloor still strictly clears <= curFloor pruning.
            if (looFloor > 0)
                seedFloor = std::max(seedFloor, looFloor - 1);
        }
        if (nSites >= 1)
        {
            if (!m_input.disableSearchBounds)
            {
                buildMckpWave0BoundTable(
                    *this, sites, futureSites, funds, rootState, rootUtilBySiteTmpl, boundTableStorage);
                boundTablePtr = &boundTableStorage;
            }

            finishPhase(&FastCache::ProdProfileStats::exactPreparationNs);
            // Seed a pre-fork greedy incumbent floor so root branches prune deterministically across thread counts.
            GreedyTurnOutcome greedySeed = rootState;
            std::vector<ProductionBuildOrder> seedOrders;
            bool missingSeedBudget = false;
            const auto seedBudget = resolveCallerProdWorkBudget(m_input, nullptr, workBudgetOverride, missingSeedBudget);
            const ProductionFerryWork work{best.workUsed, seedBudget};
            for (std::size_t p = 0; p < nSites; ++p)
            {
                const int sIdx = sites[p];
                int bestTi = -1;
                std::optional<double> bestEff;
                MilliFunds bestU = 0;
                for (const int ti : m_input.sites[static_cast<std::size_t>(sIdx)].buildableTemplateIndices)
                {
                    if (ti < 0 || static_cast<std::size_t>(ti) >= nRootTmpls)
                        continue;
                    const MilliFunds c = templateCostFor(sIdx, ti, 0);
                    if (c <= 0 || c > greedySeed.remainingFunds)
                        continue;
                    const auto sc = quotePurchaseReadOnly(sIdx, ti, 0, greedySeed, &work);
                    if (work.exhausted)
                        break;
                    if (sc.utility <= 0)
                        continue;
                    const double eff = static_cast<double>(sc.utility) / static_cast<double>(std::max<MilliFunds>(1, c));
                    if (!bestEff.has_value() || eff > *bestEff || (eff == *bestEff && sc.utility > bestU))
                    {
                        bestEff = eff;
                        bestU = sc.utility;
                        bestTi = ti;
                    }
                }
                if (work.exhausted)
                    break;
                if (bestTi >= 0)
                {
                    const auto committed = quotePurchase(sIdx, bestTi, 0, greedySeed, true, nullptr, &work);
                    if (work.exhausted)
                        break;
                    if (committed.utility > 0)
                    {
                        advancePurchase(greedySeed, committed, sIdx);
                        seedOrders.push_back(purchaseOrder(sIdx, committed));
                    }
                }
            }
            std::int64_t seedTmrwWork = 0;
            if (!seedOrders.empty() && !missingSeedBudget && best.workUsed < seedBudget)
            {
                bool seedExhausted = false;
                const MilliFunds seedTmrw = tomorrowAfter(
                    futureSites, greedySeed, projectActiveClaims, seedBudget - best.workUsed, &seedExhausted, &seedTmrwWork);
                if (seedExhausted)
                    greedyFallback.budgetExhausted = true;
                const MilliFunds seedTotal = greedySeed.utility + seedTmrw;
                if (!seedExhausted)
                    rootLoo.recordLeaf(m_input, sites, seedOrders, seedTotal);
                if (std::tie(seedTotal, greedySeed.remainingFunds, greedySeed.utility) >
                    std::tie(greedyFallback.totalValue, greedyFallback.remainingFunds, greedyFallback.todayUtility))
                {
                    greedyFallback.orders = std::move(seedOrders);
                    greedyFallback.totalValue = seedTotal;
                    greedyFallback.todayUtility = greedySeed.utility;
                    greedyFallback.tomorrowUtility = seedTmrw;
                    greedyFallback.remainingFunds = greedySeed.remainingFunds;
                    greedyFallback.spentFunds = funds - greedySeed.remainingFunds;
                    seedFloor = std::max(seedFloor, seedTotal);
                }
            }
            best.workUsed += seedTmrwWork;
            greedyFallback.budgetExhausted |= work.exhausted;
            finishPhase(&FastCache::ProdProfileStats::exactSeedNs);
        }
        else
        {
            finishPhase(&FastCache::ProdProfileStats::exactPreparationNs);
        }
        greedyFallback.workUsed = 0;

        bool missingPlanBudget = false;
        const std::int64_t totalPlanBudget =
            resolveCallerProdWorkBudget(m_input, nullptr, workBudgetOverride, missingPlanBudget);
        if (missingPlanBudget || totalPlanBudget <= 0)
        {
            best.budgetExhausted = true;
            best.exactSinglePassMinBudget = std::numeric_limits<std::int64_t>::max();
            return;
        }
        const std::int64_t initialWorkUsed = best.workUsed;
        std::int64_t remPlanBudget = std::max<std::int64_t>(0, totalPlanBudget - initialWorkUsed);
        if (remPlanBudget <= 0)
        {
            best.budgetExhausted = true;
            best.exactSinglePassMinBudget = std::numeric_limits<std::int64_t>::max();
            return;
        }
        MilliFunds minWave1CapperTransportCost = std::numeric_limits<MilliFunds>::max();
        if (m_input.horizonTurns > 1 && m_fast && m_fast->anyTransportTemplate && m_fast->snap().transportTablesReady)
        {
            const auto & snap = m_fast->snap();
            for (const int fsIdx : futureSites)
            {
                for (const int ti : m_input.sites[static_cast<std::size_t>(fsIdx)].buildableTemplateIndices)
                {
                    if (ti < 0 || static_cast<std::size_t>(ti) >= nRootTmpls)
                        continue;
                    const auto & tmpl = m_input.templates[static_cast<std::size_t>(ti)];
                    if (!tmpl.isTransporter || tmpl.loadingPlace <= 0)
                        continue;
                    const std::size_t stKey =
                        static_cast<std::size_t>(fsIdx) * nRootTmpls + static_cast<std::size_t>(ti);
                    if (stKey >= snap.transportBySiteTmpl.size())
                        continue;
                    const auto & route = snap.transportBySiteTmpl[stKey];
                    const MilliFunds w1Cost = templateCostFor(fsIdx, ti, 1);
                    if (w1Cost > 0 && route.maxInterceptLoss < w1Cost &&
                        (route.boughtCapperSourceBit >= 0 || !route.capperLegs.empty()))
                    {
                        minWave1CapperTransportCost = std::min(minWave1CapperTransportCost, w1Cost);
                    }
                }
            }
        }
        ExactSearchCtx ctx{
            *this, sites, futureSites, funds, rootState, projectActiveClaims, cacheSubsets,
            laterSiteHasCapperTransport, laterMinEmbarkCapperCost, laterEmbarkCapperSites,
            rootUtilBySiteTmpl, boundTablePtr, seedFloor, remPlanBudget, minWave1CapperTransportCost,
            rootLoo.valid ? &rootLoo : nullptr};

        const int exactThreads = resolvedUnifiedThreadCount();
        bool ranParallel = false;
        bool usedMultiBranchSplit = false;
        std::int64_t multiBranchRootCandWork = 0;
        std::int64_t multiBranchB0Work = 0;
        std::int64_t multiBranchBatches = 0;
        std::size_t multiBranchFirstActCount = 0;
        std::int64_t multiBranchMaxTaskWork = 0;
        std::int64_t multiBranchSumTaskWork = 0;
        if (m_fast && nSites >= PROD_PARALLEL_EXACT_MIN_SITES)
        {
            struct ExactRootBranch
            {
                GreedyTurnOutcome state;
                std::vector<ProductionBuildOrder> orders;
                std::vector<std::pair<int, int>> orderSiteTmpl;
                bool stagedCapper{false};
                bool stagedCapTrPending{false};
                std::size_t startPos{1};
            };
            std::vector<ExactRootBranch> rootBranches;
            const int site0 = sites[0];
            std::int64_t rootCandWork = 0;
            const ProductionFerryWork rootWork{rootCandWork, remPlanBudget};
            ctx.branchWorkBudget = remPlanBudget;
            if (static_cast<std::size_t>(site0) >= m_fast->siteMinBuildableCost.size() ||
                rootState.remainingFunds >= m_fast->siteMinBuildableCost[static_cast<std::size_t>(site0)])
            {
                std::vector<CachedTemplateScore> rootSlots(
                    m_input.sites[static_cast<std::size_t>(site0)].buildableTemplateIndices.size());
                const auto combined = buildExactSiteCandidates(ctx, *this, 0, site0, rootState, &rootSlots, rootCandWork);
                for (const auto & preSc : combined)
                {
                    const int ti = preSc.templateIndex;
                    if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                        continue;
                    const MilliFunds tCost = templateCostFor(site0, ti, 0);
                    if (tCost <= 0 || tCost > rootState.remainingFunds)
                        continue;
                    auto next = rootState;
                    CandidateScore committedSc = preSc;
                    bool stagedCap = false;
                    bool stagedCapTr = false;
                    if (m_input.templates[static_cast<std::size_t>(ti)].canCapture ||
                        m_input.templates[static_cast<std::size_t>(ti)].isTransporter ||
                        preSc.usedCombatTransport ||
                        (preSc.role == ProductionRole::Combat && !m_fast->snap().guardedFerryEnemyList.empty()))
                    {
                        if (!rootWork.charge(elementaryProdEvalCost(m_input)))
                            break;
                        committedSc = quotePurchase(site0, ti, 0, next, true, nullptr, &rootWork);
                        if (rootWork.exhausted)
                            break;
                        stagedCap = committedSc.utility <= 0 &&
                            canStageWave0Capper(ctx, *this, 0, site0, ti, rootState, committedSc);
                        const bool stagedCombatTr =
                            committedSc.utility <= 0 && canStageCombatFerryHelper(*this, site0, ti, 0, rootState, committedSc);
                        stagedCapTr = committedSc.utility <= 0 && !stagedCombatTr &&
                            canStageExactCapperFerry(ctx, *this, 0, site0, ti, rootState, committedSc);
                        if (committedSc.utility <= 0 && !stagedCombatTr && !stagedCapTr && !stagedCap)
                            continue;
                    }
                    advancePurchase(next, committedSc, site0);
                    ExactRootBranch br;
                    br.state = std::move(next);
                    br.orders.push_back(purchaseOrder(site0, committedSc));
                    br.orderSiteTmpl.emplace_back(site0, ti);
                    br.stagedCapper = stagedCap;
                    br.stagedCapTrPending = stagedCapTr;
                    rootBranches.push_back(std::move(br));
                }
            }
            {
                ExactRootBranch skipBr;
                skipBr.state = rootState;
                rootBranches.push_back(std::move(skipBr));
            }
            const int initialBranchCount = static_cast<int>(rootBranches.size());
            if (initialBranchCount >= PROD_PARALLEL_EXACT_MIN_BRANCHES && nSites > 1 &&
                m_fast->snap().guardedFerryEnemyList.empty())
            {
                const int site1 = sites[1];
                const std::size_t skipBrIdx = static_cast<std::size_t>(initialBranchCount - 1);
                const std::array<std::size_t, 2> splitIndices{std::size_t{0}, skipBrIdx};
                const std::size_t splitCount = skipBrIdx > 0 ? splitIndices.size() : std::size_t{1};
                for (std::size_t si = 0; si < splitCount; ++si)
                {
                    const std::size_t brIdx = splitIndices[si];
                    if (best.budgetExhausted || brIdx >= rootBranches.size())
                        break;
                    const auto & curBr = rootBranches[brIdx];
                    if (curBr.state.boughtCapperTransportSlots != 0 ||
                        curBr.state.boughtCombatTransportSlots != 0 ||
                        curBr.stagedCapper || curBr.stagedCapTrPending)
                    {
                        continue;
                    }
                    const ExactRootBranch parentBr = curBr;
                    std::vector<ExactRootBranch> expanded;
                    bool expandedExhausted = false;
                    if (static_cast<std::size_t>(site1) >= m_fast->siteMinBuildableCost.size() ||
                        parentBr.state.remainingFunds >= m_fast->siteMinBuildableCost[static_cast<std::size_t>(site1)])
                    {
                        std::vector<CachedTemplateScore> s1Slots(
                            m_input.sites[static_cast<std::size_t>(site1)].buildableTemplateIndices.size());
                        const auto combined1 = buildExactSiteCandidates(ctx, *this, 1, site1, parentBr.state, &s1Slots, rootCandWork);
                        for (const auto & sc1 : combined1)
                        {
                            const int ti = sc1.templateIndex;
                            if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                                continue;
                            const MilliFunds tCost = templateCostFor(site1, ti, 0);
                            if (tCost <= 0 || tCost > parentBr.state.remainingFunds)
                                continue;
                            auto next1 = parentBr.state;
                            CandidateScore cSc1 = sc1;
                            bool staged1 = false;
                            bool stagedCapTr1 = false;
                            const auto & tmpl1 = m_input.templates[static_cast<std::size_t>(ti)];
                            if (tmpl1.canCapture || tmpl1.isTransporter || sc1.usedCombatTransport)
                            {
                                if (!rootWork.charge(elementaryProdEvalCost(m_input)))
                                {
                                    expandedExhausted = true;
                                    break;
                                }
                                cSc1 = quotePurchase(site1, ti, 0, next1, true, nullptr, &rootWork);
                                if (rootWork.exhausted)
                                {
                                    expandedExhausted = true;
                                    break;
                                }
                                staged1 = cSc1.utility <= 0 && canStageWave0Capper(ctx, *this, 1, site1, ti, parentBr.state, cSc1);
                                const bool stagedCombatTr1 =
                                    cSc1.utility <= 0 && canStageCombatFerryHelper(*this, site1, ti, 0, parentBr.state, cSc1);
                                stagedCapTr1 = cSc1.utility <= 0 && !stagedCombatTr1 &&
                                    canStageExactCapperFerry(ctx, *this, 1, site1, ti, parentBr.state, cSc1);
                                if (cSc1.utility <= 0 && !stagedCombatTr1 && !stagedCapTr1 && !staged1)
                                    continue;
                            }
                            advancePurchase(next1, cSc1, site1);
                            ExactRootBranch ch{std::move(next1), parentBr.orders, parentBr.orderSiteTmpl, staged1, stagedCapTr1, 2};
                            ch.orders.push_back(purchaseOrder(site1, cSc1));
                            ch.orderSiteTmpl.emplace_back(site1, ti);
                            expanded.push_back(std::move(ch));
                        }
                    }
                    if (expandedExhausted)
                    {
                        best.budgetExhausted = true;
                    }
                    else
                    {
                        expanded.push_back(ExactRootBranch{parentBr.state, parentBr.orders, parentBr.orderSiteTmpl, false, false, 2});
                        if (!expanded.empty())
                        {
                            rootBranches[brIdx] = std::move(expanded[0]);
                            for (std::size_t ei = 1; ei < expanded.size(); ++ei)
                                rootBranches.push_back(std::move(expanded[ei]));
                        }
                    }
                }
            }
            best.workUsed += rootCandWork;
            remPlanBudget = std::max<std::int64_t>(0, remPlanBudget - rootCandWork);
            const int branchCount = static_cast<int>(rootBranches.size());
            if (branchCount >= PROD_PARALLEL_EXACT_MIN_BRANCHES)
            {
                ranParallel = true;
                usedMultiBranchSplit = true;
                multiBranchRootCandWork = rootCandWork;
                std::vector<int> activeBranches;
                activeBranches.reserve(static_cast<std::size_t>(branchCount));
                for (int bIdx = 0; bIdx < branchCount; ++bIdx)
                    activeBranches.push_back(bIdx);
                std::vector<std::int64_t> prevLimits(static_cast<std::size_t>(branchCount), 0);

                finishPhase(&FastCache::ProdProfileStats::exactRootNs);
                if (!activeBranches.empty())
                    prewarmFutureSitesBeforeFreeze(*this, sites, futureSites, rootState);
                finishPhase(&FastCache::ProdProfileStats::exactPrewarmNs);

                const bool useParallelPool = exactThreads > 1 && branchCount > 1 && !detail::threadLocalInUnifiedPool();
                const int poolWorkers = useParallelPool ? std::min(exactThreads, branchCount) : 1;
                std::vector<UnifiedProductionModel> workerModels;
                workerModels.reserve(static_cast<std::size_t>(poolWorkers));
                for (int w = 0; w < poolWorkers; ++w)
                {
                    workerModels.push_back(cloneForParallelWorker());
                    Access::bindWorkerMasterReadCaches(workerModels.back(), *this);
                }

                while (!activeBranches.empty())
                {
                    if (remPlanBudget <= 0)
                    {
                        best.budgetExhausted = true;
                        break;
                    }
                    const std::size_t actCount = activeBranches.size();
                    std::vector<std::int64_t> taskBudgets(actCount, 0);
                    bool anyCanAdvance = false;
                    for (std::size_t k = 0; k < actCount; ++k)
                    {
                        taskBudgets[k] = deterministicTaskWorkShare(remPlanBudget, k, actCount);
                        if (taskBudgets[k] > prevLimits[static_cast<std::size_t>(activeBranches[k])])
                            anyCanAdvance = true;
                    }
                    if (!anyCanAdvance)
                    {
                        best.budgetExhausted = true;
                        break;
                    }
                    ProductionPlan taskInit = best;
                    taskInit.workUsed = 0;
                    taskInit.budgetExhausted = false;
                    std::vector<ProductionPlan> taskOuts(actCount, taskInit);
                    std::vector<LeaveOneOutTracker> taskLoos(actCount);
                    if (rootLoo.valid)
                    {
                        for (auto & tl : taskLoos)
                            tl.init(nSites, best.saveOnlyValue);
                    }
                    std::vector<std::int64_t> taskWorkUsed(actCount, 0);
                    std::vector<WorkerTomorrowSnapshot> taskTomorrow(actCount);
                    std::vector<WorkerCarrySnapshot> taskCarry(actCount);
                    // Dispatch richest branches first (LPT) to avoid single-thread tail while reducing in canonical k order.
                    std::vector<std::size_t> dispatchOrder(actCount);
                    std::iota(dispatchOrder.begin(), dispatchOrder.end(), 0);
                    std::ranges::sort(dispatchOrder, [&](std::size_t a, std::size_t b) {
                        const auto remA = rootBranches[static_cast<std::size_t>(activeBranches[a])].state.remainingFunds;
                        const auto remB = rootBranches[static_cast<std::size_t>(activeBranches[b])].state.remainingFunds;
                        return remA != remB ? remA > remB : a < b;
                    });
                    finishPhase(&FastCache::ProdProfileStats::exactTaskSetupNs);
                    const auto runOneTask = [&](int workerId, std::size_t k) {
                        const auto & br = rootBranches[static_cast<std::size_t>(activeBranches[k])];
                        UnifiedProductionModel & wModel = workerModels[static_cast<std::size_t>(workerId)];
                        ExactSearchCtx taskCtx = ctx;
                        taskCtx.branchWorkBudget = taskBudgets[k];
                        taskCtx.leaveOneOut = rootLoo.valid ? &taskLoos[k] : nullptr;
                        runExactSubtree(
                            taskCtx, wModel, br.startPos, br.state, br.orders, br.orderSiteTmpl,
                            br.stagedCapper, br.stagedCapTrPending, taskOuts[k], &taskWorkUsed[k]);
                        if (wModel.m_fast)
                            finalizeWorkerTaskCaches(*wModel.m_fast, taskOuts[k].budgetExhausted, taskTomorrow[k], taskCarry[k]);
                    };
                    const FastCache::StaticCache::ScopedFreeze scFreeze(m_fast->sc.get());
                    if (useParallelPool && actCount > 1)
                    {
                        const int effWorkers = std::min(poolWorkers, static_cast<int>(actCount));
                        UnifiedThreadPool::instance().parallelFor(
                            static_cast<int>(actCount), effWorkers,
                            [&](int workerId, int dIdx) { runOneTask(workerId, dispatchOrder[static_cast<std::size_t>(dIdx)]); });
                    }
                    else
                    {
                        for (const std::size_t k : dispatchOrder)
                            runOneTask(0, k);
                    }
                    finishPhase(&FastCache::ProdProfileStats::exactTaskDispatchNs);
                    ++multiBranchBatches;
                    if (multiBranchBatches == 1)
                    {
                        multiBranchFirstActCount = actCount;
                        for (std::size_t k = 0; k < actCount; ++k)
                        {
                            multiBranchMaxTaskWork = std::max(multiBranchMaxTaskWork, taskWorkUsed[k]);
                            multiBranchSumTaskWork += taskWorkUsed[k];
                        }
                    }
                    if (profOn)
                    {
                        ++m_fast->prof.exactBranchBatches;
                        m_fast->prof.exactBranchTasks += static_cast<std::int64_t>(actCount);
                    }
                    std::vector<int> stillExhausted;
                    for (std::size_t k = 0; k < actCount; ++k)
                    {
                        mergeTomorrowSnapshotIntoMaster(*m_fast, taskTomorrow[k]);
                        if (profOn)
                            m_fast->prof.exactBranchWork += taskWorkUsed[k];
                        remPlanBudget = std::max<std::int64_t>(0, remPlanBudget - taskWorkUsed[k]);
                        const int bIdx = activeBranches[k];
                        const bool taskExh = taskOuts[k].budgetExhausted;
                        taskOuts[k].budgetExhausted = false;
                        const std::int64_t savedBestWork = best.workUsed;
                        mergePlanByValue(best, taskOuts[k]);
                        best.workUsed = savedBestWork + taskWorkUsed[k];
                        ctx.seedFloor = std::max(ctx.seedFloor, best.totalValue);
                        if (taskExh)
                        {
                            prevLimits[static_cast<std::size_t>(bIdx)] = taskBudgets[k];
                            stillExhausted.push_back(bIdx);
                        }
                        else if (rootLoo.valid)
                        {
                            rootLoo.mergeFrom(taskLoos[k]);
                        }
                    }
                    for (std::size_t k = 0; k < actCount; ++k)
                        mergeCarrySnapshotIntoMaster(*m_fast, taskCarry[k]);
                    activeBranches = std::move(stillExhausted);
                    finishPhase(&FastCache::ProdProfileStats::exactTaskReductionNs);
                }
                for (auto & wm : workerModels)
                {
                    if (wm.m_fast)
                    {
                        wm.m_fast->masterTomorrowReadCache = nullptr;
                        wm.m_fast->masterCarryReadCache = nullptr;
                        wm.m_fast->masterExactPlanReadCache = nullptr;
                    }
                }
            }
            else
            {
                ranParallel = true;
                for (auto & br : rootBranches)
                {
                    if (remPlanBudget <= 0)
                    {
                        best.budgetExhausted = true;
                        break;
                    }
                    ctx.branchWorkBudget = remPlanBudget;
                    std::int64_t brWork = 0;
                    runExactSubtree(
                        ctx, *this, br.startPos, br.state, std::move(br.orders), std::move(br.orderSiteTmpl),
                        br.stagedCapper, br.stagedCapTrPending, best, &brWork);
                    ctx.seedFloor = std::max(ctx.seedFloor, best.totalValue);
                    remPlanBudget = std::max<std::int64_t>(0, remPlanBudget - brWork);
                }
            }
        }
        if (!ranParallel)
        {
            std::int64_t rootWork = 0;
            runExactSubtree(ctx, *this, 0, rootState, {}, {}, false, false, best, &rootWork);
        }
        finishPhase(&FastCache::ProdProfileStats::exactRootNs);
        mergePlanByValue(best, greedyFallback);
        if (best.budgetExhausted || multiBranchBatches > 1)
        {
            best.exactSinglePassMinBudget = std::numeric_limits<std::int64_t>::max();
        }
        else if (usedMultiBranchSplit)
        {
            const std::int64_t batchNeeded = multiBranchFirstActCount > 0
                ? std::max((multiBranchMaxTaskWork + 1) * static_cast<std::int64_t>(multiBranchFirstActCount),
                           multiBranchSumTaskWork + 1)
                : 1;
            best.exactSinglePassMinBudget =
                initialWorkUsed + multiBranchRootCandWork + multiBranchB0Work + batchNeeded;
        }
        else
        {
            best.exactSinglePassMinBudget = best.workUsed + 1;
        }

        if (m_fast && m_fast->exactSubsetPlanCache.size() >= PROD_EXACT_CACHE_MAX_ENTRIES)
        {
            m_fast->exactSubsetPlanCache.clear();
            m_fast->exactSubsetSupersetBuckets.clear();
        }
        if (!best.budgetExhausted && cacheSubsets && m_fast && !sites.empty())
        {
            const ExactSubsetPlanKey key = makeExactPlanKey(funds, projectActiveClaims, sites, claims);
            ProductionPlan cachedPlan = best;
            cachedPlan.choseSave = cachedPlan.orders.empty() && cachedPlan.saveOnlyValue > 0;
            auto & entry = m_fast->exactSubsetPlanCache[key];
            if (!entry.ready)
            {
                std::vector<int> sortedOpen(sites.begin(), sites.end());
                std::ranges::sort(sortedOpen);
                std::vector<int> sortedUsed;
                sortedUsed.reserve(cachedPlan.orders.size());
                for (const auto & ord : cachedPlan.orders)
                {
                    const int usedIdx = findSiteIndex(ord.tile, OwnerSign::Ours);
                    if (usedIdx >= 0)
                        sortedUsed.push_back(usedIdx);
                }
                std::ranges::sort(sortedUsed);
                sortedUsed.erase(std::unique(sortedUsed.begin(), sortedUsed.end()), sortedUsed.end());
                entry.plan = std::move(cachedPlan);
                entry.sortedOpenSites = std::move(sortedOpen);
                entry.sortedUsedSites = std::move(sortedUsed);
                if (rootLoo.valid)
                {
                    entry.leaveOneOut.reserve(nSites);
                    for (std::size_t p = 0; p < nSites; ++p)
                    {
                        entry.leaveOneOut.push_back({
                            sites[p], rootLoo.bestWithout[p], rootLoo.maxPrunedUb[p]});
                    }
                }
                entry.ready = true;
                const ExactSubsetSupersetBucketKey bucketKey{
                    key.funds, key.projectActiveClaims, key.claimedTurns};
                m_fast->exactSubsetSupersetBuckets[bucketKey].push_back(key);
            }
        }
    }

    void UnifiedProductionInternalAccess::mergeWorkerReadCachesIntoMaster(
        UnifiedProductionModel & master, std::span<UnifiedProductionModel> workers)
    {
        if (!master.m_fast)
            return;
        for (auto & worker : workers)
        {
            if (!worker.m_fast)
                continue;
            auto tmrw = extractWorkerTomorrowSnapshot(*worker.m_fast);
            auto carry = extractWorkerCarrySnapshot(*worker.m_fast);
            mergeTomorrowSnapshotIntoMaster(*master.m_fast, tmrw);
            mergeCarrySnapshotIntoMaster(*master.m_fast, carry);
            for (const auto & [k, v] : worker.m_fast->baseT1Cache)
                master.m_fast->baseT1Cache.try_emplace(k, v);
        }
    }

    void UnifiedProductionInternalAccess::mergeWorkerBaseT1CachesIntoMaster(
        UnifiedProductionModel & master, std::span<UnifiedProductionModel> workers)
    {
        if (!master.m_fast)
            return;
        for (auto & worker : workers)
        {
            if (!worker.m_fast)
                continue;
            for (const auto & [k, v] : worker.m_fast->baseT1Cache)
                master.m_fast->baseT1Cache.try_emplace(k, v);
        }
    }
} // namespace Coordinator
