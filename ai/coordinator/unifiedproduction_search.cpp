#include "ai/coordinator/unifiedproduction_internal.h"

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

        constexpr std::size_t PROD_EXHAUSTIVE_PLAN_LIMIT = 512;
        constexpr std::size_t PROD_MAX_EXACT_SUBMASK_SITES = 4;
        constexpr std::size_t PROD_BIG_PLAN_CACHE_MAX_ENTRIES = 4096;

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
                a.usedResidualScreen || b.usedResidualScreen)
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
            const bool survMatters = aDirectVeh || snap.frontHasOvermatchMask.any() ||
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
            if (ka.startWave != kb.startWave) return ka.startWave < kb.startWave;
            if (ka.tomorrowFunds != kb.tomorrowFunds) return ka.tomorrowFunds < kb.tomorrowFunds;
            if (ka.directCapital != kb.directCapital) return ka.directCapital < kb.directCapital;
            if (ka.directVehicles != kb.directVehicles) return ka.directVehicles < kb.directVehicles;
            if (ka.combatCount != kb.combatCount) return ka.combatCount < kb.combatCount;
            if (ka.capperCount != kb.capperCount) return ka.capperCount < kb.capperCount;
            if (a.sites.size() != b.sites.size()) return a.sites.size() < b.sites.size();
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

        ExactSubsetPlanKey makeExactPlanKey(MilliFunds funds, std::span<const int> sites,
                                            std::span<const std::int32_t> claimedTurns)
        {
            return ExactSubsetPlanKey{
                funds,
                std::vector<int>(sites.begin(), sites.end()),
                std::vector<std::int32_t>(claimedTurns.begin(), claimedTurns.end())};
        }

        BigOpenPlanKey makeBigOpenPlanKey(MilliFunds funds, bool projectActiveClaims,
                                          std::span<const int> sites,
                                          std::span<const std::int32_t> claimedTurns)
        {
            return BigOpenPlanKey{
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
            std::span<const std::int32_t> claimsSpan = st.claims;
            if (h.projectActiveClaims)
            {
                auto & activeClaims = fast.scratchWaveClaims;
                activeClaims.resize(fast.activeCapperProps.size());
                for (std::size_t i = 0; i < fast.activeCapperProps.size(); ++i)
                {
                    const std::size_t pi = static_cast<std::size_t>(fast.activeCapperProps[i]);
                    activeClaims[i] = pi < st.claims.size() ? st.claims[pi] : horizon;
                }
                claimsSpan = activeClaims;
            }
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
                claimsSpan,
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
        };

        MilliFunds scoreGreedyStateValue(const GreedySearchCtx & ctx, const GreedyTurnOutcome & st)
        {
            if (ctx.useCarryTail && st.remainingFunds > 0)
            {
                return st.utility + Access::evaluateWaveCarryoverLp(
                    ctx.mdl, ctx.siteIndices, st, ctx.spawnTurn + 1, ctx.projectActiveClaims);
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
                double bestEfficiency = PROD_UNSET_EFFICIENCY;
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
                            if (eff > bestEfficiency ||
                                (eff == bestEfficiency && sc.utility > bestCand.utility))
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
                                sc = Access::scoreSiteTemplateIncremental(ctx.mdl, siteIdx, ti, ctx.spawnTurn, out, slot);
                            }
                        }
                        else
                        {
                            if (ctx.profOn && fast != nullptr)
                                ++fast->prof.incMiss;
                            sc = Access::quotePurchaseReadOnly(ctx.mdl, siteIdx, ti, ctx.spawnTurn, out);
                        }
                        if (sc.utility <= 0)
                            continue;
                        const double eff = packByRawUtility
                            ? static_cast<double>(sc.utility)
                            : (static_cast<double>(sc.utility) /
                               static_cast<double>(std::max<MilliFunds>(1, sc.cost)));
                        if (eff > bestEfficiency ||
                            (eff == bestEfficiency && sc.utility > bestCand.utility))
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
                // Seeded runs and Wave>=1 already evaluate final carryover at exit; skip intermediate LP probes on clear-ROI steps.
                static constexpr MilliFunds SEED_CARRY_SKIP_ROI = 2;
                const bool skipIntermediateCarry = ctx.useCarryTail &&
                    ((ctx.spawnTurn >= 1 && committedSc.utility >= committedSc.cost) ||
                     (forcedSite >= 0 && committedSc.utility >= SEED_CARRY_SKIP_ROI * committedSc.cost));
                if (!skipIntermediateCarry)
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
                        for (std::size_t s = 0; s < nSites && s < it->second.choices.size(); ++s)
                        {
                            if (outChoices[s] < 0)
                                outChoices[s] = it->second.choices[s];
                        }
                        if (ctx.bestScore < 0 ||
                            std::tie(finalScore, it->second.finalOutcome.remainingFunds, finalUtil) >
                                std::tie(ctx.bestScore, ctx.best.remainingFunds, ctx.best.utility))
                        {
                            out = it->second.finalOutcome;
                            out.utility = finalUtil;
                        }
                        else
                        {
                            out.utility = finalUtil;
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
            if (allowMemo)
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

        void runSingleTurnSmallExactDfs(
            GreedySearchCtx & ctx, std::size_t pos, const GreedyTurnOutcome & state,
            GreedyTurnOutcome & exactBest, MilliFunds & exactBestScore)
        {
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
            runSingleTurnSmallExactDfs(ctx, pos + 1, state, exactBest, exactBestScore);
            const int siteIdx = ctx.siteIndices[pos];
            const auto & input = Access::input(ctx.mdl);
            const FastCache * fast = &Access::fast(ctx.mdl);
            if (fast != nullptr && static_cast<std::size_t>(siteIdx) < fast->siteMinBuildableCost.size() &&
                state.remainingFunds < fast->siteMinBuildableCost[static_cast<std::size_t>(siteIdx)])
            {
                return;
            }
            std::vector<CandidateScore> scored;
            std::vector<CandidateScore> stagedTr;
            if (pos == 0)
            {
                scored = ctx.initScores[0];
            }
            else
            {
                const auto & buildables = input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices;
                scored.reserve(buildables.size());
                for (const int ti : buildables)
                {
                    if (ti < 0 || static_cast<std::size_t>(ti) >= input.templates.size())
                        continue;
                    if (Access::templateCostFor(ctx.mdl, siteIdx, ti, ctx.spawnTurn) > state.remainingFunds)
                        continue;
                    const CandidateScore sc = Access::quotePurchaseReadOnly(ctx.mdl, siteIdx, ti, ctx.spawnTurn, state);
                    if (sc.utility > 0)
                        scored.push_back(sc);
                    else if (canStageCombatFerryHelper(ctx.mdl, siteIdx, ti, ctx.spawnTurn, state, sc))
                        stagedTr.push_back(sc);
                }
            }
            if (pos == 0 && fast != nullptr && fast->snap().transportTablesReady && fast->anyCombatTransportTemplate &&
                fast->snap().totalLiveIdleCombatTransportCount == 0 && state.combatTransportSlots == 0)
            {
                for (const int ti : input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices)
                {
                    if (ti < 0 || static_cast<std::size_t>(ti) >= input.templates.size())
                        continue;
                    if (Access::templateCostFor(ctx.mdl, siteIdx, ti, ctx.spawnTurn) > state.remainingFunds)
                        continue;
                    const CandidateScore sc = Access::quotePurchaseReadOnly(ctx.mdl, siteIdx, ti, ctx.spawnTurn, state);
                    if (sc.utility <= 0 &&
                        canStageCombatFerryHelper(ctx.mdl, siteIdx, ti, ctx.spawnTurn, state, sc))
                    {
                        stagedTr.push_back(sc);
                    }
                }
            }
            auto candidates = sortedPositiveCandidates(std::move(scored));
            for (const auto & stSc : stagedTr)
                candidates.push_back(stSc);
            for (const auto & preSc : candidates)
            {
                const int ti = preSc.templateIndex;
                if (ti < 0 || static_cast<std::size_t>(ti) >= input.templates.size())
                    continue;
                if (Access::templateCostFor(ctx.mdl, siteIdx, ti, ctx.spawnTurn) > state.remainingFunds)
                    continue;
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
                runSingleTurnSmallExactDfs(ctx, pos + 1, next, exactBest, exactBestScore);
            }
        }

        const FastCache::CarryoverLpCurve & ensureWaveCarryoverCurve(
            const UnifiedProductionModel & mdl, std::span<const int> allOwnSites,
            const GreedyTurnOutcome & postWave, std::int32_t wave, MilliFunds targetFunds,
            bool projectActiveClaims, FastCache::CarryoverLpCurve & localCurve)
        {
            const auto & input = Access::input(mdl);
            FastCache * fast = const_cast<FastCache *>(&Access::fast(mdl));
            const bool profOn = fast != nullptr && fast->prof.enabled;
            const std::size_t siteCount = allOwnSites.size();
            const std::size_t tmplCount = input.templates.size();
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
                const std::int32_t minMeaningfulClaim = wave + 1;
                auto & activeClaims = fast->scratchWaveClaims;
                const auto clampPropClaim = [&](std::size_t pi, std::int32_t rawC) {
                    return clampCarryoverPropClaim(*fast, snap, horizon, wave, minMeaningfulClaim, pi, rawC);
                };
                if (projectActiveClaims)
                {
                    activeClaims.resize(fast->activeCapperProps.size());
                    for (std::size_t i = 0; i < fast->activeCapperProps.size(); ++i)
                    {
                        const std::size_t pi = static_cast<std::size_t>(fast->activeCapperProps[i]);
                        const std::int32_t rawC = pi < postWave.claims.size() ? postWave.claims[pi] : horizon;
                        activeClaims[i] = clampPropClaim(pi, rawC);
                    }
                }
                else
                {
                    activeClaims.resize(postWave.claims.size());
                    for (std::size_t i = 0; i < postWave.claims.size(); ++i)
                        activeClaims[i] = clampPropClaim(i, postWave.claims[i]);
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
                // initState.frontBoughtCap resets to 0 on every future wave, so postWave.frontBoughtCap never affects carryover LP.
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
                    curve.activeSiteCount = 0;
                    curve.spent = 0;
                }
                GreedyTurnOutcome initState = postWave;
                initState.utility = 0;
                initState.remainingFunds = targetFunds;
                initState.frontBoughtCap.assign(fast != nullptr ? fast->snap().frontCompCount : 0, 0);
                std::vector<GreedyTurnOutcome> localPrefix;
                GreedyTurnOutcome localReplay;
                auto & prefixState = fast != nullptr ? fast->scratchCarryPrefix : localPrefix;
                auto & replayBuf = fast != nullptr ? fast->scratchCarryReplay : localReplay;
                prefixState.resize(siteCount + 1);
                prefixState[0] = initState;
                const auto updatePrefixFrom = [&](std::size_t startIdx) {
                    for (std::size_t j = startIdx; j < siteCount; ++j)
                    {
                        prefixState[j + 1] = prefixState[j];
                        if (curve.curTmpl[j] >= 0)
                        {
                            const CandidateScore sc =
                                Access::quotePurchase(mdl, allOwnSites[j], curve.curTmpl[j], wave, prefixState[j + 1], true);
                            Access::advancePurchase(mdl, prefixState[j + 1], sc, allOwnSites[j]);
                        }
                    }
                };
                updatePrefixFrom(0);
                int lastActiveSite = -1;
                for (int j = static_cast<int>(siteCount) - 1; j >= 0; --j)
                {
                    if (curve.curTmpl[static_cast<std::size_t>(j)] >= 0)
                    {
                        lastActiveSite = j;
                        break;
                    }
                }
                const auto replayWithout = [&](std::size_t excludedIdx) {
                    replayBuf = prefixState[excludedIdx];
                    for (std::size_t j = excludedIdx + 1; j < siteCount; ++j)
                    {
                        if (curve.curTmpl[j] < 0)
                            continue;
                        const CandidateScore sc = Access::quotePurchase(mdl, allOwnSites[j], curve.curTmpl[j], wave, replayBuf, true);
                        Access::advancePurchase(mdl, replayBuf, sc, allOwnSites[j]);
                    }
                };
                const bool useCarryInc = fast != nullptr;
                std::vector<std::vector<CachedTemplateScore>> localSlots;
                std::vector<std::uint8_t> localHasPrevBase;
                std::vector<std::uint8_t> localPrevWasCur;
                std::vector<GreedyTurnOutcome> localPrevBase;
                GreedyTurnOutcome localPrevCurState;
                std::vector<MilliFunds> localTmplUtil;
                std::vector<std::uint8_t> localCacheValid;
                auto & siteSlots = fast != nullptr ? fast->scratchCarrySlots : localSlots;
                auto & siteHasPrevBase = fast != nullptr ? fast->scratchCarryHasPrevBase : localHasPrevBase;
                auto & sitePrevWasCur = fast != nullptr ? fast->scratchCarryPrevWasCur : localPrevWasCur;
                auto & prevActiveBase = fast != nullptr ? fast->scratchCarryPrevBase : localPrevBase;
                auto & prevCurState = fast != nullptr ? fast->scratchCarryPrevCurState : localPrevCurState;
                auto & siteTmplUtil = fast != nullptr ? fast->scratchCarryTmplUtil : localTmplUtil;
                auto & siteCacheValid = fast != nullptr ? fast->scratchCarryCacheValid : localCacheValid;
                bool hasPrevCurState = false;
                int lastUpgradedBk = -1;
                if (useCarryInc)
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
                else
                {
                    siteTmplUtil.assign(siteCount * tmplCount, -1);
                    siteCacheValid.assign(siteCount, 0);
                }
                while (curve.spent < targetFunds)
                {
                    int bestK = -1;
                    int bestTi = -1;
                    MilliFunds bestDC = 0;
                    MilliFunds bestDU = 0;
                    MilliFunds bestNewU = 0;
                    const GreedyTurnOutcome & curState = prefixState[siteCount];
                    const IncrementalDirtyFlags curStateDirty =
                        (useCarryInc && hasPrevCurState) ? Access::computeStateDiff(mdl, prevCurState, curState)
                                                         : IncrementalDirtyFlags{};
                    for (std::size_t k = 0; k < siteCount; ++k)
                    {
                        const int site = allOwnSites[k];
                        if (fast != nullptr && static_cast<std::size_t>(site) < fast->siteMaxBuildableCost.size() &&
                            curve.curCost[k] >= fast->siteMaxBuildableCost[static_cast<std::size_t>(site)])
                        {
                            continue;
                        }
                        const auto & buildables = input.sites[static_cast<std::size_t>(site)].buildableTemplateIndices;
                        if (useCarryInc)
                        {
                            const GreedyTurnOutcome * baseForK = nullptr;
                            bool skipRescore = false;
                            if (curve.curTmpl[k] < 0)
                            {
                                baseForK = &curState;
                                if (siteHasPrevBase[k] != 0)
                                {
                                    const auto & d = (sitePrevWasCur[k] != 0 && hasPrevCurState)
                                        ? curStateDirty : Access::computeStateDiff(mdl, prevActiveBase[k], curState);
                                    for (std::size_t bi = 0; bi < buildables.size(); ++bi)
                                    {
                                        if (siteSlots[k][bi].validMask == 0)
                                            continue;
                                        const int ti = buildables[bi];
                                        if (ti < 0 || ti >= static_cast<int>(tmplCount) ||
                                            Access::templateCostFor(mdl, site, ti, wave) <= curve.curCost[k])
                                        {
                                            continue;
                                        }
                                        siteSlots[k][bi].validMask &= ~Access::dirtyComponentMask(
                                            mdl, site, ti, wave, d,
                                            Access::makeCombatBoardMask(
                                                curState.combatTransportSlots, curState.boughtCombatTransportSlots,
                                                curState.boughtCombatTrSiteMask));
                                    }
                                }
                                siteHasPrevBase[k] = 1;
                                sitePrevWasCur[k] = 1;
                            }
                            else if (siteHasPrevBase[k] != 0 && static_cast<int>(k) == lastUpgradedBk)
                            {
                                skipRescore = true;
                            }
                            else
                            {
                                if (curve.activeSiteCount <= 1)
                                    baseForK = &initState;
                                else if (static_cast<int>(k) >= lastActiveSite)
                                    baseForK = &prefixState[k];
                                else
                                {
                                    replayWithout(k);
                                    baseForK = &replayBuf;
                                }
                                if (siteHasPrevBase[k] != 0)
                                {
                                    const GreedyTurnOutcome & oldBase =
                                        (sitePrevWasCur[k] != 0) ? prevCurState : prevActiveBase[k];
                                    const auto d = Access::computeStateDiff(mdl, oldBase, *baseForK);
                                    for (std::size_t bi = 0; bi < buildables.size(); ++bi)
                                    {
                                        if (siteSlots[k][bi].validMask == 0)
                                            continue;
                                        const int ti = buildables[bi];
                                        if (ti < 0 || ti >= static_cast<int>(tmplCount) ||
                                            Access::templateCostFor(mdl, site, ti, wave) <= curve.curCost[k])
                                        {
                                            continue;
                                        }
                                        siteSlots[k][bi].validMask &= ~Access::dirtyComponentMask(
                                            mdl, site, ti, wave, d,
                                            Access::makeCombatBoardMask(
                                                baseForK->combatTransportSlots, baseForK->boughtCombatTransportSlots,
                                                baseForK->boughtCombatTrSiteMask));
                                    }
                                }
                                prevActiveBase[k] = *baseForK;
                                siteHasPrevBase[k] = 1;
                                sitePrevWasCur[k] = 0;
                            }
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
                                if (!skipRescore &&
                                    slot.validMask != CachedTemplateScore::VALID_ALL)
                                {
                                    Access::scoreSiteTemplateIncremental(mdl, site, ti, wave, *baseForK, slot);
                                }
                                const MilliFunds scUtil = slot.finalized.utility;
                                const MilliFunds dU = scUtil - curve.curUtil[k];
                                const MilliFunds dC = c - curve.curCost[k];
                                if (dU <= 0 || dC <= 0)
                                    continue;
                                if (bestK < 0 ||
                                    static_cast<__int128>(dU) * bestDC > static_cast<__int128>(bestDU) * dC ||
                                    (static_cast<__int128>(dU) * bestDC == static_cast<__int128>(bestDU) * dC &&
                                     dU > bestDU))
                                {
                                    bestK = static_cast<int>(k);
                                    bestTi = ti;
                                    bestDC = dC;
                                    bestDU = dU;
                                    bestNewU = scUtil;
                                }
                            }
                            fast->skipClaimedCopy = prevSkip;
                            continue;
                        }
                        if (siteCacheValid[k] == 0)
                        {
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
                            for (const int ti : buildables)
                            {
                                if (ti < 0 || ti >= static_cast<int>(tmplCount))
                                    continue;
                                if (Access::templateCostFor(mdl, site, ti, wave) <= curve.curCost[k])
                                    continue;
                                siteTmplUtil[k * tmplCount + static_cast<std::size_t>(ti)] =
                                    Access::quotePurchaseReadOnly(mdl, site, ti, wave, *baseForK).utility;
                            }
                            siteCacheValid[k] = 1;
                        }
                        for (const int ti : buildables)
                        {
                            if (ti < 0 || ti >= static_cast<int>(tmplCount))
                                continue;
                            const MilliFunds c = Access::templateCostFor(mdl, site, ti, wave);
                            if (c <= curve.curCost[k])
                                continue;
                            const MilliFunds scUtil = siteTmplUtil[k * tmplCount + static_cast<std::size_t>(ti)];
                            const MilliFunds dU = scUtil - curve.curUtil[k];
                            const MilliFunds dC = c - curve.curCost[k];
                            if (dU <= 0 || dC <= 0)
                                continue;
                            if (bestK < 0 ||
                                static_cast<__int128>(dU) * bestDC > static_cast<__int128>(bestDU) * dC ||
                                (static_cast<__int128>(dU) * bestDC == static_cast<__int128>(bestDU) * dC &&
                                 dU > bestDU))
                            {
                                bestK = static_cast<int>(k);
                                bestTi = ti;
                                bestDC = dC;
                                bestDU = dU;
                                bestNewU = scUtil;
                            }
                        }
                    }
                    if (bestK < 0)
                    {
                        curve.exhausted = true;
                        break;
                    }
                    const MilliFunds nextSpent = curve.spent + bestDC;
                    const MilliFunds bestUnitCost = Access::templateCostFor(
                        mdl, allOwnSites[static_cast<std::size_t>(bestK)], bestTi, wave);
                    curve.segments.push_back({curve.spent, nextSpent, bestDU, bestDC, bestUnitCost});
                    const std::size_t bk = static_cast<std::size_t>(bestK);
                    if (curve.curTmpl[bk] < 0)
                        ++curve.activeSiteCount;
                    curve.curTmpl[bk] = bestTi;
                    curve.curCost[bk] = bestUnitCost;
                    curve.curUtil[bk] = bestNewU;
                    curve.spent = nextSpent;
                    curve.solvedUpTo = nextSpent;
                    if (nextSpent >= targetFunds)
                        break;
                    if (useCarryInc)
                    {
                        prevCurState = prefixState[siteCount];
                        hasPrevCurState = true;
                        if (sitePrevWasCur[bk] != 0)
                        {
                            prevActiveBase[bk] = prevCurState;
                            sitePrevWasCur[bk] = 0;
                        }
                        lastUpgradedBk = bestK;
                    }
                    if (bestK > lastActiveSite)
                        lastActiveSite = bestK;
                    updatePrefixFrom(bk);
                    if (!useCarryInc)
                    {
                        for (std::size_t k = 0; k < siteCount; ++k)
                        {
                            if (k != bk)
                                siteCacheValid[k] = 0;
                        }
                    }
                }
            }
            return curve;
        }

        std::pair<MilliFunds, MilliFunds> evalCarryWaveStep(
            const UnifiedProductionModel & mdl, std::span<const int> allOwnSites,
            const GreedyTurnOutcome & postWave, std::int32_t wave,
            MilliFunds baseFunds, MilliFunds availFunds, bool projectActiveClaims)
        {
            if (availFunds <= baseFunds || wave >= Access::input(mdl).horizonTurns - 1)
                return {0, 0};
            FastCache::CarryoverLpCurve localCurve;
            const auto & curve = ensureWaveCarryoverCurve(
                mdl, allOwnSites, postWave, wave, availFunds, projectActiveClaims, localCurve);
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
            if (std::tie(cand.totalValue, cand.remainingFunds, cand.todayUtility) >
                std::tie(dst.totalValue, dst.remainingFunds, dst.todayUtility))
            {
                dst = cand;
            }
        }

        struct ExactSearchCtx
        {
            const UnifiedProductionModel & rootMdl;
            std::span<const int> sites;
            std::span<const int> futureSites;
            MilliFunds funds{0};
            const GreedyTurnOutcome & rootState;
            bool exhaustive{false};
            bool cacheSubsets{false};
            bool trackSubmasks{false};
            std::size_t maskCount{0};
            const std::vector<std::uint8_t> & laterSiteHasCapperTransport;
            const std::vector<MilliFunds> & laterMinEmbarkCapperCost;
            const std::vector<std::int32_t> & laterEmbarkCapperSites;
            const std::vector<MilliFunds> & rootUtilBySiteTmpl;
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
            const GreedyTurnOutcome & st, std::vector<CachedTemplateScore> * incSlots)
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
            std::size_t usedMask, ProductionPlan & localBest, std::vector<ProductionPlan> & localSubmask)
        {
            const auto & fast = Access::fast(mdl);
            if (fast.prof.enabled)
                ++const_cast<FastCache &>(fast).prof.exactLeaves;
            const MilliFunds tomorrow = Access::tomorrowAfter(mdl, ctx.futureSites, leafState, ctx.cacheSubsets);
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
            if (ctx.trackSubmasks)
            {
                for (std::size_t m = 1; m < ctx.maskCount; ++m)
                {
                    if ((m & usedMask) != usedMask)
                        continue;
                    auto & b = localSubmask[m];
                    if (std::tie(total, leafState.remainingFunds, leafState.utility) >
                        std::tie(b.totalValue, b.remainingFunds, b.todayUtility))
                    {
                        b.orders = leafOrders;
                        b.totalValue = total;
                        b.todayUtility = leafState.utility;
                        b.tomorrowUtility = tomorrow;
                        b.remainingFunds = leafState.remainingFunds;
                        b.spentFunds = ctx.funds - leafState.remainingFunds;
                    }
                }
            }
        }

        void refillEarlierExactSites(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            const std::vector<std::size_t> & openEarlier, std::size_t idx,
            const GreedyTurnOutcome & st, std::vector<ProductionBuildOrder> & ord,
            std::size_t mask, bool addedAny, ProductionPlan & localBest,
            std::vector<ProductionPlan> & localSubmask)
        {
            if (idx >= openEarlier.size())
            {
                if (addedAny)
                    considerExactLeaf(ctx, mdl, st, ord, mask, localBest, localSubmask);
                return;
            }
            refillEarlierExactSites(ctx, mdl, openEarlier, idx + 1, st, ord, mask, addedAny, localBest, localSubmask);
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
                const CandidateScore sc = Access::quotePurchaseReadOnly(mdl, fillSite, ti, 0, st);
                if (sc.utility > 0)
                    scoredEarlier.push_back(sc);
            }
            auto candidates = sortedPositiveCandidates(std::move(scoredEarlier));
            pruneExactDominatedCandidates(mdl, fillSite, candidates);
            for (const auto & preSc : candidates)
            {
                GreedyTurnOutcome nextSt = st;
                const CandidateScore committed = Access::quotePurchase(mdl, fillSite, preSc.templateIndex, 0, nextSt, true);
                if (committed.utility <= 0)
                    continue;
                Access::advancePurchase(mdl, nextSt, committed, fillSite);
                ord.push_back(Access::purchaseOrder(mdl, fillSite, committed));
                refillEarlierExactSites(
                    ctx, mdl, openEarlier, idx + 1, nextSt, ord, mask | (std::size_t{1} << p),
                    true, localBest, localSubmask);
                ord.pop_back();
            }
        }

        void evaluateExactLeafClosure(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            const GreedyTurnOutcome & state, const std::vector<ProductionBuildOrder> & localOrders,
            const std::vector<std::pair<int, int>> & localOrderSiteTmpl, std::size_t usedMask,
            bool hasStagedCapper, bool stagedCapTrPending, ProductionPlan & localBest,
            std::vector<ProductionPlan> & localSubmask)
        {
            if (localOrders.empty())
                return;
            if (!hasStagedCapper && !stagedCapTrPending)
                considerExactLeaf(ctx, mdl, state, localOrders, usedMask, localBest, localSubmask);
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
                        considerExactLeaf(ctx, mdl, canonStateStorage, canonOrdersStorage, usedMask, localBest, localSubmask);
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
                if ((usedMask & (std::size_t{1} << p)) != 0)
                    maxUsedPos = p;
            }
            std::vector<std::size_t> openEarlier;
            bool anyAffordableEarlier = false;
            for (std::size_t p = 0; p < maxUsedPos; ++p)
            {
                if ((usedMask & (std::size_t{1} << p)) == 0)
                {
                    openEarlier.push_back(p);
                    const int sIdx = ctx.sites[p];
                    if (static_cast<std::size_t>(sIdx) >= fast.siteMinBuildableCost.size() ||
                        bestLeafState->remainingFunds >= fast.siteMinBuildableCost[static_cast<std::size_t>(sIdx)])
                    {
                        anyAffordableEarlier = true;
                    }
                }
            }
            if (anyAffordableEarlier && !openEarlier.empty())
            {
                std::vector<ProductionBuildOrder> fillOrders = *bestLeafOrders;
                refillEarlierExactSites(
                    ctx, mdl, openEarlier, 0, *bestLeafState, fillOrders, usedMask, false, localBest, localSubmask);
            }
        }

        using ExactScoreFrame = std::vector<std::vector<CachedTemplateScore>>;

        void runExactSubtreeVisit(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            std::size_t pos, const GreedyTurnOutcome & state, std::size_t usedMask,
            std::size_t frameDepth, bool hasStagedCapper, bool stagedCapTrPending,
            bool allowSuffixCacheLookup, bool useExactInc,
            std::vector<ExactScoreFrame> & scoreStack,
            std::vector<ProductionBuildOrder> & localOrders,
            std::vector<std::pair<int, int>> & localOrderSiteTmpl,
            ProductionPlan & localBest, std::vector<ProductionPlan> & localSubmask)
        {
            if (!detail::threadLocalInUnifiedPool())
                pumpUiEventsIfDue();
            const std::size_t nSites = ctx.sites.size();
            if (pos == nSites)
            {
                evaluateExactLeafClosure(
                    ctx, mdl, state, localOrders, localOrderSiteTmpl, usedMask,
                    hasStagedCapper, stagedCapTrPending, localBest, localSubmask);
                return;
            }
            const auto & input = Access::input(mdl);
            const auto & fast = Access::fast(mdl);
            const auto & snap = fast.snap();
            bool skippedViaSuffixCache = false;
            if (allowSuffixCacheLookup && localOrders.empty() && ctx.trackSubmasks && pos + 1 < nSites)
            {
                const std::size_t suffixBits =
                    ((std::size_t{1} << nSites) - 1) & ~((std::size_t{1} << (pos + 1)) - 1);
                auto submaskKey = [&](std::size_t mask) {
                    std::vector<int> subSites;
                    subSites.reserve(nSites);
                    for (std::size_t p = 0; p < nSites; ++p)
                    {
                        if ((mask & (std::size_t{1} << p)) != 0)
                            subSites.push_back(ctx.sites[p]);
                    }
                    return makeExactPlanKey(ctx.funds, subSites, ctx.rootState.claims);
                };
                const auto fullIt = fast.exactSubsetPlanCache.find(submaskKey(suffixBits));
                if (fullIt != fast.exactSubsetPlanCache.end() &&
                    (ctx.exhaustive ? fullIt->second.hasExh : fullIt->second.hasPareto))
                {
                    std::vector<const ProductionPlan *> cachedSub(ctx.maskCount, nullptr);
                    bool allFound = true;
                    for (std::size_t sub = suffixBits; sub != 0; sub = (sub - 1) & suffixBits)
                    {
                        const auto sIt = fast.exactSubsetPlanCache.find(submaskKey(sub));
                        if (sIt == fast.exactSubsetPlanCache.end() ||
                            !(ctx.exhaustive ? sIt->second.hasExh : sIt->second.hasPareto))
                        {
                            allFound = false;
                            break;
                        }
                        cachedSub[sub] = ctx.exhaustive ? &sIt->second.exhPlan : &sIt->second.paretoPlan;
                    }
                    if (allFound)
                    {
                        mergePlanByValue(localBest, *cachedSub[suffixBits]);
                        for (std::size_t m = 1; m < ctx.maskCount; ++m)
                        {
                            const std::size_t sub = m & suffixBits;
                            if (sub != 0)
                                mergePlanByValue(localSubmask[m], *cachedSub[sub]);
                        }
                        if (fast.prof.enabled)
                            ++const_cast<FastCache &>(fast).prof.submaskHits;
                        skippedViaSuffixCache = true;
                    }
                }
            }
            if (!skippedViaSuffixCache)
            {
                runExactSubtreeVisit(
                    ctx, mdl, pos + 1, state, usedMask, frameDepth, hasStagedCapper,
                    stagedCapTrPending, allowSuffixCacheLookup, useExactInc, scoreStack,
                    localOrders, localOrderSiteTmpl, localBest, localSubmask);
            }
            const int site = ctx.sites[pos];
            if (static_cast<std::size_t>(site) < fast.siteMinBuildableCost.size() &&
                state.remainingFunds < fast.siteMinBuildableCost[static_cast<std::size_t>(site)])
            {
                return;
            }
            const std::size_t nextUsedMask = usedMask | (std::size_t{1} << pos);
            if (ctx.exhaustive)
            {
                for (const int ti : input.sites[static_cast<std::size_t>(site)].buildableTemplateIndices)
                {
                    if (ti < 0 || ti >= static_cast<int>(input.templates.size()))
                        continue;
                    const MilliFunds tCost = Access::templateCostFor(mdl, site, ti, 0);
                    if (tCost <= 0 || tCost > state.remainingFunds)
                        continue;
                    auto next = state;
                    const auto sc = Access::quotePurchase(mdl, site, ti, 0, next, true);
                    const bool stagedCap = sc.utility <= 0 && canStageWave0Capper(ctx, mdl, pos, site, ti, state, sc);
                    const bool stagedCombatTr = sc.utility <= 0 && canStageCombatFerryHelper(mdl, site, ti, 0, state, sc);
                    const bool stagedCapTr = sc.utility <= 0 && !stagedCombatTr &&
                        canStageExactCapperFerry(ctx, mdl, pos, site, ti, state, sc);
                    if (sc.utility <= 0 && !stagedCombatTr && !stagedCapTr && !stagedCap)
                        continue;
                    Access::advancePurchase(mdl, next, sc, site);
                    localOrders.push_back(Access::purchaseOrder(mdl, site, sc));
                    localOrderSiteTmpl.emplace_back(site, ti);
                    const bool nextStagedCapTrPending =
                        (stagedCapTrPending || stagedCapTr) && !sc.usedBoughtCapperTransport;
                    runExactSubtreeVisit(
                        ctx, mdl, pos + 1, next, nextUsedMask, frameDepth,
                        hasStagedCapper || stagedCap, nextStagedCapTrPending,
                        allowSuffixCacheLookup, useExactInc, scoreStack,
                        localOrders, localOrderSiteTmpl, localBest, localSubmask);
                    localOrderSiteTmpl.pop_back();
                    localOrders.pop_back();
                }
                return;
            }
            const auto combined = buildExactSiteCandidates(
                ctx, mdl, pos, site, state, useExactInc ? &scoreStack[frameDepth][pos] : nullptr);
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
                if (useExactInc && pos + 1 < nSites)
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
                    ctx, mdl, pos + 1, next, nextUsedMask, childDepth,
                    hasStagedCapper || stagedCap, nextStagedCapTrPending,
                    allowSuffixCacheLookup, useExactInc, scoreStack,
                    localOrders, localOrderSiteTmpl, localBest, localSubmask);
                localOrderSiteTmpl.pop_back();
                localOrders.pop_back();
            }
        }

        void runExactSubtree(
            const ExactSearchCtx & ctx, const UnifiedProductionModel & mdl,
            std::size_t startPos, const GreedyTurnOutcome & startState,
            std::vector<ProductionBuildOrder> initOrders,
            std::vector<std::pair<int, int>> initOrderSiteTmpl,
            std::size_t initUsedMask, bool initStagedCapper, bool initStagedCapTrPending,
            bool allowSuffixCacheLookup, ProductionPlan & localBest,
            std::vector<ProductionPlan> & localSubmask)
        {
            const std::size_t nSites = ctx.sites.size();
            const auto & input = Access::input(mdl);
            const bool useExactInc = !ctx.exhaustive;
            std::vector<ExactScoreFrame> scoreStack;
            if (useExactInc)
            {
                scoreStack.resize(nSites + 1);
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
            }
            std::vector<ProductionBuildOrder> localOrders = std::move(initOrders);
            std::vector<std::pair<int, int>> localOrderSiteTmpl = std::move(initOrderSiteTmpl);
            runExactSubtreeVisit(
                ctx, mdl, startPos, startState, initUsedMask, 0,
                initStagedCapper, initStagedCapTrPending, allowSuffixCacheLookup, useExactInc,
                scoreStack, localOrders, localOrderSiteTmpl, localBest, localSubmask);
        }

        using BigAssignment = std::vector<int>;
        using BigRank = std::tuple<MilliFunds, MilliFunds, MilliFunds>;

        GreedyTurnOutcome replayBigAssignment(
            const UnifiedProductionModel & mdl, std::span<const int> sites,
            const GreedyTurnOutcome & initial, const BigAssignment & choices,
            std::vector<ProductionBuildOrder> * orders = nullptr, bool * hadZeroUtility = nullptr)
        {
            const auto & input = Access::input(mdl);
            auto state = initial;
            if (hadZeroUtility != nullptr)
                *hadZeroUtility = false;
            std::int32_t chosenCapperCount = 0;
            std::vector<std::size_t> activePos;
            activePos.reserve(sites.size());
            for (std::size_t pos = 0; pos < sites.size(); ++pos)
            {
                if (choices[pos] < 0)
                    continue;
                activePos.push_back(pos);
                if (input.templates[static_cast<std::size_t>(choices[pos])].canCapture)
                    ++chosenCapperCount;
            }
            if (activePos.size() >= 2)
            {
                std::ranges::sort(activePos, [&](std::size_t a, std::size_t b) {
                    const SpawnCanonTier tierA = spawnCanonTierOf(input.templates[static_cast<std::size_t>(choices[a])]);
                    const SpawnCanonTier tierB = spawnCanonTierOf(input.templates[static_cast<std::size_t>(choices[b])]);
                    const MilliFunds costA = (tierA == SpawnCanonTier::Direct || tierA == SpawnCanonTier::Indirect)
                        ? -Access::templateCostFor(mdl, sites[a], choices[a], 0) : 0;
                    const MilliFunds costB = (tierB == SpawnCanonTier::Direct || tierB == SpawnCanonTier::Indirect)
                        ? -Access::templateCostFor(mdl, sites[b], choices[b], 0) : 0;
                    const std::int32_t arrA = (tierA == SpawnCanonTier::Capper)
                        ? Access::siteMinCaptureArrival(mdl, sites[a]) : 0;
                    const std::int32_t arrB = (tierB == SpawnCanonTier::Capper)
                        ? Access::siteMinCaptureArrival(mdl, sites[b]) : 0;
                    return std::tuple{tierA, costA, arrA, a} < std::tuple{tierB, costB, arrB, b};
                });
            }
            bool stagedCapTrPending = false;
            for (const std::size_t pos : activePos)
            {
                const MilliFunds c = Access::templateCostFor(mdl, sites[pos], choices[pos], 0);
                if (c <= 0 || c > state.remainingFunds)
                {
                    if (hadZeroUtility != nullptr)
                        *hadZeroUtility = true;
                    return state;
                }
                const auto sc = Access::quotePurchase(mdl, sites[pos], choices[pos], 0, state, true);
                const bool stagedCombatTr =
                    sc.utility <= 0 && canStageCombatFerryHelper(mdl, sites[pos], choices[pos], 0, state, sc);
                const bool stagedCapTr = sc.utility <= 0 && !stagedCombatTr && chosenCapperCount > 0 &&
                    Access::canStageCapperFerryBase(mdl, sites[pos], choices[pos], state, sc, chosenCapperCount);
                if (sc.utility <= 0 && !stagedCombatTr && !stagedCapTr && hadZeroUtility != nullptr)
                    *hadZeroUtility = true;
                stagedCapTrPending = (stagedCapTrPending || stagedCapTr) && !sc.usedBoughtCapperTransport;
                Access::advancePurchase(mdl, state, sc, sites[pos]);
                if (orders != nullptr)
                    orders->push_back(Access::purchaseOrder(mdl, sites[pos], sc));
            }
            if (stagedCapTrPending && hadZeroUtility != nullptr)
                *hadZeroUtility = true;
            return state;
        }

        BigRank evalBigAssignmentRank(
            const UnifiedProductionModel & mdl, std::span<const int> sites, std::span<const int> futureSites,
            const GreedyTurnOutcome & initial, const BigAssignment & choices, bool projectActiveClaims)
        {
            if (!detail::threadLocalInUnifiedPool())
                pumpUiEventsIfDue();
            bool hadZero = false;
            const auto state = replayBigAssignment(mdl, sites, initial, choices, nullptr, &hadZero);
            if (hadZero)
                return BigRank{-1, -1, -1};
            return BigRank{
                state.utility + Access::tomorrowAfter(mdl, futureSites, state, projectActiveClaims),
                state.remainingFunds, state.utility};
        }

        struct BigAddition
        {
            std::size_t pos{0};
            int ti{-1};
            double key{0.0};
            MilliFunds utility{0};
        };

        void appendBigPackAdditions(
            const UnifiedProductionModel & mdl, std::span<const int> sites, std::size_t pos,
            const GreedyTurnOutcome & st, std::vector<BigAddition> & additions)
        {
            const int site = sites[pos];
            const auto opts = Access::paretoScoresForSite(
                mdl, site, st.remainingFunds, 0, Access::searchStateFromOutcome(mdl, st, site));
            int bestEffTi = -1;
            double bestEff = PROD_UNSET_EFFICIENCY;
            MilliFunds bestEffNet = 0;
            int bestRawTi = -1;
            MilliFunds bestRawNet = 0;
            for (const auto & sc : opts)
            {
                if (sc.utility <= 0)
                    continue;
                const MilliFunds netU = sc.utility;
                const double eff = static_cast<double>(netU) / static_cast<double>(std::max<MilliFunds>(1, sc.cost));
                if (eff > bestEff || (eff == bestEff && netU > bestEffNet))
                {
                    bestEff = eff;
                    bestEffTi = sc.templateIndex;
                    bestEffNet = netU;
                }
                if (netU > bestRawNet)
                {
                    bestRawNet = netU;
                    bestRawTi = sc.templateIndex;
                }
            }
            if (bestEffTi >= 0)
                additions.push_back({pos, bestEffTi, bestEff, bestEffNet});
            if (bestRawTi >= 0 && bestRawTi != bestEffTi)
                additions.push_back({pos, bestRawTi, static_cast<double>(bestRawNet), bestRawNet});
        }

        MilliFunds replaySingleTurnChoices(
            const GreedySearchCtx & ctx, std::span<const int> siteIndices, std::int32_t spawnTurn,
            const GreedyTurnOutcome & emptyOut, const std::vector<int> & ch, GreedyTurnOutcome & outState)
        {
            outState = emptyOut;
            for (std::size_t s = 0; s < siteIndices.size(); ++s)
            {
                const int ti = ch[s];
                if (ti < 0)
                    continue;
                const int sIdx = siteIndices[s];
                const MilliFunds c = Access::templateCostFor(ctx.mdl, sIdx, ti, spawnTurn);
                if (c <= 0 || c > outState.remainingFunds)
                    return -1;
                const CandidateScore sc = Access::quotePurchase(ctx.mdl, sIdx, ti, spawnTurn, outState, true);
                if (sc.utility <= 0 && !canStageCombatFerryHelper(ctx.mdl, sIdx, ti, spawnTurn, outState, sc))
                    return -1;
                Access::advancePurchase(ctx.mdl, outState, sc, sIdx);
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
                claimsOut.resize(fast.activeCapperProps.size());
                for (std::size_t i = 0; i < fast.activeCapperProps.size(); ++i)
                {
                    const std::size_t pi = static_cast<std::size_t>(fast.activeCapperProps[i]);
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

        BigRank priceSingleBigAssignment(
            const UnifiedProductionModel & mdl, std::span<const int> sites, std::span<const int> futureSites,
            const GreedyTurnOutcome & initial, const BigAssignment & choices, bool projectActiveClaims,
            std::unordered_map<BigAssignment, BigRank, AssignmentVecHash> & priced,
            BigRank & bestRank, BigAssignment & bestChoices,
            std::vector<std::pair<BigAssignment, BigRank>> * recordedEntries,
            bool countProf)
        {
            if (const auto it = priced.find(choices); it != priced.end())
                return it->second;
            if (countProf && Access::fastPtr(mdl) != nullptr && Access::fast(mdl).prof.enabled)
                ++const_cast<FastCache &>(Access::fast(mdl)).prof.bigEvals;
            const BigRank rank = evalBigAssignmentRank(
                mdl, sites, futureSites, initial, choices, projectActiveClaims);
            priced.emplace(choices, rank);
            if (recordedEntries != nullptr)
                recordedEntries->emplace_back(choices, rank);
            if (rank > bestRank)
            {
                bestRank = rank;
                bestChoices = choices;
            }
            return rank;
        }

        void runBigPackSeed(
            const UnifiedProductionModel & mdl, std::span<const int> sites, std::span<const int> futureSites,
            const GreedyTurnOutcome & initial, bool projectActiveClaims,
            std::unordered_map<BigAssignment, BigRank, AssignmentVecHash> & priced,
            BigRank & bestRank, BigAssignment & bestChoices, BigAssignment choices,
            std::vector<std::pair<BigAssignment, BigRank>> * recordedEntries, bool countProf)
        {
            BigRank incumbent = priceSingleBigAssignment(
                mdl, sites, futureSites, initial, choices, projectActiveClaims,
                priced, bestRank, bestChoices, recordedEntries, countProf);
            for (;;)
            {
                const auto state = replayBigAssignment(mdl, sites, initial, choices);
                std::vector<BigAddition> additions;
                for (std::size_t pos = 0; pos < sites.size(); ++pos)
                {
                    if (choices[pos] < 0)
                        appendBigPackAdditions(mdl, sites, pos, state, additions);
                }
                std::stable_sort(additions.begin(), additions.end(), [](const BigAddition & a, const BigAddition & b) {
                    return std::tie(a.key, a.utility) > std::tie(b.key, b.utility);
                });
                BigRank bestTake = incumbent;
                std::size_t bestAddPos = sites.size();
                int bestAddTi = -1;
                for (const auto & add : additions)
                {
                    choices[add.pos] = add.ti;
                    const BigRank take = priceSingleBigAssignment(
                        mdl, sites, futureSites, initial, choices, projectActiveClaims,
                        priced, bestRank, bestChoices, recordedEntries, countProf);
                    if (take > bestTake)
                    {
                        bestTake = take;
                        bestAddPos = add.pos;
                        bestAddTi = add.ti;
                    }
                    choices[add.pos] = -1;
                }
                if (bestAddPos >= sites.size() || bestAddTi < 0)
                    return;
                choices[bestAddPos] = bestAddTi;
                incumbent = bestTake;
            }
        }
    } // namespace

    ProductionPlan UnifiedProductionModel::planBuilds(std::span<const TilePoint> openFriendlySites,
                          MilliFunds spendableFunds,
                          std::span<const std::int32_t> claimedTurnOverride) const
    {
        ProductionPlan result;
        result.remainingFunds = std::max<MilliFunds>(0, spendableFunds);
        if (!valid() || m_input.templates.empty() || m_input.horizonTurns <= 1)
            return result;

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
        bool exhaustive = false;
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
            exhaustive = affordableSearchFits(openSiteIndices, spendableFunds);
            const bool useExactSearch = exhaustive || openSiteIndices.size() <= PROD_MAX_EXACT_SUBMASK_SITES;
            if (canCacheExact && m_marginalCacheMutex)
            {
                if (useExactSearch)
                {
                    const ExactSubsetPlanKey key = makeExactPlanKey(spendableFunds, openSiteIndices, baseClaimed);
                    std::shared_lock<std::shared_mutex> readLock(*m_marginalCacheMutex);
                    if (const auto it = m_fast->exactSubsetPlanCache.find(key); it != m_fast->exactSubsetPlanCache.end())
                    {
                        if (exhaustive && it->second.hasExh)
                            return it->second.exhPlan;
                        if (!exhaustive && it->second.hasPareto)
                            return it->second.paretoPlan;
                    }
                }
                else
                {
                    const BigOpenPlanKey bKey =
                        makeBigOpenPlanKey(spendableFunds, projectClaimsFlag, openSiteIndices, baseClaimed);
                    std::shared_lock<std::shared_mutex> readLock(*m_marginalCacheMutex);
                    if (const auto it = m_fast->bigOpenSitePlanCache.find(bKey); it != m_fast->bigOpenSitePlanCache.end())
                        return it->second;
                }
            }
        }

        if (m_marginalCacheMutex && m_fast && detail::threadLocalInUnifiedPool())
        {
            UnifiedProductionModel worker;
            {
                std::shared_lock<std::shared_mutex> readLock(*m_marginalCacheMutex);
                worker = cloneForParallelWorker();
            }
            result = worker.planBuilds(openFriendlySites, spendableFunds, claimedTurnOverride);
            if (canCacheExact && !openSiteIndices.empty() && spendableFunds > 0)
            {
                const bool useExactSearch = exhaustive || openSiteIndices.size() <= PROD_MAX_EXACT_SUBMASK_SITES;
                std::unique_lock<std::shared_mutex> writeLock(*m_marginalCacheMutex);
                if (useExactSearch && worker.m_fast)
                {
                    for (auto & [k, v] : worker.m_fast->exactSubsetPlanCache)
                    {
                        auto & dst = m_fast->exactSubsetPlanCache[k];
                        if (v.hasExh && !dst.hasExh)
                        {
                            dst.exhPlan = std::move(v.exhPlan);
                            dst.hasExh = true;
                        }
                        if (v.hasPareto && !dst.hasPareto)
                        {
                            dst.paretoPlan = std::move(v.paretoPlan);
                            dst.hasPareto = true;
                        }
                    }
                }
                else if (!useExactSearch)
                {
                    if (m_fast->bigOpenSitePlanCache.size() >= PROD_BIG_PLAN_CACHE_MAX_ENTRIES)
                        m_fast->bigOpenSitePlanCache.clear();
                    m_fast->bigOpenSitePlanCache.emplace(
                        makeBigOpenPlanKey(spendableFunds, projectClaimsFlag, openSiteIndices, baseClaimed), result);
                }
            }
            return result;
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

        const bool useExactSearch = exhaustive || openSiteIndices.size() <= PROD_MAX_EXACT_SUBMASK_SITES;
        if (!openSiteIndices.empty() && spendableFunds > 0 && canCacheExact)
        {
            if (useExactSearch)
            {
                const ExactSubsetPlanKey key = makeExactPlanKey(spendableFunds, openSiteIndices, baseClaimed);
                if (const auto it = m_fast->exactSubsetPlanCache.find(key); it != m_fast->exactSubsetPlanCache.end())
                {
                    if (exhaustive ? it->second.hasExh : it->second.hasPareto)
                    {
                        if (profOn)
                            ++m_fast->prof.submaskHits;
                        return exhaustive ? it->second.exhPlan : it->second.paretoPlan;
                    }
                }
            }
            else
            {
                const BigOpenPlanKey bKey =
                    makeBigOpenPlanKey(spendableFunds, projectClaimsFlag, openSiteIndices, baseClaimed);
                if (const auto it = m_fast->bigOpenSitePlanCache.find(bKey); it != m_fast->bigOpenSitePlanCache.end())
                {
                    if (profOn)
                        ++m_fast->prof.submaskHits;
                    return it->second;
                }
            }
        }

        const std::vector<double> baseCoverage = buildInitialCoverage();
        const GreedyTurnOutcome saveBaseState = initialProductionState(spendableFunds, baseCoverage, baseClaimed);
        const MilliFunds saveOnlyTomorrow = (m_input.horizonTurns <= 2)
            ? 0
            : evaluateTomorrowBest(
                  allOwnSiteIndices,
                  std::max<MilliFunds>(0, spendableFunds + scheduledIncomeForWave(1, baseClaimed) - m_input.nextTurnRepairBill),
                  searchStateFromOutcome(saveBaseState), 1, projectClaimsFlag);
        result.saveOnlyValue = saveOnlyTomorrow;
        result.tomorrowUtility = saveOnlyTomorrow;
        result.totalValue = saveOnlyTomorrow;
        result.choseSave = true;

        if (openSiteIndices.empty() || spendableFunds <= 0)
            return result;

        if (useExactSearch)
        {
            searchExactToday(openSiteIndices, allOwnSiteIndices, spendableFunds, baseCoverage, baseClaimed,
                             result, exhaustive, canCacheExact && projectClaimsFlag);
        }
        else
        {
            searchGreedyWithBigAlternatives(
                openSiteIndices, allOwnSiteIndices, spendableFunds, baseCoverage, baseClaimed, result,
                projectClaimsFlag);
        }

        result.choseSave = result.orders.empty() && result.saveOnlyValue > 0;
        if (canCacheExact && !useExactSearch)
        {
            if (m_fast->bigOpenSitePlanCache.size() >= PROD_BIG_PLAN_CACHE_MAX_ENTRIES)
                m_fast->bigOpenSitePlanCache.clear();
            m_fast->bigOpenSitePlanCache.emplace(
                makeBigOpenPlanKey(spendableFunds, projectClaimsFlag, openSiteIndices, baseClaimed), result);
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
            else if (eT >= prevH)
            {
                next.properties[i].enemyCapperTurn = next.horizonTurns;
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
                                  std::span<const std::int32_t> claimedTurnOverride) const
    {
        if (openFriendlySites.empty() || spendableFunds <= 0 || !valid())
            return 0;
        const ProductionPlan plan = planBuilds(openFriendlySites, spendableFunds, claimedTurnOverride);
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
        bool trySeeds, bool projectActiveClaims, bool exactIfSmall, bool allowCarryTail) const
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
                const CandidateScore sc = useIncremental
                    ? scoreSiteTemplateIncremental(siteIdx, ti, spawnTurn, emptyOut, initSlots[s][bi])
                    : scoreSiteTemplate(siteIdx, ti, spawnTurn, searchStateFromOutcome(emptyOut, siteIdx), nullptr);
                if (sc.utility > 0)
                    initScores[s].push_back(sc);
            }
        }

        const bool useCarryTail =
            allowCarryTail && (trySeeds || spawnTurn >= 1) && (spawnTurn + 1 < m_input.horizonTurns - 1);
        const bool useGreedyMemo = trySeeds && m_fast != nullptr;
        const std::size_t waveBkt = static_cast<std::size_t>(
            std::clamp<std::int32_t>(spawnTurn, 0, static_cast<std::int32_t>(PROD_WAVE_BUCKETS - 1)));
        const bool hasFrontOvermatch = m_fast && m_fast->snap().frontHasOvermatchMask.any();

        std::vector<std::uint8_t> used(nSites, 0);
        std::vector<std::vector<CachedTemplateScore>> curSlots;
        if (useIncremental)
            curSlots.resize(nSites);
        GreedyTurnOutcome best;
        MilliFunds bestScore = -1;
        GreedySearchCtx ctx{
            *this, siteIndices, budget, spawnTurn, projectActiveClaims, useCarryTail,
            useGreedyMemo, useIncremental, profOn,
            GreedyMemoHelperState{*this, siteIndices, spawnTurn, trySeeds, projectActiveClaims,
                                  exactIfSmall, waveBkt, hasFrontOvermatch},
            emptyOut, initScores, initSlots, curSlots, used, best, bestScore};
        const MilliFunds saveWaveScore = scoreGreedyStateValue(ctx, emptyOut);
        ctx.emptyOutScore = saveWaveScore;

        if (nSites <= 2 && (exactIfSmall || trySeeds))
        {
            GreedyTurnOutcome exactBest = emptyOut;
            MilliFunds exactBestScore = saveWaveScore;
            runSingleTurnSmallExactDfs(ctx, 0, emptyOut, exactBest, exactBestScore);
            return exactBest;
        }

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
            return best;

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
            auto sortedCands = sortedPositiveCandidates(initScores[static_cast<std::size_t>(seedS)]);
            pruneExactDominatedCandidates(*this, siteIndices[static_cast<std::size_t>(seedS)], sortedCands);
            std::vector<int> seedTemplates;
            seedTemplates.reserve(sortedCands.size() + 2);
            for (const auto & sc : sortedCands)
                seedTemplates.push_back(sc.templateIndex);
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
            std::vector<std::vector<int>> candidatesBySite(nSites);
            for (std::size_t s = 0; s < nSites; ++s)
            {
                auto sorted = sortedPositiveCandidates(initScores[s]);
                pruneExactDominatedCandidates(*this, siteIndices[s], sorted);
                candidatesBySite[s].reserve(sorted.size());
                for (const auto & sc : sorted)
                    candidatesBySite[s].push_back(sc.templateIndex);
            }
            std::unordered_map<std::vector<int>, std::uint8_t, AssignmentVecHash> seenTrial;
            seenTrial.emplace(bestChoices, 1);
            const auto replayChoices = [&](const std::vector<int> & ch, GreedyTurnOutcome & outState) {
                return replaySingleTurnChoices(ctx, siteIndices, spawnTurn, emptyOut, ch, outState);
            };
            const auto choiceCost = [&](std::size_t s, int ti) -> MilliFunds {
                return ti < 0 ? 0 : templateCostFor(siteIndices[s], ti, spawnTurn);
            };
            for (;;)
            {
                const std::vector<int> start = bestChoices;
                for (std::size_t s = 0; s < nSites; ++s)
                {
                    const std::vector<int> base = bestChoices;
                    const MilliFunds baseRemFunds = best.remainingFunds;
                    const MilliFunds oldC = choiceCost(s, base[s]);
                    const MilliFunds maxSiteB = baseRemFunds + oldC;
                    std::vector<int> alts = candidatesBySite[s];
                    alts.push_back(-1);
                    for (const int ti : alts)
                    {
                        if (ti == base[s])
                            continue;
                        const MilliFunds newC = choiceCost(s, ti);
                        if (newC > maxSiteB)
                            continue;
                        std::vector<int> trial = base;
                        trial[s] = ti;
                        if (seenTrial.emplace(trial, 1).second)
                        {
                            const MilliFunds trScore = replayChoices(trial, scratchOut);
                            if (std::tie(trScore, scratchOut.remainingFunds, scratchOut.utility) >
                                std::tie(bestScore, best.remainingFunds, best.utility))
                            {
                                bestScore = trScore;
                                best = scratchOut;
                                bestChoices = trial;
                            }
                        }
                        if (newC >= oldC)
                            continue;
                        const MilliFunds remAfter = baseRemFunds + oldC - newC;
                        for (std::size_t o = 0; o < nSites; ++o)
                        {
                            if (o == s)
                                continue;
                            const MilliFunds oOldCost = choiceCost(o, base[o]);
                            const MilliFunds oldOBudget = baseRemFunds + oOldCost;
                            const MilliFunds newOBudget = remAfter + oOldCost;
                            for (const int oti : candidatesBySite[o])
                            {
                                if (oti == base[o])
                                    continue;
                                const MilliFunds oCost = choiceCost(o, oti);
                                if (oCost <= oldOBudget || oCost > newOBudget)
                                    continue;
                                trial[o] = oti;
                                if (seenTrial.emplace(trial, 1).second)
                                {
                                    const MilliFunds pScore = replayChoices(trial, scratchOut);
                                    if (std::tie(pScore, scratchOut.remainingFunds, scratchOut.utility) >
                                        std::tie(bestScore, best.remainingFunds, best.utility))
                                    {
                                        bestScore = pScore;
                                        best = scratchOut;
                                        bestChoices = trial;
                                    }
                                }
                            }
                            trial[o] = base[o];
                        }
                    }
                }
                if (bestChoices == start)
                    break;
            }
        }
        return best;
    }

    MilliFunds UnifiedProductionModel::evaluateWaveCarryoverLp(
        std::span<const int> allOwnSites, const GreedyTurnOutcome & postWave, std::int32_t nextWave,
        bool projectActiveClaims) const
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
                *this, allOwnSites, postWave, tau, tauInc, availTau, projectActiveClaims);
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

        if (nextWave + 1 < m_input.horizonTurns - 1 && m_fast && m_fast->maxOwnBuildableCost > 0)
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
                    ? evalCarryWaveStep(*this, allOwnSites, postWave, nextWave, 0, initIncome, projectActiveClaims).first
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
                                *this, allOwnSites, postWave, wTau, 0, waveIncs[nextIncIdx], projectActiveClaims).first;
                        }
                        ++nextIncIdx;
                    }
                    const MilliFunds withCarryGain = evalCarryWaveStep(
                        *this, allOwnSites, postWave, ut.tau, 0, ut.bankWithCarry, projectActiveClaims).first;
                    const MilliFunds baseBankGain = evalCarryWaveStep(
                        *this, allOwnSites, postWave, ut.tau, 0, ut.bankIncome, projectActiveClaims).first;
                    const MilliFunds foregone = std::max(baseBankGain, cumSingleWaveBase);
                    if (withCarryGain > foregone)
                        bestValue = std::max(bestValue, withCarryGain - foregone);
                }
            }
        }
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
        bool projectActiveClaims) const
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
                activeClaims.resize(m_fast->activeCapperProps.size());
                for (std::size_t i = 0; i < m_fast->activeCapperProps.size(); ++i)
                {
                    const std::size_t pi = static_cast<std::size_t>(m_fast->activeCapperProps[i]);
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
        GreedyTurnOutcome out = canAffordAny
            ? evaluateSingleTurnGreedy(allOwnSites, waveFunds, startWave, state,
                                       startWave == 1 && allOwnSites.size() <= 2, projectActiveClaims, false, true)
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
                    totalFuture += evaluateTomorrowBest(
                        allOwnSites, nextFunds, searchStateFromOutcome(out), nextWave, projectActiveClaims);
                }
                else if (out.remainingFunds > 0 && nextFunds > 0)
                {
                    totalFuture += evaluateWaveCarryoverLp(allOwnSites, out, nextWave, projectActiveClaims);
                }
            }
        }

        if (m_fast)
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
                activeClaims.resize(m_fast->activeCapperProps.size());
                for (std::size_t i = 0; i < m_fast->activeCapperProps.size(); ++i)
                {
                    const std::size_t pi = static_cast<std::size_t>(m_fast->activeCapperProps[i]);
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
                                                     bool projectActiveClaims) const
    {
        if (m_input.horizonTurns <= 2)
            return 0;
        const MilliFunds tomorrowFunds = std::max<MilliFunds>(
            0, state.remainingFunds + scheduledIncomeForWave(1, state.claims) - m_input.nextTurnRepairBill);
        return evaluateTomorrowBest(sites, tomorrowFunds, searchStateFromOutcome(state), 1, projectActiveClaims);
    }

    ProductionBuildOrder UnifiedProductionModel::purchaseOrder(int site, const CandidateScore & sc) const
    {
        return {.tile = m_input.sites[site].tile, .unitId = m_input.templates[sc.templateIndex].unitId,
                .templateIndex = sc.templateIndex, .cost = sc.cost, .survivingCapital = sc.survivingCapital, .utility = sc.utility,
                .capperGain = sc.capperGain, .combatGain = sc.combatGain, .transportGain = sc.transportGain,
                .resupplyGain = sc.resupplyGain, .rescuedFuelMask = sc.rescuedFuelMask.lo, .arrivalTurns = sc.arrivalTurns};
    }

    bool UnifiedProductionModel::affordableSearchFits(std::span<const int> sites, MilliFunds funds) const
    {
        std::map<MilliFunds, std::size_t> counts{{0, 1}};
        std::size_t total = 1;
        for (const int site : sites)
        {
            auto next = counts;
            for (const int ti : m_input.sites[site].buildableTemplateIndices)
            {
                if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                    continue;
                const MilliFunds cost = templateCostFor(site, ti, 0);
                if (cost <= 0 || cost > funds)
                    continue;
                for (const auto & [spent, ways] : counts)
                {
                    if (spent > funds - cost)
                        break;
                    total += ways;
                    if (total > PROD_EXHAUSTIVE_PLAN_LIMIT)
                        return false;
                    next[spent + cost] += ways;
                }
            }
            counts = std::move(next);
        }
        return true;
    }

    void UnifiedProductionModel::searchExactToday(
        std::span<const int> sites, std::span<const int> futureSites,
        MilliFunds funds, const std::vector<double> & coverage,
        const std::vector<std::int32_t> & claims, ProductionPlan & best, bool exhaustive,
        bool cacheSubsets) const
    {
        const bool profOn = m_fast && m_fast->prof.enabled;
        if (profOn)
        {
            ++m_fast->prof.exactCalls;
            if (exhaustive)
                ++m_fast->prof.exactExhCalls;
        }
        FastCache::ScopedTimer exactTimer(profOn, m_fast ? &m_fast->prof.exactNs : nullptr);
        const GreedyTurnOutcome rootState = initialProductionState(funds, coverage, claims);
        const std::size_t nSites = sites.size();
        const bool trackSubmasks = cacheSubsets && m_fast && nSites > 0 && nSites <= PROD_MAX_EXACT_SUBMASK_SITES;
        const std::size_t maskCount = trackSubmasks ? (std::size_t{1} << nSites) : 0;
        std::vector<ProductionPlan> bestSubmask(maskCount, best);

        const auto makeSubmaskKey = [&](std::size_t m) -> ExactSubsetPlanKey {
            std::vector<int> subSites;
            subSites.reserve(nSites);
            for (std::size_t p = 0; p < nSites; ++p)
            {
                if ((m & (std::size_t{1} << p)) != 0)
                    subSites.push_back(sites[p]);
            }
            return makeExactPlanKey(funds, subSites, claims);
        };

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

        const ExactSearchCtx ctx{
            *this, sites, futureSites, funds, rootState, exhaustive, cacheSubsets, trackSubmasks,
            maskCount, laterSiteHasCapperTransport, laterMinEmbarkCapperCost, laterEmbarkCapperSites,
            rootUtilBySiteTmpl};

        const int exactThreads = resolvedUnifiedThreadCount();
        bool ranParallel = false;
        if (m_fast && nSites >= PROD_PARALLEL_EXACT_MIN_SITES &&
            exactThreads > 1 && !detail::threadLocalInUnifiedPool())
        {
            struct ExactRootBranch
            {
                GreedyTurnOutcome state;
                std::vector<ProductionBuildOrder> orders;
                std::vector<std::pair<int, int>> orderSiteTmpl;
                std::size_t usedMask{0};
                bool stagedCapper{false};
                bool stagedCapTrPending{false};
            };
            bool rootSkippedViaSuffix = false;
            if (trackSubmasks && nSites > 1)
            {
                const std::size_t suffixBits = ((std::size_t{1} << nSites) - 1) & ~std::size_t{1};
                const auto fullIt = m_fast->exactSubsetPlanCache.find(makeSubmaskKey(suffixBits));
                if (fullIt != m_fast->exactSubsetPlanCache.end() &&
                    (exhaustive ? fullIt->second.hasExh : fullIt->second.hasPareto))
                {
                    std::vector<const ProductionPlan *> cachedSub(maskCount, nullptr);
                    bool allFound = true;
                    for (std::size_t sub = suffixBits; sub != 0; sub = (sub - 1) & suffixBits)
                    {
                        const auto sIt = m_fast->exactSubsetPlanCache.find(makeSubmaskKey(sub));
                        if (sIt == m_fast->exactSubsetPlanCache.end() ||
                            !(exhaustive ? sIt->second.hasExh : sIt->second.hasPareto))
                        {
                            allFound = false;
                            break;
                        }
                        cachedSub[sub] = exhaustive ? &sIt->second.exhPlan : &sIt->second.paretoPlan;
                    }
                    if (allFound)
                    {
                        mergePlanByValue(best, *cachedSub[suffixBits]);
                        for (std::size_t m = 1; m < maskCount; ++m)
                        {
                            const std::size_t sub = m & suffixBits;
                            if (sub != 0)
                                mergePlanByValue(bestSubmask[m], *cachedSub[sub]);
                        }
                        if (profOn)
                            ++m_fast->prof.submaskHits;
                        rootSkippedViaSuffix = true;
                    }
                }
            }
            std::vector<ExactRootBranch> rootBranches;
            if (!rootSkippedViaSuffix)
            {
                ExactRootBranch skipBr;
                skipBr.state = rootState;
                rootBranches.push_back(std::move(skipBr));
            }
            const int site0 = sites[0];
            if (static_cast<std::size_t>(site0) >= m_fast->siteMinBuildableCost.size() ||
                rootState.remainingFunds >= m_fast->siteMinBuildableCost[static_cast<std::size_t>(site0)])
            {
                if (exhaustive)
                {
                    for (const int ti : m_input.sites[static_cast<std::size_t>(site0)].buildableTemplateIndices)
                    {
                        if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                            continue;
                        const MilliFunds tCost = templateCostFor(site0, ti, 0);
                        if (tCost <= 0 || tCost > rootState.remainingFunds)
                            continue;
                        auto next = rootState;
                        const auto sc = quotePurchase(site0, ti, 0, next, true);
                        const bool stagedCap = sc.utility <= 0 && canStageWave0Capper(ctx, *this, 0, site0, ti, rootState, sc);
                        const bool stagedCombatTr = sc.utility <= 0 && canStageCombatFerryHelper(*this, site0, ti, 0, rootState, sc);
                        const bool stagedCapTr =
                            sc.utility <= 0 && !stagedCombatTr && canStageExactCapperFerry(ctx, *this, 0, site0, ti, rootState, sc);
                        if (sc.utility <= 0 && !stagedCombatTr && !stagedCapTr && !stagedCap)
                            continue;
                        advancePurchase(next, sc, site0);
                        ExactRootBranch br;
                        br.state = std::move(next);
                        br.orders.push_back(purchaseOrder(site0, sc));
                        br.orderSiteTmpl.emplace_back(site0, ti);
                        br.usedMask = std::size_t{1};
                        br.stagedCapper = stagedCap;
                        br.stagedCapTrPending = stagedCapTr;
                        rootBranches.push_back(std::move(br));
                    }
                }
                else
                {
                    std::vector<CachedTemplateScore> rootSlots(
                        m_input.sites[static_cast<std::size_t>(site0)].buildableTemplateIndices.size());
                    const auto combined = buildExactSiteCandidates(ctx, *this, 0, site0, rootState, &rootSlots);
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
                        br.usedMask = std::size_t{1};
                        br.stagedCapper = stagedCap;
                        br.stagedCapTrPending = stagedCapTr;
                        rootBranches.push_back(std::move(br));
                    }
                }
            }
            const int branchCount = static_cast<int>(rootBranches.size());
            if (branchCount >= PROD_PARALLEL_EXACT_MIN_BRANCHES)
            {
                prewarmFutureSitesBeforeFreeze(*this, futureSites);
                FastCache::StaticCache::ScopedFreeze scFreeze(m_fast->sc.get());
                ranParallel = true;
                const int numWorkers = std::min(exactThreads, branchCount);
                std::vector<UnifiedProductionModel> workers;
                workers.reserve(static_cast<std::size_t>(numWorkers));
                for (int w = 0; w < numWorkers; ++w)
                {
                    workers.push_back(cloneForParallelWorker());
                    if (workers.back().m_fast)
                        workers.back().m_fast->masterTomorrowReadCache = m_fast.get();
                }
                struct ExactBranchOut
                {
                    ProductionPlan best;
                    std::vector<ProductionPlan> submask;
                };
                std::vector<ExactBranchOut> branchOuts(static_cast<std::size_t>(branchCount));
                for (auto & bo : branchOuts)
                {
                    bo.best = best;
                    bo.submask = bestSubmask;
                }
                UnifiedThreadPool::instance().parallelFor(
                    branchCount, numWorkers,
                    [&](int workerIdx, int bIdx) {
                        const auto & br = rootBranches[static_cast<std::size_t>(bIdx)];
                        auto & out = branchOuts[static_cast<std::size_t>(bIdx)];
                        runExactSubtree(
                            ctx, workers[static_cast<std::size_t>(workerIdx)],
                            1, br.state, br.orders, br.orderSiteTmpl, br.usedMask, br.stagedCapper,
                            br.stagedCapTrPending, false, out.best, out.submask);
                    });
                for (int bIdx = 0; bIdx < branchCount; ++bIdx)
                {
                    const auto & bo = branchOuts[static_cast<std::size_t>(bIdx)];
                    mergePlanByValue(best, bo.best);
                    if (trackSubmasks)
                    {
                        for (std::size_t m = 1; m < maskCount; ++m)
                            mergePlanByValue(bestSubmask[m], bo.submask[m]);
                    }
                }
                for (auto & worker : workers)
                {
                    if (worker.m_fast)
                        mergeWorkerTomorrowCache(*m_fast, *worker.m_fast);
                }
            }
            else
            {
                ranParallel = true;
                for (auto & br : rootBranches)
                {
                    runExactSubtree(
                        ctx, *this, 1, br.state, std::move(br.orders), std::move(br.orderSiteTmpl),
                        br.usedMask, br.stagedCapper, br.stagedCapTrPending, true, best, bestSubmask);
                }
            }
        }
        if (!ranParallel)
            runExactSubtree(ctx, *this, 0, rootState, {}, {}, 0, false, false, true, best, bestSubmask);

        if (trackSubmasks)
        {
            for (std::size_t m = 1; m < maskCount; ++m)
            {
                const ExactSubsetPlanKey key = makeSubmaskKey(m);
                auto & plan = bestSubmask[m];
                plan.choseSave = plan.orders.empty() && plan.saveOnlyValue > 0;
                auto & entry = m_fast->exactSubsetPlanCache[key];
                if (exhaustive)
                {
                    if (!entry.hasExh)
                    {
                        entry.exhPlan = std::move(plan);
                        entry.hasExh = true;
                    }
                }
                else
                {
                    if (!entry.hasPareto)
                    {
                        entry.paretoPlan = std::move(plan);
                        entry.hasPareto = true;
                    }
                }
            }
        }
        else if (cacheSubsets && m_fast && !sites.empty())
        {
            const ExactSubsetPlanKey key = makeExactPlanKey(funds, sites, claims);
            ProductionPlan cachedPlan = best;
            cachedPlan.choseSave = cachedPlan.orders.empty() && cachedPlan.saveOnlyValue > 0;
            auto & entry = m_fast->exactSubsetPlanCache[key];
            if (exhaustive && !entry.hasExh)
            {
                entry.exhPlan = std::move(cachedPlan);
                entry.hasExh = true;
            }
            else if (!exhaustive && !entry.hasPareto)
            {
                entry.paretoPlan = std::move(cachedPlan);
                entry.hasPareto = true;
            }
        }
    }

    void UnifiedProductionModel::searchGreedyWithBigAlternatives(
        std::span<const int> sites, std::span<const int> futureSites,
        MilliFunds funds, const std::vector<double> & coverage,
        const std::vector<std::int32_t> & claims, ProductionPlan & best,
        bool projectActiveClaims) const
    {
        const bool profOn = m_fast && m_fast->prof.enabled;
        if (profOn)
            ++m_fast->prof.bigCalls;
        FastCache::ScopedTimer bigTimer(profOn, m_fast ? &m_fast->prof.bigNs : nullptr);
        const BigAssignment empty(sites.size(), -1);
        BigAssignment bestChoices = empty;
        BigRank bestRank{best.totalValue, best.remainingFunds, best.todayUtility};
        std::unordered_map<BigAssignment, BigRank, AssignmentVecHash> priced;
        priced.reserve(PROD_PRICED_ASSIGNMENT_INITIAL_BUCKETS);
        priced.emplace(empty, bestRank);
        const auto initial = initialProductionState(funds, coverage, claims);

        const auto price = [&](const BigAssignment & choices) {
            return priceSingleBigAssignment(
                *this, sites, futureSites, initial, choices, projectActiveClaims,
                priced, bestRank, bestChoices, nullptr, true);
        };

        std::vector<BigAssignment> seedJobs;
        seedJobs.reserve(1 + sites.size() * 2);
        seedJobs.push_back(empty);
        for (std::size_t pos = 0; pos < sites.size(); ++pos)
        {
            const int sIdx = sites[pos];
            const auto posScores = paretoScoresForSite(
                sIdx, funds, 0, searchStateFromOutcome(initial, sIdx));
            int topRaw = -1;
            MilliFunds topRawNet = 0;
            int topEff = -1;
            double topEffVal = PROD_UNSET_EFFICIENCY;
            MilliFunds topEffNet = 0;
            for (const auto & sc : posScores)
            {
                if (sc.utility <= 0 || sc.templateIndex < 0)
                    continue;
                const MilliFunds netU = sc.utility;
                if (netU > topRawNet)
                {
                    topRaw = sc.templateIndex;
                    topRawNet = netU;
                }
                const double eff = static_cast<double>(netU) / static_cast<double>(std::max<MilliFunds>(1, sc.cost));
                if (eff > topEffVal || (eff == topEffVal && netU > topEffNet))
                {
                    topEffVal = eff;
                    topEff = sc.templateIndex;
                    topEffNet = netU;
                }
            }
            std::vector<int> seededTis;
            if (topRaw >= 0)
            {
                seededTis.push_back(topRaw);
                auto seed = empty;
                seed[pos] = topRaw;
                seedJobs.push_back(std::move(seed));
            }
            if (topEff >= 0 && topEff != topRaw)
            {
                seededTis.push_back(topEff);
                auto seed = empty;
                seed[pos] = topEff;
                seedJobs.push_back(std::move(seed));
            }
            if (m_fast && m_fast->snap().transportTablesReady && m_fast->anyCombatTransportTemplate &&
                m_fast->snap().totalLiveIdleCombatTransportCount == 0 && initial.combatTransportSlots == 0)
            {
                const auto & snap = m_fast->snap();
                int bestStagedTi = -1;
                MilliFunds bestStagedCost = std::numeric_limits<MilliFunds>::max();
                for (const int cti : m_input.sites[static_cast<std::size_t>(sIdx)].buildableTemplateIndices)
                {
                    if (cti < 0 || std::ranges::find(seededTis, cti) != seededTis.end() ||
                        cti >= static_cast<int>(m_input.templates.size()))
                    {
                        continue;
                    }
                    const auto & ct = m_input.templates[static_cast<std::size_t>(cti)];
                    const MilliFunds ctCost = templateCostFor(sIdx, cti, 0);
                    if (!ct.isTransporter || ct.loadingPlace <= 0 || ctCost <= 0 || ctCost > funds)
                        continue;
                    const std::size_t stKey =
                        static_cast<std::size_t>(sIdx) * m_input.templates.size() + static_cast<std::size_t>(cti);
                    if (stKey < snap.transportBySiteTmpl.size() &&
                        !snap.transportBySiteTmpl[stKey].factoryCombatLegs.empty() &&
                        snap.transportBySiteTmpl[stKey].maxInterceptLoss < ctCost &&
                        ctCost < bestStagedCost)
                    {
                        bestStagedCost = ctCost;
                        bestStagedTi = cti;
                    }
                }
                if (bestStagedTi >= 0)
                {
                    auto seed = empty;
                    seed[pos] = bestStagedTi;
                    seedJobs.push_back(std::move(seed));
                }
            }
            if (m_fast && m_fast->snap().transportTablesReady && m_fast->anyTransportTemplate &&
                initial.boughtCapperTransportSlots == 0)
            {
                const auto & snap = m_fast->snap();
                int bestCapTrTi = -1;
                MilliFunds bestCapTrCost = std::numeric_limits<MilliFunds>::max();
                for (const int trTi : m_input.sites[static_cast<std::size_t>(sIdx)].buildableTemplateIndices)
                {
                    if (trTi < 0 || std::ranges::find(seededTis, trTi) != seededTis.end() ||
                        trTi >= static_cast<int>(m_input.templates.size()))
                    {
                        continue;
                    }
                    const auto & trT = m_input.templates[static_cast<std::size_t>(trTi)];
                    const MilliFunds trCost = templateCostFor(sIdx, trTi, 0);
                    if (!trT.isTransporter || trT.loadingPlace <= 0 || trCost <= 0 || trCost > funds)
                        continue;
                    const std::size_t stKey =
                        static_cast<std::size_t>(sIdx) * m_input.templates.size() + static_cast<std::size_t>(trTi);
                    if (stKey < snap.transportBySiteTmpl.size() &&
                        !snap.transportBySiteTmpl[stKey].capperLegs.empty() &&
                        snap.transportBySiteTmpl[stKey].maxInterceptLoss < trCost &&
                        trCost < bestCapTrCost)
                    {
                        bool hasOffLandmassLeg = false;
                        for (const auto & leg : snap.transportBySiteTmpl[stKey].capperLegs)
                        {
                            const std::size_t pi = static_cast<std::size_t>(leg.propIdx);
                            if (pi >= m_fast->ownSiteCapperWalkFloorBase.size() ||
                                m_fast->ownSiteCapperWalkFloorBase[pi] >= UNIFIED_PROD_UNREACHABLE_TURNS)
                            {
                                hasOffLandmassLeg = true;
                                break;
                            }
                        }
                        if (hasOffLandmassLeg)
                        {
                            bestCapTrCost = trCost;
                            bestCapTrTi = trTi;
                        }
                    }
                }
                if (bestCapTrTi >= 0)
                {
                    std::size_t bestCapPos = sites.size();
                    int bestCapTi = -1;
                    MilliFunds bestCapCost = std::numeric_limits<MilliFunds>::max();
                    const MilliFunds remAfterTr = funds - bestCapTrCost;
                    for (std::size_t op = 0; op < sites.size(); ++op)
                    {
                        if (op == pos)
                            continue;
                        const int osIdx = sites[op];
                        for (const int cti : m_input.sites[static_cast<std::size_t>(osIdx)].buildableTemplateIndices)
                        {
                            if (cti < 0 || cti >= static_cast<int>(m_input.templates.size()) ||
                                !m_input.templates[static_cast<std::size_t>(cti)].canCapture)
                            {
                                continue;
                            }
                            const std::size_t cKey =
                                static_cast<std::size_t>(osIdx) * m_input.templates.size() + static_cast<std::size_t>(cti);
                            if (cKey >= snap.boughtTransportBySiteCapTmpl.size() ||
                                snap.boughtTransportBySiteCapTmpl[cKey].empty())
                            {
                                continue;
                            }
                            const MilliFunds cCost = templateCostFor(osIdx, cti, 0);
                            if (cCost > 0 && cCost <= remAfterTr && cCost < bestCapCost)
                            {
                                bestCapCost = cCost;
                                bestCapPos = op;
                                bestCapTi = cti;
                            }
                        }
                    }
                    if (bestCapPos < sites.size() && bestCapTi >= 0)
                    {
                        auto seed = empty;
                        seed[pos] = bestCapTrTi;
                        seed[bestCapPos] = bestCapTi;
                        seedJobs.push_back(std::move(seed));
                    }
                }
            }
        }

        const int bigThreads = resolvedUnifiedThreadCount();
        std::vector<UnifiedProductionModel> bigWorkers;
        std::optional<FastCache::StaticCache::ScopedFreeze> scFreeze;
        if (m_fast && bigThreads > 1 && !detail::threadLocalInUnifiedPool() &&
            seedJobs.size() >= PROD_PARALLEL_BIG_MIN_JOBS)
        {
            prewarmFutureSitesBeforeFreeze(*this, futureSites);
            scFreeze.emplace(m_fast->sc.get());
            const int numWorkers = std::min(bigThreads, static_cast<int>(seedJobs.size()));
            bigWorkers.reserve(static_cast<std::size_t>(numWorkers));
            for (int w = 0; w < numWorkers; ++w)
            {
                bigWorkers.push_back(cloneForParallelWorker());
                bigWorkers.back().m_fast->masterTomorrowReadCache = m_fast.get();
            }
            struct SeedPackOut
            {
                BigRank bestRank{-1, -1, -1};
                BigAssignment bestChoices;
                std::vector<std::pair<BigAssignment, BigRank>> pricedEntries;
            };
            std::vector<SeedPackOut> seedOuts(seedJobs.size());
            UnifiedThreadPool::instance().parallelFor(
                static_cast<int>(seedJobs.size()), numWorkers,
                [&](int workerIdx, int jIdx) {
                    auto & out = seedOuts[static_cast<std::size_t>(jIdx)];
                    std::unordered_map<BigAssignment, BigRank, AssignmentVecHash> localPriced;
                    localPriced.reserve(PROD_PRICED_ASSIGNMENT_INITIAL_BUCKETS);
                    localPriced.emplace(empty, bestRank);
                    out.bestRank = bestRank;
                    out.bestChoices = empty;
                    runBigPackSeed(
                        bigWorkers[static_cast<std::size_t>(workerIdx)], sites, futureSites, initial,
                        projectActiveClaims, localPriced, out.bestRank, out.bestChoices,
                        seedJobs[static_cast<std::size_t>(jIdx)], &out.pricedEntries, false);
                });
            for (auto & so : seedOuts)
            {
                for (auto & [ch, rk] : so.pricedEntries)
                    priced.emplace(std::move(ch), rk);
                if (so.bestRank > bestRank)
                {
                    bestRank = so.bestRank;
                    bestChoices = std::move(so.bestChoices);
                }
            }
            for (auto & worker : bigWorkers)
            {
                if (worker.m_fast)
                    mergeWorkerTomorrowCache(*m_fast, *worker.m_fast);
            }
        }
        else
        {
            for (const auto & jobSeed : seedJobs)
            {
                runBigPackSeed(
                    *this, sites, futureSites, initial, projectActiveClaims,
                    priced, bestRank, bestChoices, jobSeed, nullptr, true);
            }
        }

        const auto cost = [&](std::size_t sPos, int ti) -> MilliFunds {
            return ti < 0 ? 0 : templateCostFor(sites[sPos], ti, 0);
        };
        for (;;)
        {
            const BigAssignment start = bestChoices;
            BigAssignment cachedOtherBase;
            std::vector<std::vector<CandidateScore>> cachedOtherScored(sites.size());
            std::vector<std::uint8_t> cachedOtherReady(sites.size(), 0);
            MilliFunds cachedMaxBaseCost = 0;
            for (std::size_t pos = 0; pos < sites.size(); ++pos)
            {
                const BigAssignment base = bestChoices;
                const auto state = replayBigAssignment(*this, sites, initial, base);
                BigAssignment withoutPos = base;
                withoutPos[pos] = -1;
                const auto stateWithoutPos = (base[pos] < 0)
                    ? state : replayBigAssignment(*this, sites, initial, withoutPos);
                if (cachedOtherBase != base)
                {
                    cachedOtherBase = base;
                    std::fill(cachedOtherReady.begin(), cachedOtherReady.end(), 0);
                    cachedMaxBaseCost = 0;
                    for (std::size_t p = 0; p < sites.size(); ++p)
                        cachedMaxBaseCost = std::max(cachedMaxBaseCost, cost(p, base[p]));
                }
                const MilliFunds oldCost = cost(pos, base[pos]);
                const auto altScores = sortedPositiveCandidates(paretoScoresForSite(
                    sites[pos], stateWithoutPos.remainingFunds, 0,
                    searchStateFromOutcome(stateWithoutPos, sites[pos])));
                std::vector<int> alternatives;
                alternatives.reserve(altScores.size() + 1);
                for (const auto & sc : altScores)
                    alternatives.push_back(sc.templateIndex);
                alternatives.push_back(-1);

                std::vector<BigAssignment> pendingTrials;
                std::unordered_map<BigAssignment, std::uint8_t, AssignmentVecHash> seenTrial;
                const auto queueTrial = [&](const BigAssignment & tr) {
                    if (!priced.contains(tr) && seenTrial.emplace(tr, 1).second)
                        pendingTrials.push_back(tr);
                };
                for (const int ti : alternatives)
                {
                    if (ti == base[pos])
                        continue;
                    auto trial = base;
                    trial[pos] = ti;
                    queueTrial(trial);
                    if (cost(pos, ti) >= oldCost)
                        continue;
                    const MilliFunds rem = state.remainingFunds + oldCost - cost(pos, ti);
                    for (std::size_t other = 0; other < sites.size(); ++other)
                    {
                        if (other == pos)
                            continue;
                        if (cachedOtherReady[other] == 0)
                        {
                            cachedOtherReady[other] = 1;
                            cachedOtherScored[other].clear();
                            BigAssignment withoutOther = base;
                            withoutOther[other] = -1;
                            const auto stateWithoutOther = (base[other] < 0)
                                ? state : replayBigAssignment(*this, sites, initial, withoutOther);
                            const MilliFunds maxOtherBudget = state.remainingFunds + cachedMaxBaseCost + cost(other, base[other]);
                            const auto & buildables = m_input.sites[static_cast<std::size_t>(sites[other])].buildableTemplateIndices;
                            cachedOtherScored[other].reserve(buildables.size());
                            for (const int uti : buildables)
                            {
                                if (uti < 0 || uti >= static_cast<int>(m_input.templates.size()))
                                    continue;
                                if (templateCostFor(sites[other], uti, 0) > maxOtherBudget)
                                    continue;
                                const auto sc = quotePurchaseReadOnly(sites[other], uti, 0, stateWithoutOther);
                                if (sc.utility > 0)
                                    cachedOtherScored[other].push_back(sc);
                            }
                            cachedOtherScored[other] = sortedPositiveCandidates(std::move(cachedOtherScored[other]));
                        }
                        const MilliFunds oldOtherBudget = state.remainingFunds + cost(other, base[other]);
                        const MilliFunds subBudget = rem + cost(other, base[other]);
                        for (const auto & sc : cachedOtherScored[other])
                        {
                            if (sc.cost > oldOtherBudget && sc.cost <= subBudget && sc.templateIndex != base[other])
                            {
                                trial[other] = sc.templateIndex;
                                queueTrial(trial);
                            }
                        }
                        trial[other] = base[other];
                    }
                }
                if (!bigWorkers.empty() && pendingTrials.size() >= PROD_PARALLEL_BIG_MIN_JOBS)
                {
                    if (profOn)
                        m_fast->prof.bigEvals += static_cast<std::int64_t>(pendingTrials.size());
                    std::vector<BigRank> trialRanks(pendingTrials.size(), BigRank{-1, -1, -1});
                    const int activeW = std::min(static_cast<int>(bigWorkers.size()), static_cast<int>(pendingTrials.size()));
                    UnifiedThreadPool::instance().parallelFor(
                        static_cast<int>(pendingTrials.size()), activeW,
                        [&](int workerIdx, int tIdx) {
                            trialRanks[static_cast<std::size_t>(tIdx)] = evalBigAssignmentRank(
                                bigWorkers[static_cast<std::size_t>(workerIdx)],
                                sites, futureSites, initial, pendingTrials[static_cast<std::size_t>(tIdx)],
                                projectActiveClaims);
                        });
                    for (std::size_t tIdx = 0; tIdx < pendingTrials.size(); ++tIdx)
                    {
                        const BigRank rk = trialRanks[tIdx];
                        priced.emplace(pendingTrials[tIdx], rk);
                        if (rk > bestRank)
                        {
                            bestRank = rk;
                            bestChoices = pendingTrials[tIdx];
                        }
                    }
                }
                else
                {
                    for (const auto & tr : pendingTrials)
                        price(tr);
                }
            }
            if (bestChoices == start)
                break;
        }
        if (!bigWorkers.empty())
        {
            for (auto & worker : bigWorkers)
            {
                if (worker.m_fast)
                    mergeWorkerTomorrowCache(*m_fast, *worker.m_fast);
            }
        }
        best.orders.clear();
        const auto selected = replayBigAssignment(*this, sites, initial, bestChoices, &best.orders);
        best.totalValue = std::get<0>(bestRank);
        best.todayUtility = selected.utility;
        best.tomorrowUtility = best.totalValue - best.todayUtility;
        best.remainingFunds = selected.remainingFunds;
        best.spentFunds = funds - selected.remainingFunds;
    }
} // namespace Coordinator
