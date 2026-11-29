#include "ai/coordinator/unifiedproduction.h"
#include "ai/coordinator/bundlebuilder.h"
#include <bit>
#include <unordered_map>

namespace Coordinator
{
    namespace
    {
        constexpr std::size_t PROD_HASH_MIX = 0x9e3779b97f4a7c15ULL;
        constexpr std::size_t PROD_HASH_LEFT_SHIFT = 6;
        constexpr std::size_t PROD_TOMORROW_CACHE_INITIAL_BUCKETS = 1024;
        constexpr std::size_t PROD_PATH_CACHE_INITIAL_BUCKETS = 256;
        constexpr std::size_t PROD_SCORE_CACHE_INITIAL_BUCKETS = 2048;

        inline void prodHashCombine(std::size_t & seed, std::size_t v) noexcept
        {
            seed ^= v + PROD_HASH_MIX + (seed << PROD_HASH_LEFT_SHIFT) + (seed >> 2);
        }

        struct CapperCacheKey
        {
            int siteIdx{0};
            int tmplIdx{0};
            std::int32_t spawnTurn{0};
            bool hasCombatPresence{false};
            bool hasDirectArmor{true};
            bool hasWaitingTransportSlot{false};
            std::vector<std::int32_t> claims;
            friend bool operator==(const CapperCacheKey &, const CapperCacheKey &) = default;
        };
        struct CapperCacheKeyHash
        {
            std::size_t operator()(const CapperCacheKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.siteIdx) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.tmplIdx));
                prodHashCombine(h, static_cast<std::size_t>(k.spawnTurn));
                prodHashCombine(h, static_cast<std::size_t>(k.hasCombatPresence));
                prodHashCombine(h, static_cast<std::size_t>(k.hasDirectArmor));
                prodHashCombine(h, static_cast<std::size_t>(k.hasWaitingTransportSlot));
                for (const std::int32_t c : k.claims)
                    prodHashCombine(h, static_cast<std::size_t>(c));
                return h;
            }
        };
        struct CapperCacheVal
        {
            MilliFunds gain{0};
            std::vector<std::int32_t> outClaims;
        };

        struct CombatCacheKey
        {
            int siteIdx{0};
            int tmplIdx{0};
            std::int32_t spawnTurn{0};
            bool indirectScreened{false};
            std::int32_t effSacrificialBodies{0};
            std::int32_t effDirectVehicles{0};
            std::int32_t effIndirectCap{0};
            std::int32_t effIndirectCount{0};
            MilliFunds effAntiAirCap{0};
            MilliFunds effAntiSubCap{0};
            std::vector<std::uint64_t> coverageBits;
            std::vector<std::int32_t> threatStopTurns;
            friend bool operator==(const CombatCacheKey &, const CombatCacheKey &) = default;
        };
        struct CombatCacheKeyHash
        {
            std::size_t operator()(const CombatCacheKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.siteIdx) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.tmplIdx));
                prodHashCombine(h, static_cast<std::size_t>(k.spawnTurn));
                prodHashCombine(h, static_cast<std::size_t>(k.indirectScreened));
                prodHashCombine(h, static_cast<std::size_t>(k.effSacrificialBodies));
                prodHashCombine(h, static_cast<std::size_t>(k.effDirectVehicles));
                prodHashCombine(h, static_cast<std::size_t>(k.effIndirectCap));
                prodHashCombine(h, static_cast<std::size_t>(k.effIndirectCount));
                prodHashCombine(h, static_cast<std::size_t>(k.effAntiAirCap));
                prodHashCombine(h, static_cast<std::size_t>(k.effAntiSubCap));
                for (const std::uint64_t b : k.coverageBits)
                    prodHashCombine(h, static_cast<std::size_t>(b));
                for (const std::int32_t t : k.threatStopTurns)
                    prodHashCombine(h, static_cast<std::size_t>(t));
                return h;
            }
        };

        struct ProdTileKey
        {
            int gridId{0};
            int x{0};
            int y{0};
            friend bool operator==(const ProdTileKey &, const ProdTileKey &) = default;
        };
        struct ProdTileKeyHash
        {
            std::size_t operator()(const ProdTileKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.gridId) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.x));
                prodHashCombine(h, static_cast<std::size_t>(k.y));
                return h;
            }
        };

        struct ProdFireRingKey
        {
            int gridId{0};
            std::int32_t minR{0};
            std::int32_t maxR{0};
            std::size_t enemyIdx{0};
            friend bool operator==(const ProdFireRingKey &, const ProdFireRingKey &) = default;
        };
        struct ProdFireRingKeyHash
        {
            std::size_t operator()(const ProdFireRingKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.gridId) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.minR));
                prodHashCombine(h, static_cast<std::size_t>(k.maxR));
                prodHashCombine(h, k.enemyIdx);
                return h;
            }
        };
    } // namespace

    struct UnifiedProductionModel::FastCache
    {
        struct TomorrowCacheKeyHash
        {
            std::size_t operator()(const TomorrowCacheKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.startWave) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.siteCount));
                prodHashCombine(h, static_cast<std::size_t>(k.firstSite));
                prodHashCombine(h, static_cast<std::size_t>(k.tomorrowFunds));
                prodHashCombine(h, static_cast<std::size_t>(k.directCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.directVehicles));
                prodHashCombine(h, static_cast<std::size_t>(k.combatCount));
                prodHashCombine(h, static_cast<std::size_t>(k.screenBodies));
                prodHashCombine(h, static_cast<std::size_t>(k.screenVehicles));
                prodHashCombine(h, static_cast<std::size_t>(k.indirectCount));
                prodHashCombine(h, static_cast<std::size_t>(k.capperCount));
                prodHashCombine(h, static_cast<std::size_t>(k.antiAirCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.directCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.directCount));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.indirectCount));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.antiSubCapital));
                for (const std::int32_t v : k.quantizedCoverage)
                    prodHashCombine(h, static_cast<std::size_t>(v));
                for (const std::int32_t c : k.claims)
                    prodHashCombine(h, static_cast<std::size_t>(c));
                for (const std::int32_t t : k.threatStopTurns)
                    prodHashCombine(h, static_cast<std::size_t>(t));
                return h;
            }
        };

        struct FactoryCounterEntry
        {
            std::int32_t sReachTurns{0};
            MilliFunds airAaThreshold{-1};
            MilliFunds subAntiSubThreshold{-1};
            bool skippedWhenScreened{false};
            double rawExcess{0.0};
        };

        struct IndirectZoneEntry
        {
            double fullHorizonStake{0.0};
            std::int32_t bestCostScreened{std::numeric_limits<std::int32_t>::max()};
            std::int32_t bestCostUnscreened{std::numeric_limits<std::int32_t>::max()};
            std::vector<std::size_t> occupyingEnemies;
        };

        struct ScreenThreatStep
        {
            MilliFunds cost{0};
            MilliFunds threat{0};
        };

        struct TransportFerryLeg
        {
            std::int32_t propIdx{-1};
            std::int32_t arriveTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::int32_t roundTripTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
            int capperGridId{-1};
            std::int32_t capperMove{1};
            std::int32_t capperRate{static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP)};
        };

        struct TransportSiteData
        {
            std::int32_t compatibleLiveCappers{0};
            std::int32_t liveCompatibleTransportCount{0};
            std::int32_t liveCompatibleTransportSlots{0};
            MilliFunds repCapperCost{0};
            bool hasOwnCapperFactory{false};
            std::vector<TilePoint> embarkTiles;
            std::vector<TransportFerryLeg> capperLegs;
            MilliFunds combatFerryGain{0};
            std::int32_t minCombatArriveTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
        };

        struct WaitingTransportBoardingLeg
        {
            std::int32_t propIdx{-1};
            std::int32_t arriveTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
            int capperGridId{-1};
            std::int32_t capperMove{1};
        };

        std::size_t siteCount{0};
        std::size_t tmplCount{0};
        std::size_t enemyCount{0};
        std::int32_t ownSiteCount{0};
        bool hasLiveAirEnemy{false};
        bool hasLiveSubEnemy{false};
        MilliFunds maxOwnBuildableCost{0};
        MilliFunds liveDirectEnemyCap{0};
        MilliFunds minGroundScreenCost{0};
        MilliFunds liveNavalDirectEnemyCap{0};
        MilliFunds minNavalScreenCost{0};
        std::vector<std::vector<std::vector<std::int32_t>>> siteForwardByGrid;
        std::vector<std::vector<std::vector<std::int32_t>>> siteToPropByGrid;
        std::vector<std::vector<std::vector<std::int32_t>>> propToPropByGrid;
        std::vector<std::vector<std::int32_t>> enemyAttackTurnsGrid;
        std::vector<std::int32_t> siteToEnemyMoveTurns;
        std::vector<TilePoint> siteToEnemyBestSq;
        std::vector<std::uint8_t> enemyDefendsProp;
        std::vector<std::uint8_t> enemyContestsNeutralProp;
        std::vector<MilliFunds> siteMinDirectVehicleCost;
        std::vector<std::uint8_t> tmplAntiAirCapable;
        std::vector<std::uint8_t> tmplAntiSubCapable;
        std::vector<MilliFunds> sortedDirectEnemyCaps;
        std::vector<MilliFunds> sortedNavalDirectEnemyCaps;
        std::vector<std::int32_t> groundEnemyStrikersByTmpl;
        std::vector<std::vector<ScreenThreatStep>> screenThreatBySiteEnemy;
        std::vector<std::vector<FactoryCounterEntry>> factoryCounters;
        std::vector<std::vector<IndirectZoneEntry>> indirectZoneTargets;
        std::vector<TransportSiteData> transportBySiteTmpl;
        std::vector<std::int32_t> liveTransportClaimTurns;
        std::vector<std::int32_t> liveCapperWalkFloor;
        std::vector<std::vector<WaitingTransportBoardingLeg>> waitingTransportBySiteCapTmpl;
        std::int32_t totalWaitingLiveTransportSlots{0};
        std::unordered_map<TomorrowCacheKey, MilliFunds, TomorrowCacheKeyHash> tomorrowCache;
        std::unordered_map<ProdTileKey, std::vector<std::int32_t>, ProdTileKeyHash> tileForwardCost;
        std::unordered_map<ProdFireRingKey, std::vector<std::int32_t>, ProdFireRingKeyHash> enemyFireRingCost;
        std::unordered_map<CapperCacheKey, CapperCacheVal, CapperCacheKeyHash> capperCache;
        std::unordered_map<CombatCacheKey, CombatEvalResult, CombatCacheKeyHash> combatCache;

        static std::vector<CandidateScore> selectParetoFrontier(
            std::span<const CandidateScore> scored, const std::vector<ProductionUnitTemplate> & templates)
        {
            std::vector<CandidateScore> capperScored;
            std::vector<CandidateScore> directScored;
            std::vector<CandidateScore> indirectScored;
            std::vector<CandidateScore> transportScored;
            for (const auto & sc : scored)
            {
                const auto & tm = templates[static_cast<std::size_t>(sc.templateIndex)];
                if (tm.canCapture) capperScored.push_back(sc);
                else if (tm.isTransporter && sc.role == ProductionRole::Transport) transportScored.push_back(sc);
                else if (tm.canMoveAndFire) directScored.push_back(sc);
                else indirectScored.push_back(sc);
            }
            const auto paretoOf = [](std::vector<CandidateScore> & list) {
                std::ranges::sort(list, [](const CandidateScore & a, const CandidateScore & b) {
                    return std::tuple{a.cost, -a.utility, a.templateIndex} <
                        std::tuple{b.cost, -b.utility, b.templateIndex};
                });
                std::vector<CandidateScore> out;
                MilliFunds bestU = 0;
                for (const auto & sc : list)
                {
                    if (sc.utility > bestU)
                    {
                        out.push_back(sc);
                        bestU = sc.utility;
                    }
                }
                return out;
            };
            std::vector<CandidateScore> capPareto = paretoOf(capperScored);
            std::vector<CandidateScore> dirPareto = paretoOf(directScored);
            std::vector<CandidateScore> indPareto = paretoOf(indirectScored);
            std::vector<CandidateScore> trPareto = paretoOf(transportScored);
            std::vector<CandidateScore> combined;
            combined.reserve(capPareto.size() + dirPareto.size() + indPareto.size() + trPareto.size());
            for (const auto & sc : dirPareto) combined.push_back(sc);
            for (const auto & sc : indPareto) combined.push_back(sc);
            for (const auto & sc : capPareto) combined.push_back(sc);
            for (const auto & sc : trPareto) combined.push_back(sc);
            if (combined.size() > UNIFIED_PROD_PARETO_PER_SITE)
            {
                std::vector<CandidateScore> capped;
                capped.reserve(UNIFIED_PROD_PARETO_PER_SITE);
                std::vector<std::uint8_t> used(combined.size(), 0);
                const auto keepTemplate = [&](int tmplIdx) {
                    if (capped.size() >= UNIFIED_PROD_PARETO_PER_SITE)
                        return;
                    for (std::size_t i = 0; i < combined.size(); ++i)
                    {
                        if (!used[i] && combined[i].templateIndex == tmplIdx)
                        {
                            capped.push_back(combined[i]);
                            used[i] = 1;
                            return;
                        }
                    }
                };
                const auto bestEfficiencyOf = [](const std::vector<CandidateScore> & list) -> int {
                    int bestTi = -1;
                    MilliFunds bestU = 0;
                    MilliFunds bestC = 1;
                    for (const auto & sc : list)
                    {
                        const MilliFunds c = std::max<MilliFunds>(1, sc.cost);
                        const __int128 lhs = static_cast<__int128>(sc.utility) * bestC;
                        const __int128 rhs = static_cast<__int128>(bestU) * c;
                        if (bestTi < 0 || lhs > rhs || (lhs == rhs && c < bestC))
                        {
                            bestTi = sc.templateIndex;
                            bestU = sc.utility;
                            bestC = c;
                        }
                    }
                    return bestTi;
                };
                // Retain cheapest and top cappers plus best-efficiency direct/indirect anchors so expensive units never evict cheap builds.
                if (!capPareto.empty())
                {
                    keepTemplate(capPareto.front().templateIndex);
                    keepTemplate(capPareto.back().templateIndex);
                }
                if (!dirPareto.empty())
                    keepTemplate(bestEfficiencyOf(dirPareto));
                if (!indPareto.empty())
                    keepTemplate(bestEfficiencyOf(indPareto));
                std::vector<std::size_t> rest;
                for (std::size_t i = 0; i < combined.size(); ++i)
                    if (!used[i]) rest.push_back(i);
                std::ranges::sort(rest, [&](std::size_t a, std::size_t b) {
                    if (combined[a].utility != combined[b].utility)
                        return combined[a].utility > combined[b].utility;
                    return combined[a].cost < combined[b].cost;
                });
                for (const std::size_t idx : rest)
                {
                    if (capped.size() >= UNIFIED_PROD_PARETO_PER_SITE) break;
                    capped.push_back(combined[idx]);
                }
                combined = std::move(capped);
            }
            return combined;
        }
    };

    UnifiedProductionModel::UnifiedProductionModel(ProductionModelInput input)
        : m_input(std::move(input))
    {
        precompute();
    }

    bool UnifiedProductionModel::valid() const
    {
        return m_input.width > 0 && m_input.height > 0 && m_input.horizonTurns > 0;
    }

    std::optional<EnemySiteCounterThreat> UnifiedProductionModel::bestEnemyCounterFromSite(TilePoint enemySite, int friendlyKi) const
    {
        const auto it = m_input.enemySiteCounters.find({enemySite.x, enemySite.y, friendlyKi});
        if (it == m_input.enemySiteCounters.end())
            return std::nullopt;
        return it->second;
    }

    MilliFunds UnifiedProductionModel::enemySiteBlockDenial(TilePoint enemySite) const
    {
        const auto it = m_input.enemySiteBlockValue.find({enemySite.x, enemySite.y});
        if (it == m_input.enemySiteBlockValue.end())
            return 0;
        return std::max<MilliFunds>(0, it->second);
    }

    MilliFunds UnifiedProductionModel::ownStrategicCaptureLoss(TilePoint ownTile, std::int32_t horizon) const
    {
        const auto it = m_input.ownStrategicLoss.find({ownTile.x, ownTile.y});
        if (it == m_input.ownStrategicLoss.end() || it->second <= 0 || horizon <= 1)
            return 0;
        return (it->second * std::max<std::int32_t>(1, horizon - 1)) / std::max<std::int32_t>(1, horizon);
    }

    MilliFunds UnifiedProductionModel::enemyCaptureInterruptStrategicValue(TilePoint tile, std::int32_t delayTurns,
                                               std::int32_t horizon) const
    {
        if (!valid() || delayTurns <= 0 || horizon <= 0)
            return 0;
        const std::int32_t clampedDelay = std::min(delayTurns, horizon);
        if (const auto it = m_input.ownStrategicLoss.find({tile.x, tile.y});
            it != m_input.ownStrategicLoss.end() && it->second > 0)
        {
            return (it->second * clampedDelay) / horizon;
        }
        const MilliFunds fullBonus = combatBonusCaptureValue(tile, 0, horizon) +
            siteCaptureProductionSurplus(tile, 0, horizon);
        if (fullBonus <= 0)
            return 0;
        return (fullBonus * clampedDelay) / horizon;
    }

    ProductionPlan UnifiedProductionModel::planBuilds(std::span<const TilePoint> openFriendlySites,
                          MilliFunds spendableFunds,
                          std::span<const std::int32_t> claimedTurnOverride) const
    {
        ProductionPlan result;
        result.remainingFunds = std::max<MilliFunds>(0, spendableFunds);
        if (!valid() || m_input.templates.empty())
            return result;

        std::vector<int> openSiteIndices;
        openSiteIndices.reserve(openFriendlySites.size());
        for (const TilePoint t : openFriendlySites)
        {
            const int idx = findSiteIndex(t, OwnerSign::Ours);
            if (idx >= 0 && std::ranges::find(openSiteIndices, idx) == openSiteIndices.end())
                openSiteIndices.push_back(idx);
        }
        std::vector<int> allOwnSiteIndices;
        for (int i = 0; i < static_cast<int>(m_input.sites.size()); ++i)
        {
            if (m_input.sites[static_cast<std::size_t>(i)].owner == OwnerSign::Ours)
                allOwnSiteIndices.push_back(i);
        }

        const std::vector<std::int32_t> baseClaimed = buildClaimedTurns(claimedTurnOverride);
        const std::vector<double> baseCoverage = buildInitialCoverage();

        MilliFunds saveOnlyTomorrow = evaluateTomorrowBest(
            allOwnSiteIndices,
            std::max<MilliFunds>(0, spendableFunds + scheduledIncomeForWave(1, baseClaimed) - m_input.nextTurnRepairBill),
            baseCoverage, baseClaimed, m_input.friendlyDirectCapital, effectiveDirectVehicles(),
            m_input.friendlyCombatUnitCount, initialScreens(), m_input.friendlyIndirectCount,
            m_input.friendlyCapperCount);
        result.saveOnlyValue = saveOnlyTomorrow;
        result.tomorrowUtility = saveOnlyTomorrow;
        result.totalValue = saveOnlyTomorrow;
        result.choseSave = true;

        if (openSiteIndices.empty() || spendableFunds <= 0)
            return result;

        // Sort open sites by fastest combat/capture arrival, breaking ties in favor of ground sites over air-only sites.
        std::ranges::sort(openSiteIndices, [&](int a, int b) {
            return std::tuple{siteMinArrival(a), siteBuildsOnlyAir(a), a} <
                std::tuple{siteMinArrival(b), siteBuildsOnlyAir(b), b};
        });

        const bool exhaustive = openSiteIndices.size() <= UNIFIED_PROD_EXHAUSTIVE_SITE_LIMIT &&
            affordableSearchFits(openSiteIndices, spendableFunds);
        if (exhaustive || openSiteIndices.size() <= UNIFIED_PROD_EXACT_SITE_LIMIT)
        {
            searchExactToday(openSiteIndices, allOwnSiteIndices, spendableFunds, baseCoverage, baseClaimed, result, exhaustive);
        }
        else
        {
            searchGreedyWithBigAlternatives(
                openSiteIndices, allOwnSiteIndices, spendableFunds, baseCoverage, baseClaimed, result);
        }

        result.choseSave = result.orders.empty() && result.saveOnlyValue > 0;
        return result;
    }

    void UnifiedProductionModel::carryPurchasesForward(ProductionModelInput & next, const ProductionPlan & plan) const
    {
        auto state = initialProductionState(plan.remainingFunds + plan.spentFunds, buildInitialCoverage(), buildClaimedTurns({}));
        for (const auto & order : plan.orders)
        {
            const int site = findSiteIndex(order.tile, OwnerSign::Ours);
            const auto sc = quotePurchase(site, order.templateIndex, 0, state, true);
            advancePurchase(state, sc);
            if (m_input.templates[order.templateIndex].hasWeapons)
                next.totalFriendlyCombatCapital += sc.survivingCapital;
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
        for (std::size_t i = 0; i < state.coverage.size(); ++i)
            next.enemies[i].initialFriendlyCoverage = state.coverage[i];
        for (std::size_t i = 0; i < state.claims.size(); ++i)
            next.properties[i].claimedTurn = state.claims[i];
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

    MilliFunds UnifiedProductionModel::zeroCostSpawnHorizonValue(TilePoint siteTile, int templateIndex) const
    {
        if (!valid() || templateIndex < 0 || templateIndex >= static_cast<int>(m_input.templates.size()))
            return 0;
        const int siteIdx = findSiteIndex(siteTile, OwnerSign::Ours);
        if (siteIdx < 0)
            return 0;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(templateIndex)];
        if (tmpl.cost <= 0)
            return 0;
        auto claims = buildClaimedTurns({});
        const auto cov = buildInitialCoverage();
        const auto sc = scoreSiteTemplate(
            siteIdx, templateIndex, 0, cov, claims, m_input.friendlyDirectCapital,
            effectiveDirectVehicles(), m_input.friendlyCombatUnitCount, initialScreens(),
            m_input.friendlyIndirectCount, m_input.friendlyCapperCount, false);
        return tmpl.cost + sc.utility;
    }

    MilliFunds UnifiedProductionModel::siteCaptureProductionSurplus(TilePoint siteTile, std::int32_t captureTurn,
                                        std::int32_t horizon) const
    {
        if (!valid() || captureTurn < 0 || captureTurn >= horizon - 1)
            return 0;
        int siteIdx = -1;
        for (int i = 0; i < static_cast<int>(m_input.sites.size()); ++i)
        {
            if (m_input.sites[static_cast<std::size_t>(i)].tile == siteTile &&
                m_input.sites[static_cast<std::size_t>(i)].owner != OwnerSign::Ours)
            {
                siteIdx = i;
                break;
            }
        }
        if (siteIdx < 0)
            return 0;
        const auto it = m_captureSitePerTurnSurplus.find(siteIdx);
        if (it == m_captureSitePerTurnSurplus.end() || it->second <= 0)
            return 0;
        const std::int32_t activeProductionTurns = std::max<std::int32_t>(0, horizon - captureTurn - 1);
        return static_cast<MilliFunds>(
            (static_cast<__int128>(it->second) * activeProductionTurns) / std::max<std::int32_t>(1, horizon));
    }

    MilliFunds UnifiedProductionModel::combatBonusCaptureValue(TilePoint tile, std::int32_t ownTurn, std::int32_t horizon) const
    {
        if (!valid() || ownTurn < 0 || ownTurn >= horizon)
            return 0;
        for (const auto & prop : m_input.properties)
        {
            if (prop.tile != tile)
                continue;
            const std::int32_t remTurns = std::max<std::int32_t>(0, horizon - ownTurn);
            MilliFunds hqGain = 0;
            if (prop.hqEliminationValue > 0)
                hqGain = (prop.hqEliminationValue * remTurns) / std::max<std::int32_t>(1, horizon);
            const std::int32_t bonusPct =
                std::max<std::int32_t>(0, prop.offensiveBonus) +
                std::max<std::int32_t>(0, prop.defensiveBonus) +
                std::max<std::int32_t>(0, prop.powerChargeBonus) / 2;
            if (bonusPct <= 0)
                return hqGain;
            const MilliFunds futureArmyScale = m_input.nextTurnIncome * std::max<std::int32_t>(1, horizon / 2);
            const MilliFunds ourArmy = m_input.totalFriendlyCombatCapital + futureArmyScale;
            const MilliFunds ourGain = static_cast<MilliFunds>(std::llround(
                (static_cast<double>(ourArmy) * (static_cast<double>(bonusPct) / UNIFIED_PROD_PERCENT_SCALE)) *
                (static_cast<double>(remTurns) / static_cast<double>(std::max<std::int32_t>(1, horizon)))));
            MilliFunds enemySwing = 0;
            if (prop.owner == OwnerSign::Enemy)
            {
                const MilliFunds enemyArmy = m_input.totalEnemyCombatCapital + futureArmyScale;
                enemySwing = static_cast<MilliFunds>(std::llround(
                    (static_cast<double>(enemyArmy) * (static_cast<double>(bonusPct) / UNIFIED_PROD_PERCENT_SCALE)) *
                    (static_cast<double>(remTurns) / static_cast<double>(std::max<std::int32_t>(1, horizon)))));
            }
            return hqGain + ourGain + enemySwing;
        }
        return 0;
    }

    std::vector<std::pair<TilePoint, OwnerSign>> UnifiedProductionModel::strategicCaptureTiles() const
    {
        std::vector<std::pair<TilePoint, OwnerSign>> out;
        for (const auto & prop : m_input.properties)
        {
            const bool hasCombatBonus = prop.hqEliminationValue > 0 ||
                prop.offensiveBonus > 0 || prop.defensiveBonus > 0 || prop.powerChargeBonus > 0;
            const bool hasProdSurplus = siteCaptureProductionSurplus(prop.tile, 0, m_input.horizonTurns) > 0;
            if (hasCombatBonus || hasProdSurplus)
                out.emplace_back(prop.tile, prop.owner);
        }
        return out;
    }

    double UnifiedProductionModel::defenderTerrainFactor(const ProductionEnemyUnit & enemy, double defenderHp)
    {
        if (enemy.bypassesGroundScreen || enemy.defenseStars <= 0)
            return 1.0;
        const double hpFrac = std::clamp(defenderHp, 0.0, UNIFIED_PROD_FULL_HP) / UNIFIED_PROD_FULL_HP;
        const double defPct = static_cast<double>(enemy.defenseStars) * UNIFIED_PROD_DEFENSE_PER_STAR_PCT * hpFrac;
        return std::max(UNIFIED_PROD_MIN_DEFENSE_FACTOR,
                        (UNIFIED_PROD_PERCENT_SCALE - defPct) / UNIFIED_PROD_PERCENT_SCALE);
    }

    double UnifiedProductionModel::firstStrikeNetTrade(const ProductionUnitTemplate & unit, const ProductionEnemyUnit & enemy,
                                  double baseDmg, double returnDmg, std::int32_t fireDist)
    {
        if (baseDmg <= 0.0 || enemy.hp <= 0.0)
            return 0.0;
        const double dealtHp = std::min(enemy.hp, baseDmg / UNIFIED_PROD_HP_PERCENT_PER_STEP);
        const double afterEnemyHp = std::max(0.0, enemy.hp - dealtHp);
        const double enemyCapLoss =
            (static_cast<double>(enemy.replacementCost) * dealtHp) / UNIFIED_PROD_FULL_HP;
        double ourCounterLoss = 0.0;
        if (fireDist <= 1 && unit.canMoveAndFire && enemy.canMoveAndFire && enemy.minRange <= 1 &&
            afterEnemyHp > 0.0 && returnDmg > 0.0)
        {
            const double scaledRet = returnDmg * (afterEnemyHp / UNIFIED_PROD_FULL_HP);
            const double retHp = std::min(UNIFIED_PROD_FULL_HP, scaledRet / UNIFIED_PROD_HP_PERCENT_PER_STEP);
            ourCounterLoss = (static_cast<double>(unit.cost) * retHp) / UNIFIED_PROD_FULL_HP;
        }
        return std::max(0.0, enemyCapLoss - ourCounterLoss);
    }

    double UnifiedProductionModel::enemyFirstStrikeNetThreat(const ProductionUnitTemplate & unit, const ProductionEnemyUnit & enemy,
                                        double enemyStrikeDmg, double ourCounterDmg,
                                        std::int32_t fireDist)
    {
        if (enemyStrikeDmg <= 0.0 || enemy.hp <= 0.0)
            return 0.0;
        const double scaledStrike = enemyStrikeDmg * (enemy.hp / UNIFIED_PROD_FULL_HP);
        const double dealtHp = std::min(UNIFIED_PROD_FULL_HP, scaledStrike / UNIFIED_PROD_HP_PERCENT_PER_STEP);
        const double ourAfterHp = std::max(0.0, UNIFIED_PROD_FULL_HP - dealtHp);
        const double ourLoss = (static_cast<double>(unit.cost) * dealtHp) / UNIFIED_PROD_FULL_HP;
        double enemyCounterLoss = 0.0;
        if (fireDist <= 1 && enemy.canMoveAndFire && unit.canMoveAndFire && unit.minRange <= 1 &&
            ourAfterHp > 0.0 && ourCounterDmg > 0.0)
        {
            const double scaledCounter = ourCounterDmg * (ourAfterHp / UNIFIED_PROD_FULL_HP);
            const double counterHp = std::min(enemy.hp, scaledCounter / UNIFIED_PROD_HP_PERCENT_PER_STEP);
            enemyCounterLoss = (static_cast<double>(enemy.replacementCost) * counterHp) / UNIFIED_PROD_FULL_HP;
        }
        return std::max(0.0, ourLoss - enemyCounterLoss);
    }

    bool UnifiedProductionModel::tileEnterable(const MobilityCostGrid & grid, TilePoint t)
    {
        if (!grid.onGrid(t.x, t.y))
            return false;
        for (const EntryDirection dir : ENTRY_DIRECTIONS)
        {
            if (grid.cost(t.x, t.y, dir) != IMPASSABLE_COST)
                return true;
        }
        return false;
    }

    std::vector<std::int32_t> UnifiedProductionModel::buildReverseDistances(int gridId, std::span<const TilePoint> targets,
                                                std::int32_t minRange, std::int32_t maxRange) const
    {
        const std::size_t cells =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        std::vector<std::int32_t> dist(cells, std::numeric_limits<std::int32_t>::max());
        if (gridId < 0 || gridId >= static_cast<int>(m_input.grids.size()) || targets.empty())
            return dist;
        const auto & grid = m_input.grids[static_cast<std::size_t>(gridId)];
        const auto idxOf = [&](TilePoint t) {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                static_cast<std::size_t>(t.x);
        };
        using Node = std::pair<std::int32_t, TilePoint>;
        const auto cmp = [](const Node & a, const Node & b) { return a.first > b.first; };
        std::priority_queue<Node, std::vector<Node>, decltype(cmp)> pq(cmp);
        for (const TilePoint t : targets)
        {
            if (!grid.onGrid(t.x, t.y))
                continue;
            if (minRange == 0)
            {
                if (dist[idxOf(t)] > 0)
                {
                    dist[idxOf(t)] = 0;
                    pq.push({0, t});
                }
            }
            if (maxRange >= 1)
            {
                const int x0 = std::max(0, t.x - maxRange);
                const int x1 = std::min(m_input.width - 1, t.x + maxRange);
                const int y0 = std::max(0, t.y - maxRange);
                const int y1 = std::min(m_input.height - 1, t.y + maxRange);
                for (int y = y0; y <= y1; ++y)
                {
                    for (int x = x0; x <= x1; ++x)
                    {
                        const TilePoint p{x, y};
                        const int d = manhattanDistance(p, t);
                        if (d < minRange || d > maxRange || !tileEnterable(grid, p))
                            continue;
                        if (dist[idxOf(p)] > 0)
                        {
                            dist[idxOf(p)] = 0;
                            pq.push({0, p});
                        }
                    }
                }
            }
        }
        while (!pq.empty())
        {
            const auto [d, cur] = pq.top();
            pq.pop();
            if (d > dist[idxOf(cur)])
                continue;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const TilePoint prev{cur.x - step.dx, cur.y - step.dy};
                if (!grid.onGrid(prev.x, prev.y))
                    continue;
                const std::int32_t stepCost = grid.cost(cur.x, cur.y, dir);
                if (stepCost == IMPASSABLE_COST)
                    continue;
                const std::int32_t nextDist = d + stepCost;
                if (nextDist < dist[idxOf(prev)])
                {
                    dist[idxOf(prev)] = nextDist;
                    pq.push({nextDist, prev});
                }
            }
        }
        return dist;
    }

    std::vector<std::int32_t> UnifiedProductionModel::buildForwardDistances(int gridId, TilePoint origin) const
    {
        const std::size_t cells =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        std::vector<std::int32_t> dist(cells, std::numeric_limits<std::int32_t>::max());
        if (gridId < 0 || gridId >= static_cast<int>(m_input.grids.size()))
            return dist;
        const auto & grid = m_input.grids[static_cast<std::size_t>(gridId)];
        if (!grid.onGrid(origin.x, origin.y))
            return dist;
        const auto idxOf = [&](TilePoint t) {
            return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                static_cast<std::size_t>(t.x);
        };
        using Node = std::pair<std::int32_t, TilePoint>;
        const auto cmp = [](const Node & a, const Node & b) { return a.first > b.first; };
        std::priority_queue<Node, std::vector<Node>, decltype(cmp)> pq(cmp);
        dist[idxOf(origin)] = 0;
        pq.push({0, origin});
        while (!pq.empty())
        {
            const auto [d, cur] = pq.top();
            pq.pop();
            if (d > dist[idxOf(cur)])
                continue;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const TilePoint next{cur.x + step.dx, cur.y + step.dy};
                if (!grid.onGrid(next.x, next.y))
                    continue;
                const std::int32_t stepCost = grid.cost(next.x, next.y, dir);
                if (stepCost == IMPASSABLE_COST)
                    continue;
                const std::int32_t nextDist = d + stepCost;
                if (nextDist < dist[idxOf(next)])
                {
                    dist[idxOf(next)] = nextDist;
                    pq.push({nextDist, next});
                }
            }
        }
        return dist;
    }

    void UnifiedProductionModel::precompute()
    {
        if (!valid())
            return;
        const std::size_t siteCount = m_input.sites.size();
        const std::size_t tmplCount = m_input.templates.size();
        const std::size_t propCount = m_input.properties.size();
        m_combatMoveTurns.assign(siteCount, std::vector<std::int32_t>(tmplCount, UNIFIED_PROD_UNREACHABLE_TURNS));

        std::int32_t computedSlots = 0;
        m_liveGroundEnemyCount = 0;
        m_liveNavalEnemyCount = 0;
        for (const auto & enemy : m_input.enemies)
        {
            if (enemy.hp <= 0.0 || enemy.bypassesGroundScreen)
                continue;
            const bool isNaval = (enemy.unitType & GameEnums::UnitType_Naval) != 0;
            if (!enemy.isProjected && !isNaval)
                computedSlots += std::max<std::int32_t>(1, enemy.directAttackSlots);
            if (enemy.replacementCost > 0)
            {
                if (isNaval)
                    ++m_liveNavalEnemyCount;
                else
                    ++m_liveGroundEnemyCount;
            }
        }
        m_totalFrontDirectSlots = m_input.totalFrontDirectSlots > 0 ? m_input.totalFrontDirectSlots : computedSlots;

        m_enemyForwardCost.clear();
        m_enemyForwardCost.resize(m_input.enemies.size());
        for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
        {
            const auto & enemy = m_input.enemies[ei];
            if (enemy.hp <= 0.0 || enemy.tile == INVALID_TILE || enemy.movementPoints <= 0)
                continue;
            const int eGrid = (enemy.gridId >= 0 && enemy.gridId < static_cast<int>(m_input.grids.size()))
                ? enemy.gridId : (!m_input.grids.empty() ? 0 : -1);
            if (eGrid >= 0)
            {
                pumpUiEventsIfDue();
                m_enemyForwardCost[ei] = buildForwardDistances(eGrid, enemy.tile);
            }
        }

        // 1. Precompute forward Dijkstra from each site per unique grid so every enemy gets exact per-site tempo.
        std::vector<int> uniqueGrids;
        for (const auto & tmpl : m_input.templates)
        {
            if (tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(m_input.grids.size()) &&
                std::ranges::find(uniqueGrids, tmpl.gridId) == uniqueGrids.end())
            {
                uniqueGrids.push_back(tmpl.gridId);
            }
        }
        for (const int g : uniqueGrids)
        {
            auto & gridFwd = m_siteForwardCost[g];
            gridFwd.resize(siteCount);
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                pumpUiEventsIfDue();
                gridFwd[si] = buildForwardDistances(g, m_input.sites[si].tile);
            }
        }

        std::map<std::tuple<int, std::int32_t, std::int32_t, std::vector<int>>, std::vector<std::int32_t>>
            enemyDistCache;
        for (std::size_t ti = 0; ti < tmplCount; ++ti)
        {
            pumpUiEventsIfDue();
            const auto & tmpl = m_input.templates[ti];
            if (!tmpl.hasWeapons || tmpl.movementPoints <= 0)
                continue;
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
            const std::vector<std::int32_t> * distGrid = nullptr;
            if (tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(m_input.grids.size()))
            {
                const auto key = std::tuple{tmpl.gridId, tmpl.minRange, tmpl.maxRange, targetIds};
                auto [it, inserted] = enemyDistCache.emplace(key, std::vector<std::int32_t>{});
                if (inserted)
                    it->second = buildReverseDistances(tmpl.gridId, targetTiles, tmpl.minRange, tmpl.maxRange);
                distGrid = &it->second;
            }
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                const TilePoint st = m_input.sites[si].tile;
                std::int32_t moveCost = std::numeric_limits<std::int32_t>::max();
                if (distGrid != nullptr && st.x >= 0 && st.x < m_input.width && st.y >= 0 && st.y < m_input.height)
                {
                    const std::size_t cell =
                        static_cast<std::size_t>(st.y) * static_cast<std::size_t>(m_input.width) +
                        static_cast<std::size_t>(st.x);
                    moveCost = (*distGrid)[cell];
                }
                if (moveCost < std::numeric_limits<std::int32_t>::max())
                {
                    m_combatMoveTurns[si][ti] = (moveCost + tmpl.movementPoints - 1) / tmpl.movementPoints;
                }
            }
        }

        // 2. Precompute capper distances from sites and between unowned properties per capper grid.
        std::vector<int> capperGrids;
        for (const auto & tmpl : m_input.templates)
        {
            if (tmpl.canCapture && tmpl.captureRate > 0 && tmpl.movementPoints > 0 &&
                tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(m_input.grids.size()) &&
                std::ranges::find(capperGrids, tmpl.gridId) == capperGrids.end())
            {
                capperGrids.push_back(tmpl.gridId);
            }
        }
        for (const int g : capperGrids)
        {
            auto & siteToProp = m_siteToPropCost[g];
            siteToProp.assign(siteCount, std::vector<std::int32_t>(propCount, std::numeric_limits<std::int32_t>::max()));
            const auto siteFwdIt = m_siteForwardCost.find(g);
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                std::vector<std::int32_t> localFwd;
                const std::vector<std::int32_t> * fwdPtr = nullptr;
                if (siteFwdIt != m_siteForwardCost.end() && si < siteFwdIt->second.size())
                    fwdPtr = &siteFwdIt->second[si];
                else
                {
                    localFwd = buildForwardDistances(g, m_input.sites[si].tile);
                    fwdPtr = &localFwd;
                }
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
            auto & propToProp = m_propToPropCost[g];
            propToProp.assign(propCount, std::vector<std::int32_t>(propCount, std::numeric_limits<std::int32_t>::max()));
            for (std::size_t pA = 0; pA < propCount; ++pA)
            {
                const auto fwd = buildForwardDistances(g, m_input.properties[pA].tile);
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

        // Precompute each enemy's 1-turn threat and undiscounted remaining threat stream from each firing turn.
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);
        m_enemyPerTurnThreat.assign(m_input.enemies.size(), 0);
        m_enemyThreatFromTurn.assign(
            m_input.enemies.size(),
            std::vector<MilliFunds>(static_cast<std::size_t>(std::max<std::int32_t>(2, H + 1)), 0));
        std::vector<int> ownBuildable;
        MilliFunds minOwnCost = 0;
        for (const auto & site : m_input.sites)
        {
            if (site.owner != OwnerSign::Ours)
                continue;
            for (const int ti : site.buildableTemplateIndices)
            {
                if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                    continue;
                const MilliFunds tc = m_input.templates[static_cast<std::size_t>(ti)].cost;
                if (tc > 0 && (minOwnCost == 0 || tc < minOwnCost))
                    minOwnCost = tc;
                if (std::ranges::find(ownBuildable, ti) == ownBuildable.end())
                    ownBuildable.push_back(ti);
            }
        }
        const MilliFunds maxTargetCost = std::max(minOwnCost, m_input.totalFriendlyCombatCapital);
        MilliFunds minPropIncome = 0;
        for (const auto & prop : m_input.properties)
        {
            if (prop.income > 0 && (minPropIncome == 0 || prop.income < minPropIncome))
                minPropIncome = prop.income;
        }
        for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
        {
            const auto & enemy = m_input.enemies[ei];
            MilliFunds best = std::max<MilliFunds>(0, enemy.perTurnThreat);
            if (best > 0)
            {
                for (std::int32_t ft = 1; ft < H; ++ft)
                {
                    m_enemyThreatFromTurn[ei][static_cast<std::size_t>(ft)] =
                        std::min(enemy.replacementCost, best * (H - ft));
                }
            }
            else if (enemy.hp > 0.0)
            {
                ProductionEnemyUnit fullEnemy = enemy;
                fullEnemy.hp = UNIFIED_PROD_FULL_HP;
                MilliFunds threatSum = 0;
                std::int32_t threatCount = 0;
                std::vector<double> stepThreatAvg(static_cast<std::size_t>(H), 0.0);
                const bool hasDirectBuildable = std::ranges::any_of(ownBuildable, [&](int ti) {
                    return m_input.templates[static_cast<std::size_t>(ti)].canMoveAndFire;
                });
                for (const int ti : ownBuildable)
                {
                    const auto & tmpl = m_input.templates[static_cast<std::size_t>(ti)];
                    if (tmpl.cost <= 0 || tmpl.cost > maxTargetCost)
                        continue;
                    if (!tmpl.canMoveAndFire && hasDirectBuildable && m_input.friendlyIndirectCount <= 0)
                        continue;
                    const double eStrike = ei < tmpl.enemyFirstStrikeVsMe.size()
                        ? tmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                    const double ourCounter = ei < tmpl.counterDamageWhenStruck.size()
                        ? tmpl.counterDamageWhenStruck[ei] : 0.0;
                    const MilliFunds threat = static_cast<MilliFunds>(std::llround(
                        enemyFirstStrikeNetThreat(tmpl, fullEnemy, eStrike, ourCounter)));
                    if (threat <= 0)
                        continue;
                    threatSum += threat;
                    ++threatCount;
                    double simEHp = UNIFIED_PROD_FULL_HP;
                    for (std::int32_t t = 1; t < H && simEHp > 0.0; ++t)
                    {
                        const double scaledS = eStrike * (simEHp / UNIFIED_PROD_FULL_HP);
                        const double dHp = std::min(UNIFIED_PROD_FULL_HP, scaledS / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        const double uAfter = std::max(0.0, UNIFIED_PROD_FULL_HP - dHp);
                        const double uLoss = (static_cast<double>(tmpl.cost) * dHp) / UNIFIED_PROD_FULL_HP;
                        const double cHp = (enemy.canMoveAndFire && tmpl.canMoveAndFire && uAfter > 0.0 && ourCounter > 0.0)
                            ? std::min(simEHp, (ourCounter * (uAfter / UNIFIED_PROD_FULL_HP)) / UNIFIED_PROD_HP_PERCENT_PER_STEP)
                            : 0.0;
                        const double eLoss = (static_cast<double>(enemy.replacementCost) * cHp) / UNIFIED_PROD_FULL_HP;
                        const double netStep = uLoss - eLoss;
                        if (netStep <= 0.0)
                            break;
                        stepThreatAvg[static_cast<std::size_t>(t)] += netStep;
                        simEHp = std::max(0.0, simEHp - cHp);
                    }
                }
                if (threatCount > 0)
                {
                    best = threatSum / threatCount;
                    double suffix = 0.0;
                    for (std::int32_t t = H - 1; t >= 1; --t)
                    {
                        suffix += stepThreatAvg[static_cast<std::size_t>(t)] / static_cast<double>(threatCount);
                        m_enemyThreatFromTurn[ei][static_cast<std::size_t>(t)] = std::min(
                            enemy.replacementCost, static_cast<MilliFunds>(std::llround(suffix)));
                    }
                }
            }
            if (enemy.hp > 0.0 && enemy.canCapture && enemy.captureRate > 0 && minPropIncome > 0)
            {
                const std::int32_t capTurns = std::max<std::int32_t>(
                    1, (m_input.capturePointsToCapture + enemy.captureRate - 1) / enemy.captureRate);
                const MilliFunds capPerTurn = minPropIncome / capTurns;
                best = std::max(best, capPerTurn);
                for (std::int32_t ft = 1; ft < H; ++ft)
                {
                    m_enemyThreatFromTurn[ei][static_cast<std::size_t>(ft)] = std::max(
                        m_enemyThreatFromTurn[ei][static_cast<std::size_t>(ft)],
                        std::min(enemy.replacementCost, capPerTurn * (H - ft)));
                }
            }
            m_enemyPerTurnThreat[ei] = best;
        }

        // 2b. Populate flat O(1) lookup tables in FastCache before running steady-state site surplus queries.
        auto fast = std::make_shared<FastCache>();
        fast->siteCount = siteCount;
        fast->tmplCount = tmplCount;
        fast->enemyCount = m_input.enemies.size();
        fast->tomorrowCache.reserve(PROD_TOMORROW_CACHE_INITIAL_BUCKETS);
        fast->tileForwardCost.reserve(PROD_PATH_CACHE_INITIAL_BUCKETS);
        fast->enemyFireRingCost.reserve(PROD_PATH_CACHE_INITIAL_BUCKETS);
        fast->capperCache.reserve(PROD_SCORE_CACHE_INITIAL_BUCKETS);
        fast->combatCache.reserve(PROD_SCORE_CACHE_INITIAL_BUCKETS);
        for (const auto & s : m_input.sites)
        {
            if (s.owner == OwnerSign::Ours)
            {
                ++fast->ownSiteCount;
                for (const int ti : s.buildableTemplateIndices)
                {
                    if (ti >= 0 && ti < static_cast<int>(tmplCount))
                        fast->maxOwnBuildableCost = std::max(fast->maxOwnBuildableCost, m_input.templates[static_cast<std::size_t>(ti)].cost);
                }
            }
        }
        const std::size_t gridCount = m_input.grids.size();
        fast->siteForwardByGrid.resize(gridCount);
        for (const auto & [g, vec] : m_siteForwardCost)
        {
            if (g >= 0 && static_cast<std::size_t>(g) < gridCount)
                fast->siteForwardByGrid[static_cast<std::size_t>(g)] = vec;
        }
        fast->siteToPropByGrid.resize(gridCount);
        for (const auto & [g, vec] : m_siteToPropCost)
        {
            if (g >= 0 && static_cast<std::size_t>(g) < gridCount)
                fast->siteToPropByGrid[static_cast<std::size_t>(g)] = vec;
        }
        fast->propToPropByGrid.resize(gridCount);
        for (const auto & [g, vec] : m_propToPropCost)
        {
            if (g >= 0 && static_cast<std::size_t>(g) < gridCount)
                fast->propToPropByGrid[static_cast<std::size_t>(g)] = vec;
        }
        const std::size_t cellCount =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        fast->enemyAttackTurnsGrid.resize(m_input.enemies.size());
        std::vector<std::int32_t> ringBestCost;
        for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
        {
            const auto & e = m_input.enemies[ei];
            if (e.tile == INVALID_TILE || cellCount == 0)
                continue;
            auto & outGrid = fast->enemyAttackTurnsGrid[ei];
            outGrid.assign(cellCount, UNIFIED_PROD_UNREACHABLE_TURNS);
            const std::int32_t minR = std::max<std::int32_t>(1, e.minRange);
            const std::int32_t maxR = std::max<std::int32_t>(minR, e.maxRange);
            if (e.canMoveAndFire && e.movementPoints > 0 &&
                ei < m_enemyForwardCost.size() && !m_enemyForwardCost[ei].empty())
            {
                const auto & fwd = m_enemyForwardCost[ei];
                ringBestCost.assign(cellCount, std::numeric_limits<std::int32_t>::max());
                for (int sy = 0; sy < m_input.height; ++sy)
                {
                    for (int sx = 0; sx < m_input.width; ++sx)
                    {
                        const std::size_t sIdx =
                            static_cast<std::size_t>(sy) * static_cast<std::size_t>(m_input.width) +
                            static_cast<std::size_t>(sx);
                        const std::int32_t c = fwd[sIdx];
                        if (c == std::numeric_limits<std::int32_t>::max())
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
                for (std::size_t cIdx = 0; cIdx < cellCount; ++cIdx)
                {
                    if (ringBestCost[cIdx] < std::numeric_limits<std::int32_t>::max())
                        outGrid[cIdx] = e.spawnDelayTurns + (ringBestCost[cIdx] + e.movementPoints - 1) / e.movementPoints;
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
        m_fast = fast;

        fast->siteToEnemyMoveTurns.assign(siteCount * tmplCount * m_input.enemies.size(), UNIFIED_PROD_UNREACHABLE_TURNS);
        fast->siteToEnemyBestSq.assign(siteCount * tmplCount * m_input.enemies.size(), INVALID_TILE);
        for (std::size_t si = 0; si < siteCount; ++si)
        {
            for (std::size_t ti = 0; ti < tmplCount; ++ti)
            {
                const auto & tmpl = m_input.templates[ti];
                const int effGrid = (tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(gridCount))
                    ? tmpl.gridId : (!m_input.grids.empty() ? 0 : -1);
                const std::vector<std::int32_t> * exactFwd =
                    (tmpl.gridId >= 0 && static_cast<std::size_t>(tmpl.gridId) < fast->siteForwardByGrid.size() &&
                     si < fast->siteForwardByGrid[static_cast<std::size_t>(tmpl.gridId)].size())
                    ? &fast->siteForwardByGrid[static_cast<std::size_t>(tmpl.gridId)][si]
                    : nullptr;
                const std::vector<std::int32_t> * effFwd =
                    (effGrid >= 0 && static_cast<std::size_t>(effGrid) < fast->siteForwardByGrid.size() &&
                     si < fast->siteForwardByGrid[static_cast<std::size_t>(effGrid)].size())
                    ? &fast->siteForwardByGrid[static_cast<std::size_t>(effGrid)][si]
                    : nullptr;
                const int minR = std::max<std::int32_t>(1, tmpl.minRange);
                const int maxR = std::max<std::int32_t>(minR, tmpl.maxRange);
                for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                {
                    const TilePoint enemyTile = m_input.enemies[ei].tile;
                    if (enemyTile == INVALID_TILE)
                        continue;
                    const std::size_t flat = (si * tmplCount + ti) * m_input.enemies.size() + ei;
                    const int x0 = std::max(0, enemyTile.x - maxR);
                    const int x1 = std::min(m_input.width - 1, enemyTile.x + maxR);
                    const int y0 = std::max(0, enemyTile.y - maxR);
                    const int y1 = std::min(m_input.height - 1, enemyTile.y + maxR);
                    if (tmpl.movementPoints > 0 && exactFwd != nullptr && !exactFwd->empty())
                    {
                        std::int32_t bestC = std::numeric_limits<std::int32_t>::max();
                        for (int y = y0; y <= y1; ++y)
                        {
                            for (int x = x0; x <= x1; ++x)
                            {
                                const int d = manhattanDistance({x, y}, enemyTile);
                                if (d < minR || d > maxR) continue;
                                const std::int32_t c = (*exactFwd)[static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) + static_cast<std::size_t>(x)];
                                if (c < bestC) bestC = c;
                            }
                        }
                        if (bestC < std::numeric_limits<std::int32_t>::max())
                            fast->siteToEnemyMoveTurns[flat] = (bestC + tmpl.movementPoints - 1) / tmpl.movementPoints;
                    }
                    if (effFwd != nullptr && !effFwd->empty())
                    {
                        std::int32_t bestC = std::numeric_limits<std::int32_t>::max();
                        TilePoint bestT = INVALID_TILE;
                        for (int y = y0; y <= y1; ++y)
                        {
                            for (int x = x0; x <= x1; ++x)
                            {
                                const int d = manhattanDistance({x, y}, enemyTile);
                                if (d < minR || d > maxR) continue;
                                const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) + static_cast<std::size_t>(x);
                                if (idx < effFwd->size() && (*effFwd)[idx] < bestC)
                                {
                                    bestC = (*effFwd)[idx];
                                    bestT = {x, y};
                                }
                            }
                        }
                        fast->siteToEnemyBestSq[flat] = bestT;
                    }
                }
            }
        }

        fast->enemyDefendsProp.assign(propCount, 0);
        fast->enemyContestsNeutralProp.assign(propCount, 0);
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
                        fast->enemyContestsNeutralProp[p] = 1;
                        break;
                    }
                }
            }
        }

        fast->siteMinDirectVehicleCost.assign(siteCount, 0);
        for (std::size_t si = 0; si < siteCount; ++si)
        {
            MilliFunds minC = 0;
            for (const int ti : m_input.sites[si].buildableTemplateIndices)
            {
                if (ti < 0 || ti >= static_cast<int>(tmplCount)) continue;
                const auto & t = m_input.templates[static_cast<std::size_t>(ti)];
                if (t.hasWeapons && t.canMoveAndFire && !t.canCapture && t.cost > 0 && (minC == 0 || t.cost < minC))
                    minC = t.cost;
            }
            fast->siteMinDirectVehicleCost[si] = minC;
        }

        fast->tmplAntiAirCapable.assign(tmplCount, 0);
        fast->tmplAntiSubCapable.assign(tmplCount, 0);
        for (std::size_t ti = 0; ti < tmplCount; ++ti)
        {
            const auto & tmpl = m_input.templates[ti];
            if (!tmpl.hasWeapons || tmpl.cost <= 0) continue;
            bool aa = false;
            for (std::size_t j = 0; j < tmplCount && j < tmpl.baseDamageVsTemplate.size() && !aa; ++j)
                if (m_input.templates[j].bypassesGroundDefense && tmpl.baseDamageVsTemplate[j] > 0.0) aa = true;
            for (std::size_t ei = 0; ei < m_input.enemies.size() && ei < tmpl.baseDamageVsEnemy.size() && !aa; ++ei)
                if (m_input.enemies[ei].bypassesGroundScreen && tmpl.baseDamageVsEnemy[ei] > 0.0) aa = true;
            fast->tmplAntiAirCapable[ti] = aa ? 1 : 0;

            if (tmpl.canMoveAndFire && (tmpl.unitType & GameEnums::UnitType_Naval) != 0)
            {
                bool antiSub = false;
                for (std::size_t j = 0; j < tmplCount && j < tmpl.baseDamageVsTemplate.size() && !antiSub; ++j)
                {
                    if (m_input.templates[j].isStealthCapable &&
                        (m_input.templates[j].unitType & GameEnums::UnitType_Naval) != 0 &&
                        tmpl.baseDamageVsTemplate[j] > 0.0)
                    {
                        antiSub = true;
                    }
                }
                for (std::size_t ei = 0; ei < m_input.enemies.size() && ei < tmpl.baseDamageVsEnemy.size() && !antiSub; ++ei)
                {
                    if (m_input.enemies[ei].isStealthCapable &&
                        (m_input.enemies[ei].unitType & GameEnums::UnitType_Naval) != 0 &&
                        tmpl.baseDamageVsEnemy[ei] > 0.0)
                    {
                        antiSub = true;
                    }
                }
                fast->tmplAntiSubCapable[ti] = antiSub ? 1 : 0;
            }
        }

        for (const auto & enemy : m_input.enemies)
        {
            if (enemy.hp > 0.0 && !enemy.isProjected && enemy.bypassesGroundScreen && enemy.replacementCost > 0)
                fast->hasLiveAirEnemy = true;
            if (enemy.hp > 0.0 && !enemy.isProjected && enemy.isStealthCapable &&
                (enemy.unitType & GameEnums::UnitType_Naval) != 0 && enemy.replacementCost > 0)
                fast->hasLiveSubEnemy = true;
            if (enemy.hp > 0.0 && enemy.canMoveAndFire && !enemy.bypassesGroundScreen &&
                !enemy.canCapture && !enemy.isProjected)
            {
                const MilliFunds cap = static_cast<MilliFunds>(std::llround(
                    static_cast<double>(enemy.replacementCost) * (enemy.hp / UNIFIED_PROD_FULL_HP)));
                if ((enemy.unitType & GameEnums::UnitType_Naval) != 0)
                    fast->sortedNavalDirectEnemyCaps.push_back(cap);
                else
                    fast->sortedDirectEnemyCaps.push_back(cap);
            }
        }
        std::ranges::sort(fast->sortedDirectEnemyCaps, std::greater<>{});
        std::ranges::sort(fast->sortedNavalDirectEnemyCaps, std::greater<>{});
        fast->minGroundScreenCost = 0;
        fast->minNavalScreenCost = 0;
        for (const auto & tmpl : m_input.templates)
        {
            if (tmpl.cost <= 0 || tmpl.bypassesGroundDefense)
                continue;
            if ((tmpl.unitType & GameEnums::UnitType_Naval) != 0)
            {
                if (tmpl.canMoveAndFire && (fast->minNavalScreenCost == 0 || tmpl.cost < fast->minNavalScreenCost))
                    fast->minNavalScreenCost = tmpl.cost;
            }
            else if (fast->minGroundScreenCost == 0 || tmpl.cost < fast->minGroundScreenCost)
            {
                fast->minGroundScreenCost = tmpl.cost;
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
        fast->groundEnemyStrikersByTmpl.assign(tmplCount, 0);
        for (std::size_t ti = 0; ti < tmplCount; ++ti)
        {
            const auto & tmpl = m_input.templates[ti];
            std::int32_t strikers = 0;
            for (const auto & enemy : m_input.enemies)
            {
                if (enemy.hp > 0.0 && enemy.canMoveAndFire && !enemy.bypassesGroundScreen &&
                    !(enemy.canCapture && enemy.replacementCost <= tmpl.cost) && enemy.spawnDelayTurns <= 0)
                {
                    ++strikers;
                }
            }
            fast->groundEnemyStrikersByTmpl[ti] = strikers;
        }

        fast->screenThreatBySiteEnemy.resize(siteCount * m_input.enemies.size());
        for (std::size_t si = 0; si < siteCount; ++si)
        {
            for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
            {
                const auto & enemy = m_input.enemies[ei];
                if (enemy.hp <= 0.0 || !enemy.canMoveAndFire || enemy.bypassesGroundScreen || enemy.spawnDelayTurns > 0)
                    continue;
                ProductionEnemyUnit fullEnemy = enemy;
                fullEnemy.hp = UNIFIED_PROD_FULL_HP;
                std::vector<FastCache::ScreenThreatStep> raw;
                raw.push_back({0, ei < m_enemyPerTurnThreat.size() ? m_enemyPerTurnThreat[ei] : 0});
                for (const int pti : m_input.sites[si].buildableTemplateIndices)
                {
                    if (pti < 0 || pti >= static_cast<int>(tmplCount)) continue;
                    const auto & pTmpl = m_input.templates[static_cast<std::size_t>(pti)];
                    if (pTmpl.canCapture || !pTmpl.hasWeapons) continue;
                    if (!pTmpl.canMoveAndFire && m_input.friendlyIndirectCount <= 0) continue;
                    const double eStrikeP = ei < pTmpl.enemyFirstStrikeVsMe.size() ? pTmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                    const double cDmgP = ei < pTmpl.counterDamageWhenStruck.size() ? pTmpl.counterDamageWhenStruck[ei] : 0.0;
                    const double exchangeLoss = enemyFirstStrikeNetThreat(pTmpl, fullEnemy, eStrikeP, cDmgP);
                    const double pDealtHp = eStrikeP > 0.0
                        ? std::min(UNIFIED_PROD_FULL_HP, eStrikeP / UNIFIED_PROD_HP_PERCENT_PER_STEP) : 0.0;
                    const double pAtk = ei < pTmpl.baseDamageVsEnemy.size() ? pTmpl.baseDamageVsEnemy[ei] : 0.0;
                    const double pRet = ei < pTmpl.returnDamageFromEnemy.size() ? pTmpl.returnDamageFromEnemy[ei] : 0.0;
                    const double lostFirstStrikeSwing = pDealtHp > 0.0
                        ? (pDealtHp / UNIFIED_PROD_FULL_HP) * firstStrikeNetTrade(pTmpl, fullEnemy, pAtk, pRet) : 0.0;
                    const MilliFunds t = static_cast<MilliFunds>(std::llround(exchangeLoss + lostFirstStrikeSwing));
                    raw.push_back({pTmpl.cost, t});
                }
                std::ranges::sort(raw, [](const auto & a, const auto & b) {
                    return a.cost != b.cost ? a.cost < b.cost : a.threat > b.threat;
                });
                auto & pared = fast->screenThreatBySiteEnemy[si * m_input.enemies.size() + ei];
                MilliFunds runMax = -1;
                for (const auto & step : raw)
                {
                    if (step.threat > runMax)
                    {
                        pared.push_back(step);
                        runMax = step.threat;
                    }
                }
            }
        }

        // Precompute static enemy-factory counter risk entries per (siteIdx, tmplIdx).
        fast->factoryCounters.resize(siteCount * tmplCount);
        for (std::size_t si = 0; si < siteCount; ++si)
        {
            for (std::size_t ti = 0; ti < tmplCount; ++ti)
            {
                const auto & tmpl = m_input.templates[ti];
                if (!tmpl.hasWeapons || tmpl.movementPoints <= 0)
                    continue;
                const std::vector<std::int32_t> * fwdPtr =
                    (tmpl.gridId >= 0 && static_cast<std::size_t>(tmpl.gridId) < fast->siteForwardByGrid.size() &&
                     si < fast->siteForwardByGrid[static_cast<std::size_t>(tmpl.gridId)].size())
                    ? &fast->siteForwardByGrid[static_cast<std::size_t>(tmpl.gridId)][si]
                    : nullptr;
                auto & entries = fast->factoryCounters[si * tmplCount + ti];
                for (int eSiteIdx = 0; eSiteIdx < static_cast<int>(siteCount); ++eSiteIdx)
                {
                    const auto & eSite = m_input.sites[static_cast<std::size_t>(eSiteIdx)];
                    if (eSite.owner != OwnerSign::Enemy)
                        continue;
                    std::int32_t sReachTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                    if (fwdPtr != nullptr && eSite.tile.x >= 0 && eSite.tile.x < m_input.width &&
                        eSite.tile.y >= 0 && eSite.tile.y < m_input.height)
                    {
                        const std::size_t cell =
                            static_cast<std::size_t>(eSite.tile.y) * static_cast<std::size_t>(m_input.width) +
                            static_cast<std::size_t>(eSite.tile.x);
                        if (cell < fwdPtr->size() && (*fwdPtr)[cell] != std::numeric_limits<std::int32_t>::max())
                            sReachTurns = ((*fwdPtr)[cell] + std::max<std::int32_t>(1, tmpl.movementPoints) - 1) /
                                std::max<std::int32_t>(1, tmpl.movementPoints);
                    }
                    if (sReachTurns >= UNIFIED_PROD_UNREACHABLE_TURNS || 1 + sReachTurns >= H)
                        continue;
                    const MilliFunds baseSiteBudget =
                        eSite.ownerAvailableFunds > 0 ? eSite.ownerAvailableFunds : m_input.nextTurnIncome;
                    const MilliFunds netPerTurn = eSite.ownerNetPerTurnIncome > 0 ? eSite.ownerNetPerTurnIncome : 0;
                    const MilliFunds siteBudget = baseSiteBudget +
                        static_cast<MilliFunds>(std::max<std::int32_t>(0, sReachTurns - 1)) * netPerTurn;
                    const MilliFunds counterOwnerIncome =
                        eSite.ownerIncome > 0 ? eSite.ownerIncome : m_input.nextTurnIncome;
                    const std::int32_t ourCorridorTurns = siteToSiteAttackTurns(static_cast<int>(si), eSiteIdx, tmpl);
                    for (const int cti : eSite.buildableTemplateIndices)
                    {
                        if (cti < 0 || cti >= static_cast<int>(tmplCount)) continue;
                        const auto & ct = m_input.templates[static_cast<std::size_t>(cti)];
                        const bool withinEqualCost = ct.cost <= tmpl.cost;
                        const bool affordableHardCounter = ct.bypassesGroundDefense == tmpl.bypassesGroundDefense &&
                            ct.cost <= tmpl.cost * 2 &&
                            counterOwnerIncome > 0 && ct.cost <= counterOwnerIncome;
                        if (!ct.hasWeapons || !ct.canMoveAndFire || ct.canCapture || ct.cost <= 0 ||
                            (!withinEqualCost && !affordableHardCounter))
                            continue;
                        const bool isAirVsGround = !tmpl.bypassesGroundDefense && ct.bypassesGroundDefense;
                        if (isAirVsGround && m_input.enemyAirCapital <= 0)
                            continue;
                        const bool isSubVsNaval = (tmpl.unitType & GameEnums::UnitType_Naval) != 0 &&
                            ct.isStealthCapable && (ct.unitType & GameEnums::UnitType_Naval) != 0;
                        if (isSubVsNaval && m_input.enemySubCapital <= 0)
                            continue;
                        if (siteBudget > 0 && ct.cost > siteBudget)
                            continue;
                        const std::int32_t ctCorridorTurns = siteToSiteAttackTurns(eSiteIdx, static_cast<int>(si), ct);
                        if (ctCorridorTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                            continue;
                        if (ti >= ct.baseDamageVsTemplate.size() ||
                            static_cast<std::size_t>(cti) >= tmpl.baseDamageVsTemplate.size())
                            continue;
                        const double ctStrike = ct.baseDamageVsTemplate[ti];
                        if (ctStrike <= 0.0) continue;
                        const double myDmg = tmpl.baseDamageVsTemplate[static_cast<std::size_t>(cti)];
                        const double ctRet = (tmpl.canMoveAndFire && ct.canMoveAndFire) ? std::max(0.0, ctStrike) : 0.0;
                        const double myCounter =
                            (ct.canMoveAndFire && tmpl.canMoveAndFire && tmpl.hasWeapons) ? std::max(0.0, myDmg) : 0.0;
                        ProductionEnemyUnit ctEnemy;
                        ctEnemy.replacementCost = ct.cost;
                        ctEnemy.hp = UNIFIED_PROD_FULL_HP;
                        ctEnemy.movementPoints = ct.movementPoints;
                        ctEnemy.minRange = ct.minRange;
                        ctEnemy.maxRange = ct.maxRange;
                        ctEnemy.canMoveAndFire = ct.canMoveAndFire;
                        ctEnemy.bypassesGroundScreen = ct.bypassesGroundDefense;
                        const double myTrade = firstStrikeNetTrade(tmpl, ctEnemy, myDmg, ctRet, tmpl.minRange);
                        if (!withinEqualCost && myTrade > 0.0) continue;
                        if (tmpl.canMoveAndFire && ctCorridorTurns > ourCorridorTurns && myTrade > 0.0) continue;
                        const double rawExcess = std::max(
                            0.0, enemyFirstStrikeNetThreat(tmpl, ctEnemy, ctStrike, myCounter, ct.minRange) -
                                     std::max(0.0, myTrade));
                        if (rawExcess <= 0.0) continue;
                        entries.push_back({
                            sReachTurns,
                            isAirVsGround ? (m_input.enemyAirCapital + ct.cost / 2) : -1,
                            isSubVsNaval ? (m_input.enemySubCapital + ct.cost / 2) : -1,
                            !ct.bypassesGroundDefense && !ct.isStealthCapable && ct.maxRange <= 1,
                            rawExcess
                        });
                    }
                }
            }
        }

        // Precompute static indirect zone-denial targets and ring costs per (siteIdx, tmplIdx).
        fast->indirectZoneTargets.resize(siteCount * tmplCount);
        if (!m_input.properties.empty() || !m_input.ownStrategicLoss.empty())
        {
            const std::int32_t capTurns = std::max<std::int32_t>(
                1, (m_input.capturePointsToCapture + static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP) - 1) /
                       static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP));
            struct RawZoneTarget
            {
                TilePoint tile{INVALID_TILE};
                double neutralStake{0.0};
                MilliFunds ownLoss{0};
                std::vector<std::size_t> occupyingEnemies;
            };
            std::vector<RawZoneTarget> contestedTargets;
            const auto addIfContested = [&](TilePoint targetTile, double neutralStake, MilliFunds ownLoss, std::int32_t maxCapDist) {
                if (targetTile == INVALID_TILE) return;
                bool contested = false;
                std::vector<std::size_t> occ;
                for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                {
                    const auto & e = m_input.enemies[ei];
                    if (e.hp <= 0.0 || e.tile == INVALID_TILE) continue;
                    if (e.tile == targetTile)
                        occ.push_back(ei);
                    if (e.canCapture && enemyAttackTurnsToTile(ei, targetTile) <= maxCapDist)
                        contested = true;
                }
                if (contested)
                    contestedTargets.push_back({targetTile, neutralStake, ownLoss, std::move(occ)});
            };
            for (const auto & prop : m_input.properties)
            {
                if (prop.income <= 0 || prop.owner != OwnerSign::Neutral) continue;
                const double stake =
                    static_cast<double>(prop.income * static_cast<MilliFunds>(H)) / static_cast<double>(capTurns);
                addIfContested(prop.tile, stake, 0, 2);
            }
            for (const auto & [coords, ownLoss] : m_input.ownStrategicLoss)
            {
                if (ownLoss <= 0) continue;
                addIfContested({coords.first, coords.second}, 0.0, ownLoss, 1);
            }
            if (!contestedTargets.empty())
            {
                std::vector<std::size_t> groundDirectEnemies;
                for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                {
                    const auto & e = m_input.enemies[ei];
                    if (e.hp > 0.0 && e.canMoveAndFire && !e.bypassesGroundScreen && e.maxRange <= 1 && !e.canCapture)
                        groundDirectEnemies.push_back(ei);
                }
                const auto tileSafeUnscreened = [&](TilePoint sq, TilePoint targetTile) -> bool {
                    if (groundDirectEnemies.empty()) return false;
                    for (const std::size_t ei : groundDirectEnemies)
                    {
                        const std::int32_t toTarget = enemyAttackTurnsToTile(ei, targetTile);
                        const std::int32_t toSq = enemyAttackTurnsToTile(ei, sq);
                        if (toSq <= 1) return false;
                        if (toTarget < UNIFIED_PROD_UNREACHABLE_TURNS && toSq < toTarget + 2) return false;
                    }
                    return true;
                };
                for (std::size_t ti = 0; ti < tmplCount; ++ti)
                {
                    const auto & tmpl = m_input.templates[ti];
                    if (!tmpl.hasWeapons || tmpl.canMoveAndFire || tmpl.maxRange <= 1 || tmpl.movementPoints <= 0)
                        continue;
                    if (tmpl.gridId < 0 || static_cast<std::size_t>(tmpl.gridId) >= fast->siteForwardByGrid.size())
                        continue;
                    const auto & gridFwd = fast->siteForwardByGrid[static_cast<std::size_t>(tmpl.gridId)];
                    const std::int32_t minR = std::max<std::int32_t>(1, tmpl.minRange);
                    const std::int32_t maxR = std::max<std::int32_t>(minR, tmpl.maxRange);
                    for (std::size_t si = 0; si < siteCount && si < gridFwd.size(); ++si)
                    {
                        const auto & fwd = gridFwd[si];
                        auto & zoneList = fast->indirectZoneTargets[si * tmplCount + ti];
                        for (const auto & rt : contestedTargets)
                        {
                            const double stake = rt.ownLoss > 0
                                ? static_cast<double>(std::min(rt.ownLoss, tmpl.cost)) / static_cast<double>(capTurns)
                                : rt.neutralStake;
                            if (stake <= 0.0) continue;
                            const int x0 = std::max(0, rt.tile.x - maxR);
                            const int x1 = std::min(m_input.width - 1, rt.tile.x + maxR);
                            const int y0 = std::max(0, rt.tile.y - maxR);
                            const int y1 = std::min(m_input.height - 1, rt.tile.y + maxR);
                            std::int32_t bestScreened = std::numeric_limits<std::int32_t>::max();
                            std::int32_t bestUnscreened = std::numeric_limits<std::int32_t>::max();
                            for (int y = y0; y <= y1; ++y)
                            {
                                for (int x = x0; x <= x1; ++x)
                                {
                                    const int d = manhattanDistance({x, y}, rt.tile);
                                    if (d < minR || d > maxR) continue;
                                    const std::size_t cell =
                                        static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) +
                                        static_cast<std::size_t>(x);
                                    if (cell >= fwd.size()) continue;
                                    const std::int32_t fc = fwd[cell];
                                    if (fc < bestScreened) bestScreened = fc;
                                    if (fc < bestUnscreened && tileSafeUnscreened({x, y}, rt.tile))
                                        bestUnscreened = fc;
                                }
                            }
                            if (bestScreened < std::numeric_limits<std::int32_t>::max() ||
                                bestUnscreened < std::numeric_limits<std::int32_t>::max())
                            {
                                zoneList.push_back({stake, bestScreened, bestUnscreened, rt.occupyingEnemies});
                            }
                        }
                    }
                }
            }
        }

        // 2b. Precompute multi-modal transport ferry legs (island unlock, land acceleration, combat ferrying).
        m_ferryHorizon = m_input.horizonTurns;
        fast->transportBySiteTmpl.resize(siteCount * tmplCount);
        fast->liveTransportClaimTurns.assign(propCount, UNIFIED_PROD_UNREACHABLE_TURNS);
        const bool anyTransportTemplate = std::ranges::any_of(m_input.templates, [](const ProductionUnitTemplate & t) {
            return t.isTransporter && t.loadingPlace > 0 && t.movementPoints > 0 && t.gridId >= 0;
        });
        // 2. Precompute recurring non-transport per-turn marginal production surplus before transport ferry data.
        std::vector<int> ownSites;
        for (int i = 0; i < static_cast<int>(siteCount); ++i)
        {
            if (m_input.sites[static_cast<std::size_t>(i)].owner == OwnerSign::Ours)
                ownSites.push_back(i);
        }
        const MilliFunds steadyBudget = std::max(m_input.currentFunds, m_input.nextTurnIncome);
        if (steadyBudget > 0)
        {
            const auto baseClaimed = buildClaimedTurns({});
            const auto baseCoverage = buildInitialCoverage();
            const auto baseBodies = initialScreens();
            const std::int32_t baseDirectVehicles = effectiveDirectVehicles();
            const MilliFunds baseline = evaluateSingleTurnGreedy(
                ownSites, steadyBudget, 0, baseCoverage, baseClaimed, m_input.friendlyDirectCapital,
                baseDirectVehicles, m_input.friendlyCombatUnitCount, baseBodies, m_input.friendlyIndirectCount,
                m_input.friendlyCapperCount).utility;
            std::map<int, MilliFunds> computedSurplus;
            for (int si = 0; si < static_cast<int>(siteCount); ++si)
            {
                pumpUiEventsIfDue();
                if (m_input.sites[static_cast<std::size_t>(si)].owner == OwnerSign::Ours)
                    continue;
                std::vector<int> augmented = ownSites;
                augmented.push_back(si);
                const MilliFunds withSite = evaluateSingleTurnGreedy(
                    augmented, steadyBudget, 0, baseCoverage, baseClaimed, m_input.friendlyDirectCapital,
                    baseDirectVehicles, m_input.friendlyCombatUnitCount, baseBodies, m_input.friendlyIndirectCount,
                    m_input.friendlyCapperCount).utility;
                if (withSite > baseline)
                    computedSurplus.emplace(si, withSite - baseline);
            }
            m_captureSitePerTurnSurplus = std::move(computedSurplus);
            if (m_fast)
            {
                m_fast->capperCache.clear();
                m_fast->tomorrowCache.clear();
            }
        }

        // 3. Precompute multi-modal ferry reachability for transport templates (island unlock + combat ferrying).
        if (anyTransportTemplate && m_input.width > 0 && m_input.height > 0)
        {
            static constexpr std::int32_t FERRY_PROD_CAP_TURNS = 2;
            static constexpr std::int32_t FERRY_PROD_SLACK = 2;
            static constexpr std::size_t MAX_FERRY_EMBARKS_PER_SITE = 12;
            const std::size_t cells = static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
            const auto cellIdxOf = [&](TilePoint t) -> std::size_t {
                return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                       static_cast<std::size_t>(t.x);
            };
            // Precompute reverse distance from each property for capper grids used by transports.
            std::map<int, std::vector<std::vector<std::int32_t>>> propRevByGrid;
            const auto ensurePropRev = [&](int gId) {
                if (gId < 0 || gId >= static_cast<int>(m_input.grids.size()) || propRevByGrid.contains(gId))
                    return;
                auto & vec = propRevByGrid[gId];
                vec.resize(propCount);
                for (std::size_t pi = 0; pi < propCount; ++pi)
                {
                    const std::array<TilePoint, 1> pt{m_input.properties[pi].tile};
                    vec[pi] = buildReverseDistances(gId, pt, 0, 0);
                }
            };
            std::map<int, std::vector<std::int32_t>> enemyRevByGrid;
            std::vector<TilePoint> liveEnemyTiles;
            MilliFunds maxLiveEnemyCap = 0;
            for (const auto & e : m_input.enemies)
            {
                if (e.hp > 0.0 && !e.isProjected && e.tile != INVALID_TILE && e.replacementCost > 0)
                {
                    liveEnemyTiles.push_back(e.tile);
                    const MilliFunds cap = static_cast<MilliFunds>(std::llround(
                        static_cast<double>(e.replacementCost) * (e.hp / UNIFIED_PROD_FULL_HP)));
                    maxLiveEnemyCap = std::max(maxLiveEnemyCap, cap);
                }
            }
            const auto ensureEnemyRev = [&](int gId) {
                if (gId < 0 || gId >= static_cast<int>(m_input.grids.size()) ||
                    enemyRevByGrid.contains(gId) || liveEnemyTiles.empty())
                    return;
                enemyRevByGrid[gId] = buildReverseDistances(gId, liveEnemyTiles, 1, 1);
            };

            // Determine which own factories build each capper template, and cache forward grids from live passengers.
            std::map<int, std::vector<TilePoint>> capperFactoryTiles;
            for (const auto & s : m_input.sites)
            {
                if (s.owner != OwnerSign::Ours) continue;
                for (const int ti : s.buildableTemplateIndices)
                {
                    if (ti >= 0 && ti < static_cast<int>(tmplCount) && m_input.templates[static_cast<std::size_t>(ti)].canCapture)
                        capperFactoryTiles[ti].push_back(s.tile);
                }
            }
            fast->liveCapperWalkFloor.assign(propCount, UNIFIED_PROD_UNREACHABLE_TURNS);
            std::vector<std::vector<std::int32_t>> livePassengerFwd(m_input.friendlyPassengers.size());
            for (std::size_t li = 0; li < m_input.friendlyPassengers.size(); ++li)
            {
                const auto & lp = m_input.friendlyPassengers[li];
                if (lp.gridId >= 0 && lp.gridId < static_cast<int>(m_input.grids.size()) && lp.tile != INVALID_TILE)
                {
                    livePassengerFwd[li] = buildForwardDistances(lp.gridId, lp.tile);
                    if (lp.canCapture && lp.movementPoints > 0)
                    {
                        const std::int32_t rate = std::max<std::int32_t>(
                            1, lp.captureRate > 0 ? lp.captureRate : static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP));
                        const std::int32_t capTurns = std::max<std::int32_t>(
                            1, (m_input.capturePointsToCapture + rate - 1) / rate);
                        for (std::size_t pi = 0; pi < propCount; ++pi)
                        {
                            const std::size_t pIdx = cellIdxOf(m_input.properties[pi].tile);
                            if (pIdx < livePassengerFwd[li].size() &&
                                livePassengerFwd[li][pIdx] < std::numeric_limits<std::int32_t>::max())
                            {
                                const std::int32_t wt = livePassengerFwd[li][pIdx] <= lp.movementPoints
                                    ? 0 : (livePassengerFwd[li][pIdx] - 1) / lp.movementPoints;
                                fast->liveCapperWalkFloor[pi] = std::min(fast->liveCapperWalkFloor[pi], wt + capTurns);
                            }
                        }
                    }
                }
            }

            std::int32_t minIslandFerryEta = UNIFIED_PROD_UNREACHABLE_TURNS;
            for (std::size_t ti = 0; ti < tmplCount; ++ti)
            {
                const auto & trTmpl = m_input.templates[ti];
                if (!trTmpl.isTransporter || trTmpl.loadingPlace <= 0 || trTmpl.movementPoints <= 0 ||
                    trTmpl.gridId < 0 || trTmpl.gridId >= static_cast<int>(m_input.grids.size()))
                    continue;
                const auto & trGrid = m_input.grids[static_cast<std::size_t>(trTmpl.gridId)];
                const auto canLoadCell = [&](TilePoint t) -> bool {
                    if (!tileEnterable(trGrid, t)) return false;
                    const std::size_t idx = cellIdxOf(t);
                    return trTmpl.canLoadAtCell.empty() || (idx < trTmpl.canLoadAtCell.size() && trTmpl.canLoadAtCell[idx] != 0);
                };
                const auto canUnloadCell = [&](TilePoint t) -> bool {
                    if (!tileEnterable(trGrid, t)) return false;
                    const std::size_t idx = cellIdxOf(t);
                    return trTmpl.canUnloadAtCell.empty() || (idx < trTmpl.canUnloadAtCell.size() && trTmpl.canUnloadAtCell[idx] != 0);
                };

                // Pick representative capper template this transport can carry.
                int bestCapTi = -1;
                for (const int cti : trTmpl.transportableTemplateIndices)
                {
                    if (cti < 0 || cti >= static_cast<int>(tmplCount)) continue;
                    const auto & ct = m_input.templates[static_cast<std::size_t>(cti)];
                    if (!ct.canCapture || ct.gridId < 0 || ct.movementPoints <= 0) continue;
                    if (bestCapTi < 0 || ct.cost < m_input.templates[static_cast<std::size_t>(bestCapTi)].cost)
                        bestCapTi = cti;
                }
                if (bestCapTi < 0 && trTmpl.transportableTemplateIndices.empty())
                {
                    // Fallback for unit-test templates that did not populate transportableTemplateIndices explicitly.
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
                    if (trTmpl.transportableTemplateIndices.empty())
                        return candTi >= 0 && candTi < static_cast<int>(tmplCount) &&
                               !m_input.templates[static_cast<std::size_t>(candTi)].bypassesGroundDefense &&
                               (m_input.templates[static_cast<std::size_t>(candTi)].unitType & GameEnums::UnitType_Naval) == 0;
                    return std::ranges::find(trTmpl.transportableTemplateIndices, candTi) !=
                           trTmpl.transportableTemplateIndices.end();
                };

                // Precompute drop tiles for capper ferrying and reverse transport distances to each property's best drop tiles.
                std::vector<std::vector<std::pair<TilePoint, std::int32_t>>> propDrops(propCount);
                if (bestCapTi >= 0)
                {
                    const auto & capTmpl = m_input.templates[static_cast<std::size_t>(bestCapTi)];
                    ensurePropRev(capTmpl.gridId);
                    const auto & capGrid = m_input.grids[static_cast<std::size_t>(capTmpl.gridId)];
                    const auto & revTable = propRevByGrid[capTmpl.gridId];
                    for (int y = 0; y < m_input.height; ++y)
                    {
                        for (int x = 0; x < m_input.width; ++x)
                        {
                            const TilePoint d{x, y};
                            if (!canUnloadCell(d) || !tileEnterable(capGrid, d))
                                continue;
                            for (const EntryDirection dir : ENTRY_DIRECTIONS)
                            {
                                const StepVector st = entryStep(dir);
                                const TilePoint u{x + st.dx, y + st.dy};
                                if (u.x < 0 || u.x >= m_input.width || u.y < 0 || u.y >= m_input.height ||
                                    !tileEnterable(capGrid, u))
                                    continue;
                                const std::size_t uIdx = cellIdxOf(u);
                                for (std::size_t pi = 0; pi < propCount; ++pi)
                                {
                                    if (uIdx >= revTable[pi].size() ||
                                        revTable[pi][uIdx] >= std::numeric_limits<std::int32_t>::max())
                                        continue;
                                    const std::int32_t walkCost = revTable[pi][uIdx];
                                    // A capper within 1 move walks onto the property and starts capturing on the same turn.
                                    const std::int32_t walkTurns = walkCost <= capTmpl.movementPoints
                                        ? 0 : (walkCost - 1) / capTmpl.movementPoints;
                                    auto & list = propDrops[pi];
                                    bool updated = false;
                                    for (auto & [dt, wt] : list)
                                    {
                                        if (dt == d)
                                        {
                                            wt = std::min(wt, walkTurns);
                                            updated = true;
                                            break;
                                        }
                                    }
                                    if (!updated)
                                        list.emplace_back(d, walkTurns);
                                }
                            }
                        }
                    }
                    // Keep closest drop tiles per property so site-embark evaluation stays O(embarks * drops).
                    static constexpr std::size_t MAX_DROPS_PER_PROP = 8;
                    for (auto & list : propDrops)
                    {
                        std::ranges::sort(list, [](const auto & a, const auto & b) { return a.second < b.second; });
                        if (list.size() > MAX_DROPS_PER_PROP)
                            list.resize(MAX_DROPS_PER_PROP);
                    }
                }

                // Collect live compatible cappers and stranded combat units for this transport template.
                std::vector<std::size_t> compatLiveCapperIdx;
                std::vector<std::size_t> strandedCombatIdx;
                for (std::size_t li = 0; li < m_input.friendlyPassengers.size(); ++li)
                {
                    const auto & lp = m_input.friendlyPassengers[li];
                    if (lp.templateIndex >= 0 && !canCarryTemplate(lp.templateIndex))
                        continue;
                    if (lp.canCapture)
                    {
                        compatLiveCapperIdx.push_back(li);
                    }
                    else if (lp.hasWeapons && lp.liveCapital > 0 && lp.gridId >= 0 && !liveEnemyTiles.empty())
                    {
                        ensureEnemyRev(lp.gridId);
                        const auto & eRev = enemyRevByGrid[lp.gridId];
                        const std::size_t pIdx = cellIdxOf(lp.tile);
                        if (pIdx < eRev.size() && eRev[pIdx] >= std::numeric_limits<std::int32_t>::max())
                            strandedCombatIdx.push_back(li);
                    }
                }

                const auto & siteFwdList = m_siteForwardCost[trTmpl.gridId];
                for (std::size_t si = 0; si < siteCount; ++si)
                {
                    const auto & site = m_input.sites[si];
                    if (std::ranges::find(site.buildableTemplateIndices, static_cast<int>(ti)) ==
                        site.buildableTemplateIndices.end())
                        continue;
                    auto & tsd = fast->transportBySiteTmpl[si * tmplCount + ti];
                    tsd.compatibleLiveCappers = static_cast<std::int32_t>(compatLiveCapperIdx.size());
                    tsd.repCapperCost = bestCapTi >= 0 ? m_input.templates[static_cast<std::size_t>(bestCapTi)].cost : 0;
                    tsd.hasOwnCapperFactory = bestCapTi >= 0 && capperFactoryTiles.contains(bestCapTi) &&
                                              !capperFactoryTiles[bestCapTi].empty();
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
                            (bestCapTi >= 0 && (lTmpl.transportableTemplateIndices.empty() ||
                                std::ranges::find(lTmpl.transportableTemplateIndices, bestCapTi) !=
                                    lTmpl.transportableTemplateIndices.end()));
                        if (sameCapRole)
                        {
                            ++tsd.liveCompatibleTransportCount;
                            tsd.liveCompatibleTransportSlots += freeSlots;
                        }
                    }
                    if (si >= siteFwdList.size() || siteFwdList[si].size() < cells)
                        continue;
                    const auto & trFromSite = siteFwdList[si];

                    if (bestCapTi >= 0 && (tsd.compatibleLiveCappers > 0 || tsd.hasOwnCapperFactory))
                    {
                        const auto & capTmpl = m_input.templates[static_cast<std::size_t>(bestCapTi)];
                        const auto & capGrid = m_input.grids[static_cast<std::size_t>(capTmpl.gridId)];
                        // Find best embark tiles reachable by trGrid from site and by a live/factory capper.
                        struct EmbarkChoice
                        {
                            TilePoint tile{INVALID_TILE};
                            std::int32_t meetTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
                        };
                        std::vector<EmbarkChoice> embarks;
                        for (int y = 0; y < m_input.height; ++y)
                        {
                            for (int x = 0; x < m_input.width; ++x)
                            {
                                const TilePoint e{x, y};
                                if (!canLoadCell(e) || !tileEnterable(capGrid, e))
                                    continue;
                                const std::size_t eIdx = cellIdxOf(e);
                                if (trFromSite[eIdx] >= std::numeric_limits<std::int32_t>::max())
                                    continue;
                                const std::int32_t trT = trFromSite[eIdx] == 0
                                    ? 0 : (trFromSite[eIdx] + trTmpl.movementPoints - 1) / trTmpl.movementPoints;
                                std::int32_t bestCapT = UNIFIED_PROD_UNREACHABLE_TURNS;
                                for (const std::size_t li : compatLiveCapperIdx)
                                {
                                    const auto & lf = livePassengerFwd[li];
                                    if (eIdx < lf.size() && lf[eIdx] < std::numeric_limits<std::int32_t>::max())
                                    {
                                        const std::int32_t mv = std::max<std::int32_t>(1, m_input.friendlyPassengers[li].movementPoints);
                                        const std::int32_t wt = lf[eIdx] == 0 ? 0 : (lf[eIdx] + mv - 1) / mv;
                                        bestCapT = std::min(bestCapT, wt);
                                    }
                                }
                                if (bestCapT >= UNIFIED_PROD_UNREACHABLE_TURNS && tsd.hasOwnCapperFactory)
                                {
                                    const auto & capSiteFwds = m_siteForwardCost[capTmpl.gridId];
                                    for (std::size_t fsi = 0; fsi < siteCount && fsi < capSiteFwds.size(); ++fsi)
                                    {
                                        if (m_input.sites[fsi].owner != OwnerSign::Ours) continue;
                                        if (std::ranges::find(m_input.sites[fsi].buildableTemplateIndices, bestCapTi) ==
                                            m_input.sites[fsi].buildableTemplateIndices.end())
                                            continue;
                                        if (eIdx < capSiteFwds[fsi].size() &&
                                            capSiteFwds[fsi][eIdx] < std::numeric_limits<std::int32_t>::max())
                                        {
                                            const std::int32_t wt = 1 + (capSiteFwds[fsi][eIdx] + capTmpl.movementPoints - 1) /
                                                                        capTmpl.movementPoints;
                                            bestCapT = std::min(bestCapT, wt);
                                        }
                                    }
                                }
                                if (bestCapT < UNIFIED_PROD_UNREACHABLE_TURNS)
                                    embarks.push_back({e, std::max(trT, bestCapT)});
                            }
                        }
                        std::ranges::sort(embarks, [](const EmbarkChoice & a, const EmbarkChoice & b) {
                            return a.meetTurns < b.meetTurns;
                        });
                        if (embarks.size() > MAX_FERRY_EMBARKS_PER_SITE)
                            embarks.resize(MAX_FERRY_EMBARKS_PER_SITE);
                        tsd.embarkTiles.reserve(embarks.size());
                        for (const auto & em : embarks)
                            tsd.embarkTiles.push_back(em.tile);

                        std::vector<std::vector<std::int32_t>> embarkFwd;
                        embarkFwd.reserve(embarks.size());
                        for (const auto & em : embarks)
                            embarkFwd.push_back(buildForwardDistances(trTmpl.gridId, em.tile));

                        for (std::size_t pi = 0; pi < propCount; ++pi)
                        {
                            if (propDrops[pi].empty()) continue;
                            std::int32_t bestArrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                            std::int32_t bestRoundTrip = UNIFIED_PROD_UNREACHABLE_TURNS;
                            for (std::size_t ei = 0; ei < embarks.size(); ++ei)
                            {
                                const auto & ef = embarkFwd[ei];
                                for (const auto & [dTile, walkTurns] : propDrops[pi])
                                {
                                    const std::size_t dIdx = cellIdxOf(dTile);
                                    if (dIdx >= ef.size() || ef[dIdx] >= std::numeric_limits<std::int32_t>::max())
                                        continue;
                                    const std::int32_t sailTurns = std::max<std::int32_t>(
                                        1, (ef[dIdx] + trTmpl.movementPoints - 1) / trTmpl.movementPoints);
                                    // Unloaded passenger acts on the next turn (+1 post-unload delay).
                                    const std::int32_t arrive = 1 + embarks[ei].meetTurns + sailTurns + 1 + walkTurns;
                                    if (arrive < bestArrive)
                                    {
                                        bestArrive = arrive;
                                        bestRoundTrip = sailTurns * 2;
                                    }
                                }
                            }
                            if (bestArrive < UNIFIED_PROD_UNREACHABLE_TURNS)
                            {
                                tsd.capperLegs.push_back({
                                    static_cast<std::int32_t>(pi),
                                    bestArrive,
                                    bestRoundTrip,
                                    capTmpl.gridId,
                                    std::max<std::int32_t>(1, capTmpl.movementPoints),
                                    std::max<std::int32_t>(1, capTmpl.captureRate > 0 ? capTmpl.captureRate : static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP)),
                                });
                                if (m_input.properties[pi].claimedTurn >= m_input.horizonTurns &&
                                    bestArrive < minIslandFerryEta)
                                {
                                    minIslandFerryEta = bestArrive;
                                }
                            }
                        }
                    }

                    // Stranded combat armor ferrying (e.g. Lander carrying Tank/Artillery off home island).
                    if (!strandedCombatIdx.empty() && maxLiveEnemyCap > 0)
                    {
                        MilliFunds totalCombatUnlock = 0;
                        std::int32_t minCArrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                        std::int32_t slotsUsed = 0;
                        for (const std::size_t li : strandedCombatIdx)
                        {
                            if (slotsUsed >= trTmpl.loadingPlace)
                                break;
                            const auto & lp = m_input.friendlyPassengers[li];
                            const auto & pGrid = m_input.grids[static_cast<std::size_t>(lp.gridId)];
                            const auto & eRev = enemyRevByGrid[lp.gridId];
                            const auto & pFwd = livePassengerFwd[li];
                            std::int32_t bestEmbarkT = UNIFIED_PROD_UNREACHABLE_TURNS;
                            TilePoint bestEmbark = INVALID_TILE;
                            for (int y = 0; y < m_input.height; ++y)
                            {
                                for (int x = 0; x < m_input.width; ++x)
                                {
                                    const TilePoint e{x, y};
                                    if (!canLoadCell(e) || !tileEnterable(pGrid, e)) continue;
                                    const std::size_t eIdx = cellIdxOf(e);
                                    if (trFromSite[eIdx] >= std::numeric_limits<std::int32_t>::max() ||
                                        eIdx >= pFwd.size() || pFwd[eIdx] >= std::numeric_limits<std::int32_t>::max())
                                        continue;
                                    const std::int32_t tTr = trFromSite[eIdx] == 0
                                        ? 0 : (trFromSite[eIdx] + trTmpl.movementPoints - 1) / trTmpl.movementPoints;
                                    const std::int32_t tP = pFwd[eIdx] == 0
                                        ? 0 : (pFwd[eIdx] + std::max<std::int32_t>(1, lp.movementPoints) - 1) /
                                              std::max<std::int32_t>(1, lp.movementPoints);
                                    const std::int32_t mt = std::max(tTr, tP);
                                    if (mt < bestEmbarkT)
                                    {
                                        bestEmbarkT = mt;
                                        bestEmbark = e;
                                    }
                                }
                            }
                            if (bestEmbark == INVALID_TILE) continue;
                            const auto eFwd = buildForwardDistances(trTmpl.gridId, bestEmbark);
                            std::int32_t bestArrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                            for (int y = 0; y < m_input.height; ++y)
                            {
                                for (int x = 0; x < m_input.width; ++x)
                                {
                                    const TilePoint d{x, y};
                                    if (!canUnloadCell(d) || !tileEnterable(pGrid, d)) continue;
                                    const std::size_t dIdx = cellIdxOf(d);
                                    if (dIdx >= eFwd.size() || eFwd[dIdx] >= std::numeric_limits<std::int32_t>::max())
                                        continue;
                                    const std::int32_t sailT = std::max<std::int32_t>(
                                        1, (eFwd[dIdx] + trTmpl.movementPoints - 1) / trTmpl.movementPoints);
                                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                                    {
                                        const StepVector st = entryStep(dir);
                                        const TilePoint u{x + st.dx, y + st.dy};
                                        if (u.x < 0 || u.x >= m_input.width || u.y < 0 || u.y >= m_input.height ||
                                            !tileEnterable(pGrid, u))
                                            continue;
                                        const std::size_t uIdx = cellIdxOf(u);
                                        if (uIdx >= eRev.size() || eRev[uIdx] >= std::numeric_limits<std::int32_t>::max())
                                            continue;
                                        const std::int32_t walkT = (eRev[uIdx] + std::max<std::int32_t>(1, lp.movementPoints) - 1) /
                                                                   std::max<std::int32_t>(1, lp.movementPoints);
                                        bestArrive = std::min(bestArrive, 1 + bestEmbarkT + sailT + walkT);
                                    }
                                }
                            }
                            if (bestArrive < m_input.horizonTurns)
                            {
                                const MilliFunds stake = std::min(lp.liveCapital, maxLiveEnemyCap);
                                totalCombatUnlock += (stake * static_cast<MilliFunds>(m_input.horizonTurns - bestArrive)) /
                                                     std::max<std::int32_t>(1, m_input.horizonTurns);
                                minCArrive = std::min(minCArrive, bestArrive);
                                ++slotsUsed;
                            }
                        }
                        tsd.combatFerryGain = totalCombatUnlock;
                        tsd.minCombatArriveTurns = minCArrive;
                    }
                }
            }

            if (minIslandFerryEta < UNIFIED_PROD_UNREACHABLE_TURNS)
            {
                const std::int32_t needed = minIslandFerryEta + FERRY_PROD_CAP_TURNS + FERRY_PROD_SLACK;
                m_ferryHorizon = std::clamp(std::max(m_input.horizonTurns, needed), m_input.horizonTurns, MAX_MAP_REACH_HORIZON);
            }

            // Account for existing live own transports using exact live-passenger conservation:
            // filled slots claim 2 waves of island captures, while unfilled slots expose boarding legs for newly built cappers.
            fast->waitingTransportBySiteCapTmpl.assign(siteCount * tmplCount, {});
            fast->totalWaitingLiveTransportSlots = 0;
            std::int32_t remainingLiveCappers = 0;
            if (!m_input.friendlyPassengers.empty())
            {
                for (const auto & lp : m_input.friendlyPassengers)
                    if (lp.canCapture) ++remainingLiveCappers;
            }
            else
            {
                remainingLiveCappers = m_input.friendlyCapperCount;
            }
            for (const auto & liveTr : m_input.friendlyTransports)
            {
                if (liveTr.templateIndex < 0 || liveTr.templateIndex >= static_cast<int>(tmplCount) || liveTr.loadingPlace <= 0)
                    continue;
                int bestSite = -1;
                std::int32_t bestLegs = 0;
                for (std::size_t si = 0; si < siteCount; ++si)
                {
                    if (m_input.sites[si].owner != OwnerSign::Ours) continue;
                    const auto & tsd = fast->transportBySiteTmpl[si * tmplCount + static_cast<std::size_t>(liveTr.templateIndex)];
                    if (static_cast<std::int32_t>(tsd.capperLegs.size()) > bestLegs)
                    {
                        bestLegs = static_cast<std::int32_t>(tsd.capperLegs.size());
                        bestSite = static_cast<int>(si);
                    }
                }
                if (bestSite < 0) continue;
                const auto & tsd = fast->transportBySiteTmpl[
                    static_cast<std::size_t>(bestSite) * tmplCount + static_cast<std::size_t>(liveTr.templateIndex)];
                const std::int32_t freeSlots = std::max<std::int32_t>(0, liveTr.loadingPlace - liveTr.loadedCount);
                const std::int32_t onMapFill = std::min<std::int32_t>(
                    freeSlots, std::max<std::int32_t>(0, remainingLiveCappers));
                remainingLiveCappers = std::max<std::int32_t>(0, remainingLiveCappers - onMapFill);
                const std::int32_t filledSlots = std::min<std::int32_t>(
                    liveTr.loadingPlace, std::max<std::int32_t>(0, liveTr.loadedCount) + onMapFill);
                const std::int32_t unfilledSlots = std::max<std::int32_t>(0, freeSlots - onMapFill);

                if (filledSlots > 0)
                {
                    std::int32_t waveDelay = 0;
                    for (int wave = 0; wave < 2; ++wave)
                    {
                        std::int32_t maxRoundTrip = 0;
                        bool anyClaim = false;
                        for (std::int32_t trip = 0; trip < filledSlots; ++trip)
                        {
                            int bestPi = -1;
                            std::int32_t bestOwn = UNIFIED_PROD_UNREACHABLE_TURNS;
                            std::int32_t bestRt = 0;
                            int bestCapGrid = -1;
                            std::int32_t bestCapMove = 1;
                            for (const auto & leg : tsd.capperLegs)
                            {
                                const std::size_t pi = static_cast<std::size_t>(leg.propIdx);
                                if (pi >= propCount || m_input.properties[pi].blocked) continue;
                                const std::int32_t ownT =
                                    waveDelay + std::max<std::int32_t>(1, leg.arriveTurns - 1) + FERRY_PROD_CAP_TURNS;
                                if (ownT < m_ferryHorizon && ownT < fast->liveTransportClaimTurns[pi] &&
                                    ownT < m_input.properties[pi].claimedTurn && ownT < bestOwn)
                                {
                                    bestOwn = ownT;
                                    bestPi = leg.propIdx;
                                    bestRt = leg.roundTripTurns;
                                    bestCapGrid = leg.capperGridId;
                                    bestCapMove = leg.capperMove;
                                }
                            }
                            if (bestPi < 0) break;
                            anyClaim = true;
                            maxRoundTrip = std::max(maxRoundTrip, bestRt);
                            fast->liveTransportClaimTurns[static_cast<std::size_t>(bestPi)] = bestOwn;
                            std::int32_t curT = bestOwn;
                            int curP = bestPi;
                            if (bestCapGrid >= 0 && m_propToPropCost.contains(bestCapGrid))
                            {
                                const auto & p2p = m_propToPropCost.at(bestCapGrid);
                                while (curT < m_ferryHorizon)
                                {
                                    int nextP = -1;
                                    std::int32_t nextOwn = UNIFIED_PROD_UNREACHABLE_TURNS;
                                    for (std::size_t pi = 0; pi < propCount; ++pi)
                                    {
                                        if (m_input.properties[pi].blocked) continue;
                                        const std::int32_t c = p2p[static_cast<std::size_t>(curP)][pi];
                                        if (c >= std::numeric_limits<std::int32_t>::max()) continue;
                                        const std::int32_t wt = (c + bestCapMove - 1) / bestCapMove;
                                        const std::int32_t ownT = curT + wt + FERRY_PROD_CAP_TURNS;
                                        if (ownT < m_ferryHorizon && ownT < fast->liveTransportClaimTurns[pi] &&
                                            ownT < m_input.properties[pi].claimedTurn && ownT < nextOwn)
                                        {
                                            nextOwn = ownT;
                                            nextP = static_cast<int>(pi);
                                        }
                                    }
                                    if (nextP < 0) break;
                                    fast->liveTransportClaimTurns[static_cast<std::size_t>(nextP)] = nextOwn;
                                    curT = nextOwn;
                                    curP = nextP;
                                }
                            }
                        }
                        if (!anyClaim || maxRoundTrip <= 0) break;
                        waveDelay += maxRoundTrip;
                        if (waveDelay >= m_ferryHorizon - 2) break;
                    }
                }

                if (unfilledSlots > 0 && !tsd.capperLegs.empty())
                {
                    fast->totalWaitingLiveTransportSlots += unfilledSlots;
                    const auto & lTmpl = m_input.templates[static_cast<std::size_t>(liveTr.templateIndex)];
                    for (std::size_t si = 0; si < siteCount; ++si)
                    {
                        const auto & ownSite = m_input.sites[si];
                        if (ownSite.owner != OwnerSign::Ours) continue;
                        for (const int cti : ownSite.buildableTemplateIndices)
                        {
                            if (cti < 0 || cti >= static_cast<int>(tmplCount)) continue;
                            const auto & cTmpl = m_input.templates[static_cast<std::size_t>(cti)];
                            if (!cTmpl.canCapture || cTmpl.gridId < 0 || cTmpl.movementPoints <= 0) continue;
                            const bool compat = lTmpl.transportableTemplateIndices.empty() ||
                                std::ranges::find(lTmpl.transportableTemplateIndices, cti) !=
                                    lTmpl.transportableTemplateIndices.end();
                            if (!compat) continue;
                            const auto & cFwds = m_siteForwardCost[cTmpl.gridId];
                            if (si >= cFwds.size() || cFwds[si].size() < cells) continue;
                            bool reachesEmbark = tsd.embarkTiles.empty();
                            for (const TilePoint em : tsd.embarkTiles)
                            {
                                const std::size_t eIdx = cellIdxOf(em);
                                if (eIdx < cFwds[si].size() && cFwds[si][eIdx] < std::numeric_limits<std::int32_t>::max())
                                {
                                    reachesEmbark = true;
                                    break;
                                }
                            }
                            if (!reachesEmbark) continue;
                            auto & outLegs = fast->waitingTransportBySiteCapTmpl[si * tmplCount + static_cast<std::size_t>(cti)];
                            for (const auto & leg : tsd.capperLegs)
                            {
                                bool merged = false;
                                for (auto & existing : outLegs)
                                {
                                    if (existing.propIdx == leg.propIdx)
                                    {
                                        existing.arriveTurns = std::min(existing.arriveTurns, leg.arriveTurns);
                                        merged = true;
                                        break;
                                    }
                                }
                                if (!merged)
                                    outLegs.push_back({leg.propIdx, leg.arriveTurns, cTmpl.gridId, cTmpl.movementPoints});
                            }
                        }
                    }
                }
            }
        }
        // Clear caches populated during precompute before transport tables were finalized.
        if (m_fast)
        {
            m_fast->capperCache.clear();
            m_fast->tomorrowCache.clear();
        }
    }

    int UnifiedProductionModel::findSiteIndex(TilePoint tile, OwnerSign owner) const
    {
        for (int i = 0; i < static_cast<int>(m_input.sites.size()); ++i)
        {
            const auto & s = m_input.sites[static_cast<std::size_t>(i)];
            if (s.tile == tile && s.owner == owner)
                return i;
        }
        return -1;
    }

    bool UnifiedProductionModel::siteBuildsOnlyAir(int siteIdx) const
    {
        const auto & site = m_input.sites[static_cast<std::size_t>(siteIdx)];
        bool any = false;
        for (const int ti : site.buildableTemplateIndices)
        {
            if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                continue;
            any = true;
            if (!m_input.templates[static_cast<std::size_t>(ti)].bypassesGroundDefense)
                return false;
        }
        return any;
    }

    std::int32_t UnifiedProductionModel::siteMinArrival(int siteIdx) const
    {
        std::int32_t best = UNIFIED_PROD_UNREACHABLE_TURNS;
        const auto & site = m_input.sites[static_cast<std::size_t>(siteIdx)];
        for (const int ti : site.buildableTemplateIndices)
        {
            if (ti >= 0 && ti < static_cast<int>(m_input.templates.size()))
                best = std::min(best, m_combatMoveTurns[static_cast<std::size_t>(siteIdx)][static_cast<std::size_t>(ti)]);
        }
        return best;
    }

    std::int32_t UnifiedProductionModel::siteMinCaptureArrival(int siteIdx) const
    {
        std::int32_t best = UNIFIED_PROD_UNREACHABLE_TURNS;
        const auto & site = m_input.sites[static_cast<std::size_t>(siteIdx)];
        for (const int ti : site.buildableTemplateIndices)
        {
            if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                continue;
            const auto & tmpl = m_input.templates[static_cast<std::size_t>(ti)];
            if (!tmpl.canCapture || tmpl.captureRate <= 0 || tmpl.movementPoints <= 0)
                continue;
            const std::int32_t capTurns =
                (m_input.capturePointsToCapture + tmpl.captureRate - 1) / tmpl.captureRate;
            for (int p = 0; p < static_cast<int>(m_input.properties.size()); ++p)
            {
                const auto & prop = m_input.properties[static_cast<std::size_t>(p)];
                if (prop.blocked || prop.owner != OwnerSign::Neutral)
                    continue;
                const std::int32_t mv = travelTurnsSiteToProp(siteIdx, p, tmpl);
                if (mv >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    continue;
                const std::int32_t ownTurn = std::max<std::int32_t>(1, mv) + capTurns;
                if (ownTurn < prop.claimedTurn && ownTurn < m_input.horizonTurns && ownTurn < best)
                    best = ownTurn;
            }
        }
        return best;
    }

    std::vector<std::int32_t> UnifiedProductionModel::buildClaimedTurns(std::span<const std::int32_t> overrideTurns) const
    {
        const std::int32_t maxClaim = std::max(m_input.horizonTurns, m_ferryHorizon);
        std::vector<std::int32_t> claimed(m_input.properties.size(), maxClaim);
        for (std::size_t i = 0; i < m_input.properties.size(); ++i)
        {
            std::int32_t c = (i < overrideTurns.size()) ? overrideTurns[i] : m_input.properties[i].claimedTurn;
            if (c >= m_input.horizonTurns)
                c = maxClaim;
            if (m_fast && i < m_fast->liveTransportClaimTurns.size())
                c = std::min(c, m_fast->liveTransportClaimTurns[i]);
            claimed[i] = c;
        }
        return claimed;
    }

    std::vector<double> UnifiedProductionModel::buildInitialCoverage() const
    {
        std::vector<double> cov(m_input.enemies.size(), 0.0);
        for (std::size_t i = 0; i < m_input.enemies.size(); ++i)
            cov[i] = std::max(0.0, m_input.enemies[i].initialFriendlyCoverage);
        return cov;
    }

    std::int32_t UnifiedProductionModel::travelTurnsSiteToProp(int siteIdx, int propIdx, const ProductionUnitTemplate & tmpl) const
    {
        if (tmpl.movementPoints <= 0)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        if (m_fast && tmpl.gridId >= 0 &&
            static_cast<std::size_t>(tmpl.gridId) < m_fast->siteToPropByGrid.size())
        {
            const auto & gridTable = m_fast->siteToPropByGrid[static_cast<std::size_t>(tmpl.gridId)];
            if (static_cast<std::size_t>(siteIdx) < gridTable.size())
            {
                const std::int32_t cost = gridTable[static_cast<std::size_t>(siteIdx)][static_cast<std::size_t>(propIdx)];
                if (cost == std::numeric_limits<std::int32_t>::max())
                    return UNIFIED_PROD_UNREACHABLE_TURNS;
                return (cost + tmpl.movementPoints - 1) / tmpl.movementPoints;
            }
        }
        if (const auto it = m_siteToPropCost.find(tmpl.gridId); it != m_siteToPropCost.end())
        {
            const std::int32_t cost = it->second[static_cast<std::size_t>(siteIdx)][static_cast<std::size_t>(propIdx)];
            if (cost == std::numeric_limits<std::int32_t>::max())
                return UNIFIED_PROD_UNREACHABLE_TURNS;
            return (cost + tmpl.movementPoints - 1) / tmpl.movementPoints;
        }
        return UNIFIED_PROD_UNREACHABLE_TURNS;
    }

    std::int32_t UnifiedProductionModel::travelTurnsPropToProp(int pA, int pB, const ProductionUnitTemplate & tmpl) const
    {
        if (tmpl.movementPoints <= 0)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        if (m_fast && tmpl.gridId >= 0 &&
            static_cast<std::size_t>(tmpl.gridId) < m_fast->propToPropByGrid.size())
        {
            const auto & gridTable = m_fast->propToPropByGrid[static_cast<std::size_t>(tmpl.gridId)];
            if (static_cast<std::size_t>(pA) < gridTable.size())
            {
                const std::int32_t cost = gridTable[static_cast<std::size_t>(pA)][static_cast<std::size_t>(pB)];
                if (cost == std::numeric_limits<std::int32_t>::max())
                    return UNIFIED_PROD_UNREACHABLE_TURNS;
                return (cost + tmpl.movementPoints - 1) / tmpl.movementPoints;
            }
        }
        if (const auto it = m_propToPropCost.find(tmpl.gridId); it != m_propToPropCost.end())
        {
            const std::int32_t cost = it->second[static_cast<std::size_t>(pA)][static_cast<std::size_t>(pB)];
            if (cost == std::numeric_limits<std::int32_t>::max())
                return UNIFIED_PROD_UNREACHABLE_TURNS;
            return (cost + tmpl.movementPoints - 1) / tmpl.movementPoints;
        }
        return UNIFIED_PROD_UNREACHABLE_TURNS;
    }

    MilliFunds UnifiedProductionModel::propertyStreamValue(const ProductionCapturableProperty & prop, std::int32_t ownTurn) const
    {
        if (ownTurn >= m_input.horizonTurns)
            return 0;
        MilliFunds total = 0;
        if (prop.income > 0)
        {
            const std::int32_t ownedTurns = std::max<std::int32_t>(0, m_input.horizonTurns - ownTurn);
            const std::int32_t multiplier = prop.owner == OwnerSign::Enemy ? 2 : 1;
            const MilliFunds rawStream = static_cast<MilliFunds>(ownedTurns) * prop.income * multiplier;
            total += scalePaybackToRelevanceHorizon(rawStream, m_input.horizonTurns);
        }
        total += combatBonusCaptureValue(prop.tile, ownTurn, m_input.horizonTurns);
        total += siteCaptureProductionSurplus(prop.tile, ownTurn, m_input.horizonTurns);
        return total;
    }

    std::int32_t UnifiedProductionModel::effectiveDirectVehicles() const
    {
        if (m_input.friendlyDirectVehicleCount > 0)
            return m_input.friendlyDirectVehicleCount;
        if (m_input.friendlyDirectCapital > 0)
            return std::max<std::int32_t>(1, m_input.friendlyCombatUnitCount - m_input.friendlyIndirectCount);
        return 0;
    }

    UnifiedProductionModel::ScreenInventory UnifiedProductionModel::initialScreens() const
    {
        return {effectiveScreenBodies(), m_input.friendlyVehicleScreens};
    }

    std::int32_t UnifiedProductionModel::effectiveScreenBodies() const
    {
        if (m_input.friendlyScreenBodies > 0)
            return m_input.friendlyScreenBodies;
        if (m_input.friendlyCapperCount > 0 || m_input.friendlyDirectVehicleCount > 0)
            return 0;
        if (m_input.friendlyDirectCapital > 0)
        {
            if (m_input.enemyDirectCapital > 0)
            {
                const MilliFunds unitRef = std::max<MilliFunds>(
                    1, m_input.enemyDirectCapital / std::max<std::int32_t>(1, effectiveEnemyDirectCount()));
                return static_cast<std::int32_t>(
                    std::max<MilliFunds>(1, (m_input.friendlyDirectCapital + unitRef - 1) / unitRef));
            }
            return std::max<std::int32_t>(1, m_input.friendlyCombatUnitCount);
        }
        return 0;
    }

    std::int32_t UnifiedProductionModel::enemyAttackTurnsToTile(std::size_t ei, TilePoint target) const
    {
        if (ei >= m_input.enemies.size() || target == INVALID_TILE)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        if (m_fast && ei < m_fast->enemyAttackTurnsGrid.size())
        {
            const auto & g = m_fast->enemyAttackTurnsGrid[ei];
            if (!g.empty() && target.x >= 0 && target.x < m_input.width &&
                target.y >= 0 && target.y < m_input.height)
            {
                return g[static_cast<std::size_t>(target.y) * static_cast<std::size_t>(m_input.width) +
                         static_cast<std::size_t>(target.x)];
            }
            if (g.empty())
                return UNIFIED_PROD_UNREACHABLE_TURNS;
        }
        const auto & e = m_input.enemies[ei];
        if (e.tile == INVALID_TILE)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const std::int32_t minR = std::max<std::int32_t>(1, e.minRange);
        const std::int32_t maxR = std::max<std::int32_t>(minR, e.maxRange);
        const int md = manhattanDistance(e.tile, target);
        if (md >= minR && md <= maxR)
            return e.spawnDelayTurns;
        if (!e.canMoveAndFire || e.movementPoints <= 0 ||
            ei >= m_enemyForwardCost.size() || m_enemyForwardCost[ei].empty())
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const auto & fwd = m_enemyForwardCost[ei];
        const int x0 = std::max(0, target.x - maxR);
        const int x1 = std::min(m_input.width - 1, target.x + maxR);
        const int y0 = std::max(0, target.y - maxR);
        const int y1 = std::min(m_input.height - 1, target.y + maxR);
        std::int32_t bestCost = std::numeric_limits<std::int32_t>::max();
        for (int y = y0; y <= y1; ++y)
        {
            for (int x = x0; x <= x1; ++x)
            {
                const int d = manhattanDistance({x, y}, target);
                if (d < minR || d > maxR)
                    continue;
                const std::size_t idx =
                    static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) +
                    static_cast<std::size_t>(x);
                if (idx < fwd.size() && fwd[idx] < bestCost)
                    bestCost = fwd[idx];
            }
        }
        if (bestCost == std::numeric_limits<std::int32_t>::max())
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        return e.spawnDelayTurns + (bestCost + e.movementPoints - 1) / e.movementPoints;
    }

    TilePoint UnifiedProductionModel::bestFiringSquareToEnemy(int siteIdx, bool fromSite, TilePoint fromTile,
                                  const ProductionUnitTemplate & tmpl, std::size_t enemyIdx) const
    {
        if (enemyIdx >= m_input.enemies.size())
            return INVALID_TILE;
        const TilePoint enemyTile = m_input.enemies[enemyIdx].tile;
        if (enemyTile == INVALID_TILE)
            return INVALID_TILE;
        const int effGrid = (tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(m_input.grids.size()))
            ? tmpl.gridId : (!m_input.grids.empty() ? 0 : -1);
        if (effGrid < 0)
            return INVALID_TILE;
        const std::vector<std::int32_t> * fwdPtr = nullptr;
        if (fromSite)
        {
            const auto it = m_siteForwardCost.find(effGrid);
            if (it != m_siteForwardCost.end() && siteIdx >= 0 &&
                siteIdx < static_cast<int>(it->second.size()))
                fwdPtr = &it->second[static_cast<std::size_t>(siteIdx)];
        }
        if (fwdPtr == nullptr && fromTile != INVALID_TILE)
        {
            if (m_fast)
            {
                const ProdTileKey key{effGrid, fromTile.x, fromTile.y};
                auto it = m_fast->tileForwardCost.find(key);
                if (it == m_fast->tileForwardCost.end())
                    it = m_fast->tileForwardCost.emplace(key, buildForwardDistances(effGrid, fromTile)).first;
                fwdPtr = &it->second;
            }
            else
            {
                const auto key = std::tuple{effGrid, fromTile.x, fromTile.y};
                auto it = m_tileForwardCost.find(key);
                if (it == m_tileForwardCost.end())
                    it = m_tileForwardCost.emplace(key, buildForwardDistances(effGrid, fromTile)).first;
                fwdPtr = &it->second;
            }
        }
        if (fwdPtr == nullptr || fwdPtr->empty())
            return INVALID_TILE;
        const auto & fwd = *fwdPtr;
        const std::int32_t minR = std::max<std::int32_t>(1, tmpl.minRange);
        const std::int32_t maxR = std::max<std::int32_t>(minR, tmpl.maxRange);
        const int x0 = std::max(0, enemyTile.x - maxR);
        const int x1 = std::min(m_input.width - 1, enemyTile.x + maxR);
        const int y0 = std::max(0, enemyTile.y - maxR);
        const int y1 = std::min(m_input.height - 1, enemyTile.y + maxR);
        std::int32_t bestCost = std::numeric_limits<std::int32_t>::max();
        TilePoint bestTile = INVALID_TILE;
        for (int y = y0; y <= y1; ++y)
        {
            for (int x = x0; x <= x1; ++x)
            {
                const int d = manhattanDistance({x, y}, enemyTile);
                if (d < minR || d > maxR)
                    continue;
                const std::size_t idx =
                    static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) +
                    static_cast<std::size_t>(x);
                if (idx < fwd.size() && fwd[idx] < bestCost)
                {
                    bestCost = fwd[idx];
                    bestTile = {x, y};
                }
            }
        }
        return bestTile;
    }

    std::int32_t UnifiedProductionModel::siteToSiteAttackTurns(int fromSiteIdx, int toSiteIdx,
                                    const ProductionUnitTemplate & unitTmpl) const
    {
        if (unitTmpl.movementPoints <= 0 ||
            fromSiteIdx < 0 || fromSiteIdx >= static_cast<int>(m_input.sites.size()) ||
            toSiteIdx < 0 || toSiteIdx >= static_cast<int>(m_input.sites.size()))
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const TilePoint targetTile = m_input.sites[static_cast<std::size_t>(toSiteIdx)].tile;
        if (targetTile == INVALID_TILE)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const auto it = m_siteForwardCost.find(unitTmpl.gridId);
        if (it == m_siteForwardCost.end() || fromSiteIdx >= static_cast<int>(it->second.size()))
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const auto & fwd = it->second[static_cast<std::size_t>(fromSiteIdx)];
        const std::int32_t minR = std::max<std::int32_t>(1, unitTmpl.minRange);
        const std::int32_t maxR = std::max<std::int32_t>(minR, unitTmpl.maxRange);
        const int x0 = std::max(0, targetTile.x - maxR);
        const int x1 = std::min(m_input.width - 1, targetTile.x + maxR);
        const int y0 = std::max(0, targetTile.y - maxR);
        const int y1 = std::min(m_input.height - 1, targetTile.y + maxR);
        std::int32_t bestCost = std::numeric_limits<std::int32_t>::max();
        for (int y = y0; y <= y1; ++y)
        {
            for (int x = x0; x <= x1; ++x)
            {
                const int d = manhattanDistance({x, y}, targetTile);
                if (d < minR || d > maxR)
                    continue;
                const std::size_t idx =
                    static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) +
                    static_cast<std::size_t>(x);
                if (idx < fwd.size() && fwd[idx] < bestCost)
                    bestCost = fwd[idx];
            }
        }
        if (bestCost == std::numeric_limits<std::int32_t>::max())
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const std::int32_t moveTurns = bestCost == 0 ? 0 : (bestCost + unitTmpl.movementPoints - 1) / unitTmpl.movementPoints;
        return moveTurns + ((!unitTmpl.canMoveAndFire && moveTurns > 0) ? 1 : 0);
    }

    std::int32_t UnifiedProductionModel::effectiveEnemyDirectCount() const
    {
        if (m_input.enemyDirectCount > 0)
            return m_input.enemyDirectCount;
        std::int32_t count = 0;
        for (const auto & e : m_input.enemies)
        {
            if (e.hp > 0.0 && e.canMoveAndFire)
                ++count;
        }
        return count;
    }

    std::int32_t UnifiedProductionModel::moveTurnsSiteToEnemy(int siteIdx, const ProductionUnitTemplate & tmpl,
                                  std::size_t enemyIdx) const
    {
        if (tmpl.movementPoints <= 0 || enemyIdx >= m_input.enemies.size())
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const TilePoint enemyTile = m_input.enemies[enemyIdx].tile;
        if (enemyTile == INVALID_TILE)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const auto it = m_siteForwardCost.find(tmpl.gridId);
        if (it != m_siteForwardCost.end() && siteIdx >= 0 &&
            siteIdx < static_cast<int>(it->second.size()))
        {
            const auto & fwd = it->second[static_cast<std::size_t>(siteIdx)];
            const auto idxOf = [&](int x, int y) {
                return static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) +
                    static_cast<std::size_t>(x);
            };
            std::int32_t bestCost = std::numeric_limits<std::int32_t>::max();
            const int minR = std::max<std::int32_t>(1, tmpl.minRange);
            const int maxR = std::max<std::int32_t>(minR, tmpl.maxRange);
            const int x0 = std::max(0, enemyTile.x - maxR);
            const int x1 = std::min(m_input.width - 1, enemyTile.x + maxR);
            const int y0 = std::max(0, enemyTile.y - maxR);
            const int y1 = std::min(m_input.height - 1, enemyTile.y + maxR);
            for (int y = y0; y <= y1; ++y)
            {
                for (int x = x0; x <= x1; ++x)
                {
                    const int d = manhattanDistance({x, y}, enemyTile);
                    if (d < minR || d > maxR)
                        continue;
                    const std::int32_t c = fwd[idxOf(x, y)];
                    if (c < bestCost)
                        bestCost = c;
                }
            }
            if (bestCost == std::numeric_limits<std::int32_t>::max())
                return UNIFIED_PROD_UNREACHABLE_TURNS;
            return (bestCost + tmpl.movementPoints - 1) / tmpl.movementPoints;
        }
        return UNIFIED_PROD_UNREACHABLE_TURNS;
    }

    std::int32_t UnifiedProductionModel::moveTurnsTileToEnemy(TilePoint origin, const ProductionUnitTemplate & tmpl,
                                  std::size_t enemyIdx) const
    {
        if (tmpl.movementPoints <= 0 || enemyIdx >= m_input.enemies.size())
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const TilePoint enemyTile = m_input.enemies[enemyIdx].tile;
        if (enemyTile == INVALID_TILE)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        if (tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(m_input.grids.size()) &&
            origin.x >= 0 && origin.x < m_input.width && origin.y >= 0 && origin.y < m_input.height)
        {
            const std::int32_t minR = std::max<std::int32_t>(1, tmpl.minRange);
            const std::int32_t maxR = std::max<std::int32_t>(minR, tmpl.maxRange);
            const std::vector<std::int32_t> * distPtr = nullptr;
            if (m_fast)
            {
                const ProdFireRingKey key{tmpl.gridId, minR, maxR, enemyIdx};
                auto it = m_fast->enemyFireRingCost.find(key);
                if (it == m_fast->enemyFireRingCost.end())
                {
                    it = m_fast->enemyFireRingCost.emplace(
                        key, buildReverseDistances(tmpl.gridId, std::span<const TilePoint>(&enemyTile, 1), minR, maxR)).first;
                }
                distPtr = &it->second;
            }
            else
            {
                const auto key = std::tuple{tmpl.gridId, minR, maxR, enemyIdx};
                auto it = m_enemyFireRingCost.find(key);
                if (it == m_enemyFireRingCost.end())
                {
                    it = m_enemyFireRingCost.emplace(
                        key, buildReverseDistances(tmpl.gridId, std::span<const TilePoint>(&enemyTile, 1), minR, maxR)).first;
                }
                distPtr = &it->second;
            }
            const std::size_t cell =
                static_cast<std::size_t>(origin.y) * static_cast<std::size_t>(m_input.width) +
                static_cast<std::size_t>(origin.x);
            const std::int32_t cost = cell < distPtr->size()
                ? (*distPtr)[cell] : std::numeric_limits<std::int32_t>::max();
            if (cost == std::numeric_limits<std::int32_t>::max())
                return UNIFIED_PROD_UNREACHABLE_TURNS;
            return (cost + tmpl.movementPoints - 1) / tmpl.movementPoints;
        }
        return UNIFIED_PROD_UNREACHABLE_TURNS;
    }

    MilliFunds UnifiedProductionModel::evaluateCapperGain(int siteIdx, int tmplIdx, std::int32_t spawnTurn, bool hasCombatPresence,
                              std::int32_t friendlyCapperCount,
                              std::vector<std::int32_t> & claims,
                              bool hasDirectArmor) const
    {
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        if (!tmpl.canCapture || tmpl.captureRate <= 0 || tmpl.movementPoints <= 0 || m_input.properties.empty())
            return 0;
        const std::vector<std::int32_t> origClaims = claims;
        const std::int32_t horizon = m_input.horizonTurns;
        const std::int32_t capTurns =
            (m_input.capturePointsToCapture + tmpl.captureRate - 1) / tmpl.captureRate;

        std::int32_t curTurn = spawnTurn + 1;
        int curProp = -1;
        MilliFunds totalGain = 0;
        while (curTurn < horizon - 1)
        {
            int bestProp = -1;
            std::int32_t bestOwnTurn = horizon;
            MilliFunds bestGain = 0;
            for (int p = 0; p < static_cast<int>(m_input.properties.size()); ++p)
            {
                const auto & prop = m_input.properties[static_cast<std::size_t>(p)];
                if (prop.blocked || p == curProp ||
                    !(prop.owner == OwnerSign::Neutral || (hasCombatPresence && prop.owner == OwnerSign::Enemy)))
                    continue;
                const std::int32_t moveTurns = curProp < 0
                    ? travelTurnsSiteToProp(siteIdx, p, tmpl)
                    : travelTurnsPropToProp(curProp, p, tmpl);
                if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    continue;
                const bool enemyDefendsProp = (m_fast && static_cast<std::size_t>(p) < m_fast->enemyDefendsProp.size())
                    ? (m_fast->enemyDefendsProp[static_cast<std::size_t>(p)] != 0)
                    : (prop.owner == OwnerSign::Enemy && [&]() {
                          for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                          {
                              const auto & e = m_input.enemies[ei];
                              if (e.hp <= 0.0 || e.isProjected || e.tile == INVALID_TILE)
                                  continue;
                              if (e.tile == prop.tile)
                                  return true;
                              if (!e.canCapture && e.replacementCost > 0 && enemyAttackTurnsToTile(ei, prop.tile) <= 1)
                                  return true;
                          }
                          return false;
                      }());
                // An unescorted capper struck on a contested neutral city loses HP and needs an extra turn to reach 20 CP.
                const bool enemyContestsNeutral = !hasDirectArmor &&
                    ((m_fast && static_cast<std::size_t>(p) < m_fast->enemyContestsNeutralProp.size())
                         ? (m_fast->enemyContestsNeutralProp[static_cast<std::size_t>(p)] != 0)
                         : (prop.owner == OwnerSign::Neutral && [&]() {
                               for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                               {
                                   const auto & e = m_input.enemies[ei];
                                   if (e.hp <= 0.0 || e.isProjected || e.tile == INVALID_TILE)
                                       continue;
                                   if (e.tile == prop.tile || enemyAttackTurnsToTile(ei, prop.tile) <= 1)
                                       return true;
                               }
                               return false;
                           }()));
                const std::int32_t clearTurns = (enemyDefendsProp || enemyContestsNeutral) ? 1 : 0;
                const std::int32_t arrivalTurn = curTurn + std::max<std::int32_t>(1, moveTurns) - 1 + clearTurns;
                const std::int32_t finishTurn = arrivalTurn + capTurns - 1;
                const std::int32_t ownTurn = finishTurn + 1;
                if (ownTurn >= claims[static_cast<std::size_t>(p)] || ownTurn >= horizon)
                    continue;
                const MilliFunds afterVal = propertyStreamValue(prop, ownTurn);
                const MilliFunds beforeVal = propertyStreamValue(prop, claims[static_cast<std::size_t>(p)]);
                const MilliFunds gain = afterVal - beforeVal;
                if (gain > bestGain || (gain == bestGain && gain > 0 && ownTurn < bestOwnTurn))
                {
                    bestGain = gain;
                    bestProp = p;
                    bestOwnTurn = ownTurn;
                }
            }
            if (bestProp < 0 || bestGain <= 0)
                break;
            totalGain += bestGain;
            claims[static_cast<std::size_t>(bestProp)] = bestOwnTurn;
            curProp = bestProp;
            curTurn = bestOwnTurn;
        }
        // If an unfilled live friendly transport is waiting, compare walking against boarding it to unlock outer islands.
        const std::int32_t boughtCappers = std::max<std::int32_t>(0, friendlyCapperCount - m_input.friendlyCapperCount);
        if (m_fast && m_fast->totalWaitingLiveTransportSlots > boughtCappers)
        {
            const std::size_t bKey = static_cast<std::size_t>(siteIdx) * m_input.templates.size() +
                                     static_cast<std::size_t>(tmplIdx);
            if (bKey < m_fast->waitingTransportBySiteCapTmpl.size() &&
                !m_fast->waitingTransportBySiteCapTmpl[bKey].empty())
            {
                const std::int32_t ferryH = std::max(horizon, m_ferryHorizon);
                const auto boardPropVal = [&](std::size_t pi, std::int32_t ownT) -> MilliFunds {
                    if (pi >= m_input.properties.size() || ownT >= ferryH || m_input.properties[pi].blocked)
                        return 0;
                    const auto & pr = m_input.properties[pi];
                    const MilliFunds mult = pr.owner == OwnerSign::Enemy ? 2 : 1;
                    MilliFunds v = scalePaybackToRelevanceHorizon(
                        pr.income * mult * static_cast<MilliFunds>(ferryH - ownT), ferryH);
                    if (pr.hqEliminationValue > 0)
                        v += (pr.hqEliminationValue * static_cast<MilliFunds>(ferryH - ownT)) / ferryH;
                    if (pr.offensiveBonus > 0 || pr.defensiveBonus > 0 || pr.powerChargeBonus > 0)
                        v += combatBonusCaptureValue(pr.tile, ownT, ferryH);
                    v += siteCaptureProductionSurplus(pr.tile, ownT, ferryH);
                    return v;
                };
                int bestStartP = -1;
                std::int32_t bestStartOwn = ferryH;
                MilliFunds bestStartGain = 0;
                for (const auto & leg : m_fast->waitingTransportBySiteCapTmpl[bKey])
                {
                    const std::size_t pi = static_cast<std::size_t>(leg.propIdx);
                    if (pi >= m_input.properties.size() || pi >= origClaims.size() || m_input.properties[pi].blocked)
                        continue;
                    const std::int32_t ownT = spawnTurn + leg.arriveTurns + capTurns;
                    if (ownT >= ferryH || ownT >= origClaims[pi])
                        continue;
                    const MilliFunds g = std::max<MilliFunds>(0, boardPropVal(pi, ownT) - boardPropVal(pi, origClaims[pi]));
                    if (g > bestStartGain || (g == bestStartGain && g > 0 && ownT < bestStartOwn))
                    {
                        bestStartGain = g;
                        bestStartP = leg.propIdx;
                        bestStartOwn = ownT;
                    }
                }
                if (bestStartP >= 0 && bestStartGain > 0)
                {
                    std::vector<std::int32_t> ferryClaims = origClaims;
                    MilliFunds ferryGain = bestStartGain;
                    ferryClaims[static_cast<std::size_t>(bestStartP)] = bestStartOwn;
                    std::int32_t fCurT = bestStartOwn;
                    int fCurP = bestStartP;
                    if (tmpl.gridId >= 0 && m_propToPropCost.contains(tmpl.gridId))
                    {
                        const auto & p2p = m_propToPropCost.at(tmpl.gridId);
                        while (fCurT < ferryH)
                        {
                            int nextP = -1;
                            std::int32_t nextOwn = ferryH;
                            MilliFunds nextGain = 0;
                            for (std::size_t pi = 0; pi < m_input.properties.size() && pi < ferryClaims.size(); ++pi)
                            {
                                if (m_input.properties[pi].blocked) continue;
                                const std::int32_t c = p2p[static_cast<std::size_t>(fCurP)][pi];
                                if (c >= std::numeric_limits<std::int32_t>::max()) continue;
                                const std::int32_t wt = c <= tmpl.movementPoints ? 0 : (c - 1) / tmpl.movementPoints;
                                const std::int32_t ownT = fCurT + wt + capTurns;
                                if (ownT >= ferryH || ownT >= ferryClaims[pi]) continue;
                                const MilliFunds g = std::max<MilliFunds>(
                                    0, boardPropVal(pi, ownT) - boardPropVal(pi, ferryClaims[pi]));
                                if (g > nextGain)
                                {
                                    nextGain = g;
                                    nextP = static_cast<int>(pi);
                                    nextOwn = ownT;
                                }
                            }
                            if (nextP < 0 || nextGain <= 0) break;
                            ferryGain += nextGain;
                            ferryClaims[static_cast<std::size_t>(nextP)] = nextOwn;
                            fCurT = nextOwn;
                            fCurP = nextP;
                        }
                    }
                    if (ferryGain > totalGain)
                    {
                        totalGain = ferryGain;
                        claims = std::move(ferryClaims);
                    }
                }
            }
        }
        return totalGain;
    }

    MilliFunds UnifiedProductionModel::evaluateScreenGain(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                              MilliFunds friendlyDirectCapital, std::int32_t friendlyDirectVehicles,
                              std::int32_t friendlyIndirectCount,
                              std::int32_t friendlyScreenBodies) const
    {
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        if (!tmpl.canMoveAndFire || tmpl.movementPoints <= 0 || tmpl.cost <= 0)
            return 0;
        const MilliFunds twoWaveBudget = std::max<MilliFunds>(
            0, m_input.currentFunds + m_input.nextTurnIncome - m_input.nextTurnRepairBill);
        MilliFunds minDirectVehicleCost = (m_fast && static_cast<std::size_t>(siteIdx) < m_fast->siteMinDirectVehicleCost.size())
            ? m_fast->siteMinDirectVehicleCost[static_cast<std::size_t>(siteIdx)] : 0;
        if (!m_fast)
        {
            for (const int ti : m_input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices)
            {
                if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                    continue;
                const auto & t = m_input.templates[static_cast<std::size_t>(ti)];
                if (t.hasWeapons && t.canMoveAndFire && !t.canCapture && t.cost > 0 &&
                    (minDirectVehicleCost == 0 || t.cost < minDirectVehicleCost))
                {
                    minDirectVehicleCost = t.cost;
                }
            }
        }
        const bool incomingArmor = (friendlyDirectVehicles <= 0 && spawnTurn == 0 &&
                                    minDirectVehicleCost > 0 && m_input.currentFunds >= minDirectVehicleCost);
        if (friendlyDirectVehicles <= 0 && !incomingArmor)
            return 0;
        const MilliFunds curPerUnitCap = friendlyDirectVehicles > 0
            ? std::max<MilliFunds>(1, friendlyDirectCapital / friendlyDirectVehicles)
            : minDirectVehicleCost;
        // Keep Wave-0 and Wave-1 screen anchors time-consistent so delaying an Infantry to Wave 1 never invents extra screen value.
        const MilliFunds basePerUnitCap = (m_input.friendlyDirectCapital > 0 && effectiveDirectVehicles() > 0)
            ? std::max<MilliFunds>(1, m_input.friendlyDirectCapital / effectiveDirectVehicles())
            : minDirectVehicleCost;
        const MilliFunds perCombatUnitCap = (spawnTurn > 0 && basePerUnitCap > 0)
            ? std::min(curPerUnitCap, std::max(basePerUnitCap, minDirectVehicleCost))
            : curPerUnitCap;
        const MilliFunds effDirectCapital = friendlyDirectCapital > 0 ? friendlyDirectCapital : minDirectVehicleCost;
        if (tmpl.cost * 2 > effDirectCapital)
            return 0;

        std::int32_t groundEnemyStrikers =
            (m_fast && static_cast<std::size_t>(tmplIdx) < m_fast->groundEnemyStrikersByTmpl.size())
            ? m_fast->groundEnemyStrikersByTmpl[static_cast<std::size_t>(tmplIdx)] : 0;
        if (!m_fast)
        {
            for (const auto & enemy : m_input.enemies)
            {
                if (enemy.hp > 0.0 && enemy.canMoveAndFire && !enemy.bypassesGroundScreen &&
                    !(enemy.canCapture && enemy.replacementCost <= tmpl.cost) && enemy.spawnDelayTurns <= 0)
                {
                    ++groundEnemyStrikers;
                }
            }
        }
        if (groundEnemyStrikers <= 0)
            return 0;
        const std::int32_t horizon = std::max<std::int32_t>(1, m_input.horizonTurns);
        // Cap Wave-1 screen demand to Wave-0 baseline so delaying a screen to Wave 1 never invents extra screenGain.
        const std::int32_t effScreenDirect = spawnTurn > 0
            ? std::min(friendlyDirectVehicles, effectiveDirectVehicles())
            : friendlyDirectVehicles;
        const std::int32_t effScreenIndirect = spawnTurn > 0
            ? std::min(friendlyIndirectCount, m_input.friendlyIndirectCount)
            : friendlyIndirectCount;
        const std::int32_t neededScreens = std::min(groundEnemyStrikers, effScreenDirect + effScreenIndirect);
        // Front-line screens attrit across flanks: extra replacement bodies share marginal shield value, but still pay full screenBodyCost.
        if (friendlyScreenBodies >= neededScreens && tmpl.cost * 2 > perCombatUnitCap)
            return 0;
        const std::int32_t screenDenom = friendlyScreenBodies < neededScreens
            ? 1 : (1 + (friendlyScreenBodies - neededScreens));

        MilliFunds bestShieldSurplus = 0;
        const std::size_t enemyCount = m_input.enemies.size();
        const std::size_t siteTmplBase = (static_cast<std::size_t>(siteIdx) * m_input.templates.size() +
                                          static_cast<std::size_t>(tmplIdx)) * enemyCount;
        for (std::size_t ei = 0; ei < enemyCount; ++ei)
        {
            const auto & enemy = m_input.enemies[ei];
            if (enemy.hp <= 0.0 || !enemy.canMoveAndFire || enemy.bypassesGroundScreen ||
                (enemy.canCapture && enemy.replacementCost <= tmpl.cost) || enemy.spawnDelayTurns > 0)
                continue;
            const std::int32_t mt = (m_fast && siteTmplBase + ei < m_fast->siteToEnemyMoveTurns.size())
                ? m_fast->siteToEnemyMoveTurns[siteTmplBase + ei]
                : moveTurnsSiteToEnemy(siteIdx, tmpl, ei);
            if (mt >= UNIFIED_PROD_UNREACHABLE_TURNS)
                continue;
            // Mobile enemy strikers advance toward us while our screen advances toward them: meet at exact harmonic collision turn.
            const std::int32_t eTurns = enemyAttackTurnsToTile(ei, m_input.sites[static_cast<std::size_t>(siteIdx)].tile);
            const std::int32_t interceptTurns =
                (eTurns > 0 && eTurns < UNIFIED_PROD_UNREACHABLE_TURNS && mt > 0)
                ? std::max<std::int32_t>(1, (mt * eTurns + mt + eTurns - 1) / (mt + eTurns))
                : mt;
            const std::int32_t arriveTurn = spawnTurn + 1 + interceptTurns;
            if (arriveTurn >= horizon)
                continue;

            MilliFunds protectedThreat = ei < m_enemyPerTurnThreat.size() ? m_enemyPerTurnThreat[ei] : 0;
            if (m_fast && static_cast<std::size_t>(siteIdx) * enemyCount + ei < m_fast->screenThreatBySiteEnemy.size())
            {
                for (const auto & step : m_fast->screenThreatBySiteEnemy[static_cast<std::size_t>(siteIdx) * enemyCount + ei])
                {
                    if (step.cost > perCombatUnitCap)
                        break;
                    protectedThreat = step.threat;
                }
            }
            else
            {
                ProductionEnemyUnit fullEnemy = enemy;
                fullEnemy.hp = UNIFIED_PROD_FULL_HP;
                for (const int pti : m_input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices)
                {
                    if (pti < 0 || pti >= static_cast<int>(m_input.templates.size()))
                        continue;
                    const auto & pTmpl = m_input.templates[static_cast<std::size_t>(pti)];
                    if (pTmpl.canCapture || !pTmpl.hasWeapons || pTmpl.cost > perCombatUnitCap)
                        continue;
                    if (!pTmpl.canMoveAndFire && m_input.friendlyIndirectCount <= 0)
                        continue;
                    const double eStrikeP = ei < pTmpl.enemyFirstStrikeVsMe.size()
                        ? pTmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                    const double cDmgP = ei < pTmpl.counterDamageWhenStruck.size()
                        ? pTmpl.counterDamageWhenStruck[ei] : 0.0;
                    const double exchangeLoss = enemyFirstStrikeNetThreat(pTmpl, fullEnemy, eStrikeP, cDmgP);
                    const double pDealtHp = eStrikeP > 0.0
                        ? std::min(UNIFIED_PROD_FULL_HP, eStrikeP / UNIFIED_PROD_HP_PERCENT_PER_STEP)
                        : 0.0;
                    const double pAtk = ei < pTmpl.baseDamageVsEnemy.size() ? pTmpl.baseDamageVsEnemy[ei] : 0.0;
                    const double pRet = ei < pTmpl.returnDamageFromEnemy.size() ? pTmpl.returnDamageFromEnemy[ei] : 0.0;
                    const double lostFirstStrikeSwing = pDealtHp > 0.0
                        ? (pDealtHp / UNIFIED_PROD_FULL_HP) * firstStrikeNetTrade(pTmpl, fullEnemy, pAtk, pRet)
                        : 0.0;
                    const MilliFunds t = static_cast<MilliFunds>(std::llround(exchangeLoss + lostFirstStrikeSwing));
                    protectedThreat = std::max(protectedThreat, t);
                }
            }
            const double eStrikeMe = ei < tmpl.enemyFirstStrikeVsMe.size() ? tmpl.enemyFirstStrikeVsMe[ei] : 0.0;
            const double scaledMe = eStrikeMe;
            const double dealtMe = std::min(UNIFIED_PROD_FULL_HP, scaledMe / UNIFIED_PROD_HP_PERCENT_PER_STEP);
            const MilliFunds screenBodyCost = static_cast<MilliFunds>(std::llround(
                (static_cast<double>(tmpl.cost) * dealtMe) / UNIFIED_PROD_FULL_HP));
            const double remFrac = static_cast<double>(horizon - arriveTurn) / static_cast<double>(horizon);
            const MilliFunds marginalBenefit = static_cast<MilliFunds>(std::llround(
                (static_cast<double>(protectedThreat) / static_cast<double>(screenDenom)) * remFrac));
            if (marginalBenefit > screenBodyCost)
                bestShieldSurplus = std::max(bestShieldSurplus, marginalBenefit - screenBodyCost);
        }
        return bestShieldSurplus;
    }

    MilliFunds UnifiedProductionModel::evaluateTransportGain(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                                                             std::int32_t friendlyCapperCount,
                                                             std::vector<std::int32_t> & claims) const
    {
        if (!m_fast || siteIdx < 0 || tmplIdx < 0 ||
            static_cast<std::size_t>(siteIdx) >= m_input.sites.size() ||
            static_cast<std::size_t>(tmplIdx) >= m_input.templates.size())
            return 0;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        if (!tmpl.isTransporter || tmpl.loadingPlace <= 0 || tmpl.movementPoints <= 0)
            return 0;
        const std::size_t keyIdx =
            static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
        if (keyIdx >= m_fast->transportBySiteTmpl.size())
            return 0;
        const auto & tsd = m_fast->transportBySiteTmpl[keyIdx];
        const std::int32_t H = std::max<std::int32_t>(1, m_ferryHorizon);
        if (spawnTurn >= H - 1)
            return 0;

        const auto ferryPropVal = [&](std::size_t pi, std::int32_t ownTurn) -> MilliFunds {
            if (pi >= m_input.properties.size() || ownTurn >= H)
                return 0;
            const auto & prop = m_input.properties[pi];
            if (prop.blocked)
                return 0;
            const MilliFunds mult = prop.owner == OwnerSign::Enemy ? 2 : 1;
            const MilliFunds rawIncome = prop.income * mult * static_cast<MilliFunds>(H - ownTurn);
            MilliFunds total = scalePaybackToRelevanceHorizon(rawIncome, H);
            if (prop.hqEliminationValue > 0)
                total += (prop.hqEliminationValue * static_cast<MilliFunds>(H - ownTurn)) / H;
            if (prop.offensiveBonus > 0 || prop.defensiveBonus > 0 || prop.powerChargeBonus > 0)
                total += combatBonusCaptureValue(prop.tile, ownTurn, H);
            total += siteCaptureProductionSurplus(prop.tile, ownTurn, H);
            return total;
        };

        // Same-landmass counterfactual: transports only earn speedup over live or newly spawned walking cappers.
        std::vector<std::int32_t> walkFloor(claims.size(), H);
        for (std::size_t pi = 0; pi < claims.size() && pi < m_input.properties.size(); ++pi)
        {
            walkFloor[pi] = claims[pi];
            if (pi < m_fast->liveCapperWalkFloor.size())
                walkFloor[pi] = std::min(walkFloor[pi], m_fast->liveCapperWalkFloor[pi]);
        }
        for (std::size_t si = 0; si < m_input.sites.size(); ++si)
        {
            const auto & ownS = m_input.sites[si];
            if (ownS.owner != OwnerSign::Ours)
                continue;
            for (const int cti : ownS.buildableTemplateIndices)
            {
                if (cti < 0 || cti >= static_cast<int>(m_input.templates.size()))
                    continue;
                const auto & cTmpl = m_input.templates[static_cast<std::size_t>(cti)];
                if (!cTmpl.canCapture || cTmpl.captureRate <= 0 || cTmpl.movementPoints <= 0)
                    continue;
                const std::int32_t capTurns = std::max<std::int32_t>(
                    1, (m_input.capturePointsToCapture + cTmpl.captureRate - 1) / cTmpl.captureRate);
                for (std::size_t pi = 0; pi < m_input.properties.size() && pi < walkFloor.size(); ++pi)
                {
                    const std::int32_t wt = travelTurnsSiteToProp(static_cast<int>(si), static_cast<int>(pi), cTmpl);
                    if (wt < UNIFIED_PROD_UNREACHABLE_TURNS)
                        walkFloor[pi] = std::min(walkFloor[pi], spawnTurn + 1 + std::max<std::int32_t>(0, wt - 1) + capTurns);
                }
            }
        }

        MilliFunds totalGain = 0;
        const std::int32_t boughtCappers = std::max<std::int32_t>(0, friendlyCapperCount - m_input.friendlyCapperCount);
        const std::int32_t livePlusBoughtCappers =
            (tsd.compatibleLiveCappers > 0 || tsd.hasOwnCapperFactory)
                ? (tsd.compatibleLiveCappers + boughtCappers)
                : friendlyCapperCount;
        const std::int32_t excessLiveCappers =
            std::max<std::int32_t>(0, livePlusBoughtCappers - tsd.liveCompatibleTransportSlots);
        // Only pair with one future factory capper on Wave 0 when no compatible live transport is already waiting unmanned.
        const bool useFutureFactoryCapper =
            spawnTurn == 0 && excessLiveCappers == 0 && tsd.hasOwnCapperFactory && tsd.liveCompatibleTransportCount == 0;
        const std::int32_t availCappers = excessLiveCappers + (useFutureFactoryCapper ? 1 : 0);
        if (!tsd.capperLegs.empty() && availCappers > 0)
        {
            const std::int32_t tripPassengers = std::min<std::int32_t>(tmpl.loadingPlace, availCappers);
            std::int32_t waveDelay = spawnTurn;
            for (int wave = 0; wave < 2; ++wave)
            {
                std::int32_t maxRoundTrip = 0;
                bool anyWaveGain = false;
                for (std::int32_t slot = 0; slot < tripPassengers; ++slot)
                {
                    int bestLegIdx = -1;
                    MilliFunds bestMarginal = 0;
                    std::int32_t bestOwnTurn = H;
                    for (std::size_t li = 0; li < tsd.capperLegs.size(); ++li)
                    {
                        const auto & leg = tsd.capperLegs[li];
                        const std::size_t pi = static_cast<std::size_t>(leg.propIdx);
                        if (pi >= m_input.properties.size() || pi >= claims.size())
                            continue;
                        const std::int32_t capTurns = std::max<std::int32_t>(
                            1, (m_input.capturePointsToCapture + leg.capperRate - 1) / leg.capperRate);
                        const std::int32_t ownTurn = waveDelay + leg.arriveTurns + capTurns;
                        const std::int32_t baseClaim = std::min(claims[pi], walkFloor[pi]);
                        if (ownTurn >= H || ownTurn >= baseClaim)
                            continue;
                        const MilliFunds marginal = std::max<MilliFunds>(
                            0, ferryPropVal(pi, ownTurn) - ferryPropVal(pi, baseClaim));
                        if (marginal > bestMarginal)
                        {
                            bestMarginal = marginal;
                            bestLegIdx = static_cast<int>(li);
                            bestOwnTurn = ownTurn;
                        }
                    }
                    if (bestLegIdx < 0 || bestMarginal <= 0)
                        break;
                    const auto & chosen = tsd.capperLegs[static_cast<std::size_t>(bestLegIdx)];
                    anyWaveGain = true;
                    totalGain += bestMarginal;
                    claims[static_cast<std::size_t>(chosen.propIdx)] = bestOwnTurn;
                    maxRoundTrip = std::max(maxRoundTrip, chosen.roundTripTurns);

                    std::int32_t curTurn = bestOwnTurn;
                    int curProp = chosen.propIdx;
                    if (chosen.capperGridId >= 0 && m_propToPropCost.contains(chosen.capperGridId))
                    {
                        const auto & p2p = m_propToPropCost.at(chosen.capperGridId);
                        const std::int32_t capTurns = std::max<std::int32_t>(
                            1, (m_input.capturePointsToCapture + chosen.capperRate - 1) / chosen.capperRate);
                        while (curTurn < H)
                        {
                            int nextP = -1;
                            MilliFunds nextMarginal = 0;
                            std::int32_t nextOwn = H;
                            for (std::size_t pi = 0; pi < m_input.properties.size() && pi < claims.size(); ++pi)
                            {
                                const std::int32_t c = p2p[static_cast<std::size_t>(curProp)][pi];
                                if (c >= std::numeric_limits<std::int32_t>::max()) continue;
                                const std::int32_t wt = c <= chosen.capperMove ? 0 : (c - 1) / chosen.capperMove;
                                const std::int32_t ownT = curTurn + wt + capTurns;
                                const std::int32_t baseClaim = std::min(claims[pi], walkFloor[pi]);
                                if (ownT >= H || ownT >= baseClaim) continue;
                                const MilliFunds m = std::max<MilliFunds>(
                                    0, ferryPropVal(pi, ownT) - ferryPropVal(pi, baseClaim));
                                if (m > nextMarginal)
                                {
                                    nextMarginal = m;
                                    nextP = static_cast<int>(pi);
                                    nextOwn = ownT;
                                }
                            }
                            if (nextP < 0 || nextMarginal <= 0)
                                break;
                            totalGain += nextMarginal;
                            claims[static_cast<std::size_t>(nextP)] = nextOwn;
                            curTurn = nextOwn;
                            curProp = nextP;
                        }
                    }
                }
                if (!anyWaveGain || maxRoundTrip <= 0)
                    break;
                waveDelay += maxRoundTrip;
                if (waveDelay >= H - 2)
                    break;
            }
        }

        if (tsd.combatFerryGain > 0 && spawnTurn < m_input.horizonTurns)
        {
            const MilliFunds scaledCombat =
                (tsd.combatFerryGain * static_cast<MilliFunds>(m_input.horizonTurns - spawnTurn)) /
                std::max<std::int32_t>(1, m_input.horizonTurns);
            totalGain += scaledCombat;
        }

        if (totalGain > 0)
        {
            MilliFunds maxInterceptLoss = 0;
            const TilePoint siteTile = m_input.sites[static_cast<std::size_t>(siteIdx)].tile;
            for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
            {
                const auto & enemy = m_input.enemies[ei];
                if (enemy.hp <= 0.0 || enemy.isProjected || enemy.replacementCost <= 0)
                    continue;
                const double strike = ei < tmpl.enemyFirstStrikeVsMe.size() ? tmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                if (strike <= 0.0) continue;
                const std::int32_t eTurns = enemyAttackTurnsToTile(ei, siteTile);
                if (eTurns > 2) continue;
                const double hitHp = std::min(
                    UNIFIED_PROD_FULL_HP,
                    (strike * (enemy.hp / UNIFIED_PROD_FULL_HP)) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                const MilliFunds loss = static_cast<MilliFunds>(std::llround(
                    (static_cast<double>(tmpl.cost) * hitHp) / UNIFIED_PROD_FULL_HP));
                maxInterceptLoss = std::max(maxInterceptLoss, loss);
            }
            totalGain = std::max<MilliFunds>(0, totalGain - maxInterceptLoss);
        }
        return totalGain;
    }

    double UnifiedProductionModel::enemyRemainingShare(const ProductionEnemyUnit & enemy, double cov)
    {
        (void)enemy;
        // Integral of 1/(1+c)^2 over [0, inf) equals 1, conserving combat capital continuously across all domains.
        const double denom = 1.0 + std::max(0.0, cov);
        return 1.0 / (denom * denom);
    }

    MilliFunds UnifiedProductionModel::scheduledIncomeForWave(
        std::int32_t wave, std::span<const std::int32_t> claims) const
    {
        MilliFunds inc = m_input.nextTurnIncome;
        for (std::size_t p = 0; p < m_input.properties.size() && p < claims.size(); ++p)
        {
            const auto & prop = m_input.properties[p];
            if (prop.income > 0 && claims[p] > 0 && claims[p] <= wave)
                inc += prop.income;
        }
        return inc;
    }

    bool UnifiedProductionModel::templateAntiAirCapable(int tmplIdx) const
    {
        if (tmplIdx < 0 || tmplIdx >= static_cast<int>(m_input.templates.size()))
            return false;
        if (m_fast && static_cast<std::size_t>(tmplIdx) < m_fast->tmplAntiAirCapable.size())
            return m_fast->tmplAntiAirCapable[static_cast<std::size_t>(tmplIdx)] != 0;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        if (!tmpl.hasWeapons || tmpl.cost <= 0)
            return false;
        for (std::size_t j = 0; j < m_input.templates.size() && j < tmpl.baseDamageVsTemplate.size(); ++j)
        {
            if (m_input.templates[j].bypassesGroundDefense && tmpl.baseDamageVsTemplate[j] > 0.0)
                return true;
        }
        for (std::size_t ei = 0; ei < m_input.enemies.size() && ei < tmpl.baseDamageVsEnemy.size(); ++ei)
        {
            if (m_input.enemies[ei].bypassesGroundScreen && tmpl.baseDamageVsEnemy[ei] > 0.0)
                return true;
        }
        return false;
    }

    bool UnifiedProductionModel::templateAntiSubCapable(int tmplIdx) const
    {
        if (m_fast && static_cast<std::size_t>(tmplIdx) < m_fast->tmplAntiSubCapable.size())
            return m_fast->tmplAntiSubCapable[static_cast<std::size_t>(tmplIdx)] != 0;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        if (!tmpl.hasWeapons || !tmpl.canMoveAndFire || tmpl.cost <= 0 ||
            (tmpl.unitType & GameEnums::UnitType_Naval) == 0)
            return false;
        for (std::size_t j = 0; j < m_input.templates.size() && j < tmpl.baseDamageVsTemplate.size(); ++j)
        {
            if (m_input.templates[j].isStealthCapable &&
                (m_input.templates[j].unitType & GameEnums::UnitType_Naval) != 0 &&
                tmpl.baseDamageVsTemplate[j] > 0.0)
                return true;
        }
        for (std::size_t ei = 0; ei < m_input.enemies.size() && ei < tmpl.baseDamageVsEnemy.size(); ++ei)
        {
            if (m_input.enemies[ei].isStealthCapable &&
                (m_input.enemies[ei].unitType & GameEnums::UnitType_Naval) != 0 &&
                tmpl.baseDamageVsEnemy[ei] > 0.0)
                return true;
        }
        return false;
    }

    [[gnu::noinline]] UnifiedProductionModel::CombatEvalResult UnifiedProductionModel::evaluateCombatGain(
    int siteIdx, int tmplIdx, std::int32_t spawnTurn, std::span<const double> coverage,
    MilliFunds friendlyDirectCapital, std::int32_t friendlyDirectVehicles,
    std::int32_t friendlyCombatCount, std::int32_t friendlyScreenBodies,
    std::int32_t friendlyIndirectCount, MilliFunds friendlyAntiAirCapital,
    std::span<const std::int32_t> threatStopTurns,
    const NavalState * navalState) const
    {
        (void)friendlyScreenBodies;
        (void)friendlyCombatCount;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        if (!tmpl.hasWeapons || tmpl.movementPoints <= 0 || m_input.enemies.empty())
            return {0, UNIFIED_PROD_UNREACHABLE_TURNS, {}};
        const std::int32_t fallbackMoveTurns =
            m_combatMoveTurns[static_cast<std::size_t>(siteIdx)][static_cast<std::size_t>(tmplIdx)];
        if (fallbackMoveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
            return {0, UNIFIED_PROD_UNREACHABLE_TURNS, {}};

        const NavalState effNaval = navalState != nullptr ? *navalState : initialNavalState();
        const bool isNavalTmpl = (tmpl.unitType & GameEnums::UnitType_Naval) != 0;
        const std::int32_t horizon = m_input.horizonTurns;
        const std::int32_t enemyCount = static_cast<std::int32_t>(m_input.enemies.size());
        const MilliFunds domainDirectCapital = isNavalTmpl ? effNaval.directCapital : friendlyDirectCapital;
        const std::int32_t domainDirectVehicles = isNavalTmpl ? effNaval.directCount : friendlyDirectVehicles;
        const std::int32_t domainIndirectCount = isNavalTmpl ? effNaval.indirectCount : friendlyIndirectCount;
        const std::int32_t domainLiveEnemyCount = isNavalTmpl ? m_liveNavalEnemyCount : m_liveGroundEnemyCount;
        const std::int32_t domainFrontSlots = isNavalTmpl ? 0 : m_totalFrontDirectSlots;
        MilliFunds liveDirectEnemyCap = isNavalTmpl
            ? (m_fast ? m_fast->liveNavalDirectEnemyCap : m_input.enemyNavalDirectCapital)
            : (m_fast ? m_fast->liveDirectEnemyCap : m_input.enemyDirectCapital);
        if (!m_fast && liveDirectEnemyCap <= 0)
        {
            for (const auto & enemy : m_input.enemies)
            {
                const bool enemyNaval = (enemy.unitType & GameEnums::UnitType_Naval) != 0;
                if (enemy.hp > 0.0 && enemy.canMoveAndFire && !enemy.bypassesGroundScreen &&
                    enemyNaval == isNavalTmpl && !enemy.canCapture && !enemy.isProjected)
                {
                    liveDirectEnemyCap += static_cast<MilliFunds>(std::llround(
                        static_cast<double>(enemy.replacementCost) * (enemy.hp / UNIFIED_PROD_FULL_HP)));
                }
            }
        }
        const std::int32_t totalScreenBodies = isNavalTmpl
            ? effNaval.directCount
            : (friendlyDirectVehicles + friendlyScreenBodies);
        std::int32_t directEnemyCount = 0;
        MilliFunds simulEnemyDirectCap = 0;
        const auto * sortedDomainCaps = m_fast
            ? (isNavalTmpl ? &m_fast->sortedNavalDirectEnemyCaps : &m_fast->sortedDirectEnemyCaps)
            : nullptr;
        if (sortedDomainCaps != nullptr && !sortedDomainCaps->empty())
        {
            directEnemyCount = static_cast<std::int32_t>(sortedDomainCaps->size());
            const std::int32_t capCount = domainFrontSlots > 0
                ? std::min(domainFrontSlots, directEnemyCount)
                : directEnemyCount;
            for (std::int32_t k = 0; k < capCount; ++k)
                simulEnemyDirectCap += (*sortedDomainCaps)[static_cast<std::size_t>(k)];
        }
        else if (!m_fast)
        {
            std::vector<MilliFunds> caps;
            for (const auto & enemy : m_input.enemies)
            {
                const bool enemyNaval = (enemy.unitType & GameEnums::UnitType_Naval) != 0;
                if (enemy.hp > 0.0 && enemy.canMoveAndFire && !enemy.bypassesGroundScreen &&
                    enemyNaval == isNavalTmpl && !enemy.canCapture && !enemy.isProjected)
                {
                    caps.push_back(static_cast<MilliFunds>(std::llround(
                        static_cast<double>(enemy.replacementCost) * (enemy.hp / UNIFIED_PROD_FULL_HP))));
                }
            }
            if (!caps.empty())
            {
                std::ranges::sort(caps, std::greater<>{});
                directEnemyCount = static_cast<std::int32_t>(caps.size());
                const std::int32_t capCount = domainFrontSlots > 0
                    ? std::min(domainFrontSlots, directEnemyCount)
                    : directEnemyCount;
                for (std::int32_t k = 0; k < capCount; ++k)
                    simulEnemyDirectCap += caps[static_cast<std::size_t>(k)];
            }
            else if (liveDirectEnemyCap > 0)
            {
                directEnemyCount = std::max<std::int32_t>(
                    1, isNavalTmpl ? m_input.enemyNavalDirectCount : m_input.enemyDirectCount);
                simulEnemyDirectCap = liveDirectEnemyCap;
            }
        }
        else if (liveDirectEnemyCap > 0)
        {
            directEnemyCount = std::max<std::int32_t>(
                1, isNavalTmpl ? m_input.enemyNavalDirectCount : m_input.enemyDirectCount);
            simulEnemyDirectCap = liveDirectEnemyCap;
        }
        const std::int32_t simulAttackers = domainFrontSlots > 0
            ? std::min(domainFrontSlots, directEnemyCount)
            : directEnemyCount;
        const std::int32_t nextInd = domainIndirectCount + 1;
        const std::int32_t reqDirectVehicles = domainFrontSlots > 0
            ? std::min(domainFrontSlots, nextInd)
            : nextInd;
        const std::int32_t reqScreenBodies = domainFrontSlots > 0
            ? std::min(domainFrontSlots, 2 * nextInd)
            : (isNavalTmpl ? nextInd : 2 * nextInd);
        const std::size_t siteTmplEnemyBase =
            (static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx)) *
            m_input.enemies.size();
        // Screen holds E0 when domain frontage is plugged and direct capital matches simultaneous E0 attackers or sacrificial screens absorb E0.
        const bool screenGeometryIntact =
            domainDirectVehicles >= reqDirectVehicles &&
            totalScreenBodies >= reqScreenBodies &&
            domainDirectCapital >= tmpl.cost * static_cast<MilliFunds>(nextInd);
        const std::int32_t reqWallBodies = domainFrontSlots > 0
            ? domainFrontSlots : reqScreenBodies;
        const bool hasDirectParity =
            domainDirectCapital >= static_cast<MilliFunds>(nextInd) * simulEnemyDirectCap;
        const bool hasBodyDepth = (totalScreenBodies - simulAttackers >= reqWallBodies);
        const bool indirectProtectedByScreen = !tmpl.canMoveAndFire && tmpl.maxRange > 1 &&
            screenGeometryIntact && (hasDirectParity || hasBodyDepth);
        MilliFunds minScreenUnitCost = isNavalTmpl
            ? ((m_fast && m_fast->minNavalScreenCost > 0) ? m_fast->minNavalScreenCost : 0)
            : ((m_fast && m_fast->minGroundScreenCost > 0) ? m_fast->minGroundScreenCost : 0);
        if (minScreenUnitCost <= 0)
        {
            for (const auto & t : m_input.templates)
            {
                const bool tNaval = (t.unitType & GameEnums::UnitType_Naval) != 0;
                if (t.cost > 0 && !t.bypassesGroundDefense && tNaval == isNavalTmpl &&
                    (!isNavalTmpl || t.canMoveAndFire) &&
                    (minScreenUnitCost == 0 || t.cost < minScreenUnitCost))
                {
                    minScreenUnitCost = t.cost;
                }
            }
            if (minScreenUnitCost <= 0)
                minScreenUnitCost = tmpl.cost;
        }
        CombatCacheKey combatKey;
        if (m_fast)
        {
            const bool isIndirect = !tmpl.canMoveAndFire && tmpl.maxRange > 1;
            const bool isGroundDirect = tmpl.canMoveAndFire && tmpl.minRange == 1 && !tmpl.bypassesGroundDefense && !isNavalTmpl;
            combatKey.siteIdx = siteIdx;
            combatKey.tmplIdx = tmplIdx;
            combatKey.spawnTurn = spawnTurn;
            combatKey.indirectScreened = indirectProtectedByScreen;
            combatKey.effSacrificialBodies = (indirectProtectedByScreen && !hasDirectParity) ? totalScreenBodies : 0;
            combatKey.effDirectVehicles =
                (isGroundDirect && friendlyDirectVehicles > m_totalFrontDirectSlots) ? friendlyDirectVehicles : 0;
            combatKey.effIndirectCap = (isIndirect && !tmpl.bypassesGroundDefense)
                ? std::max<std::int32_t>(1, std::min(isNavalTmpl ? totalScreenBodies : totalScreenBodies / 2, domainLiveEnemyCount))
                : 0;
            combatKey.effIndirectCount = isIndirect ? domainIndirectCount : 0;
            combatKey.effAntiAirCap =
                (m_input.enemyAirCapital > 0 && !tmpl.bypassesGroundDefense) ? friendlyAntiAirCapital : 0;
            combatKey.effAntiSubCap =
                (m_input.enemySubCapital > 0 && isNavalTmpl) ? effNaval.antiSubCapital : 0;
            combatKey.coverageBits.resize(coverage.size());
            for (std::size_t i = 0; i < coverage.size(); ++i)
                combatKey.coverageBits[i] = std::bit_cast<std::uint64_t>(coverage[i]);
            combatKey.threatStopTurns.assign(threatStopTurns.begin(), threatStopTurns.end());
            if (const auto it = m_fast->combatCache.find(combatKey); it != m_fast->combatCache.end())
                return it->second;
        }
        std::vector<std::uint8_t> engaged(static_cast<std::size_t>(enemyCount), 0);
        std::vector<ClaimedEnemyCoverage> claimedCoverage;

        std::int32_t curTurn = spawnTurn + 1;
        TilePoint curTile = m_input.sites[static_cast<std::size_t>(siteIdx)].tile;
        double curHp = UNIFIED_PROD_FULL_HP;
        std::int32_t remAmmo = tmpl.maxAmmo > 0 ? tmpl.maxAmmo : horizon;
        std::int32_t remScreenBodies = totalScreenBodies;
        bool firstTarget = true;
        std::int32_t targetsEngaged = 0;
        std::int32_t firstFireTurn = UNIFIED_PROD_UNREACHABLE_TURNS;
        TilePoint firstEngageSq = INVALID_TILE;
        double totalOffense = 0.0;

        const bool hasLiveAirEnemy = m_fast
            ? m_fast->hasLiveAirEnemy
            : std::ranges::any_of(m_input.enemies, [](const ProductionEnemyUnit & e) {
                  return e.hp > 0.0 && !e.isProjected && e.bypassesGroundScreen && e.replacementCost > 0;
              });
        while (curTurn < horizon && curHp > 0.0 && remAmmo > 0)
        {
            int bestEi = -1;
            double bestRate = 0.0;
            double bestGain = 0.0;
            double bestAfterHp = curHp;
            std::int32_t bestAfterScreenBodies = remScreenBodies;
            double bestClaimedFrac = 0.0;
            std::int32_t bestEndTurn = horizon;
            std::int32_t bestFireTurn = UNIFIED_PROD_UNREACHABLE_TURNS;
            std::int32_t bestAmmoSpent = 0;
            TilePoint bestEngageSq = INVALID_TILE;
            bool bestOpenFieldMobile = false;

            for (int ei = 0; ei < enemyCount; ++ei)
            {
                if (engaged[static_cast<std::size_t>(ei)] != 0)
                    continue;
                const auto & enemy = m_input.enemies[static_cast<std::size_t>(ei)];
                if (enemy.hp <= 0.0 || enemy.replacementCost <= 0 || enemy.tile == INVALID_TILE)
                    continue;
                const double cov = static_cast<std::size_t>(ei) < coverage.size()
                    ? coverage[static_cast<std::size_t>(ei)] : 0.0;
                const double remaining = enemyRemainingShare(enemy, cov);
                const double uncovered = std::max(0.0, 1.0 - std::max(0.0, cov));
                const bool speculativeUnbuiltAir =
                    enemy.isProjected && enemy.bypassesGroundScreen && !hasLiveAirEnemy;
                if (remaining <= 0.0)
                    continue;
                const double baseDmg = static_cast<std::size_t>(ei) < tmpl.baseDamageVsEnemy.size()
                    ? tmpl.baseDamageVsEnemy[static_cast<std::size_t>(ei)] : -1.0;
                if (baseDmg <= 0.0)
                    continue;
                const std::int32_t moveTurns = firstTarget
                    ? ((m_fast && siteTmplEnemyBase + static_cast<std::size_t>(ei) < m_fast->siteToEnemyMoveTurns.size())
                           ? m_fast->siteToEnemyMoveTurns[siteTmplEnemyBase + static_cast<std::size_t>(ei)]
                           : moveTurnsSiteToEnemy(siteIdx, tmpl, static_cast<std::size_t>(ei)))
                    : moveTurnsTileToEnemy(curTile, tmpl, static_cast<std::size_t>(ei));
                if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    continue;
                // Strictly faster mobile enemies across another flank (moveTurns > 1) that lose the 1v1 front-shift away instead of queuing as Target 2+.
                if (!firstTarget && moveTurns > 1 && enemy.canMoveAndFire && enemy.movementPoints > tmpl.movementPoints &&
                    enemy.directAttackSlots > 1 && !enemy.canCapture)
                {
                    const double retCheck = static_cast<std::size_t>(ei) < tmpl.returnDamageFromEnemy.size()
                        ? tmpl.returnDamageFromEnemy[static_cast<std::size_t>(ei)] : 0.0;
                    const double eStrikeCheck = static_cast<std::size_t>(ei) < tmpl.enemyFirstStrikeVsMe.size()
                        ? tmpl.enemyFirstStrikeVsMe[static_cast<std::size_t>(ei)] : 0.0;
                    const double cCheck = static_cast<std::size_t>(ei) < tmpl.counterDamageWhenStruck.size()
                        ? tmpl.counterDamageWhenStruck[static_cast<std::size_t>(ei)] : 0.0;
                    if (firstStrikeNetTrade(tmpl, enemy, baseDmg, retCheck, tmpl.minRange) >
                        enemyFirstStrikeNetThreat(tmpl, enemy, eStrikeCheck, cCheck, enemy.minRange))
                    {
                        continue;
                    }
                }
                // Indirects cannot move and fire on the same turn; narrow chokepoints delay extra melee congestion.
                const std::int32_t setupTurn = (!tmpl.canMoveAndFire && (moveTurns > 0 || !firstTarget)) ? 1 : 0;
                const std::int32_t frontSlots = std::max<std::int32_t>(enemy.directAttackSlots, m_totalFrontDirectSlots);
                const bool congestedDirectChoke = tmpl.canMoveAndFire && tmpl.minRange == 1 &&
                    !tmpl.bypassesGroundDefense && !isNavalTmpl && !enemy.bypassesGroundScreen &&
                    frontSlots > 0 && friendlyDirectVehicles > frontSlots;
                const std::int32_t indirectTargetCap = std::max<std::int32_t>(
                    1, std::min(isNavalTmpl ? totalScreenBodies : totalScreenBodies / 2, domainLiveEnemyCount));
                const bool congestedIndirect = !tmpl.canMoveAndFire && tmpl.maxRange > 1 &&
                    !tmpl.bypassesGroundDefense && domainIndirectCount >= indirectTargetCap;
                const std::int32_t chokeQueueTurns = congestedDirectChoke
                    ? std::min<std::int32_t>(
                          2, (friendlyDirectVehicles - frontSlots) / std::max<std::int32_t>(1, frontSlots))
                    : (congestedIndirect
                           ? std::min<std::int32_t>(
                                 2, (domainIndirectCount - indirectTargetCap + 1) / indirectTargetCap)
                           : 0);
                const std::int32_t earliestEngage = enemy.spawnDelayTurns + 1;
                const std::int32_t fireTurn =
                    std::max(curTurn + moveTurns + setupTurn + chokeQueueTurns, earliestEngage + setupTurn);
                if (fireTurn >= horizon)
                    continue;

                const TilePoint bestSq = (firstTarget && m_fast &&
                                          siteTmplEnemyBase + static_cast<std::size_t>(ei) < m_fast->siteToEnemyBestSq.size())
                    ? m_fast->siteToEnemyBestSq[siteTmplEnemyBase + static_cast<std::size_t>(ei)]
                    : bestFiringSquareToEnemy(
                          siteIdx, firstTarget, curTile, tmpl, static_cast<std::size_t>(ei));
                const TilePoint approachFrom = firstTarget
                    ? m_input.sites[static_cast<std::size_t>(siteIdx)].tile
                    : curTile;
                const double retDmg = static_cast<std::size_t>(ei) < tmpl.returnDamageFromEnemy.size()
                    ? tmpl.returnDamageFromEnemy[static_cast<std::size_t>(ei)] : 0.0;
                double simHp = curHp;
                double simEnemyHp = enemy.hp * remaining;
                std::int32_t simTurn = fireTurn;
                std::int32_t simAmmo = remAmmo;
                std::int32_t simScreenBodies = remScreenBodies;
                double targetGain = 0.0;
                const bool openFieldMobile = !tmpl.canMoveAndFire && enemy.movementPoints > 0 &&
                    enemy.directAttackSlots > 1;
                const bool fasterFleeingEnemy = enemy.movementPoints > tmpl.movementPoints &&
                    enemy.directAttackSlots > 1 && retDmg <= 0.0;
                const auto & threatFromTurn = m_enemyThreatFromTurn[static_cast<std::size_t>(ei)];
                const std::int32_t prevStopTurn =
                    static_cast<std::size_t>(ei) < threatStopTurns.size()
                    ? threatStopTurns[static_cast<std::size_t>(ei)] : horizon;
                // Mirror claimedTurns for enemy threats: earlier stoppers earn the marginal delta without double-counting.
                const auto marginalThreatStream = [&](std::int32_t turn) -> double {
                    const double baseStream =
                        (turn > 0 && static_cast<std::size_t>(turn) < threatFromTurn.size())
                        ? static_cast<double>(threatFromTurn[static_cast<std::size_t>(turn)]) : 0.0;
                    const double prevStream =
                        (prevStopTurn > 0 && static_cast<std::size_t>(prevStopTurn) < threatFromTurn.size())
                        ? static_cast<double>(threatFromTurn[static_cast<std::size_t>(prevStopTurn)]) : 0.0;
                    return baseStream * uncovered + std::max(0.0, baseStream - prevStream) * (1.0 - uncovered);
                };
                static constexpr double MIN_THREAT_HP_NORM = 1e-9;
                const double threatHpNorm = std::max(MIN_THREAT_HP_NORM, remaining * UNIFIED_PROD_FULL_HP);
                // Unscreened indirects spending a setup turn absorb first strike before firing; sacrificial screens absorb E0 attackers at body cost.
                if (setupTurn > 0 && bestSq != INVALID_TILE)
                {
                    bool setupScreened = indirectProtectedByScreen;
                    if (indirectProtectedByScreen && !hasDirectParity && simulAttackers > 0)
                    {
                        if (simScreenBodies - simulAttackers >= reqScreenBodies)
                        {
                            targetGain -= static_cast<double>(simulAttackers) * static_cast<double>(minScreenUnitCost);
                            simScreenBodies -= simulAttackers;
                        }
                        else
                        {
                            setupScreened = false;
                        }
                    }
                    double bestAmbushLoss = 0.0;
                    double bestAmbushHpLoss = 0.0;
                    for (int ej = 0; ej < enemyCount; ++ej)
                    {
                        const auto & amb = m_input.enemies[static_cast<std::size_t>(ej)];
                        if (setupScreened && !amb.bypassesGroundScreen && amb.maxRange <= 1)
                            continue;
                        const double ambCov = static_cast<std::size_t>(ej) < coverage.size()
                            ? coverage[static_cast<std::size_t>(ej)] : 0.0;
                        const double ambRem = std::max(0.0, 1.0 - std::max(0.0, ambCov));
                        if (!amb.canMoveAndFire || ambRem <= 0.0 || amb.hp <= 0.0)
                            continue;
                        if (enemyAttackTurnsToTile(static_cast<std::size_t>(ej), bestSq) > fireTurn - spawnTurn)
                            continue;
                        const double ambStrike = static_cast<std::size_t>(ej) < tmpl.enemyFirstStrikeVsMe.size()
                            ? tmpl.enemyFirstStrikeVsMe[static_cast<std::size_t>(ej)] : 0.0;
                        if (ambStrike <= 0.0)
                            continue;
                        const double ambHp = amb.hp * ambRem;
                        const double dealtToUs = std::min(
                            simHp, (ambStrike * (ambHp / UNIFIED_PROD_FULL_HP)) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        const double loss = (static_cast<double>(tmpl.cost) * dealtToUs) / UNIFIED_PROD_FULL_HP;
                        if (loss > bestAmbushLoss)
                        {
                            bestAmbushLoss = loss;
                            bestAmbushHpLoss = dealtToUs;
                        }
                    }
                    simHp = std::max(0.0, simHp - bestAmbushHpLoss);
                    targetGain -= bestAmbushLoss;
                }
                else if (tmpl.canMoveAndFire && moveTurns > 1 && !enemy.canMoveAndFire && enemy.maxRange >= 2)
                {
                    const double eStrike = static_cast<std::size_t>(ei) < tmpl.enemyFirstStrikeVsMe.size()
                        ? tmpl.enemyFirstStrikeVsMe[static_cast<std::size_t>(ei)] : 0.0;
                    if (eStrike > 0.0 && simEnemyHp > 0.0)
                    {
                        const std::int32_t moveStep = std::max<std::int32_t>(1, tmpl.movementPoints);
                        const std::int32_t ringSpan = std::max<std::int32_t>(1, enemy.maxRange - enemy.minRange + 1);
                        std::int32_t forcedShots = ringSpan / moveStep;
                        if (approachFrom != INVALID_TILE)
                        {
                            const std::int32_t aDist = manhattanDistance(enemy.tile, approachFrom);
                            if (aDist >= enemy.minRange && aDist <= enemy.maxRange)
                                forcedShots = std::max<std::int32_t>(1, forcedShots);
                        }
                        forcedShots = std::min(moveTurns - 1, forcedShots);
                        for (std::int32_t s = 0; s < forcedShots && simHp > 0.0; ++s)
                        {
                            const double dealtToUs = std::min(
                                simHp,
                                (eStrike * (simEnemyHp / UNIFIED_PROD_FULL_HP)) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                            simHp = std::max(0.0, simHp - dealtToUs);
                            targetGain -= (static_cast<double>(tmpl.cost) * dealtToUs) / UNIFIED_PROD_FULL_HP;
                        }
                    }
                }
                else if (tmpl.canMoveAndFire && moveTurns > 1 && enemy.directAttackSlots > 1 &&
                         enemy.canMoveAndFire &&
                         enemyAttackTurnsToTile(static_cast<std::size_t>(ei), approachFrom) < moveTurns)
                {
                    const double eStrike = static_cast<std::size_t>(ei) < tmpl.enemyFirstStrikeVsMe.size()
                        ? tmpl.enemyFirstStrikeVsMe[static_cast<std::size_t>(ei)] : 0.0;
                    if (eStrike > 0.0 && simEnemyHp > 0.0)
                    {
                        const double dealtToUs = std::min(
                            simHp, (eStrike * (simEnemyHp / UNIFIED_PROD_FULL_HP)) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        const double afterUs = std::max(0.0, simHp - dealtToUs);
                        const double usLoss = (static_cast<double>(tmpl.cost) * dealtToUs) / UNIFIED_PROD_FULL_HP;
                        double cHp = 0.0;
                        double cCapGain = 0.0;
                        double cDenial = 0.0;
                        if (tmpl.minRange <= 1 && enemy.minRange <= 1 && afterUs > 0.0)
                        {
                            const double cPct = static_cast<std::size_t>(ei) < tmpl.counterDamageWhenStruck.size()
                                ? tmpl.counterDamageWhenStruck[static_cast<std::size_t>(ei)] : 0.0;
                            cHp = cPct > 0.0
                                ? std::min(simEnemyHp,
                                           (cPct * (afterUs / UNIFIED_PROD_FULL_HP) *
                                            defenderTerrainFactor(enemy, simEnemyHp)) /
                                               UNIFIED_PROD_HP_PERCENT_PER_STEP)
                                : 0.0;
                            cCapGain = speculativeUnbuiltAir
                                ? 0.0
                                : (static_cast<double>(enemy.replacementCost) * cHp) / UNIFIED_PROD_FULL_HP;
                            cDenial = marginalThreatStream(simTurn) * (cHp / threatHpNorm);
                        }
                        simHp = afterUs;
                        simEnemyHp = std::max(0.0, simEnemyHp - cHp);
                        targetGain += (cCapGain + cDenial - usLoss);
                    }
                }
                // Covering hard-counter strips HP before chaining; capital loss is already deducted once in maxCounterRisk.
                auto applyCoveringHardCounter = [&](double & hp) {
                    if (hp <= 0.0 || bestSq == INVALID_TILE)
                        return;
                    double worstHardHit = 0.0;
                    for (int ej = 0; ej < enemyCount; ++ej)
                    {
                        if (ej == ei || engaged[static_cast<std::size_t>(ej)] != 0)
                            continue;
                        const auto & rep = m_input.enemies[static_cast<std::size_t>(ej)];
                        if (rep.hp <= 0.0 || rep.replacementCost <= 0 || rep.tile == INVALID_TILE)
                            continue;
                        const int repDist = manhattanDistance(rep.tile, bestSq);
                        const bool parkedInRange = !rep.canMoveAndFire &&
                            repDist >= rep.minRange && repDist <= rep.maxRange;
                        if (!rep.canMoveAndFire && !parkedInRange)
                            continue;
                        if (indirectProtectedByScreen && !rep.bypassesGroundScreen && rep.maxRange <= 1)
                            continue;
                        if (!parkedInRange && enemyAttackTurnsToTile(static_cast<std::size_t>(ej), bestSq) > 1)
                            continue;
                        if (!parkedInRange)
                        {
                            const double myD = static_cast<std::size_t>(ej) < tmpl.baseDamageVsEnemy.size()
                                ? tmpl.baseDamageVsEnemy[static_cast<std::size_t>(ej)] : -1.0;
                            const double retD = static_cast<std::size_t>(ej) < tmpl.returnDamageFromEnemy.size()
                                ? tmpl.returnDamageFromEnemy[static_cast<std::size_t>(ej)] : 0.0;
                            if (firstStrikeNetTrade(tmpl, rep, myD, retD, tmpl.minRange) > 0.0)
                                continue;
                        }
                        const double repStrike = static_cast<std::size_t>(ej) < tmpl.enemyFirstStrikeVsMe.size()
                            ? tmpl.enemyFirstStrikeVsMe[static_cast<std::size_t>(ej)] : 0.0;
                        if (repStrike <= 0.0)
                            continue;
                        const double hitHp = std::min(
                            hp, (repStrike * (rep.hp / UNIFIED_PROD_FULL_HP)) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        if (hitHp > worstHardHit)
                            worstHardHit = hitHp;
                    }
                    if (worstHardHit > 0.0)
                        hp = std::max(0.0, hp - worstHardHit);
                };
                bool coverCounterApplied = false;
                // Track lowest enemy HP reached so between-turn property repair cannot create phantom farming value.
                double minEnemyHpReached = simEnemyHp;
                double remainingCapHp = simEnemyHp;
                while (simTurn < horizon && simHp > 0.0 && simEnemyHp > 0.0 && simAmmo > 0)
                {
                    if ((openFieldMobile || fasterFleeingEnemy) && simTurn > fireTurn)
                        break;
                    const double scaledDmg =
                        baseDmg * (simHp / UNIFIED_PROD_FULL_HP) * defenderTerrainFactor(enemy, simEnemyHp);
                    const double dealtHp = std::min(simEnemyHp, scaledDmg / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                    if (dealtHp <= 0.0)
                        break;
                    const double afterEnemyHp = std::max(0.0, simEnemyHp - dealtHp);
                    const double netProgressHp = std::max(0.0, minEnemyHpReached - afterEnemyHp);
                    minEnemyHpReached = std::min(minEnemyHpReached, afterEnemyHp);
                    const double creditedCapHp = std::min(remainingCapHp, dealtHp);
                    remainingCapHp = std::max(0.0, remainingCapHp - creditedCapHp);
                    // Unbuilt speculative air when zero live air is committed yields deterrence only, never phantom dE book kills.
                    const double enemyCapLoss = speculativeUnbuiltAir
                        ? 0.0
                        : (static_cast<double>(enemy.replacementCost) * creditedCapHp) / UNIFIED_PROD_FULL_HP;
                    const double denialSaved = marginalThreatStream(simTurn) * (netProgressHp / threatHpNorm);
                    double ourCounterLoss = 0.0;
                    double retHp = 0.0;
                    const bool needsFollowupEnemyTurn = afterEnemyHp > 0.0 && (!openFieldMobile || simTurn == fireTurn);
                    const bool screenIntactNow = indirectProtectedByScreen &&
                        (hasDirectParity || simScreenBodies - simulAttackers >= reqScreenBodies);
                    if (indirectProtectedByScreen && !hasDirectParity && needsFollowupEnemyTurn &&
                        !openFieldMobile && screenIntactNow &&
                        !enemy.bypassesGroundScreen && enemy.maxRange <= 1 && simulAttackers > 0)
                    {
                        ourCounterLoss += static_cast<double>(simulAttackers) * static_cast<double>(minScreenUnitCost);
                        simScreenBodies -= simulAttackers;
                    }
                    if (tmpl.canMoveAndFire && afterEnemyHp > 0.0 && retDmg > 0.0)
                    {
                        const double scaledRet = retDmg * (afterEnemyHp / UNIFIED_PROD_FULL_HP);
                        retHp = std::min(simHp, scaledRet / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        ourCounterLoss = (static_cast<double>(tmpl.cost) * retHp) / UNIFIED_PROD_FULL_HP;
                    }
                    else if (!tmpl.canMoveAndFire && afterEnemyHp > 0.0 && enemy.canMoveAndFire &&
                             !(screenIntactNow && !enemy.bypassesGroundScreen && enemy.maxRange <= 1) &&
                             bestSq != INVALID_TILE &&
                             (enemyAttackTurnsToTile(static_cast<std::size_t>(ei), bestSq) - enemy.spawnDelayTurns) <= 1)
                    {
                        const double eStrike = static_cast<std::size_t>(ei) < tmpl.enemyFirstStrikeVsMe.size()
                            ? tmpl.enemyFirstStrikeVsMe[static_cast<std::size_t>(ei)] : 0.0;
                        if (eStrike > 0.0)
                        {
                            const double scaledStrike = eStrike * (afterEnemyHp / UNIFIED_PROD_FULL_HP);
                            retHp = std::min(simHp, scaledStrike / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                            ourCounterLoss += (static_cast<double>(tmpl.cost) * retHp) / UNIFIED_PROD_FULL_HP;
                        }
                    }
                    const double stepNet = enemyCapLoss + denialSaved - ourCounterLoss;
                    if (stepNet <= 0.0 && (setupTurn == 0 || simTurn > fireTurn))
                        break;
                    targetGain += stepNet;
                    simEnemyHp = afterEnemyHp;
                    simHp = std::max(0.0, simHp - retHp);
                    if (simEnemyHp > 0.0 && enemy.repairsOnTile)
                    {
                        simEnemyHp = std::min(
                            UNIFIED_PROD_FULL_HP, simEnemyHp + static_cast<double>(UNIFIED_PROD_REPAIR_STEPS));
                    }
                    // If a non-countering target survives Shot 1, a covering mobile hard-counter strips HP before Shot 2.
                    if (firstTarget && !coverCounterApplied && retDmg <= 0.0 && simEnemyHp > 0.0)
                    {
                        coverCounterApplied = true;
                        applyCoveringHardCounter(simHp);
                    }
                    ++simTurn;
                    --simAmmo;
                }
                // After Target 1, a covering mobile hard-counter strips HP before chaining to Target 2.
                if (firstTarget && !coverCounterApplied && targetGain > 0.0)
                {
                    coverCounterApplied = true;
                    applyCoveringHardCounter(simHp);
                }
                if (targetGain <= 0.0)
                    continue;
                const std::int32_t turnsUsed = std::max<std::int32_t>(1, simTurn - curTurn);
                const double rate = targetGain / static_cast<double>(turnsUsed);
                if (rate > bestRate || (rate == bestRate && targetGain > bestGain))
                {
                    bestRate = rate;
                    bestGain = targetGain;
                    bestAfterHp = simHp;
                    bestAfterScreenBodies = simScreenBodies;
                    const double startEnemyHp = enemy.hp * remaining;
                    bestClaimedFrac = enemy.hp > 0.0
                        ? std::max(0.0, std::min(remaining, (startEnemyHp - minEnemyHpReached) / enemy.hp))
                        : 0.0;
                    bestEndTurn = simTurn;
                    bestFireTurn = fireTurn;
                    bestAmmoSpent = remAmmo - simAmmo;
                    bestEngageSq = bestSq;
                    bestOpenFieldMobile = openFieldMobile;
                    bestEi = ei;
                }
            }
            if (bestEi < 0 || bestGain <= 0.0)
                break;
            if (firstTarget)
            {
                firstFireTurn = bestFireTurn;
                firstEngageSq = bestEngageSq != INVALID_TILE ? bestEngageSq
                                                             : m_input.enemies[static_cast<std::size_t>(bestEi)].tile;
            }
            firstTarget = false;
            ++targetsEngaged;
            engaged[static_cast<std::size_t>(bestEi)] = 1;
            if (bestClaimedFrac > 0.0)
                claimedCoverage.push_back({static_cast<std::size_t>(bestEi), bestClaimedFrac, bestFireTurn});
            totalOffense += bestGain;
            curTurn = bestEndTurn;
            curHp = bestAfterHp;
            remScreenBodies = bestAfterScreenBodies;
            remAmmo -= bestAmmoSpent;
            curTile = bestEngageSq != INVALID_TILE ? bestEngageSq
                                                   : m_input.enemies[static_cast<std::size_t>(bestEi)].tile;
            if (bestOpenFieldMobile && !tmpl.canMoveAndFire && !indirectProtectedByScreen)
                break;
        }

        // Screened or terrain-protected indirects deny contested unowned/enemy properties and protect threatened own sites (no double-count).
        const double combatOffense = totalOffense;
        double zoneDenialOffense = 0.0;
        if (!tmpl.canMoveAndFire && tmpl.maxRange > 1 &&
            (!m_input.properties.empty() || !m_input.ownStrategicLoss.empty()))
        {
            const std::size_t stKey =
                static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
            if (m_fast && stKey < m_fast->indirectZoneTargets.size())
            {
                double bestZoneDenial = 0.0;
                std::int32_t bestZoneTurn = UNIFIED_PROD_UNREACHABLE_TURNS;
                for (const auto & zt : m_fast->indirectZoneTargets[stKey])
                {
                    bool occupiedByEngaged = false;
                    for (const std::size_t occEi : zt.occupyingEnemies)
                    {
                        if (occEi < engaged.size() && engaged[occEi] != 0)
                        {
                            occupiedByEngaged = true;
                            break;
                        }
                    }
                    if (occupiedByEngaged)
                        continue;
                    const std::int32_t bestCost =
                        indirectProtectedByScreen ? zt.bestCostScreened : zt.bestCostUnscreened;
                    if (bestCost == std::numeric_limits<std::int32_t>::max())
                        continue;
                    const std::int32_t moveT = bestCost == 0 ? 0 : (bestCost + tmpl.movementPoints - 1) / tmpl.movementPoints;
                    const std::int32_t zoneTurn = spawnTurn + 1 + moveT + 1;
                    if (zoneTurn >= horizon)
                        continue;
                    const double remFrac = static_cast<double>(horizon - zoneTurn) / static_cast<double>(horizon);
                    const double denial = (zt.fullHorizonStake * remFrac) / static_cast<double>(1 + friendlyIndirectCount);
                    if (denial > bestZoneDenial)
                    {
                        bestZoneDenial = denial;
                        bestZoneTurn = zoneTurn;
                    }
                }
                if (bestZoneDenial > 0.0)
                {
                    zoneDenialOffense = bestZoneDenial;
                    totalOffense += bestZoneDenial;
                    firstFireTurn = std::min(firstFireTurn, bestZoneTurn);
                }
            }
        }

        if (firstFireTurn >= UNIFIED_PROD_UNREACHABLE_TURNS)
            firstFireTurn = spawnTurn + 1 + fallbackMoveTurns + (tmpl.canMoveAndFire ? 0 : 1);
        if (totalOffense <= 0.0)
        {
            CombatEvalResult zeroRes{0, firstFireTurn, {}};
            if (m_fast)
                m_fast->combatCache.emplace(std::move(combatKey), zeroRes);
            return zeroRes;
        }

        // Counter-exposure against reachable in-horizon enemies and connected enemy production sites.
        double maxCounterRisk = 0.0;
        for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
        {
            const auto & enemy = m_input.enemies[ei];
            if (indirectProtectedByScreen && !enemy.bypassesGroundScreen && enemy.maxRange <= 1)
                continue;
            if (enemy.hp <= 0.0 || enemy.replacementCost <= 0)
                continue;
            const bool hasEnemyPos = enemy.tile != INVALID_TILE;
            const std::int32_t eReachTurns = hasEnemyPos
                ? ((m_fast && siteTmplEnemyBase + ei < m_fast->siteToEnemyMoveTurns.size())
                       ? m_fast->siteToEnemyMoveTurns[siteTmplEnemyBase + ei]
                       : moveTurnsSiteToEnemy(siteIdx, tmpl, ei))
                : 1;
            // Keep counter reachability independent of spawnTurn so delaying to Wave 1 never erases a real counter.
            if (hasEnemyPos && (eReachTurns >= UNIFIED_PROD_UNREACHABLE_TURNS || 1 + eReachTurns >= horizon))
                continue;
            const double baseDmg = ei < tmpl.baseDamageVsEnemy.size() ? tmpl.baseDamageVsEnemy[ei] : -1.0;
            const double retDmg = ei < tmpl.returnDamageFromEnemy.size() ? tmpl.returnDamageFromEnemy[ei] : 0.0;
            const double enemyStrike = ei < tmpl.enemyFirstStrikeVsMe.size() ? tmpl.enemyFirstStrikeVsMe[ei] : 0.0;
            const double ourCounter = ei < tmpl.counterDamageWhenStruck.size() ? tmpl.counterDamageWhenStruck[ei] : 0.0;
            const std::int32_t enemyTurnsToUs = hasEnemyPos
                ? enemyAttackTurnsToTile(ei, m_input.sites[static_cast<std::size_t>(siteIdx)].tile)
                : UNIFIED_PROD_UNREACHABLE_TURNS;
            const std::int32_t enemyTurnsToEngage = (hasEnemyPos && firstEngageSq != INVALID_TILE)
                ? enemyAttackTurnsToTile(ei, firstEngageSq)
                : enemyTurnsToUs;
            const double preNetTrade = firstStrikeNetTrade(tmpl, enemy, baseDmg, retDmg, tmpl.minRange);
            // Flank-local cover: any mobile enemy within 1 turn (or a hard counter within 2 turns) of our engagement tile counters us.
            const bool coversEngagement = hasEnemyPos && enemy.canMoveAndFire &&
                (enemyTurnsToEngage <= 1 || (preNetTrade <= 0.0 && enemyTurnsToEngage <= 2));
            if (hasEnemyPos && tmpl.canMoveAndFire && enemy.canMoveAndFire &&
                enemyTurnsToUs > eReachTurns && !coversEngagement)
                continue;
            const double cov = ei < coverage.size() ? coverage[ei] : 0.0;
            const double remaining = enemyRemainingShare(enemy, cov);
            double counterThreat = 0.0;
            if (remaining > 0.0)
            {
                const double netTrade = firstStrikeNetTrade(tmpl, enemy, baseDmg, retDmg, tmpl.minRange);
                ProductionEnemyUnit remEnemy = enemy;
                remEnemy.hp = enemy.hp * remaining;
                const double threat = enemyFirstStrikeNetThreat(tmpl, remEnemy, enemyStrike, ourCounter, enemy.minRange);
                if ((hasEnemyPos && enemyTurnsToUs < eReachTurns) || !enemy.canMoveAndFire)
                    counterThreat = threat;
                else
                    counterThreat = std::max(0.0, threat - std::max(0.0, netTrade));
            }
            maxCounterRisk = std::max(maxCounterRisk, counterThreat);
        }
        const std::size_t fcKey =
            static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
        if (m_fast && fcKey < m_fast->factoryCounters.size())
        {
            for (const auto & fc : m_fast->factoryCounters[fcKey])
            {
                if (1 + fc.sReachTurns >= horizon)
                    continue;
                if (indirectProtectedByScreen && fc.skippedWhenScreened)
                    continue;
                if (fc.airAaThreshold >= 0 && friendlyAntiAirCapital >= fc.airAaThreshold)
                    continue;
                if (fc.subAntiSubThreshold >= 0 && effNaval.antiSubCapital >= fc.subAntiSubThreshold)
                    continue;
                if (fc.rawExcess > maxCounterRisk)
                    maxCounterRisk = fc.rawExcess;
            }
        }

        // Scale net combat surplus by active deployment waves (H - spawnTurn)/H so building today strictly beats delaying.
        const double combatTimeFrac = (spawnTurn > 0 && spawnTurn < horizon && horizon > 0)
            ? static_cast<double>(horizon - spawnTurn) / static_cast<double>(horizon)
            : 1.0;
        const double netCombat = std::max(0.0, combatOffense - maxCounterRisk) * combatTimeFrac;
        const double netZone = std::max(0.0, zoneDenialOffense - std::max(0.0, maxCounterRisk - combatOffense));
        const double net = netCombat + netZone;
        CombatEvalResult finalRes{static_cast<MilliFunds>(std::llround(net)), firstFireTurn, std::move(claimedCoverage)};
        if (m_fast)
            m_fast->combatCache.emplace(std::move(combatKey), finalRes);
        return finalRes;
    }

    void UnifiedProductionModel::applyClaimedCoverage(int tmplIdx, std::span<const ClaimedEnemyCoverage> claimed,
                          std::vector<double> & coverage,
                          std::vector<std::int32_t> & threatStopTurns) const
    {
        const MilliFunds capBudget = tmplIdx >= 0 && tmplIdx < static_cast<int>(m_input.templates.size())
            ? std::max<MilliFunds>(0, m_input.templates[static_cast<std::size_t>(tmplIdx)].cost)
            : 0;
        MilliFunds claimedCap = 0;
        for (std::size_t idx = 0; idx < claimed.size(); ++idx)
        {
            const auto [ei, frac, stopTurn] = claimed[idx];
            if (ei >= coverage.size() || ei >= m_input.enemies.size() || frac <= 0.0)
                continue;
            const auto & enemy = m_input.enemies[ei];
            const double liveCap = (static_cast<double>(enemy.replacementCost) * enemy.hp) / UNIFIED_PROD_FULL_HP;
            if (liveCap <= 0.0)
                continue;
            double effFrac = frac;
            if (idx > 0 && capBudget > 0)
            {
                const MilliFunds remCapBudget = std::max<MilliFunds>(0, capBudget - claimedCap);
                if (remCapBudget <= 0)
                    break;
                effFrac = std::min(effFrac, static_cast<double>(remCapBudget) / liveCap);
            }
            if (effFrac <= 0.0)
                continue;
            coverage[ei] += effFrac;
            if (ei < threatStopTurns.size() && stopTurn > 0 && stopTurn < threatStopTurns[ei])
                threatStopTurns[ei] = stopTurn;
            claimedCap += static_cast<MilliFunds>(std::llround(effFrac * liveCap));
        }
    }

    UnifiedProductionModel::CandidateScore UnifiedProductionModel::scoreSiteTemplate(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                                 std::span<const double> coverage,
                                 std::vector<std::int32_t> & claimedTurns,
                                 MilliFunds friendlyDirectCapital,
                                 std::int32_t friendlyDirectVehicles,
                                 std::int32_t friendlyCombatCount,
                                 ScreenInventory screens,
                                 std::int32_t friendlyIndirectCount,
                                 std::int32_t friendlyCapperCount, bool commitClaims,
                                 MilliFunds friendlyAntiAirCapital,
                                 std::span<const std::int32_t> threatStopTurns,
                                 const NavalState * navalState) const
    {
        const MilliFunds effAntiAirCap =
            friendlyAntiAirCapital >= 0 ? friendlyAntiAirCapital : m_input.friendlyAntiAirCapital;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        CandidateScore out;
        out.templateIndex = tmplIdx;
        out.cost = tmpl.cost;
        if (tmpl.cost <= 0)
            return out;
        const bool hasCombatPresence =
            friendlyDirectCapital > 0 || friendlyCombatCount > 0 || m_input.totalFriendlyCombatCapital > 0;
        const bool hasDirectArmor =
            friendlyDirectCapital > 0 || m_input.totalFriendlyCombatCapital > 0;
        out.survivingCapital = tmpl.cost;
        std::vector<std::int32_t> captureClaims;
        if (tmpl.canCapture)
        {
            if (m_fast)
            {
                const std::int32_t boughtCappers =
                    std::max<std::int32_t>(0, friendlyCapperCount - m_input.friendlyCapperCount);
                const bool hasWaitingTr = m_fast->totalWaitingLiveTransportSlots > boughtCappers;
                CapperCacheKey cKey{siteIdx, tmplIdx, spawnTurn, hasCombatPresence, hasDirectArmor, hasWaitingTr, claimedTurns};
                if (const auto it = m_fast->capperCache.find(cKey); it != m_fast->capperCache.end())
                {
                    out.capperGain = it->second.gain;
                    if (commitClaims)
                        captureClaims = it->second.outClaims;
                }
                else
                {
                    captureClaims = claimedTurns;
                    out.capperGain = evaluateCapperGain(
                        siteIdx, tmplIdx, spawnTurn, hasCombatPresence, friendlyCapperCount, captureClaims,
                        hasDirectArmor);
                    m_fast->capperCache.emplace(std::move(cKey), CapperCacheVal{out.capperGain, captureClaims});
                }
            }
            else
            {
                captureClaims = claimedTurns;
                out.capperGain = evaluateCapperGain(
                    siteIdx, tmplIdx, spawnTurn, hasCombatPresence, friendlyCapperCount, captureClaims,
                    hasDirectArmor);
            }
        }
        CombatEvalResult combatRes = evaluateCombatGain(
            siteIdx, tmplIdx, spawnTurn, coverage, friendlyDirectCapital, friendlyDirectVehicles,
            friendlyCombatCount, screens.additionalBodies, friendlyIndirectCount, effAntiAirCap,
            threatStopTurns, navalState);
        out.combatGain = combatRes.gain;
        out.arrivalTurns = combatRes.firstFireTurn;
        out.claimedCoverage = std::move(combatRes.claimedCoverage);
        out.screenGain = evaluateScreenGain(
            siteIdx, tmplIdx, spawnTurn, friendlyDirectCapital, friendlyDirectVehicles,
            friendlyIndirectCount, screens.additionalBodies + screens.assignedVehicles);
        std::vector<std::int32_t> transportClaims;
        if (tmpl.isTransporter && tmpl.loadingPlace > 0)
        {
            transportClaims = claimedTurns;
            out.transportGain = evaluateTransportGain(
                siteIdx, tmplIdx, spawnTurn, friendlyCapperCount, transportClaims);
        }
        // Conserve single-unit action economy: each unit performs one primary role (capture, combat, screen, or transport).
        out.utility = std::max({out.capperGain, out.combatGain, out.screenGain, out.transportGain});

        const auto & site = m_input.sites[static_cast<std::size_t>(siteIdx)];
        if (site.owner == OwnerSign::Ours &&
            (!site.enemyCanStrikeInE0.empty() || (spawnTurn == 0 && !site.enemyCapperCanStepInE0.empty())))
        {
            // Keep uncovered spawn-pad strikers priced on Wave 1+ so deferring never erases a live pad threat.
            auto strikerEffHp = [&](std::size_t ei) -> double {
                if (ei >= m_input.enemies.size() || m_input.enemies[ei].hp <= 0.0)
                    return 0.0;
                if (spawnTurn == 0)
                    return m_input.enemies[ei].hp;
                const double cov = ei < coverage.size() ? coverage[ei] : 0.0;
                return m_input.enemies[ei].hp * std::max(0.0, 1.0 - std::max(0.0, cov));
            };
            bool anyPadEvent = false;
            for (std::size_t ei = 0; ei < site.enemyCanStrikeInE0.size() && ei < m_input.enemies.size(); ++ei)
            {
                if (site.enemyCanStrikeInE0[ei] != 0 && strikerEffHp(ei) > 0.0)
                {
                    anyPadEvent = true;
                    break;
                }
            }
            if (!anyPadEvent && spawnTurn == 0)
            {
                for (std::size_t ei = 0; ei < site.enemyCapperCanStepInE0.size() && ei < m_input.enemies.size(); ++ei)
                {
                    if (site.enemyCapperCanStepInE0[ei] != 0)
                    {
                        anyPadEvent = true;
                        break;
                    }
                }
            }
            if (anyPadEvent)
            {
                std::int32_t ownSiteCount = m_fast ? m_fast->ownSiteCount : 0;
                if (!m_fast)
                {
                    for (const auto & s : m_input.sites)
                        if (s.owner == OwnerSign::Ours) ++ownSiteCount;
                }
                const MilliFunds incomeHold = ownSiteCount > 0 ? m_input.nextTurnIncome / ownSiteCount : 0;
                const MilliFunds strategicHold = m_input.horizonTurns > 1
                    ? ownStrategicCaptureLoss(site.tile, m_input.horizonTurns) /
                          std::max<std::int32_t>(1, m_input.horizonTurns - 1)
                    : 0;
                const MilliFunds oneTurnSiteHoldValue = std::max(incomeHold, strategicHold);
                const double defFactor = tmpl.bypassesGroundDefense
                    ? 1.0
                    : std::max(UNIFIED_PROD_MIN_DEFENSE_FACTOR,
                               (UNIFIED_PROD_PERCENT_SCALE -
                                static_cast<double>(site.defenseStars) * UNIFIED_PROD_DEFENSE_PER_STAR_PCT) /
                                   UNIFIED_PROD_PERCENT_SCALE);

                std::vector<std::size_t> strikers;
                for (std::size_t ei = 0; ei < site.enemyCanStrikeInE0.size() && ei < m_input.enemies.size(); ++ei)
                {
                    if (site.enemyCanStrikeInE0[ei] != 0 && strikerEffHp(ei) > 0.0)
                        strikers.push_back(ei);
                }
                std::stable_sort(strikers.begin(), strikers.end(), [&](std::size_t a, std::size_t b) {
                    const double dA = a < tmpl.enemyFirstStrikeVsMe.size()
                        ? tmpl.enemyFirstStrikeVsMe[a] * strikerEffHp(a) : 0.0;
                    const double dB = b < tmpl.enemyFirstStrikeVsMe.size()
                        ? tmpl.enemyFirstStrikeVsMe[b] * strikerEffHp(b) : 0.0;
                    return dA > dB;
                });

                double remHp = UNIFIED_PROD_FULL_HP;
                MilliFunds ourSpawnLoss = 0;
                MilliFunds enemyCounterLoss = 0;
                std::vector<std::uint8_t> usedKillers(m_input.enemies.size(), 0);
                for (const std::size_t ei : strikers)
                {
                    if (remHp <= 0.0)
                        break;
                    const auto & enemy = m_input.enemies[ei];
                    const double effHp = strikerEffHp(ei);
                    const double rawStrike = ei < tmpl.enemyFirstStrikeVsMe.size() ? tmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                    const double scaledStrike = rawStrike * (effHp / UNIFIED_PROD_FULL_HP) * defFactor;
                    const double hitHp = std::min(remHp, scaledStrike / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                    if (hitHp <= 0.0)
                        continue;
                    const double afterUs = std::max(0.0, remHp - hitHp);
                    const double rawC = (afterUs > 0.0 && enemy.canMoveAndFire && tmpl.canMoveAndFire && tmpl.hasWeapons &&
                                         ei < tmpl.counterDamageWhenStruck.size())
                        ? tmpl.counterDamageWhenStruck[ei] : 0.0;
                    const double counterHp = std::min(
                        effHp, (rawC * (afterUs / UNIFIED_PROD_FULL_HP)) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                    const MilliFunds usLoss = static_cast<MilliFunds>(std::llround(
                        (static_cast<double>(tmpl.cost) * hitHp) / UNIFIED_PROD_FULL_HP));
                    const MilliFunds eLoss = static_cast<MilliFunds>(std::llround(
                        (static_cast<double>(enemy.replacementCost) * counterHp) / UNIFIED_PROD_FULL_HP));
                    if (usLoss > eLoss || afterUs <= 0.0)
                    {
                        remHp = afterUs;
                        ourSpawnLoss += usLoss;
                        enemyCounterLoss += eLoss;
                        usedKillers[ei] = 1;
                    }
                }
                bool anyCapperReaches = false;
                bool unspentCapperFree = false;
                if (spawnTurn == 0)
                {
                    for (std::size_t ei = 0; ei < site.enemyCapperCanStepInE0.size() && ei < m_input.enemies.size(); ++ei)
                    {
                        if (site.enemyCapperCanStepInE0[ei] == 0)
                            continue;
                        anyCapperReaches = true;
                        if (usedKillers[ei] == 0)
                            unspentCapperFree = true;
                    }
                }
                out.survivingCapital = tmpl.cost - ourSpawnLoss;
                if (remHp <= 0.0)
                {
                    out.survivingCapital = 0;
                    out.screenGain = 0;
                    out.transportGain = 0;
                    const MilliFunds holdCredit = (anyCapperReaches && !unspentCapperFree) ? oneTurnSiteHoldValue : 0;
                    out.capperGain = 0;
                    out.combatGain = 0;
                    out.utility = std::max<MilliFunds>(0, holdCredit + enemyCounterLoss - tmpl.cost);
                }
                else
                {
                    const double frac = remHp / UNIFIED_PROD_FULL_HP;
                    out.capperGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.capperGain) * frac));
                    out.combatGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.combatGain) * frac));
                    out.screenGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.screenGain) * frac));
                    out.transportGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.transportGain) * frac));
                    const MilliFunds bestRole = std::max({out.capperGain, out.combatGain, out.screenGain, out.transportGain});
                    const MilliFunds holdCredit = anyCapperReaches ? oneTurnSiteHoldValue : 0;
                    const MilliFunds idleCost = (!tmpl.hasWeapons && !tmpl.canCapture && bestRole <= 0)
                        ? tmpl.cost
                        : ourSpawnLoss;
                    out.utility = std::max<MilliFunds>(0, bestRole + holdCredit + enemyCounterLoss - idleCost);
                }
            }
        }
        // Only the selected surviving role reserves the opportunities it was paid for.
        const MilliFunds roleValue = std::max({out.capperGain, out.combatGain, out.screenGain, out.transportGain});
        if (roleValue > 0 && out.survivingCapital > 0)
        {
            if (out.capperGain == roleValue)
            {
                out.role = ProductionRole::Capture;
                if (commitClaims)
                    claimedTurns = std::move(captureClaims);
            }
            else if (out.transportGain == roleValue)
            {
                out.role = ProductionRole::Transport;
                if (commitClaims)
                    claimedTurns = std::move(transportClaims);
            }
            else if (out.combatGain == roleValue)
                out.role = ProductionRole::Combat;
            else
                out.role = ProductionRole::Screen;
        }
        return out;
    }

    std::vector<int> UnifiedProductionModel::paretoTemplatesForSite(int siteIdx, MilliFunds budget, std::int32_t spawnTurn,
                                        std::span<const double> coverage,
                                        std::vector<std::int32_t> claimedTurns,
                                        MilliFunds friendlyDirectCapital,
                                        std::int32_t friendlyDirectVehicles,
                                        std::int32_t friendlyCombatCount,
                                        ScreenInventory screens,
                                        std::int32_t friendlyIndirectCount,
                                        std::int32_t friendlyCapperCount,
                                        MilliFunds friendlyAntiAirCapital,
                                        std::span<const std::int32_t> threatStopTurns,
                                        const NavalState * navalState) const
    {
        const auto & site = m_input.sites[static_cast<std::size_t>(siteIdx)];
        std::vector<CandidateScore> scored;
        scored.reserve(site.buildableTemplateIndices.size());
        for (const int ti : site.buildableTemplateIndices)
        {
            if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                continue;
            if (m_input.templates[static_cast<std::size_t>(ti)].cost > budget)
                continue;
            const auto sc = scoreSiteTemplate(
                siteIdx, ti, spawnTurn, coverage, claimedTurns, friendlyDirectCapital,
                friendlyDirectVehicles, friendlyCombatCount, screens,
                friendlyIndirectCount, friendlyCapperCount, false, friendlyAntiAirCapital,
                threatStopTurns, navalState);
            if (sc.utility > 0)
                scored.push_back(sc);
        }
        const auto combined = FastCache::selectParetoFrontier(scored, m_input.templates);
        std::vector<int> ids;
        ids.reserve(combined.size());
        for (const auto & sc : combined)
            ids.push_back(sc.templateIndex);
        return ids;
    }

    void UnifiedProductionModel::advancePurchase(GreedyTurnOutcome & state, const CandidateScore & sc) const
    {
        state.remainingFunds -= sc.cost;
        state.utility += sc.utility;
        if (sc.survivingCapital <= 0)
            return;
        const auto & tmpl = m_input.templates[sc.templateIndex];
        if (sc.role == ProductionRole::Combat)
            applyClaimedCoverage(sc.templateIndex, sc.claimedCoverage, state.coverage, state.threatStopTurns);
        const bool isDirectVehicle =
            tmpl.hasWeapons && tmpl.canMoveAndFire && !tmpl.canCapture &&
            (tmpl.unitType & GameEnums::UnitType_Naval) == 0;
        const bool isGroundMobileBody =
            !tmpl.bypassesGroundDefense && (tmpl.unitType & GameEnums::UnitType_Naval) == 0 &&
            tmpl.canMoveAndFire && tmpl.movementPoints > 0;
        // Count surviving non-capturing ground bodies toward screen depth regardless of whether Combat or Screen won max().
        if (sc.role == ProductionRole::Screen)
        {
            if (isDirectVehicle)
                ++state.screens.assignedVehicles;
            else if (isGroundMobileBody)
                ++state.screens.additionalBodies;
        }
        else if (sc.role == ProductionRole::Combat && isGroundMobileBody && !isDirectVehicle)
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
            if ((tmpl.unitType & GameEnums::UnitType_Naval) != 0)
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
                ++state.indirectCount;
        }
    }

    UnifiedProductionModel::CandidateScore UnifiedProductionModel::quotePurchase(int site, int ti, int wave, GreedyTurnOutcome & state, bool commit) const
    {
        return scoreSiteTemplate(site, ti, wave, state.coverage, state.claims, state.directCapital,
                                 state.directVehicles, state.combatCount, state.screens,
                                 state.indirectCount, state.capperCount, commit, state.antiAirCapital,
                                 state.threatStopTurns, &state.naval);
    }

    [[gnu::noinline]] UnifiedProductionModel::GreedyTurnOutcome UnifiedProductionModel::evaluateSingleTurnGreedy(std::span<const int> siteIndices, MilliFunds budget,
                                           std::int32_t spawnTurn, std::vector<double> coverage,
                                           std::vector<std::int32_t> claimedTurns,
                                           MilliFunds friendlyDirectCapital,
                                           std::int32_t friendlyDirectVehicles,
                                           std::int32_t friendlyCombatCount,
                                           ScreenInventory screens,
                                           std::int32_t friendlyIndirectCount,
                                           std::int32_t friendlyCapperCount,
                                           MilliFunds friendlyAntiAirCapital,
                                           bool trySeeds,
                                           std::vector<std::int32_t> threatStopTurns,
                                           std::optional<NavalState> navalState) const
    {
        if (threatStopTurns.size() != m_input.enemies.size())
            threatStopTurns.assign(m_input.enemies.size(), m_input.horizonTurns);
        const MilliFunds initAntiAir =
            friendlyAntiAirCapital >= 0 ? friendlyAntiAirCapital : m_input.friendlyAntiAirCapital;
        const NavalState initNaval = navalState.has_value() ? *navalState : initialNavalState();
        GreedyTurnOutcome emptyOut{0, std::max<MilliFunds>(0, budget), coverage, claimedTurns,
                                   friendlyDirectCapital, friendlyDirectVehicles, friendlyCombatCount,
                                   screens, friendlyIndirectCount, friendlyCapperCount, initAntiAir,
                                   threatStopTurns, initNaval};
        if (siteIndices.empty() || budget <= 0)
            return emptyOut;
        // Pre-score initial state once across all sites/templates so both greedy packs and Pareto seeds reuse it.
        const std::size_t nSites = siteIndices.size();
        const std::size_t nTmpls = m_input.templates.size();
        std::vector<std::vector<CandidateScore>> initScores(nSites);
        std::vector<std::int32_t> scratchClaims = claimedTurns;
        for (std::size_t s = 0; s < nSites; ++s)
        {
            const int siteIdx = siteIndices[s];
            const auto & buildables = m_input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices;
            initScores[s].reserve(buildables.size());
            for (const int ti : buildables)
            {
                if (ti < 0 || static_cast<std::size_t>(ti) >= nTmpls)
                    continue;
                if (m_input.templates[static_cast<std::size_t>(ti)].cost > budget)
                    continue;
                const auto sc = scoreSiteTemplate(
                    siteIdx, ti, spawnTurn, coverage, scratchClaims, friendlyDirectCapital,
                    friendlyDirectVehicles, friendlyCombatCount, screens,
                    friendlyIndirectCount, friendlyCapperCount, false, initAntiAir,
                    threatStopTurns, &initNaval);
                if (sc.utility > 0)
                    initScores[s].push_back(sc);
            }
        }
        const auto paretoFromScored = [&](const std::vector<CandidateScore> & scored) -> std::vector<int> {
            const auto combined = FastCache::selectParetoFrontier(scored, m_input.templates);
            std::vector<int> ids;
            ids.reserve(combined.size());
            for (const auto & sc : combined) ids.push_back(sc.templateIndex);
            return ids;
        };

        // Compare greedy efficiency pack and raw-utility pack, plus single highest-value unit + greedy fill.
        int topSite = -1;
        int topTmpl = -1;
        const auto runGreedy = [&](int forcedSite, int forcedTmpl, bool packByRawUtility,
                                   bool recordFirstPick = false) -> GreedyTurnOutcome {
            GreedyTurnOutcome out;
            out.remainingFunds = budget;
            out.coverage = coverage;
            out.claims = claimedTurns;
            out.directCapital = friendlyDirectCapital;
            out.directVehicles = friendlyDirectVehicles;
            out.combatCount = friendlyCombatCount;
            out.screens = screens;
            out.indirectCount = friendlyIndirectCount;
            out.capperCount = friendlyCapperCount;
            out.antiAirCapital = initAntiAir;
            out.threatStopTurns = threatStopTurns;
            out.naval = initNaval;
            std::vector<std::uint8_t> used(siteIndices.size(), 0);
            if (forcedSite >= 0 && forcedTmpl >= 0)
            {
                const CandidateScore * cachedForced = nullptr;
                for (const auto & cand : initScores[static_cast<std::size_t>(forcedSite)])
                {
                    if (cand.templateIndex == forcedTmpl)
                    {
                        cachedForced = &cand;
                        break;
                    }
                }
                if (cachedForced == nullptr || cachedForced->cost > out.remainingFunds || cachedForced->utility <= 0)
                    return emptyOut;
                if (m_input.templates[static_cast<std::size_t>(forcedTmpl)].canCapture ||
                    m_input.templates[static_cast<std::size_t>(forcedTmpl)].isTransporter)
                {
                    const auto sc = scoreSiteTemplate(
                        siteIndices[static_cast<std::size_t>(forcedSite)], forcedTmpl, spawnTurn, out.coverage,
                        out.claims, out.directCapital, out.directVehicles, out.combatCount, out.screens,
                        out.indirectCount, out.capperCount, true, out.antiAirCapital, out.threatStopTurns, &out.naval);
                    if (sc.cost > out.remainingFunds || sc.utility <= 0)
                        return emptyOut;
                    advancePurchase(out, sc);
                }
                else
                {
                    advancePurchase(out, *cachedForced);
                }
                used[static_cast<std::size_t>(forcedSite)] = 1;
            }
            bool firstPick = true;
            for (;;)
            {
                int bestS = -1;
                CandidateScore bestCand;
                double bestEfficiency = -1.0;
                const bool useInitScores = firstPick && forcedSite < 0;
                for (int s = 0; s < static_cast<int>(siteIndices.size()); ++s)
                {
                    if (used[static_cast<std::size_t>(s)])
                        continue;
                    if (useInitScores)
                    {
                        for (const auto & sc : initScores[static_cast<std::size_t>(s)])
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
                    const int siteIdx = siteIndices[static_cast<std::size_t>(s)];
                    for (const int ti : m_input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices)
                    {
                        if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                            continue;
                        if (m_input.templates[static_cast<std::size_t>(ti)].cost > out.remainingFunds)
                            continue;
                        const auto sc = scoreSiteTemplate(
                            siteIdx, ti, spawnTurn, out.coverage, out.claims, out.directCapital,
                            out.directVehicles, out.combatCount, out.screens, out.indirectCount,
                            out.capperCount, false, out.antiAirCapital, out.threatStopTurns, &out.naval);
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
                if (recordFirstPick && firstPick)
                {
                    topSite = bestS;
                    topTmpl = bestCand.templateIndex;
                }
                firstPick = false;
                if (m_input.templates[static_cast<std::size_t>(bestCand.templateIndex)].canCapture ||
                    m_input.templates[static_cast<std::size_t>(bestCand.templateIndex)].isTransporter)
                {
                    const auto committed = scoreSiteTemplate(
                        siteIndices[static_cast<std::size_t>(bestS)], bestCand.templateIndex, spawnTurn, out.coverage,
                        out.claims, out.directCapital, out.directVehicles, out.combatCount, out.screens,
                        out.indirectCount, out.capperCount, true, out.antiAirCapital, out.threatStopTurns, &out.naval);
                    advancePurchase(out, committed);
                }
                else
                {
                    advancePurchase(out, bestCand);
                }
                used[static_cast<std::size_t>(bestS)] = 1;
            }
            return out;
        };

        const bool useCarryTail = trySeeds && spawnTurn == UNIFIED_PROD_FUTURE_WAVES;
        const auto outcomeScore = [&](const GreedyTurnOutcome & cand) -> MilliFunds {
            if (!useCarryTail || cand.remainingFunds <= 0)
                return cand.utility;
            return cand.utility + evaluateWaveCarryoverLp(siteIndices, cand, spawnTurn + 1);
        };
        GreedyTurnOutcome best = runGreedy(-1, -1, false);
        MilliFunds bestScore = outcomeScore(best);
        GreedyTurnOutcome rawPack = runGreedy(-1, -1, true, true);
        const MilliFunds rawScore = outcomeScore(rawPack);
        if (rawScore > bestScore || (rawScore == bestScore && rawPack.utility > best.utility))
        {
            best = std::move(rawPack);
            bestScore = rawScore;
        }
        if (!trySeeds)
            return best;
        // Seed greedy fill from each Pareto cost tier on the lead site per site type so expensive units never lock out higher-total mixes.
        std::vector<int> seedSites;
        if (topSite >= 0)
            seedSites.push_back(topSite);
        std::vector<QString> seenBuildingIds;
        if (topSite >= 0)
            seenBuildingIds.push_back(m_input.sites[static_cast<std::size_t>(siteIndices[static_cast<std::size_t>(topSite)])].buildingId);
        for (int s = 0; s < static_cast<int>(siteIndices.size()); ++s)
        {
            const QString & bId = m_input.sites[static_cast<std::size_t>(siteIndices[static_cast<std::size_t>(s)])].buildingId;
            if (std::ranges::find(seenBuildingIds, bId) == seenBuildingIds.end())
            {
                seenBuildingIds.push_back(bId);
                seedSites.push_back(s);
            }
        }
        for (const int seedS : seedSites)
        {
            std::vector<int> seedTemplates = paretoFromScored(initScores[static_cast<std::size_t>(seedS)]);
            if (seedS == topSite && topTmpl >= 0 &&
                std::ranges::find(seedTemplates, topTmpl) == seedTemplates.end())
            {
                seedTemplates.push_back(topTmpl);
            }
            for (const int ti : seedTemplates)
            {
                GreedyTurnOutcome alt = runGreedy(seedS, ti, false);
                const MilliFunds altScore = outcomeScore(alt);
                if (altScore > bestScore || (altScore == bestScore && alt.utility > best.utility))
                {
                    best = std::move(alt);
                    bestScore = altScore;
                }
            }
        }
        return best;
    }

    MilliFunds UnifiedProductionModel::evaluateWaveCarryoverLp(
        std::span<const int> allOwnSites, const GreedyTurnOutcome & postWave, std::int32_t nextWave) const
    {
        if (allOwnSites.empty() || postWave.remainingFunds <= 0 || nextWave >= m_input.horizonTurns - 1)
            return 0;
        const MilliFunds nextIncome = std::max<MilliFunds>(0, scheduledIncomeForWave(nextWave, postWave.claims));
        const MilliFunds nextFunds = nextIncome + postWave.remainingFunds;
        if (nextFunds <= nextIncome)
            return 0;
        const std::size_t siteCount = allOwnSites.size();
        std::vector<int> curTmpl(siteCount, -1);
        std::vector<MilliFunds> curCost(siteCount, 0);
        std::vector<MilliFunds> curUtil(siteCount, 0);
        auto replayWithout = [&](std::size_t excludedIdx) -> GreedyTurnOutcome {
            GreedyTurnOutcome st = postWave;
            st.utility = 0;
            st.remainingFunds = nextFunds;
            for (std::size_t j = 0; j < siteCount; ++j)
            {
                if (j == excludedIdx || curTmpl[j] < 0)
                    continue;
                const CandidateScore sc = quotePurchase(allOwnSites[j], curTmpl[j], nextWave, st, true);
                advancePurchase(st, sc);
            }
            return st;
        };
        GreedyTurnOutcome curState = postWave;
        curState.utility = 0;
        curState.remainingFunds = nextFunds;
        MilliFunds spent = 0;
        MilliFunds tailGain = 0;
        while (spent < nextFunds)
        {
            int bestK = -1;
            int bestTi = -1;
            MilliFunds bestDC = 0;
            MilliFunds bestDU = 0;
            MilliFunds bestNewU = 0;
            for (std::size_t k = 0; k < siteCount; ++k)
            {
                const int site = allOwnSites[k];
                GreedyTurnOutcome baseForK = (curTmpl[k] < 0) ? curState : replayWithout(k);
                for (const int ti : m_input.sites[static_cast<std::size_t>(site)].buildableTemplateIndices)
                {
                    if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                        continue;
                    const MilliFunds c = m_input.templates[static_cast<std::size_t>(ti)].cost;
                    if (c <= curCost[k])
                        continue;
                    const CandidateScore sc = quotePurchase(site, ti, nextWave, baseForK, false);
                    const MilliFunds dU = sc.utility - curUtil[k];
                    const MilliFunds dC = c - curCost[k];
                    if (dU <= 0 || dC <= 0)
                        continue;
                    if (bestK < 0 ||
                        static_cast<__int128>(dU) * bestDC > static_cast<__int128>(bestDU) * dC ||
                        (static_cast<__int128>(dU) * bestDC == static_cast<__int128>(bestDU) * dC && dU > bestDU))
                    {
                        bestK = static_cast<int>(k);
                        bestTi = ti;
                        bestDC = dC;
                        bestDU = dU;
                        bestNewU = sc.utility;
                    }
                }
            }
            if (bestK < 0)
                break;
            const MilliFunds nextSpent = spent + bestDC;
            const MilliFunds lo = std::max(spent, nextIncome);
            const MilliFunds hi = std::min(nextSpent, nextFunds);
            if (hi > lo)
            {
                tailGain += static_cast<MilliFunds>(
                    (static_cast<__int128>(hi - lo) * bestDU) / bestDC);
            }
            if (nextSpent >= nextFunds)
                break;
            const std::size_t bk = static_cast<std::size_t>(bestK);
            curTmpl[bk] = bestTi;
            curCost[bk] = m_input.templates[static_cast<std::size_t>(bestTi)].cost;
            curUtil[bk] = bestNewU;
            curState = replayWithout(siteCount);
            spent = nextSpent;
        }
        return tailGain;
    }

    MilliFunds UnifiedProductionModel::evaluateTomorrowBest(std::span<const int> allOwnSites, MilliFunds tomorrowFunds,
                                const std::vector<double> & coverage,
                                const std::vector<std::int32_t> & claimedTurns,
                                MilliFunds friendlyDirectCapital,
                                std::int32_t friendlyDirectVehicles,
                                std::int32_t friendlyCombatCount,
                                ScreenInventory screens,
                                std::int32_t friendlyIndirectCount,
                                std::int32_t friendlyCapperCount,
                                MilliFunds friendlyAntiAirCapital,
                                std::int32_t startWave,
                                const std::vector<std::int32_t> & threatStopTurns,
                                std::optional<NavalState> navalState) const
    {
        if (allOwnSites.empty() || startWave <= 0 ||
            startWave > UNIFIED_PROD_FUTURE_WAVES || startWave >= m_input.horizonTurns - 1)
            return 0;
        const std::vector<std::int32_t> initStopTurns = threatStopTurns.size() == m_input.enemies.size()
            ? threatStopTurns
            : std::vector<std::int32_t>(m_input.enemies.size(), m_input.horizonTurns);
        const MilliFunds waveFunds = std::max<MilliFunds>(0, tomorrowFunds);
        const MilliFunds initAntiAir =
            friendlyAntiAirCapital >= 0 ? friendlyAntiAirCapital : m_input.friendlyAntiAirCapital;
        const NavalState initNaval = navalState.has_value() ? *navalState : initialNavalState();
        TomorrowCacheKey cacheKey;
        cacheKey.startWave = startWave;
        cacheKey.siteCount = static_cast<std::int32_t>(allOwnSites.size());
        cacheKey.firstSite = allOwnSites.front();
        cacheKey.tomorrowFunds = waveFunds;
        cacheKey.directCapital = friendlyDirectCapital;
        cacheKey.directVehicles = friendlyDirectVehicles;
        cacheKey.combatCount =
            (friendlyDirectCapital > 0 || friendlyCombatCount > 0 || m_input.totalFriendlyCombatCapital > 0) ? 1 : 0;
        cacheKey.screenBodies = screens.additionalBodies;
        cacheKey.screenVehicles = screens.assignedVehicles;
        cacheKey.indirectCount = friendlyIndirectCount;
        cacheKey.capperCount = 0;
        cacheKey.antiAirCapital = initAntiAir;
        cacheKey.naval = initNaval;
        cacheKey.quantizedCoverage.reserve(coverage.size());
        for (const double c : coverage)
            cacheKey.quantizedCoverage.push_back(static_cast<std::int32_t>(std::llround(c * UNIFIED_PROD_COVERAGE_CACHE_SCALE)));
        cacheKey.claims = claimedTurns;
        cacheKey.threatStopTurns = initStopTurns;
        if (m_fast)
        {
            if (const auto it = m_fast->tomorrowCache.find(cacheKey); it != m_fast->tomorrowCache.end())
                return it->second;
        }
        else if (const auto it = m_tomorrowCache.find(cacheKey); it != m_tomorrowCache.end())
        {
            return it->second;
        }

        // Roll continuation across waves startWave..UNIFIED_PROD_FUTURE_WAVES with scheduled capture income.
        const GreedyTurnOutcome out = (waveFunds > 0)
            ? evaluateSingleTurnGreedy(
                  allOwnSites, waveFunds, startWave, coverage, claimedTurns,
                  friendlyDirectCapital, friendlyDirectVehicles, friendlyCombatCount,
                  screens, friendlyIndirectCount, friendlyCapperCount, initAntiAir,
                  startWave == 1, initStopTurns, initNaval)
            : GreedyTurnOutcome{0, 0, coverage, claimedTurns, friendlyDirectCapital,
                                friendlyDirectVehicles, friendlyCombatCount, screens,
                                friendlyIndirectCount, friendlyCapperCount, initAntiAir,
                                initStopTurns, initNaval};
        MilliFunds totalFuture = out.utility;
        const std::int32_t nextWave = startWave + 1;
        if (nextWave < m_input.horizonTurns - 1)
        {
            const MilliFunds maxCost = m_fast ? m_fast->maxOwnBuildableCost : 0;
            const MilliFunds nextIncome = scheduledIncomeForWave(nextWave, out.claims);
            const bool horizonSaturated =
                out.utility == 0 && ((maxCost > 0 && waveFunds >= maxCost) || nextIncome <= 0);
            if (!horizonSaturated)
            {
                const MilliFunds nextFunds = std::max<MilliFunds>(0, out.remainingFunds + nextIncome);
                if (nextWave <= UNIFIED_PROD_FUTURE_WAVES)
                {
                    totalFuture += evaluateTomorrowBest(
                        allOwnSites, nextFunds, out.coverage, out.claims,
                        out.directCapital, out.directVehicles, out.combatCount,
                        out.screens, out.indirectCount, out.capperCount, out.antiAirCapital,
                        nextWave, out.threatStopTurns, out.naval);
                }
                else if (out.remainingFunds > 0 && nextFunds > 0)
                {
                    totalFuture += evaluateWaveCarryoverLp(allOwnSites, out, nextWave);
                }
            }
        }
        if (m_fast)
            m_fast->tomorrowCache.emplace(std::move(cacheKey), totalFuture);
        else
            m_tomorrowCache.emplace(std::move(cacheKey), totalFuture);
        return totalFuture;
    }

    UnifiedProductionModel::GreedyTurnOutcome UnifiedProductionModel::initialProductionState(MilliFunds funds, const std::vector<double> & coverage,
                                        const std::vector<std::int32_t> & claims) const
    {
        return {0, funds, coverage, claims, m_input.friendlyDirectCapital, effectiveDirectVehicles(),
                m_input.friendlyCombatUnitCount, initialScreens(), m_input.friendlyIndirectCount,
                m_input.friendlyCapperCount, m_input.friendlyAntiAirCapital,
                std::vector<std::int32_t>(m_input.enemies.size(), m_input.horizonTurns),
                initialNavalState()};
    }

    MilliFunds UnifiedProductionModel::tomorrowAfter(std::span<const int> sites, const GreedyTurnOutcome & state) const
    {
        return evaluateTomorrowBest(sites,
            std::max<MilliFunds>(0, state.remainingFunds + scheduledIncomeForWave(1, state.claims) - m_input.nextTurnRepairBill),
            state.coverage, state.claims, state.directCapital, state.directVehicles, state.combatCount,
            state.screens, state.indirectCount, state.capperCount, state.antiAirCapital,
            1, state.threatStopTurns, state.naval);
    }

    ProductionBuildOrder UnifiedProductionModel::purchaseOrder(int site, const CandidateScore & sc) const
    {
        return {.tile = m_input.sites[site].tile, .unitId = m_input.templates[sc.templateIndex].unitId,
                .templateIndex = sc.templateIndex, .cost = sc.cost, .survivingCapital = sc.survivingCapital, .utility = sc.utility,
                .capperGain = sc.capperGain, .combatGain = sc.combatGain, .transportGain = sc.transportGain, .arrivalTurns = sc.arrivalTurns};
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
                const MilliFunds cost = m_input.templates[ti].cost;
                if (cost <= 0 || cost > funds)
                    continue;
                for (const auto & [spent, ways] : counts)
                {
                    if (spent > funds - cost)
                        break;
                    total += ways;
                    if (total > UNIFIED_PROD_EXHAUSTIVE_PLAN_LIMIT)
                        return false;
                    next[spent + cost] += ways;
                }
            }
            counts = std::move(next);
        }
        return true;
    }

    void UnifiedProductionModel::searchExactToday(std::span<const int> sites, std::span<const int> futureSites,
                      MilliFunds funds, const std::vector<double> & coverage,
                      const std::vector<std::int32_t> & claims, ProductionPlan & best, bool exhaustive) const
    {
        std::vector<ProductionBuildOrder> orders;
        std::vector<std::pair<int, int>> orderSiteTmpl;
        const GreedyTurnOutcome rootState = initialProductionState(funds, coverage, claims);
        const auto considerLeaf = [&](const GreedyTurnOutcome & leafState,
                                      const std::vector<ProductionBuildOrder> & leafOrders) {
            const MilliFunds tomorrow = tomorrowAfter(futureSites, leafState);
            const MilliFunds total = leafState.utility + tomorrow;
            if (std::tie(total, leafState.utility) > std::tie(best.totalValue, best.todayUtility))
            {
                best.orders = leafOrders;
                best.totalValue = total;
                best.todayUtility = leafState.utility;
                best.tomorrowUtility = tomorrow;
                best.remainingFunds = leafState.remainingFunds;
                best.spentFunds = funds - leafState.remainingFunds;
            }
        };
        const auto visit = [&](auto & self, std::size_t pos, const GreedyTurnOutcome & state) -> void {
            pumpUiEventsIfDue();
            if (pos == sites.size())
            {
                if (orders.empty()) return; // The common SAVE baseline already priced this leaf.
                considerLeaf(state, orders);
                // Simultaneous-spawn canonicalization: prevent a farther capper from losing its combat/screen fallback when a closer capper overrides its claim.
                int capperOrders = 0;
                for (const auto & [sIdx, tIdx] : orderSiteTmpl)
                    if (m_input.templates[static_cast<std::size_t>(tIdx)].canCapture)
                        ++capperOrders;
                if (capperOrders >= 2)
                {
                    std::vector<std::size_t> perm(orderSiteTmpl.size());
                    for (std::size_t i = 0; i < perm.size(); ++i)
                        perm[i] = i;
                    std::ranges::sort(perm, [&](std::size_t a, std::size_t b) {
                        const bool capA = m_input.templates[static_cast<std::size_t>(orderSiteTmpl[a].second)].canCapture;
                        const bool capB = m_input.templates[static_cast<std::size_t>(orderSiteTmpl[b].second)].canCapture;
                        const std::int32_t arrA = capA ? siteMinCaptureArrival(orderSiteTmpl[a].first) : 0;
                        const std::int32_t arrB = capB ? siteMinCaptureArrival(orderSiteTmpl[b].first) : 0;
                        return std::tuple{capA ? 1 : 0, arrA, a} < std::tuple{capB ? 1 : 0, arrB, b};
                    });
                    bool differs = false;
                    for (std::size_t i = 0; i < perm.size(); ++i)
                        if (perm[i] != i) { differs = true; break; }
                    if (differs)
                    {
                        GreedyTurnOutcome canonState = rootState;
                        std::vector<ProductionBuildOrder> canonOrders;
                        canonOrders.reserve(perm.size());
                        bool allValid = true;
                        for (const std::size_t idx : perm)
                        {
                            const auto [sIdx, tIdx] = orderSiteTmpl[idx];
                            const auto sc = quotePurchase(sIdx, tIdx, 0, canonState, true);
                            if (sc.utility <= 0) { allValid = false; break; }
                            advancePurchase(canonState, sc);
                            canonOrders.push_back(purchaseOrder(sIdx, sc));
                        }
                        if (allValid)
                            considerLeaf(canonState, canonOrders);
                    }
                }
                return;
            }
            self(self, pos + 1, state);
            const int site = sites[pos];
            if (exhaustive)
            {
                for (const int ti : m_input.sites[site].buildableTemplateIndices)
                {
                    if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()) ||
                        m_input.templates[ti].cost <= 0 || m_input.templates[ti].cost > state.remainingFunds)
                        continue;
                    auto next = state;
                    const auto sc = quotePurchase(site, ti, 0, next, true);
                    if (sc.utility <= 0)
                        continue;
                    advancePurchase(next, sc);
                    orders.push_back(purchaseOrder(site, sc));
                    orderSiteTmpl.emplace_back(site, ti);
                    self(self, pos + 1, next);
                    orderSiteTmpl.pop_back();
                    orders.pop_back();
                }
            }
            else
            {
                // Score once per site/template and reuse non-capper CandidateScore instead of re-scoring on commit.
                const auto & siteInfo = m_input.sites[static_cast<std::size_t>(site)];
                std::vector<CandidateScore> scored;
                scored.reserve(siteInfo.buildableTemplateIndices.size());
                std::vector<std::int32_t> scratchClaims = state.claims;
                for (const int ti : siteInfo.buildableTemplateIndices)
                {
                    if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                        continue;
                    if (m_input.templates[static_cast<std::size_t>(ti)].cost > state.remainingFunds)
                        continue;
                    const auto sc = scoreSiteTemplate(
                        site, ti, 0, state.coverage, scratchClaims, state.directCapital,
                        state.directVehicles, state.combatCount, state.screens,
                        state.indirectCount, state.capperCount, false, state.antiAirCapital,
                        state.threatStopTurns, &state.naval);
                    if (sc.utility > 0)
                        scored.push_back(sc);
                }
                const auto combined = FastCache::selectParetoFrontier(scored, m_input.templates);
                for (const auto & preSc : combined)
                {
                    const int ti = preSc.templateIndex;
                    if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()) ||
                        m_input.templates[ti].cost <= 0 || m_input.templates[ti].cost > state.remainingFunds)
                        continue;
                    auto next = state;
                    if (m_input.templates[static_cast<std::size_t>(ti)].canCapture ||
                        m_input.templates[static_cast<std::size_t>(ti)].isTransporter)
                    {
                        const auto sc = quotePurchase(site, ti, 0, next, true);
                        if (sc.utility <= 0) continue;
                        advancePurchase(next, sc);
                        orders.push_back(purchaseOrder(site, sc));
                    }
                    else
                    {
                        advancePurchase(next, preSc);
                        orders.push_back(purchaseOrder(site, preSc));
                    }
                    orderSiteTmpl.emplace_back(site, ti);
                    self(self, pos + 1, next);
                    orderSiteTmpl.pop_back();
                    orders.pop_back();
                }
            }
        };
        visit(visit, 0, rootState);
    }

    [[gnu::noinline]] void UnifiedProductionModel::searchGreedyWithBigAlternatives(std::span<const int> sites, std::span<const int> futureSites,
                                     MilliFunds funds, const std::vector<double> & coverage,
                                     const std::vector<std::int32_t> & claims, ProductionPlan & best) const
    {
        using Assignment = std::vector<int>;
        using Rank = std::pair<MilliFunds, MilliFunds>; // total, then today's utility (existing tie-break)
        const Assignment empty(sites.size(), -1);
        Assignment bestChoices = empty;
        Rank bestRank{best.totalValue, best.todayUtility};
        std::map<Assignment, Rank> priced{{empty, bestRank}};
        const auto initial = initialProductionState(funds, coverage, claims);
        const auto replay = [&](const Assignment & choices, std::vector<ProductionBuildOrder> * orders = nullptr,
                                bool * hadZeroUtility = nullptr) {
            auto state = initial;
            if (hadZeroUtility) *hadZeroUtility = false;
            for (std::size_t pos = 0; pos < sites.size(); ++pos)
            {
                if (choices[pos] < 0) continue;
                const auto sc = quotePurchase(sites[pos], choices[pos], 0, state, true);
                if (sc.utility <= 0 && hadZeroUtility)
                    *hadZeroUtility = true;
                advancePurchase(state, sc);
                if (orders) orders->push_back(purchaseOrder(sites[pos], sc));
            }
            return state;
        };
        // Every seed and every challenger is priced in the same site order from the unchanged board.
        const auto price = [&](const Assignment & choices) {
            if (const auto it = priced.find(choices); it != priced.end()) return it->second;
            pumpUiEventsIfDue();
            bool hadZero = false;
            const auto state = replay(choices, nullptr, &hadZero);
            if (hadZero)
            {
                const Rank invalid{-1, -1};
                priced.emplace(choices, invalid);
                return invalid;
            }
            const Rank rank{state.utility + tomorrowAfter(futureSites, state), state.utility};
            priced.emplace(choices, rank);
            if (rank > bestRank)
            {
                bestRank = rank;
                bestChoices = choices;
            }
            return rank;
        };
        const auto options = [&](std::size_t pos, MilliFunds budget, const GreedyTurnOutcome & state) {
            return paretoTemplatesForSite(
                sites[pos], budget, 0, state.coverage, state.claims, state.directCapital,
                state.directVehicles, state.combatCount, state.screens, state.indirectCount,
                state.capperCount, state.antiAirCapital, state.threatStopTurns, &state.naval);
        };
        struct Addition { std::size_t pos; int ti; double key; MilliFunds utility; };
        const auto pack = [&](Assignment choices, bool byRaw) {
            Rank incumbent = price(choices);
            for (;;)
            {
                auto state = replay(choices);
                std::vector<Addition> additions;
                for (std::size_t pos = 0; pos < sites.size(); ++pos)
                {
                    if (choices[pos] >= 0) continue;
                    for (const int ti : options(pos, state.remainingFunds, state))
                    {
                        const auto sc = quotePurchase(sites[pos], ti, 0, state, false);
                        if (sc.utility <= 0) continue;
                        const double key = byRaw ? static_cast<double>(sc.utility) :
                            static_cast<double>(sc.utility) / static_cast<double>(sc.cost);
                        additions.push_back({pos, ti, key, sc.utility});
                    }
                }
                std::stable_sort(additions.begin(), additions.end(), [](const Addition & a, const Addition & b) {
                    return std::tie(a.key, a.utility) > std::tie(b.key, b.utility);
                });
                bool added = false;
                for (const auto & add : additions)
                {
                    choices[add.pos] = add.ti;
                    const Rank take = price(choices);
                    if (take > incumbent)
                    {
                        incumbent = take;
                        added = true;
                        break;
                    }
                    choices[add.pos] = -1;
                }
                if (!added) return;
            }
        };
        pack(empty, false);
        pack(empty, true);
        for (std::size_t pos = 0; pos < sites.size(); ++pos)
        {
            auto state = initial;
            int top = -1;
            MilliFunds gain = 0;
            for (const int ti : options(pos, funds, state))
            {
                const auto sc = quotePurchase(sites[pos], ti, 0, state, false);
                if (sc.utility > gain) { top = ti; gain = sc.utility; }
            }
            if (top >= 0)
            {
                auto seed = empty;
                seed[pos] = top;
                pack(seed, false);
                pack(seed, true);
            }
        }
        const auto cost = [&](int ti) -> MilliFunds { return ti < 0 ? 0 : m_input.templates[ti].cost; };
        for (int pass = 0; pass < UNIFIED_PROD_GREEDY_SWAP_PASSES; ++pass)
        {
            const Assignment start = bestChoices;
            for (std::size_t pos = 0; pos < sites.size(); ++pos)
            {
                const Assignment base = bestChoices;
                const auto state = replay(base);
                const MilliFunds oldCost = cost(base[pos]);
                auto alternatives = options(pos, state.remainingFunds + oldCost, state);
                alternatives.push_back(-1);
                for (const int ti : alternatives)
                {
                    if (ti == base[pos]) continue;
                    auto trial = base;
                    trial[pos] = ti;
                    price(trial);
                    if (cost(ti) >= oldCost) continue;
                    // Reinvest the released cash at a second site even if downsizing alone loses.
                    const MilliFunds rem = state.remainingFunds + oldCost - cost(ti);
                    for (std::size_t other = 0; other < sites.size(); ++other)
                    {
                        if (other == pos) continue;
                        for (const int replacement : options(other, rem + cost(base[other]), state))
                        {
                            if (replacement == base[other]) continue;
                            trial[other] = replacement;
                            price(trial);
                        }
                        trial[other] = base[other];
                    }
                }
            }
            if (bestChoices == start) break;
        }
        best.orders.clear();
        const auto selected = replay(bestChoices, &best.orders);
        best.totalValue = bestRank.first;
        best.todayUtility = selected.utility;
        best.tomorrowUtility = best.totalValue - best.todayUtility;
        best.remainingFunds = selected.remainingFunds;
        best.spentFunds = funds - selected.remainingFunds;
    }
}
