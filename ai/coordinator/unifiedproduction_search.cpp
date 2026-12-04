#include "ai/coordinator/unifiedproduction_internal.h"
#include "ai/coordinator/unifiedteamvalue.h"
#include <QtGlobal>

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

        std::int32_t clampCarryoverPropClaim(
            const FastCache & fast, const FastCache::DynamicSnapshot & snap,
            std::int32_t horizon, std::int32_t wave, std::int32_t minMeaningfulClaim,
            std::size_t pi, std::int32_t rawC) noexcept;
        MilliFunds sumBuildableMaxCost(const FastCache * fast, std::span<const int> sites) noexcept;

        std::int32_t carryCurveClaim(const FastCache & fast, const FastCache::DynamicSnapshot & snap,
                                    std::int32_t horizon, std::int32_t wave, std::size_t property,
                                    std::int32_t claim) noexcept
        {
            const auto captureClaim = clampCarryoverPropClaim(fast, snap, horizon, wave, wave + 1, property, claim);
            if (property >= fast.indirectZoneMinMoveByProp.size())
                return captureClaim;
            const auto moveTurn = fast.indirectZoneMinMoveByProp[property];
            if (moveTurn >= UNIFIED_PROD_UNREACHABLE_TURNS)
                return captureClaim;
            const auto zoneArrival = static_cast<std::int64_t>(wave) + 1 + moveTurn + 1;
            if (zoneArrival >= horizon)
                return captureClaim;
            // A claim before the earliest zone arrival prevents every indirect denial.
            const auto zoneClaim = std::max(claim, static_cast<std::int32_t>(zoneArrival) - 1);
            return std::min(captureClaim, zoneClaim);
        }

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
                a.usedLiveCapperTrSlot >= 0 || b.usedLiveCapperTrSlot >= 0 ||
                a.usedResidualScreen || b.usedResidualScreen ||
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
            if ((Access::templateAntiAirCapable(mdl, b.templateIndex) &&
                 !Access::templateAntiAirCapable(mdl, a.templateIndex)) ||
                (Access::templateAntiSubCapable(mdl, b.templateIndex) &&
                 !Access::templateAntiSubCapable(mdl, a.templateIndex)))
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
            const bool survMatters = tB.hasWeapons || aDirectVeh || snap.frontHasOvermatchMask.any() ||
                (static_cast<std::size_t>(siteIdx) < snap.siteHasOvermatchFront.size() &&
                 snap.siteHasOvermatchFront[static_cast<std::size_t>(siteIdx)] != 0) ||
                Access::templateAntiAirCapable(mdl, b.templateIndex) ||
                Access::templateAntiSubCapable(mdl, b.templateIndex) ||
                bNaval || tB.isStealthCapable;
            if (survMatters && a.survivingCapital < b.survivingCapital)
                return false;
            if (b.role == ProductionRole::Capture)
            {
                if (tA.gridId != tB.gridId || tA.movementPoints < tB.movementPoints ||
                    tA.captureRate < tB.captureRate || a.arrivalTurns > b.arrivalTurns ||
                    !b.effectiveClaimedCoverage().empty())
                {
                    return false;
                }
                return true;
            }
            if (b.role == ProductionRole::Combat)
            {
                const auto covA = a.effectiveClaimedCoverage();
                const auto covB = b.effectiveClaimedCoverage();
                for (const auto & [eiB, fracB, stopB] : covB)
                {
                    bool coveredByA = false;
                    for (const auto & [eiA, fracA, stopA] : covA)
                    {
                        if (eiA == eiB && fracA >= fracB && stopA <= stopB)
                        {
                            coveredByA = true;
                            break;
                        }
                    }
                    if (!coveredByA)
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

        void prewarmFutureSitesBeforeFreeze(const UnifiedProductionModel & mdl, std::span<const int> futureSites)
        {
            const auto & input = Access::input(mdl);
            for (const int sIdx : futureSites)
            {
                if (sIdx < 0 || static_cast<std::size_t>(sIdx) >= input.sites.size())
                    continue;
                for (const int ti : input.sites[static_cast<std::size_t>(sIdx)].buildableTemplateIndices)
                {
                    if (ti >= 0 && static_cast<std::size_t>(ti) < input.templates.size())
                    {
                        Access::ensureSiteTmplPrecomputed(mdl, sIdx, ti);
                        Access::ensureDynSiteTmplCombat(mdl, sIdx, ti);
                    }
                }
            }
        }

        struct TomorrowEntryRef
        {
            const FastCache::TomorrowArenaKey * key{nullptr};
            MilliFunds val{0};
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
                    k.capperCount, k.antiAirCapital, k.naval, k.projectedClaims,
                    k.combatTransportSlots, k.boughtCombatTransportSlots,
                    k.boughtCapperTransportSlots, k.boughtTotalCapperTransportSlots,
                    k.boughtCombatTrSiteMask.lo, k.boughtCombatTrSiteMask.hi,
                    k.rescuedFuelMask.lo, k.rescuedFuelMask.hi,
                    k.usedLiveCapperTrSlotMask.lo, k.usedLiveCapperTrSlotMask.hi,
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

        void mergeWorkerTomorrowCache(FastCache & dst, FastCache & workerFast)
        {
            workerFast.masterTomorrowReadCache = nullptr;
            workerFast.masterCarryReadCache = nullptr;
            if (workerFast.tomorrowCache.empty() || dst.tomorrowCache.size() >= PROD_TMRW_CACHE_MAX_ENTRIES)
                return;
            std::vector<TomorrowEntryRef> sortedEntries;
            sortedEntries.reserve(workerFast.tomorrowCache.size());
            for (const auto & [wKey, wVal] : workerFast.tomorrowCache)
            {
                sortedEntries.push_back(TomorrowEntryRef{
                    &wKey, wVal,
                    resolveArenaSpan(workerFast.tomorrowSiteArena, wKey.sitesSpan),
                    resolveArenaSpan(workerFast.tomorrowQcovArena, wKey.qcovSpan),
                    resolveArenaSpan(workerFast.tomorrowClaimsArena, wKey.claimsSpan),
                    resolveArenaSpan(workerFast.tomorrowStopArena, wKey.stopSpan),
                    resolveArenaSpan(workerFast.tomorrowFrontCapArena, wKey.frontCapSpan)});
            }
            std::ranges::sort(sortedEntries, compareTomorrowEntryRef);
            for (const auto & e : sortedEntries)
            {
                if (dst.tomorrowCache.size() >= PROD_TMRW_CACHE_MAX_ENTRIES)
                    break;
                const auto & wKey = *e.key;
                const FastCache::TomorrowCacheKeyView wView{
                    wKey.startWave, wKey.tomorrowFunds,
                    wKey.directCapital, wKey.directVehicles, wKey.combatCount,
                    wKey.screenBodies, wKey.screenVehicles, wKey.indirectCount, wKey.capperCount,
                    wKey.antiAirCapital, wKey.naval, wKey.projectedClaims,
                    wKey.combatTransportSlots, wKey.boughtCombatTransportSlots,
                    wKey.boughtCapperTransportSlots, wKey.boughtTotalCapperTransportSlots,
                    wKey.boughtCombatTrSiteMask.view(), wKey.rescuedFuelMask.view(),
                    wKey.usedLiveCapperTrSlotMask.view(), wKey.absorbedE0StrikerMask.view(),
                    e.sites, e.qcov, e.claims, e.stops, e.frontCap};
                if (dst.tomorrowCache.contains(wView))
                    continue;
                FastCache::TomorrowArenaKey mKey = wKey;
                mKey.sitesSpan = appendToArena(dst.tomorrowSiteArena, e.sites);
                mKey.qcovSpan = appendToArena(dst.tomorrowQcovArena, e.qcov);
                mKey.claimsSpan = appendToArena(dst.tomorrowClaimsArena, e.claims);
                mKey.stopSpan = appendToArena(dst.tomorrowStopArena, e.stops);
                mKey.frontCapSpan = appendToArena(dst.tomorrowFrontCapArena, e.frontCap);
                dst.tomorrowCache.emplace(std::move(mKey), e.val);
            }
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
            NavalState effNaval = fast.hasOwnNavalSite ? st.naval : NavalState{};
            effNaval.stealthCapital = fast.hasAnyStealthTemplate ? st.naval.stealthCapital : 0;
            if (input.enemySubCapital <= 0 || scRef.maxOwnSubAntiSubThreshold <= 0)
                effNaval.antiSubCapital = 0;
            else
                effNaval.antiSubCapital = std::min(effNaval.antiSubCapital, scRef.maxOwnSubAntiSubThreshold);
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
                (input.enemyAirCapital > 0 && scRef.maxOwnAirAaThreshold > 0)
                    ? std::min(st.antiAirCapital, scRef.maxOwnAirAaThreshold) : 0,
                effNaval,
                fast.anyCombatTransportTemplate ? st.combatTransportSlots : 0,
                fast.anyCombatTransportTemplate ? st.boughtCombatTransportSlots : 0,
                fast.anyTransportTemplate ? st.boughtCapperTransportSlots : 0,
                fast.anyTransportTemplate ? st.boughtTotalCapperTransportSlots : 0,
                fast.anyCombatTransportTemplate ? st.boughtCombatTrSiteMask.view() : emptyMask.view(),
                input.fuelEndangeredUnits.empty() ? emptyMask.view() : st.rescuedFuelMask.view(),
                snap.totalWaitingLiveTransportSlots > 0 ? st.usedLiveCapperTrSlotMask.view() : emptyMask.view(),
                (h.spawnTurn == 0) ? st.absorbedE0StrikerMask.view() : emptyMask.view(),
                h.siteIndices,
                covBits,
                // A memo hit restores the entire winning outcome, including its claims.
                st.claims,
                stopBuf,
                frontCapSpan};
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
            k.antiAirCapital = v.antiAirCapital;
            k.naval = v.naval;
            k.combatTransportSlots = v.combatTransportSlots;
            k.boughtCombatTransportSlots = v.boughtCombatTransportSlots;
            k.boughtCapperTransportSlots = v.boughtCapperTransportSlots;
            k.boughtTotalCapperTransportSlots = v.boughtTotalCapperTransportSlots;
            k.boughtCombatTrSiteMask = DynamicBitMask::fromView(v.boughtCombatTrSiteMask);
            k.rescuedFuelMask = DynamicBitMask::fromView(v.rescuedFuelMask);
            k.usedLiveCapperTrSlotMask = DynamicBitMask::fromView(v.usedLiveCapperTrSlotMask);
            k.absorbedE0StrikerMask = DynamicBitMask::fromView(v.absorbedE0StrikerMask);
            k.sitesSpan = appendToArena(fast.greedyMemoSiteArena, v.sites);
            k.covSpan = appendToArena(fast.greedyMemoCovArena, v.covBits);
            k.claimsSpan = appendToArena(fast.greedyMemoClaimsArena, v.claims);
            k.stopSpan = appendToArena(fast.greedyMemoStopArena, v.stopTurns);
            k.frontCapSpan = appendToArena(fast.greedyMemoFrontCapArena, v.frontBoughtCap);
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

        struct LpSlopeSeg
        {
            MilliFunds dU{0};
            MilliFunds dC{1};
        };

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
            std::span<const LpSlopeSeg> carryTailBound{};
            bool hasCarryTailBound{false};
            bool hasCarryUnlock{false};
            MilliFunds carryUnlockBase{0};
            std::span<const LpSlopeSeg> carryUnlockTail{};
            bool boundsDisabled{false};
            std::int64_t & workRemaining;
            bool & budgetExhausted;
        };

        MilliFunds evalCarryTailUpperBound(const GreedySearchCtx & ctx, MilliFunds remFunds)
        {
            if (remFunds <= 0)
                return 0;
            MilliFunds ub = evalLpSlopeCeiling(ctx.carryTailBound, remFunds);
            if (ctx.hasCarryUnlock)
                ub = std::max(ub, ctx.carryUnlockBase + evalLpSlopeCeiling(ctx.carryUnlockTail, remFunds));
            return ub;
        }

        MilliFunds scoreGreedyStateValue(GreedySearchCtx & ctx, const GreedyTurnOutcome & st)
        {
            if (ctx.useCarryTail && st.remainingFunds > 0)
            {
                std::int64_t carryWork = 0;
                const MilliFunds val = st.utility + Access::evaluateWaveCarryoverLp(
                    ctx.mdl, ctx.siteIndices, st, ctx.spawnTurn + 1, ctx.projectActiveClaims, &carryWork);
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
                    committedSc = Access::quotePurchase(ctx.mdl, forcedSiteIdx, forcedTmpl, ctx.spawnTurn, out, true);
                    forcedIsStaging = canStageCombatFerryHelper(
                        ctx.mdl, forcedSiteIdx, forcedTmpl, ctx.spawnTurn, out, committedSc);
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
                    committedSc = Access::quotePurchase(ctx.mdl, forcedSiteIdx, forcedTmpl, ctx.spawnTurn, out, true);
                    if (committedSc.cost > out.remainingFunds || committedSc.utility <= 0)
                    {
                        out = ctx.emptyOut;
                        if (recordedPickCount != nullptr)
                            *recordedPickCount = 0;
                        return ctx.emptyOutScore >= 0 ? ctx.emptyOutScore : scoreGreedyStateValue(ctx, out);
                    }
                }
                Access::advancePurchase(ctx.mdl, out, committedSc, forcedSiteIdx);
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
                                sc = Access::scoreSiteTemplateIncremental(ctx.mdl, siteIdx, ti, ctx.spawnTurn, out, slot);
                            }
                        }
                        else
                        {
                            if (ctx.profOn && fast != nullptr)
                                ++fast->prof.incMiss;
                            ctx.workRemaining = std::max<std::int64_t>(
                                0, ctx.workRemaining - elementaryProdEvalCost(input));
                            sc = Access::quotePurchaseReadOnly(ctx.mdl, siteIdx, ti, ctx.spawnTurn, out);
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
                    committedSc = Access::quotePurchase(ctx.mdl, bestSiteIdx, bestCand.templateIndex, ctx.spawnTurn, out, true);
                    if (committedSc.utility <= 0)
                        break;
                }
                Access::advancePurchase(ctx.mdl, out, committedSc, bestSiteIdx);
                outChoices[static_cast<std::size_t>(bestS)] = committedSc.templateIndex;
                ctx.used[static_cast<std::size_t>(bestS)] = 1;
                usedMask.set(static_cast<std::size_t>(bestS));
                ++pickCount;
                const MilliFunds floorToBeat = std::max(bestRunScore, ctx.bestScore);
                const bool canBeatWithCarry = !ctx.hasCarryTailBound || out.remainingFunds <= 0 ||
                    out.utility + evalCarryTailUpperBound(ctx, out.remainingFunds) > floorToBeat;
                if (canBeatWithCarry)
                {
                    const MilliFunds postPickScore = scoreGreedyStateValue(ctx, out);
                    lastOutScore = postPickScore;
                    lastScoredPickCount = pickCount;
                    if (std::tie(postPickScore, out.remainingFunds, out.utility) >
                        std::tie(bestRunScore, bestRunOut.remainingFunds, bestRunOut.utility))
                    {
                        bestRunScore = postPickScore;
                        bestRunOut = out;
                        bestRunChoices = outChoices;
                    }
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

        void buildCarrySiteConcaveHull(
            MilliFunds anchorCost, MilliFunds anchorUtil,
            std::vector<FastCache::CarryoverLpSiteHullItem> & candidates,
            std::vector<FastCache::CarryoverLpSiteHullItem> & hullOut)
        {
            hullOut.clear();
            hullOut.push_back({-1, anchorCost, anchorUtil});
            if (candidates.empty())
                return;
            std::ranges::sort(candidates, [](const auto & a, const auto & b) {
                if (a.cost != b.cost)
                    return a.cost < b.cost;
                if (a.util != b.util)
                    return a.util > b.util;
                return a.tmplIdx < b.tmplIdx;
            });
            for (const auto & item : candidates)
            {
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

        MilliFunds evalCombinedLpCeiling(
            std::span<const LpSlopeSeg> todaySegs,
            std::span<const LpSlopeSeg> futureSegs,
            MilliFunds remBudget) noexcept
        {
            if (remBudget <= 0)
                return 0;
            if (futureSegs.empty())
                return evalLpSlopeCeiling(todaySegs, remBudget);
            if (todaySegs.empty())
                return evalLpSlopeCeiling(futureSegs, remBudget);
            // Merging two concave LP curves of total budget remBudget picks the steepest segments across both.
            MilliFunds rem = remBudget;
            MilliFunds total = 0;
            std::size_t i = 0;
            std::size_t j = 0;
            while (rem > 0 && (i < todaySegs.size() || j < futureSegs.size()))
            {
                const bool takeToday = j >= futureSegs.size() ||
                    (i < todaySegs.size() && steeperLpSlope(todaySegs[i], futureSegs[j]));
                const LpSlopeSeg & s = takeToday ? todaySegs[i++] : futureSegs[j++];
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
            GreedyTurnOutcome directCombat;
            GreedyTurnOutcome indirectCombat;
            GreedyTurnOutcome screenAndTr;
            GreedyTurnOutcome capperUnlocked;
        };

        void applyOptimisticCombatBoost(
            GreedyTurnOutcome & s, MilliFunds maxSpend, std::int32_t kSites, std::int32_t maxSlots,
            const DynamicBitMask & allTrSiteMask, const DynamicBitMask & allAbsorbedE0, std::size_t compCnt)
        {
            s.remainingFunds = maxSpend;
            s.directCapital += maxSpend;
            s.combatCount += kSites;
            s.antiAirCapital += maxSpend;
            s.naval.directCapital += maxSpend;
            s.naval.antiSubCapital += maxSpend;
            s.combatTransportSlots += maxSlots;
            s.boughtCombatTransportSlots += maxSlots;
            s.boughtCombatTrSiteMask = allTrSiteMask;
            s.boughtCapperTransportSlots += maxSlots;
            s.absorbedE0StrikerMask = allAbsorbedE0;
            if (compCnt > 0)
                s.frontBoughtCap.assign(compCnt, maxSpend);
        }

        OptimisticCornerStates buildOptimisticCornerStates(
            const UnifiedProductionModel & mdl, std::span<const int> sites,
            MilliFunds maxSpend, const GreedyTurnOutcome & base)
        {
            const auto & input = Access::input(mdl);
            const auto * fast = Access::fastPtr(mdl);
            const std::int32_t kSites = static_cast<std::int32_t>(sites.size());
            std::int32_t maxSlots = 0;
            DynamicBitMask allTrSiteMask = base.boughtCombatTrSiteMask;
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
            out.screenAndTr.boughtCapperTransportSlots += maxSlots;
            out.screenAndTr.boughtTotalCapperTransportSlots += maxSlots;
            out.screenAndTr.absorbedE0StrikerMask = allAbsorbedE0;
            out.capperUnlocked = out.screenAndTr;
            out.capperUnlocked.coverage.assign(input.enemies.size(), 1.0);
            return out;
        }

        std::vector<LpSlopeSeg> buildOptimisticSiteSlopeHull(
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
            std::vector<FastCache::CarryoverLpSiteHullItem> items;
            const auto & buildables = input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices;
            items.reserve(buildables.size());
            for (const int ti : buildables)
            {
                if (ti < 0 || static_cast<std::size_t>(ti) >= input.templates.size())
                    continue;
                const MilliFunds c = Access::templateCostFor(mdl, siteIdx, ti, wave);
                if (c <= 0 || c > maxSpend)
                    continue;
                const auto & tmpl = input.templates[static_cast<std::size_t>(ti)];
                MilliFunds bestU = Access::quotePurchaseReadOnly(mdl, siteIdx, ti, wave, base).utility;
                bestU = std::max(bestU, Access::quotePurchaseReadOnly(mdl, siteIdx, ti, wave, corners.directCombat).utility);
                bestU = std::max(bestU, Access::quotePurchaseReadOnly(mdl, siteIdx, ti, wave, corners.indirectCombat).utility);
                bestU = std::max(bestU, Access::quotePurchaseReadOnly(mdl, siteIdx, ti, wave, corners.screenAndTr).utility);
                if (tmpl.canCapture || tmpl.isTransporter)
                    bestU = std::max(bestU, Access::quotePurchaseReadOnly(mdl, siteIdx, ti, wave, corners.capperUnlocked).utility);
                if (hasPadE0)
                {
                    const auto e0Root = Access::computeE0PadOutcome(
                        mdl, siteIdx, ti, wave, base.coverage, base.absorbedE0StrikerMask);
                    bestU += padHoldPad + e0Root.enemyCounterLoss + e0Root.absorbedAltThreat;
                }
                if (bestU > 0)
                    items.push_back({ti, c, bestU});
            }
            std::vector<FastCache::CarryoverLpSiteHullItem> hull;
            buildCarrySiteConcaveHull(0, 0, items, hull);
            return hullToSlopeSegments(hull);
        }

        bool carryBankMayUnlock(const ProductionModelInput & input, std::int32_t firstWave,
                                MilliFunds maxBuildableCost) noexcept
        {
            if (maxBuildableCost <= 0 || static_cast<std::int64_t>(firstWave) + 1 >= static_cast<std::int64_t>(input.horizonTurns) - 1)
                return false;
            const auto minimumIncome = [&](std::int32_t wave) -> __int128 {
                const MilliFunds repair = wave == 2 ? input.wave2RepairBill : 0;
                return std::max<__int128>(0, static_cast<__int128>(input.nextTurnIncome) - repair);
            };
            // Property claims only add income. A banking plan stops before testing
            // an unlock once the income-only bank reaches the existing stop threshold.
            return minimumIncome(firstWave) + minimumIncome(firstWave + 1) < maxBuildableCost;
        }

        bool incomeFundsAllFutureSites(const UnifiedProductionModel & model,
                                       std::span<const int> sites, std::int32_t firstWave)
        {
            const auto * fast = Access::fastPtr(model);
            if (fast == nullptr || fast->sitePrices == nullptr)
                return false;
            const auto & input = Access::input(model);
            const MilliFunds repair = firstWave <= 2 && input.horizonTurns > 3
                ? std::max<MilliFunds>(0, input.wave2RepairBill) : 0;
            __int128 funds = std::max<__int128>(0, static_cast<__int128>(input.nextTurnIncome) - repair);
            for (const int site : sites)
            {
                if (site < 0 || static_cast<std::size_t>(site) >= fast->sitePrices->size())
                    return false;
                funds -= (*fast->sitePrices)[static_cast<std::size_t>(site)].maxFutureBuildCost;
                if (funds < 0)
                    return false;
            }
            // A slope segment ends at the sum of the current purchase costs.
            // Income covers that sum, so extra carry cannot fund any segment.
            return true;
        }

        std::vector<LpSlopeSeg> dropLeadingSlopeCapacity(
            std::span<const LpSlopeSeg> segs, MilliFunds leadBudget, MilliFunds & baseCeilingOut)
        {
            baseCeilingOut = 0;
            if (segs.empty())
                return {};
            if (leadBudget <= 0)
                return std::vector<LpSlopeSeg>(segs.begin(), segs.end());
            std::vector<LpSlopeSeg> tail;
            tail.reserve(segs.size());
            MilliFunds rem = leadBudget;
            for (std::size_t i = 0; i < segs.size(); ++i)
            {
                const auto & s = segs[i];
                if (rem <= 0)
                {
                    tail.push_back(s);
                    continue;
                }
                if (rem >= s.dC)
                {
                    baseCeilingOut += s.dU;
                    rem -= s.dC;
                    continue;
                }
                const MilliFunds partU = static_cast<MilliFunds>(
                    (static_cast<__int128>(rem) * s.dU + s.dC - 1) / s.dC);
                baseCeilingOut += partU;
                const MilliFunds remC = s.dC - rem;
                const MilliFunds remU = static_cast<MilliFunds>(
                    (static_cast<__int128>(remC) * s.dU + s.dC - 1) / s.dC);
                if (remC > 0 && remU > 0)
                    tail.push_back({remU, remC});
                rem = 0;
            }
            return tail;
        }

        std::vector<LpSlopeSeg> replicateSlopeSegmentsUpToBudget(
            std::span<const LpSlopeSeg> segs, std::int32_t copies, MilliFunds maxBudget)
        {
            if (segs.empty() || copies <= 0 || maxBudget <= 0)
                return {};
            std::vector<LpSlopeSeg> out;
            out.reserve(segs.size());
            MilliFunds accCap = 0;
            for (const auto & s : segs)
            {
                if (accCap >= maxBudget)
                    break;
                const __int128 scaledU128 = static_cast<__int128>(s.dU) * copies;
                const __int128 scaledC128 = static_cast<__int128>(s.dC) * copies;
                if (scaledC128 <= static_cast<__int128>(maxBudget - accCap) &&
                    scaledU128 <= static_cast<__int128>(std::numeric_limits<MilliFunds>::max()))
                {
                    const MilliFunds dU = static_cast<MilliFunds>(scaledU128);
                    const MilliFunds dC = static_cast<MilliFunds>(scaledC128);
                    out.push_back({dU, dC});
                    accCap += dC;
                }
                else
                {
                    const MilliFunds remC = maxBudget - accCap;
                    const MilliFunds remU = static_cast<MilliFunds>(
                        (static_cast<__int128>(remC) * s.dU + s.dC - 1) / s.dC);
                    if (remC > 0 && remU > 0)
                        out.push_back({remU, remC});
                    break;
                }
            }
            return out;
        }

        std::vector<LpSlopeSeg> buildWaveSitesSlopeHull(
            const UnifiedProductionModel & mdl, std::span<const int> waveSites,
            std::int32_t wave, MilliFunds maxSpend, const GreedyTurnOutcome & base)
        {
            if (waveSites.empty() || maxSpend <= 0)
                return {};
            const auto corners = buildOptimisticCornerStates(mdl, waveSites, maxSpend, base);
            std::vector<LpSlopeSeg> merged;
            for (const int sIdx : waveSites)
            {
                const auto siteSegs = buildOptimisticSiteSlopeHull(mdl, sIdx, wave, maxSpend, base, corners);
                if (!siteSegs.empty())
                    merged = mergeTwoSlopeLists(merged, siteSegs);
            }
            return merged;
        }

        std::vector<LpSlopeSeg> unpackCachedSlopePairs(std::span<const std::pair<MilliFunds, MilliFunds>> pairs)
        {
            std::vector<LpSlopeSeg> out;
            out.reserve(pairs.size());
            for (const auto & [dU, dC] : pairs)
                out.push_back({dU, dC});
            return out;
        }

        void ensureCachedFutureWaveSlopes(const UnifiedProductionModel & mdl, std::span<const int> allOwnSites)
        {
            auto * fast = Access::fastPtr(mdl);
            if (fast == nullptr || fast->cachedBoundFutureReady)
                return;
            const auto & input = Access::input(mdl);
            if (allOwnSites.empty() || input.horizonTurns <= 2)
            {
                fast->cachedBoundFutureReady = true;
                return;
            }
            const MilliFunds sumMaxCost = sumBuildableMaxCost(fast, allOwnSites);
            MilliFunds maxIncomeBound = std::max<MilliFunds>(0, input.currentFunds) + std::max<MilliFunds>(0, input.nextTurnIncome);
            for (const auto & prop : input.properties)
            {
                if (!prop.blocked && prop.income > 0)
                    maxIncomeBound += prop.income;
            }
            const MilliFunds fullSpendCap = std::max<MilliFunds>(sumMaxCost * 2, sumMaxCost + maxIncomeBound);
            const auto baseCov = Access::buildInitialCoverage(mdl);
            const auto baseClaims = Access::buildClaimedTurns(mdl, {});
            const auto rootBase = Access::initialProductionState(mdl, fullSpendCap, baseCov, baseClaims);
            const auto w1 = buildWaveSitesSlopeHull(mdl, allOwnSites, 1, fullSpendCap, rootBase);
            fast->cachedOptWave1Slopes.clear();
            fast->cachedOptWave1Slopes.reserve(w1.size());
            for (const auto & s : w1)
                fast->cachedOptWave1Slopes.emplace_back(s.dU, s.dC);
            fast->cachedOptWave2Slopes.clear();
            if (input.horizonTurns > MIN_HORIZON_FOR_WAVE2_SPAWN)
            {
                const auto w2 = buildWaveSitesSlopeHull(mdl, allOwnSites, 2, fullSpendCap, rootBase);
                fast->cachedOptWave2Slopes.reserve(w2.size());
                for (const auto & s : w2)
                    fast->cachedOptWave2Slopes.emplace_back(s.dU, s.dC);
            }
            fast->cachedBoundFutureReady = true;
        }

        void runSingleTurnExactMckpVisit(
            GreedySearchCtx & ctx, std::size_t pos, const GreedyTurnOutcome & state,
            std::span<const std::vector<LpSlopeSeg>> suffixTodaySlopes,
            MilliFunds carryFutureBase, std::span<const LpSlopeSeg> carryFutureTail,
            bool hasCarryUnlock, MilliFunds carryUnlockBase, std::span<const LpSlopeSeg> carryUnlockTail,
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
            if (!ctx.boundsDisabled && exactBestScore >= 0)
            {
                MilliFunds ubRem = carryFutureBase +
                    evalCombinedLpCeiling(suffixTodaySlopes[pos], carryFutureTail, state.remainingFunds);
                if (hasCarryUnlock && state.remainingFunds > 0)
                {
                    ubRem = std::max(
                        ubRem,
                        carryUnlockBase + evalCombinedLpCeiling(suffixTodaySlopes[pos], carryUnlockTail, state.remainingFunds));
                }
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
                        committed = Access::quotePurchase(ctx.mdl, siteIdx, ti, ctx.spawnTurn, next, true);
                        if (committed.utility <= 0 &&
                            !canStageCombatFerryHelper(ctx.mdl, siteIdx, ti, ctx.spawnTurn, state, committed))
                        {
                            continue;
                        }
                    }
                    Access::advancePurchase(ctx.mdl, next, committed, siteIdx);
                    runSingleTurnExactMckpVisit(
                        ctx, pos + 1, next, suffixTodaySlopes, carryFutureBase, carryFutureTail,
                        hasCarryUnlock, carryUnlockBase, carryUnlockTail, exactBest, exactBestScore);
                }
            }
            runSingleTurnExactMckpVisit(
                ctx, pos + 1, state, suffixTodaySlopes, carryFutureBase, carryFutureTail,
                hasCarryUnlock, carryUnlockBase, carryUnlockTail, exactBest, exactBestScore);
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
            MilliFunds carryFutureBase = 0;
            std::vector<LpSlopeSeg> carryFutureTail;
            bool hasCarryUnlock = false;
            MilliFunds carryUnlockBase = 0;
            std::vector<LpSlopeSeg> carryUnlockTail;
            if (!ctx.boundsDisabled)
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
                if (ctx.useCarryTail)
                {
                    if (ctx.hasCarryTailBound)
                    {
                        carryFutureTail.assign(ctx.carryTailBound.begin(), ctx.carryTailBound.end());
                        hasCarryUnlock = ctx.hasCarryUnlock;
                        carryUnlockBase = ctx.carryUnlockBase;
                        carryUnlockTail.assign(ctx.carryUnlockTail.begin(), ctx.carryUnlockTail.end());
                    }
                    else
                    {
                        const auto & input = Access::input(ctx.mdl);
                        const FastCache * fastPtr = Access::fastPtr(ctx.mdl);
                        const std::int32_t nextW = ctx.spawnTurn + 1;
                        const std::int32_t remWaves = std::max<std::int32_t>(1, input.horizonTurns - 1 - nextW);
                        const MilliFunds sumMaxCost = sumBuildableMaxCost(fastPtr, ctx.siteIndices);
                        const auto nextSlopes = buildWaveSitesSlopeHull(
                            ctx.mdl, ctx.siteIndices, nextW,
                            sumMaxCost + ctx.emptyOut.remainingFunds, ctx.emptyOut);
                        carryFutureTail = replicateSlopeSegmentsUpToBudget(
                            nextSlopes, remWaves, ctx.emptyOut.remainingFunds);
                        const MilliFunds maxSingleCost = fastPtr != nullptr ? fastPtr->maxOwnBuildableCost : 0;
                        if (carryBankMayUnlock(input, nextW, maxSingleCost))
                        {
                            hasCarryUnlock = true;
                            carryUnlockTail = dropLeadingSlopeCapacity(nextSlopes, maxSingleCost, carryUnlockBase);
                        }
                    }
                }
            }
            runSingleTurnExactMckpVisit(
                ctx, 0, ctx.emptyOut, suffixTodaySlopes, carryFutureBase, carryFutureTail,
                hasCarryUnlock, carryUnlockBase, carryUnlockTail, exactBest, exactBestScore);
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

        struct CarrySlopeBuilder
        {
            const UnifiedProductionModel & mdl;
            std::span<const int> allOwnSites;
            std::int32_t wave{0};
            FastCache * fast{nullptr};
            FastCache::CarryoverLpCurve & curve;
            const GreedyTurnOutcome & initState;
            std::vector<GreedyTurnOutcome> & prefixState;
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
            std::int64_t * workUsedOut{nullptr};

            void chargeOneEval() noexcept
            {
                if (workUsedOut != nullptr)
                    *workUsedOut += elementaryProdEvalCost(Access::input(mdl));
            }

            void updatePrefixFrom(std::size_t startIdx)
            {
                const std::size_t siteCount = allOwnSites.size();
                for (std::size_t j = startIdx; j < siteCount; ++j)
                {
                    prefixState[j + 1] = prefixState[j];
                    if (curve.curTmpl[j] >= 0)
                    {
                        chargeOneEval();
                        const CandidateScore sc =
                            Access::quotePurchase(mdl, allOwnSites[j], curve.curTmpl[j], wave, prefixState[j + 1], true);
                        Access::advancePurchase(mdl, prefixState[j + 1], sc, allOwnSites[j]);
                    }
                }
            }

            void replayWithout(std::size_t excludedIdx)
            {
                const std::size_t siteCount = allOwnSites.size();
                replayBuf = prefixState[excludedIdx];
                for (std::size_t j = excludedIdx + 1; j < siteCount; ++j)
                {
                    if (curve.curTmpl[j] < 0)
                        continue;
                    chargeOneEval();
                    const CandidateScore sc = Access::quotePurchase(mdl, allOwnSites[j], curve.curTmpl[j], wave, replayBuf, true);
                    Access::advancePurchase(mdl, replayBuf, sc, allOwnSites[j]);
                }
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

            void ensureScratchReady()
            {
                if (scratchReady)
                    return;
                const auto & input = Access::input(mdl);
                const std::size_t siteCount = allOwnSites.size();
                updatePrefixFrom(0);
                if (fast != nullptr)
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
            }

            void buildSiteHullAt(std::size_t k, const IncrementalDirtyFlags * optCurDiff)
            {
                const auto & input = Access::input(mdl);
                const std::size_t siteCount = allOwnSites.size();
                const std::size_t tmplCount = input.templates.size();
                const int site = allOwnSites[k];
                if (fast != nullptr && static_cast<std::size_t>(site) < fast->siteMaxBuildableCost.size() &&
                    curve.curCost[k] >= fast->siteMaxBuildableCost[static_cast<std::size_t>(site)])
                {
                    ++siteHullGen[k];
                    curve.siteHulls[k].clear();
                    curve.siteHullPos[k] = 1;
                    return;
                }
                const auto & buildables = input.sites[static_cast<std::size_t>(site)].buildableTemplateIndices;
                const GreedyTurnOutcome & curState = prefixState[siteCount];
                const GreedyTurnOutcome * baseForK = nullptr;
                if (curve.curTmpl[k] < 0)
                    baseForK = &curState;
                else if (curve.activeSiteCount <= 1)
                    baseForK = &initState;
                else if (static_cast<int>(k) >= lastActiveSite)
                    baseForK = &prefixState[k];
                else
                {
                    replayWithout(k);
                    baseForK = &replayBuf;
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
                        for (std::size_t bi = 0; bi < buildables.size(); ++bi)
                        {
                            const int ti = buildables[bi];
                            if (ti < 0 || ti >= static_cast<int>(tmplCount) ||
                                Access::templateCostFor(mdl, site, ti, wave) <= curve.curCost[k])
                            {
                                continue;
                            }
                            const std::uint8_t clr = Access::dirtyComponentMask(mdl, site, ti, wave, localDiff, bMask);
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
                        return;
                    const bool prevSkip = fast->skipClaimedCopy;
                    fast->skipClaimedCopy = true;
                    for (std::size_t bi = 0; bi < buildables.size(); ++bi)
                    {
                        const int ti = buildables[bi];
                        if (ti < 0 || ti >= static_cast<int>(tmplCount))
                            continue;
                        const MilliFunds c = Access::templateCostFor(mdl, site, ti, wave);
                        if (c <= curve.curCost[k])
                            continue;
                        auto & slot = siteSlots[k][bi];
                        if (slot.validMask != CachedTemplateScore::VALID_ALL)
                        {
                            chargeOneEval();
                            Access::scoreSiteTemplateIncremental(mdl, site, ti, wave, *baseForK, slot);
                        }
                        if (slot.finalized.utility > curve.curUtil[k])
                            candBuf.push_back({ti, c, slot.finalized.utility});
                    }
                    fast->skipClaimedCopy = prevSkip;
                }
                else
                {
                    for (const int ti : buildables)
                    {
                        if (ti < 0 || ti >= static_cast<int>(tmplCount))
                            continue;
                        const MilliFunds c = Access::templateCostFor(mdl, site, ti, wave);
                        if (c <= curve.curCost[k])
                            continue;
                        chargeOneEval();
                        const MilliFunds u = Access::quotePurchaseReadOnly(mdl, site, ti, wave, *baseForK).utility;
                        if (u > curve.curUtil[k])
                            candBuf.push_back({ti, c, u});
                    }
                }
                ++siteHullGen[k];
                curve.siteHullPos[k] = 1;
                buildCarrySiteConcaveHull(curve.curCost[k], curve.curUtil[k], candBuf, curve.siteHulls[k]);
                pushSiteHead(k);
            }
        };

        const FastCache::CarryoverLpCurve & ensureWaveCarryoverCurve(
            const UnifiedProductionModel & mdl, std::span<const int> allOwnSites,
            const GreedyTurnOutcome & postWave, std::int32_t wave, MilliFunds targetFunds,
            bool projectActiveClaims, FastCache::CarryoverLpCurve & localCurve,
            std::int64_t * workUsedOut = nullptr)
        {
            const auto & input = Access::input(mdl);
            FastCache * fast = const_cast<FastCache *>(&Access::fast(mdl));
            const bool profOn = fast != nullptr && fast->prof.enabled;
            const std::size_t siteCount = allOwnSites.size();
            FastCache::CarryoverLpCurve * curvePtr = &localCurve;
            if (fast != nullptr)
            {
                const auto & sc = *fast->sc;
                const auto & snap = fast->snap();
                const std::int32_t horizon = input.horizonTurns;
                const std::int32_t baseDirectVeh = Access::effectiveDirectVehicles(mdl);
                const MilliFunds anchor = (input.friendlyDirectCapital > 0 && baseDirectVeh > 0)
                    ? std::max(std::max<MilliFunds>(1, input.friendlyDirectCapital / baseDirectVeh),
                               sc.maxOwnMinDirectVehicleCost)
                    : (2 * fast->maxOwnBuildableCost);
                const std::int32_t kMax = static_cast<std::int32_t>(siteCount);
                const __int128 c1 = static_cast<__int128>(anchor) * static_cast<__int128>(postWave.directVehicles + kMax);
                const __int128 maxIndReq = std::max(fast->maxOwnBuildableCost, fast->groundSimulEnemyDirectCap);
                const __int128 c2 = maxIndReq * static_cast<__int128>(postWave.indirectCount + kMax + 1);
                const __int128 c3 = static_cast<__int128>(fast->maxOwnBuildableCost) * 2;
                const __int128 sat128 = std::max<__int128>({c1, c2, c3, 1});
                const MilliFunds satDirectCap = sat128 > static_cast<__int128>(std::numeric_limits<MilliFunds>::max())
                    ? std::numeric_limits<MilliFunds>::max() : static_cast<MilliFunds>(sat128);
                const MilliFunds effDirectCap = std::min(postWave.directCapital, satDirectCap);
                const MilliFunds effAntiAir = (input.enemyAirCapital > 0 && sc.maxOwnAirAaThreshold > 0)
                    ? std::min(postWave.antiAirCapital, sc.maxOwnAirAaThreshold) : 0;
                NavalState effNaval = fast->hasOwnNavalSite ? postWave.naval : NavalState{};
                effNaval.stealthCapital = fast->hasAnyStealthTemplate ? postWave.naval.stealthCapital : 0;
                if (input.enemySubCapital <= 0 || sc.maxOwnSubAntiSubThreshold <= 0)
                    effNaval.antiSubCapital = 0;
                else
                    effNaval.antiSubCapital = std::min(effNaval.antiSubCapital, sc.maxOwnSubAntiSubThreshold);
                const std::int32_t hasCombatFlag =
                    (postWave.directCapital > 0 || postWave.combatCount > 0 || input.totalFriendlyCombatCapital > 0) ? 1 : 0;
                const std::int32_t effCapperCount =
                    (fast->anyTransportTemplate || snap.totalWaitingLiveTransportSlots > 0) ? postWave.capperCount : 0;
                const std::size_t carryWaveBkt = static_cast<std::size_t>(
                    std::clamp<std::int32_t>(wave, 0, static_cast<std::int32_t>(PROD_WAVE_BUCKETS - 1)));
                const auto & waveCovEnemies = snap.ownCovRelevantEnemiesByWave[carryWaveBkt];
                const auto & waveStopEnemies = snap.ownStopRelevantEnemiesByWave[carryWaveBkt];
                auto & covBits = fast->scratchCoverageBits;
                covBits.resize(waveCovEnemies.size());
                for (std::size_t i = 0; i < waveCovEnemies.size(); ++i)
                {
                    const std::size_t ei = waveCovEnemies[i];
                    const double c = (ei < postWave.coverage.size() && postWave.coverage[ei] > 0.0) ? postWave.coverage[ei] : 0.0;
                    covBits[i] = std::bit_cast<std::uint64_t>(c);
                }
                auto & activeClaims = fast->scratchWaveClaims;
                if (projectActiveClaims)
                {
                    activeClaims.resize(fast->futureMemoClaimProps.size());
                    for (std::size_t i = 0; i < fast->futureMemoClaimProps.size(); ++i)
                    {
                        const std::size_t pi = static_cast<std::size_t>(fast->futureMemoClaimProps[i]);
                        const std::int32_t rawC = pi < postWave.claims.size() ? postWave.claims[pi] : horizon;
                        activeClaims[i] = carryCurveClaim(*fast, snap, horizon, wave, pi, rawC);
                    }
                }
                else
                {
                    activeClaims.resize(postWave.claims.size());
                    for (std::size_t i = 0; i < postWave.claims.size(); ++i)
                        activeClaims[i] = carryCurveClaim(*fast, snap, horizon, wave, i, postWave.claims[i]);
                }
                const auto & threat = Access::enemyPerTurnThreat(mdl);
                auto & stopBuf = fast->scratchStopTurns;
                stopBuf.resize(waveStopEnemies.size());
                for (std::size_t i = 0; i < waveStopEnemies.size(); ++i)
                {
                    const std::size_t ei = waveStopEnemies[i];
                    const double c = ei < postWave.coverage.size() ? postWave.coverage[ei] : 0.0;
                    const bool hasThreat = ei < threat.size() && threat[ei] > 0;
                    stopBuf[i] = (c > 0.0 && hasThreat && ei < postWave.threatStopTurns.size())
                        ? postWave.threatStopTurns[ei] : horizon;
                }
                static const DynamicBitMask emptyCarryMask;
                const std::span<const MilliFunds> frontCapSpan{};
                const FastCache::CarryoverLpKeyView view{
                    wave,
                    effDirectCap,
                    postWave.directVehicles,
                    hasCombatFlag,
                    postWave.screens.additionalBodies,
                    postWave.screens.assignedVehicles,
                    postWave.indirectCount,
                    effCapperCount,
                    effAntiAir,
                    effNaval,
                    projectActiveClaims,
                    fast->anyCombatTransportTemplate ? postWave.combatTransportSlots : 0,
                    fast->anyCombatTransportTemplate ? postWave.boughtCombatTransportSlots : 0,
                    fast->anyTransportTemplate ? postWave.boughtCapperTransportSlots : 0,
                    fast->anyTransportTemplate ? postWave.boughtTotalCapperTransportSlots : 0,
                    fast->anyCombatTransportTemplate ? postWave.boughtCombatTrSiteMask.view() : emptyCarryMask.view(),
                    input.fuelEndangeredUnits.empty() ? emptyCarryMask.view() : postWave.rescuedFuelMask.view(),
                    snap.totalWaitingLiveTransportSlots > 0 ? postWave.usedLiveCapperTrSlotMask.view() : emptyCarryMask.view(),
                    (wave == 0) ? postWave.absorbedE0StrikerMask.view() : emptyCarryMask.view(),
                    allOwnSites,
                    covBits,
                    activeClaims,
                    stopBuf,
                    frontCapSpan};
                auto it = fast->carryoverLpCache.find(view);
                if (it == fast->carryoverLpCache.end() && fast->masterCarryReadCache != nullptr)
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
                    key.antiAirCapital = view.antiAirCapital;
                    key.naval = view.naval;
                    key.projectedClaims = view.projectedClaims;
                    key.combatTransportSlots = view.combatTransportSlots;
                    key.boughtCombatTransportSlots = view.boughtCombatTransportSlots;
                    key.boughtCapperTransportSlots = view.boughtCapperTransportSlots;
                    key.boughtTotalCapperTransportSlots = view.boughtTotalCapperTransportSlots;
                    key.boughtCombatTrSiteMask = DynamicBitMask::fromView(view.boughtCombatTrSiteMask);
                    key.rescuedFuelMask = DynamicBitMask::fromView(view.rescuedFuelMask);
                    key.usedLiveCapperTrSlotMask = DynamicBitMask::fromView(view.usedLiveCapperTrSlotMask);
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
                initState.utility = 0;
                initState.remainingFunds = targetFunds;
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
                CarrySlopeBuilder builder{
                    mdl, allOwnSites, wave, fast, curve, initState,
                    prefixState,
                    fast != nullptr ? fast->scratchCarryReplay : localReplay,
                    fast != nullptr ? fast->scratchCarrySlots : localSlots,
                    fast != nullptr ? fast->scratchCarryHasPrevBase : localHasPrevBase,
                    fast != nullptr ? fast->scratchCarryPrevWasCur : localPrevWasCur,
                    fast != nullptr ? fast->scratchCarryPrevBase : localPrevBase,
                    fast != nullptr ? fast->scratchCarryPrevCurState : localPrevCurState,
                    {}, std::vector<std::uint32_t>(siteCount, 0), {}, -1, false, false, workUsedOut};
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
                    builder.ensureScratchReady();
                    for (std::size_t k = 0; k < siteCount; ++k)
                        builder.buildSiteHullAt(k, nullptr);
                }
                else if (curve.pendingRepriceSite.has_value())
                {
                    // The previous budget stopped after this choice. Reprice its
                    // peers against the committed prefix before extending the curve.
                    const std::size_t chosenSite = *curve.pendingRepriceSite;
                    builder.ensureScratchReady();
                    for (std::size_t k = 0; k < siteCount; ++k)
                    {
                        if (k == chosenSite)
                            builder.pushSiteHead(k);
                        else
                            builder.buildSiteHullAt(k, nullptr);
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
                    const MilliFunds bestDU = chosen.util - curve.curUtil[bk];
                    const MilliFunds nextSpent = curve.spent + bestDC;
                    curve.segments.push_back({curve.spent, nextSpent, bestDU, bestDC, chosen.cost});
                    if (curve.curTmpl[bk] < 0)
                        ++curve.activeSiteCount;
                    curve.curTmpl[bk] = chosen.tmplIdx;
                    curve.curCost[bk] = chosen.cost;
                    curve.curUtil[bk] = chosen.util;
                    curve.spent = nextSpent;
                    curve.solvedUpTo = nextSpent;
                    if (nextSpent >= targetFunds)
                    {
                        curve.pendingRepriceSite = bk;
                        break;
                    }
                    builder.pushSiteHead(bk);
                    builder.ensureScratchReady();
                    if (fast != nullptr)
                    {
                        builder.prevCurState = prefixState[siteCount];
                        builder.hasPrevCurState = true;
                        if (builder.sitePrevWasCur[bk] != 0)
                        {
                            builder.prevActiveBase[bk] = builder.prevCurState;
                            builder.sitePrevWasCur[bk] = 0;
                        }
                    }
                    if (bestK > builder.lastActiveSite)
                        builder.lastActiveSite = bestK;
                    builder.updatePrefixFrom(bk);
                    const IncrementalDirtyFlags curDiff =
                        (fast != nullptr && builder.hasPrevCurState)
                            ? Access::computeStateDiff(mdl, builder.prevCurState, prefixState[siteCount])
                            : IncrementalDirtyFlags{};
                    for (std::size_t k = 0; k < siteCount; ++k)
                    {
                        if (k != bk)
                            builder.buildSiteHullAt(k, builder.hasPrevCurState ? &curDiff : nullptr);
                    }
                }
            }
            return curve;
        }

        std::pair<MilliFunds, MilliFunds> evalCarryWaveStep(
            const UnifiedProductionModel & mdl, std::span<const int> allOwnSites,
            const GreedyTurnOutcome & postWave, std::int32_t wave,
            MilliFunds baseFunds, MilliFunds availFunds, bool projectActiveClaims,
            std::int64_t * workUsedOut = nullptr)
        {
            if (availFunds <= baseFunds || wave >= Access::input(mdl).horizonTurns - 1)
                return {0, 0};
            FastCache::CarryoverLpCurve localCurve;
            const auto & curve = ensureWaveCarryoverCurve(
                mdl, allOwnSites, postWave, wave, availFunds, projectActiveClaims, localCurve, workUsedOut);
            MilliFunds gain = 0;
            MilliFunds spent = 0;
            for (const auto & seg : curve.segments)
            {
                if (seg.spentLo >= availFunds || seg.spentHi > availFunds)
                    break;
                const MilliFunds lo = std::max(seg.spentLo, baseFunds);
                if (seg.spentHi > lo)
                {
                    spent += (seg.spentHi - lo);
                    gain += static_cast<MilliFunds>(
                        (static_cast<__int128>(seg.spentHi - lo) * seg.dU) / seg.dC);
                }
            }
            return {gain, spent};
        }

        enum class SpawnCanonTier : std::uint8_t
        {
            Transport = 0,
            Direct = 1,
            Capper = 2,
            Indirect = 3,
            Other = 4
        };

        std::int32_t clampCarryoverPropClaim(
            const FastCache & fast, const FastCache::DynamicSnapshot & snap,
            std::int32_t horizon, std::int32_t wave, std::int32_t minMeaningfulClaim,
            std::size_t pi, std::int32_t rawC) noexcept
        {
            if (snap.totalWaitingLiveTransportSlots > 0 ||
                (pi < snap.propIsGuardedFerry.size() && snap.propIsGuardedFerry[pi] != 0))
            {
                return std::max(rawC, minMeaningfulClaim);
            }
            std::int32_t bestFin = UNIFIED_PROD_UNREACHABLE_TURNS;
            if (pi < fast.ownSiteCapperWalkFloorBase.size() &&
                fast.ownSiteCapperWalkFloorBase[pi] < UNIFIED_PROD_UNREACHABLE_TURNS)
            {
                bestFin = std::min(bestFin, wave + fast.ownSiteCapperWalkFloorBase[pi]);
            }
            if (fast.anyTransportTemplate && pi < snap.minCapperFerryArrive.size() &&
                snap.minCapperFerryArrive[pi] < UNIFIED_PROD_UNREACHABLE_TURNS)
            {
                bestFin = std::min(bestFin, wave + snap.minCapperFerryArrive[pi] + 1);
            }
            const std::int32_t floorT = bestFin < UNIFIED_PROD_UNREACHABLE_TURNS
                ? std::clamp<std::int32_t>(bestFin, minMeaningfulClaim, horizon) : horizon;
            return std::max(rawC, floorT);
        }

        SpawnCanonTier spawnCanonTierOf(const ProductionUnitTemplate & t) noexcept
        {
            if (t.isTransporter && !t.canCapture)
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
            std::size_t nRootTmpls, const std::vector<std::pair<int, int>> & localOrderSiteTmpl,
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
            std::vector<std::vector<LpSlopeSeg>> siteSlopeHulls;
            std::vector<std::vector<LpSlopeSeg>> suffixSlopeHulls;
            MilliFunds seqFutureBase{0};
            std::vector<LpSlopeSeg> seqFutureTail;
            bool hasUnlockBranch{false};
            MilliFunds unlockFutureBase{0};
            std::vector<LpSlopeSeg> unlockFutureTail;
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
            return ctx.laterMinEmbarkCapperCost[pos + 1] <= st.remainingFunds - trCost;
        }

        bool canStageWave0Capper(const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
                                 std::size_t pos, int siteIdx, int tmplIdx,
                                 const GreedyTurnOutcome & st, const CandidateScore & sc)
        {
            const auto & input = Access::input(mdl);
            const auto & fast = Access::fast(mdl);
            const auto & snap = fast.snap();
            if (!snap.transportTablesReady || !fast.anyTransportTemplate ||
                pos + 1 >= ctx.laterSiteHasCapperTransport.size() || ctx.laterSiteHasCapperTransport[pos + 1] == 0 ||
                sc.survivingCapital <= 0 || st.boughtCapperTransportSlots > 0 ||
                !input.templates[static_cast<std::size_t>(tmplIdx)].canCapture)
            {
                return false;
            }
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
            std::vector<CandidateScore> stagedTransports;
            std::optional<CandidateScore> cheapestStagedCapper;
            for (std::size_t bi = 0; bi < siteInfo.buildableTemplateIndices.size(); ++bi)
            {
                const int ti = siteInfo.buildableTemplateIndices[bi];
                if (ti < 0 || ti >= static_cast<int>(input.templates.size()))
                    continue;
                if (Access::templateCostFor(mdl, siteIdx, ti, 0) > st.remainingFunds)
                    continue;
                const bool slotCached = incSlots != nullptr && (*incSlots)[bi].validMask == CachedTemplateScore::VALID_ALL;
                if (!slotCached)
                    workSpent += elementaryProdEvalCost(input);
                const CandidateScore sc = incSlots != nullptr
                    ? Access::scoreSiteTemplateIncremental(mdl, siteIdx, ti, 0, st, (*incSlots)[bi])
                    : Access::quotePurchaseReadOnly(mdl, siteIdx, ti, 0, st);
                if (sc.utility > 0)
                    scored.push_back(sc);
                else if (canStageCombatFerryHelper(mdl, siteIdx, ti, 0, st, sc) ||
                         canStageExactCapperFerry(ctx, mdl, pos, siteIdx, ti, st, sc))
                    stagedTransports.push_back(sc);
                else if (canStageWave0Capper(ctx, mdl, pos, siteIdx, ti, st, sc) &&
                         (!cheapestStagedCapper.has_value() || sc.cost < cheapestStagedCapper->cost))
                {
                    cheapestStagedCapper = sc;
                }
            }
            auto combined = sortedPositiveCandidates(std::move(scored));
            pruneExactDominatedCandidates(mdl, siteIdx, combined);
            sortCandidatesByEfficiency(combined);
            if (!stagedTransports.empty())
            {
                std::ranges::sort(stagedTransports, [&](const CandidateScore & a, const CandidateScore & b) {
                    const std::int32_t capA = input.templates[static_cast<std::size_t>(a.templateIndex)].loadingPlace;
                    const std::int32_t capB = input.templates[static_cast<std::size_t>(b.templateIndex)].loadingPlace;
                    return std::tuple{a.cost, -capA, a.templateIndex} < std::tuple{b.cost, -capB, b.templateIndex};
                });
                std::int32_t bestCap = 0;
                for (const auto & stSc : stagedTransports)
                {
                    const std::int32_t cap = input.templates[static_cast<std::size_t>(stSc.templateIndex)].loadingPlace;
                    if (cap > bestCap)
                    {
                        bestCap = cap;
                        combined.push_back(stSc);
                    }
                }
            }
            if (cheapestStagedCapper.has_value())
                combined.push_back(*cheapestStagedCapper);
            return combined;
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
            const MilliFunds bestFloor = std::max(localBest.totalValue, ctx.seedFloor);
            if (ctx.boundTable != nullptr && bestFloor > 0)
            {
                const auto & bt = *ctx.boundTable;
                const std::span<const LpSlopeSeg> emptyToday;
                MilliFunds ubTomorrow = bt.seqFutureBase + evalCombinedLpCeiling(emptyToday, bt.seqFutureTail, leafState.remainingFunds);
                if (bt.hasUnlockBranch)
                {
                    ubTomorrow = std::max(
                        ubTomorrow,
                        bt.unlockFutureBase + evalCombinedLpCeiling(emptyToday, bt.unlockFutureTail, leafState.remainingFunds));
                }
                if (leafState.utility + ubTomorrow < bestFloor)
                    return;
            }
            ++workSpent;
            const auto & fast = Access::fast(mdl);
            if (fast.prof.enabled)
                ++const_cast<FastCache &>(fast).prof.exactLeaves;
            const std::int64_t remSubBudget = std::max<std::int64_t>(1, ctx.branchWorkBudget - workSpent);
            bool tmrwExhausted = false;
            std::int64_t tmrwWork = 0;
            const MilliFunds tomorrow = Access::tomorrowAfter(
                mdl, ctx.futureSites, leafState, ctx.projectActiveClaims, remSubBudget, &tmrwExhausted, &tmrwWork);
            workSpent += tmrwWork;
            if (tmrwExhausted)
                localBest.budgetExhausted = true;
            const MilliFunds total = leafState.utility + tomorrow;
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
                workSpent += elementaryProdEvalCost(input);
                const CandidateScore sc = Access::quotePurchaseReadOnly(mdl, fillSite, ti, 0, st);
                if (sc.utility > 0)
                    scoredEarlier.push_back(sc);
            }
            auto candidates = sortedPositiveCandidates(std::move(scoredEarlier));
            pruneExactDominatedCandidates(mdl, fillSite, candidates);
            for (const auto & preSc : candidates)
            {
                if (workSpent >= ctx.branchWorkBudget)
                {
                    localBest.budgetExhausted = true;
                    return;
                }
                workSpent += elementaryProdEvalCost(input);
                GreedyTurnOutcome nextSt = st;
                const CandidateScore committed = Access::quotePurchase(mdl, fillSite, preSc.templateIndex, 0, nextSt, true);
                if (committed.utility <= 0)
                    continue;
                Access::advancePurchase(mdl, nextSt, committed, fillSite);
                ord.push_back(Access::purchaseOrder(mdl, fillSite, committed));
                refillEarlierExactSites(
                    ctx, mdl, openEarlier, idx + 1, nextSt, ord, true, workSpent, localBest);
                ord.pop_back();
            }
        }

        void evaluateExactLeafClosure(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            const GreedyTurnOutcome & state, const std::vector<ProductionBuildOrder> & localOrders,
            const std::vector<std::pair<int, int>> & localOrderSiteTmpl, std::span<const std::uint8_t> usedSites,
            bool hasStagedCapper, bool stagedCapTrPending, std::int64_t & workSpent, ProductionPlan & localBest)
        {
            if (localOrders.empty())
                return;
            if (!hasStagedCapper && !stagedCapTrPending)
                considerExactLeaf(ctx, mdl, state, localOrders, workSpent, localBest);
            const auto & input = Access::input(mdl);
            const auto & fast = Access::fast(mdl);
            const std::size_t nSites = ctx.sites.size();
            const std::size_t nRootTmpls = input.templates.size();
            int capperOrders = 0;
            for (const auto & [sIdx, tIdx] : localOrderSiteTmpl)
            {
                (void)sIdx;
                if (input.templates[static_cast<std::size_t>(tIdx)].canCapture)
                    ++capperOrders;
            }
            const GreedyTurnOutcome * bestLeafState = (!hasStagedCapper && !stagedCapTrPending) ? &state : nullptr;
            const std::vector<ProductionBuildOrder> * bestLeafOrders = bestLeafState != nullptr ? &localOrders : nullptr;
            GreedyTurnOutcome canonStateStorage;
            std::vector<ProductionBuildOrder> canonOrdersStorage;
            if (localOrderSiteTmpl.size() >= 2)
            {
                std::vector<std::size_t> perm(localOrderSiteTmpl.size());
                for (std::size_t i = 0; i < perm.size(); ++i)
                    perm[i] = i;
                std::ranges::sort(perm, [&](std::size_t a, std::size_t b) {
                    return compareCanonSiteOrderPair(mdl, ctx.rootUtilBySiteTmpl, nRootTmpls, localOrderSiteTmpl, a, b);
                });
                bool differs = false;
                for (std::size_t i = 0; i < perm.size(); ++i)
                {
                    if (perm[i] != i)
                    {
                        differs = true;
                        break;
                    }
                }
                if (differs)
                {
                    canonStateStorage = ctx.rootState;
                    canonOrdersStorage.clear();
                    canonOrdersStorage.reserve(perm.size());
                    bool allValid = true;
                    bool canonStagedCapTrPending = false;
                    for (const std::size_t idx : perm)
                    {
                        if (workSpent >= ctx.branchWorkBudget)
                        {
                            localBest.budgetExhausted = true;
                            allValid = false;
                            break;
                        }
                        workSpent += elementaryProdEvalCost(input);
                        const auto [sIdx, tIdx] = localOrderSiteTmpl[idx];
                        const auto sc = Access::quotePurchase(mdl, sIdx, tIdx, 0, canonStateStorage, true);
                        const bool stagedCombatTr =
                            sc.utility <= 0 && canStageCombatFerryHelper(mdl, sIdx, tIdx, 0, canonStateStorage, sc);
                        const bool stagedCapTr = sc.utility <= 0 && !stagedCombatTr && capperOrders > 0 &&
                            Access::canStageCapperFerryBase(mdl, sIdx, tIdx, canonStateStorage, sc, capperOrders);
                        if (sc.utility <= 0 && !stagedCombatTr && !stagedCapTr)
                        {
                            allValid = false;
                            break;
                        }
                        canonStagedCapTrPending =
                            (canonStagedCapTrPending || stagedCapTr) && !sc.usedBoughtCapperTransport;
                        Access::advancePurchase(mdl, canonStateStorage, sc, sIdx);
                        canonOrdersStorage.push_back(Access::purchaseOrder(mdl, sIdx, sc));
                    }
                    if (allValid && !canonStagedCapTrPending)
                    {
                        const bool sameAsLeaf = bestLeafState != nullptr &&
                            canonStateStorage.utility == state.utility &&
                            canonStateStorage.remainingFunds == state.remainingFunds &&
                            canonStateStorage.directCapital == state.directCapital &&
                            canonStateStorage.claims == state.claims &&
                            canonStateStorage.coverage == state.coverage;
                        if (!sameAsLeaf)
                            considerExactLeaf(ctx, mdl, canonStateStorage, canonOrdersStorage, workSpent, localBest);
                        if (bestLeafState == nullptr || canonStateStorage.utility >= bestLeafState->utility)
                        {
                            bestLeafState = &canonStateStorage;
                            bestLeafOrders = &canonOrdersStorage;
                        }
                    }
                }
            }
            const bool laterUnlockedSynergy = bestLeafState != nullptr &&
                (bestLeafState->directCapital > ctx.rootState.directCapital ||
                 bestLeafState->boughtCapperTransportSlots > ctx.rootState.boughtCapperTransportSlots ||
                 bestLeafState->boughtCombatTransportSlots > ctx.rootState.boughtCombatTransportSlots ||
                 !fast.snap().guardedFerryEnemyList.empty());
            if (!laterUnlockedSynergy || bestLeafState->remainingFunds <= 0)
                return;
            std::size_t maxUsedPos = 0;
            for (std::size_t p = 0; p < nSites; ++p)
            {
                if (usedSites[p] != 0)
                    maxUsedPos = p;
            }
            std::vector<std::size_t> openEarlier;
            for (std::size_t p = 0; p < maxUsedPos; ++p)
            {
                if (usedSites[p] != 0)
                    continue;
                const int sIdx = ctx.sites[p];
                if (static_cast<std::size_t>(sIdx) < fast.siteMinBuildableCost.size() &&
                    bestLeafState->remainingFunds < fast.siteMinBuildableCost[static_cast<std::size_t>(sIdx)])
                {
                    continue;
                }
                bool hasUnlockedCandidate = false;
                for (const int ti : input.sites[static_cast<std::size_t>(sIdx)].buildableTemplateIndices)
                {
                    if (ti < 0 || static_cast<std::size_t>(ti) >= nRootTmpls)
                        continue;
                    const MilliFunds tc = Access::templateCostFor(mdl, sIdx, ti, 0);
                    if (tc <= 0 || tc > bestLeafState->remainingFunds)
                        continue;
                    if (ctx.rootUtilBySiteTmpl[static_cast<std::size_t>(sIdx) * nRootTmpls + static_cast<std::size_t>(ti)] > 0)
                        continue;
                    if (workSpent >= ctx.branchWorkBudget)
                    {
                        localBest.budgetExhausted = true;
                        return;
                    }
                    workSpent += elementaryProdEvalCost(input);
                    if (Access::quotePurchaseReadOnly(mdl, sIdx, ti, 0, *bestLeafState).utility > 0)
                    {
                        hasUnlockedCandidate = true;
                        break;
                    }
                }
                if (hasUnlockedCandidate)
                    openEarlier.push_back(p);
            }
            if (!openEarlier.empty())
            {
                std::vector<ProductionBuildOrder> fillOrders = *bestLeafOrders;
                refillEarlierExactSites(
                    ctx, mdl, openEarlier, 0, *bestLeafState, fillOrders, false, workSpent, localBest);
            }
        }

        using ExactScoreFrame = std::vector<std::vector<CachedTemplateScore>>;

        MilliFunds evalWave0SubtreeUpperBound(
            const ExactSearchCtx & ctx, std::size_t pos, std::span<const std::uint8_t> usedSites,
            bool skippedEarlierSite, MilliFunds remFunds)
        {
            const auto & bt = *ctx.boundTable;
            std::vector<LpSlopeSeg> mergedSkipped;
            std::span<const LpSlopeSeg> activeToday = bt.suffixSlopeHulls[pos];
            if (skippedEarlierSite)
            {
                mergedSkipped.assign(activeToday.begin(), activeToday.end());
                for (std::size_t p = 0; p < pos; ++p)
                {
                    if (usedSites[p] == 0 && !bt.siteSlopeHulls[p].empty())
                        mergedSkipped = mergeTwoSlopeLists(mergedSkipped, bt.siteSlopeHulls[p]);
                }
                activeToday = mergedSkipped;
            }
            MilliFunds ub = bt.seqFutureBase + evalCombinedLpCeiling(activeToday, bt.seqFutureTail, remFunds);
            if (bt.hasUnlockBranch)
                ub = std::max(ub, bt.unlockFutureBase + evalCombinedLpCeiling(activeToday, bt.unlockFutureTail, remFunds));
            return ub;
        }

        void runExactSubtreeVisit(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            std::size_t pos, const GreedyTurnOutcome & state, std::span<std::uint8_t> usedSites,
            std::size_t frameDepth, bool hasStagedCapper, bool stagedCapTrPending,
            std::int64_t & workSpent,
            std::vector<ExactScoreFrame> & scoreStack,
            std::vector<ProductionBuildOrder> & localOrders,
            std::vector<std::pair<int, int>> & localOrderSiteTmpl,
            ProductionPlan & localBest)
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
                    hasStagedCapper, stagedCapTrPending, workSpent, localBest);
                return;
            }
            const MilliFunds bestFloor = std::max(localBest.totalValue, ctx.seedFloor);
            if (ctx.boundTable != nullptr && bestFloor > 0 && !hasStagedCapper && !stagedCapTrPending)
            {
                const MilliFunds ubRem = evalWave0SubtreeUpperBound(
                    ctx, pos, usedSites, localOrders.size() < pos, state.remainingFunds);
                if (state.utility + ubRem < bestFloor)
                    return;
            }
            const auto & input = Access::input(mdl);
            const auto & fast = Access::fast(mdl);
            const auto & snap = fast.snap();
            const int site = ctx.sites[pos];
            const bool canAffordSite = static_cast<std::size_t>(site) >= fast.siteMinBuildableCost.size() ||
                state.remainingFunds >= fast.siteMinBuildableCost[static_cast<std::size_t>(site)];
            if (canAffordSite)
            {
                usedSites[pos] = 1;
                const auto combined = buildExactSiteCandidates(
                    ctx, mdl, pos, site, state, &scoreStack[frameDepth][pos], workSpent);
                for (const auto & preSc : combined)
                {
                    const int ti = preSc.templateIndex;
                    if (ti < 0 || ti >= static_cast<int>(input.templates.size()))
                        continue;
                    const MilliFunds tCost = Access::templateCostFor(mdl, site, ti, 0);
                    if (tCost <= 0 || tCost > state.remainingFunds)
                        continue;
                    auto next = state;
                    CandidateScore committedSc = preSc;
                    bool stagedCap = false;
                    bool stagedCapTr = false;
                    if (input.templates[static_cast<std::size_t>(ti)].canCapture ||
                        input.templates[static_cast<std::size_t>(ti)].isTransporter ||
                        preSc.usedCombatTransport ||
                        (preSc.role == ProductionRole::Combat && !snap.guardedFerryEnemyList.empty()))
                    {
                        committedSc = Access::quotePurchase(mdl, site, ti, 0, next, true);
                        workSpent += elementaryProdEvalCost(input);
                        stagedCap = committedSc.utility <= 0 && canStageWave0Capper(ctx, mdl, pos, site, ti, state, committedSc);
                        const bool stagedCombatTr =
                            committedSc.utility <= 0 && canStageCombatFerryHelper(mdl, site, ti, 0, state, committedSc);
                        stagedCapTr = committedSc.utility <= 0 && !stagedCombatTr &&
                            canStageExactCapperFerry(ctx, mdl, pos, site, ti, state, committedSc);
                        if (committedSc.utility <= 0 && !stagedCombatTr && !stagedCapTr && !stagedCap)
                            continue;
                    }
                    Access::advancePurchase(mdl, next, committedSc, site);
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
                        workSpent, scoreStack,
                        localOrders, localOrderSiteTmpl, localBest);
                    localOrderSiteTmpl.pop_back();
                    localOrders.pop_back();
                }
                usedSites[pos] = 0;
            }
            runExactSubtreeVisit(
                ctx, mdl, pos + 1, state, usedSites, frameDepth, hasStagedCapper,
                stagedCapTrPending, workSpent, scoreStack,
                localOrders, localOrderSiteTmpl, localBest);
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
            std::int64_t workSpent = 0;
            runExactSubtreeVisit(
                ctx, mdl, startPos, startState, usedSites, 0,
                initStagedCapper, initStagedCapTrPending, workSpent,
                scoreStack, localOrders, localOrderSiteTmpl, localBest);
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
                Access::advancePurchase(ctx.mdl, prefixStates[s + 1], sc, sIdx);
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
                Access::advancePurchase(ctx.mdl, outState, sc, sIdx);
            }
            if (ctx.hasCarryTailBound && outState.remainingFunds > 0 &&
                outState.utility + evalCarryTailUpperBound(ctx, outState.remainingFunds) <= ctx.bestScore)
            {
                return outState.utility;
            }
            return scoreGreedyStateValue(ctx, outState);
        }

        void populateCarryTomorrowKeyViewHelper(
            const UnifiedProductionModel & mdl, std::span<const int> allOwnSites,
            const GreedyTurnOutcome & postWave, std::int32_t nextWave, bool projectActiveClaims,
            std::vector<std::uint64_t> & qCovOut, std::vector<std::int32_t> & claimsOut,
            std::vector<std::int32_t> & stopOut, FastCache::TomorrowCacheKeyView & viewOut)
        {
            const auto & input = Access::input(mdl);
            const auto & fast = Access::fast(mdl);
            const auto & sc = *fast.sc;
            const auto & snap = fast.snap();
            const std::int32_t horizon = input.horizonTurns;
            const std::int32_t baseDirectVeh = Access::effectiveDirectVehicles(mdl);
            const MilliFunds anchor = (input.friendlyDirectCapital > 0 && baseDirectVeh > 0)
                ? std::max(std::max<MilliFunds>(1, input.friendlyDirectCapital / baseDirectVeh),
                           sc.maxOwnMinDirectVehicleCost)
                : (2 * fast.maxOwnBuildableCost);
            const std::int32_t kMax = static_cast<std::int32_t>(allOwnSites.size());
            const __int128 c1 = static_cast<__int128>(anchor) * static_cast<__int128>(postWave.directVehicles + kMax);
            const __int128 maxIndReq = std::max(fast.maxOwnBuildableCost, fast.groundSimulEnemyDirectCap);
            const __int128 c2 = maxIndReq * static_cast<__int128>(postWave.indirectCount + kMax + 1);
            const __int128 c3 = static_cast<__int128>(fast.maxOwnBuildableCost) * 2;
            const __int128 sat128 = std::max<__int128>({c1, c2, c3, 1});
            const MilliFunds satDirectCap = sat128 > static_cast<__int128>(std::numeric_limits<MilliFunds>::max())
                ? std::numeric_limits<MilliFunds>::max() : static_cast<MilliFunds>(sat128);
            const MilliFunds effDirectCap = std::min(postWave.directCapital, satDirectCap);
            const MilliFunds effAntiAir = (input.enemyAirCapital > 0 && sc.maxOwnAirAaThreshold > 0)
                ? std::min(postWave.antiAirCapital, sc.maxOwnAirAaThreshold) : 0;
            NavalState effNaval = fast.hasOwnNavalSite ? postWave.naval : NavalState{};
            effNaval.stealthCapital = fast.hasAnyStealthTemplate ? postWave.naval.stealthCapital : 0;
            if (input.enemySubCapital <= 0 || sc.maxOwnSubAntiSubThreshold <= 0)
                effNaval.antiSubCapital = 0;
            else
                effNaval.antiSubCapital = std::min(effNaval.antiSubCapital, sc.maxOwnSubAntiSubThreshold);
            const std::int32_t hasCombatFlag =
                (postWave.directCapital > 0 || postWave.combatCount > 0 || input.totalFriendlyCombatCapital > 0)
                    ? 1 : 0;
            const std::int32_t effCapperCount =
                (fast.anyTransportTemplate || snap.totalWaitingLiveTransportSlots > 0)
                    ? postWave.capperCount : 0;
            const std::size_t waveBkt = static_cast<std::size_t>(
                std::clamp<std::int32_t>(nextWave, 0, static_cast<std::int32_t>(PROD_WAVE_BUCKETS - 1)));
            const auto & waveCovEnemies = snap.ownCovRelevantEnemiesByWave[waveBkt];
            const auto & waveStopEnemies = snap.ownStopRelevantEnemiesByWave[waveBkt];
            qCovOut.resize(waveCovEnemies.size());
            for (std::size_t i = 0; i < waveCovEnemies.size(); ++i)
            {
                const std::size_t ei = waveCovEnemies[i];
                const double c = (ei < postWave.coverage.size() && postWave.coverage[ei] > 0.0)
                    ? postWave.coverage[ei] : 0.0;
                qCovOut[i] = std::bit_cast<std::uint64_t>(c);
            }
            if (projectActiveClaims)
            {
                claimsOut.resize(fast.futureMemoClaimProps.size());
                for (std::size_t i = 0; i < fast.futureMemoClaimProps.size(); ++i)
                {
                    const std::size_t pi = static_cast<std::size_t>(fast.futureMemoClaimProps[i]);
                    claimsOut[i] = pi < postWave.claims.size() ? postWave.claims[pi] : horizon;
                }
            }
            else
            {
                claimsOut.assign(postWave.claims.begin(), postWave.claims.end());
            }
            const auto & threat = Access::enemyPerTurnThreat(mdl);
            stopOut.resize(waveStopEnemies.size());
            for (std::size_t i = 0; i < waveStopEnemies.size(); ++i)
            {
                const std::size_t ei = waveStopEnemies[i];
                const double c = ei < postWave.coverage.size() ? postWave.coverage[ei] : 0.0;
                const bool hasThreat = ei < threat.size() && threat[ei] > 0;
                stopOut[i] = (c > 0.0 && hasThreat && ei < postWave.threatStopTurns.size())
                    ? postWave.threatStopTurns[ei] : horizon;
            }
            static const DynamicBitMask emptyMask;
            const std::span<const MilliFunds> frontCapSpan{};
            viewOut = FastCache::TomorrowCacheKeyView{
                -nextWave,
                postWave.remainingFunds,
                effDirectCap,
                postWave.directVehicles,
                hasCombatFlag,
                postWave.screens.additionalBodies,
                postWave.screens.assignedVehicles,
                postWave.indirectCount,
                effCapperCount,
                effAntiAir,
                effNaval,
                projectActiveClaims,
                fast.anyCombatTransportTemplate ? postWave.combatTransportSlots : 0,
                fast.anyCombatTransportTemplate ? postWave.boughtCombatTransportSlots : 0,
                fast.anyTransportTemplate ? postWave.boughtCapperTransportSlots : 0,
                fast.anyTransportTemplate ? postWave.boughtTotalCapperTransportSlots : 0,
                fast.anyCombatTransportTemplate ? postWave.boughtCombatTrSiteMask.view() : emptyMask.view(),
                input.fuelEndangeredUnits.empty() ? emptyMask.view() : postWave.rescuedFuelMask.view(),
                snap.totalWaitingLiveTransportSlots > 0 ? postWave.usedLiveCapperTrSlotMask.view() : emptyMask.view(),
                emptyMask.view(),
                allOwnSites,
                qCovOut,
                claimsOut,
                stopOut,
                frontCapSpan};
        }

        MilliFunds sumBuildableMaxCost(const FastCache * fast, std::span<const int> sites) noexcept
        {
            if (fast == nullptr)
                return 0;
            MilliFunds sum = 0;
            for (const int sIdx : sites)
            {
                if (sIdx >= 0 && static_cast<std::size_t>(sIdx) < fast->siteMaxBuildableCost.size())
                    sum += fast->siteMaxBuildableCost[static_cast<std::size_t>(sIdx)];
            }
            return std::max(sum, fast->maxOwnBuildableCost);
        }
    } // namespace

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

        std::vector<int> openSiteIndices;
        openSiteIndices.reserve(openFriendlySites.size());
        for (const TilePoint t : openFriendlySites)
        {
            const int idx = findSiteIndex(t, OwnerSign::Ours);
            if (idx < 0 || std::ranges::find(openSiteIndices, idx) != openSiteIndices.end())
                continue;
            if (m_fast && static_cast<std::size_t>(idx) < m_fast->siteMinBuildableCost.size() &&
                spendableFunds < m_fast->siteMinBuildableCost[static_cast<std::size_t>(idx)])
            {
                continue;
            }
            openSiteIndices.push_back(idx);
        }
        if (m_fast && !openSiteIndices.empty() && spendableFunds > 0)
        {
            const auto & snap = m_fast->snap();
            std::vector<int> activeOpen;
            activeOpen.reserve(openSiteIndices.size());
            const std::size_t nTmpls = m_input.templates.size();
            for (const int idx : openSiteIndices)
            {
                const std::size_t sIdx = static_cast<std::size_t>(idx);
                bool mayBuild = (sIdx < m_fast->siteHasE0PadEvent.size() && m_fast->siteHasE0PadEvent[sIdx] != 0);
                if (!mayBuild)
                {
                    const auto & buildables = m_input.sites[sIdx].buildableTemplateIndices;
                    for (const int ti : buildables)
                    {
                        if (ti < 0 || static_cast<std::size_t>(ti) >= nTmpls)
                            continue;
                        const MilliFunds tc = templateCostFor(idx, ti, 0);
                        if (tc <= 0 || tc > spendableFunds)
                            continue;
                        const auto & t = m_input.templates[static_cast<std::size_t>(ti)];
                        if (t.canCapture || (t.canResupplyUnits && !m_input.fuelEndangeredUnits.empty()))
                        {
                            mayBuild = true;
                            break;
                        }
                        const std::size_t stKey = sIdx * nTmpls + static_cast<std::size_t>(ti);
                        if (t.isTransporter && t.loadingPlace > 0 && snap.transportTablesReady &&
                            stKey < snap.transportBySiteTmpl.size())
                        {
                            const auto & tsd = snap.transportBySiteTmpl[stKey];
                            if (!tsd.capperLegs.empty() || !tsd.factoryCombatLegs.empty() ||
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
                            static_cast<std::size_t>(ti) < m_fast->groundEnemyStrikersByTmpl.size() &&
                            m_fast->groundEnemyStrikersByTmpl[static_cast<std::size_t>(ti)] > 0)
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

        const bool canCacheExact = m_fast != nullptr;
        const std::vector<std::int32_t> baseClaimed = buildClaimedTurns(claimedTurnOverride);
        const bool projectClaimsFlag = claimedTurnOverride.empty();
        if (!openSiteIndices.empty() && spendableFunds > 0)
        {
            if (m_fast && m_fast->anyCombatTransportTemplate)
            {
                const auto siteBuildsCombatTransport = [&](int si) -> bool {
                    for (const int ti : m_input.sites[static_cast<std::size_t>(si)].buildableTemplateIndices)
                    {
                        if (ti >= 0 && static_cast<std::size_t>(ti) < m_fast->tmplCarriesCombat.size() &&
                            m_fast->tmplCarriesCombat[static_cast<std::size_t>(ti)] != 0)
                        {
                            return true;
                        }
                    }
                    return false;
                };
                std::ranges::sort(openSiteIndices, [&](int a, int b) {
                    return std::tuple{!siteBuildsCombatTransport(a), siteMinArrival(a), siteBuildsOnlyAir(a), a} <
                        std::tuple{!siteBuildsCombatTransport(b), siteMinArrival(b), siteBuildsOnlyAir(b), b};
                });
            }
            else
            {
                std::ranges::sort(openSiteIndices, [&](int a, int b) {
                    return std::tuple{siteMinArrival(a), siteBuildsOnlyAir(a), a} <
                        std::tuple{siteMinArrival(b), siteBuildsOnlyAir(b), b};
                });
            }
            if (canCacheExact && m_marginalCacheMutex && effWorkBudget > 0)
            {
                const ExactSubsetPlanKey key =
                    makeExactPlanKey(spendableFunds, projectClaimsFlag, openSiteIndices, baseClaimed);
                std::shared_lock<std::shared_mutex> readLock(*m_marginalCacheMutex);
                if (const auto it = m_fast->exactSubsetPlanCache.find(key);
                    it != m_fast->exactSubsetPlanCache.end() && it->second.ready)
                {
                    ProductionPlan hitPlan = it->second.plan;
                    hitPlan.workUsed = 1;
                    deductEffWork(1);
                    return hitPlan;
                }
            }
        }

        if (m_fast && !m_fast->isParallelWorker && detail::threadLocalInUnifiedPool())
        {
            UnifiedProductionModel worker;
            if (m_marginalCacheMutex)
            {
                std::shared_lock<std::shared_mutex> readLock(*m_marginalCacheMutex);
                worker = cloneForParallelWorker();
            }
            else
            {
                worker = cloneForParallelWorker();
            }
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
            if (const auto it = m_fast->exactSubsetPlanCache.find(key);
                it != m_fast->exactSubsetPlanCache.end() && it->second.ready)
            {
                if (profOn)
                    ++m_fast->prof.submaskHits;
                ProductionPlan hitPlan = it->second.plan;
                hitPlan.workUsed = 1;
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

    void UnifiedProductionModel::carryPurchasesForward(
        ProductionModelInput & next, const ProductionPlan & plan, bool advanceWaveHorizon) const
    {
        std::unique_lock<std::shared_mutex> cacheLock;
        if (m_marginalCacheMutex)
            cacheLock = std::unique_lock<std::shared_mutex>(*m_marginalCacheMutex);
        auto state = initialProductionState(plan.remainingFunds + plan.spentFunds, buildInitialCoverage(), buildClaimedTurns({}));
        const bool hadLiveCombatUnits = !next.friendlyCombatUnits.empty();
        for (const auto & order : plan.orders)
        {
            const int site = findSiteIndex(order.tile, OwnerSign::Ours);
            const auto sc = quotePurchase(site, order.templateIndex, 0, state, true);
            advancePurchase(state, sc, site);
            const auto & boughtTmpl = m_input.templates[order.templateIndex];
            if (boughtTmpl.hasWeapons)
            {
                next.totalFriendlyCombatCapital += sc.survivingCapital;
                if (hadLiveCombatUnits && sc.survivingCapital > 0 && !boughtTmpl.ignoresCollision)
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
                        .liveCapital = sc.survivingCapital,
                        .replacementCost = boughtTmpl.cost,
                    });
                }
                if (!boughtTmpl.canMoveAndFire && boughtTmpl.maxRange > 1 &&
                    !ProdInternal::isNavalUnitType(boughtTmpl.unitType))
                {
                    next.friendlyIndirectCapital += sc.survivingCapital;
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
        next.friendlyAntiAirCapital = state.antiAirCapital;
        next.friendlyNavalDirectCapital = state.naval.directCapital;
        next.friendlyNavalDirectCount = state.naval.directCount;
        next.friendlyNavalIndirectCount = state.naval.indirectCount;
        next.friendlyAntiSubCapital = state.naval.antiSubCapital;
        next.friendlyStealthCapital = state.naval.stealthCapital;
        for (std::size_t i = 0; i < state.coverage.size() && i < next.enemies.size(); ++i)
            next.enemies[i].initialFriendlyCoverage = state.coverage[i];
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
            }
            if (next.futureCombatCapByTurn.size() > 1)
                next.futureCombatCapByTurn.erase(next.futureCombatCapByTurn.begin());
            if (next.enemyFutureCombatCapByTurn.size() > 1)
                next.enemyFutureCombatCapByTurn.erase(next.enemyFutureCombatCapByTurn.begin());
            next.nextTurnRepairBill = next.wave2RepairBill;
            next.wave2RepairBill = 0;
        }
        if (!next.fuelEndangeredUnits.empty())
        {
            std::vector<ProductionFuelEndangeredUnit> remaining;
            remaining.reserve(next.fuelEndangeredUnits.size());
            for (std::size_t ui = 0; ui < next.fuelEndangeredUnits.size(); ++ui)
            {
                if (state.rescuedFuelMask.test(ui))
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
    }

    MilliFunds UnifiedProductionModel::marginalOpenSitesValue(std::span<const TilePoint> openFriendlySites,
                                  MilliFunds spendableFunds,
                                  std::span<const std::int32_t> claimedTurnOverride,
                                  std::int64_t * liveWorkLeft) const
    {
        if (openFriendlySites.empty() || spendableFunds <= 0 || !valid())
            return 0;
        const ProductionPlan plan = planBuilds(openFriendlySites, spendableFunds, claimedTurnOverride, liveWorkLeft);
        return std::max<MilliFunds>(0, plan.totalValue - plan.saveOnlyValue);
    }

    void UnifiedProductionModel::advancePurchase(GreedyTurnOutcome & state, const CandidateScore & sc, int siteIdx) const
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
        if ((sc.role == ProductionRole::Combat || sc.role == ProductionRole::Transport) &&
            !sc.effectiveClaimedCoverage().empty())
        {
            applyClaimedCoverage(sc.templateIndex, sc.effectiveClaimedCoverage(), state.coverage, state.threatStopTurns);
            for (const auto & [ei, frac, stopTurn] : sc.effectiveClaimedCoverage())
            {
                if (ei >= m_input.enemies.size() || frac <= 0.0)
                    continue;
                const auto & enemy = m_input.enemies[ei];
                const double liveCap = (static_cast<double>(enemy.replacementCost) * enemy.hp) / UNIFIED_PROD_FULL_HP;
                if (liveCap > 0.0)
                    claimedCap += static_cast<MilliFunds>(std::llround(frac * liveCap));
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
        if ((sc.role == ProductionRole::Transport || sc.role == ProductionRole::None) && m_fast &&
            static_cast<std::size_t>(sc.templateIndex) < m_fast->tmplCarriesCombat.size() &&
            m_fast->tmplCarriesCombat[static_cast<std::size_t>(sc.templateIndex)] != 0)
        {
            std::int32_t freeCombatSlots = tmpl.loadingPlace;
            if (sc.role == ProductionRole::Transport && siteIdx >= 0)
            {
                const std::size_t trKey =
                    static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(sc.templateIndex);
                if (trKey < snapPtr->transportBySiteTmpl.size())
                {
                    const auto & tsd = snapPtr->transportBySiteTmpl[trKey];
                    const std::int32_t boughtCombatSlots =
                        std::max<std::int32_t>(0, state.combatTransportSlots - snapPtr->totalWaitingLiveCombatTransportSlots);
                    const std::int32_t availLiveCombat = std::max<std::int32_t>(
                        0, static_cast<std::int32_t>(tsd.liveCombatLegs.size()) - (tsd.liveCombatTransportSlots + boughtCombatSlots));
                    const std::int32_t boughtCappers =
                        std::max<std::int32_t>(0, state.capperCount - m_input.friendlyCapperCount);
                    const std::int32_t livePlusBoughtCappers =
                        (tsd.compatibleLiveCappers > 0 || tsd.hasOwnCapperFactory)
                            ? (tsd.compatibleLiveCappers + boughtCappers) : state.capperCount;
                    const std::int32_t totalCapperTrSlots =
                        tsd.liveCompatibleTransportSlots + std::max<std::int32_t>(0, state.boughtTotalCapperTransportSlots);
                    const std::int32_t excessLiveCappers =
                        std::max<std::int32_t>(0, livePlusBoughtCappers - totalCapperTrSlots);
                    const bool useFutureCap =
                        excessLiveCappers == 0 && tsd.hasOwnCapperFactory &&
                        tsd.liveCompatibleTransportCount == 0 && state.boughtTotalCapperTransportSlots == 0;
                    const std::int32_t availCappers = excessLiveCappers + (useFutureCap ? 1 : 0);
                    const std::int32_t usedByLiveCombat = std::min<std::int32_t>(tmpl.loadingPlace, availLiveCombat);
                    const std::int32_t usedByCappers = !tsd.capperLegs.empty()
                        ? std::min<std::int32_t>(tmpl.loadingPlace - usedByLiveCombat, availCappers) : 0;
                    const std::int32_t consumedSlots = std::min<std::int32_t>(
                        tmpl.loadingPlace, std::max<std::int32_t>(1, usedByLiveCombat + usedByCappers));
                    freeCombatSlots = std::max<std::int32_t>(0, tmpl.loadingPlace - consumedSlots);
                }
            }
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
            if (sc.usedLiveCapperTrSlot >= 0)
                state.usedLiveCapperTrSlotMask.set(static_cast<std::size_t>(sc.usedLiveCapperTrSlot));
            else if (sc.usedBoughtCapperTransport && state.boughtCapperTransportSlots > 0)
                --state.boughtCapperTransportSlots;
        }
        if ((sc.role == ProductionRole::Transport || sc.role == ProductionRole::None) &&
            tmpl.isTransporter && tmpl.loadingPlace > 0 && snapPtr != nullptr && siteIdx >= 0)
        {
            const std::size_t trKey =
                static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(sc.templateIndex);
            if (trKey < snapPtr->transportBySiteTmpl.size() &&
                !snapPtr->transportBySiteTmpl[trKey].capperLegs.empty())
            {
                const auto & tsd = snapPtr->transportBySiteTmpl[trKey];
                const std::int32_t waitingLive = sc.role == ProductionRole::None
                    ? 0
                    : std::max<std::int32_t>(
                          0, tsd.compatibleLiveCappers - (tsd.liveCompatibleTransportSlots + state.boughtTotalCapperTransportSlots));
                state.boughtCapperTransportSlots += std::max<std::int32_t>(0, tmpl.loadingPlace - waitingLive);
                state.boughtTotalCapperTransportSlots += tmpl.loadingPlace;
            }
        }
        if (sc.role == ProductionRole::Resupply && sc.rescuedFuelMask.any())
            state.rescuedFuelMask.orWith(sc.rescuedFuelMask);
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
            ++state.combatCount;
            if (templateAntiAirCapable(sc.templateIndex))
                state.antiAirCapital += sc.survivingCapital;
            if (templateAntiSubCapable(sc.templateIndex))
                state.naval.antiSubCapital += sc.survivingCapital;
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
        int site, int ti, int wave, GreedyTurnOutcome & state, bool commit) const
    {
        return scoreSiteTemplate(
            site, ti, wave, searchStateFromOutcome(state, site), commit ? &state.claims : nullptr);
    }

    UnifiedProductionModel::CandidateScore UnifiedProductionModel::quotePurchaseReadOnly(
        int site, int ti, int wave, const GreedyTurnOutcome & state) const
    {
        return scoreSiteTemplate(site, ti, wave, searchStateFromOutcome(state, site), nullptr);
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
        const MilliFunds initAntiAir =
            initState.antiAirCapital >= 0 ? initState.antiAirCapital : m_input.friendlyAntiAirCapital;
        const NavalState initNaval = initState.navalState != nullptr ? *initState.navalState : initialNavalState();
        const DynamicBitMask emptyBitMask;
        GreedyTurnOutcome emptyOut{
            0, std::max<MilliFunds>(0, budget),
            std::vector<double>(initState.coverage.begin(), initState.coverage.end()),
            std::vector<std::int32_t>(initState.claimedTurns.begin(), initState.claimedTurns.end()),
            initState.directCapital, initState.directVehicles, initState.combatCount,
            initState.screens, initState.indirectCount, initState.capperCount, initAntiAir,
            std::move(threatStopTurns), initNaval, initState.combatTransportSlots,
            initState.rescuedFuelMask ? *initState.rescuedFuelMask : emptyBitMask,
            {}, initState.boughtCapperTransportSlots,
            initState.absorbedE0StrikerMask ? *initState.absorbedE0StrikerMask : emptyBitMask,
            initState.boughtTotalCapperTransportSlots, initState.boughtCombatTransportSlots,
            initState.boughtCombatTrSiteMask ? *initState.boughtCombatTrSiteMask : emptyBitMask,
            initState.usedLiveCapperTrSlotMask ? *initState.usedLiveCapperTrSlotMask : emptyBitMask};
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
            (spawnTurn + 1 < m_input.horizonTurns - 1) &&
            !incomeFundsAllFutureSites(*this, siteIndices, spawnTurn + 1);
        const bool useGreedyMemo = trySeeds && m_fast != nullptr;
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
        const bool enableTailBounds = useCarryTail && !m_input.disableSearchBounds;
        std::vector<LpSlopeSeg> localCarryTailBound;
        bool hasCarryUnlock = false;
        MilliFunds carryUnlockBase = 0;
        std::vector<LpSlopeSeg> carryUnlockTail;
        if (enableTailBounds)
        {
            const std::int32_t nextW = spawnTurn + 1;
            const std::int32_t remWaves = std::max<std::int32_t>(1, m_input.horizonTurns - 1 - nextW);
            std::vector<LpSlopeSeg> nextSlopes;
            if (m_fast && projectActiveClaims && nextW == 2 &&
                nSites == static_cast<std::size_t>(m_fast->ownSiteCount))
            {
                ensureCachedFutureWaveSlopes(*this, siteIndices);
                nextSlopes = unpackCachedSlopePairs(m_fast->cachedOptWave2Slopes);
            }
            else if (m_fast && projectActiveClaims && nextW == 1 &&
                     nSites == static_cast<std::size_t>(m_fast->ownSiteCount))
            {
                ensureCachedFutureWaveSlopes(*this, siteIndices);
                nextSlopes = unpackCachedSlopePairs(m_fast->cachedOptWave1Slopes);
            }
            else
            {
                const MilliFunds sumMaxCost = sumBuildableMaxCost(m_fast.get(), siteIndices);
                nextSlopes = buildWaveSitesSlopeHull(*this, siteIndices, nextW, sumMaxCost + budget, emptyOut);
            }
            localCarryTailBound = replicateSlopeSegmentsUpToBudget(nextSlopes, remWaves, budget);
            const MilliFunds maxSingleCost = m_fast ? m_fast->maxOwnBuildableCost : 0;
            if (carryBankMayUnlock(m_input, nextW, maxSingleCost))
            {
                hasCarryUnlock = true;
                carryUnlockTail = dropLeadingSlopeCapacity(nextSlopes, maxSingleCost, carryUnlockBase);
            }
        }
        GreedySearchCtx ctx{
            *this, siteIndices, budget, spawnTurn, projectActiveClaims, useCarryTail,
            useGreedyMemo, useIncremental, profOn,
            GreedyMemoHelperState{*this, siteIndices, spawnTurn, trySeeds, projectActiveClaims,
                                  exactIfSmall, waveBkt, hasFrontOvermatch},
            emptyOut, initScores, initSlots, curSlots, used, best, bestScore, -1,
            localCarryTailBound, enableTailBounds,
            hasCarryUnlock, carryUnlockBase, carryUnlockTail,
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
            if (m_fast && m_fast->snap().transportTablesReady && m_fast->anyCombatTransportTemplate &&
                m_fast->snap().totalLiveIdleCombatTransportCount == 0 && emptyOut.combatTransportSlots == 0)
            {
                const int sSiteIdx = siteIndices[static_cast<std::size_t>(seedS)];
                const auto & snap = m_fast->snap();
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
                    if (stKey < snap.transportBySiteTmpl.size() &&
                        !snap.transportBySiteTmpl[stKey].factoryCombatLegs.empty() &&
                        snap.transportBySiteTmpl[stKey].maxInterceptLoss < ctCost &&
                        std::ranges::find(seedTemplates, cti) == seedTemplates.end())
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

    MilliFunds UnifiedProductionModel::evaluateWaveCarryoverLp(
        std::span<const int> allOwnSites, const GreedyTurnOutcome & postWave, std::int32_t nextWave,
        bool projectActiveClaims, std::int64_t * workUsedOut) const
    {
        const bool profOn = m_fast && m_fast->prof.enabled;
        FastCache::ScopedTimer carryTimer(profOn, m_fast ? &m_fast->prof.carryNs : nullptr);
        if (allOwnSites.empty() || postWave.remainingFunds <= 0 ||
            nextWave <= 0 || nextWave >= m_input.horizonTurns - 1)
        {
            return 0;
        }

        const auto populateCarryTomorrowKeyView =
            [&](std::vector<std::uint64_t> & qCovOut, std::vector<std::int32_t> & claimsOut,
                std::vector<std::int32_t> & stopOut, FastCache::TomorrowCacheKeyView & viewOut) {
                populateCarryTomorrowKeyViewHelper(
                    *this, allOwnSites, postWave, nextWave, projectActiveClaims, qCovOut, claimsOut, stopOut, viewOut);
            };

        if (m_fast != nullptr)
        {
            std::vector<std::uint64_t> qCovLocal;
            std::vector<std::int32_t> claimsLocal;
            std::vector<std::int32_t> stopLocal;
            FastCache::TomorrowCacheKeyView view;
            populateCarryTomorrowKeyView(qCovLocal, claimsLocal, stopLocal, view);
            if (const auto it = m_fast->tomorrowCache.find(view); it != m_fast->tomorrowCache.end())
            {
                if (profOn)
                    ++m_fast->prof.tmrwHit;
                return it->second;
            }
            if (m_fast->masterTomorrowReadCache != nullptr)
            {
                if (const auto it = m_fast->masterTomorrowReadCache->tomorrowCache.find(view);
                    it != m_fast->masterTomorrowReadCache->tomorrowCache.end())
                {
                    if (profOn)
                        ++m_fast->prof.tmrwHit;
                    return it->second;
                }
            }
            if (profOn)
                ++m_fast->prof.tmrwMiss;
        }
        std::int64_t carryMissWork = static_cast<std::int64_t>(allOwnSites.size());

        MilliFunds remCarry = postWave.remainingFunds;
        MilliFunds seqValue = 0;
        MilliFunds skipSeqUntilAvail = 0;
        for (std::int32_t tau = nextWave; tau < m_input.horizonTurns - 1 && remCarry > 0; ++tau)
        {
            const MilliFunds wRepair = (tau == 2) ? m_input.wave2RepairBill : 0;
            const MilliFunds tauInc = std::max<MilliFunds>(0, scheduledIncomeForWave(tau, postWave.claims) - wRepair);
            const MilliFunds availTau = tauInc + remCarry;
            if (skipSeqUntilAvail > 0 && availTau < skipSeqUntilAvail)
                continue;
            skipSeqUntilAvail = 0;
            const auto [stepGain, stepSpent] = evalCarryWaveStep(
                *this, allOwnSites, postWave, tau, tauInc, availTau, projectActiveClaims, &carryMissWork);
            seqValue += stepGain;
            remCarry -= std::min(remCarry, stepSpent);
            if (stepGain <= 0 && stepSpent <= 0)
            {
                MilliFunds nextCostAbove = std::numeric_limits<MilliFunds>::max();
                for (const int site : allOwnSites)
                {
                    for (const int ti : m_input.sites[static_cast<std::size_t>(site)].buildableTemplateIndices)
                    {
                        if (ti < 0 || static_cast<std::size_t>(ti) >= m_input.templates.size())
                            continue;
                        const MilliFunds c = templateCostFor(site, ti, tau);
                        if (c > availTau && c < nextCostAbove)
                            nextCostAbove = c;
                    }
                }
                if (nextCostAbove == std::numeric_limits<MilliFunds>::max())
                    break;
                skipSeqUntilAvail = nextCostAbove;
            }
        }
        MilliFunds bestValue = seqValue;

        if (m_fast && carryBankMayUnlock(m_input, nextWave, m_fast->maxOwnBuildableCost))
        {
            const MilliFunds initRepair = (nextWave == 2) ? m_input.wave2RepairBill : 0;
            const MilliFunds initIncome = std::max<MilliFunds>(0, scheduledIncomeForWave(nextWave, postWave.claims) - initRepair);
            struct BankUnlockTau
            {
                std::int32_t tau{0};
                MilliFunds bankIncome{0};
                MilliFunds bankWithCarry{0};
            };
            std::vector<BankUnlockTau> unlockTaus;
            std::vector<MilliFunds> waveIncs;
            MilliFunds bankIncome = initIncome;
            MilliFunds prevUnlockedMax = initIncome + postWave.remainingFunds;
            for (std::int32_t tau = nextWave + 1; tau < m_input.horizonTurns - 1; ++tau)
            {
                const MilliFunds wRepair = (tau == 2) ? m_input.wave2RepairBill : 0;
                const MilliFunds wInc = std::max<MilliFunds>(0, scheduledIncomeForWave(tau, postWave.claims) - wRepair);
                if (wInc <= 0)
                    break;
                bankIncome += wInc;
                if (bankIncome >= m_fast->maxOwnBuildableCost)
                    break;
                waveIncs.push_back(wInc);
                const MilliFunds bankWithCarry = bankIncome + postWave.remainingFunds;
                bool unlocksNewTier = false;
                for (const int site : allOwnSites)
                {
                    for (const int ti : m_input.sites[static_cast<std::size_t>(site)].buildableTemplateIndices)
                    {
                        if (ti < 0 || static_cast<std::size_t>(ti) >= m_input.templates.size())
                            continue;
                        const MilliFunds c = templateCostFor(site, ti, tau);
                        if (c > prevUnlockedMax && c <= bankWithCarry && c > bankIncome)
                        {
                            unlocksNewTier = true;
                            break;
                        }
                    }
                    if (unlocksNewTier)
                        break;
                }
                if (unlocksNewTier)
                {
                    prevUnlockedMax = bankWithCarry;
                    unlockTaus.push_back({tau, bankIncome, bankWithCarry});
                }
            }
            if (!unlockTaus.empty())
            {
                MilliFunds cumSingleWaveBase = initIncome > 0
                    ? evalCarryWaveStep(
                          *this, allOwnSites, postWave, nextWave, 0, initIncome, projectActiveClaims, &carryMissWork)
                          .first
                    : 0;
                std::size_t nextIncIdx = 0;
                for (const auto & ut : unlockTaus)
                {
                    const std::size_t targetIncCnt = static_cast<std::size_t>(ut.tau - nextWave);
                    while (nextIncIdx < targetIncCnt && nextIncIdx < waveIncs.size())
                    {
                        const std::int32_t wTau = nextWave + 1 + static_cast<std::int32_t>(nextIncIdx);
                        if (waveIncs[nextIncIdx] >= m_fast->sc->minOwnBuildableCost)
                        {
                            cumSingleWaveBase += evalCarryWaveStep(
                                *this, allOwnSites, postWave, wTau, 0, waveIncs[nextIncIdx],
                                projectActiveClaims, &carryMissWork).first;
                        }
                        ++nextIncIdx;
                    }
                    const MilliFunds withCarryGain = evalCarryWaveStep(
                        *this, allOwnSites, postWave, ut.tau, 0, ut.bankWithCarry,
                        projectActiveClaims, &carryMissWork).first;
                    const MilliFunds baseBankGain = evalCarryWaveStep(
                        *this, allOwnSites, postWave, ut.tau, 0, ut.bankIncome,
                        projectActiveClaims, &carryMissWork).first;
                    const MilliFunds foregone = std::max(baseBankGain, cumSingleWaveBase);
                    if (withCarryGain > foregone)
                        bestValue = std::max(bestValue, withCarryGain - foregone);
                }
            }
        }
        if (workUsedOut != nullptr)
            *workUsedOut += carryMissWork;
        if (m_fast != nullptr)
        {
            if (m_fast->tomorrowCache.size() >= PROD_TMRW_CACHE_MAX_ENTRIES)
            {
                m_fast->tomorrowCache.clear();
                m_fast->tomorrowSiteArena.clear();
                m_fast->tomorrowQcovArena.clear();
                m_fast->tomorrowClaimsArena.clear();
                m_fast->tomorrowStopArena.clear();
                m_fast->tomorrowFrontCapArena.clear();
            }
            std::vector<std::uint64_t> qCovLocal;
            std::vector<std::int32_t> claimsLocal;
            std::vector<std::int32_t> stopLocal;
            FastCache::TomorrowCacheKeyView view;
            populateCarryTomorrowKeyView(qCovLocal, claimsLocal, stopLocal, view);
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
            key.antiAirCapital = view.antiAirCapital;
            key.naval = view.naval;
            key.projectedClaims = view.projectedClaims;
            key.combatTransportSlots = view.combatTransportSlots;
            key.boughtCombatTransportSlots = view.boughtCombatTransportSlots;
            key.boughtCapperTransportSlots = view.boughtCapperTransportSlots;
            key.boughtTotalCapperTransportSlots = view.boughtTotalCapperTransportSlots;
            key.boughtCombatTrSiteMask = DynamicBitMask::fromView(view.boughtCombatTrSiteMask);
            key.rescuedFuelMask = DynamicBitMask::fromView(view.rescuedFuelMask);
            key.usedLiveCapperTrSlotMask = DynamicBitMask::fromView(view.usedLiveCapperTrSlotMask);
            key.absorbedE0StrikerMask = DynamicBitMask::fromView(view.absorbedE0StrikerMask);
            key.sitesSpan = appendToArena(m_fast->tomorrowSiteArena, view.sites);
            key.qcovSpan = appendToArena(m_fast->tomorrowQcovArena, view.quantizedCoverage);
            key.claimsSpan = appendToArena(m_fast->tomorrowClaimsArena, view.claims);
            key.stopSpan = appendToArena(m_fast->tomorrowStopArena, view.threatStopTurns);
            key.frontCapSpan = appendToArena(m_fast->tomorrowFrontCapArena, view.frontBoughtCap);
            m_fast->tomorrowCache.emplace(std::move(key), bestValue);
        }
        return bestValue;
    }

    MilliFunds UnifiedProductionModel::evaluateTomorrowBest(
        std::span<const int> allOwnSites, MilliFunds tomorrowFunds,
        const ProductionSearchState & state, std::int32_t startWave,
        bool projectActiveClaims, std::int64_t workBudgetOverride,
        bool * budgetExhaustedOut, std::int64_t * workUsedOut) const
    {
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
        const MilliFunds initAntiAir =
            state.antiAirCapital >= 0 ? state.antiAirCapital : m_input.friendlyAntiAirCapital;
        const NavalState initNaval = state.navalState != nullptr ? *state.navalState : initialNavalState();
        const std::int32_t hasCombatFlag =
            (state.directCapital > 0 || state.combatCount > 0 || m_input.totalFriendlyCombatCapital > 0) ? 1 : 0;
        const DynamicBitMask emptyTmrwMask;
        const DynamicBitMask & boughtCombatSiteMask =
            state.boughtCombatTrSiteMask ? *state.boughtCombatTrSiteMask : emptyTmrwMask;
        const DynamicBitMask & rescuedFuelMask =
            state.rescuedFuelMask ? *state.rescuedFuelMask : emptyTmrwMask;
        const DynamicBitMask & usedLiveTrMask =
            state.usedLiveCapperTrSlotMask ? *state.usedLiveCapperTrSlotMask : emptyTmrwMask;
        const DynamicBitMask & absorbedE0Mask =
            state.absorbedE0StrikerMask ? *state.absorbedE0StrikerMask : emptyTmrwMask;

        MilliFunds effDirectCap = state.directCapital;
        MilliFunds effAntiAir = m_input.enemyAirCapital > 0 ? initAntiAir : 0;
        NavalState effNaval = (m_fast && m_fast->hasOwnNavalSite) ? initNaval : NavalState{};
        effNaval.stealthCapital = (m_fast && m_fast->hasAnyStealthTemplate) ? initNaval.stealthCapital : 0;
        if (m_input.enemySubCapital <= 0)
            effNaval.antiSubCapital = 0;

        if (m_fast)
        {
            const auto & sc = *m_fast->sc;
            const auto & snap = m_fast->snap();
            const std::int32_t horizon = m_input.horizonTurns;
            const std::int32_t baseDirectVeh = effectiveDirectVehicles();
            const MilliFunds anchor = (m_input.friendlyDirectCapital > 0 && baseDirectVeh > 0)
                ? std::max(std::max<MilliFunds>(1, m_input.friendlyDirectCapital / baseDirectVeh),
                           sc.maxOwnMinDirectVehicleCost)
                : (2 * m_fast->maxOwnBuildableCost);
            const std::int32_t kMax = 2 * static_cast<std::int32_t>(allOwnSites.size());
            const __int128 c1 = static_cast<__int128>(anchor) * static_cast<__int128>(state.directVehicles + kMax);
            const __int128 maxIndReq = std::max(m_fast->maxOwnBuildableCost, m_fast->groundSimulEnemyDirectCap);
            const __int128 c2 = maxIndReq * static_cast<__int128>(state.indirectCount + kMax + 1);
            const __int128 c3 = static_cast<__int128>(m_fast->maxOwnBuildableCost) * 2;
            const __int128 sat128 = std::max<__int128>({c1, c2, c3, 1});
            const MilliFunds satDirectCap = sat128 > static_cast<__int128>(std::numeric_limits<MilliFunds>::max())
                ? std::numeric_limits<MilliFunds>::max() : static_cast<MilliFunds>(sat128);
            effDirectCap = std::min(state.directCapital, satDirectCap);
            effAntiAir = (m_input.enemyAirCapital > 0 && sc.maxOwnAirAaThreshold > 0)
                ? std::min(initAntiAir, sc.maxOwnAirAaThreshold) : 0;
            if (m_input.enemySubCapital <= 0 || sc.maxOwnSubAntiSubThreshold <= 0)
                effNaval.antiSubCapital = 0;
            else
                effNaval.antiSubCapital = std::min(effNaval.antiSubCapital, sc.maxOwnSubAntiSubThreshold);

            const std::size_t tmrwWaveBkt = static_cast<std::size_t>(
                std::clamp<std::int32_t>(startWave, 0, static_cast<std::int32_t>(PROD_WAVE_BUCKETS - 1)));
            const auto & waveCovEnemies = snap.ownCovRelevantEnemiesByWave[tmrwWaveBkt];
            const auto & waveStopEnemies = snap.ownStopRelevantEnemiesByWave[tmrwWaveBkt];
            auto & qCov = m_fast->scratchQuantizedCov;
            qCov.resize(waveCovEnemies.size());
            for (std::size_t i = 0; i < waveCovEnemies.size(); ++i)
            {
                const std::size_t ei = waveCovEnemies[i];
                const double c = (ei < state.coverage.size() && state.coverage[ei] > 0.0) ? state.coverage[ei] : 0.0;
                qCov[i] = std::bit_cast<std::uint64_t>(c);
            }
            std::span<const std::int32_t> claimsSpan = state.claimedTurns;
            if (projectActiveClaims)
            {
                auto & activeClaims = m_fast->scratchWaveClaims;
                activeClaims.resize(m_fast->futureMemoClaimProps.size());
                for (std::size_t i = 0; i < m_fast->futureMemoClaimProps.size(); ++i)
                {
                    const std::size_t pi = static_cast<std::size_t>(m_fast->futureMemoClaimProps[i]);
                    activeClaims[i] = pi < state.claimedTurns.size() ? state.claimedTurns[pi] : horizon;
                }
                claimsSpan = activeClaims;
            }
            auto & stopBuf = m_fast->scratchStopTurns;
            stopBuf.resize(waveStopEnemies.size());
            for (std::size_t i = 0; i < waveStopEnemies.size(); ++i)
            {
                const std::size_t ei = waveStopEnemies[i];
                const double c = ei < state.coverage.size() ? state.coverage[ei] : 0.0;
                const bool hasThreat = ei < m_enemyPerTurnThreat.size() && m_enemyPerTurnThreat[ei] > 0;
                stopBuf[i] = (c > 0.0 && hasThreat && ei < initStopTurns.size())
                    ? initStopTurns[ei] : horizon;
            }
            const std::int32_t effCapperCount =
                (m_fast->anyTransportTemplate || snap.totalWaitingLiveTransportSlots > 0) ? state.capperCount : 0;
            const std::span<const MilliFunds> emptyFrontSpan;
            const FastCache::TomorrowCacheKeyView view{
                startWave,
                waveFunds,
                effDirectCap,
                state.directVehicles,
                hasCombatFlag,
                state.screens.additionalBodies,
                state.screens.assignedVehicles,
                state.indirectCount,
                effCapperCount,
                effAntiAir,
                effNaval,
                projectActiveClaims,
                m_fast->anyCombatTransportTemplate ? state.combatTransportSlots : 0,
                m_fast->anyCombatTransportTemplate ? state.boughtCombatTransportSlots : 0,
                m_fast->anyTransportTemplate ? state.boughtCapperTransportSlots : 0,
                m_fast->anyTransportTemplate ? state.boughtTotalCapperTransportSlots : 0,
                m_fast->anyCombatTransportTemplate ? boughtCombatSiteMask.view() : emptyTmrwMask.view(),
                m_input.fuelEndangeredUnits.empty() ? emptyTmrwMask.view() : rescuedFuelMask.view(),
                snap.totalWaitingLiveTransportSlots > 0 ? usedLiveTrMask.view() : emptyTmrwMask.view(),
                emptyTmrwMask.view(),
                allOwnSites,
                qCov,
                claimsSpan,
                stopBuf,
                emptyFrontSpan};
            if (const auto it = m_fast->tomorrowCache.find(view); it != m_fast->tomorrowCache.end())
            {
                if (profOn)
                    ++m_fast->prof.tmrwHit;
                return it->second;
            }
            if (m_fast->masterTomorrowReadCache != nullptr)
            {
                if (const auto it = m_fast->masterTomorrowReadCache->tomorrowCache.find(view);
                    it != m_fast->masterTomorrowReadCache->tomorrowCache.end())
                {
                    if (profOn)
                        ++m_fast->prof.tmrwHit;
                    return it->second;
                }
            }
            if (profOn)
                ++m_fast->prof.tmrwMiss;
        }

        const bool canAffordAny = waveFunds > 0 && (!m_fast || waveFunds >= m_fast->sc->minOwnBuildableCost);
        bool subExhausted = false;
        std::int64_t subWork = 0;
        GreedyTurnOutcome out = canAffordAny
            ? evaluateSingleTurnGreedy(allOwnSites, waveFunds, startWave, state,
                                       startWave == 1, projectActiveClaims, false, true,
                                       workBudgetOverride, &subExhausted, &subWork)
            : GreedyTurnOutcome{0, waveFunds,
                                std::vector<double>(state.coverage.begin(), state.coverage.end()),
                                std::vector<std::int32_t>(state.claimedTurns.begin(), state.claimedTurns.end()),
                                state.directCapital, state.directVehicles, state.combatCount, state.screens,
                                state.indirectCount, state.capperCount, initAntiAir,
                                std::vector<std::int32_t>(initStopTurns.begin(), initStopTurns.end()),
                                initNaval, state.combatTransportSlots, rescuedFuelMask,
                                {}, state.boughtCapperTransportSlots, absorbedE0Mask,
                                state.boughtTotalCapperTransportSlots, state.boughtCombatTransportSlots,
                                boughtCombatSiteMask, usedLiveTrMask};

        MilliFunds totalFuture = out.utility;
        const std::int32_t nextWave = startWave + 1;
        if (nextWave < m_input.horizonTurns - 1)
        {
            const MilliFunds maxCost = m_fast ? m_fast->maxOwnBuildableCost : 0;
            const MilliFunds waveRepair = (nextWave == 2) ? m_input.wave2RepairBill : 0;
            const MilliFunds nextIncome = std::max<MilliFunds>(0, scheduledIncomeForWave(nextWave, out.claims) - waveRepair);
            const bool horizonSaturated =
                out.utility == 0 && ((maxCost > 0 && waveFunds >= maxCost) || nextIncome <= 0);
            if (!horizonSaturated)
            {
                const MilliFunds nextFunds = std::max<MilliFunds>(0, out.remainingFunds + nextIncome);
                if (nextWave <= 1)
                {
                    const std::int64_t remW = workBudgetOverride > 0
                        ? std::max<std::int64_t>(1, workBudgetOverride - subWork) : 0;
                    totalFuture += evaluateTomorrowBest(
                        allOwnSites, nextFunds, searchStateFromOutcome(out), nextWave, projectActiveClaims,
                        remW, &subExhausted, &subWork);
                }
                else if (out.remainingFunds > 0 && nextFunds > 0 &&
                         !incomeFundsAllFutureSites(*this, allOwnSites, nextWave))
                {
                    std::int64_t carryWork = 0;
                    totalFuture += evaluateWaveCarryoverLp(allOwnSites, out, nextWave, projectActiveClaims, &carryWork);
                    subWork += carryWork;
                }
            }
        }
        if (workUsedOut != nullptr)
            *workUsedOut += subWork;
        if (budgetExhaustedOut != nullptr && subExhausted)
            *budgetExhaustedOut = true;

        if (m_fast && !subExhausted)
        {
            const auto & sc = *m_fast->sc;
            const auto & snap = m_fast->snap();
            const std::int32_t horizon = m_input.horizonTurns;
            if (m_fast->tomorrowCache.size() >= PROD_TMRW_CACHE_MAX_ENTRIES)
            {
                m_fast->tomorrowCache.clear();
                m_fast->tomorrowSiteArena.clear();
                m_fast->tomorrowQcovArena.clear();
                m_fast->tomorrowClaimsArena.clear();
                m_fast->tomorrowStopArena.clear();
                m_fast->tomorrowFrontCapArena.clear();
            }
            FastCache::TomorrowArenaKey cacheKey;
            cacheKey.startWave = startWave;
            cacheKey.tomorrowFunds = waveFunds;
            cacheKey.directCapital = effDirectCap;
            cacheKey.directVehicles = state.directVehicles;
            cacheKey.combatCount = hasCombatFlag;
            cacheKey.screenBodies = state.screens.additionalBodies;
            cacheKey.screenVehicles = state.screens.assignedVehicles;
            cacheKey.indirectCount = state.indirectCount;
            cacheKey.capperCount =
                (m_fast->anyTransportTemplate || snap.totalWaitingLiveTransportSlots > 0) ? state.capperCount : 0;
            cacheKey.antiAirCapital = effAntiAir;
            cacheKey.naval = effNaval;
            cacheKey.projectedClaims = projectActiveClaims;
            cacheKey.combatTransportSlots = m_fast->anyCombatTransportTemplate ? state.combatTransportSlots : 0;
            cacheKey.boughtCombatTransportSlots =
                m_fast->anyCombatTransportTemplate ? state.boughtCombatTransportSlots : 0;
            cacheKey.boughtCapperTransportSlots =
                m_fast->anyTransportTemplate ? state.boughtCapperTransportSlots : 0;
            cacheKey.boughtTotalCapperTransportSlots =
                m_fast->anyTransportTemplate ? state.boughtTotalCapperTransportSlots : 0;
            cacheKey.boughtCombatTrSiteMask =
                m_fast->anyCombatTransportTemplate ? boughtCombatSiteMask : DynamicBitMask{};
            cacheKey.rescuedFuelMask = m_input.fuelEndangeredUnits.empty() ? DynamicBitMask{} : rescuedFuelMask;
            cacheKey.usedLiveCapperTrSlotMask =
                snap.totalWaitingLiveTransportSlots > 0 ? usedLiveTrMask : DynamicBitMask{};
            const std::size_t tmrwWaveBkt = static_cast<std::size_t>(
                std::clamp<std::int32_t>(startWave, 0, static_cast<std::int32_t>(PROD_WAVE_BUCKETS - 1)));
            const auto & waveCovEnemies = snap.ownCovRelevantEnemiesByWave[tmrwWaveBkt];
            const auto & waveStopEnemies = snap.ownStopRelevantEnemiesByWave[tmrwWaveBkt];
            auto & qCov = m_fast->scratchQuantizedCov;
            qCov.resize(waveCovEnemies.size());
            for (std::size_t i = 0; i < waveCovEnemies.size(); ++i)
            {
                const std::size_t ei = waveCovEnemies[i];
                const double c = (ei < state.coverage.size() && state.coverage[ei] > 0.0) ? state.coverage[ei] : 0.0;
                qCov[i] = std::bit_cast<std::uint64_t>(c);
            }
            cacheKey.sitesSpan = appendToArena(m_fast->tomorrowSiteArena, allOwnSites);
            cacheKey.qcovSpan = appendToArena(m_fast->tomorrowQcovArena, std::span<const std::uint64_t>(qCov));
            if (projectActiveClaims)
            {
                auto & activeClaims = m_fast->scratchWaveClaims;
                activeClaims.resize(m_fast->futureMemoClaimProps.size());
                for (std::size_t i = 0; i < m_fast->futureMemoClaimProps.size(); ++i)
                {
                    const std::size_t pi = static_cast<std::size_t>(m_fast->futureMemoClaimProps[i]);
                    activeClaims[i] = pi < state.claimedTurns.size() ? state.claimedTurns[pi] : horizon;
                }
                cacheKey.claimsSpan = appendToArena(
                    m_fast->tomorrowClaimsArena, std::span<const std::int32_t>(activeClaims));
            }
            else
            {
                cacheKey.claimsSpan = appendToArena(m_fast->tomorrowClaimsArena, state.claimedTurns);
            }
            auto & stopBuf = m_fast->scratchStopTurns;
            stopBuf.resize(waveStopEnemies.size());
            for (std::size_t i = 0; i < waveStopEnemies.size(); ++i)
            {
                const std::size_t ei = waveStopEnemies[i];
                const double c = ei < state.coverage.size() ? state.coverage[ei] : 0.0;
                const bool hasThreat = ei < m_enemyPerTurnThreat.size() && m_enemyPerTurnThreat[ei] > 0;
                stopBuf[i] = (c > 0.0 && hasThreat && ei < initStopTurns.size())
                    ? initStopTurns[ei] : horizon;
            }
            cacheKey.stopSpan = appendToArena(m_fast->tomorrowStopArena, std::span<const std::int32_t>(stopBuf));
            const std::span<const MilliFunds> emptyFrontSpan;
            cacheKey.frontCapSpan = appendToArena(m_fast->tomorrowFrontCapArena, emptyFrontSpan);
            m_fast->tomorrowCache.emplace(std::move(cacheKey), totalFuture);
        }
        return totalFuture;
    }

    UnifiedProductionModel::GreedyTurnOutcome UnifiedProductionModel::initialProductionState(
        MilliFunds funds, const std::vector<double> & coverage, const std::vector<std::int32_t> & claims) const
    {
        std::vector<std::int32_t> initStops(m_input.enemies.size(), m_input.horizonTurns);
        for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
        {
            if (m_input.enemies[ei].initialThreatStopTurn < initStops[ei])
                initStops[ei] = std::max<std::int32_t>(1, m_input.enemies[ei].initialThreatStopTurn);
        }
        const std::int32_t liveSlots = m_fast ? m_fast->snap().totalWaitingLiveCombatTransportSlots : 0;
        return {0, funds, coverage, claims, m_input.friendlyDirectCapital, effectiveDirectVehicles(),
                m_input.friendlyCombatUnitCount, initialScreens(), m_input.friendlyIndirectCount,
                m_input.friendlyCapperCount, m_input.friendlyAntiAirCapital,
                std::move(initStops),
                initialNavalState(),
                liveSlots,
                {}, {}, 0, {}, 0, 0, {}, {}};
    }

    MilliFunds UnifiedProductionModel::tomorrowAfter(std::span<const int> sites, const GreedyTurnOutcome & state,
                                                     bool projectActiveClaims, std::int64_t workBudgetOverride,
                                                     bool * budgetExhaustedOut, std::int64_t * workUsedOut) const
    {
        if (m_input.horizonTurns <= 2)
            return 0;
        const MilliFunds tomorrowFunds = std::max<MilliFunds>(
            0, state.remainingFunds + scheduledIncomeForWave(1, state.claims) - m_input.nextTurnRepairBill);
        return evaluateTomorrowBest(
            sites, tomorrowFunds, searchStateFromOutcome(state), 1, projectActiveClaims,
            workBudgetOverride, budgetExhaustedOut, workUsedOut);
    }

    ProductionBuildOrder UnifiedProductionModel::purchaseOrder(int site, const CandidateScore & sc) const
    {
        return {.tile = m_input.sites[site].tile, .unitId = m_input.templates[sc.templateIndex].unitId,
                .templateIndex = sc.templateIndex, .cost = sc.cost, .survivingCapital = sc.survivingCapital, .utility = sc.utility,
                .capperGain = sc.capperGain, .combatGain = sc.combatGain, .transportGain = sc.transportGain,
                .resupplyGain = sc.resupplyGain, .rescuedFuelMask = sc.rescuedFuelMask.lo, .arrivalTurns = sc.arrivalTurns};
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
                        !snap.transportBySiteTmpl[stKey].capperLegs.empty())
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
        if (nSites >= 1)
        {
            if (!m_input.disableSearchBounds)
            {
                boundTableStorage.siteSlopeHulls.resize(nSites);
                boundTableStorage.suffixSlopeHulls.resize(nSites + 1);
                const auto corners = buildOptimisticCornerStates(*this, sites, funds, rootState);
                for (std::size_t p = nSites; p-- > 0;)
                {
                    boundTableStorage.siteSlopeHulls[p] = buildOptimisticSiteSlopeHull(
                        *this, sites[p], 0, funds, rootState, corners);
                    boundTableStorage.suffixSlopeHulls[p] = mergeTwoSlopeLists(
                        boundTableStorage.siteSlopeHulls[p], boundTableStorage.suffixSlopeHulls[p + 1]);
                }
                if (m_input.horizonTurns > 2 && !futureSites.empty())
                {
                    GreedyTurnOutcome optW1Claims = rootState;
                    for (std::size_t pi = 0; pi < m_input.properties.size() && pi < optW1Claims.claims.size(); ++pi)
                    {
                        if (m_input.properties[pi].blocked)
                            continue;
                        const std::int32_t w0Floor = m_fast
                            ? clampCarryoverPropClaim(*m_fast, m_fast->snap(), m_input.horizonTurns, 0, 1, pi, 0)
                            : 1;
                        optW1Claims.claims[pi] = std::min<std::int32_t>(optW1Claims.claims[pi], w0Floor);
                    }
                    const MilliFunds maxWave1Inc = std::max<MilliFunds>(
                        0, scheduledIncomeForWave(1, optW1Claims.claims) - m_input.nextTurnRepairBill);
                    const MilliFunds maxW1Spend = funds + maxWave1Inc;
                    const bool useCachedFutSlopes = m_fast && projectActiveClaims &&
                        futureSites.size() == static_cast<std::size_t>(m_fast->ownSiteCount);
                    if (useCachedFutSlopes)
                        ensureCachedFutureWaveSlopes(*this, futureSites);
                    const auto optWave1Slopes = useCachedFutSlopes
                        ? unpackCachedSlopePairs(m_fast->cachedOptWave1Slopes)
                        : buildWaveSitesSlopeHull(*this, futureSites, 1, maxW1Spend, rootState);
                    std::vector<LpSlopeSeg> seqFutureMerged = optWave1Slopes;
                    if (m_input.horizonTurns > MIN_HORIZON_FOR_WAVE2_SPAWN &&
                        !incomeFundsAllFutureSites(*this, futureSites, 2))
                    {
                        const MilliFunds maxSingleTmplCost = m_fast ? m_fast->maxOwnBuildableCost : 0;
                        const MilliFunds sumFutMaxCost = sumBuildableMaxCost(m_fast.get(), futureSites);
                        const auto optWave2Slopes = useCachedFutSlopes
                            ? unpackCachedSlopePairs(m_fast->cachedOptWave2Slopes)
                            : buildWaveSitesSlopeHull(*this, futureSites, 2, sumFutMaxCost + maxW1Spend, rootState);
                        const auto repWave2 = replicateSlopeSegmentsUpToBudget(
                            optWave2Slopes,
                            std::max<std::int32_t>(1, m_input.horizonTurns - MIN_HORIZON_FOR_WAVE2_SPAWN),
                            maxW1Spend);
                        seqFutureMerged = mergeTwoSlopeLists(optWave1Slopes, repWave2);
                        if (carryBankMayUnlock(m_input, 2, maxSingleTmplCost))
                        {
                            boundTableStorage.hasUnlockBranch = true;
                            const auto unlockMerged = mergeTwoSlopeLists(optWave1Slopes, optWave2Slopes);
                            boundTableStorage.unlockFutureTail = dropLeadingSlopeCapacity(
                                unlockMerged, maxWave1Inc + maxSingleTmplCost, boundTableStorage.unlockFutureBase);
                        }
                    }
                    boundTableStorage.seqFutureTail = dropLeadingSlopeCapacity(
                        seqFutureMerged, maxWave1Inc, boundTableStorage.seqFutureBase);
                }
                boundTablePtr = &boundTableStorage;
            }

            finishPhase(&FastCache::ProdProfileStats::exactPreparationNs);
            // Seed a pre-fork greedy incumbent floor so root branches prune deterministically across thread counts.
            GreedyTurnOutcome greedySeed = rootState;
            std::vector<ProductionBuildOrder> seedOrders;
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
                    const auto sc = quotePurchaseReadOnly(sIdx, ti, 0, greedySeed);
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
                if (bestTi >= 0)
                {
                    const auto committed = quotePurchase(sIdx, bestTi, 0, greedySeed, true);
                    if (committed.utility > 0)
                    {
                        advancePurchase(greedySeed, committed, sIdx);
                        seedOrders.push_back(purchaseOrder(sIdx, committed));
                    }
                }
            }
            std::int64_t seedTmrwWork = 0;
            if (!seedOrders.empty())
            {
                bool seedExhausted = false;
                const MilliFunds seedTmrw = tomorrowAfter(
                    futureSites, greedySeed, projectActiveClaims, workBudgetOverride, &seedExhausted, &seedTmrwWork);
                if (seedExhausted)
                    greedyFallback.budgetExhausted = true;
                const MilliFunds seedTotal = greedySeed.utility + seedTmrw;
                if (std::tie(seedTotal, greedySeed.remainingFunds, greedySeed.utility) >
                    std::tie(greedyFallback.totalValue, greedyFallback.remainingFunds, greedyFallback.todayUtility))
                {
                    greedyFallback.orders = std::move(seedOrders);
                    greedyFallback.totalValue = seedTotal;
                    greedyFallback.todayUtility = greedySeed.utility;
                    greedyFallback.tomorrowUtility = seedTmrw;
                    greedyFallback.remainingFunds = greedySeed.remainingFunds;
                    greedyFallback.spentFunds = funds - greedySeed.remainingFunds;
                    seedFloor = seedTotal;
                }
            }
            best.workUsed += seedTmrwWork;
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
            return;
        }
        std::int64_t remPlanBudget = std::max<std::int64_t>(0, totalPlanBudget - best.workUsed);
        if (remPlanBudget <= 0)
        {
            best.budgetExhausted = true;
            return;
        }
        ExactSearchCtx ctx{
            *this, sites, futureSites, funds, rootState, projectActiveClaims, cacheSubsets,
            laterSiteHasCapperTransport, laterMinEmbarkCapperCost, laterEmbarkCapperSites,
            rootUtilBySiteTmpl, boundTablePtr, seedFloor, remPlanBudget};

        const int exactThreads = resolvedUnifiedThreadCount();
        bool ranParallel = false;
        if (m_fast && nSites >= PROD_PARALLEL_EXACT_MIN_SITES)
        {
            struct ExactRootBranch
            {
                GreedyTurnOutcome state;
                std::vector<ProductionBuildOrder> orders;
                std::vector<std::pair<int, int>> orderSiteTmpl;
                bool stagedCapper{false};
                bool stagedCapTrPending{false};
            };
            std::vector<ExactRootBranch> rootBranches;
            const int site0 = sites[0];
            std::int64_t rootCandWork = 0;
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
                        rootCandWork += elementaryProdEvalCost(m_input);
                        committedSc = quotePurchase(site0, ti, 0, next, true);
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
            best.workUsed += rootCandWork;
            remPlanBudget = std::max<std::int64_t>(0, remPlanBudget - rootCandWork);
            const int branchCount = static_cast<int>(rootBranches.size());
            if (branchCount >= PROD_PARALLEL_EXACT_MIN_BRANCHES)
            {
                ranParallel = true;
                // Run top root branch first to tighten seedFloor and warm tomorrowCache/carryoverLpCache before fork.
                if (remPlanBudget <= 0)
                {
                    best.budgetExhausted = true;
                }
                else
                {
                    ctx.branchWorkBudget = remPlanBudget;
                    ProductionPlan b0Out = best;
                    b0Out.workUsed = 0;
                    b0Out.budgetExhausted = false;
                    std::int64_t b0Work = 0;
                    runExactSubtree(
                        ctx, *this, 1, rootBranches[0].state, rootBranches[0].orders, rootBranches[0].orderSiteTmpl,
                        rootBranches[0].stagedCapper, rootBranches[0].stagedCapTrPending,
                        b0Out, &b0Work);
                    mergePlanByValue(best, b0Out);
                    ctx.seedFloor = std::max(ctx.seedFloor, best.totalValue);
                    remPlanBudget = std::max<std::int64_t>(0, remPlanBudget - b0Work);
                }

                std::vector<int> activeBranches;
                activeBranches.reserve(static_cast<std::size_t>(branchCount - 1));
                for (int bIdx = 1; bIdx < branchCount; ++bIdx)
                    activeBranches.push_back(bIdx);
                std::vector<std::int64_t> prevLimits(static_cast<std::size_t>(branchCount), 0);

                finishPhase(&FastCache::ProdProfileStats::exactRootNs);
                if (!activeBranches.empty())
                    prewarmFutureSitesBeforeFreeze(*this, futureSites);
                finishPhase(&FastCache::ProdProfileStats::exactPrewarmNs);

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
                    std::vector<std::int64_t> taskWorkUsed(actCount, 0);
                    std::vector<UnifiedProductionModel> taskModels;
                    taskModels.reserve(actCount);
                    for (std::size_t k = 0; k < actCount; ++k)
                    {
                        taskModels.push_back(cloneForParallelWorker());
                        Access::bindWorkerMasterReadCaches(taskModels.back(), *this);
                    }
                    finishPhase(&FastCache::ProdProfileStats::exactTaskSetupNs);
                    const auto runOneTask = [&](std::size_t k) {
                        const int bIdx = activeBranches[k];
                        const auto & br = rootBranches[static_cast<std::size_t>(bIdx)];
                        ExactSearchCtx taskCtx = ctx;
                        taskCtx.branchWorkBudget = taskBudgets[k];
                        runExactSubtree(
                            taskCtx, taskModels[k], 1, br.state, br.orders, br.orderSiteTmpl,
                            br.stagedCapper, br.stagedCapTrPending,
                            taskOuts[k], &taskWorkUsed[k]);
                    };
                    const FastCache::StaticCache::ScopedFreeze scFreeze(m_fast->sc.get());
                    if (exactThreads > 1 && actCount > 1 && !detail::threadLocalInUnifiedPool())
                    {
                        const int numWorkers = std::min(exactThreads, static_cast<int>(actCount));
                        UnifiedThreadPool::instance().parallelFor(
                            static_cast<int>(actCount), numWorkers,
                            [&](int, int kIdx) { runOneTask(static_cast<std::size_t>(kIdx)); });
                    }
                    else
                    {
                        for (std::size_t k = 0; k < actCount; ++k)
                            runOneTask(k);
                    }
                    finishPhase(&FastCache::ProdProfileStats::exactTaskDispatchNs);
                    if (profOn)
                    {
                        ++m_fast->prof.exactBranchBatches;
                        m_fast->prof.exactBranchTasks += static_cast<std::int64_t>(actCount);
                    }
                    std::vector<int> stillExhausted;
                    for (std::size_t k = 0; k < actCount; ++k)
                    {
                        if (taskModels[k].m_fast)
                            mergeWorkerTomorrowCache(*m_fast, *taskModels[k].m_fast);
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
                    }
                    activeBranches = std::move(stillExhausted);
                    finishPhase(&FastCache::ProdProfileStats::exactTaskReductionNs);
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
                        ctx, *this, 1, br.state, std::move(br.orders), std::move(br.orderSiteTmpl),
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

        if (m_fast && m_fast->exactSubsetPlanCache.size() >= PROD_EXACT_CACHE_MAX_ENTRIES)
            m_fast->exactSubsetPlanCache.clear();
        if (!best.budgetExhausted && cacheSubsets && m_fast && !sites.empty())
        {
            const ExactSubsetPlanKey key = makeExactPlanKey(funds, projectActiveClaims, sites, claims);
            ProductionPlan cachedPlan = best;
            cachedPlan.choseSave = cachedPlan.orders.empty() && cachedPlan.saveOnlyValue > 0;
            auto & entry = m_fast->exactSubsetPlanCache[key];
            if (!entry.ready)
            {
                entry.plan = std::move(cachedPlan);
                entry.ready = true;
            }
        }
    }
} // namespace Coordinator
