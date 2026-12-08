#include "ai/coordinator/unifiedproduction_internal.h"
#include <bit>
#include <set>
#include <unordered_set>

namespace Coordinator
{
    namespace ProdInternal
    {
        MilliFunds exactSlotAssignmentUpperBound(std::size_t rowCount, std::size_t colCount,
                                                 std::span<const MilliFunds> rowMajorWeights,
                                                 SlotAssignmentScratch & scratch)
        {
            if (rowCount == 0 || colCount == 0 || rowMajorWeights.size() < rowCount * colCount)
                return 0;
            if (rowCount == 1)
            {
                MilliFunds best = 0;
                for (std::size_t c = 0; c < colCount; ++c)
                    best = std::max(best, rowMajorWeights[c]);
                return best;
            }
            MilliFunds maxW = 0;
            for (const MilliFunds w : rowMajorWeights)
                maxW = std::max(maxW, w);
            if (maxW <= 0)
                return 0;
            const std::size_t n = rowCount;
            const std::size_t m = std::max(rowCount, colCount);
            constexpr int SLOT_HUNGARIAN_INF_SHIFT = 2;
            constexpr MilliFunds SLOT_HUNGARIAN_INF =
                std::numeric_limits<MilliFunds>::max() >> SLOT_HUNGARIAN_INF_SHIFT;
            auto & u = scratch.u;
            auto & v = scratch.v;
            auto & p = scratch.p;
            auto & way = scratch.way;
            auto & minv = scratch.minv;
            auto & used = scratch.used;
            u.assign(n + 1, 0);
            v.assign(m + 1, 0);
            p.assign(m + 1, 0);
            way.assign(m + 1, 0);
            minv.resize(m + 1);
            used.resize(m + 1);
            for (std::size_t i = 1; i <= n; ++i)
            {
                p[0] = i;
                std::size_t j0 = 0;
                std::fill(minv.begin(), minv.end(), SLOT_HUNGARIAN_INF);
                std::fill(used.begin(), used.end(), 0);
                do
                {
                    used[j0] = 1;
                    const std::size_t i0 = p[j0];
                    const std::size_t i0Base = (i0 - 1) * colCount;
                    MilliFunds delta = SLOT_HUNGARIAN_INF;
                    std::size_t j1 = 0;
                    for (std::size_t j = 1; j <= m; ++j)
                    {
                        if (used[j] != 0)
                            continue;
                        const MilliFunds raw = (j <= colCount) ? rowMajorWeights[i0Base + (j - 1)] : 0;
                        const MilliFunds w = std::max<MilliFunds>(0, raw);
                        const MilliFunds cur = (maxW - w) - u[i0] - v[j];
                        if (cur < minv[j])
                        {
                            minv[j] = cur;
                            way[j] = j0;
                        }
                        if (minv[j] < delta)
                        {
                            delta = minv[j];
                            j1 = j;
                        }
                    }
                    for (std::size_t j = 0; j <= m; ++j)
                    {
                        if (used[j] != 0)
                        {
                            u[p[j]] += delta;
                            v[j] -= delta;
                        }
                        else
                        {
                            minv[j] -= delta;
                        }
                    }
                    j0 = j1;
                } while (p[j0] != 0);
                do
                {
                    const std::size_t j1 = way[j0];
                    p[j0] = p[j1];
                    j0 = j1;
                } while (j0 != 0);
            }
            __int128 total = 0;
            for (std::size_t j = 1; j <= colCount; ++j)
            {
                if (p[j] >= 1 && p[j] <= n)
                {
                    const MilliFunds w = rowMajorWeights[(p[j] - 1) * colCount + (j - 1)];
                    if (w > 0)
                        total += w;
                }
            }
            return static_cast<MilliFunds>(std::min<__int128>(total, std::numeric_limits<MilliFunds>::max()));
        }

        MilliFunds exactSlotAssignmentUpperBound(std::size_t rowCount, std::size_t colCount,
                                                 std::span<const MilliFunds> rowMajorWeights)
        {
            SlotAssignmentScratch scratch;
            return exactSlotAssignmentUpperBound(rowCount, colCount, rowMajorWeights, scratch);
        }
    } // namespace ProdInternal

    namespace
    {
        constexpr std::size_t DUMAS_WORD_BITS = 64;
        constexpr std::size_t DUMAS_MASK_BITS = 128;

        struct DumasMask
        {
            std::uint64_t lo{0};
            std::uint64_t hi{0};
            friend bool operator==(const DumasMask &, const DumasMask &) = default;
            void setBit(std::size_t idx) noexcept
            {
                if (idx < DUMAS_WORD_BITS)
                    lo |= (std::uint64_t{1} << idx);
                else if (idx < DUMAS_MASK_BITS)
                    hi |= (std::uint64_t{1} << (idx - DUMAS_WORD_BITS));
            }
            void clearBit(std::size_t idx) noexcept
            {
                if (idx < DUMAS_WORD_BITS)
                    lo &= ~(std::uint64_t{1} << idx);
                else if (idx < DUMAS_MASK_BITS)
                    hi &= ~(std::uint64_t{1} << (idx - DUMAS_WORD_BITS));
            }
        };

        struct DumasKey
        {
            DumasMask mask{};
            int cur{0};
            friend bool operator==(const DumasKey &, const DumasKey &) = default;
        };

        struct DumasKeyHash
        {
            std::size_t operator()(const DumasKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.mask.lo) * ProdInternal::PROD_HASH_MIX;
                ProdInternal::prodHashCombine(h, static_cast<std::size_t>(k.mask.hi));
                ProdInternal::prodHashCombine(h, static_cast<std::size_t>(k.cur));
                return h;
            }
        };

        struct WalkDomState
        {
            std::int32_t turn{0};
            MilliFunds gain{0};
            std::int32_t turnSum{0};
        };

        struct FerryDomState
        {
            std::int32_t turn{0};
            MilliFunds gain{0};
            std::int32_t fuel{0};
        };

        template <typename GainFn>
        MilliFunds solveTopSlotAssignmentBound(
            std::size_t remSteps, std::int32_t firstNext, std::int32_t stepTurns,
            std::span<const std::size_t> candIndices, const GainFn & gainAt,
            ProdInternal::SlotAssignmentScratch & scratch,
            MilliFunds pruneAtOrBelow = -1)
        {
            if (remSteps == 0 || candIndices.empty())
                return 0;
            if (remSteps == 1 || candIndices.size() == 1)
            {
                MilliFunds best = 0;
                for (const std::size_t idx : candIndices)
                    best = std::max(best, gainAt(idx, firstNext));
                return best;
            }
            if (pruneAtOrBelow >= 0)
            {
                auto & fastTop = scratch.fastTop;
                fastTop.clear();
                for (const std::size_t idx : candIndices)
                    fastTop.push_back(gainAt(idx, firstNext));
                const std::size_t takeFast = std::min(remSteps, fastTop.size());
                if (fastTop.size() > takeFast)
                {
                    std::nth_element(fastTop.begin(), fastTop.begin() + static_cast<std::ptrdiff_t>(takeFast),
                                     fastTop.end(), std::greater<MilliFunds>{});
                }
                __int128 fastSum = 0;
                for (std::size_t i = 0; i < takeFast; ++i)
                    fastSum += fastTop[i];
                const auto fastUb = static_cast<MilliFunds>(
                    std::min<__int128>(fastSum, std::numeric_limits<MilliFunds>::max()));
                if (fastUb <= pruneAtOrBelow)
                    return fastUb;
            }
            auto & cols = scratch.cols;
            cols.clear();
            if (candIndices.size() <= remSteps)
            {
                cols.assign(candIndices.begin(), candIndices.end());
            }
            else
            {
                // Deterministic tie-breaking keeps tied equal-income properties on the same remSteps columns across rows.
                auto & ranked = scratch.ranked;
                __int128 rowMaxSum = 0;
                std::size_t maxIdx = 0;
                for (const std::size_t idx : candIndices)
                    maxIdx = std::max(maxIdx, idx);
                if (scratch.colStamp.size() <= maxIdx)
                    scratch.colStamp.resize(maxIdx + 1, 0);
                ++scratch.colGen;
                if (scratch.colGen == 0)
                {
                    std::fill(scratch.colStamp.begin(), scratch.colStamp.end(), 0);
                    scratch.colGen = 1;
                }
                const std::uint32_t gen = scratch.colGen;
                for (std::size_t k = 0; k < remSteps; ++k)
                {
                    const std::int32_t tk = firstNext + static_cast<std::int32_t>(k) * stepTurns;
                    ranked.clear();
                    MilliFunds rowBest = 0;
                    for (const std::size_t idx : candIndices)
                    {
                        const MilliFunds g = gainAt(idx, tk);
                        if (g > 0)
                        {
                            rowBest = std::max(rowBest, g);
                            ranked.emplace_back(g, idx);
                        }
                    }
                    if (ranked.empty())
                        break;
                    rowMaxSum += rowBest;
                    const std::size_t take = std::min(remSteps, ranked.size());
                    if (ranked.size() > take)
                    {
                        std::nth_element(ranked.begin(), ranked.begin() + static_cast<std::ptrdiff_t>(take),
                                         ranked.end(), [](const auto & a, const auto & b) {
                                             return a.first != b.first ? (a.first > b.first) : (a.second < b.second);
                                         });
                    }
                    for (std::size_t i = 0; i < take; ++i)
                    {
                        const std::size_t idx = ranked[i].second;
                        if (scratch.colStamp[idx] != gen)
                        {
                            scratch.colStamp[idx] = gen;
                            cols.push_back(idx);
                        }
                    }
                }
                if (pruneAtOrBelow >= 0)
                {
                    const auto rowMaxUb = static_cast<MilliFunds>(
                        std::min<__int128>(rowMaxSum, std::numeric_limits<MilliFunds>::max()));
                    if (rowMaxUb <= pruneAtOrBelow)
                        return rowMaxUb;
                }
            }
            if (cols.empty())
                return 0;
            auto & weights = scratch.weights;
            weights.assign(remSteps * cols.size(), 0);
            for (std::size_t k = 0; k < remSteps; ++k)
            {
                const std::int32_t tk = firstNext + static_cast<std::int32_t>(k) * stepTurns;
                for (std::size_t c = 0; c < cols.size(); ++c)
                    weights[k * cols.size() + c] = gainAt(cols[c], tk);
            }
            return ProdInternal::exactSlotAssignmentUpperBound(remSteps, cols.size(), weights, scratch);
        }
        using Access = UnifiedProductionInternalAccess;
        using FastCache = Access::FastCache;
        using DynamicSnapshot = Access::DynamicSnapshot;
        using TransportSiteData = Access::TransportSiteData;
        using CandidateScore = Access::CandidateScore;
        using CachedTemplateScore = Access::CachedTemplateScore;
        using CachedE0Outcome = Access::CachedE0Outcome;
        using ProductionSearchState = Access::ProductionSearchState;
        using SmallClaimedCoverage = Access::SmallClaimedCoverage;

        MilliFunds rolePropertyStreamValue(const UnifiedProductionModel & model, std::size_t pi,
                                         std::int32_t ownTurn, bool includeHq)
        {
            const auto & input = Access::input(model);
            if (pi >= input.properties.size() || ownTurn >= input.horizonTurns || input.properties[pi].blocked)
                return 0;
            const auto & prop = input.properties[pi];
            MilliFunds v = Access::propertyStreamValue(model, prop, ownTurn);
            if (!includeHq && prop.hqEliminationValue > 0 && input.horizonTurns > 0)
                v -= (prop.hqEliminationValue * static_cast<MilliFunds>(input.horizonTurns - ownTurn)) / input.horizonTurns;
            return std::max<MilliFunds>(0, v);
        }

        std::ptrdiff_t firstFreeFerrySeat(const DynamicBitMask & seatState, std::ptrdiff_t slotStart, int slotCount,
                               bool bought = false) noexcept
        {
            if (bought && !seatState.test(static_cast<std::size_t>(slotStart - 1)))
                return -1;
            for (int k = 0; k < slotCount; ++k)
            {
                const std::size_t bit = static_cast<std::size_t>(slotStart) + static_cast<std::size_t>(k);
                if (!seatState.test(bit))
                    return static_cast<std::ptrdiff_t>(bit);
            }
            return -1;
        }

        bool enemyDefendsPropertyFallback(const UnifiedProductionModel & model, const ProductionCapturableProperty & prop)
        {
            if (prop.owner != OwnerSign::Enemy)
                return false;
            const auto & input = Access::input(model);
            for (std::size_t ei = 0; ei < input.enemies.size(); ++ei)
            {
                const auto & e = input.enemies[ei];
                if (e.hp <= 0.0 || e.isProjected || e.tile == INVALID_TILE)
                    continue;
                if (e.tile == prop.tile)
                    return true;
                if (!e.canCapture && e.replacementCost > 0 && Access::enemyAttackTurnsToTile(model, ei, prop.tile) <= 1)
                    return true;
            }
            return false;
        }

        bool enemyContestsNeutralFallback(const UnifiedProductionModel & model, const ProductionCapturableProperty & prop,
                                          std::span<const double> coverage)
        {
            if (prop.owner != OwnerSign::Neutral)
                return false;
            const auto & input = Access::input(model);
            for (std::size_t ei = 0; ei < input.enemies.size(); ++ei)
            {
                const auto & e = input.enemies[ei];
                if (e.hp <= 0.0 || e.isProjected || e.tile == INVALID_TILE)
                    continue;
                if (ei < coverage.size() && coverage[ei] >= 1.0)
                    continue;
                if (e.tile == prop.tile || Access::enemyAttackTurnsToTile(model, ei, prop.tile) <= 1)
                    return true;
            }
            return false;
        }

        struct CapperWalkDomain
        {
            std::span<const std::int32_t> minimumCosts;
            std::int64_t lastMovementTurn;
            std::int64_t captureTurns;
            std::int64_t movementPoints;

            bool includes(std::size_t property, bool singleTurnActivation) const
            {
                const auto availableTurns = lastMovementTurn - (singleTurnActivation ? 0 : captureTurns);
                if (availableTurns < 1)
                    return false;
                if (property >= minimumCosts.size())
                    return true;
                const auto cost = minimumCosts[property];
                // Even a route with perfect movement-point packing must pay at
                // least the cheapest terrain cost from the spawn to the property.
                return cost == std::numeric_limits<std::int32_t>::max() || cost <= availableTurns * movementPoints;
            }
        };

        CapperWalkDomain capperWalkDomain(const UnifiedProductionModel & model, int siteIdx,
                                         int tmplIdx, std::int32_t spawnTurn, std::int32_t capTurns)
        {
            const auto & input = Access::input(model);
            const auto & tmpl = input.templates[static_cast<std::size_t>(tmplIdx)];
            const auto * fast = Access::fastPtr(model);
            std::span<const std::int32_t> costs;
            if (fast != nullptr && fast->hasFreshCapperTerrain && tmpl.gridId >= 0)
            {
                const auto gridIdx = static_cast<std::size_t>(tmpl.gridId);
                if (gridIdx < input.grids.size() && gridIdx < fast->sc->siteToPropByGrid.size() &&
                    input.grids[gridIdx].width() == input.width && input.grids[gridIdx].height() == input.height)
                {
                    const auto & bySite = fast->sc->siteToPropByGrid[gridIdx];
                    if (siteIdx >= 0 && static_cast<std::size_t>(siteIdx) < bySite.size())
                        costs = bySite[static_cast<std::size_t>(siteIdx)];
                }
            }
            return {costs, static_cast<std::int64_t>(input.horizonTurns) - 1 - spawnTurn,
                    capTurns, Access::templateMovePointsFor(model, tmplIdx, spawnTurn)};
        }

        struct CapPropMeta
        {
            int p{-1};
            std::int32_t clearTurns{0};
            std::int32_t minDoomFinish{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::int32_t baseClaim{0};
            bool hqBlocked{false};
            MilliFunds baseVal{0};
        };

        struct CapperDoomThreat
        {
            std::size_t enemyIdx{0};
            double remShare{0.0};
        };

        constexpr std::size_t CAPPER_DOOM_HP_BITS = 4;
        constexpr double CAPPER_DOOM_HP_EPS = 1e-9;

        bool capperPreventedByEnemyOnProp(
            const UnifiedProductionModel & model,
            const ProductionUnitTemplate & tmpl,
            const ProductionCapturableProperty & prop,
            std::size_t ei,
            double remShare,
            std::int32_t horizon)
        {
            const auto & input = Access::input(model);
            const auto & e = input.enemies[ei];
            const double eStrike = (ei < tmpl.enemyFirstStrikeVsMe.size() && Access::enemyCanStrikeTemplate(model, tmpl, ei, e))
                ? tmpl.enemyFirstStrikeVsMe[ei] : 0.0;
            if (eStrike <= 0.0 || remShare <= 0.0)
                return false;
            const std::int32_t origSteps = static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP);
            const std::int32_t effEnemySteps = std::clamp<std::int32_t>(
                static_cast<std::int32_t>(std::ceil(e.hp * remShare - CAPPER_DOOM_HP_EPS)), 0, origSteps);
            if (effEnemySteps <= 0)
                return false;
            const double effEnemyHp = static_cast<double>(effEnemySteps);
            if (prop.singleTurnStepActivate)
                return eStrike * (effEnemyHp / UNIFIED_PROD_FULL_HP) >= UNIFIED_PROD_PERCENT_SCALE;
            const std::int32_t capPts = std::max<std::int32_t>(1, input.capturePointsToCapture);
            const std::int32_t origRate = std::max<std::int32_t>(1, tmpl.captureRate);
            double curHp = UNIFIED_PROD_FULL_HP;
            std::int32_t carried = origRate;
            if (carried >= capPts)
                return false;
            const std::int32_t defStars = std::max<std::int32_t>(0, prop.defenseStars);
            for (std::int32_t step = 0; step < horizon; ++step)
            {
                const double defFactor = Access::modelUnitDefenseFactor(model, tmpl, defStars, curHp);
                const double hitHp = (eStrike * (effEnemyHp / UNIFIED_PROD_FULL_HP) * defFactor) /
                    UNIFIED_PROD_HP_PERCENT_PER_STEP;
                curHp -= hitHp;
                if (curHp <= CAPPER_DOOM_HP_EPS)
                    return true;
                const std::int32_t remSteps = std::clamp<std::int32_t>(
                    static_cast<std::int32_t>(std::ceil(curHp - CAPPER_DOOM_HP_EPS)), 1, origSteps);
                const std::int32_t nextRate = origRate == origSteps
                    ? remSteps
                    : static_cast<std::int32_t>((static_cast<std::int64_t>(origRate) * remSteps) / origSteps);
                carried += std::max<std::int32_t>(1, nextRate);
                if (carried >= capPts)
                    return false;
            }
            return true;
        }

        void appendCapPropMeta(
            const UnifiedProductionModel & model, int p,
            const ProductionUnitTemplate & tmpl,
            std::int32_t startTurn, std::int32_t capTurns, std::int32_t horizon,
            const CapperWalkDomain & walkDomain,
            bool hasCombatPresence, std::span<const std::int32_t> claims, std::span<const double> coverage,
            std::span<const CapperDoomThreat> deadlyEnemies,
            std::vector<CapPropMeta> & metas, bool & anySingleTurnProp)
        {
            const auto & input = Access::input(model);
            const auto * fastPtr = Access::fastPtr(model);
            const auto & prop = input.properties[static_cast<std::size_t>(p)];
            if (prop.blocked || !(prop.owner == OwnerSign::Neutral || (hasCombatPresence && prop.owner == OwnerSign::Enemy)))
                return;
            const std::int32_t bc = claims[static_cast<std::size_t>(p)];
            const std::int32_t pCapT = prop.singleTurnStepActivate ? 1 : capTurns;
            if (bc <= startTurn + pCapT - 1)
                return;
            if (prop.singleTurnStepActivate)
                anySingleTurnProp = true;
            if (!walkDomain.includes(static_cast<std::size_t>(p), prop.singleTurnStepActivate))
                return;
            const bool enemyDefendsProp =
                (fastPtr != nullptr && static_cast<std::size_t>(p) < fastPtr->enemyDefendsProp.size())
                ? (fastPtr->enemyDefendsProp[static_cast<std::size_t>(p)] != 0)
                : enemyDefendsPropertyFallback(model, prop);
            // Neutral contest clears only when the specific enemy threat at this property is covered.
            bool enemyContestsNeutral = false;
            if (fastPtr != nullptr && static_cast<std::size_t>(p) < fastPtr->enemyContestingNeutralPropEnemies.size())
            {
                for (const std::size_t ei : fastPtr->enemyContestingNeutralPropEnemies[static_cast<std::size_t>(p)])
                {
                    if (ei >= coverage.size() || coverage[ei] < 1.0)
                    {
                        enemyContestsNeutral = true;
                        break;
                    }
                }
            }
            else
            {
                enemyContestsNeutral = enemyContestsNeutralFallback(model, prop, coverage);
            }
            std::int32_t minDoom = UNIFIED_PROD_UNREACHABLE_TURNS;
            for (const CapperDoomThreat & threat : deadlyEnemies)
            {
                const auto & e = input.enemies[threat.enemyIdx];
                const std::int32_t atkT = (e.tile == prop.tile) ? 0 : Access::enemyAttackTurnsToTile(model, threat.enemyIdx, prop.tile);
                if (atkT >= minDoom)
                    continue;
                if (capperPreventedByEnemyOnProp(model, tmpl, prop, threat.enemyIdx, threat.remShare, horizon))
                    minDoom = atkT;
            }
            const bool hqBlk = Access::isPropHqBlocked(model, static_cast<std::size_t>(p), coverage);
            metas.push_back(CapPropMeta{
                p, (enemyDefendsProp || enemyContestsNeutral) ? 1 : 0, minDoom, bc, hqBlk,
                rolePropertyStreamValue(model, static_cast<std::size_t>(p), bc, !hqBlk)});
        }

        struct StepCand
        {
            std::size_t mi{0};
            std::int32_t ownTurn{0};
            std::int32_t nextTurn{0};
            MilliFunds gain{0};
        };

        struct WalkChainCtx
        {
            const UnifiedProductionModel & model;
            const ProductionModelInput & input;
            int siteIdx{0};
            const ProductionUnitTemplate & moveTmpl;
            std::int32_t horizon{0};
            std::int32_t capTurns{1};
            std::int32_t minStepTurns{1};
            bool anySingleTurnProp{false};
            const std::vector<CapPropMeta> & metas;
            std::vector<std::uint8_t> & visited;
            std::vector<std::pair<int, std::int32_t>> & curChain;
            std::vector<std::pair<int, std::int32_t>> & bestChain;
            std::vector<std::vector<StepCand>> & stepsByDepth;
            MilliFunds & totalGain;
            std::int32_t & bestTurnSum;
            DumasMask visMask{};
            std::unordered_map<DumasKey, std::vector<WalkDomState>, DumasKeyHash> domTable;
            ProdInternal::SlotAssignmentScratch slotScratch;
        };

        std::int32_t capPropTurns(const ProductionCapturableProperty & pr, std::int32_t capTurns) noexcept
        {
            return pr.singleTurnStepActivate ? 1 : capTurns;
        }

        MilliFunds walkChainGainAt(const WalkChainCtx & ctx, std::size_t mi, std::int32_t t)
        {
            if (t >= ctx.metas[mi].baseClaim || t >= ctx.horizon)
                return 0;
            const MilliFunds av = rolePropertyStreamValue(
                ctx.model, static_cast<std::size_t>(ctx.metas[mi].p), t, !ctx.metas[mi].hqBlocked);
            return av > ctx.metas[mi].baseVal ? (av - ctx.metas[mi].baseVal) : 0;
        }

        MilliFunds walkChainTailUpperBound(WalkChainCtx & ctx, std::int32_t nextTurn, MilliFunds pruneAtOrBelow)
        {
            const std::int32_t firstNext = nextTurn + (ctx.anySingleTurnProp ? 0 : ctx.minStepTurns);
            if (firstNext >= ctx.horizon)
                return 0;
            const std::int32_t remSteps =
                (ctx.horizon - 1 - nextTurn) / ctx.minStepTurns + (ctx.anySingleTurnProp ? 1 : 0);
            if (remSteps <= 0)
                return 0;
            const std::size_t mCnt = ctx.metas.size();
            auto & active = ctx.slotScratch.active;
            active.clear();
            for (std::size_t mi = 0; mi < mCnt; ++mi)
            {
                if (ctx.visited[mi] == 0 && walkChainGainAt(ctx, mi, firstNext) > 0)
                    active.push_back(mi);
            }
            return solveTopSlotAssignmentBound(
                static_cast<std::size_t>(remSteps), firstNext, ctx.minStepTurns, active,
                [&](std::size_t mi, std::int32_t t) { return walkChainGainAt(ctx, mi, t); },
                ctx.slotScratch, pruneAtOrBelow);
        }

        bool updateWalkDumasDominance(WalkChainCtx & ctx, int curProp, std::int32_t curTurn,
                                      MilliFunds accGain, std::int32_t accTurnSum)
        {
            auto & front = ctx.domTable[DumasKey{ctx.visMask, curProp}];
            for (const auto & e : front)
            {
                if (e.turn <= curTurn && (e.gain > accGain || (e.gain == accGain && e.turnSum <= accTurnSum)))
                    return true;
            }
            std::erase_if(front, [&](const WalkDomState & e) {
                return curTurn <= e.turn && (accGain > e.gain || (accGain == e.gain && accTurnSum <= e.turnSum));
            });
            front.push_back(WalkDomState{curTurn, accGain, accTurnSum});
            return false;
        }

        void searchWalkChain(WalkChainCtx & ctx, int curProp, std::int32_t curTurn,
                             MilliFunds accGain, std::int32_t accTurnSum, std::size_t depth)
        {
            const std::size_t mCnt = ctx.metas.size();
            if (depth >= 2 && mCnt <= DUMAS_MASK_BITS && !ctx.input.disableSearchBounds &&
                updateWalkDumasDominance(ctx, curProp, curTurn, accGain, accTurnSum))
            {
                return;
            }
            // Fast leaf when at most one capture fits before horizon: single O(mCnt) scan, zero allocation.
            if (curTurn + 2 * ctx.minStepTurns >= ctx.horizon)
            {
                std::size_t bestMi = mCnt;
                std::int32_t bestOwn = ctx.horizon;
                MilliFunds bestG = 0;
                for (std::size_t mi = 0; mi < mCnt; ++mi)
                {
                    if (ctx.visited[mi] != 0)
                        continue;
                    const auto & m = ctx.metas[mi];
                    const std::int32_t moveTurns = curProp < 0
                        ? Access::travelTurnsSiteToProp(ctx.model, ctx.siteIdx, m.p, ctx.moveTmpl)
                        : Access::travelTurnsPropToProp(ctx.model, curProp, m.p, ctx.moveTmpl);
                    if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    const std::int32_t arrivalTurn = curTurn + std::max<std::int32_t>(1, moveTurns) - 1 + m.clearTurns;
                    const auto & prop = ctx.input.properties[static_cast<std::size_t>(m.p)];
                    if (prop.owner == OwnerSign::Neutral && prop.enemyCapperTurn < UNIFIED_PROD_UNREACHABLE_TURNS &&
                        (prop.singleTurnStepActivate ? (prop.enemyCapperTurn <= arrivalTurn)
                                                     : (prop.enemyCapperTurn + 1 < arrivalTurn)))
                    {
                        continue;
                    }
                    const std::int32_t pCapT = capPropTurns(prop, ctx.capTurns);
                    const std::int32_t finishTurn = arrivalTurn + pCapT - 1;
                    if (finishTurn >= m.minDoomFinish)
                        continue;
                    const std::int32_t ownTurn = prop.singleTurnStepActivate ? arrivalTurn : (finishTurn + 1);
                    const MilliFunds g = walkChainGainAt(ctx, mi, ownTurn);
                    if (g > bestG || (g == bestG && g > 0 && ownTurn < bestOwn))
                    {
                        bestG = g;
                        bestOwn = ownTurn;
                        bestMi = mi;
                    }
                }
                if (bestMi < mCnt && bestG > 0)
                {
                    const MilliFunds nextAcc = accGain + bestG;
                    const std::int32_t nextTurnSum = accTurnSum + bestOwn;
                    if (nextAcc > ctx.totalGain || (nextAcc == ctx.totalGain && nextTurnSum < ctx.bestTurnSum))
                    {
                        ctx.totalGain = nextAcc;
                        ctx.bestTurnSum = nextTurnSum;
                        ctx.bestChain = ctx.curChain;
                        ctx.bestChain.emplace_back(ctx.metas[bestMi].p, bestOwn);
                    }
                }
                else if (accGain > ctx.totalGain ||
                         (accGain == ctx.totalGain && accGain > 0 && accTurnSum < ctx.bestTurnSum))
                {
                    ctx.totalGain = accGain;
                    ctx.bestTurnSum = accTurnSum;
                    ctx.bestChain = ctx.curChain;
                }
                return;
            }
            if (depth >= ctx.stepsByDepth.size())
                return;
            auto & steps = ctx.stepsByDepth[depth];
            steps.clear();
            for (std::size_t mi = 0; mi < mCnt; ++mi)
            {
                if (ctx.visited[mi] != 0)
                    continue;
                const auto & m = ctx.metas[mi];
                const std::int32_t moveTurns = curProp < 0
                    ? Access::travelTurnsSiteToProp(ctx.model, ctx.siteIdx, m.p, ctx.moveTmpl)
                    : Access::travelTurnsPropToProp(ctx.model, curProp, m.p, ctx.moveTmpl);
                if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    continue;
                const std::int32_t arrivalTurn = curTurn + std::max<std::int32_t>(1, moveTurns) - 1 + m.clearTurns;
                const auto & prop = ctx.input.properties[static_cast<std::size_t>(m.p)];
                if (prop.owner == OwnerSign::Neutral && prop.enemyCapperTurn < UNIFIED_PROD_UNREACHABLE_TURNS &&
                    (prop.singleTurnStepActivate ? (prop.enemyCapperTurn <= arrivalTurn)
                                                 : (prop.enemyCapperTurn + 1 < arrivalTurn)))
                {
                    continue;
                }
                const std::int32_t pCapT = capPropTurns(prop, ctx.capTurns);
                const std::int32_t finishTurn = arrivalTurn + pCapT - 1;
                if (finishTurn >= m.minDoomFinish)
                    continue;
                const std::int32_t ownTurn = prop.singleTurnStepActivate ? arrivalTurn : (finishTurn + 1);
                const std::int32_t nextTurn = finishTurn + 1;
                const MilliFunds g = walkChainGainAt(ctx, mi, ownTurn);
                if (g > 0)
                    steps.push_back(StepCand{mi, ownTurn, nextTurn, g});
            }
            if (steps.empty())
            {
                if (accGain > ctx.totalGain ||
                    (accGain == ctx.totalGain && accGain > 0 && accTurnSum < ctx.bestTurnSum))
                {
                    ctx.totalGain = accGain;
                    ctx.bestTurnSum = accTurnSum;
                    ctx.bestChain = ctx.curChain;
                }
                return;
            }
            std::ranges::sort(steps, [&](const StepCand & a, const StepCand & b) {
                if (a.gain != b.gain) return a.gain > b.gain;
                if (a.ownTurn != b.ownTurn) return a.ownTurn < b.ownTurn;
                return ctx.metas[a.mi].p < ctx.metas[b.mi].p;
            });
            for (const StepCand & st : steps)
            {
                const MilliFunds nextAcc = accGain + st.gain;
                const std::int32_t nextTurnSum = accTurnSum + st.ownTurn;
                if (nextAcc > ctx.totalGain || (nextAcc == ctx.totalGain && nextTurnSum < ctx.bestTurnSum))
                {
                    ctx.totalGain = nextAcc;
                    ctx.bestTurnSum = nextTurnSum;
                    ctx.bestChain = ctx.curChain;
                    ctx.bestChain.emplace_back(ctx.metas[st.mi].p, st.ownTurn);
                }
                if (st.nextTurn >= ctx.horizon - (ctx.anySingleTurnProp ? 0 : 1))
                    continue;
                ctx.visited[st.mi] = 1;
                ctx.visMask.setBit(st.mi);
                const MilliFunds needStrict = ctx.totalGain - nextAcc;
                const MilliFunds pruneAtOrBelow = (nextTurnSum < ctx.bestTurnSum) ? (needStrict - 1) : needStrict;
                const MilliFunds ub = walkChainTailUpperBound(ctx, st.nextTurn, pruneAtOrBelow);
                if (nextAcc + ub > ctx.totalGain || (nextAcc + ub == ctx.totalGain && nextTurnSum < ctx.bestTurnSum))
                {
                    ctx.curChain.emplace_back(ctx.metas[st.mi].p, st.ownTurn);
                    searchWalkChain(ctx, ctx.metas[st.mi].p, st.nextTurn, nextAcc, nextTurnSum, depth + 1);
                    ctx.curChain.pop_back();
                }
                ctx.visMask.clearBit(st.mi);
                ctx.visited[st.mi] = 0;
            }
        }

        using FerryCaptureVisitor = std::function<bool(std::span<const ProductionFerryCaptureStop>, MilliFunds)>;

        struct FerryTailBound
        {
            std::int32_t turn{0};
            std::int32_t fuel{std::numeric_limits<std::int32_t>::max()};
            MilliFunds maxTail{0};
        };

        struct FerryChainCtx
        {
            const UnifiedProductionModel & model;
            const ProductionModelInput & input;
            const ProductionUnitTemplate & tmpl;
            std::int32_t spawnTurn{0};
            std::int32_t horizon{0};
            std::int32_t capTurns{1};
            std::span<const double> coverage;
            const std::vector<std::int32_t> & origClaims;
            const std::vector<MilliFunds> & ferryBaseVal;
            const std::vector<std::vector<std::int32_t>> & p2p;
            std::vector<std::size_t> reachProps;
            std::vector<std::uint8_t> fVis;
            std::vector<ProductionFerryCaptureStop> captures;
            std::int32_t minFStep{1};
            bool anyFerrySingleTurn{false};
            MilliFunds & bestFerryGain;
            const FerryCaptureVisitor & visit;
            bool visitAlternatives;
            bool expandFootprints;
            bool compactHullOffers;
            bool lastRiderFast;
            MilliFunds minRequiredGain;
            std::span<const ProductionFerryCaptureStop> required;
            const ProductionFerryWork * work;
            std::span<const ProductionFerryBoarding> committed;
            std::vector<std::uint8_t> acquiredService;
            using StaticApproachKey = std::tuple<std::size_t, std::size_t, std::int32_t>;
            using StaticApproachCache = std::map<StaticApproachKey, std::optional<std::vector<TilePoint>>>;
            StaticApproachCache * staticApproaches{nullptr};
            DumasMask visMask{};
            std::unordered_map<DumasKey, std::vector<FerryDomState>, DumasKeyHash> domTable;
            std::unordered_map<DumasKey, std::vector<FerryTailBound>, DumasKeyHash> tailBoundTable;
            ProdInternal::SlotAssignmentScratch slotScratch;
        };

        bool lookupStaticFerryApproach(
            const ProductionModelInput & input, const ProductionUnitTemplate & tmpl,
            TilePoint from, TilePoint to, std::int32_t startMoveTurn, std::int32_t firstArrival,
            bool exactClearance, const ProductionFerryWork * work,
            FerryChainCtx::StaticApproachCache & cache,
            std::vector<ProductionFerryMovementStop> & outApproach)
        {
            outApproach.clear();
            const std::int32_t steps = firstArrival - startMoveTurn;
            if (steps <= 0)
                return true;
            const auto w = static_cast<std::size_t>(input.width);
            const auto fromCell = static_cast<std::size_t>(from.y) * w + static_cast<std::size_t>(from.x);
            const auto toCell = static_cast<std::size_t>(to.y) * w + static_cast<std::size_t>(to.x);
            const FerryChainCtx::StaticApproachKey key{fromCell, toCell, exactClearance ? steps : -steps};
            auto it = cache.find(key);
            if (it == cache.end())
            {
                std::array<std::int32_t, 1> arrFuel{};
                std::array<std::vector<ProductionFerryMovementStop>, 1> arrStops{};
                const PaidFerryArrivalWitnesses wit{arrStops, std::nullopt, exactClearance};
                const auto clearOpt = exactClearance ? std::optional<std::int32_t>(startMoveTurn) : std::nullopt;
                if (!paidFerryPassengerFuelAtArrivals(input, tmpl, from, startMoveTurn, false, 0, to, firstArrival,
                        arrFuel, work, clearOpt, {}, {}, true, nullptr, wit))
                    return false;
                std::optional<std::vector<TilePoint>> tiles;
                if (arrFuel[0] >= 0)
                {
                    tiles.emplace();
                    tiles->reserve(arrStops[0].size());
                    for (const auto & stop : arrStops[0])
                        tiles->push_back(stop.tile);
                }
                it = cache.emplace(key, std::move(tiles)).first;
            }
            if (!it->second.has_value())
                return false;
            outApproach.reserve(it->second->size());
            for (std::size_t i = 0; i < it->second->size(); ++i)
                outApproach.push_back({(*it->second)[i], startMoveTurn + static_cast<std::int32_t>(i)});
            return true;
        }

        MilliFunds ferryGainAt(const FerryChainCtx & ctx, std::size_t pi, std::int32_t t)
        {
            if (t >= ctx.horizon || t >= ctx.origClaims[pi])
                return 0;
            const MilliFunds av = rolePropertyStreamValue(ctx.model, pi, t, !Access::isPropHqBlocked(ctx.model, pi, ctx.coverage));
            return av > ctx.ferryBaseVal[pi] ? (av - ctx.ferryBaseVal[pi]) : 0;
        }

        MilliFunds ferryTailUpperBound(FerryChainCtx & ctx, std::int32_t nextT, MilliFunds pruneAtOrBelow)
        {
            const std::int32_t firstNext = nextT + (ctx.anyFerrySingleTurn ? 0 : ctx.minFStep);
            if (firstNext >= ctx.horizon)
                return 0;
            const std::int32_t remSteps =
                (ctx.horizon - 1 - nextT) / ctx.minFStep + (ctx.anyFerrySingleTurn ? 1 : 0);
            if (remSteps <= 0)
                return 0;
            const auto rCount = static_cast<std::size_t>(remSteps);
            if (ctx.work != nullptr &&
                !ctx.work->charge(static_cast<std::int64_t>(rCount * std::max<std::size_t>(1, ctx.reachProps.size()))))
            {
                return 0;
            }
            auto & active = ctx.slotScratch.active;
            active.clear();
            for (std::size_t ri = 0; ri < ctx.reachProps.size(); ++ri)
            {
                if (ctx.fVis[ri] == 0 && ferryGainAt(ctx, ctx.reachProps[ri], firstNext) > 0)
                    active.push_back(ctx.reachProps[ri]);
            }
            return solveTopSlotAssignmentBound(
                rCount, firstNext, ctx.minFStep, active,
                [&](std::size_t pi, std::int32_t t) { return ferryGainAt(ctx, pi, t); },
                ctx.slotScratch, pruneAtOrBelow);
        }

        bool updateFerryDumasDominance(FerryChainCtx & ctx, std::size_t curPi, std::int32_t curT,
                                       MilliFunds accG, std::int32_t curFuel, bool strictGain = false)
        {
            auto & front = ctx.domTable[DumasKey{ctx.visMask, static_cast<int>(curPi)}];
            for (const auto & e : front)
            {
                const bool gainDom = strictGain ? (e.gain > accG) : (e.gain >= accG);
                if (e.turn <= curT && gainDom && e.fuel >= curFuel)
                    return true;
            }
            if (!strictGain)
            {
                std::erase_if(front, [&](const FerryDomState & e) {
                    return curT <= e.turn && accG >= e.gain && curFuel >= e.fuel;
                });
            }
            else
            {
                std::erase_if(front, [&](const FerryDomState & e) {
                    return curT <= e.turn && accG > e.gain && curFuel >= e.fuel;
                });
            }
            front.push_back(FerryDomState{curT, accG, curFuel});
            return false;
        }

        std::optional<MilliFunds> lookupFerryTailBound(
            const FerryChainCtx & ctx, std::size_t curPi, std::int32_t curT, std::int32_t curFuel, MilliFunds accG)
        {
            const auto it = ctx.tailBoundTable.find(DumasKey{ctx.visMask, static_cast<int>(curPi)});
            if (it == ctx.tailBoundTable.end())
                return std::nullopt;
            const bool exactTurnOnly = !ctx.committed.empty();
            for (const auto & e : it->second)
            {
                const bool turnDom = exactTurnOnly ? (e.turn == curT) : (e.turn <= curT);
                if (turnDom && e.fuel >= curFuel && accG + e.maxTail < ctx.minRequiredGain)
                    return e.maxTail;
            }
            return std::nullopt;
        }

        void recordFerryTailBound(
            FerryChainCtx & ctx, std::size_t curPi, std::int32_t curT, std::int32_t curFuel, MilliFunds maxTail)
        {
            auto & front = ctx.tailBoundTable[DumasKey{ctx.visMask, static_cast<int>(curPi)}];
            const bool exactTurnOnly = !ctx.committed.empty();
            for (const auto & e : front)
            {
                const bool turnDom = exactTurnOnly ? (e.turn == curT) : (e.turn <= curT);
                if (turnDom && e.fuel >= curFuel && e.maxTail <= maxTail)
                    return;
            }
            std::erase_if(front, [&](const FerryTailBound & e) {
                const bool turnDom = exactTurnOnly ? (curT == e.turn) : (curT <= e.turn);
                return turnDom && curFuel >= e.fuel && maxTail <= e.maxTail;
            });
            front.push_back(FerryTailBound{curT, curFuel, maxTail});
        }

        bool postUnloadPassengerFuelIsAmple(
            const ProductionUnitTemplate & rider, std::int32_t fromTurn, std::int32_t firstMoveTurn,
            std::int32_t horizon, std::int32_t capTurns, bool anySingleTurn, bool allowVacate,
            std::int32_t fuel)
        {
            if (rider.maxFuel <= 0)
                return true;
            if (fuel < 0 || !rider.dailyFuelBurn)
                return false;
            std::int32_t maxMove = rider.moveFuelByPathCost.size() > static_cast<std::size_t>(rider.movementPoints)
                ? 0 : rider.movementPoints;
            for (const std::int32_t charge : rider.moveFuelByPathCost)
                maxMove = std::max(maxMove, charge);
            const std::int32_t act0 = !rider.moveFuelByPathCost.empty() ? rider.moveFuelByPathCost[0] : 0;
            const std::int32_t lastUsefulMove = (anySingleTurn || allowVacate)
                ? (horizon - 1) : (horizon - 1 - capTurns);
            const std::int64_t moveTurns = std::max<std::int32_t>(0, lastUsefulMove - firstMoveTurn + 1);
            const std::int64_t totalActTurns = std::max<std::int32_t>(
                0, (horizon - 1) - fromTurn + (firstMoveTurn <= fromTurn ? 1 : 0));
            const std::int64_t stationaryTurns = std::max<std::int64_t>(0, totalActTurns - moveTurns);
            const std::int64_t dawnTurns = std::max<std::int32_t>(0, (horizon - 1) - fromTurn);
            const std::int64_t burn = std::max<std::int32_t>(0, *rider.dailyFuelBurn);
            return static_cast<std::int64_t>(fuel) >=
                moveTurns * maxMove + stationaryTurns * act0 + dawnTurns * burn;
        }

        std::int32_t ferryReleaseFromApproach(TilePoint origin, std::int32_t firstMove,
            std::span<const ProductionFerryMovementStop> approach)
        {
            auto release = firstMove + 1;
            for (const auto & stop : approach)
            {
                if (stop.tile != origin)
                    break;
                release = std::max(release, stop.turn + 2);
            }
            return release;
        }

        template <typename Visitor>
        bool visitFerryChainArrivals(const FerryChainCtx & ctx, TilePoint from, TilePoint to, std::int32_t firstMove,
            std::int32_t earliestArrival, std::int32_t firstArrival, std::int32_t deadline,
            bool isBought, std::optional<std::int32_t> departureFuel,
            std::optional<std::int32_t> clearanceLimit, const Visitor & visit)
        {
            if (firstArrival >= deadline)
                return true;
            const bool compactEmpty = ctx.compactHullOffers && !departureFuel && ctx.committed.empty();
            const bool lastRiderUnblocked = ctx.lastRiderFast && !departureFuel && !clearanceLimit &&
                !paidFerryRouteCanMeetBookings(ctx.model, ctx.tmpl, from, firstMove, ctx.horizon, ctx.committed, ctx.work);
            const bool noFootprintUncommitted = !ctx.expandFootprints && ctx.committed.empty() &&
                !clearanceLimit && ctx.required.empty() && !ctx.input.disableSearchBounds;
            if (compactEmpty || lastRiderUnblocked)
                deadline = std::min(deadline, firstArrival + 1);
            if (firstArrival >= deadline)
                return true;
            if (isBought && !departureFuel && !clearanceLimit && ctx.required.empty() &&
                deadline == firstArrival + 1 && (compactEmpty || lastRiderUnblocked) &&
                ctx.staticApproaches != nullptr)
            {
                std::vector<ProductionFerryMovementStop> approach;
                if (firstArrival > firstMove)
                {
                    if (!lookupStaticFerryApproach(ctx.input, ctx.tmpl, from, to, firstMove, firstArrival,
                            compactEmpty, ctx.work, *ctx.staticApproaches, approach))
                        return ctx.work == nullptr || !ctx.work->exhausted;
                }
                const auto release = ferryReleaseFromApproach(from, firstMove, approach);
                return visit(firstArrival, release, 0, approach);
            }
            const bool replayMovement = departureFuel.has_value() || (isBought &&
                (deadline > earliestArrival + 1 || deadline > firstMove + 1 ||
                 paidFerryRouteCanMeetBookings(ctx.model, ctx.tmpl, from, firstMove, deadline, ctx.committed, ctx.work)));
            const bool lastRiderNoRelease = !ctx.expandFootprints && !ctx.compactHullOffers &&
                ctx.required.empty() && !ctx.input.disableSearchBounds;
            const bool skipReleaseLoop = compactEmpty || (ctx.lastRiderFast && !departureFuel && !clearanceLimit) ||
                noFootprintUncommitted || (lastRiderNoRelease && !clearanceLimit);
            auto earliestClear = firstMove;
            auto latestClear = (replayMovement && !skipReleaseLoop) ? (deadline - 1) : firstMove;
            if (clearanceLimit)
                latestClear = std::min(latestClear, *clearanceLimit);
            if (!ctx.required.empty())
            {
                const auto requiredClear = ctx.required[ctx.captures.size() - 1].releaseTurn - 1;
                if (requiredClear < firstMove || requiredClear >= deadline ||
                    (clearanceLimit && requiredClear > *clearanceLimit))
                    return true;
                earliestClear = requiredClear;
                latestClear = requiredClear;
            }
            if (earliestClear > latestClear)
                return true;

            // Earlier arrival with >= fuel dominates later arrivals when no footprint or booking constraints exist.
            if (noFootprintUncommitted && departureFuel.has_value() && replayMovement && deadline > firstArrival + 1)
            {
                std::array<std::int32_t, 1> firstFuel{-1};
                std::array<std::vector<ProductionFerryMovementStop>, 1> firstApproach{};
                const auto firstWit = isBought
                    ? PaidFerryArrivalWitnesses{firstApproach, std::nullopt, true}
                    : PaidFerryArrivalWitnesses{};
                if (!paidFerryPassengerFuelAtArrivals(ctx.input, ctx.tmpl, from, firstMove, false,
                        *departureFuel, to, firstArrival, firstFuel, ctx.work,
                        std::nullopt, ctx.acquiredService, ctx.committed, false, nullptr, firstWit))
                    return false;
                if (firstFuel[0] >= 0 &&
                    (firstFuel[0] >= ctx.tmpl.maxFuel ||
                     postUnloadPassengerFuelIsAmple(
                         ctx.tmpl, firstArrival, firstArrival + (ctx.anyFerrySingleTurn ? 1 : ctx.capTurns),
                         ctx.horizon, ctx.capTurns, ctx.anyFerrySingleTurn, false, firstFuel[0])))
                {
                    const auto approach = isBought
                        ? std::span<const ProductionFerryMovementStop>(firstApproach[0])
                        : std::span<const ProductionFerryMovementStop>{};
                    if (ctx.work != nullptr && !ctx.work->charge(static_cast<std::int64_t>(approach.size())))
                        return false;
                    const auto release = ferryReleaseFromApproach(from, firstMove, approach);
                    return visit(firstArrival, release, firstFuel[0], approach);
                }
            }
            std::vector<std::int32_t> frontier;
            std::vector<std::int32_t> fuelAtArrival;
            std::vector<std::vector<ProductionFerryMovementStop>> approaches;
            const auto requiredApproach = ctx.required.empty() ? std::nullopt :
                std::optional(std::span<const ProductionFerryMovementStop>(ctx.required[ctx.captures.size()].approach));
            if (replayMovement)
            {
                const auto count = static_cast<std::size_t>(deadline - firstArrival);
                if (ctx.work != nullptr && !ctx.work->charge(static_cast<std::int64_t>(count)))
                    return false;
                frontier.assign(count, -1);
                fuelAtArrival.resize(count);
                if (isBought)
                    approaches.resize(count);
            }
            PaidFerryArrivalPrefix prefix;
            for (auto clear = earliestClear; clear <= latestClear; ++clear)
            {
                if (ctx.work != nullptr && !ctx.work->charge())
                    return false;
                // The occupancy promise covers the capture tile until after the leaving activation.
                if (isBought && ferryPassengerOccupiesTile(ctx.input, ctx.committed, from, firstMove, clear, ctx.work))
                    break;
                const auto first = std::max(firstArrival, clear);
                const auto witnesses = isBought && replayMovement ?
                    PaidFerryArrivalWitnesses{std::span(approaches).subspan(first - firstArrival), requiredApproach, true} :
                    PaidFerryArrivalWitnesses{};
                const auto clearOpt = skipReleaseLoop
                    ? std::optional<std::int32_t>{} : std::optional<std::int32_t>(clear);
                if (replayMovement && !paidFerryPassengerFuelAtArrivals(ctx.input, ctx.tmpl, from, firstMove, false,
                        departureFuel.value_or(0), to, first, std::span(fuelAtArrival).subspan(first - firstArrival), ctx.work,
                        clearOpt, ctx.acquiredService, ctx.committed, !departureFuel, &prefix, witnesses))
                    return false;
                std::int32_t bestFuelAcrossArrives = -1;
                for (auto arrive = first; arrive < deadline; ++arrive)
                {
                    if (ctx.work != nullptr && !ctx.work->charge())
                        return false;
                    std::int32_t fuel = 0;
                    if (replayMovement)
                    {
                        const auto offset = arrive - firstArrival;
                        fuel = fuelAtArrival[offset];
                        if (fuel < 0 || (!ctx.visitAlternatives && fuel <= frontier[offset]))
                            continue;
                        if (noFootprintUncommitted && fuel <= bestFuelAcrossArrives)
                            continue;
                        frontier[offset] = std::max(frontier[offset], fuel);
                        if (noFootprintUncommitted)
                            bestFuelAcrossArrives = fuel;
                    }
                    const auto approach = approaches.empty() ? std::span<const ProductionFerryMovementStop>{} :
                        std::span<const ProductionFerryMovementStop>(approaches[arrive - firstArrival]);
                    const auto priceFootprint = [&](std::int32_t remaining, std::span<const ProductionFerryMovementStop> trace) {
                        if (ctx.work != nullptr && !ctx.work->charge(static_cast<std::int64_t>(trace.size())))
                            return false;
                        const auto release = ferryReleaseFromApproach(from, firstMove, trace);
                        return visit(arrive, release, remaining, trace);
                    };
                    if (!priceFootprint(fuel, approach))
                        return false;
                    if (ctx.expandFootprints && !visitAlternatePaidFerryFootprints(
                            {ctx.input, ctx.tmpl, from, firstMove, false, departureFuel.value_or(0), to, arrive,
                             ctx.work, clear, ctx.acquiredService, ctx.committed, !departureFuel}, approach, priceFootprint))
                        return false;
                    if (ctx.lastRiderFast && !departureFuel &&
                        !ferryPassengerOccupiesTile(ctx.input, ctx.committed, to, arrive, ctx.horizon - 1, ctx.work))
                        break;
                    if (noFootprintUncommitted && departureFuel.has_value() &&
                        postUnloadPassengerFuelIsAmple(
                            ctx.tmpl, arrive, arrive + (ctx.anyFerrySingleTurn ? 1 : ctx.capTurns),
                            ctx.horizon, ctx.capTurns, ctx.anyFerrySingleTurn, false, fuel))
                        break;
                }
            }
            return ctx.work == nullptr || !ctx.work->exhausted;
        }

        bool searchFerryChain(FerryChainCtx & ctx, std::size_t curPi, std::int32_t curT,
                              MilliFunds accG, bool isBought,
                              std::optional<std::int32_t> departureFuel = std::nullopt,
                              std::optional<std::int32_t> clearSourceAfterTurn = std::nullopt,
                              MilliFunds * bestTailOut = nullptr)
        {
            if (bestTailOut != nullptr)
                *bestTailOut = 0;
            if ((departureFuel && *departureFuel < 0) || (clearSourceAfterTurn && curT > *clearSourceAfterTurn) ||
                curT + (ctx.anyFerrySingleTurn ? 0 : ctx.minFStep) >= ctx.horizon ||
                (!ctx.required.empty() && ctx.captures.size() >= ctx.required.size()))
                return true;
            if (departureFuel.has_value() &&
                postUnloadPassengerFuelIsAmple(
                    ctx.tmpl, curT, curT, ctx.horizon, ctx.capTurns, ctx.anyFerrySingleTurn, false, *departureFuel))
            {
                departureFuel.reset();
            }
            const bool canUseTransposition = ctx.required.empty() && !clearSourceAfterTurn &&
                ctx.captures.size() >= 2 && ctx.reachProps.size() <= DUMAS_MASK_BITS &&
                !ctx.input.disableSearchBounds;
            const std::int32_t curFuel = departureFuel.value_or(std::numeric_limits<std::int32_t>::max());
            if (!ctx.visitAlternatives && canUseTransposition && ctx.committed.empty())
            {
                if (updateFerryDumasDominance(ctx, curPi, curT, accG, curFuel, ctx.compactHullOffers))
                    return true;
            }
            const bool trackTailBound = ctx.visitAlternatives && ctx.minRequiredGain > 0 && canUseTransposition;
            if (trackTailBound)
            {
                if (const auto boundTail = lookupFerryTailBound(ctx, curPi, curT, curFuel, accG); boundTail.has_value())
                {
                    if (bestTailOut != nullptr)
                        *bestTailOut = *boundTail;
                    return true;
                }
            }
            MilliFunds localMaxTail = 0;
            const auto * nextRequired = ctx.required.empty() ? nullptr : &ctx.required[ctx.captures.size()];
            struct FStep
            {
                std::size_t ri;
                std::size_t pi;
                std::int32_t arrival;
                std::int32_t ownT;
                std::int32_t freeT;
                std::int32_t previousRelease;
                MilliFunds g;
                std::optional<std::int32_t> nextFuel;
                std::vector<ProductionFerryMovementStop> approach;
            };
            const auto offerStep = [&](const FStep & st) -> bool {
                if (ctx.work != nullptr && !ctx.work->charge(1 + static_cast<std::int64_t>(st.approach.size())))
                    return false;
                const MilliFunds nextG = accG + st.g;
                const auto priorRelease = ctx.captures.back().releaseTurn;
                ctx.captures.back().releaseTurn = st.previousRelease;
                ctx.captures.push_back({st.pi, st.arrival, st.ownT, ctx.horizon, st.approach});
                if (!ctx.visit(ctx.captures, nextG))
                    return false;
                ctx.fVis[st.ri] = 1;
                ctx.visMask.setBit(st.ri);
                bool chainCanContinue = !ctx.required.empty();
                MilliFunds stepTailUb = 0;
                if (!chainCanContinue)
                {
                    if (ctx.visitAlternatives)
                    {
                        if (ctx.minRequiredGain <= 0)
                        {
                            chainCanContinue = true;
                        }
                        else
                        {
                            stepTailUb = ferryTailUpperBound(ctx, st.freeT, ctx.minRequiredGain - nextG - 1);
                            chainCanContinue = nextG + stepTailUb >= ctx.minRequiredGain;
                        }
                    }
                    else
                    {
                        chainCanContinue = nextG + ferryTailUpperBound(ctx, st.freeT, ctx.bestFerryGain - nextG) > ctx.bestFerryGain;
                    }
                }
                if (chainCanContinue)
                {
                    const auto & property = ctx.input.properties[st.pi];
                    const auto cell = static_cast<std::size_t>(property.tile.y) * ctx.input.width + property.tile.x;
                    const bool claimService = cell < ctx.acquiredService.size() && !property.singleTurnStepActivate;
                    const auto priorOwner = claimService ? ctx.acquiredService[cell] : 0;
                    if (claimService)
                        ctx.acquiredService[cell] = 1;
                    MilliFunds childTail = 0;
                    const bool childOk = searchFerryChain(
                        ctx, st.pi, st.freeT, nextG, isBought, st.nextFuel, std::nullopt,
                        trackTailBound ? &childTail : nullptr);
                    if (claimService)
                        ctx.acquiredService[cell] = priorOwner;
                    if (!childOk)
                        return false;
                    if (trackTailBound)
                        localMaxTail = std::max(localMaxTail, st.g + childTail);
                }
                else if (trackTailBound)
                {
                    localMaxTail = std::max(localMaxTail, st.g + stepTailUb);
                }
                ctx.visMask.clearBit(st.ri);
                ctx.fVis[st.ri] = 0;
                ctx.captures.pop_back();
                ctx.captures.back().releaseTurn = priorRelease;
                return true;
            };
            std::vector<FStep> fSteps;
            for (std::size_t ri = 0; ri < ctx.reachProps.size(); ++ri)
            {
                if (ctx.work != nullptr && !ctx.work->charge())
                    return false;
                if (ctx.fVis[ri] != 0)
                    continue;
                const std::size_t pi = ctx.reachProps[ri];
                if ((nextRequired != nullptr && nextRequired->property != pi) || ctx.p2p[curPi][pi] >= std::numeric_limits<std::int32_t>::max())
                    continue;
                const auto & pr = ctx.input.properties[pi];
                const std::size_t pCell =
                    static_cast<std::size_t>(pr.tile.y) * static_cast<std::size_t>(ctx.input.width) +
                    static_cast<std::size_t>(pr.tile.x);
                const std::int32_t mt = isBought
                    ? Access::exactPaidFerryMoveTurns(ctx.model, ctx.tmpl, ctx.input.properties[curPi].tile, pCell, ctx.work)
                    : Access::exactMoveTurns(ctx.model, ctx.tmpl.gridId, ctx.input.properties[curPi].tile,
                                            pCell, ctx.tmpl.movementPoints, nullptr);
                if (mt >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    continue;
                const auto earliestArrival = curT + std::max<std::int32_t>(0, mt - 1);
                auto firstArrival = earliestArrival;
                const bool datedMovement = departureFuel.has_value() || (isBought &&
                    (!ctx.committed.empty() || clearSourceAfterTurn || ctx.visitAlternatives || nextRequired != nullptr));
                const auto captureDuration = pr.singleTurnStepActivate ? 0 : ctx.capTurns;
                auto deadline = std::min(ctx.horizon, ctx.origClaims[pi]) - captureDuration;
                if (!datedMovement)
                    deadline = std::min(deadline, firstArrival + 1);
                if (pr.owner == OwnerSign::Neutral && pr.enemyCapperTurn < UNIFIED_PROD_UNREACHABLE_TURNS)
                    deadline = std::min(deadline, pr.enemyCapperTurn + captureDuration);
                if (nextRequired != nullptr)
                {
                    firstArrival = std::max(firstArrival, nextRequired->arrivalTurn);
                    deadline = std::min(deadline, nextRequired->arrivalTurn + 1);
                }
                const bool visited = visitFerryChainArrivals(ctx, ctx.input.properties[curPi].tile, pr.tile,
                    curT, earliestArrival, firstArrival, deadline, isBought, departureFuel, clearSourceAfterTurn,
                    [&](std::int32_t arrive, std::int32_t previousRelease, std::int32_t fuel,
                        std::span<const ProductionFerryMovementStop> approach) {
                        const auto own = pr.singleTurnStepActivate ? arrive : arrive + ctx.capTurns;
                        const auto free = pr.singleTurnStepActivate ? arrive + 1 : own;
                        const auto gain = ferryGainAt(ctx, pi, own);
                        if (gain <= 0 || (nextRequired != nullptr && nextRequired->completionTurn != own) ||
                            (isBought && ferryPassengerOccupiesTile(ctx.input, ctx.committed, pr.tile, arrive,
                                pr.singleTurnStepActivate ? arrive : own - 1, ctx.work)))
                            return ctx.work == nullptr || !ctx.work->exhausted;
                        std::optional<std::int32_t> nextFuel;
                        if (departureFuel)
                        {
                            const auto result = paidFerryPassengerFuelThroughCapture(ctx.input, ctx.tmpl, pr, arrive, own,
                                fuel, ctx.work);
                            if (!result.captured)
                                return ctx.work == nullptr || !ctx.work->exhausted;
                            nextFuel = result.departure;
                        }
                        if (ctx.work != nullptr && !ctx.work->charge(static_cast<std::int64_t>(approach.size())))
                            return false;
                        FStep candidate{ri, pi, arrive, own, free, previousRelease, gain, nextFuel,
                            {approach.begin(), approach.end()}};
                        if (ctx.visitAlternatives)
                            return offerStep(candidate);
                        fSteps.push_back(std::move(candidate));
                        return true;
                    });
                if (!visited)
                    return false;
            }
            if (ctx.work != nullptr && !ctx.work->charge(static_cast<std::int64_t>(fSteps.size() * std::bit_width(fSteps.size()))))
                return false;
            std::stable_sort(fSteps.begin(), fSteps.end(), [](const FStep & a, const FStep & b) {
                if (a.g != b.g) return a.g > b.g;
                if (a.ownT != b.ownT) return a.ownT < b.ownT;
                return std::tie(a.pi, a.previousRelease) < std::tie(b.pi, b.previousRelease);
            });
            for (const auto & st : fSteps)
            {
                if (!offerStep(st))
                    return false;
            }
            if (trackTailBound && (ctx.work == nullptr || !ctx.work->exhausted))
            {
                recordFerryTailBound(ctx, curPi, curT, curFuel, localMaxTail);
                if (bestTailOut != nullptr)
                    *bestTailOut = localMaxTail;
            }
            return true;
        }

        std::int64_t ferryCaptureJournalSize(std::span<const ProductionFerryCaptureStop> captures)
        {
            auto size = static_cast<std::int64_t>(captures.size());
            for (const auto & capture : captures)
                size += static_cast<std::int64_t>(capture.approach.size());
            return size;
        }

        struct FerryBookingHash
        {
            std::size_t operator()(const ProductionFerryBoarding & booking) const noexcept
            {
                return hashFerryBoardings(std::span(&booking, 1));
            }
        };

        bool sameFerryBookingSchedule(const ProductionFerryBoarding & a, const ProductionFerryBoarding & b)
        {
            return std::tie(a.hull, a.embark, a.dock, a.landing, a.boardTurn, a.unloadTurn, a.landingReleaseTurn,
                            a.firstProperty, a.arrivalTurn, a.vacateStop, a.unloadOpening) ==
                   std::tie(b.hull, b.embark, b.dock, b.landing, b.boardTurn, b.unloadTurn, b.landingReleaseTurn,
                            b.firstProperty, b.arrivalTurn, b.vacateStop, b.unloadOpening);
        }

        void fillOptimisticPropChainUpperBounds(
            const UnifiedProductionModel & model,
            std::size_t startPi,
            std::int32_t horizon,
            std::int32_t capTurns,
            std::span<const double> coverage,
            std::span<const std::int32_t> origClaims,
            std::span<const MilliFunds> ferryBaseVal,
            bool hasP2p,
            int gridId,
            std::vector<MilliFunds> & outByArrive)
        {
            outByArrive.assign(static_cast<std::size_t>(std::max<std::int32_t>(0, horizon)), 0);
            if (horizon <= 0)
                return;
            const auto & input = Access::input(model);
            const auto & pr0 = input.properties[startPi];
            const bool includeHq0 = !Access::isPropHqBlocked(model, startPi, coverage);
            std::vector<MilliFunds> maxReachGain;
            bool anySingle = false;
            std::int32_t minStep = capTurns;
            if (hasP2p)
            {
                const auto & p2p = Access::fast(model).sc->propToPropByGrid[static_cast<std::size_t>(gridId)];
                std::vector<std::size_t> reach;
                for (std::size_t pi = 0; pi < ferryBaseVal.size(); ++pi)
                {
                    if (pi == startPi)
                        continue;
                    const auto & facts = input.properties[pi];
                    if (facts.blocked || (facts.owner == OwnerSign::Ours && !facts.singleTurnStepActivate))
                        continue;
                    if (Access::isPropGuardedUncovered(model, pi, coverage))
                        continue;
                    if (p2p[startPi][pi] < std::numeric_limits<std::int32_t>::max())
                    {
                        reach.push_back(pi);
                        if (facts.singleTurnStepActivate)
                            anySingle = true;
                    }
                }
                if (!reach.empty())
                {
                    minStep = anySingle ? 1 : capTurns;
                    maxReachGain.assign(static_cast<std::size_t>(horizon), 0);
                    for (const std::size_t pi : reach)
                    {
                        const bool includeHq = !Access::isPropHqBlocked(model, pi, coverage);
                        const std::int32_t limitT = std::min(horizon, origClaims[pi]);
                        for (std::int32_t tk = 0; tk < limitT; ++tk)
                        {
                            const MilliFunds av = rolePropertyStreamValue(model, pi, tk, includeHq);
                            if (av > ferryBaseVal[pi])
                                maxReachGain[static_cast<std::size_t>(tk)] =
                                    std::max(maxReachGain[static_cast<std::size_t>(tk)], av - ferryBaseVal[pi]);
                        }
                    }
                }
            }
            for (std::int32_t arriveT = 0; arriveT < horizon; ++arriveT)
            {
                const std::int32_t startOwn = pr0.singleTurnStepActivate ? arriveT : (arriveT + capTurns);
                if (startOwn >= horizon || startOwn >= origClaims[startPi])
                    continue;
                const MilliFunds val0 = rolePropertyStreamValue(model, startPi, startOwn, includeHq0);
                const MilliFunds startGain = val0 > ferryBaseVal[startPi] ? (val0 - ferryBaseVal[startPi]) : 0;
                if (startGain <= 0 || maxReachGain.empty())
                {
                    outByArrive[static_cast<std::size_t>(arriveT)] = startGain;
                    continue;
                }
                const std::int32_t startFree = pr0.singleTurnStepActivate ? (arriveT + 1) : startOwn;
                const std::int32_t firstNext = startFree + (anySingle ? 0 : minStep);
                MilliFunds tail = 0;
                if (firstNext < horizon)
                {
                    const std::int32_t remSteps = (horizon - 1 - startFree) / minStep + (anySingle ? 1 : 0);
                    for (std::int32_t k = 1; k <= remSteps; ++k)
                    {
                        const std::int32_t tk = firstNext + (k - 1) * minStep;
                        if (tk >= horizon)
                            break;
                        const MilliFunds maxK = maxReachGain[static_cast<std::size_t>(tk)];
                        if (maxK <= 0)
                            break;
                        tail += maxK;
                    }
                }
                outByArrive[static_cast<std::size_t>(arriveT)] = startGain + tail;
            }
        }

        MilliFunds optimisticSinglePropChainUpperBound(
            const UnifiedProductionModel & model,
            std::size_t startPi,
            std::int32_t startArrive,
            std::int32_t horizon,
            std::int32_t capTurns,
            std::span<const double> coverage,
            std::span<const std::int32_t> origClaims,
            std::span<const MilliFunds> ferryBaseVal,
            bool hasP2p,
            int gridId)
        {
            const auto & input = Access::input(model);
            const auto & pr0 = input.properties[startPi];
            const std::int32_t startOwn = pr0.singleTurnStepActivate ? startArrive : (startArrive + capTurns);
            if (startOwn >= horizon || startOwn >= origClaims[startPi])
                return 0;
            const MilliFunds val0 = rolePropertyStreamValue(
                model, startPi, startOwn, !Access::isPropHqBlocked(model, startPi, coverage));
            const MilliFunds startGain = val0 > ferryBaseVal[startPi] ? (val0 - ferryBaseVal[startPi]) : 0;
            if (startGain <= 0 || !hasP2p)
                return startGain;
            const auto & p2p = Access::fast(model).sc->propToPropByGrid[static_cast<std::size_t>(gridId)];
            const std::int32_t startFree = pr0.singleTurnStepActivate ? (startArrive + 1) : startOwn;
            std::vector<std::size_t> reach;
            bool anySingle = false;
            for (std::size_t pi = 0; pi < ferryBaseVal.size(); ++pi)
            {
                if (pi == startPi)
                    continue;
                const auto & facts = input.properties[pi];
                if (facts.blocked || (facts.owner == OwnerSign::Ours && !facts.singleTurnStepActivate))
                    continue;
                if (Access::isPropGuardedUncovered(model, pi, coverage))
                    continue;
                if (p2p[startPi][pi] < std::numeric_limits<std::int32_t>::max())
                {
                    reach.push_back(pi);
                    if (facts.singleTurnStepActivate)
                        anySingle = true;
                }
            }
            if (reach.empty())
                return startGain;
            const std::int32_t minStep = anySingle ? 1 : capTurns;
            const std::int32_t firstNext = startFree + (anySingle ? 0 : minStep);
            if (firstNext >= horizon)
                return startGain;
            const std::int32_t remSteps = (horizon - 1 - startFree) / minStep + (anySingle ? 1 : 0);
            MilliFunds tail = 0;
            for (std::int32_t k = 1; k <= remSteps; ++k)
            {
                const std::int32_t tk = firstNext + (k - 1) * minStep;
                if (tk >= horizon)
                    break;
                MilliFunds maxK = 0;
                for (const std::size_t pi : reach)
                {
                    if (tk >= origClaims[pi])
                        continue;
                    const MilliFunds av = rolePropertyStreamValue(
                        model, pi, tk, !Access::isPropHqBlocked(model, pi, coverage));
                    if (av > ferryBaseVal[pi])
                        maxK = std::max(maxK, av - ferryBaseVal[pi]);
                }
                if (maxK <= 0)
                    break;
                tail += maxK;
            }
            return startGain + tail;
        }

        using ClaimSchedule = std::vector<std::pair<std::size_t, std::int32_t>>;

        struct CompactChainMemoEntry
        {
            bool computed{false};
            MilliFunds bestGain{0};
            std::int32_t firstReleaseTurn{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::vector<ProductionFerryCaptureStop> tailCaptures;
            ClaimSchedule schedule;
        };

        struct UncommittedArrivalKey
        {
            std::size_t landingCell{0};
            std::size_t targetCell{0};
            std::int32_t unloadTurn{0};
            std::int32_t unloadFuel{0};
            std::int32_t arrivalMin{0};
            std::int32_t arrivalEnd{0};
            bool afterMovement{false};
            bool exactClearance{false};
            friend bool operator==(const UncommittedArrivalKey &, const UncommittedArrivalKey &) = default;
        };

        struct UncommittedArrivalKeyHash
        {
            std::size_t operator()(const UncommittedArrivalKey & k) const noexcept
            {
                std::size_t h = k.landingCell * ProdInternal::PROD_HASH_MIX;
                ProdInternal::prodHashCombine(h, k.targetCell);
                ProdInternal::prodHashCombine(h, static_cast<std::size_t>(k.unloadTurn));
                ProdInternal::prodHashCombine(h, static_cast<std::size_t>(k.unloadFuel));
                ProdInternal::prodHashCombine(h, static_cast<std::size_t>(k.arrivalMin));
                ProdInternal::prodHashCombine(h, static_cast<std::size_t>(k.arrivalEnd));
                ProdInternal::prodHashCombine(h, static_cast<std::size_t>(k.afterMovement) * 2 +
                                                  static_cast<std::size_t>(k.exactClearance));
                return h;
            }
        };

        struct UncommittedArrivalEntry
        {
            std::vector<std::int32_t> arrivalFuel;
            std::vector<std::vector<ProductionFerryMovementStop>> approaches;
        };

        using UncommittedArrivalMemo =
            std::unordered_map<UncommittedArrivalKey, UncommittedArrivalEntry, UncommittedArrivalKeyHash>;

        const UncommittedArrivalEntry * probeOrFetchUncommittedArrivals(
            const ProductionModelInput & input, const ProductionUnitTemplate & tmpl,
            std::int32_t horizon, std::int32_t capTurns, bool mapHasSingleTurn, TilePoint landing,
            std::size_t landingCell, TilePoint target, std::size_t targetCell, std::int32_t unloadTurn,
            bool afterMovement, std::int32_t unloadFuel, bool ignoreFuel,
            std::int32_t arrivalMin, std::int32_t arrivalEnd, bool exactClearance,
            const ProductionFerryWork * work, UncommittedArrivalMemo & memo)
        {
            const UncommittedArrivalKey key{
                landingCell, targetCell, unloadTurn, ignoreFuel ? -1 : unloadFuel,
                arrivalMin, arrivalEnd, afterMovement, exactClearance};
            if (const auto hit = memo.find(key); hit != memo.end())
            {
                if (work != nullptr && !work->charge())
                    return nullptr;
                return &hit->second;
            }
            const auto count = static_cast<std::size_t>(arrivalEnd - arrivalMin);
            UncommittedArrivalEntry entry;
            entry.arrivalFuel.assign(count, -1);
            entry.approaches.resize(count);
            if (count > 1)
            {
                std::array<std::int32_t, 1> firstFuel{-1};
                std::array<std::vector<ProductionFerryMovementStop>, 1> firstApproach{};
                const PaidFerryArrivalWitnesses firstWit{firstApproach, std::nullopt, exactClearance};
                if (!paidFerryPassengerFuelAtArrivals(input, tmpl, landing, unloadTurn,
                        afterMovement, unloadFuel, target, arrivalMin, firstFuel, work,
                        std::nullopt, {}, {}, ignoreFuel, nullptr, firstWit))
                    return nullptr;
                if (firstFuel[0] >= 0 &&
                    (ignoreFuel || firstFuel[0] >= tmpl.maxFuel ||
                     postUnloadPassengerFuelIsAmple(
                         tmpl, arrivalMin, arrivalMin + (mapHasSingleTurn ? 1 : capTurns),
                         horizon, capTurns, mapHasSingleTurn, false, firstFuel[0])))
                {
                    entry.arrivalFuel[0] = firstFuel[0];
                    entry.approaches[0] = std::move(firstApproach[0]);
                    return &memo.emplace(key, std::move(entry)).first->second;
                }
            }
            const PaidFerryArrivalWitnesses allWit{entry.approaches, std::nullopt, exactClearance};
            if (!paidFerryPassengerFuelAtArrivals(input, tmpl, landing, unloadTurn,
                    afterMovement, unloadFuel, target, arrivalMin, entry.arrivalFuel, work,
                    std::nullopt, {}, {}, ignoreFuel, nullptr, allWit))
                return nullptr;
            return &memo.emplace(key, std::move(entry)).first->second;
        }

        struct HullItineraryKey
        {
            std::ptrdiff_t hull{0};
            int embarkX{0};
            int embarkY{0};
            int dockX{0};
            int dockY{0};
            int landingX{0};
            int landingY{0};
            std::int32_t boardTurn{0};
            std::int32_t unloadTurn{0};
            int openingX{0};
            int openingY{0};
            friend bool operator==(const HullItineraryKey &, const HullItineraryKey &) = default;
            friend auto operator<=>(const HullItineraryKey &, const HullItineraryKey &) = default;
        };

        struct HullItineraryKeyHash
        {
            std::size_t operator()(const HullItineraryKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.hull) * ProdInternal::PROD_HASH_MIX;
                ProdInternal::prodHashCombine(h, static_cast<std::size_t>(k.embarkX));
                ProdInternal::prodHashCombine(h, static_cast<std::size_t>(k.embarkY));
                ProdInternal::prodHashCombine(h, static_cast<std::size_t>(k.dockX));
                ProdInternal::prodHashCombine(h, static_cast<std::size_t>(k.dockY));
                ProdInternal::prodHashCombine(h, static_cast<std::size_t>(k.landingX));
                ProdInternal::prodHashCombine(h, static_cast<std::size_t>(k.landingY));
                ProdInternal::prodHashCombine(h, static_cast<std::size_t>(k.boardTurn));
                ProdInternal::prodHashCombine(h, static_cast<std::size_t>(k.unloadTurn));
                ProdInternal::prodHashCombine(h, static_cast<std::size_t>(k.openingX));
                ProdInternal::prodHashCombine(h, static_cast<std::size_t>(k.openingY));
                return h;
            }
        };

        struct BestItineraryOffer
        {
            MilliFunds gain{0};
            ProductionFerryBoarding boarding;
            ClaimSchedule schedule;
            HullItineraryKey key{};
        };

        using BestItineraryMap = std::unordered_map<HullItineraryKey, BestItineraryOffer, HullItineraryKeyHash>;

        struct CompactChainResolveCtx
        {
            const UnifiedProductionModel & model;
            const ProductionModelInput & input;
            const ProductionUnitTemplate & tmpl;
            std::int32_t spawnTurn{0};
            std::int32_t horizon{0};
            std::int32_t capTurns{1};
            std::span<const double> coverage;
            const std::vector<std::int32_t> & origClaims;
            const std::vector<MilliFunds> & ferryBaseVal;
            bool hasP2p{false};
            bool lastRiderFast{false};
            bool mapHasSingleTurn{false};
            MilliFunds minReqGain{0};
            const ProductionFerryWork * work{nullptr};
            std::span<const ProductionFerryBoarding> committed;
            FerryChainCtx::StaticApproachCache & staticApproaches;
            std::vector<CompactChainMemoEntry> & memoTable;
            std::unordered_map<std::uint64_t, CompactChainMemoEntry> & finiteMemoTable;
        };

        bool recordCompactItineraryFromMemo(
            const ProductionModelInput & input, std::int32_t horizon, std::int32_t capTurns,
            const ProductionFerryWork * work, const ProductionFerryBoarding & ride, std::size_t prop,
            std::int32_t arriveT, bool capturesOnLanding, bool refreshedPassenger,
            std::span<const ProductionFerryMovementStop> approach, const CompactChainMemoEntry & memo,
            BestItineraryMap & bestByItinerary)
        {
            const HullItineraryKey hKey{
                ride.hull, ride.embark.x, ride.embark.y,
                ride.dock.x, ride.dock.y, ride.landing.x, ride.landing.y,
                ride.boardTurn, ride.unloadTurn,
                ride.unloadOpening.x, ride.unloadOpening.y};
            auto & bestIt = bestByItinerary[hKey];
            if (memo.bestGain < bestIt.gain ||
                (memo.bestGain == bestIt.gain && !bestIt.schedule.empty() && !(memo.schedule < bestIt.schedule)))
            {
                return true;
            }
            const auto & pr0 = input.properties[prop];
            const std::int32_t startOwn = pr0.singleTurnStepActivate ? arriveT : (arriveT + capTurns);
            auto candidate = ride;
            candidate.firstProperty = prop;
            candidate.arrivalTurn = arriveT;
            candidate.vacateStop = INVALID_TILE;
            candidate.captures.clear();
            candidate.captures.reserve(1 + memo.tailCaptures.size());
            candidate.captures.push_back(ProductionFerryCaptureStop{
                prop, arriveT, startOwn,
                memo.tailCaptures.empty() ? horizon : memo.firstReleaseTurn,
                {approach.begin(), approach.end()}});
            candidate.captures.insert(
                candidate.captures.end(), memo.tailCaptures.begin(), memo.tailCaptures.end());
            if (capturesOnLanding)
                candidate.landingReleaseTurn = memo.tailCaptures.empty() ? horizon : memo.firstReleaseTurn;
            else
                candidate.landingReleaseTurn = ferryReleaseFromApproach(
                    ride.landing, ride.unloadTurn + !refreshedPassenger, candidate.captures.front().approach);
            if (work != nullptr && !work->charge(2 * ferryCaptureJournalSize(candidate.captures)))
                return false;
            bestIt.gain = memo.bestGain;
            bestIt.boarding = std::move(candidate);
            bestIt.schedule = memo.schedule;
            bestIt.key = hKey;
            return true;
        }

        bool recordCompactMemoChain(
            CompactChainMemoEntry & memo, MilliFunds minReqGain, std::int32_t horizon,
            std::span<const ProductionFerryCaptureStop> captures, MilliFunds gain)
        {
            if (gain < minReqGain || gain < memo.bestGain)
                return true;
            ClaimSchedule schedule;
            schedule.reserve(captures.size());
            for (const auto & stop : captures)
                schedule.emplace_back(stop.property, stop.completionTurn);
            if (gain == memo.bestGain && !memo.schedule.empty() && !(schedule < memo.schedule))
                return true;
            memo.bestGain = gain;
            memo.firstReleaseTurn = captures.empty() ? horizon : captures.front().releaseTurn;
            memo.tailCaptures.clear();
            if (captures.size() > 1)
                memo.tailCaptures.assign(captures.begin() + 1, captures.end());
            memo.schedule = std::move(schedule);
            return true;
        }

        const CompactChainMemoEntry * resolveCompactFerryChain(
            CompactChainResolveCtx & ctx, std::size_t startPi, std::int32_t arriveT,
            std::optional<std::int32_t> fuelOnArrival = std::nullopt)
        {
            if (ctx.memoTable.empty() || arriveT < 0 || arriveT >= ctx.horizon || startPi >= ctx.ferryBaseVal.size())
                return nullptr;
            if (fuelOnArrival.has_value() &&
                postUnloadPassengerFuelIsAmple(
                    ctx.tmpl, arriveT, arriveT + (ctx.mapHasSingleTurn ? 1 : ctx.capTurns),
                    ctx.horizon, ctx.capTurns, ctx.mapHasSingleTurn, false, *fuelOnArrival))
            {
                fuelOnArrival.reset();
            }
            constexpr int COMPACT_FINITE_PROP_SHIFT = 48;
            constexpr int COMPACT_FINITE_TURN_SHIFT = 32;
            CompactChainMemoEntry * memoPtr = nullptr;
            if (!fuelOnArrival.has_value())
            {
                memoPtr = &ctx.memoTable[startPi * static_cast<std::size_t>(ctx.horizon) +
                                         static_cast<std::size_t>(arriveT)];
            }
            else
            {
                const std::uint64_t fKey = (static_cast<std::uint64_t>(startPi) << COMPACT_FINITE_PROP_SHIFT) |
                    (static_cast<std::uint64_t>(static_cast<std::uint16_t>(arriveT)) << COMPACT_FINITE_TURN_SHIFT) |
                    static_cast<std::uint64_t>(static_cast<std::uint32_t>(*fuelOnArrival));
                memoPtr = &ctx.finiteMemoTable[fKey];
            }
            auto & memo = *memoPtr;
            if (memo.computed)
                return &memo;
            const auto & pr0 = ctx.input.properties[startPi];
            if (pr0.blocked || (pr0.owner == OwnerSign::Ours && !pr0.singleTurnStepActivate))
            {
                memo.computed = true;
                return &memo;
            }
            if (pr0.owner == OwnerSign::Neutral && pr0.enemyCapperTurn < UNIFIED_PROD_UNREACHABLE_TURNS &&
                (pr0.singleTurnStepActivate ? (pr0.enemyCapperTurn <= arriveT)
                                            : (pr0.enemyCapperTurn + 1 < arriveT)))
            {
                memo.computed = true;
                return &memo;
            }
            const std::int32_t startOwn = pr0.singleTurnStepActivate ? arriveT : (arriveT + ctx.capTurns);
            const std::int32_t startFreeT = pr0.singleTurnStepActivate ? (arriveT + 1) : startOwn;
            if (startOwn >= ctx.horizon || startOwn >= ctx.origClaims[startPi])
            {
                memo.computed = true;
                return &memo;
            }
            std::optional<std::int32_t> departureFuel;
            if (fuelOnArrival.has_value())
            {
                const auto capFuel = paidFerryPassengerFuelThroughCapture(
                    ctx.input, ctx.tmpl, pr0, arriveT, startOwn, *fuelOnArrival, ctx.work);
                if (ctx.work != nullptr && ctx.work->exhausted)
                    return nullptr;
                if (!capFuel.captured)
                {
                    memo.computed = true;
                    return &memo;
                }
                if (!postUnloadPassengerFuelIsAmple(
                        ctx.tmpl, startFreeT, startFreeT, ctx.horizon, ctx.capTurns, ctx.mapHasSingleTurn, false,
                        capFuel.departure))
                    departureFuel = capFuel.departure;
            }
            const MilliFunds startVal = rolePropertyStreamValue(
                ctx.model, startPi, startOwn, !Access::isPropHqBlocked(ctx.model, startPi, ctx.coverage));
            const MilliFunds startGain = std::max<MilliFunds>(0, startVal - ctx.ferryBaseVal[startPi]);
            if (startGain <= 0)
            {
                memo.computed = true;
                return &memo;
            }
            const ProductionFerryCaptureStop start{startPi, arriveT, startOwn, ctx.horizon, {}};
            recordCompactMemoChain(memo, ctx.minReqGain, ctx.horizon, std::span(&start, 1), startGain);
            if (ctx.hasP2p)
            {
                const auto & p2p = Access::fast(ctx.model).sc->propToPropByGrid[static_cast<std::size_t>(ctx.tmpl.gridId)];
                const FerryCaptureVisitor recordCb = [&](std::span<const ProductionFerryCaptureStop> caps, MilliFunds g) {
                    return recordCompactMemoChain(memo, ctx.minReqGain, ctx.horizon, caps, g);
                };
                FerryChainCtx fCtx{
                    ctx.model, ctx.input, ctx.tmpl, ctx.spawnTurn, ctx.horizon, ctx.capTurns, ctx.coverage,
                    ctx.origClaims, ctx.ferryBaseVal, p2p, {}, {}, {start}, ctx.capTurns, false, memo.bestGain,
                    recordCb, false, false, true, ctx.lastRiderFast, ctx.minReqGain, {}, ctx.work, ctx.committed,
                    {}, &ctx.staticApproaches};
                if (departureFuel && !ctx.tmpl.dawnFuelServiceByCell.empty())
                {
                    if (ctx.work != nullptr &&
                        !ctx.work->charge(static_cast<std::int64_t>(ctx.tmpl.dawnFuelServiceByCell.size())))
                        return nullptr;
                    fCtx.acquiredService.resize(ctx.tmpl.dawnFuelServiceByCell.size());
                    const auto firstCell = static_cast<std::size_t>(pr0.tile.y) * ctx.input.width + pr0.tile.x;
                    if (firstCell < fCtx.acquiredService.size() && !pr0.singleTurnStepActivate)
                        fCtx.acquiredService[firstCell] = 1;
                }
                for (std::size_t pi = 0; pi < ctx.ferryBaseVal.size(); ++pi)
                {
                    if (ctx.work != nullptr && !ctx.work->charge())
                        return nullptr;
                    const auto & pf = ctx.input.properties[pi];
                    if (pi == startPi || pf.blocked || (pf.owner == OwnerSign::Ours && !pf.singleTurnStepActivate) ||
                        Access::isPropGuardedUncovered(ctx.model, pi, ctx.coverage))
                    {
                        continue;
                    }
                    const std::int32_t minOwn = startFreeT + (pf.singleTurnStepActivate ? 0 : ctx.capTurns);
                    if (minOwn >= ctx.horizon || minOwn >= ctx.origClaims[pi])
                        continue;
                    const MilliFunds maxVal = rolePropertyStreamValue(
                        ctx.model, pi, minOwn, !Access::isPropHqBlocked(ctx.model, pi, ctx.coverage));
                    if (maxVal <= ctx.ferryBaseVal[pi])
                        continue;
                    if (p2p[startPi][pi] < std::numeric_limits<std::int32_t>::max())
                    {
                        fCtx.reachProps.push_back(pi);
                        if (pf.singleTurnStepActivate)
                            fCtx.anyFerrySingleTurn = true;
                    }
                }
                fCtx.minFStep = fCtx.anyFerrySingleTurn ? 1 : ctx.capTurns;
                fCtx.fVis.assign(fCtx.reachProps.size(), 0);
                const MilliFunds startPruneAtOrBelow = std::max(
                    memo.bestGain - startGain,
                    ctx.minReqGain > 0 ? (ctx.minReqGain - startGain - 1) : static_cast<MilliFunds>(-1));
                const MilliFunds tailUb = ferryTailUpperBound(fCtx, startFreeT, startPruneAtOrBelow);
                if (ctx.work != nullptr && ctx.work->exhausted)
                    return nullptr;
                if (startGain + tailUb > memo.bestGain && (ctx.minReqGain <= 0 || startGain + tailUb >= ctx.minReqGain))
                {
                    if (!searchFerryChain(fCtx, startPi, startFreeT, startGain, true, departureFuel, std::nullopt))
                        return nullptr;
                }
            }
            if (ctx.work != nullptr && ctx.work->exhausted)
                return nullptr;
            memo.computed = true;
            return &memo;
        }

        void evaluateCapperBoardingLegs(const UnifiedProductionModel & model,
                                        int tmplIdx, const ProductionUnitTemplate & tmpl, TilePoint capperOrigin,
                                        std::int32_t spawnTurn, std::int32_t horizon, std::int32_t capTurns,
                                        std::span<const double> coverage,
                                        const std::vector<std::int32_t> & origClaims,
                                        const std::vector<MilliFunds> & ferryBaseVal,
                                        const DynamicBitMask & capperFerrySeatState,
                                        const std::vector<FastCache::WaitingTransportBoardingLeg> & legs,
                                        std::span<const ProductionFerryBoarding> committed,
                                        bool isBought, bool hasP2p,
                                        MilliFunds & bestFerryGain,
                                        std::vector<std::pair<std::size_t, std::int32_t>> & bestFerryChain,
                                        std::ptrdiff_t & bestFerrySeat, bool & bestFerryIsBought,
                                        std::optional<ProductionFerryBoarding> & bestBoarding,
                                        const ProductionFerryBoarding * requiredBoarding = nullptr,
                                        const ProductionFerryEnumeration * enumerate = nullptr,
                                        const ProductionFerryWork * ferryWork = nullptr)
        {
            const auto & input = Access::input(model);
            const auto * work = enumerate != nullptr ? &enumerate->work : (isBought ? ferryWork : nullptr);
            const auto & fast = Access::fast(model);
            const auto & sc = *fast.sc;
            const bool finiteRider = isBought && !paidFerryPassengerFuelIsAmple(tmpl, horizon);
            const bool allowFast = !input.disableSearchBounds;
            const bool compactOffers = enumerate != nullptr && enumerate->compactHullOffers;
            const bool soloQuoteFast = allowFast && enumerate == nullptr && requiredBoarding == nullptr && !finiteRider;
            const bool lastRiderFast = (allowFast && enumerate != nullptr && !enumerate->expandFootprints && !compactOffers && !finiteRider) || soloQuoteFast;
            const bool allowUnblockedArrivePrune = allowFast &&
                ((enumerate != nullptr && !enumerate->expandFootprints && !compactOffers) ||
                 (enumerate == nullptr && requiredBoarding == nullptr));
            const MilliFunds minReqGain = enumerate != nullptr ? enumerate->minRequiredGain : 0;
            const PaidFerryLegFilter * const legFilter = enumerate != nullptr ? enumerate->legFilter : nullptr;
            constexpr int FERRY_START_KEY_PROP_SHIFT = 32;
            PaidFerryVacateCache vacateCache;
            FerryChainCtx::StaticApproachCache staticApproaches;
            UncommittedArrivalMemo uncommittedArrivalMemo;
            std::unordered_set<ProductionFerryBoarding, FerryBookingHash> visitedBookings;
            std::set<std::pair<MilliFunds, ClaimSchedule>> visitedClaimSchedules;
            std::unordered_map<std::uint64_t, std::int32_t> bestLastRiderStartFuel;
            std::vector<std::int32_t> bestUnblockedArrive(
                allowUnblockedArrivePrune ? ferryBaseVal.size() : 0, UNIFIED_PROD_UNREACHABLE_TURNS);
            BestItineraryMap bestByItinerary;
            const bool useCompactChainMemo = allowFast && enumerate != nullptr &&
                requiredBoarding == nullptr && horizon > 0 &&
                ((compactOffers && committed.empty()) || minReqGain > 0);
            const std::span<const ProductionFerryBoarding> compactCommitted =
                compactOffers ? committed : std::span<const ProductionFerryBoarding>{};
            std::vector<CompactChainMemoEntry> compactChainMemo(
                useCompactChainMemo ? (ferryBaseVal.size() * static_cast<std::size_t>(horizon)) : 0);
            std::unordered_map<std::uint64_t, CompactChainMemoEntry> compactFiniteChainMemo;
            const bool mapHasSingleTurn = std::ranges::any_of(
                input.properties, &ProductionCapturableProperty::singleTurnStepActivate);
            CompactChainResolveCtx compactChainCtx{
                model, input, tmpl, spawnTurn, horizon, capTurns, coverage, origClaims, ferryBaseVal,
                hasP2p, true, mapHasSingleTurn, minReqGain, work, compactCommitted, staticApproaches, compactChainMemo,
                compactFiniteChainMemo};
            std::map<std::size_t, std::int32_t> firstCaptureDeadlines;
            const auto firstUsefulCaptureDeadline = [&](std::size_t prop) {
                const auto lookup = 1 + static_cast<std::int64_t>(std::bit_width(firstCaptureDeadlines.size()));
                if (work != nullptr && !work->charge(lookup))
                    return 0;
                if (const auto it = firstCaptureDeadlines.find(prop); it != firstCaptureDeadlines.end())
                    return it->second;
                const auto & property = input.properties[prop];
                const auto capture = property.singleTurnStepActivate ? 0 : capTurns;
                auto last = std::min(horizon, origClaims[prop]) - 1;
                if (property.owner == OwnerSign::Neutral && property.enemyCapperTurn < UNIFIED_PROD_UNREACHABLE_TURNS)
                {
                    const auto latestArrival = property.enemyCapperTurn + (property.singleTurnStepActivate ? -1 : 1);
                    last = std::min(last, latestArrival + capture);
                }
                const bool includeHq = !Access::isPropHqBlocked(model, prop, coverage);
                for (; last >= capture; --last)
                {
                    if (work != nullptr && !work->charge())
                        return 0;
                    if (rolePropertyStreamValue(model, prop, last, includeHq) > ferryBaseVal[prop])
                        break;
                }
                // PriceLanding needs a positive first claim before growing a
                // capture chain. Keep every earlier date up to the last one
                // that can pass that exact value test.
                const auto deadline = last >= capture ? last + 1 : 0;
                firstCaptureDeadlines.emplace(prop, deadline);
                return deadline;
            };
            const auto canClaim = [&](std::size_t property) {
                const auto & facts = input.properties[property];
                return !facts.blocked && (facts.owner != OwnerSign::Ours || facts.singleTurnStepActivate);
            };
            const auto priceLanding = [&](std::size_t startPi, std::int32_t arriveT, std::ptrdiff_t chosenSlot,
                                          std::optional<ProductionFerryBoarding> boarding,
                                          std::optional<std::int32_t> fuelOnArrival = std::nullopt,
                                          std::span<const ProductionFerryMovementStop> approach = {}) -> bool {
                if (!canClaim(startPi))
                    return work == nullptr || !work->exhausted;
                const auto & pr0 = input.properties[startPi];
                const bool releaseCaptureLanding = boarding && boarding->landing == pr0.tile &&
                    boarding->landingReleaseTurn < horizon;
                const bool endsAfterVacating = boarding && boarding->vacateStop != INVALID_TILE;
                if (boarding)
                {
                    boarding->firstProperty = startPi;
                    boarding->arrivalTurn = arriveT;
                    if (requiredBoarding != nullptr && !sameFerryBookingSchedule(*boarding, *requiredBoarding))
                        return work == nullptr || !work->exhausted;
                    if (allowUnblockedArrivePrune && requiredBoarding == nullptr &&
                        !releaseCaptureLanding && !endsAfterVacating)
                    {
                        const auto startKey = (static_cast<std::uint64_t>(startPi) << FERRY_START_KEY_PROP_SHIFT) |
                            static_cast<std::uint64_t>(static_cast<std::uint32_t>(arriveT));
                        const std::int32_t effFuel = fuelOnArrival.value_or(std::numeric_limits<std::int32_t>::max());
                        const auto [it, inserted] = bestLastRiderStartFuel.try_emplace(startKey, effFuel);
                        if (!inserted)
                        {
                            if (effFuel <= it->second)
                                return work == nullptr || !work->exhausted;
                            it->second = effFuel;
                        }
                    }
                }
                if (pr0.owner == OwnerSign::Neutral && pr0.enemyCapperTurn < UNIFIED_PROD_UNREACHABLE_TURNS &&
                    (pr0.singleTurnStepActivate ? (pr0.enemyCapperTurn <= arriveT)
                                                : (pr0.enemyCapperTurn + 1 < arriveT)))
                {
                    return work == nullptr || !work->exhausted;
                }
                const std::int32_t startOwn = pr0.singleTurnStepActivate ? arriveT : (arriveT + capTurns);
                const std::int32_t startFreeT = pr0.singleTurnStepActivate ? (arriveT + 1) : startOwn;
                if (startOwn >= horizon || startOwn >= origClaims[startPi] ||
                    (boarding && ferryPassengerOccupiesTile(input, committed, pr0.tile, arriveT,
                        pr0.singleTurnStepActivate ? arriveT : startOwn - 1, work)))
                    return work == nullptr || !work->exhausted;
                std::optional<std::int32_t> departureFuel;
                if (fuelOnArrival)
                {
                    const auto result = paidFerryPassengerFuelThroughCapture(input, tmpl, pr0, arriveT, startOwn,
                                                                                 *fuelOnArrival, work);
                    if (!result.captured)
                        return work == nullptr || !work->exhausted;
                    departureFuel = result.departure;
                }
                const MilliFunds startVal = rolePropertyStreamValue(
                    model, startPi, startOwn, !Access::isPropHqBlocked(model, startPi, coverage));
                const MilliFunds startGain = std::max<MilliFunds>(0, startVal - ferryBaseVal[startPi]);
                if (startGain <= 0)
                    return work == nullptr || !work->exhausted;
                const auto required = requiredBoarding == nullptr ? std::span<const ProductionFerryCaptureStop>{} :
                    std::span<const ProductionFerryCaptureStop>(requiredBoarding->captures);
                BestItineraryOffer * bestItPtr = nullptr;
                if (compactOffers && boarding)
                {
                    const HullItineraryKey hKey{
                        boarding->hull, boarding->embark.x, boarding->embark.y,
                        boarding->dock.x, boarding->dock.y, boarding->landing.x, boarding->landing.y,
                        boarding->boardTurn, boarding->unloadTurn,
                        boarding->unloadOpening.x, boarding->unloadOpening.y};
                    bestItPtr = &bestByItinerary[hKey];
                    bestItPtr->key = hKey;
                }
                const FerryCaptureVisitor visitChain = [&](std::span<const ProductionFerryCaptureStop> captures, MilliFunds gain) {
                    if (!required.empty() && !std::ranges::equal(required, captures))
                        return true;
                    if (boarding && !endsAfterVacating)
                    {
                        const auto & last = captures.back();
                        const auto & property = input.properties[last.property];
                        const auto afterCapture = std::max(last.completionTurn, last.arrivalTurn + 1);
                        if (ferryPassengerOccupiesTile(input, committed, property.tile, afterCapture, horizon - 1, work))
                            return work == nullptr || !work->exhausted;
                    }
                    if (enumerate != nullptr)
                    {
                        if (gain < minReqGain)
                            return true;
                        if (compactOffers && bestItPtr != nullptr)
                        {
                            if (gain < bestItPtr->gain)
                                return true;
                            ClaimSchedule schedule;
                            schedule.reserve(captures.size());
                            for (const auto & stop : captures)
                                schedule.emplace_back(stop.property, stop.completionTurn);
                            if (gain == bestItPtr->gain && !bestItPtr->schedule.empty() && !(schedule < bestItPtr->schedule))
                                return true;
                            if (!work->charge(2 * ferryCaptureJournalSize(captures)))
                                return false;
                            auto candidate = *boarding;
                            candidate.captures.assign(captures.begin(), captures.end());
                            if (captures.size() > 1 && candidate.landing == pr0.tile)
                                candidate.landingReleaseTurn = captures.front().releaseTurn;
                            bestItPtr->gain = gain;
                            bestItPtr->boarding = std::move(candidate);
                            bestItPtr->schedule = std::move(schedule);
                            return true;
                        }
                        if (!enumerate->expandFootprints)
                        {
                            // With no other paid rider, only the ordered payment dates,
                            // final capture tile and gain survive in the continuation.
                            const auto lookupCost = 1 + static_cast<std::int64_t>(std::bit_width(visitedClaimSchedules.size()));
                            if (!work->charge(lookupCost * static_cast<std::int64_t>(captures.size())))
                                return false;
                            ClaimSchedule schedule;
                            schedule.reserve(captures.size());
                            for (const auto & stop : captures)
                                schedule.emplace_back(stop.property, stop.completionTurn);
                            if (!visitedClaimSchedules.emplace(gain, std::move(schedule)).second)
                                return true;
                        }
                        if (!work->charge(2 * ferryCaptureJournalSize(captures)))
                            return false;
                        auto candidate = *boarding;
                        candidate.captures.assign(captures.begin(), captures.end());
                        if (captures.size() > 1 && candidate.landing == pr0.tile)
                            candidate.landingReleaseTurn = captures.front().releaseTurn;
                        if (!enumerate->expandFootprints)
                            return enumerate->visit(candidate, gain);
                        const auto [position, inserted] = visitedBookings.insert(std::move(candidate));
                        return !inserted || enumerate->visit(*position, gain);
                    }
                    if (gain > bestFerryGain)
                    {
                        bestFerryGain = gain;
                        bestFerryChain.clear();
                        for (const auto & stop : captures)
                            bestFerryChain.emplace_back(stop.property, stop.completionTurn);
                        bestFerrySeat = chosenSlot;
                        bestFerryIsBought = boarding.has_value();
                        bestBoarding = boarding;
                        if (bestBoarding)
                        {
                            bestBoarding->captures.assign(captures.begin(), captures.end());
                            if (captures.size() > 1 && bestBoarding->landing == pr0.tile)
                                bestBoarding->landingReleaseTurn = captures.front().releaseTurn;
                        }
                    }
                    return true;
                };
                if (work != nullptr && !work->charge(static_cast<std::int64_t>(approach.size())))
                    return false;
                const ProductionFerryCaptureStop start{startPi, arriveT, startOwn,
                    endsAfterVacating ? boarding->landingReleaseTurn : horizon, {approach.begin(), approach.end()}};
                if ((!releaseCaptureLanding || endsAfterVacating) && !visitChain(std::span(&start, 1), startGain))
                    return false;
                if (!hasP2p || endsAfterVacating || required.size() == 1)
                    return true;
                const bool emitAlternatives = enumerate != nullptr && !compactOffers;
                // Pre-screen with exact unconstrained Dumas-pruned max chain before emitting alternatives under minReqGain.
                if (emitAlternatives && minReqGain > 0 && useCompactChainMemo && !releaseCaptureLanding &&
                    !endsAfterVacating && required.empty())
                {
                    const auto * memo = resolveCompactFerryChain(compactChainCtx, startPi, arriveT);
                    if (memo == nullptr)
                        return work == nullptr || !work->exhausted;
                    if (memo->bestGain < minReqGain)
                        return true;
                }
                MilliFunds & chainBestGain = bestItPtr != nullptr ? bestItPtr->gain : bestFerryGain;
                const auto & p2p = sc.propToPropByGrid[static_cast<std::size_t>(tmpl.gridId)];
                const bool effectiveLastRiderFast = lastRiderFast || (allowUnblockedArrivePrune && !fuelOnArrival.has_value());
                FerryChainCtx fCtx{
                    model, input, tmpl, spawnTurn, horizon, capTurns, coverage, origClaims, ferryBaseVal,
                    p2p, {}, {}, {start}, capTurns, false, chainBestGain, visitChain, emitAlternatives,
                    enumerate != nullptr && enumerate->expandFootprints, compactOffers, effectiveLastRiderFast, minReqGain,
                    required, work, committed, {}, &staticApproaches};
                if (departureFuel && !tmpl.dawnFuelServiceByCell.empty())
                {
                    if (work != nullptr && !work->charge(static_cast<std::int64_t>(tmpl.dawnFuelServiceByCell.size())))
                        return work == nullptr || !work->exhausted;
                    fCtx.acquiredService.resize(tmpl.dawnFuelServiceByCell.size());
                    const auto firstCell = static_cast<std::size_t>(pr0.tile.y) * input.width + pr0.tile.x;
                    if (firstCell < fCtx.acquiredService.size() && !pr0.singleTurnStepActivate)
                        fCtx.acquiredService[firstCell] = 1;
                }
                for (std::size_t pi = 0; pi < ferryBaseVal.size(); ++pi)
                {
                    if (work != nullptr && !work->charge())
                        return work == nullptr || !work->exhausted;
                    if (pi == startPi || !canClaim(pi) || Access::isPropGuardedUncovered(model, pi, coverage))
                    {
                        continue;
                    }
                    const auto & pf = input.properties[pi];
                    const std::int32_t minOwn = startFreeT + (pf.singleTurnStepActivate ? 0 : capTurns);
                    if (minOwn >= horizon || minOwn >= origClaims[pi])
                        continue;
                    const MilliFunds maxVal = rolePropertyStreamValue(
                        model, pi, minOwn, !Access::isPropHqBlocked(model, pi, coverage));
                    if (maxVal <= ferryBaseVal[pi])
                        continue;
                    if (p2p[startPi][pi] < std::numeric_limits<std::int32_t>::max())
                    {
                        fCtx.reachProps.push_back(pi);
                        if (pf.singleTurnStepActivate)
                            fCtx.anyFerrySingleTurn = true;
                    }
                }
                fCtx.minFStep = fCtx.anyFerrySingleTurn ? 1 : capTurns;
                fCtx.fVis.assign(fCtx.reachProps.size(), 0);
                MilliFunds startPruneAtOrBelow = -1;
                if (required.empty())
                {
                    if (emitAlternatives)
                        startPruneAtOrBelow = minReqGain > 0 ? (minReqGain - startGain - 1) : -1;
                    else
                        startPruneAtOrBelow = std::max(
                            chainBestGain - startGain,
                            minReqGain > 0 ? (minReqGain - startGain - 1) : static_cast<MilliFunds>(-1));
                }
                const MilliFunds tailUb = ferryTailUpperBound(fCtx, startFreeT, startPruneAtOrBelow);
                const bool startCanChain = !required.empty() ||
                    (emitAlternatives
                        ? (minReqGain <= 0 || startGain + tailUb >= minReqGain)
                        : (startGain + tailUb > chainBestGain && (minReqGain <= 0 || startGain + tailUb >= minReqGain)));
                if (startCanChain)
                {
                    const auto clearance = releaseCaptureLanding ?
                        std::optional<std::int32_t>(boarding->landingReleaseTurn - 1) : std::nullopt;
                    return searchFerryChain(fCtx, startPi, startFreeT, startGain, boarding.has_value(), departureFuel, clearance);
                }
                return work == nullptr || !work->exhausted;
            };
            const auto cellOf = [&](TilePoint tile) {
                return static_cast<std::size_t>(tile.y) * input.width + tile.x;
            };
            for (const auto & leg : legs)
            {
                if (work != nullptr && !work->charge())
                    return;
                const std::ptrdiff_t chosenSlot = firstFreeFerrySeat(capperFerrySeatState, leg.slotStart, leg.slotCount, isBought);
                const std::size_t prop = static_cast<std::size_t>(leg.propIdx);
                if (chosenSlot < 0 || prop >= ferryBaseVal.size() || !canClaim(prop) ||
                    Access::isPropGuardedUncovered(model, prop, coverage))
                    continue;
                if (!isBought)
                {
                    priceLanding(prop, spawnTurn + leg.arriveTurns, chosenSlot, std::nullopt);
                    continue;
                }

                const std::ptrdiff_t hull = leg.slotStart - 1;
                if (requiredBoarding != nullptr &&
                    (requiredBoarding->hull != hull || requiredBoarding->firstProperty != prop))
                    continue;
                if (legFilter != nullptr && legFilter->hull != hull)
                    continue;
                int freeSeats = 0;
                for (int seat = 0; seat < leg.slotCount; ++seat)
                    freeSeats += !capperFerrySeatState.test(static_cast<std::size_t>(leg.slotStart + seat));
                const auto & vessel = input.templates[static_cast<std::size_t>(leg.hullTemplate)];
                const auto & captureProperty = input.properties[prop];
                const bool canRefresh = vessel.refreshesTransportPassengersAtDawn && tmpl.preservesPassengerActivationAtDawn;
                const auto optimisticArrival = spawnTurn + leg.arriveTurns - canRefresh;
                const auto completionLowerBound = optimisticArrival + (captureProperty.singleTurnStepActivate ? 0 : capTurns);
                if (completionLowerBound >= std::min(horizon, origClaims[prop]))
                    continue;
                const auto captureBefore = firstUsefulCaptureDeadline(prop);
                if (completionLowerBound >= captureBefore)
                    continue;
                std::vector<MilliFunds> propChainUbByArrive;
                const bool needPropChainUb = minReqGain > 0 || soloQuoteFast;
                if (needPropChainUb)
                {
                    fillOptimisticPropChainUpperBounds(
                        model, prop, horizon, capTurns, coverage, origClaims, ferryBaseVal, hasP2p, tmpl.gridId,
                        propChainUbByArrive);
                }
                const auto lookupPropChainUb = [&](std::int32_t arriveT) noexcept -> MilliFunds {
                    if (arriveT < 0)
                        arriveT = 0;
                    return static_cast<std::size_t>(arriveT) < propChainUbByArrive.size()
                        ? propChainUbByArrive[static_cast<std::size_t>(arriveT)] : 0;
                };
                if (minReqGain > 0 && lookupPropChainUb(optimisticArrival) < minReqGain)
                    continue;
                if (soloQuoteFast && bestFerryGain > 0 && lookupPropChainUb(optimisticArrival) <= bestFerryGain)
                    continue;
                const auto & capperGrid = input.grids[static_cast<std::size_t>(tmpl.gridId)];
                const auto & vesselGrid = input.grids[static_cast<std::size_t>(vessel.gridId)];
                std::vector<std::pair<TilePoint, TilePoint>> routes;
                if (requiredBoarding != nullptr)
                    routes.emplace_back(requiredBoarding->embark, requiredBoarding->dock);
                else if (enumerate == nullptr)
                    routes.emplace_back(leg.embark, leg.dock);
                const auto addRoute = [&](TilePoint embark, TilePoint dock) {
                    const std::pair route{embark, dock};
                    if (std::ranges::find(routes, route) == routes.end())
                        routes.push_back(route);
                };
                for (const auto & ride : committed)
                {
                    if (requiredBoarding == nullptr && enumerate == nullptr && ride.hull == hull)
                    {
                        addRoute(ride.embark, ride.dock);
                        addRoute(ride.embark, leg.dock);
                        addRoute(leg.embark, ride.dock);
                    }
                }
                const auto immobileOccupant = [&](TilePoint tile) {
                    const auto cell = cellOf(tile);
                    return cell < input.immobileFerryOccupancy.size() &&
                        input.immobileFerryOccupancy[cell] != FerryOccupant::Empty;
                };
                const auto allowedStop = [&](TilePoint tile, std::span<const std::uint8_t> mask) {
                    if (!capperGrid.tileEnterable(tile.x, tile.y) || !vesselGrid.tileEnterable(tile.x, tile.y) ||
                        immobileOccupant(tile))
                        return false;
                    const auto cell = cellOf(tile);
                    return mask.empty() || (cell < mask.size() && mask[cell] != 0);
                };
                // Embark alternatives can reach the same witnessed unload state.
                // Jobs that observe the hull schedule must keep all histories.
                const bool mergeUnloadStates = requiredBoarding == nullptr &&
                    (enumerate == nullptr || (!enumerate->expandFootprints && !compactOffers));
                using UnloadPhase = std::tuple<std::size_t, std::size_t, bool, std::int32_t>;
                std::map<UnloadPhase, std::int32_t> pricedUnloadFuel;
                const auto quoteRoute = [&](TilePoint embark, TilePoint dock, std::optional<std::int32_t> sailHint = std::nullopt) {
                    if (legFilter != nullptr && (embark != legFilter->embark || dock != legFilter->dock))
                        return;
                    if (!allowedStop(embark, vessel.canLoadAtCell) || !allowedStop(dock, vessel.canUnloadAtCell))
                        return;
                    const auto walkToBoard = Access::exactPaidFerryMoveTurns(model, tmpl, capperOrigin, cellOf(embark), work);
                    const auto sail = sailHint ? *sailHint :
                        Access::exactPaidFerryMoveTurns(model, vessel, embark, cellOf(dock), work);
                    if (walkToBoard >= UNIFIED_PROD_UNREACHABLE_TURNS || sail >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        return;
                    // A rider on the rendezvous must leave it before LOAD.
                    const bool departBeforeBoarding = embark == capperOrigin;
                    const auto firstBoard = spawnTurn + std::max(1, walkToBoard) + departBeforeBoarding;
                    const auto sailTurns = std::max(1, sail);
                    for (const EntryDirection direction : ENTRY_DIRECTIONS)
                    {
                        const StepVector step = entryStep(direction);
                        const TilePoint landing{dock.x + step.dx, dock.y + step.dy};
                        if ((requiredBoarding != nullptr && requiredBoarding->landing != landing) ||
                            (legFilter != nullptr && legFilter->landing != landing) ||
                            capperGrid.cost(landing.x, landing.y, direction) <= 0 || immobileOccupant(landing))
                            continue;
                        const auto target = input.properties[prop].tile;
                        const auto walk = Access::exactPaidFerryMoveTurns(model, tmpl, landing, cellOf(target), work);
                        if (walk >= UNIFIED_PROD_UNREACHABLE_TURNS)
                            continue;
                        const bool stepActivation = input.properties[prop].singleTurnStepActivate;
                        const bool capturesOnLanding = landing == target;
                        const auto capture = stepActivation ? 0 : capTurns;
                        const ProductionFerryBoarding route{hull, embark, dock, landing};
                        const auto quoteLanding = [&](bool refreshedPassenger) {
                            const auto landToTarget = std::max(0, walk - 1) + !refreshedPassenger;
                            const auto deadline = captureBefore - capture - landToTarget;
                            const bool datedMovement = finiteRider || !committed.empty() || enumerate != nullptr || requiredBoarding != nullptr;
                            if (!datedMovement && !departBeforeBoarding && !capturesOnLanding && walk <= 1)
                            {
                                const auto ride = findProductionFerryBoarding(model, vessel, leg.hullOrigin, spawnTurn + 1, freeSeats,
                                    committed, route, firstBoard, deadline, sailTurns, false, refreshedPassenger,
                                    requiredBoarding, nullptr, work, leg.hullTemplate);
                                if (ride)
                                    priceLanding(prop, ride->unloadTurn + landToTarget, -1, ride);
                                return;
                            }
                            const ProductionFerryVisitor visit = [&](ProductionFerryBoarding ride) {
                                if (legFilter != nullptr &&
                                    ((legFilter->boardTurn != PaidFerryLegFilter::INVALID_TURN && ride.boardTurn != legFilter->boardTurn) ||
                                     (legFilter->unloadTurn != PaidFerryLegFilter::INVALID_TURN && ride.unloadTurn != legFilter->unloadTurn)))
                                    return true;
                                ride.firstProperty = prop;
                                const auto firstArrival = ride.unloadTurn + landToTarget;
                                const auto unloadFuel = finiteRider || departBeforeBoarding
                                    ? paidFerryPassengerFuelAtUnload(model, tmplIdx, tmpl, vessel, capperOrigin,
                                        spawnTurn + 1, ride, work)
                                    : 0;
                                if (unloadFuel < 0)
                                    return work == nullptr || !work->exhausted;
                                if (mergeUnloadStates)
                                {
                                    const auto lookup = 1 + static_cast<std::int64_t>(std::bit_width(pricedUnloadFuel.size()));
                                    if (work != nullptr && !work->charge(lookup))
                                        return false;
                                    const UnloadPhase phase{cellOf(dock), cellOf(landing), refreshedPassenger, ride.unloadTurn};
                                    const auto moveFuel = finiteRider ? unloadFuel : 0;
                                    const auto [entry, inserted] = pricedUnloadFuel.try_emplace(phase, moveFuel);
                                    // A feasible unload with more fuel preserves the
                                    // arrival and capture possibilities on this calendar.
                                    if (!inserted && moveFuel <= entry->second)
                                        return true;
                                    entry->second = moveFuel;
                                }
                                if (!datedMovement && !capturesOnLanding && walk <= 1)
                                {
                                    ride.arrivalTurn = firstArrival;
                                    return priceLanding(prop, firstArrival, -1, ride);
                                }
                                const bool compactEmpty = compactOffers && committed.empty() &&
                                    requiredBoarding == nullptr && allowFast;
                                const bool lastEmpty = allowUnblockedArrivePrune && committed.empty() &&
                                    requiredBoarding == nullptr;
                                const bool noFootprintEmpty = compactEmpty || lastEmpty;
                                const bool allowVacateForTrip = !noFootprintEmpty;
                                const bool tripFuelAmple = !finiteRider ||
                                    postUnloadPassengerFuelIsAmple(
                                        tmpl, ride.unloadTurn, ride.unloadTurn + !refreshedPassenger,
                                        horizon, capTurns, mapHasSingleTurn, allowVacateForTrip, unloadFuel);
                                const bool compactFastPath = compactEmpty && tripFuelAmple;
                                const bool tripLastRiderFast = allowUnblockedArrivePrune && tripFuelAmple;
                                const auto arrivalMin = requiredBoarding == nullptr ? firstArrival :
                                    std::max(firstArrival, requiredBoarding->arrivalTurn);
                                const auto quoteEnd = std::min(captureBefore - capture,
                                    (datedMovement && !compactFastPath) ? horizon : firstArrival + 1);
                                const auto arrivalEnd = requiredBoarding == nullptr ? quoteEnd :
                                    std::min(quoteEnd, requiredBoarding->arrivalTurn + 1);
                                if (arrivalMin >= arrivalEnd)
                                    return true;
                                if (soloQuoteFast && bestFerryGain > 0 && lookupPropChainUb(firstArrival) <= bestFerryGain)
                                    return false;
                                if (tripLastRiderFast && requiredBoarding == nullptr &&
                                    !paidFerryRouteCanMeetBookings(model, tmpl, landing,
                                        ride.unloadTurn + !refreshedPassenger, horizon, committed, work))
                                {
                                    bestUnblockedArrive[prop] = std::min(bestUnblockedArrive[prop], firstArrival);
                                    const auto fastKey = (static_cast<std::uint64_t>(prop) << FERRY_START_KEY_PROP_SHIFT) |
                                        static_cast<std::uint64_t>(static_cast<std::uint32_t>(firstArrival));
                                    if (const auto hit = bestLastRiderStartFuel.find(fastKey);
                                        hit != bestLastRiderStartFuel.end() &&
                                        hit->second == std::numeric_limits<std::int32_t>::max())
                                    {
                                        return false;
                                    }
                                    ride.arrivalTurn = firstArrival;
                                    if (capturesOnLanding)
                                    {
                                        ride.landingReleaseTurn = horizon;
                                        priceLanding(prop, firstArrival, -1, ride);
                                        return false;
                                    }
                                    if (walk <= 1)
                                    {
                                        priceLanding(prop, firstArrival, -1, ride);
                                        return false;
                                    }
                                    std::vector<ProductionFerryMovementStop> singleApproach;
                                    if (lookupStaticFerryApproach(input, tmpl, landing, target,
                                            ride.unloadTurn + !refreshedPassenger, firstArrival, false, work,
                                            staticApproaches, singleApproach))
                                    {
                                        ride.landingReleaseTurn = ferryReleaseFromApproach(
                                            landing, ride.unloadTurn + !refreshedPassenger, singleApproach);
                                        priceLanding(prop, firstArrival, -1, ride, std::nullopt, singleApproach);
                                    }
                                    // Earliest feasible unload with ample fuel dominates all later unloads on an uncontested island.
                                    return false;
                                }
                                if (compactFastPath)
                                {
                                    const auto * memo = resolveCompactFerryChain(compactChainCtx, prop, firstArrival);
                                    if (memo == nullptr)
                                        return false;
                                    // Best chain gain is monotonically non-increasing in arrival turn, so later unloads cannot qualify.
                                    if (memo->bestGain <= 0 || memo->bestGain < minReqGain)
                                        return false;
                                    std::vector<ProductionFerryMovementStop> compactApproach;
                                    if (!capturesOnLanding && walk > 1)
                                    {
                                        if (!lookupStaticFerryApproach(input, tmpl, landing, target,
                                                ride.unloadTurn + !refreshedPassenger, firstArrival, true, work,
                                                staticApproaches, compactApproach))
                                            return work == nullptr || !work->exhausted;
                                    }
                                    return recordCompactItineraryFromMemo(
                                        input, horizon, capTurns, work, ride, prop, firstArrival, capturesOnLanding,
                                        refreshedPassenger, compactApproach, *memo, bestByItinerary);
                                }
                                const bool replayMovement = !tripFuelAmple || arrivalEnd > ride.unloadTurn + !refreshedPassenger + 1 ||
                                    paidFerryRouteCanMeetBookings(model, tmpl, landing, ride.unloadTurn + !refreshedPassenger,
                                        arrivalEnd, committed, work);
                                auto lastRelease = capturesOnLanding ? horizon : arrivalEnd;
                                if (lastRelease > ride.landingReleaseTurn)
                                {
                                    lastRelease = ferryLandingReleaseDeadline(input, committed, landing, ride.unloadTurn,
                                        lastRelease, work);
                                    if (work != nullptr && work->exhausted)
                                        return false;
                                }
                                const auto firstRelease = requiredBoarding == nullptr ? ride.landingReleaseTurn :
                                    std::max(ride.landingReleaseTurn, requiredBoarding->landingReleaseTurn);
                                if (requiredBoarding != nullptr)
                                    lastRelease = std::min(lastRelease, requiredBoarding->landingReleaseTurn);
                                if (compactFastPath && !capturesOnLanding)
                                    lastRelease = std::min(lastRelease, firstRelease);
                                const bool singlePassNoVacate = compactFastPath || noFootprintEmpty ||
                                    (allowUnblockedArrivePrune && lastRelease >= horizon);
                                std::vector<std::int32_t> arrivalFuel(static_cast<std::size_t>(arrivalEnd - arrivalMin));
                                std::vector<std::vector<ProductionFerryMovementStop>> approaches(arrivalFuel.size());
                                const auto requiredApproach = requiredBoarding == nullptr || requiredBoarding->captures.empty() ?
                                    std::nullopt : std::optional(std::span<const ProductionFerryMovementStop>(
                                        requiredBoarding->captures.front().approach));
                                if (capturesOnLanding)
                                {
                                    const UncommittedArrivalEntry * cachedArr = nullptr;
                                    if (replayMovement && noFootprintEmpty && requiredBoarding == nullptr)
                                    {
                                        cachedArr = probeOrFetchUncommittedArrivals(
                                            input, tmpl, horizon, capTurns, mapHasSingleTurn, landing, cellOf(landing),
                                            target, cellOf(target), ride.unloadTurn, !refreshedPassenger, unloadFuel,
                                            tripFuelAmple, arrivalMin, arrivalEnd, false, work, uncommittedArrivalMemo);
                                        if (cachedArr == nullptr)
                                            return false;
                                    }
                                    else if (replayMovement && !paidFerryPassengerFuelAtArrivals(input, tmpl, landing, ride.unloadTurn,
                                            !refreshedPassenger, unloadFuel, target, arrivalMin, arrivalFuel, work, std::nullopt, {}, committed,
                                            tripFuelAmple, nullptr, {approaches, requiredApproach}))
                                    {
                                        return false;
                                    }
                                    const auto capFuelSpan = cachedArr != nullptr
                                        ? std::span<const std::int32_t>(cachedArr->arrivalFuel)
                                        : std::span<const std::int32_t>(arrivalFuel);
                                    const auto capAppSpan = cachedArr != nullptr
                                        ? std::span<const std::vector<ProductionFerryMovementStop>>(cachedArr->approaches)
                                        : std::span<const std::vector<ProductionFerryMovementStop>>(approaches);
                                    std::int32_t bestFuelAcrossArrives = -1;
                                    for (auto arrive = arrivalMin; arrive < arrivalEnd; ++arrive)
                                    {
                                        const auto arrival = capFuelSpan[arrive - arrivalMin];
                                        if (replayMovement && arrival < 0)
                                            continue;
                                        if (noFootprintEmpty && replayMovement)
                                        {
                                            if (arrival <= bestFuelAcrossArrives)
                                                continue;
                                            bestFuelAcrossArrives = arrival;
                                        }
                                        const bool arriveFuelAmple = tripFuelAmple ||
                                            postUnloadPassengerFuelIsAmple(
                                                tmpl, arrive, arrive + (stepActivation ? 1 : capTurns),
                                                horizon, capTurns, mapHasSingleTurn, !singlePassNoVacate, arrival);
                                        const auto & approach = capAppSpan[arrive - arrivalMin];
                                        if (compactEmpty && useCompactChainMemo)
                                        {
                                            const auto fuelOpt = arriveFuelAmple
                                                ? std::optional<std::int32_t>{} : std::optional<std::int32_t>(arrival);
                                            const auto * memo = resolveCompactFerryChain(compactChainCtx, prop, arrive, fuelOpt);
                                            if (memo == nullptr)
                                                return false;
                                            if (memo->bestGain > 0 && memo->bestGain >= minReqGain &&
                                                !recordCompactItineraryFromMemo(
                                                    input, horizon, capTurns, work, ride, prop, arrive, true,
                                                    refreshedPassenger, approach, *memo, bestByItinerary))
                                            {
                                                return false;
                                            }
                                            if (arriveFuelAmple)
                                                break;
                                            continue;
                                        }
                                        const auto priceFootprint = [&](std::int32_t arrivalAtCapture,
                                            std::span<const ProductionFerryMovementStop> approach) {
                                            const bool fpAmple = tripFuelAmple ||
                                                postUnloadPassengerFuelIsAmple(
                                                    tmpl, arrive, arrive + (stepActivation ? 1 : capTurns),
                                                    horizon, capTurns, mapHasSingleTurn, !singlePassNoVacate,
                                                    arrivalAtCapture);
                                            const auto fuel = fpAmple
                                                ? std::optional<std::int32_t>{}
                                                : std::optional<std::int32_t>(arrivalAtCapture);
                                            const auto captured = fuel ? paidFerryPassengerFuelThroughCapture(input, tmpl,
                                                input.properties[prop], arrive, arrive + capture, *fuel, work) :
                                                PaidFerryCaptureFuel{true, tmpl.maxFuel};
                                            if (!captured.captured)
                                                return work == nullptr || !work->exhausted;
                                            const auto firstDeparture = arrive + (stepActivation ? 1 : capture);
                                            const auto relStart = std::max(firstRelease, firstDeparture + 1);
                                            const auto relBegin = (singlePassNoVacate && lastRelease >= relStart) ? lastRelease : relStart;
                                            for (auto release = relBegin; release <= lastRelease; ++release)
                                            {
                                                if (work != nullptr && !work->charge())
                                                    return false;
                                                ride.arrivalTurn = arrive;
                                                ride.landingReleaseTurn = release;
                                                const auto evaluateRide = [&] { return priceLanding(prop, arrive, -1, ride, fuel, approach); };
                                                if (requiredBoarding == nullptr || requiredBoarding->vacateStop == INVALID_TILE)
                                                {
                                                    // An early release without a terminal stop is certified by a later capture.
                                                    ride.vacateStop = INVALID_TILE;
                                                    if (!evaluateRide())
                                                        return false;
                                                }
                                                if (!singlePassNoVacate && release < horizon &&
                                                    (requiredBoarding == nullptr || requiredBoarding->vacateStop != INVALID_TILE))
                                                {
                                                    const bool visited = visitPaidFerryPassengerVacateStops(input, tmpl, landing,
                                                        firstDeparture, release - 1, captured.departure, !stepActivation, committed, work,
                                                        vacateCache, requiredBoarding == nullptr ? INVALID_TILE : requiredBoarding->vacateStop,
                                                        [&](TilePoint stop) {
                                                            ride.vacateStop = stop;
                                                            return evaluateRide();
                                                        });
                                                    if (!visited)
                                                        return false;
                                                }
                                            }
                                            return true;
                                        };
                                        if (!priceFootprint(arrival, approach))
                                            return false;
                                        if (enumerate != nullptr && enumerate->expandFootprints &&
                                            !visitAlternatePaidFerryFootprints({input, tmpl, landing, ride.unloadTurn,
                                                !refreshedPassenger, unloadFuel, target, arrive, work, std::nullopt, {}, committed,
                                                tripFuelAmple}, approach, priceFootprint))
                                            return false;
                                        if ((tripLastRiderFast || (noFootprintEmpty && arriveFuelAmple)) &&
                                            !ferryPassengerOccupiesTile(input, committed, target, arrive, horizon - 1, work))
                                            break;
                                    }
                                    return work == nullptr || !work->exhausted;
                                }
                                PaidFerryArrivalPrefix prefix;
                                const bool singleFreeRelease = (allowUnblockedArrivePrune && lastRelease >= arrivalEnd) || noFootprintEmpty;
                                if (tripLastRiderFast && lastRelease >= arrivalEnd && replayMovement && requiredBoarding == nullptr &&
                                    !ferryPassengerOccupiesTile(input, committed, target, arrivalMin, horizon - 1, work))
                                {
                                    // Probe earliest arrival alone before scanning all later turns up to arrivalEnd.
                                    std::array<std::int32_t, 1> firstFuel{};
                                    std::array<std::vector<ProductionFerryMovementStop>, 1> firstApproach{};
                                    const PaidFerryArrivalWitnesses firstWit{firstApproach, std::nullopt, true};
                                    if (!paidFerryPassengerFuelAtArrivals(input, tmpl, landing, ride.unloadTurn,
                                            !refreshedPassenger, unloadFuel, target, arrivalMin, firstFuel, work,
                                            std::nullopt, {}, committed, tripFuelAmple, nullptr, firstWit))
                                        return false;
                                    if (firstFuel[0] >= 0)
                                    {
                                        ride.arrivalTurn = arrivalMin;
                                        if (work != nullptr && !work->charge(static_cast<std::int64_t>(firstApproach[0].size())))
                                            return false;
                                        ride.landingReleaseTurn = ferryReleaseFromApproach(
                                            landing, ride.unloadTurn + !refreshedPassenger, firstApproach[0]);
                                        return priceLanding(prop, arrivalMin, -1, ride, std::nullopt, firstApproach[0]);
                                    }
                                }
                                const auto relLoopEnd = singleFreeRelease ? firstRelease : lastRelease;
                                for (auto release = firstRelease; release <= relLoopEnd; ++release)
                                {
                                    const auto clearAfter = release - 1;
                                    const auto first = singleFreeRelease ? arrivalMin : std::max(arrivalMin, clearAfter);
                                    if (first >= arrivalEnd)
                                        continue;
                                    const auto arrivals = std::span(arrivalFuel).subspan(first - arrivalMin);
                                    const auto witnesses = PaidFerryArrivalWitnesses{std::span(approaches).subspan(first - arrivalMin),
                                        requiredApproach, true};
                                    const auto clearOpt = singleFreeRelease
                                        ? std::optional<std::int32_t>{} : std::optional<std::int32_t>(clearAfter);
                                    const UncommittedArrivalEntry * cachedWalk = nullptr;
                                    if (replayMovement && noFootprintEmpty && singleFreeRelease && requiredBoarding == nullptr)
                                    {
                                        cachedWalk = probeOrFetchUncommittedArrivals(
                                            input, tmpl, horizon, capTurns, mapHasSingleTurn, landing, cellOf(landing),
                                            target, cellOf(target), ride.unloadTurn, !refreshedPassenger, unloadFuel,
                                            tripFuelAmple, arrivalMin, arrivalEnd, true, work, uncommittedArrivalMemo);
                                        if (cachedWalk == nullptr)
                                            return false;
                                    }
                                    else if (replayMovement && !paidFerryPassengerFuelAtArrivals(input, tmpl, landing, ride.unloadTurn,
                                            !refreshedPassenger, unloadFuel, target, first, arrivals, work, clearOpt, {}, committed,
                                            tripFuelAmple, &prefix, witnesses))
                                    {
                                        return false;
                                    }
                                    const auto walkFuelSpan = cachedWalk != nullptr
                                        ? std::span<const std::int32_t>(cachedWalk->arrivalFuel)
                                        : std::span<const std::int32_t>(arrivals);
                                    const auto walkAppSpan = cachedWalk != nullptr
                                        ? std::span<const std::vector<ProductionFerryMovementStop>>(cachedWalk->approaches)
                                        : std::span<const std::vector<ProductionFerryMovementStop>>(approaches);
                                    std::int32_t bestFuelAcrossArrives = -1;
                                    for (auto arrive = first; arrive < arrivalEnd; ++arrive)
                                    {
                                        if (work != nullptr && !work->charge())
                                            return false;
                                        const auto fuel = replayMovement ? walkFuelSpan[arrive - first] : 0;
                                        if (fuel < 0)
                                            continue;
                                        if (noFootprintEmpty && replayMovement)
                                        {
                                            if (fuel <= bestFuelAcrossArrives)
                                                continue;
                                            bestFuelAcrossArrives = fuel;
                                        }
                                        const bool arriveFuelAmple = tripFuelAmple ||
                                            postUnloadPassengerFuelIsAmple(
                                                tmpl, arrive, arrive + (stepActivation ? 1 : capTurns),
                                                horizon, capTurns, mapHasSingleTurn, false, fuel);
                                        const auto & approach = walkAppSpan[arrive - arrivalMin];
                                        if (compactEmpty && useCompactChainMemo)
                                        {
                                            const auto fuelOpt = arriveFuelAmple
                                                ? std::optional<std::int32_t>{} : std::optional<std::int32_t>(fuel);
                                            const auto * memo = resolveCompactFerryChain(compactChainCtx, prop, arrive, fuelOpt);
                                            if (memo == nullptr)
                                                return false;
                                            if (memo->bestGain > 0 && memo->bestGain >= minReqGain &&
                                                !recordCompactItineraryFromMemo(
                                                    input, horizon, capTurns, work, ride, prop, arrive, false,
                                                    refreshedPassenger, approach, *memo, bestByItinerary))
                                            {
                                                return false;
                                            }
                                            if (arriveFuelAmple)
                                                break;
                                            continue;
                                        }
                                        const auto priceFootprint = [&](std::int32_t remaining,
                                            std::span<const ProductionFerryMovementStop> approach) {
                                            ride.arrivalTurn = arrive;
                                            if (work != nullptr && !work->charge(static_cast<std::int64_t>(approach.size())))
                                                return false;
                                            ride.landingReleaseTurn = ferryReleaseFromApproach(landing,
                                                ride.unloadTurn + !refreshedPassenger, approach);
                                            const bool fpAmple = tripFuelAmple ||
                                                postUnloadPassengerFuelIsAmple(
                                                    tmpl, arrive, arrive + (stepActivation ? 1 : capTurns),
                                                    horizon, capTurns, mapHasSingleTurn, false, remaining);
                                            return priceLanding(prop, arrive, -1, ride,
                                                fpAmple ? std::optional<std::int32_t>{} : std::optional<std::int32_t>(remaining), approach);
                                        };
                                        if (!priceFootprint(fuel, approach))
                                            return false;
                                        if (enumerate != nullptr && enumerate->expandFootprints &&
                                            !visitAlternatePaidFerryFootprints({input, tmpl, landing, ride.unloadTurn,
                                                !refreshedPassenger, unloadFuel, target, arrive, work, clearAfter, {}, committed,
                                                tripFuelAmple}, approach, priceFootprint))
                                            return false;
                                        if ((tripLastRiderFast || (noFootprintEmpty && arriveFuelAmple)) &&
                                            !ferryPassengerOccupiesTile(input, committed, target, arrive, horizon - 1, work))
                                            break;
                                    }
                                }
                                return work == nullptr || !work->exhausted;
                            };
                            findProductionFerryBoarding(model, vessel, leg.hullOrigin, spawnTurn + 1, freeSeats,
                                committed, route, firstBoard, deadline, sailTurns, false, refreshedPassenger,
                                requiredBoarding, &visit, work, leg.hullTemplate);
                        };
                        quoteLanding(false);
                        if (canRefresh)
                            quoteLanding(true);
                    }
                };
                if (enumerate != nullptr)
                {
                    if (legFilter != nullptr)
                    {
                        quoteRoute(legFilter->embark, legFilter->dock);
                        continue;
                    }
                    const auto & snapshot = fast.snap();
                    const auto stops = snapshot.paidFerryDocks.find(
                        std::tuple{static_cast<std::size_t>(leg.hullTemplate), tmpl.gridId, tmpl.movementPoints});
                    if (leg.paidEmbarksRow >= snapshot.paidFerryEmbarks.size() ||
                        stops == snapshot.paidFerryDocks.end() || prop >= stops->second.size())
                        continue;
                    const auto & docks = stops->second[prop];
                    const auto & embarks = snapshot.paidFerryEmbarks[leg.paidEmbarksRow];
                    const auto capture = input.properties[prop].singleTurnStepActivate ? 0 : capTurns;
                    auto finishBefore = captureBefore - capture;
                    if (minReqGain > 0)
                    {
                        std::int32_t maxValidArrive = -1;
                        const std::int32_t scanEnd = std::min(finishBefore, horizon);
                        for (std::int32_t at = scanEnd - 1; at >= optimisticArrival; --at)
                        {
                            if (lookupPropChainUb(at) < minReqGain)
                                continue;
                            if (useCompactChainMemo)
                            {
                                const auto * preMemo = resolveCompactFerryChain(compactChainCtx, prop, at);
                                if (preMemo == nullptr)
                                    return;
                                if (preMemo->bestGain < minReqGain)
                                    continue;
                            }
                            maxValidArrive = at;
                            break;
                        }
                        if (maxValidArrive < 0)
                            continue;
                        finishBefore = std::min(finishBefore, maxValidArrive + 1 + canRefresh);
                    }
                    for (const auto & [embark, firstSail] : embarks)
                    {
                        if (!enumerate->work.charge())
                            return;
                        if (firstSail >= finishBefore)
                            break;
                        if (allowUnblockedArrivePrune && firstSail - canRefresh >= bestUnblockedArrive[prop])
                            break;
                        for (const auto & [dock, walk] : docks)
                        {
                            if (!enumerate->work.charge())
                                return;
                            if (firstSail + walk >= finishBefore)
                                break;
                            if (allowUnblockedArrivePrune && firstSail + walk - canRefresh >= bestUnblockedArrive[prop])
                                break;
                            const auto sail = Access::exactPaidFerryMoveTurns(model, vessel, embark, cellOf(dock), work);
                            const auto routeArrive = firstSail + std::max(1, sail) - 1 + walk;
                            if (sail >= UNIFIED_PROD_UNREACHABLE_TURNS || routeArrive >= finishBefore)
                                continue;
                            if (allowUnblockedArrivePrune && routeArrive - canRefresh >= bestUnblockedArrive[prop])
                                continue;
                            if (minReqGain > 0 && lookupPropChainUb(routeArrive - canRefresh) < minReqGain)
                                continue;
                            if (minReqGain > 0 && useCompactChainMemo)
                            {
                                const auto * preMemo = resolveCompactFerryChain(compactChainCtx, prop, routeArrive - canRefresh);
                                if (preMemo == nullptr)
                                    return;
                                if (preMemo->bestGain < minReqGain)
                                    continue;
                            }
                            quoteRoute(embark, dock, sail);
                        }
                    }
                }
                else
                {
                    for (const auto & [embark, dock] : routes)
                        quoteRoute(embark, dock);
                }
            }
            if (compactOffers && enumerate != nullptr && !bestByItinerary.empty())
            {
                std::vector<const BestItineraryOffer *> ordered;
                ordered.reserve(bestByItinerary.size());
                for (const auto & [_, offer] : bestByItinerary)
                {
                    if (offer.gain >= minReqGain && !offer.boarding.captures.empty())
                        ordered.push_back(&offer);
                }
                std::stable_sort(ordered.begin(), ordered.end(), [](const BestItineraryOffer * a, const BestItineraryOffer * b) {
                    if (a->gain != b->gain)
                        return a->gain > b->gain;
                    return a->key < b->key;
                });
                for (const BestItineraryOffer * offer : ordered)
                {
                    if (!enumerate->visit(offer->boarding, offer->gain))
                        break;
                }
            }
        }

        struct ScreenEvalCtx
        {
            const UnifiedProductionModel & model;
            const ProductionModelInput & input;
            const FastCache * fast{nullptr};
            const DynamicSnapshot * snap{nullptr};
            const ProductionUnitTemplate & tmpl;
            int siteIdx{-1};
            int tmplIdx{-1};
            std::int32_t spawnTurn{0};
            TilePoint originTile{INVALID_TILE};
            std::int32_t startActiveTurn{1};
            bool isResidual{false};
            std::int32_t horizon{1};
            bool incomingArmor{false};
            bool hasProtectedIndirect{false};
            std::int32_t domainFrontSlots{0};
            bool isNavalTmpl{false};
            MilliFunds perCombatUnitCap{0};
            std::int32_t queueRank{0};
            std::int32_t screenDenom{1};
            bool hasPrecomputedMoveTurns{false};
            std::size_t siteTmplBase{0};
            std::size_t threatMode{0};
            const std::vector<std::int32_t> * resFwdPtr{nullptr};
            const std::vector<std::int32_t> * resTsPtr{nullptr};
            bool resOriginEnterable{false};
            std::int32_t resMinR{1};
            std::int32_t resMaxR{1};
            bool resHasSpatialRange{false};
            std::int32_t resScanMaxR{1};
            std::span<const double> coverage;
        };

        void evaluateScreenCandidateForEnemy(const ScreenEvalCtx & ctx, std::size_t ei,
                                             std::vector<MilliFunds> & surpluses)
        {
            const auto & enemy = ctx.input.enemies[ei];
            if (enemy.canCapture && enemy.replacementCost <= ctx.tmpl.cost)
                return;
            const double cov = (ei < ctx.coverage.size() && ctx.coverage[ei] > 0.0) ? ctx.coverage[ei] : 0.0;
            const double effEnemyShare =
                (enemy.hp / UNIFIED_PROD_FULL_HP) * Access::enemyRemainingShare(ctx.model, enemy, cov);
            if (effEnemyShare <= 0.0)
                return;
            if (ctx.snap != nullptr && ei < ctx.snap->enemyLocalEnemyCap.size() &&
                (!ctx.input.friendlyCombatUnits.empty() || !ctx.input.friendlyPassengers.empty()))
            {
                const MilliFunds fLoc = ctx.snap->enemyLocalFriendlyCap[ei];
                const MilliFunds eLoc = ctx.snap->enemyLocalEnemyCap[ei];
                const MilliFunds effELoc =
                    (ctx.domainFrontSlots > 0 && ctx.fast != nullptr &&
                     ctx.fast->groundSimulEnemyDirectCap > 0 && !ctx.isNavalTmpl)
                    ? std::min(eLoc, ctx.fast->groundSimulEnemyDirectCap) : eLoc;
                const MilliFunds fReachable = ei < ctx.snap->enemyReachableFriendlyCap.size()
                    ? ctx.snap->enemyReachableFriendlyCap[ei] : fLoc;
                const std::size_t uSite = static_cast<std::size_t>(ctx.siteIdx);
                const MilliFunds siteLocalCap = (ctx.siteIdx >= 0 && uSite < ctx.snap->siteLocalFriendlyCap.size())
                    ? ctx.snap->siteLocalFriendlyCap[uSite] : fLoc;
                const MilliFunds siteWaveMass = (ctx.siteIdx >= 0 && uSite < ctx.snap->siteCompWave0MassCap.size())
                    ? ctx.snap->siteCompWave0MassCap[uSite] : 0;
                const MilliFunds fFront = std::max(fLoc, std::min(fReachable, siteLocalCap));
                const bool imminentSiteOverrun = (ctx.siteIdx >= 0 && uSite < ctx.snap->siteOverrunTurn.size() &&
                                                  ctx.snap->siteOverrunTurn[uSite] <= ctx.spawnTurn + 1);
                if ((fFront <= 0 && !ctx.incomingArmor && !ctx.hasProtectedIndirect) || (imminentSiteOverrun && fLoc <= 0))
                    return;
                if (effELoc > fFront + siteWaveMass + ctx.perCombatUnitCap + ctx.tmpl.cost)
                    return;
            }
            std::int32_t mt = UNIFIED_PROD_UNREACHABLE_TURNS;
            if (!ctx.isResidual && ctx.fast != nullptr && ctx.hasPrecomputedMoveTurns &&
                ctx.siteTmplBase + ei < ctx.fast->sc->siteToEnemyMoveTurns.size())
            {
                mt = ctx.fast->sc->siteToEnemyMoveTurns[ctx.siteTmplBase + ei];
            }
            else if (ctx.isResidual)
            {
                if (ctx.resFwdPtr != nullptr && !ctx.resFwdPtr->empty() && enemy.tile != INVALID_TILE)
                {
                    mt = Access::findBestEnemyApproachSquare(
                        ctx.model, ctx.originTile, enemy.tile, ctx.tmpl, *ctx.resFwdPtr, ctx.resTsPtr,
                        ctx.resOriginEnterable, ctx.resMinR, ctx.resMaxR, ctx.resHasSpatialRange, ctx.resScanMaxR).first;
                }
            }
            else
            {
                mt = Access::moveTurnsSiteToEnemy(ctx.model, ctx.siteIdx, ctx.tmpl, ei);
            }
            if (mt >= UNIFIED_PROD_UNREACHABLE_TURNS)
                return;
            std::int32_t travelTurns = mt;
            if (!ctx.isResidual)
            {
                const std::int32_t eTurns = Access::enemyAttackTurnsToTile(ctx.model, ei, ctx.originTile);
                travelTurns =
                    (eTurns > 0 && eTurns < UNIFIED_PROD_UNREACHABLE_TURNS && mt > 0)
                    ? std::max<std::int32_t>(1, (mt * eTurns + mt + eTurns - 1) / (mt + eTurns))
                    : mt;
            }
            const std::int32_t arriveTurn = ctx.startActiveTurn + travelTurns + ctx.queueRank;
            if (arriveTurn >= ctx.horizon)
                return;

            const auto & baseThreat = Access::enemyPerTurnThreat(ctx.model);
            MilliFunds protectedThreat = ei < baseThreat.size() ? baseThreat[ei] : 0;
            if (ctx.snap != nullptr && ei < ctx.snap->screenThreatByEnemy[ctx.threatMode].size())
            {
                for (const auto & step : ctx.snap->screenThreatByEnemy[ctx.threatMode][ei])
                {
                    if (step.cost > ctx.perCombatUnitCap)
                        break;
                    protectedThreat = step.threat;
                }
            }
            else
            {
                ProductionEnemyUnit fullEnemy = enemy;
                fullEnemy.hp = UNIFIED_PROD_FULL_HP;
                for (const auto & pTmpl : ctx.input.templates)
                {
                    if (pTmpl.canCapture || !pTmpl.hasWeapons || pTmpl.cost > ctx.perCombatUnitCap)
                        continue;
                    if (!pTmpl.canMoveAndFire && !ctx.hasProtectedIndirect)
                        continue;
                    const double eStrikeP =
                        (ei < pTmpl.enemyFirstStrikeVsMe.size() && Access::enemyCanStrikeTemplate(ctx.model, pTmpl, ei, enemy))
                        ? pTmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                    const double cDmgP = ei < pTmpl.counterDamageWhenStruck.size()
                        ? pTmpl.counterDamageWhenStruck[ei] : 0.0;
                    const double exchangeLoss = Access::modelEnemyFirstStrikeNetThreat(
                        ctx.model, pTmpl, fullEnemy, eStrikeP, cDmgP, 1);
                    const double pDealtHp = eStrikeP > 0.0
                        ? std::min(UNIFIED_PROD_FULL_HP,
                                   (eStrikeP * Access::modelUnitDefenseFactor(ctx.model, pTmpl, 0, UNIFIED_PROD_FULL_HP)) /
                                       UNIFIED_PROD_HP_PERCENT_PER_STEP)
                        : 0.0;
                    const double pAtk = ei < pTmpl.baseDamageVsEnemy.size() ? pTmpl.baseDamageVsEnemy[ei] : 0.0;
                    const double pRet = ei < pTmpl.returnDamageFromEnemy.size() ? pTmpl.returnDamageFromEnemy[ei] : 0.0;
                    const double lostFirstStrikeSwing = pDealtHp > 0.0
                        ? (pDealtHp / UNIFIED_PROD_FULL_HP) *
                              Access::modelFirstStrikeNetTrade(ctx.model, pTmpl, fullEnemy, pAtk, pRet, 1)
                        : 0.0;
                    const MilliFunds t = static_cast<MilliFunds>(std::llround(exchangeLoss + lostFirstStrikeSwing));
                    protectedThreat = std::max(protectedThreat, t);
                }
            }
            const double eStrikeMe =
                (ei < ctx.tmpl.enemyFirstStrikeVsMe.size() && Access::enemyCanStrikeTemplate(ctx.model, ctx.tmpl, ei, enemy))
                ? ctx.tmpl.enemyFirstStrikeVsMe[ei] : 0.0;
            const double dealtMe = std::min(
                UNIFIED_PROD_FULL_HP,
                (eStrikeMe * effEnemyShare * Access::modelUnitDefenseFactor(ctx.model, ctx.tmpl, 0, UNIFIED_PROD_FULL_HP)) /
                    UNIFIED_PROD_HP_PERCENT_PER_STEP);
            const MilliFunds screenUnitCost = Access::templateCostFor(ctx.model, ctx.siteIdx, ctx.tmplIdx, ctx.spawnTurn);
            const MilliFunds screenBodyCost = static_cast<MilliFunds>(std::llround(
                (static_cast<double>(screenUnitCost) * dealtMe) / UNIFIED_PROD_FULL_HP));
            const double remFrac = static_cast<double>(ctx.horizon - arriveTurn) / static_cast<double>(ctx.horizon);
            const MilliFunds marginalBenefit = static_cast<MilliFunds>(std::llround(
                ((static_cast<double>(protectedThreat) * effEnemyShare) / static_cast<double>(ctx.screenDenom)) * remFrac));
            if (marginalBenefit > screenBodyCost)
                surpluses.push_back(marginalBenefit - screenBodyCost);
        }

        struct TransportFerryEvalCtx
        {
            const UnifiedProductionModel & model;
            const ProductionModelInput & input;
            const FastCache & fast;
            const DynamicSnapshot & snap;
            const TransportSiteData & tsd;
            int siteIdx{-1};
            std::int32_t spawnTurn{0};
            std::int32_t horizon{1};
            const std::vector<std::int32_t> & walkFloor;
        };

        bool isOffLandmassProperty(const FastCache & fast, std::size_t pi)
        {
            return pi >= fast.ownSiteCapperWalkFloorBase.size() ||
                   fast.ownSiteCapperWalkFloorBase[pi] >= UNIFIED_PROD_UNREACHABLE_TURNS;
        }

        MilliFunds evaluateCapperFerry(const TransportFerryEvalCtx & ctx, std::int32_t capSlots,
                                       std::span<const double> simCov, std::vector<std::int32_t> & simClaims,
                                       bool * unlockedOffLandmassOut, int & usedSeats)
        {
            usedSeats = 0;
            if (unlockedOffLandmassOut != nullptr)
                *unlockedOffLandmassOut = false;
            if (ctx.tsd.capperLegs.empty() || capSlots <= 0)
                return 0;
            MilliFunds gain = 0;
            std::int32_t waveDelay = ctx.spawnTurn;
            for (;;)
            {
                std::int32_t maxRoundTrip = 0;
                bool anyWaveGain = false;
                for (std::int32_t sIdx = 0; sIdx < capSlots; ++sIdx)
                {
                    int bestLegIdx = -1;
                    MilliFunds bestMarginal = 0;
                    std::int32_t bestOwnTurn = ctx.horizon;
                    for (std::size_t li = 0; li < ctx.tsd.capperLegs.size(); ++li)
                    {
                        const auto & leg = ctx.tsd.capperLegs[li];
                        const std::size_t pi = static_cast<std::size_t>(leg.propIdx);
                        if (pi >= ctx.input.properties.size() || pi >= simClaims.size() ||
                            Access::isPropGuardedUncovered(ctx.model, pi, simCov))
                        {
                            continue;
                        }
                        const std::int32_t capTurns = std::max<std::int32_t>(
                            1, (ctx.input.capturePointsToCapture + leg.capperRate - 1) / leg.capperRate);
                        const std::int32_t ownTurn = waveDelay + leg.arriveTurns + capTurns;
                        const std::int32_t baseClaim = std::min(simClaims[pi], ctx.walkFloor[pi]);
                        if (ownTurn >= ctx.horizon || ownTurn >= baseClaim)
                            continue;
                        const bool includeHq = !Access::isPropHqBlocked(ctx.model, pi, simCov);
                        const MilliFunds marginal = std::max<MilliFunds>(
                            0, rolePropertyStreamValue(ctx.model, pi, ownTurn, includeHq) -
                                   rolePropertyStreamValue(ctx.model, pi, baseClaim, includeHq));
                        if (marginal > bestMarginal)
                        {
                            bestMarginal = marginal;
                            bestLegIdx = static_cast<int>(li);
                            bestOwnTurn = ownTurn;
                        }
                    }
                    if (bestLegIdx < 0 || bestMarginal <= 0)
                        break;
                    const auto & chosen = ctx.tsd.capperLegs[static_cast<std::size_t>(bestLegIdx)];
                    anyWaveGain = true;
                    usedSeats = std::max(usedSeats, sIdx + 1);
                    gain += bestMarginal;
                    if (unlockedOffLandmassOut != nullptr &&
                        isOffLandmassProperty(ctx.fast, static_cast<std::size_t>(chosen.propIdx)))
                    {
                        *unlockedOffLandmassOut = true;
                    }
                    simClaims[static_cast<std::size_t>(chosen.propIdx)] = bestOwnTurn;
                    maxRoundTrip = std::max(maxRoundTrip, chosen.roundTripTurns);

                    std::int32_t curTurn = bestOwnTurn;
                    int curProp = chosen.propIdx;
                    if (chosen.capperGridId >= 0 &&
                        static_cast<std::size_t>(chosen.capperGridId) < ctx.fast.sc->propToPropByGrid.size() &&
                        !ctx.fast.sc->propToPropByGrid[static_cast<std::size_t>(chosen.capperGridId)].empty())
                    {
                        const auto & p2p = ctx.fast.sc->propToPropByGrid[static_cast<std::size_t>(chosen.capperGridId)];
                        const std::int32_t capTurns = std::max<std::int32_t>(
                            1, (ctx.input.capturePointsToCapture + chosen.capperRate - 1) / chosen.capperRate);
                        while (curTurn < ctx.horizon)
                        {
                            int nextP = -1;
                            MilliFunds nextMarginal = 0;
                            std::int32_t nextOwn = ctx.horizon;
                            for (std::size_t pi = 0; pi < ctx.input.properties.size() && pi < simClaims.size(); ++pi)
                            {
                                if (Access::isPropGuardedUncovered(ctx.model, pi, simCov))
                                    continue;
                                if (p2p[static_cast<std::size_t>(curProp)][pi] >= std::numeric_limits<std::int32_t>::max())
                                    continue;
                                const std::int32_t baseClaim = std::min(simClaims[pi], ctx.walkFloor[pi]);
                                if (curTurn + capTurns >= ctx.horizon || curTurn + capTurns >= baseClaim)
                                    continue;
                                const std::size_t pCell =
                                    static_cast<std::size_t>(ctx.input.properties[pi].tile.y) *
                                        static_cast<std::size_t>(ctx.input.width) +
                                    static_cast<std::size_t>(ctx.input.properties[pi].tile.x);
                                const std::int32_t mt = Access::exactMoveTurns(
                                    ctx.model, chosen.capperGridId,
                                    ctx.input.properties[static_cast<std::size_t>(curProp)].tile, pCell, chosen.capperMove,
                                    nullptr);
                                if (mt >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                const std::int32_t wt = std::max<std::int32_t>(0, mt - 1);
                                const std::int32_t ownT = curTurn + wt + capTurns;
                                if (ownT >= ctx.horizon || ownT >= baseClaim)
                                    continue;
                                const bool incHq = !Access::isPropHqBlocked(ctx.model, pi, simCov);
                                const MilliFunds m = std::max<MilliFunds>(
                                    0, rolePropertyStreamValue(ctx.model, pi, ownT, incHq) -
                                           rolePropertyStreamValue(ctx.model, pi, baseClaim, incHq));
                                if (m > nextMarginal)
                                {
                                    nextMarginal = m;
                                    nextP = static_cast<int>(pi);
                                    nextOwn = ownT;
                                }
                            }
                            if (nextP < 0 || nextMarginal <= 0)
                                break;
                            gain += nextMarginal;
                            if (unlockedOffLandmassOut != nullptr &&
                                isOffLandmassProperty(ctx.fast, static_cast<std::size_t>(nextP)))
                            {
                                *unlockedOffLandmassOut = true;
                            }
                            simClaims[static_cast<std::size_t>(nextP)] = nextOwn;
                            curTurn = nextOwn;
                            curProp = nextP;
                        }
                    }
                }
                if (!anyWaveGain || maxRoundTrip <= 0)
                    break;
                waveDelay += maxRoundTrip;
                if (waveDelay >= ctx.horizon)
                    break;
            }
            return gain;
        }

        MilliFunds scoreTransportCombatLeg(
            const TransportFerryEvalCtx & ctx,
            const FastCache::TransportCombatFerryLeg & cLeg,
            std::span<const double> curCov, std::span<const std::int32_t> curClaims,
            SmallClaimedCoverage & legClaimedOut,
            std::vector<std::pair<std::size_t, std::int32_t>> & legClaimDeltasOut,
            bool * legOffLandmassOut)
        {
            legClaimedOut.clear();
            legClaimDeltasOut.clear();
            if (legOffLandmassOut != nullptr)
                *legOffLandmassOut = false;
            if (cLeg.passengerTmplIdx < 0 || cLeg.passengerTmplIdx >= static_cast<int>(ctx.input.templates.size()) ||
                (cLeg.reachableEnemies.empty() && cLeg.evacSavedCapital <= 0))
            {
                return 0;
            }
            const auto & pTmpl = ctx.input.templates[static_cast<std::size_t>(cLeg.passengerTmplIdx)];
            struct EnemyMatchCand
            {
                std::size_t ei{0};
                std::int32_t arriveT{UNIFIED_PROD_UNREACHABLE_TURNS};
                double remainingHp{0.0};
                double damageAtFullHp{0.0};
                double counterDamageAtFullHp{0.0};
                double scaledTrade{0.0};
                bool offLandmass{false};
            };
            struct FerryStrike
            {
                double dealtHp;
                double lostHp;
                double trade;
            };
            const double capitalPerPassengerHp = cLeg.passengerHp > 0.0
                ? static_cast<double>(cLeg.passengerCost) / cLeg.passengerHp : 0.0;
            const auto quoteStrike = [&](const EnemyMatchCand & candidate, double passengerHp, double damageLimit) {
                const auto & enemy = ctx.input.enemies[candidate.ei];
                const double dealtHp = std::min({candidate.remainingHp, damageLimit,
                    candidate.damageAtFullHp * passengerHp / UNIFIED_PROD_FULL_HP});
                if (dealtHp <= 0.0)
                    return FerryStrike{};
                const double afterEnemyHp = candidate.remainingHp - dealtHp;
                const double lostHp = std::min(passengerHp, candidate.counterDamageAtFullHp *
                    (afterEnemyHp / UNIFIED_PROD_FULL_HP) * Access::modelUnitDefenseFactor(ctx.model, pTmpl, 0, passengerHp));
                const double enemyLoss = static_cast<double>(enemy.replacementCost) * dealtHp / UNIFIED_PROD_FULL_HP;
                const double ownLoss = capitalPerPassengerHp * lostHp;
                const double book = static_cast<double>(ctx.horizon - candidate.arriveT) / ctx.horizon;
                return FerryStrike{dealtHp, lostHp, (enemyLoss - ownLoss) * book};
            };
            std::vector<EnemyMatchCand> cands;
            cands.reserve(cLeg.reachableEnemies.size());
            for (const auto & eLeg : cLeg.reachableEnemies)
            {
                const std::int32_t arriveT = ctx.spawnTurn + eLeg.arriveTurns;
                if (arriveT >= ctx.horizon || eLeg.enemyIdx >= ctx.input.enemies.size())
                    continue;
                const auto & enemy = ctx.input.enemies[eLeg.enemyIdx];
                const double cov = (eLeg.enemyIdx < curCov.size() && curCov[eLeg.enemyIdx] > 0.0)
                    ? curCov[eLeg.enemyIdx] : 0.0;
                const double remaining = Access::enemyRemainingShare(ctx.model, enemy, cov);
                if (remaining <= 0.0 || enemy.hp <= 0.0 || enemy.replacementCost <= 0)
                    continue;
                const double baseDmg = eLeg.enemyIdx < pTmpl.baseDamageVsEnemy.size()
                    ? pTmpl.baseDamageVsEnemy[eLeg.enemyIdx] : UNIFIED_PROD_UNCOMPUTED_DAMAGE;
                if (baseDmg <= 0.0)
                    continue;
                const double retDmg = eLeg.enemyIdx < pTmpl.returnDamageFromEnemy.size()
                    ? pTmpl.returnDamageFromEnemy[eLeg.enemyIdx] : 0.0;
                const double remainingHp = enemy.hp * remaining;
                const double dealtAtFullHp = baseDmg * Access::modelDefenderFactor(ctx.model, enemy, remainingHp) /
                    UNIFIED_PROD_HP_PERCENT_PER_STEP;
                const auto fireRange = eLeg.bestFireSq == INVALID_TILE ? pTmpl.minRange :
                    manhattanDistance(eLeg.bestFireSq, enemy.tile);
                const double counterAtFullHp = retDmg > 0.0 && canDefenderCounter(fireRange, enemy.minRange,
                    enemy.maxRange, enemy.canCounterOnRangeAttacks) ? retDmg / UNIFIED_PROD_HP_PERCENT_PER_STEP : 0.0;
                EnemyMatchCand candidate{eLeg.enemyIdx, arriveT, remainingHp, dealtAtFullHp,
                                         counterAtFullHp, 0.0, eLeg.offLandmass};
                candidate.scaledTrade = quoteStrike(candidate, cLeg.passengerHp, remainingHp).trade;
                if (candidate.scaledTrade > 0.0)
                    cands.push_back(candidate);
            }
            const std::int32_t evacArrive = ctx.spawnTurn + cLeg.evacArriveTurns;
            const bool survivesToEmbark = (cLeg.evacDoomTurn >= UNIFIED_PROD_UNREACHABLE_TURNS) ||
                (ctx.spawnTurn + cLeg.evacMeetTurn < cLeg.evacDoomTurn);
            const MilliFunds evacCredit = (cLeg.evacSavedCapital > 0 && survivesToEmbark && evacArrive < ctx.horizon)
                ? cLeg.evacSavedCapital : 0;
            if (cands.empty() && evacCredit <= 0)
                return 0;
            std::ranges::sort(cands, [](const EnemyMatchCand & a, const EnemyMatchCand & b) {
                if (a.scaledTrade != b.scaledTrade) return a.scaledTrade > b.scaledTrade;
                if (a.arriveT != b.arriveT) return a.arriveT < b.arriveT;
                return a.ei < b.ei;
            });
            const MilliFunds capBudget = std::max<MilliFunds>(0, cLeg.passengerCost);
            MilliFunds claimedCap = 0;
            double combatGain = 0.0;
            double curPassengerHp = cLeg.passengerHp;
            std::int32_t firstArrive = UNIFIED_PROD_UNREACHABLE_TURNS;
            bool anyOffLandmass = false;
            for (std::size_t idx = 0; idx < cands.size() && curPassengerHp > 0.0; ++idx)
            {
                const auto & c = cands[idx];
                const auto & enemy = ctx.input.enemies[c.ei];
                double damageLimit = c.remainingHp;
                if (idx > 0 && capBudget > 0)
                {
                    const MilliFunds remCap = std::max<MilliFunds>(0, capBudget - claimedCap);
                    if (remCap <= 0)
                        break;
                    damageLimit = static_cast<double>(remCap) * UNIFIED_PROD_FULL_HP / enemy.replacementCost;
                }
                const auto strike = quoteStrike(c, curPassengerHp, damageLimit);
                if (strike.trade <= 0.0)
                    continue;
                combatGain += strike.trade;
                firstArrive = std::min(firstArrive, c.arriveT);
                if (c.offLandmass)
                    anyOffLandmass = true;
                // Score and reserve the same post-terrain damage from the strike.
                legClaimedOut.push_back({c.ei, strike.dealtHp / enemy.hp, c.arriveT});
                claimedCap += static_cast<MilliFunds>(std::llround(
                    strike.dealtHp * static_cast<double>(enemy.replacementCost) / UNIFIED_PROD_FULL_HP));
                curPassengerHp -= strike.lostHp;
            }
            MilliFunds unlockGain = 0;
            std::vector<std::int32_t> unlockClaims;
            if (!legClaimedOut.span().empty() && !ctx.snap.guardedFerryEnemyList.empty())
            {
                unlockClaims.assign(curClaims.begin(), curClaims.end());
                for (std::size_t pi = 0; pi < unlockClaims.size() && pi < ctx.walkFloor.size(); ++pi)
                    unlockClaims[pi] = std::min(unlockClaims[pi], ctx.walkFloor[pi]);
                unlockGain = Access::evaluateGuardedIslandUnlockGain(
                    ctx.model, ctx.siteIdx, cLeg.passengerTmplIdx, ctx.spawnTurn, firstArrive,
                    legClaimedOut.span(), curCov, unlockClaims, &unlockClaims);
            }
            const MilliFunds gross = static_cast<MilliFunds>(std::llround(combatGain)) + unlockGain + evacCredit;
            if (gross <= 0)
            {
                legClaimedOut.clear();
                return 0;
            }
            if (legOffLandmassOut != nullptr)
                *legOffLandmassOut = anyOffLandmass || unlockGain > 0 || evacCredit > 0;
            for (std::size_t pi = 0; pi < curClaims.size() && pi < unlockClaims.size(); ++pi)
            {
                if (unlockClaims[pi] < curClaims[pi])
                    legClaimDeltasOut.emplace_back(pi, unlockClaims[pi]);
            }
            return gross;
        }

        struct CapperComponentOut
        {
            MilliFunds gain{0};
            std::ptrdiff_t usedFerrySeat{-1};
            bool usedBoughtTr{false};
            std::optional<ProductionFerryBoarding> ferryBoarding;
            TilePoint lastTile{INVALID_TILE};
            std::int32_t lastDoneTurn{UNIFIED_PROD_UNREACHABLE_TURNS};
            const std::vector<std::pair<std::size_t, std::int32_t>> * deltasRef{nullptr};
            std::vector<std::int32_t> localClaims;
        };

        CapperComponentOut computeCapperScoreComponent(
            const UnifiedProductionModel & model, int siteIdx, int tmplIdx, std::int32_t spawnTurn,
            const ProductionSearchState & state,
            bool hasCombatPresence, bool needLocalClaims,
            const ProductionFerryBoarding * requiredBoarding = nullptr,
            std::optional<MilliFunds> enumeratedCaptureGain = std::nullopt)
        {
            CapperComponentOut out;
            const auto & input = Access::input(model);
            const auto & tmpl = input.templates[static_cast<std::size_t>(tmplIdx)];
            if (!tmpl.canCapture || tmpl.captureRate <= 0 || tmpl.movementPoints <= 0 || input.properties.empty())
                return out;
            if (requiredBoarding != nullptr && !requiredBoarding->captures.empty() && enumeratedCaptureGain)
            {
                // Exact search enumerated this route against this same prefix.
                // Saved plans pass no gain and still replay their physical route.
                if (state.ferryWork != nullptr && !state.ferryWork->charge(static_cast<std::int64_t>(
                        state.claimedTurns.size()) + ferryCaptureJournalSize(requiredBoarding->captures)))
                    return out;
                out.localClaims.assign(state.claimedTurns.begin(), state.claimedTurns.end());
                for (const auto & capture : requiredBoarding->captures)
                    out.localClaims[capture.property] = capture.completionTurn;
                const auto & last = requiredBoarding->captures.back();
                const auto & property = input.properties[last.property];
                out.gain = *enumeratedCaptureGain;
                out.usedBoughtTr = true;
                out.ferryBoarding = *requiredBoarding;
                out.lastTile = property.tile;
                out.lastDoneTurn = property.singleTurnStepActivate ? last.completionTurn + 1 : last.completionTurn;
                return out;
            }
            const DynamicBitMask emptySeatState;
            const DynamicBitMask & ferrySeatState = state.capperFerrySeatState
                ? *state.capperFerrySeatState : emptySeatState;
            auto * fast = const_cast<FastCache *>(&Access::fast(model));
            const bool profOn = fast != nullptr && fast->prof.enabled;
            FastCache::ScopedTimer capTimer(profOn, fast != nullptr ? &fast->prof.capNs : nullptr);
            if (requiredBoarding != nullptr || fast == nullptr ||
                (fast->relaxPaidFerryPassengerCollisions && !state.ferryBoardings.empty()))
            {
                out.localClaims.assign(state.claimedTurns.begin(), state.claimedTurns.end());
                out.gain = Access::evaluateCapperGain(
                    model, siteIdx, tmplIdx, spawnTurn, hasCombatPresence, state.capperCount, out.localClaims,
                    state.coverage, state.boughtCapperTransportSlots, ferrySeatState,
                    &out.usedFerrySeat, &out.usedBoughtTr, &out.lastTile, &out.lastDoneTurn,
                    state.ferryBoardings, &out.ferryBoarding, requiredBoarding, state.ferryWork, state.allowPaidFerry);
                return out;
            }
            const auto & snap = fast->snap();
            const std::size_t stKey =
                static_cast<std::size_t>(siteIdx) * input.templates.size() + static_cast<std::size_t>(tmplIdx);
            if (!fast->isParallelWorker && !fast->sc->frozen &&
                stKey < fast->sc->siteTmplPrecomputed.size() && fast->sc->siteTmplPrecomputed[stKey] == 0)
            {
                Access::ensureSiteTmplPrecomputed(model, siteIdx, tmplIdx);
            }
            bool checkLiveTr = false;
            if (snap.transportTablesReady &&
                stKey < snap.waitingTransportBySiteCapTmpl.size() &&
                !snap.waitingTransportBySiteCapTmpl[stKey].empty())
            {
                checkLiveTr = std::ranges::any_of(snap.waitingTransportBySiteCapTmpl[stKey], [&](const auto & leg) {
                    return firstFreeFerrySeat(ferrySeatState, leg.slotStart, leg.slotCount) >= 0;
                });
            }
            const bool checkBoughtTr = state.allowPaidFerry && snap.transportTablesReady &&
                state.boughtCapperTransportSlots > 0 &&
                stKey < snap.boughtTransportBySiteCapTmpl.size() &&
                !snap.boughtTransportBySiteCapTmpl[stKey].empty();
            const bool checkWaitingTr = checkLiveTr || checkBoughtTr;
            std::uint8_t waitingTrMode = 0;
            if (checkLiveTr)
                waitingTrMode |= std::uint8_t{1};
            if (checkBoughtTr)
                waitingTrMode |= std::uint8_t{2};
            const bool hasReachableWalk = stKey < fast->sc->siteTmplHasReachableCapProp.size()
                ? (fast->sc->siteTmplHasReachableCapProp[stKey] != 0) : true;
            if (!hasReachableWalk && !checkWaitingTr)
                return out;

            const std::size_t gFerryBits = checkWaitingTr ? snap.guardedFerryEnemyList.size() : 0;
            const std::size_t hqBits = snap.hqGuardEnemyList.size();
            const std::size_t neutralBits = fast->neutralContestEnemyList.size();
            const std::size_t doomBits = snap.capperDoomEnemyList.size();
            DynamicBitMask guardUncovMask;
            if (gFerryBits + hqBits + neutralBits + doomBits > 0)
            {
                for (std::size_t gi = 0; gi < gFerryBits; ++gi)
                {
                    const std::size_t gei = snap.guardedFerryEnemyList[gi];
                    const double c = (gei < state.coverage.size() && state.coverage[gei] > 0.0) ? state.coverage[gei] : 0.0;
                    if (c < 1.0)
                        guardUncovMask.set(gi);
                }
                for (std::size_t hi = 0; hi < hqBits; ++hi)
                {
                    const std::size_t gei = snap.hqGuardEnemyList[hi];
                    const double c = (gei < state.coverage.size() && state.coverage[gei] > 0.0) ? state.coverage[gei] : 0.0;
                    if (c < 1.0)
                        guardUncovMask.set(gFerryBits + hi);
                }
                for (std::size_t ni = 0; ni < neutralBits; ++ni)
                {
                    const std::size_t nei = fast->neutralContestEnemyList[ni];
                    const double c = (nei < state.coverage.size() && state.coverage[nei] > 0.0) ? state.coverage[nei] : 0.0;
                    if (c >= 1.0)
                        continue;
                    bool relevant = false;
                    for (const int p : fast->activeCapperProps)
                    {
                        const auto pi = static_cast<std::size_t>(p);
                        if (pi < state.claimedTurns.size() && state.claimedTurns[pi] <= spawnTurn + 1)
                            continue;
                        if (pi < fast->enemyContestingNeutralPropEnemies.size() &&
                            std::ranges::find(fast->enemyContestingNeutralPropEnemies[pi], nei) !=
                                fast->enemyContestingNeutralPropEnemies[pi].end())
                        {
                            relevant = true;
                            break;
                        }
                    }
                    if (relevant)
                        guardUncovMask.set(gFerryBits + hqBits + ni);
                }
                for (std::size_t di = 0; di < doomBits; ++di)
                {
                    const std::size_t dei = snap.capperDoomEnemyList[di];
                    const auto & de = input.enemies[dei];
                    const double c = (dei < state.coverage.size() && state.coverage[dei] > 0.0) ? state.coverage[dei] : 0.0;
                    const double rem = Access::enemyRemainingShare(model, de, c);
                    const double eStrike = (dei < tmpl.enemyFirstStrikeVsMe.size() && Access::enemyCanStrikeTemplate(model, tmpl, dei, de))
                        ? tmpl.enemyFirstStrikeVsMe[dei] : 0.0;
                    if (rem > 0.0 && eStrike > 0.0)
                    {
                        const auto effSteps = static_cast<std::uint32_t>(std::clamp<std::int32_t>(
                            static_cast<std::int32_t>(std::ceil(de.hp * rem - CAPPER_DOOM_HP_EPS)),
                            0, static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP)));
                        const std::size_t baseBit = gFerryBits + hqBits + neutralBits + di * CAPPER_DOOM_HP_BITS;
                        for (std::size_t b = 0; b < CAPPER_DOOM_HP_BITS; ++b)
                        {
                            if ((effSteps & (1u << b)) != 0)
                                guardUncovMask.set(baseBit + b);
                        }
                    }
                }
            }
            auto & activeClaims = fast->scratchCapClaims;
            activeClaims.clear();
            const auto claimAt = [&](std::size_t property) {
                return property < state.claimedTurns.size() ? state.claimedTurns[property] : input.horizonTurns;
            };
            if (checkWaitingTr)
            {
                activeClaims.reserve(fast->activeCapperProps.size());
                for (const int p : fast->activeCapperProps)
                    activeClaims.push_back(claimAt(static_cast<std::size_t>(p)));
            }
            else
            {
                auto [ruleIt, inserted] = fast->walkingCapperClaimRules.try_emplace(std::pair{stKey, spawnTurn});
                auto & rules = ruleIt->second;
                if (inserted)
                {
                    const std::int32_t capTurns =
                        (input.capturePointsToCapture + tmpl.captureRate - 1) / tmpl.captureRate;
                    const auto walkDomain = capperWalkDomain(model, siteIdx, tmplIdx, spawnTurn, capTurns);
                    for (const int p : fast->activeCapperProps)
                    {
                        const auto pi = static_cast<std::size_t>(p);
                        const auto & prop = input.properties[pi];
                        if (prop.owner == OwnerSign::Ours ||
                            (!prop.singleTurnStepActivate && !walkDomain.includes(pi, false)))
                        {
                            continue;
                        }
                        // Even an unreachable step-activation target can change
                        // the walk bound if it has not already been claimed.
                        rules.push_back({pi, spawnTurn + (prop.singleTurnStepActivate ? 1 : capTurns)});
                    }
                }
                activeClaims.reserve(rules.size());
                for (const auto & rule : rules)
                    activeClaims.push_back(std::max(claimAt(rule.property), rule.cutoff));
            }
            const DynamicBitMaskView ferrySeatKey = checkWaitingTr ? ferrySeatState.view() : emptySeatState.view();
            const ProdInternal::CapperCacheKeyView cView{
                siteIdx, tmplIdx, spawnTurn, hasCombatPresence, waitingTrMode,
                state.boughtCapperTransportSlots, state.boughtTotalCapperTransportSlots,
                ferrySeatKey, guardUncovMask.view(), activeClaims,
                checkBoughtTr ? state.ferryBoardings : std::span<const ProductionFerryBoarding>{}};
            const auto * work = checkBoughtTr ? state.ferryWork : nullptr;
            const ProdInternal::CapperCacheVal * cachedCap = nullptr;
            if (const auto it = fast->capperCache.find(cView); it != fast->capperCache.end())
                cachedCap = &it->second;
            else if (fast->masterTomorrowReadCache != nullptr)
            {
                if (const auto mIt = fast->masterTomorrowReadCache->capperCache.find(cView);
                    mIt != fast->masterTomorrowReadCache->capperCache.end())
                    cachedCap = &mIt->second;
            }
            if (cachedCap != nullptr)
            {
                if (work != nullptr && !work->charge())
                    return out;
                if (profOn)
                    ++fast->prof.capHit;
                out.gain = cachedCap->gain;
                out.usedFerrySeat = cachedCap->usedCapperFerrySeat;
                out.usedBoughtTr = cachedCap->usedBoughtCapperTransport;
                out.ferryBoarding = cachedCap->ferryBoarding;
                out.lastTile = cachedCap->lastCapTile;
                out.lastDoneTurn = cachedCap->lastCapDoneTurn;
                out.deltasRef = &cachedCap->claimDeltas;
                return out;
            }
            if (profOn)
                ++fast->prof.capMiss;
            std::vector<std::int32_t> computedClaims(state.claimedTurns.begin(), state.claimedTurns.end());
            out.gain = Access::evaluateCapperGain(
                model, siteIdx, tmplIdx, spawnTurn, hasCombatPresence, state.capperCount, computedClaims,
                state.coverage, state.boughtCapperTransportSlots, ferrySeatState,
                &out.usedFerrySeat, &out.usedBoughtTr, &out.lastTile, &out.lastDoneTurn,
                state.ferryBoardings, &out.ferryBoarding, nullptr, work, state.allowPaidFerry);
            if (work != nullptr && work->exhausted)
                return {};
            ProdInternal::CapperCacheVal cVal;
            cVal.gain = out.gain;
            cVal.usedCapperFerrySeat = out.usedFerrySeat;
            cVal.usedBoughtCapperTransport = out.usedBoughtTr;
            cVal.ferryBoarding = out.ferryBoarding;
            cVal.lastCapTile = out.lastTile;
            cVal.lastCapDoneTurn = out.lastDoneTurn;
            for (std::size_t i = 0; i < computedClaims.size() && i < state.claimedTurns.size(); ++i)
            {
                if (computedClaims[i] != state.claimedTurns[i])
                    cVal.claimDeltas.emplace_back(i, computedClaims[i]);
            }
            if (fast->capperCache.size() >= PROD_CAPPER_CACHE_MAX_ENTRIES)
            {
                fast->capperCache.clear();
                fast->capperClaimsArena.clear();
            }
            ProdInternal::CapperCacheKey cKey{
                siteIdx, tmplIdx, spawnTurn, hasCombatPresence, waitingTrMode,
                state.boughtCapperTransportSlots, state.boughtTotalCapperTransportSlots,
                DynamicBitMask::fromView(ferrySeatKey),
                std::move(guardUncovMask),
                appendToArena(fast->capperClaimsArena, std::span<const std::int32_t>(activeClaims)),
                {cView.ferryBoardings.begin(), cView.ferryBoardings.end()}};
            const auto [insIt, _] = fast->capperCache.emplace(std::move(cKey), std::move(cVal));
            out.deltasRef = &insIt->second.claimDeltas;
            if (needLocalClaims)
                out.localClaims = std::move(computedClaims);
            return out;
        }

        struct TransportComponentOut
        {
            MilliFunds gain{0};
            const std::vector<std::pair<std::size_t, std::int32_t>> * deltasRef{nullptr};
            const SmallClaimedCoverage * claimedRef{nullptr};
            const DynamicBitMask * reservedPassengers{nullptr};
            int usedCapperSeats{};
            SmallClaimedCoverage localClaimed;
            std::vector<std::int32_t> localClaims;
        };

        TransportComponentOut computeTransportScoreComponent(
            const UnifiedProductionModel & model, int siteIdx, int tmplIdx, std::int32_t spawnTurn,
            const ProductionSearchState & state,
            bool needLocalClaims)
        {
            TransportComponentOut out;
            const auto & input = Access::input(model);
            const auto & tmpl = input.templates[static_cast<std::size_t>(tmplIdx)];
            auto * fast = const_cast<FastCache *>(&Access::fast(model));
            if (!tmpl.isTransporter || tmpl.loadingPlace <= 0 || fast == nullptr)
                return out;
            const auto & snap = fast->snap();
            if (!snap.transportTablesReady)
                return out;
            const bool profOn = fast->prof.enabled;
            FastCache::ScopedTimer trTimer(profOn, &fast->prof.trNs);
            const std::size_t keyIdx =
                static_cast<std::size_t>(siteIdx) * input.templates.size() + static_cast<std::size_t>(tmplIdx);
            if (keyIdx >= snap.transportBySiteTmpl.size())
                return out;
            const std::int32_t H = std::max<std::int32_t>(1, input.horizonTurns);
            if (spawnTurn >= H - 1)
                return out;
            const auto & tsd = snap.transportBySiteTmpl[keyIdx];
            const MilliFunds transportCost = Access::templateCostFor(model, siteIdx, tmplIdx, spawnTurn);
            if (transportCost > 0 && tsd.maxInterceptLoss >= transportCost)
                return out;
            if (tsd.capperLegs.empty() && tsd.liveCombatLegs.empty() && tsd.combatUnlockEntries.empty())
                return out;
            const std::int32_t effCombatSlots = fast->anyCombatTransportTemplate ? state.combatTransportSlots : 0;
            auto & trCovBits = fast->scratchTransportCovBits;
            trCovBits.resize(tsd.combatCovEnemies.size());
            for (std::size_t i = 0; i < tsd.combatCovEnemies.size(); ++i)
            {
                const std::size_t ei = tsd.combatCovEnemies[i];
                const double c = (ei < state.coverage.size() && state.coverage[ei] > 0.0) ? state.coverage[ei] : 0.0;
                trCovBits[i] = std::bit_cast<std::uint64_t>(c);
            }
            auto & trClaims = fast->scratchTransportClaims;
            trClaims.resize(tsd.relevantClaimProps.size());
            for (std::size_t i = 0; i < tsd.relevantClaimProps.size(); ++i)
            {
                const std::size_t pi = tsd.relevantClaimProps[i];
                trClaims[i] = pi < state.claimedTurns.size() ? state.claimedTurns[pi] : H;
            }
            DynamicBitMask reservedHere;
            if (state.supportReservationMask && state.supportReservationMask->any())
            {
                const auto record = [&](std::size_t passenger) {
                    const auto bit = ferryPassengerReservation(input, passenger);
                    if (state.supportReservationMask->test(bit))
                        reservedHere.set(bit);
                };
                for (const auto & leg : tsd.liveCombatLegs)
                    if (leg.livePassengerIdx >= 0)
                        record(static_cast<std::size_t>(leg.livePassengerIdx));
                for (const auto & entry : tsd.combatUnlockEntries)
                    record(entry.passenger);
                for (const auto index : tsd.compatibleLiveCapperIndices)
                    record(index);
            }
            const std::int32_t effBoughtCappers = (spawnTurn > 0 && tsd.hasOwnCapperFactory)
                ? std::max<std::int32_t>(0, state.capperCount - input.friendlyCapperCount) : 0;
            const ProdInternal::TransportCacheKeyView tView{
                siteIdx, tmplIdx, spawnTurn, effCombatSlots,
                state.boughtTotalCapperTransportSlots, effBoughtCappers,
                trClaims, trCovBits, reservedHere.view()};
            const FastCache::TransportCacheVal * cachedTr = nullptr;
            if (const auto it = fast->transportCache.find(tView); it != fast->transportCache.end())
            {
                cachedTr = &it->second;
            }
            else if (fast->masterTomorrowReadCache != nullptr)
            {
                if (const auto mIt = fast->masterTomorrowReadCache->transportCache.find(tView);
                    mIt != fast->masterTomorrowReadCache->transportCache.end())
                {
                    cachedTr = &mIt->second;
                }
            }
            if (cachedTr != nullptr)
            {
                if (profOn)
                    ++fast->prof.trHit;
                out.gain = cachedTr->gain;
                out.deltasRef = &cachedTr->claimDeltas;
                out.claimedRef = &cachedTr->claimedCoverage;
                out.reservedPassengers = &cachedTr->reservedPassengers;
                out.usedCapperSeats = cachedTr->usedCapperSeats;
                return out;
            }
            if (profOn)
                ++fast->prof.trMiss;
            std::vector<std::int32_t> computedClaims(state.claimedTurns.begin(), state.claimedTurns.end());
            FastCache::TransportCacheVal tVal;
            out.gain = Access::evaluateTransportGain(
                model, siteIdx, tmplIdx, spawnTurn, computedClaims,
                state.coverage, effCombatSlots, &out.localClaimed, state.boughtTotalCapperTransportSlots,
                reservedHere, &tVal.reservedPassengers, &tVal.usedCapperSeats, effBoughtCappers);
            tVal.gain = out.gain;
            for (std::size_t i = 0; i < computedClaims.size() && i < state.claimedTurns.size(); ++i)
            {
                if (computedClaims[i] != state.claimedTurns[i])
                    tVal.claimDeltas.emplace_back(i, computedClaims[i]);
            }
            tVal.claimedCoverage = out.localClaimed;
            if (fast->transportCache.size() >= PROD_TRANSPORT_CACHE_MAX_ENTRIES)
                fast->transportCache.clear();
            ProdInternal::TransportCacheKey tKey{
                siteIdx, tmplIdx, spawnTurn, effCombatSlots,
                state.boughtTotalCapperTransportSlots, effBoughtCappers,
                std::vector<std::int32_t>(trClaims.begin(), trClaims.end()),
                std::vector<std::uint64_t>(trCovBits.begin(), trCovBits.end()), std::move(reservedHere)};
            const auto [insIt, _] = fast->transportCache.emplace(std::move(tKey), std::move(tVal));
            out.deltasRef = &insIt->second.claimDeltas;
            out.claimedRef = &insIt->second.claimedCoverage;
            out.reservedPassengers = &insIt->second.reservedPassengers;
            out.usedCapperSeats = insIt->second.usedCapperSeats;
            if (needLocalClaims)
                out.localClaims = std::move(computedClaims);
            return out;
        }

        double e0StrikerEffectiveHp(const ProductionModelInput & input, std::int32_t spawnTurn,
                                    std::span<const double> coverage, std::size_t ei)
        {
            if (ei >= input.enemies.size() || input.enemies[ei].hp <= 0.0)
                return 0.0;
            if (spawnTurn == 0)
                return input.enemies[ei].hp;
            const double cov = ei < coverage.size() ? coverage[ei] : 0.0;
            return input.enemies[ei].hp * std::max(0.0, 1.0 - std::max(0.0, cov));
        }

        CachedE0Outcome simulateE0Outcome(
            const UnifiedProductionModel & model, int siteIdx, int tmplIdx, std::int32_t spawnTurn,
            std::vector<std::size_t> & strikers,
            const std::vector<std::size_t> * e0Cappers,
            const std::vector<std::size_t> * e1Cappers,
            std::span<const double> coverage,
            const DynamicBitMask & absorbedMask)
        {
            const auto & input = Access::input(model);
            const auto & tmpl = input.templates[static_cast<std::size_t>(tmplIdx)];
            const MilliFunds unitCost = Access::templateCostFor(model, siteIdx, tmplIdx, spawnTurn);
            const std::int32_t siteDefStars = Access::siteDefenseStarsFor(model, siteIdx, tmplIdx);

            CachedE0Outcome out;
            const bool hasE0Cappers = spawnTurn == 0 && e0Cappers != nullptr && !e0Cappers->empty();
            bool hasUncovE1Capper = false;
            if (spawnTurn == 1 && e1Cappers != nullptr)
            {
                for (const std::size_t ei : *e1Cappers)
                {
                    if (e0StrikerEffectiveHp(input, spawnTurn, coverage, ei) > 0.0)
                    {
                        hasUncovE1Capper = true;
                        break;
                    }
                }
            }
            out.anyPadEvent = !strikers.empty() || hasE0Cappers || hasUncovE1Capper;
            if (!out.anyPadEvent)
                return out;
            out.anyE1CapperReaches = hasUncovE1Capper;
            std::stable_sort(strikers.begin(), strikers.end(), [&](std::size_t a, std::size_t b) {
                const double dA = a < tmpl.enemyFirstStrikeVsMe.size()
                    ? tmpl.enemyFirstStrikeVsMe[a] * e0StrikerEffectiveHp(input, spawnTurn, coverage, a) : 0.0;
                const double dB = b < tmpl.enemyFirstStrikeVsMe.size()
                    ? tmpl.enemyFirstStrikeVsMe[b] * e0StrikerEffectiveHp(input, spawnTurn, coverage, b) : 0.0;
                return dA > dB;
            });
            std::vector<std::size_t> usedKillerIds;
            for (const std::size_t ei : strikers)
            {
                if (out.remHp <= 0.0)
                    break;
                if (spawnTurn == 0 && absorbedMask.test(ei))
                    continue;
                const auto & enemy = input.enemies[ei];
                const double effHp = e0StrikerEffectiveHp(input, spawnTurn, coverage, ei);
                if (effHp <= 0.0)
                    continue;
                const double rawStrike = ei < tmpl.enemyFirstStrikeVsMe.size() ? tmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                const double defFactor = Access::modelUnitDefenseFactor(model, tmpl, siteDefStars, out.remHp);
                const double scaledStrike = rawStrike * (effHp / UNIFIED_PROD_FULL_HP) * defFactor;
                const double hitHp = std::min(out.remHp, scaledStrike / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                if (hitHp <= 0.0)
                    continue;
                const double afterUs = std::max(0.0, out.remHp - hitHp);
                const double rawC = (afterUs > 0.0 && tmpl.hasWeapons &&
                                     canDefenderCounter(enemy.minRange, tmpl.minRange, tmpl.maxRange,
                                                        tmpl.canCounterOnRangeAttacks) &&
                                     ei < tmpl.counterDamageWhenStruck.size())
                    ? tmpl.counterDamageWhenStruck[ei] : 0.0;
                const double eDefFactor = Access::combatDefenseFactor(
                    enemy.defenseBonusPct, 0, effHp, true, input.useAdvanceWars4DamageFormula,
                    input.terrainDefensePerStarPct, input.hpDefenseReduction);
                const double counterHp = std::min(
                    effHp, (rawC * (afterUs / UNIFIED_PROD_FULL_HP) * eDefFactor) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                const MilliFunds usLoss = static_cast<MilliFunds>(std::llround(
                    (static_cast<double>(unitCost) * hitHp) / UNIFIED_PROD_FULL_HP));
                const MilliFunds eLoss = static_cast<MilliFunds>(std::llround(
                    (static_cast<double>(enemy.replacementCost) * counterHp) / UNIFIED_PROD_FULL_HP));
                const MilliFunds altThreat =
                    (spawnTurn == 0 && enemy.bestE0FriendlyStrikeNet > 0) ? enemy.bestE0FriendlyStrikeNet : 0;
                if ((usLoss - eLoss) > altThreat || (altThreat == 0 && afterUs <= 0.0))
                {
                    out.remHp = afterUs;
                    out.ourSpawnLoss += usLoss;
                    out.enemyCounterLoss += eLoss;
                    out.absorbedAltThreat += altThreat;
                    if (spawnTurn == 0)
                        out.absorbedKillerMask.set(ei);
                    if (hasE0Cappers)
                        usedKillerIds.push_back(ei);
                }
            }
            if (hasE0Cappers)
            {
                for (const std::size_t ei : *e0Cappers)
                {
                    out.anyCapperReaches = true;
                    const bool spentEarlier = absorbedMask.test(ei);
                    if (!spentEarlier && std::ranges::find(usedKillerIds, ei) == usedKillerIds.end())
                        out.unspentCapperFree = true;
                }
            }
            return out;
        }
    } // namespace

    bool UnifiedProductionModel::isPropGuardedUncovered(std::size_t pi, std::span<const double> coverage) const
    {
        if (!m_fast)
            return false;
        const auto & snap = m_fast->snap();
        if (pi < snap.propGuardedLandFerry.size() && snap.propGuardedLandFerry[pi] != 0)
            return true;
        if (pi >= snap.propIsGuardedFerry.size() || snap.propIsGuardedFerry[pi] == 0)
            return false;
        for (const std::size_t ei : snap.propGuardEnemies[pi])
        {
            const double c = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
            if (c < 1.0)
                return true;
        }
        return false;
    }

    bool UnifiedProductionModel::isPropHqBlocked(std::size_t pi, std::span<const double> coverage) const
    {
        if (pi >= m_input.properties.size() || m_input.properties[pi].hqEliminationValue <= 0 || !m_fast)
            return false;
        const auto & snap = m_fast->snap();
        if (pi < snap.propHasEnemyProdOnLand.size() && snap.propHasEnemyProdOnLand[pi] != 0)
            return true;
        if (pi < snap.propHqGuardEnemies.size())
        {
            for (const std::size_t ei : snap.propHqGuardEnemies[pi])
            {
                const double c = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
                if (c < 1.0)
                    return true;
            }
        }
        return false;
    }

    bool UnifiedProductionModel::isSiteOverrunAt(int siteIdx, std::int32_t turn, std::span<const double> coverage,
                                                 MilliFunds frontBoughtCap) const
    {
        if (!m_fast || siteIdx < 0)
            return false;
        const auto & snap = m_fast->snap();
        const std::size_t si = static_cast<std::size_t>(siteIdx);
        if (si >= snap.siteOverrunTurn.size())
            return false;
        if (snap.siteOverrunTurn[si] > turn)
            return false;
        if (si >= snap.siteOverrunEnemies.size() || snap.siteOverrunEnemies[si].empty())
            return true;
        MilliFunds uncovEnemyCap = 0;
        for (const std::size_t ei : snap.siteOverrunEnemies[si])
        {
            if (ei >= m_input.enemies.size())
                continue;
            const auto & e = m_input.enemies[ei];
            const double cov = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
            const double rem = enemyRemainingShare(e, cov);
            if (rem > 0.0)
            {
                uncovEnemyCap += static_cast<MilliFunds>(std::llround(
                    (static_cast<double>(e.replacementCost) * e.hp * rem) / UNIFIED_PROD_FULL_HP));
            }
        }
        const MilliFunds localFriendCap = (si < snap.siteLocalFriendlyCap.size() ? snap.siteLocalFriendlyCap[si] : 0) +
            std::max<MilliFunds>(0, frontBoughtCap);
        return uncovEnemyCap > localFriendCap;
    }

    MilliFunds UnifiedProductionModel::evaluateGuardedIslandUnlockGain(
        int siteIdx, int tmplIdx, std::int32_t spawnTurn, std::int32_t firstFireTurn,
        std::span<const ClaimedEnemyCoverage> claimed, std::span<const double> coverage,
        std::span<const std::int32_t> baseClaims, std::vector<std::int32_t> * commitClaimsOut) const
    {
        (void)siteIdx;
        (void)tmplIdx;
        if (!m_fast)
            return 0;
        const auto & snap = m_fast->snap();
        if (!snap.transportTablesReady || snap.guardedFerryEnemyList.empty() ||
            claimed.empty() || firstFireTurn >= UNIFIED_PROD_UNREACHABLE_TURNS)
        {
            return 0;
        }
        if (m_input.friendlyCapperCount <= 0 && !m_fast->anyOwnCapperFactory)
            return 0;
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);
        if (firstFireTurn >= H)
            return 0;
        const std::int32_t capRate = std::max<std::int32_t>(1, m_fast->bestOwnCapperRate);
        const std::int32_t capTurns =
            std::max<std::int32_t>(1, (m_input.capturePointsToCapture + capRate - 1) / capRate);

        struct GuardedUnlockCand
        {
            std::size_t pi{0};
            std::int32_t readyTurn{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::int32_t baseClaim{0};
            bool includeHq{false};
            MilliFunds valueAtReady{0};
        };
        std::vector<GuardedUnlockCand> cands;
        for (std::size_t pi = 0; pi < m_input.properties.size(); ++pi)
        {
            if (pi >= snap.propIsGuardedFerry.size() || snap.propIsGuardedFerry[pi] == 0)
                continue;
            // Active enemy production islands spawn immediate counters; a lone ferried unit does not unlock them.
            if (pi < snap.propHasEnemyProdOnLand.size() && snap.propHasEnemyProdOnLand[pi] != 0)
                continue;
            const auto & guards = snap.propGuardEnemies[pi];
            if (guards.empty())
                continue;
            bool touchedGuard = false;
            std::int32_t maxGuardTurn = 0;
            double prevSum = 0.0;
            double afterSum = 0.0;
            for (const std::size_t g : guards)
            {
                const double baseC = (g < coverage.size() && coverage[g] > 0.0) ? coverage[g] : 0.0;
                double addC = 0.0;
                for (const auto & item : claimed)
                {
                    if (item.enemyIdx == g && item.frac > 0.0)
                    {
                        addC += item.frac;
                        const std::int32_t t = item.stopTurn < UNIFIED_PROD_UNREACHABLE_TURNS ? item.stopTurn : firstFireTurn;
                        if (t > maxGuardTurn)
                            maxGuardTurn = t;
                    }
                }
                if (addC > 0.0)
                    touchedGuard = true;
                prevSum += std::min(1.0, baseC);
                afterSum += std::min(1.0, baseC + addC);
            }
            if (!touchedGuard)
                continue;
            // Require full guard clearance and non-redundant marginal clearance (never re-unlock an already cleared island).
            const double guardCount = static_cast<double>(guards.size());
            if (prevSum >= guardCount || afterSum < guardCount)
                continue;
            const std::int32_t guardClearTurn = maxGuardTurn > 0 ? maxGuardTurn : firstFireTurn;
            const std::int32_t capArrive = (pi < snap.minCapperFerryArrive.size() &&
                                            snap.minCapperFerryArrive[pi] < UNIFIED_PROD_UNREACHABLE_TURNS)
                ? (spawnTurn + snap.minCapperFerryArrive[pi])
                : guardClearTurn;
            const std::int32_t readyTurn = std::max(guardClearTurn + 1, capArrive);
            const std::int32_t unlockOwnTurn = readyTurn + capTurns;
            const std::int32_t baseClaim = pi < baseClaims.size() ? baseClaims[pi] : H;
            if (unlockOwnTurn >= H || unlockOwnTurn >= baseClaim)
                continue;
            bool hqBlockedAfter = false;
            if (m_input.properties[pi].hqEliminationValue > 0 && pi < snap.propHqGuardEnemies.size())
            {
                for (const std::size_t g : snap.propHqGuardEnemies[pi])
                {
                    const double baseC = (g < coverage.size() && coverage[g] > 0.0) ? coverage[g] : 0.0;
                    double addC = 0.0;
                    for (const auto & item : claimed)
                    {
                        if (item.enemyIdx == g && item.frac > 0.0)
                            addC += item.frac;
                    }
                    if (baseC + addC < 1.0)
                    {
                        hqBlockedAfter = true;
                        break;
                    }
                }
            }
            const MilliFunds valAtReady = std::max<MilliFunds>(
                0, rolePropertyStreamValue(*this, pi, unlockOwnTurn, !hqBlockedAfter) -
                       rolePropertyStreamValue(*this, pi, baseClaim, !hqBlockedAfter));
            if (valAtReady <= 0)
                continue;
            cands.push_back({pi, readyTurn, baseClaim, !hqBlockedAfter, valAtReady});
        }
        if (cands.empty())
            return 0;
        // Conserve capper action economy: schedule unlocked captures sequentially on available capper calendars.
        std::ranges::sort(cands, [](const GuardedUnlockCand & a, const GuardedUnlockCand & b) {
            return std::tuple{-a.valueAtReady, a.readyTurn, a.pi} <
                std::tuple{-b.valueAtReady, b.readyTurn, b.pi};
        });
        int refCapperTmplIdx = -1;
        for (int ti = 0; ti < static_cast<int>(m_input.templates.size()); ++ti)
        {
            const auto & t = m_input.templates[static_cast<std::size_t>(ti)];
            if (t.canCapture && t.captureRate > 0 && t.movementPoints > 0)
            {
                refCapperTmplIdx = ti;
                break;
            }
        }
        if (refCapperTmplIdx < 0)
            return 0;
        const std::int32_t ferrySlotsCap = std::max<std::int32_t>(
            1, snap.totalWaitingLiveTransportSlots + (m_fast->anyTransportTemplate ? 1 : 0));
        const std::int32_t availCapCount = std::max<std::int32_t>(
            1, std::min<std::int32_t>(
                   m_input.friendlyCapperCount > 0 ? m_input.friendlyCapperCount : 1, ferrySlotsCap));
        struct CapCalendar
        {
            std::int32_t freeTurn{0};
            int lastProp{-1};
        };
        std::vector<CapCalendar> calendars(static_cast<std::size_t>(availCapCount));
        MilliFunds totalUnlock = 0;
        for (const auto & cand : cands)
        {
            int bestCal = -1;
            std::int32_t bestOwnTurn = H;
            for (std::size_t ci = 0; ci < calendars.size(); ++ci)
            {
                std::int32_t walkT = 0;
                if (calendars[ci].lastProp >= 0)
                {
                    const std::int32_t t = travelTurnsPropToProp(
                        calendars[ci].lastProp, static_cast<int>(cand.pi),
                        m_input.templates[static_cast<std::size_t>(refCapperTmplIdx)]);
                    if (t >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    walkT = std::max<std::int32_t>(1, t);
                }
                const std::int32_t startCap = std::max(cand.readyTurn, calendars[ci].freeTurn + walkT);
                const std::int32_t ownTurn = startCap + capTurns;
                if (ownTurn < bestOwnTurn)
                {
                    bestOwnTurn = ownTurn;
                    bestCal = static_cast<int>(ci);
                }
            }
            if (bestCal < 0 || bestOwnTurn >= H || bestOwnTurn >= cand.baseClaim)
                continue;
            const MilliFunds marginal = std::max<MilliFunds>(
                0, rolePropertyStreamValue(*this, cand.pi, bestOwnTurn, cand.includeHq) -
                       rolePropertyStreamValue(*this, cand.pi, cand.baseClaim, cand.includeHq));
            if (marginal <= 0)
                continue;
            totalUnlock += marginal;
            calendars[static_cast<std::size_t>(bestCal)].freeTurn = bestOwnTurn;
            calendars[static_cast<std::size_t>(bestCal)].lastProp = static_cast<int>(cand.pi);
            if (commitClaimsOut != nullptr && cand.pi < commitClaimsOut->size() &&
                bestOwnTurn < (*commitClaimsOut)[cand.pi])
            {
                (*commitClaimsOut)[cand.pi] = bestOwnTurn;
            }
        }
        return totalUnlock;
    }

    void UnifiedProductionModel::visitPaidFerryCaptures(int site, int ti, const GreedyTurnOutcome & state,
                                                       const ProductionFerryEnumeration & enumerate) const
    {
        if (!m_input.templates[static_cast<std::size_t>(ti)].canCapture || state.boughtCapperTransportSlots <= 0)
            return;
        auto claims = state.claims;
        evaluateCapperGain(site, ti, 0, false, state.capperCount, claims, state.coverage,
            state.boughtCapperTransportSlots, state.capperFerrySeatState, nullptr, nullptr, nullptr, nullptr,
            state.ferryBoardings, nullptr, nullptr, &enumerate);
    }

    MilliFunds UnifiedProductionModel::probePaidFerryFastSoloAndUpperBound(
        int site, int ti, const GreedyTurnOutcome & state, const ProductionFerryWork * work,
        std::optional<ProductionFerryBoarding> & soloBoardingOut) const
    {
        soloBoardingOut.reset();
        if (!m_fast || ti < 0 || static_cast<std::size_t>(ti) >= m_input.templates.size() ||
            site < 0 || static_cast<std::size_t>(site) >= m_input.sites.size() ||
            state.boughtCapperTransportSlots <= 0 || m_input.properties.empty())
        {
            return 0;
        }
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(ti)];
        if (!tmpl.canCapture || tmpl.captureRate <= 0 || tmpl.movementPoints <= 0)
            return 0;
        const auto & snap = m_fast->snap();
        const std::size_t bKey = static_cast<std::size_t>(site) * m_input.templates.size() + static_cast<std::size_t>(ti);
        if (!snap.transportTablesReady || bKey >= snap.boughtTransportBySiteCapTmpl.size() ||
            snap.boughtTransportBySiteCapTmpl[bKey].empty())
        {
            return 0;
        }
        const auto & legs = snap.boughtTransportBySiteCapTmpl[bKey];
        const std::int32_t horizon = std::max<std::int32_t>(1, m_input.horizonTurns);
        const std::int32_t capTurns = std::max<std::int32_t>(
            1, (std::max<std::int32_t>(1, m_input.capturePointsToCapture) + tmpl.captureRate - 1) / tmpl.captureRate);
        const std::size_t propCnt = std::min(m_input.properties.size(), state.claims.size());
        if (work != nullptr && !work->charge(static_cast<std::int64_t>(propCnt)))
            return 0;
        std::vector<MilliFunds> ferryBaseVal(propCnt, 0);
        for (std::size_t pi = 0; pi < propCnt; ++pi)
        {
            ferryBaseVal[pi] = rolePropertyStreamValue(
                *this, pi, state.claims[pi], !isPropHqBlocked(pi, state.coverage));
        }
        const bool hasP2p = tmpl.gridId >= 0 &&
            static_cast<std::size_t>(tmpl.gridId) < m_fast->sc->propToPropByGrid.size() &&
            !m_fast->sc->propToPropByGrid[static_cast<std::size_t>(tmpl.gridId)].empty();
        std::vector<std::int32_t> minOptArrive(propCnt, UNIFIED_PROD_UNREACHABLE_TURNS);
        for (const auto & leg : legs)
        {
            if (firstFreeFerrySeat(state.capperFerrySeatState, leg.slotStart, leg.slotCount, true) < 0)
                continue;
            const std::size_t prop = static_cast<std::size_t>(leg.propIdx);
            if (prop >= propCnt)
                continue;
            const auto & facts = m_input.properties[prop];
            if (facts.blocked || (facts.owner == OwnerSign::Ours && !facts.singleTurnStepActivate) ||
                isPropGuardedUncovered(prop, state.coverage))
            {
                continue;
            }
            const auto & vessel = m_input.templates[static_cast<std::size_t>(leg.hullTemplate)];
            const bool canRefresh = vessel.refreshesTransportPassengersAtDawn && tmpl.preservesPassengerActivationAtDawn;
            const std::int32_t optArrive = std::max<std::int32_t>(0, leg.arriveTurns - static_cast<std::int32_t>(canRefresh));
            minOptArrive[prop] = std::min(minOptArrive[prop], optArrive);
        }
        struct PropOptBound
        {
            MilliFunds optUb{0};
            std::size_t prop{0};
            std::int32_t optArrive{0};
        };
        std::vector<PropOptBound> propBounds;
        MilliFunds maxGainUb = 0;
        for (std::size_t prop = 0; prop < propCnt; ++prop)
        {
            if (minOptArrive[prop] >= UNIFIED_PROD_UNREACHABLE_TURNS)
                continue;
            const MilliFunds ub = optimisticSinglePropChainUpperBound(
                *this, prop, minOptArrive[prop], horizon, capTurns, state.coverage, state.claims,
                ferryBaseVal, hasP2p, tmpl.gridId);
            if (ub > 0)
            {
                maxGainUb = std::max(maxGainUb, ub);
                propBounds.push_back({ub, prop, minOptArrive[prop]});
            }
        }
        if (maxGainUb <= 0)
            return 0;
        MilliFunds bestFerryGain = 0;
        std::vector<std::pair<std::size_t, std::int32_t>> bestFerryChain;
        std::ptrdiff_t bestFerrySeat = -1;
        bool bestFerryIsBought = false;
        const auto origin = m_input.sites[static_cast<std::size_t>(site)].tile;
        evaluateCapperBoardingLegs(
            *this, ti, tmpl, origin, 0, horizon, capTurns, state.coverage, state.claims, ferryBaseVal,
            state.capperFerrySeatState, legs, state.ferryBoardings, true, hasP2p,
            bestFerryGain, bestFerryChain, bestFerrySeat, bestFerryIsBought, soloBoardingOut,
            nullptr, nullptr, work);
        if (m_input.disableSearchBounds || (work != nullptr && work->exhausted) || !hasP2p)
            return maxGainUb;
        // Exact travel-aware compact chain upper bound from each leg's earliest arrival tightens fastUb cleanly.
        std::stable_sort(propBounds.begin(), propBounds.end(), [](const PropOptBound & a, const PropOptBound & b) {
            return a.optUb > b.optUb;
        });
        MilliFunds exactUb = bestFerryGain;
        FerryChainCtx::StaticApproachCache staticApproaches;
        std::vector<CompactChainMemoEntry> probeMemo(propCnt * static_cast<std::size_t>(horizon));
        std::unordered_map<std::uint64_t, CompactChainMemoEntry> probeFiniteMemo;
        const bool mapHasSingleTurn = std::ranges::any_of(
            m_input.properties, &ProductionCapturableProperty::singleTurnStepActivate);
        CompactChainResolveCtx probeCtx{
            *this, m_input, tmpl, 0, horizon, capTurns, state.coverage, state.claims, ferryBaseVal,
            hasP2p, true, mapHasSingleTurn, exactUb + 1, work, {}, staticApproaches, probeMemo, probeFiniteMemo};
        for (const auto & pb : propBounds)
        {
            if (pb.optUb <= exactUb)
                break;
            probeCtx.minReqGain = exactUb + 1;
            const auto * memo = resolveCompactFerryChain(probeCtx, pb.prop, pb.optArrive);
            if (memo == nullptr)
                return std::max(exactUb, pb.optUb);
            if (memo->bestGain > exactUb)
                exactUb = memo->bestGain;
        }
        return exactUb;
    }

    MilliFunds UnifiedProductionModel::evaluateCapperGain(int siteIdx, int tmplIdx, std::int32_t spawnTurn, bool hasCombatPresence,
                              std::int32_t friendlyCapperCount,
                              std::vector<std::int32_t> & claims,
                              std::span<const double> coverage,
                              std::int32_t boughtCapperTransportSlots,
                              const DynamicBitMask & capperFerrySeatState,
                              std::ptrdiff_t * usedFerrySeatOut,
                              bool * usedBoughtTrOut,
                              TilePoint * lastCapTileOut,
                              std::int32_t * lastCapDoneTurnOut,
                              std::span<const ProductionFerryBoarding> ferryBoardings,
                              std::optional<ProductionFerryBoarding> * ferryBoardingOut,
                              const ProductionFerryBoarding * requiredBoarding,
                              const ProductionFerryEnumeration * enumerate,
                              const ProductionFerryWork * ferryWork, bool allowPaidFerry) const
    {
        if (usedFerrySeatOut != nullptr)
            *usedFerrySeatOut = -1;
        if (usedBoughtTrOut != nullptr)
            *usedBoughtTrOut = false;
        if (lastCapTileOut != nullptr)
            *lastCapTileOut = INVALID_TILE;
        if (lastCapDoneTurnOut != nullptr)
            *lastCapDoneTurnOut = UNIFIED_PROD_UNREACHABLE_TURNS;
        if (ferryBoardingOut != nullptr)
            ferryBoardingOut->reset();
        (void)friendlyCapperCount;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        const std::int32_t effCapMp = templateMovePointsFor(tmplIdx, spawnTurn);
        if (!tmpl.canCapture || tmpl.captureRate <= 0 || effCapMp <= 0 || m_input.properties.empty())
            return 0;
        ProductionUnitTemplate futCapTmpl;
        const ProductionUnitTemplate & moveTmpl = (effCapMp != tmpl.movementPoints)
            ? (futCapTmpl = tmpl, futCapTmpl.movementPoints = effCapMp, futCapTmpl)
            : tmpl;
        const std::size_t bKey = static_cast<std::size_t>(siteIdx) * m_input.templates.size() +
                                 static_cast<std::size_t>(tmplIdx);
        const FastCache::DynamicSnapshot * snapPtr = m_fast ? &m_fast->snap() : nullptr;
        bool checkLiveTransport = false;
        if (snapPtr != nullptr && snapPtr->transportTablesReady &&
            bKey < snapPtr->waitingTransportBySiteCapTmpl.size() &&
            !snapPtr->waitingTransportBySiteCapTmpl[bKey].empty())
        {
            for (const auto & leg : snapPtr->waitingTransportBySiteCapTmpl[bKey])
            {
                if (firstFreeFerrySeat(capperFerrySeatState, leg.slotStart, leg.slotCount) >= 0)
                {
                    checkLiveTransport = true;
                    break;
                }
            }
        }
        const bool checkBoughtTransport = allowPaidFerry && snapPtr != nullptr && snapPtr->transportTablesReady &&
            boughtCapperTransportSlots > 0 &&
            bKey < snapPtr->boughtTransportBySiteCapTmpl.size() &&
            !snapPtr->boughtTransportBySiteCapTmpl[bKey].empty();
        const bool checkWaitingTransport = checkLiveTransport || checkBoughtTransport;
        std::vector<std::int32_t> origClaims;
        if (checkWaitingTransport)
            origClaims = claims;
        const std::int32_t horizon = m_input.horizonTurns;
        const std::int32_t capTurns =
            (m_input.capturePointsToCapture + tmpl.captureRate - 1) / tmpl.captureRate;

        const std::int32_t startTurn = spawnTurn + 1;
        MilliFunds totalGain = 0;
        if (requiredBoarding == nullptr && enumerate == nullptr && startTurn < horizon)
        {
            const auto walkDomain = capperWalkDomain(*this, siteIdx, tmplIdx, spawnTurn, capTurns);
            std::vector<CapPropMeta> metas;
            const bool checkDoomed = snapPtr != nullptr && !snapPtr->enemyLocalEnemyCap.empty() &&
                (!m_input.friendlyCombatUnits.empty() || !m_input.friendlyPassengers.empty());
            std::vector<CapperDoomThreat> deadlyEnemies;
            if (checkDoomed)
            {
                for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                {
                    const auto & e = m_input.enemies[ei];
                    if (e.hp <= 0.0 || e.isProjected || e.canCapture || e.replacementCost <= 0)
                        continue;
                    if (snapPtr->enemyLocalEnemyCap[ei] <= snapPtr->enemyLocalFriendlyCap[ei])
                        continue;
                    const double cov = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
                    const double rem = enemyRemainingShare(e, cov);
                    if (rem <= 0.0)
                        continue;
                    const double eStrike = (ei < tmpl.enemyFirstStrikeVsMe.size() && enemyCanStrikeTemplate(tmpl, ei, e))
                        ? tmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                    if (eStrike > 0.0)
                        deadlyEnemies.push_back({ei, rem});
                }
            }
            bool anySingleTurnProp = false;
            if (m_fast)
            {
                metas.reserve(m_fast->activeCapperProps.size());
                for (const int p : m_fast->activeCapperProps)
                {
                    appendCapPropMeta(
                        *this, p, tmpl, startTurn, capTurns, horizon, walkDomain, hasCombatPresence,
                        claims, coverage, deadlyEnemies, metas, anySingleTurnProp);
                }
            }
            else
            {
                metas.reserve(m_input.properties.size());
                for (int p = 0; p < static_cast<int>(m_input.properties.size()); ++p)
                {
                    appendCapPropMeta(
                        *this, p, tmpl, startTurn, capTurns, horizon, walkDomain, hasCombatPresence,
                        claims, coverage, deadlyEnemies, metas, anySingleTurnProp);
                }
            }
            if (!metas.empty())
            {
                const std::size_t mCnt = metas.size();
                std::vector<std::uint8_t> visited(mCnt, 0);
                std::vector<std::pair<int, std::int32_t>> curChain;
                std::vector<std::pair<int, std::int32_t>> bestChain;
                std::int32_t bestTurnSum = std::numeric_limits<std::int32_t>::max();
                const std::int32_t minStepTurns = anySingleTurnProp ? 1 : capTurns;
                std::vector<std::vector<StepCand>> stepsByDepth(
                    static_cast<std::size_t>(std::max<std::int32_t>(1, horizon)) + 2);
                WalkChainCtx walkCtx{
                    *this, m_input, siteIdx, moveTmpl, horizon, capTurns, minStepTurns,
                    anySingleTurnProp, metas, visited, curChain, bestChain, stepsByDepth,
                    totalGain, bestTurnSum};
                searchWalkChain(walkCtx, -1, startTurn, 0, 0, 0);
                for (const auto & [p, ownT] : bestChain)
                    claims[static_cast<std::size_t>(p)] = ownT;
                if (!bestChain.empty())
                {
                    const auto & [lastP, lastOwnT] = bestChain.back();
                    const auto & lastPr = m_input.properties[static_cast<std::size_t>(lastP)];
                    if (lastCapTileOut != nullptr)
                        *lastCapTileOut = lastPr.tile;
                    if (lastCapDoneTurnOut != nullptr)
                        *lastCapDoneTurnOut = lastPr.singleTurnStepActivate ? (lastOwnT + 1) : lastOwnT;
                }
            }
        }
        // If an unfilled live friendly transport is waiting, compare walking against boarding it to unlock outer islands.
        if (checkWaitingTransport && snapPtr != nullptr)
        {
            const bool hasP2p = tmpl.gridId >= 0 &&
                static_cast<std::size_t>(tmpl.gridId) < m_fast->sc->propToPropByGrid.size() &&
                !m_fast->sc->propToPropByGrid[static_cast<std::size_t>(tmpl.gridId)].empty();
            const std::size_t propCnt = std::min(m_input.properties.size(), origClaims.size());
            const auto * work = enumerate != nullptr ? &enumerate->work : ferryWork;
            if (checkBoughtTransport && work != nullptr && !work->charge(static_cast<std::int64_t>(propCnt)))
                return 0;
            std::vector<MilliFunds> ferryBaseVal(propCnt, 0);
            for (std::size_t pi = 0; pi < propCnt; ++pi)
            {
                ferryBaseVal[pi] = rolePropertyStreamValue(
                    *this, pi, origClaims[pi], !isPropHqBlocked(pi, coverage));
            }
            MilliFunds bestFerryGain = 0;
            std::vector<std::pair<std::size_t, std::int32_t>> bestFerryChain;
            std::ptrdiff_t bestFerrySeat = -1;
            bool bestFerryIsBought = false;
            std::optional<ProductionFerryBoarding> bestBoarding;
            const auto origin = m_input.sites[static_cast<std::size_t>(siteIdx)].tile;
            if (checkLiveTransport && requiredBoarding == nullptr && enumerate == nullptr)
            {
                evaluateCapperBoardingLegs(
                    *this, tmplIdx, moveTmpl, origin, spawnTurn, horizon, capTurns, coverage, origClaims, ferryBaseVal,
                    capperFerrySeatState, snapPtr->waitingTransportBySiteCapTmpl[bKey], ferryBoardings, false, hasP2p,
                    bestFerryGain, bestFerryChain, bestFerrySeat, bestFerryIsBought, bestBoarding);
            }
            if (checkBoughtTransport)
            {
                evaluateCapperBoardingLegs(
                    *this, tmplIdx, moveTmpl, origin, spawnTurn, horizon, capTurns, coverage, origClaims, ferryBaseVal,
                    capperFerrySeatState, snapPtr->boughtTransportBySiteCapTmpl[bKey], ferryBoardings, true, hasP2p,
                    bestFerryGain, bestFerryChain, bestFerrySeat, bestFerryIsBought, bestBoarding, requiredBoarding,
                    enumerate, ferryWork);
                if (work != nullptr && work->exhausted)
                    return 0;
            }
            if (bestFerryGain > totalGain)
            {
                totalGain = bestFerryGain;
                claims = std::move(origClaims);
                for (const auto & [pi, ownT] : bestFerryChain)
                    claims[pi] = ownT;
                if (usedFerrySeatOut != nullptr)
                    *usedFerrySeatOut = bestFerrySeat;
                if (usedBoughtTrOut != nullptr)
                    *usedBoughtTrOut = bestFerryIsBought;
                if (ferryBoardingOut != nullptr)
                    *ferryBoardingOut = bestBoarding;
                if (!bestFerryChain.empty())
                {
                    const auto & [lastPi, lastOwnT] = bestFerryChain.back();
                    const auto & lastPr = m_input.properties[lastPi];
                    if (lastCapTileOut != nullptr)
                        *lastCapTileOut = lastPr.tile;
                    if (lastCapDoneTurnOut != nullptr)
                        *lastCapDoneTurnOut = lastPr.singleTurnStepActivate ? (lastOwnT + 1) : lastOwnT;
                }
            }
        }
        return totalGain;
    }

    MilliFunds UnifiedProductionModel::evaluateScreenGain(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                              MilliFunds friendlyDirectCapital, std::int32_t friendlyDirectVehicles,
                              std::int32_t friendlyIndirectCount,
                              std::int32_t friendlyScreenBodies,
                              std::span<const double> coverage) const
    {
        const TilePoint siteTile = (siteIdx >= 0 && siteIdx < static_cast<int>(m_input.sites.size()))
            ? m_input.sites[static_cast<std::size_t>(siteIdx)].tile : INVALID_TILE;
        return evaluateScreenGainFrom(
            siteIdx, tmplIdx, spawnTurn, siteTile, spawnTurn + 1, false,
            friendlyDirectCapital, friendlyDirectVehicles, friendlyIndirectCount, friendlyScreenBodies, coverage);
    }

    MilliFunds UnifiedProductionModel::evaluateScreenGainFrom(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                              TilePoint originTile, std::int32_t startActiveTurn, bool isResidual,
                              MilliFunds friendlyDirectCapital, std::int32_t friendlyDirectVehicles,
                              std::int32_t friendlyIndirectCount,
                              std::int32_t friendlyScreenBodies,
                              std::span<const double> coverage) const
    {
        const bool profOn = m_fast && m_fast->prof.enabled;
        FastCache::ScopedTimer scrTimer(profOn, m_fast ? &m_fast->prof.scrNs : nullptr);
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        const std::int32_t horizon = std::max<std::int32_t>(1, m_input.horizonTurns);
        if (!tmpl.canMoveAndFire || tmpl.movementPoints <= 0 || tmpl.cost <= 0 || tmpl.ignoresCollision ||
            originTile == INVALID_TILE || startActiveTurn >= horizon)
        {
            return 0;
        }
        MilliFunds minDirectVehicleCost = (m_fast && static_cast<std::size_t>(siteIdx) < m_fast->siteMinDirectVehicleCost.size())
            ? m_fast->siteMinDirectVehicleCost[static_cast<std::size_t>(siteIdx)] : 0;
        if (!m_fast)
        {
            for (const int ti : m_input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices)
            {
                if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                    continue;
                const auto & t = m_input.templates[static_cast<std::size_t>(ti)];
                if (t.hasWeapons && t.canMoveAndFire && !t.canCapture &&
                    ProdInternal::isGroundDomainUnit(t.unitType, t.bypassesGroundDefense) && t.cost > 0 &&
                    (minDirectVehicleCost == 0 || t.cost < minDirectVehicleCost))
                {
                    minDirectVehicleCost = t.cost;
                }
            }
        }
        MilliFunds minIndirectCost = m_fast ? m_fast->minGroundIndirectCost : 0;
        if (minIndirectCost <= 0)
        {
            for (const auto & t : m_input.templates)
            {
                if (t.hasWeapons && !t.canMoveAndFire && t.maxRange > 1 && t.cost > 0 &&
                    !ProdInternal::isNavalUnitType(t.unitType) &&
                    (minIndirectCost == 0 || t.cost < minIndirectCost))
                {
                    minIndirectCost = t.cost;
                }
            }
        }
        const bool hasProtectedIndirect = friendlyIndirectCount > 0;
        const bool incomingArmor = (friendlyDirectVehicles <= 0 && !hasProtectedIndirect && spawnTurn == 0 &&
                                    minDirectVehicleCost > 0 && m_input.currentFunds >= minDirectVehicleCost);
        if (friendlyDirectVehicles <= 0 && !hasProtectedIndirect && !incomingArmor)
            return 0;
        const MilliFunds liveMaxDirect = m_fast ? m_fast->snap().maxLiveFriendlyDirectCost : 0;
        const MilliFunds liveMaxIndirect = m_fast ? m_fast->snap().maxLiveFriendlyIndirectCost : 0;
        MilliFunds indirectAnchorCost = minIndirectCost;
        if (liveMaxIndirect > 0)
            indirectAnchorCost = liveMaxIndirect;
        else if (m_input.friendlyIndirectCapital > 0 && m_input.friendlyIndirectCount > 0)
            indirectAnchorCost = std::max<MilliFunds>(1, m_input.friendlyIndirectCapital / m_input.friendlyIndirectCount);
        const MilliFunds effIndirectCapital = hasProtectedIndirect
            ? std::max(m_input.friendlyIndirectCapital,
                       indirectAnchorCost * static_cast<MilliFunds>(friendlyIndirectCount))
            : 0;
        const MilliFunds curAvgFallback = hasProtectedIndirect
            ? std::max<MilliFunds>(1, indirectAnchorCost) : minDirectVehicleCost;
        const MilliFunds curAvgCap = friendlyDirectVehicles > 0
            ? std::max<MilliFunds>(1, friendlyDirectCapital / friendlyDirectVehicles)
            : curAvgFallback;
        const MilliFunds curDirectUnitCap = friendlyDirectVehicles > 0
            ? std::max(curAvgCap, std::min(friendlyDirectCapital, liveMaxDirect))
            : curAvgCap;
        const MilliFunds curPerUnitCap = hasProtectedIndirect
            ? std::max(curDirectUnitCap, indirectAnchorCost)
            : curDirectUnitCap;
        // Keep Wave-0 and Wave-1 screen anchors time-consistent so delaying an Infantry to Wave 1 never invents extra screen value.
        const MilliFunds baseAvgFallback = m_input.friendlyIndirectCount > 0
            ? std::max<MilliFunds>(1, indirectAnchorCost) : minDirectVehicleCost;
        const MilliFunds baseDirectAvg = (m_input.friendlyDirectCapital > 0 && effectiveDirectVehicles() > 0)
            ? std::max<MilliFunds>(1, m_input.friendlyDirectCapital / effectiveDirectVehicles())
            : baseAvgFallback;
        const MilliFunds baseDirectUnitCap = (m_input.friendlyDirectCapital > 0 && effectiveDirectVehicles() > 0)
            ? std::max(baseDirectAvg, std::min(m_input.friendlyDirectCapital, liveMaxDirect))
            : baseDirectAvg;
        const MilliFunds basePerUnitCap = m_input.friendlyIndirectCount > 0
            ? std::max(baseDirectUnitCap, indirectAnchorCost)
            : baseDirectUnitCap;
        const MilliFunds anchorFloor = friendlyDirectVehicles > 0 || incomingArmor
            ? minDirectVehicleCost : indirectAnchorCost;
        const MilliFunds perCombatUnitCap = (spawnTurn > 0 && basePerUnitCap > 0)
            ? std::min(curPerUnitCap, std::max(basePerUnitCap, anchorFloor))
            : curPerUnitCap;
        const MilliFunds incomingAnchor = incomingArmor ? minDirectVehicleCost : MilliFunds{0};
        const MilliFunds directAnchor = friendlyDirectCapital > 0 ? friendlyDirectCapital : incomingAnchor;
        const MilliFunds effProtectedCapital = std::max(directAnchor, effIndirectCapital);
        if (effProtectedCapital <= 0 || tmpl.cost * 2 > effProtectedCapital)
            return 0;

        std::int32_t groundEnemyStrikers =
            (m_fast && static_cast<std::size_t>(tmplIdx) < m_fast->groundEnemyStrikersByTmpl.size())
            ? m_fast->groundEnemyStrikersByTmpl[static_cast<std::size_t>(tmplIdx)] : 0;
        if (!m_fast)
        {
            for (const auto & enemy : m_input.enemies)
            {
                if (enemy.hp > 0.0 && enemy.canMoveAndFire && !enemy.ignoresCollision &&
                    !(ProdInternal::isAirUnitType(enemy.unitType, enemy.bypassesGroundScreen) && enemy.gridId < 0) &&
                    !(enemy.canCapture && enemy.replacementCost <= tmpl.cost) && enemy.spawnDelayTurns <= 0)
                {
                    ++groundEnemyStrikers;
                }
            }
        }
        if (groundEnemyStrikers <= 0)
            return 0;
        // Cap Wave-1 screen demand to Wave-0 baseline so delaying a screen to Wave 1 never invents extra screenGain.
        const std::int32_t effScreenDirect = spawnTurn > 0
            ? std::min(friendlyDirectVehicles, effectiveDirectVehicles())
            : friendlyDirectVehicles;
        const std::int32_t effScreenIndirect = spawnTurn > 0
            ? std::min(friendlyIndirectCount, m_input.friendlyIndirectCount)
            : friendlyIndirectCount;
        const std::int32_t rawNeeded = std::min(groundEnemyStrikers, effScreenDirect + effScreenIndirect);
        const bool isNavalTmpl = ProdInternal::isNavalUnitType(tmpl.unitType);
        const std::int32_t domainFrontSlots = isNavalTmpl ? m_navalFrontDirectSlots : m_totalFrontDirectSlots;
        const std::int32_t neededScreens = domainFrontSlots > 0
            ? std::min(rawNeeded, domainFrontSlots)
            : rawNeeded;
        if (neededScreens <= 0)
            return 0;
        if (friendlyScreenBodies >= neededScreens && tmpl.cost * 2 > perCombatUnitCap)
            return 0;
        const std::int32_t queueRank = friendlyScreenBodies / neededScreens;
        const std::int32_t screenDenom = friendlyScreenBodies < neededScreens
            ? 1 : (2 + (friendlyScreenBodies - neededScreens));
        const bool hasDirectArmor = friendlyDirectVehicles > 0;
        ScreenCacheKeyView screenView;
        if (m_fast)
        {
            auto & covBits = m_fast->scratchScreenCovBits;
            covBits.resize(m_fast->liveGroundMobileEnemies.size());
            for (std::size_t i = 0; i < m_fast->liveGroundMobileEnemies.size(); ++i)
            {
                const std::size_t ei = m_fast->liveGroundMobileEnemies[i];
                const double c = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
                covBits[i] = std::bit_cast<std::uint64_t>(c);
            }
            screenView = ScreenCacheKeyView{
                siteIdx, tmplIdx, spawnTurn, originTile, startActiveTurn, isResidual, hasProtectedIndirect,
                hasDirectArmor, domainFrontSlots, perCombatUnitCap, neededScreens, friendlyScreenBodies, covBits};
            if (const auto it = m_fast->screenCache.find(screenView); it != m_fast->screenCache.end())
            {
                if (profOn)
                    ++m_fast->prof.scrHit;
                return it->second;
            }
            if (m_fast->masterTomorrowReadCache != nullptr)
            {
                if (const auto mIt = m_fast->masterTomorrowReadCache->screenCache.find(screenView);
                    mIt != m_fast->masterTomorrowReadCache->screenCache.end())
                {
                    if (profOn)
                        ++m_fast->prof.scrHit;
                    return mIt->second;
                }
            }
            if (profOn)
                ++m_fast->prof.scrMiss;
        }

        std::vector<MilliFunds> localSurpluses;
        auto & surpluses = m_fast ? m_fast->scratchScreenSurpluses : localSurpluses;
        surpluses.clear();
        const std::size_t enemyCount = m_input.enemies.size();
        const std::size_t stKey =
            static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
        if (!isResidual && m_fast && !m_fast->isParallelWorker && !m_fast->sc->frozen &&
            stKey < m_fast->sc->siteTmplPrecomputed.size() &&
            m_fast->sc->siteTmplPrecomputed[stKey] == 0)
        {
            ensureSiteTmplPrecomputed(siteIdx, tmplIdx);
        }
        const bool hasPrecomputedMoveTurns = !isResidual && m_fast &&
            stKey < m_fast->sc->siteTmplPrecomputed.size() &&
            m_fast->sc->siteTmplPrecomputed[stKey] != 0;
        const std::size_t siteTmplBase = stKey * enemyCount;
        const std::size_t threatMode = hasProtectedIndirect ? 1 : 0;
        const std::vector<std::int32_t> * resFwdPtr = nullptr;
        const std::vector<std::int32_t> * resTsPtr = nullptr;
        bool resOriginEnterable = false;
        const std::int32_t resMinR = std::max<std::int32_t>(1, tmpl.minRange);
        const std::int32_t resMaxR = std::max<std::int32_t>(resMinR, tmpl.maxRange);
        const bool resHasSpatialRange = !tmpl.tileMaxRange.empty();
        const std::int32_t resScanMaxR = resHasSpatialRange ? std::max(resMaxR, tmpl.maxPossibleRange) : resMaxR;
        if (isResidual && tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(m_input.grids.size()) &&
            originTile.x >= 0 && originTile.x < m_input.width && originTile.y >= 0 && originTile.y < m_input.height)
        {
            resFwdPtr = getTileForward(tmpl.gridId, originTile);
            if (resFwdPtr != nullptr && !resFwdPtr->empty())
            {
                const auto & grid = m_input.grids[static_cast<std::size_t>(tmpl.gridId)];
                resOriginEnterable = grid.tileEnterable(originTile.x, originTile.y);
                if (grid.maxEdgeCost() > 1)
                    resTsPtr = getTurnSteppedTurns(tmpl.gridId, originTile, tmpl.movementPoints);
            }
        }
        const FastCache::DynamicSnapshot * scrSnap = m_fast ? &m_fast->snap() : nullptr;
        const ScreenEvalCtx scrCtx{
            *this, m_input, m_fast.get(), scrSnap, tmpl, siteIdx, tmplIdx, spawnTurn, originTile,
            startActiveTurn, isResidual, horizon, incomingArmor, hasProtectedIndirect, domainFrontSlots,
            isNavalTmpl, perCombatUnitCap, queueRank, screenDenom, hasPrecomputedMoveTurns, siteTmplBase,
            threatMode, resFwdPtr, resTsPtr, resOriginEnterable, resMinR, resMaxR, resHasSpatialRange,
            resScanMaxR, coverage};
        if (m_fast)
        {
            surpluses.reserve(m_fast->liveGroundMobileEnemies.size());
            for (const std::size_t ei : m_fast->liveGroundMobileEnemies)
                evaluateScreenCandidateForEnemy(scrCtx, ei, surpluses);
        }
        else
        {
            for (std::size_t ei = 0; ei < enemyCount; ++ei)
            {
                const auto & enemy = m_input.enemies[ei];
                if (enemy.hp <= 0.0 || !enemy.canMoveAndFire || enemy.ignoresCollision ||
                    (ProdInternal::isAirUnitType(enemy.unitType, enemy.bypassesGroundScreen) && enemy.gridId < 0) ||
                    enemy.spawnDelayTurns > 0)
                {
                    continue;
                }
                evaluateScreenCandidateForEnemy(scrCtx, ei, surpluses);
            }
        }
        MilliFunds bestShieldSurplus = 0;
        if (!surpluses.empty())
        {
            std::ranges::sort(surpluses, std::greater<>{});
            if (static_cast<std::size_t>(friendlyScreenBodies) < surpluses.size())
                bestShieldSurplus = surpluses[static_cast<std::size_t>(friendlyScreenBodies)];
        }
        if (m_fast)
        {
            ScreenCacheKey key;
            key.siteIdx = screenView.siteIdx;
            key.tmplIdx = screenView.tmplIdx;
            key.spawnTurn = screenView.spawnTurn;
            key.originTile = screenView.originTile;
            key.startActiveTurn = screenView.startActiveTurn;
            key.isResidual = screenView.isResidual;
            key.hasIndirect = screenView.hasIndirect;
            key.hasDirectArmor = screenView.hasDirectArmor;
            key.domainFrontSlots = screenView.domainFrontSlots;
            key.perCombatUnitCap = screenView.perCombatUnitCap;
            if (m_fast->screenCache.size() >= PROD_SCREEN_CACHE_MAX_ENTRIES)
            {
                m_fast->screenCache.clear();
                m_fast->screenCovArena.clear();
            }
            key.neededScreens = screenView.neededScreens;
            key.friendlyScreenBodies = screenView.friendlyScreenBodies;
            key.covSpan = appendToArena(m_fast->screenCovArena, screenView.covBits);
            m_fast->screenCache.emplace(key, bestShieldSurplus);
        }
        return bestShieldSurplus;
    }

    MilliFunds UnifiedProductionModel::evaluateTransportGain(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                                                             std::vector<std::int32_t> & claims,
                                                             std::span<const double> coverage,
                                                             std::int32_t combatTransportSlots,
                                                             SmallClaimedCoverage * claimedOut,
                                                             std::int32_t boughtTotalCapperTransportSlots,
                                                             const DynamicBitMask & supportReservationMask,
                                                             DynamicBitMask * reservedPassengers, int * usedCapperSeats,
                                                             std::int32_t boughtCapperCount) const
    {
        if (claimedOut != nullptr)
            claimedOut->clear();
        if (reservedPassengers != nullptr)
            reservedPassengers->clear();
        if (usedCapperSeats != nullptr)
            *usedCapperSeats = 0;
        if (!m_fast || siteIdx < 0 || tmplIdx < 0 ||
            static_cast<std::size_t>(siteIdx) >= m_input.sites.size() ||
            static_cast<std::size_t>(tmplIdx) >= m_input.templates.size())
            return 0;
        const auto & snap = m_fast->snap();
        if (!snap.transportTablesReady)
            return 0;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        if (!tmpl.isTransporter || tmpl.loadingPlace <= 0 || tmpl.movementPoints <= 0)
            return 0;
        const std::size_t keyIdx =
            static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
        if (keyIdx >= snap.transportBySiteTmpl.size())
            return 0;
        const auto & tsd = snap.transportBySiteTmpl[keyIdx];
        const MilliFunds transportCost = templateCostFor(siteIdx, tmplIdx, spawnTurn);
        // A transport destroyed on intercept before Wave 1 unloads yields zero continuation value.
        if (transportCost > 0 && tsd.maxInterceptLoss >= transportCost)
            return 0;
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);
        if (spawnTurn >= H - 1)
            return 0;

        // Same-landmass counterfactual: prefer actual multi-capper live claims when populated over independent single-walker floors.
        bool hasPrecomputedLiveClaims = false;
        for (const auto & prop : m_input.properties)
        {
            if (!prop.blocked && prop.claimedTurn < H)
            {
                hasPrecomputedLiveClaims = true;
                break;
            }
        }
        std::vector<std::int32_t> walkFloor(claims.size(), H);
        for (std::size_t pi = 0; pi < claims.size() && pi < m_input.properties.size(); ++pi)
        {
            std::int32_t wf = claims[pi];
            if (!hasPrecomputedLiveClaims && pi < m_fast->liveCapperWalkFloor.size())
                wf = std::min(wf, m_fast->liveCapperWalkFloor[pi]);
            else if (wf >= H && pi < m_fast->liveCapperWalkFloor.size() && m_fast->liveCapperWalkFloor[pi] < H)
                wf = std::min(wf, std::max(H, m_fast->liveCapperWalkFloor[pi]));
            if (pi < m_fast->ownSiteCapperWalkFloorBase.size() &&
                m_fast->ownSiteCapperWalkFloorBase[pi] < UNIFIED_PROD_UNREACHABLE_TURNS)
            {
                wf = std::min(wf, spawnTurn + m_fast->ownSiteCapperWalkFloorBase[pi]);
            }
            walkFloor[pi] = wf;
        }
        const TransportFerryEvalCtx fCtx{*this, m_input, *m_fast, snap, tsd, siteIdx, spawnTurn, H, walkFloor};

        const auto isReserved = [&](std::size_t passenger) {
            return supportReservationMask.test(ferryPassengerReservation(m_input, passenger));
        };
        const auto inheritedCapperReservations = std::ranges::count_if(tsd.compatibleLiveCapperIndices, isReserved);
        const auto liveCapperCount = tsd.compatibleLiveCappers - static_cast<std::int32_t>(inheritedCapperReservations);
        // Include Wave-0/earlier bought cappers when scoring Wave-1+ transports so staged cappers unlock ferries.
        const auto priorBoughtCappers = (spawnTurn > 0 && tsd.hasOwnCapperFactory)
            ? std::max<std::int32_t>(0, boughtCapperCount) : 0;
        const auto compatibleCappers = tsd.compatibleLiveCappers > 0 || tsd.hasOwnCapperFactory
            ? (liveCapperCount + priorBoughtCappers) : m_input.friendlyCapperCount;
        const auto totalCapperTransportSlots =
            tsd.liveCompatibleTransportSlots + std::max<std::int32_t>(0, boughtTotalCapperTransportSlots);
        const auto availCappers = std::max<std::int32_t>(0, compatibleCappers - totalCapperTransportSlots);

        const auto boughtCombatSlots = std::max<std::int32_t>(0, combatTransportSlots - snap.totalWaitingLiveCombatTransportSlots);
        const auto coveredCombatSlots = tsd.liveCombatTransportSlots + boughtCombatSlots;
        const auto canReserve = [&](std::size_t passenger) {
            return passenger < m_input.friendlyPassengers.size() && !isReserved(passenger);
        };
        std::set<std::size_t> eligibleNamed;
        for (const auto & leg : tsd.liveCombatLegs)
            if (leg.livePassengerIdx >= 0 && canReserve(static_cast<std::size_t>(leg.livePassengerIdx)))
                eligibleNamed.insert(static_cast<std::size_t>(leg.livePassengerIdx));
        std::set<std::size_t> eligibleStranded;
        for (const auto & entry : tsd.combatUnlockEntries)
            if (canReserve(entry.passenger) && static_cast<std::int64_t>(spawnTurn) + entry.arrive < H)
                eligibleStranded.insert(entry.passenger);
        const auto namedQuota = std::max<std::int32_t>(0,
            static_cast<std::int32_t>(eligibleNamed.size()) - coveredCombatSlots);
        // A global free hull does not witness a trip for a stranded rider.
        const auto availLiveCombat = namedQuota + static_cast<std::int64_t>(eligibleStranded.size());

        MilliFunds totalGain = 0;
        bool hasCombatOrIslandUnlock = false;
        int capperSeats = 0;
        std::vector<std::int32_t> pendingClaims = claims;
        if (availLiveCombat == 0)
        {
            const std::int32_t tripPassengers = std::min<std::int32_t>(tmpl.loadingPlace, availCappers);
            totalGain = evaluateCapperFerry(
                fCtx, tripPassengers, coverage, pendingClaims, &hasCombatOrIslandUnlock, capperSeats);
        }
        else
        {
            const std::int32_t maxCapSlots = std::min<std::int32_t>(tmpl.loadingPlace, availCappers);
            MilliFunds bestTotal = 0;
            std::vector<std::int32_t> bestClaims = claims;
            SmallClaimedCoverage bestClaimed;
            DynamicBitMask bestPassengers;
            for (std::int32_t cSlots = 0; cSlots <= maxCapSlots; ++cSlots)
            {
                const std::int32_t combatSlots = tmpl.loadingPlace - cSlots;
                std::vector<double> simCov(m_input.enemies.size(), 0.0);
                for (std::size_t ei = 0; ei < simCov.size() && ei < coverage.size(); ++ei)
                    simCov[ei] = coverage[ei];
                std::vector<std::int32_t> simClaims = claims;
                SmallClaimedCoverage simClaimed;
                DynamicBitMask simPassengers;
                MilliFunds splitGain = 0;
                bool splitHasCombat = false;

                if (combatSlots > 0 && availLiveCombat > 0)
                {
                    const auto liveQuota = std::min<std::int64_t>(combatSlots, availLiveCombat);
                    int usedNamed = 0;
                    SmallClaimedCoverage candClaimed;
                    std::vector<std::pair<std::size_t, std::int32_t>> candDeltas;
                    SmallClaimedCoverage winClaimed;
                    std::vector<std::pair<std::size_t, std::int32_t>> winDeltas;
                    for (std::int32_t sIdx = 0; sIdx < liveQuota; ++sIdx)
                    {
                        auto chosenPassenger = m_input.friendlyPassengers.size();
                        MilliFunds bestLegGain = 0;
                        bool winOffLandmass = false;
                        bool usesNamedLeg = false;
                        winClaimed.clear();
                        winDeltas.clear();
                        for (std::size_t li = 0; li < tsd.liveCombatLegs.size(); ++li)
                        {
                            const auto & leg = tsd.liveCombatLegs[li];
                            if (leg.livePassengerIdx < 0)
                                continue;
                            const auto passenger = static_cast<std::size_t>(leg.livePassengerIdx);
                            if (usedNamed >= namedQuota || !eligibleNamed.contains(passenger) ||
                                simPassengers.test(ferryPassengerReservation(m_input, passenger)))
                                continue;
                            bool candOffLandmass = false;
                            const MilliFunds g = scoreTransportCombatLeg(
                                fCtx, tsd.liveCombatLegs[li], simCov, simClaims, candClaimed, candDeltas,
                                &candOffLandmass);
                            if (g > bestLegGain)
                            {
                                bestLegGain = g;
                                chosenPassenger = passenger;
                                winClaimed = candClaimed;
                                winDeltas = candDeltas;
                                winOffLandmass = candOffLandmass;
                                usesNamedLeg = true;
                            }
                        }
                        // A stranded-passenger unlock is an alternate
                        // witness for the same rider, not another seat.
                        for (const auto & entry : tsd.combatUnlockEntries)
                        {
                            if (!eligibleStranded.contains(entry.passenger) ||
                                simPassengers.test(ferryPassengerReservation(m_input, entry.passenger)))
                                continue;
                            const auto arrival = static_cast<std::int64_t>(spawnTurn) + entry.arrive;
                            if (arrival >= H)
                                continue;
                            const auto value = static_cast<MilliFunds>(static_cast<__int128>(entry.stake) * (H - arrival) / H);
                            if (value > bestLegGain)
                            {
                                bestLegGain = value;
                                chosenPassenger = entry.passenger;
                                winClaimed.clear();
                                winDeltas.clear();
                                winOffLandmass = true;
                                usesNamedLeg = false;
                            }
                        }
                        if (bestLegGain <= 0)
                            break;
                        simPassengers.set(ferryPassengerReservation(m_input, chosenPassenger));
                        usedNamed += usesNamedLeg;
                        splitGain += bestLegGain;
                        if (winOffLandmass)
                            splitHasCombat = true;
                        for (const auto & item : winClaimed.span())
                        {
                            simClaimed.push_back(item);
                            if (item.enemyIdx < simCov.size())
                                simCov[item.enemyIdx] += item.frac;
                        }
                        for (const auto & [pi, newT] : winDeltas)
                            simClaims[pi] = newT;
                    }
                }
                const auto divertedCappers = std::ranges::count_if(tsd.compatibleLiveCapperIndices, [&](auto passenger) {
                    return simPassengers.test(ferryPassengerReservation(m_input, passenger));
                });
                const auto capperQuota = std::min(cSlots, std::max(0, availCappers - static_cast<int>(divertedCappers)));
                bool splitUnlockedOffLandmass = false;
                int splitCapperSeats = 0;
                splitGain += evaluateCapperFerry(fCtx, capperQuota, simCov, simClaims,
                                               &splitUnlockedOffLandmass, splitCapperSeats);
                if (splitGain > bestTotal)
                {
                    bestTotal = splitGain;
                    bestClaims = std::move(simClaims);
                    bestClaimed = std::move(simClaimed);
                    bestPassengers = std::move(simPassengers);
                    capperSeats = splitCapperSeats;
                    hasCombatOrIslandUnlock = splitHasCombat || splitUnlockedOffLandmass;
                }
            }
            totalGain = bestTotal;
            pendingClaims = std::move(bestClaims);
            if (claimedOut != nullptr)
                *claimedOut = std::move(bestClaimed);
            if (reservedPassengers != nullptr)
                *reservedPassengers = std::move(bestPassengers);
        }

        if (totalGain > 0 && tsd.maxInterceptLoss > 0)
        {
            const double surviveFrac = transportCost > 0
                ? std::clamp(1.0 - static_cast<double>(tsd.maxInterceptLoss) / static_cast<double>(transportCost), 0.0, 1.0)
                : 1.0;
            totalGain = std::max<MilliFunds>(
                0, static_cast<MilliFunds>(std::llround(static_cast<double>(totalGain) * surviveFrac)) - tsd.maxInterceptLoss);
        }
        (void)hasCombatOrIslandUnlock;
        if (totalGain > 0)
        {
            claims = std::move(pendingClaims);
            if (usedCapperSeats != nullptr)
                *usedCapperSeats = capperSeats;
        }
        else
        {
            if (claimedOut != nullptr)
                claimedOut->clear();
            if (reservedPassengers != nullptr)
                reservedPassengers->clear();
        }
        return totalGain;
    }

    MilliFunds UnifiedProductionModel::evaluateResupplyGain(
        int siteIdx, int tmplIdx, std::int32_t spawnTurn,
        const DynamicBitMask & supportReservationMask,
        DynamicBitMask * newlyRescuedOut) const
    {
        if (newlyRescuedOut != nullptr)
            newlyRescuedOut->clear();
        if (m_input.fuelEndangeredUnits.empty() || siteIdx < 0 || tmplIdx < 0 ||
            static_cast<std::size_t>(siteIdx) >= m_input.sites.size() ||
            static_cast<std::size_t>(tmplIdx) >= m_input.templates.size())
        {
            return 0;
        }
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        const MilliFunds unitCost = templateCostFor(siteIdx, tmplIdx, spawnTurn);
        const std::int32_t effMp = templateMovePointsFor(tmplIdx, spawnTurn);
        if (!tmpl.canResupplyUnits || effMp <= 0 || tmpl.gridId < 0 || unitCost <= 0)
            return 0;
        const std::vector<std::int32_t> * curFwd = getSiteForward(tmpl.gridId, siteIdx);
        if (curFwd == nullptr)
            return 0;
        TilePoint curTile = m_input.sites[static_cast<std::size_t>(siteIdx)].tile;
        const std::size_t unitCount = m_input.fuelEndangeredUnits.size();
        const std::int32_t mp = std::max<std::int32_t>(1, effMp);
        const std::int32_t horizon = m_input.horizonTurns;
        std::int32_t curDay = spawnTurn;
        std::vector<std::uint8_t> rescuedLocal(unitCount, 0);
        for (std::size_t ui = 0; ui < unitCount; ++ui)
        {
            if (supportReservationMask.test(ui))
                rescuedLocal[ui] = 1;
        }
        DynamicBitMask addedMask;
        MilliFunds totalSaved = 0;
        for (;;)
        {
            MilliFunds bestCap = 0;
            std::int32_t bestSupplyDay = horizon;
            TilePoint bestAdj = INVALID_TILE;
            for (std::size_t ui = 0; ui < unitCount; ++ui)
            {
                if (rescuedLocal[ui] != 0)
                    continue;
                const auto & u = m_input.fuelEndangeredUnits[ui];
                if (u.liveCapital <= 0 || u.crashDay <= curDay || u.crashDay > horizon)
                    continue;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector step = entryStep(dir);
                    const int ax = u.tile.x + step.dx;
                    const int ay = u.tile.y + step.dy;
                    if (ax < 0 || ay < 0 || ax >= m_input.width || ay >= m_input.height)
                        continue;
                    const std::size_t cell =
                        static_cast<std::size_t>(ay) * static_cast<std::size_t>(m_input.width) +
                        static_cast<std::size_t>(ax);
                    if (cell >= curFwd->size() || (*curFwd)[cell] == std::numeric_limits<std::int32_t>::max())
                        continue;
                    const std::int32_t moveTurns = exactMoveTurns(tmpl.gridId, curTile, cell, mp, curFwd);
                    if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    const std::int32_t supplyDay = curDay + std::max<std::int32_t>(1, moveTurns);
                    if (supplyDay >= u.crashDay)
                        continue;
                    // Area ration refills all adjacent endangered units in one activation (B1).
                    const TilePoint candAdj{ax, ay};
                    MilliFunds clusterCap = 0;
                    for (std::size_t uj = 0; uj < unitCount; ++uj)
                    {
                        if (rescuedLocal[uj] != 0)
                            continue;
                        const auto & ujUnit = m_input.fuelEndangeredUnits[uj];
                        if (ujUnit.liveCapital <= 0 || ujUnit.crashDay <= supplyDay || ujUnit.crashDay > horizon)
                            continue;
                        if (manhattanDistance(ujUnit.tile, candAdj) == 1)
                            clusterCap += ujUnit.liveCapital;
                    }
                    if (clusterCap > bestCap ||
                        (clusterCap == bestCap &&
                         (supplyDay < bestSupplyDay ||
                          (supplyDay == bestSupplyDay &&
                           std::tie(candAdj.y, candAdj.x) < std::tie(bestAdj.y, bestAdj.x)))))
                    {
                        bestCap = clusterCap;
                        bestSupplyDay = supplyDay;
                        bestAdj = candAdj;
                    }
                }
            }
            if (bestAdj == INVALID_TILE || bestCap <= 0)
                break;
            const std::int32_t denomH = std::max<std::int32_t>(1, horizon);
            const std::int32_t remH = std::max<std::int32_t>(0, horizon - bestSupplyDay);
            for (std::size_t uj = 0; uj < unitCount; ++uj)
            {
                if (rescuedLocal[uj] != 0)
                    continue;
                const auto & ujUnit = m_input.fuelEndangeredUnits[uj];
                if (ujUnit.liveCapital <= 0 || ujUnit.crashDay <= bestSupplyDay || ujUnit.crashDay > horizon)
                    continue;
                if (manhattanDistance(ujUnit.tile, bestAdj) == 1)
                {
                    rescuedLocal[uj] = 1;
                    totalSaved += (ujUnit.liveCapital * static_cast<MilliFunds>(remH)) / denomH;
                    addedMask.set(uj);
                }
            }
            curDay = bestSupplyDay;
            curTile = bestAdj;
            curFwd = getTileForward(tmpl.gridId, bestAdj);
            if (curFwd == nullptr)
                break;
        }
        if (totalSaved <= 0)
            return 0;
        if (newlyRescuedOut != nullptr)
            *newlyRescuedOut = addedMask;
        return totalSaved;
    }

    UnifiedProductionModel::CandidateScore UnifiedProductionModel::scoreSiteTemplate(
        int siteIdx, int tmplIdx, std::int32_t spawnTurn,
        const ProductionSearchState & state,
        std::vector<std::int32_t> * commitClaimsOut, const ProductionFerryBoarding * requiredBoarding, std::optional<MilliFunds> enumeratedCaptureGain) const
    {
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        const MilliFunds unitCost = templateCostFor(siteIdx, tmplIdx, spawnTurn);
        CandidateScore out;
        out.templateIndex = tmplIdx;
        out.cost = unitCost;
        if (unitCost <= 0)
            return out;
        if (spawnTurn > 0 && isSiteOverrunAt(siteIdx, spawnTurn, state.coverage, state.frontBoughtCap))
            return out;
        const bool hasCombatPresence =
            state.directCapital > 0 || state.combatCount > 0 || m_input.totalFriendlyCombatCapital > 0;
        out.survivingCapital = unitCost;
        CapperComponentOut capComp = computeCapperScoreComponent(
            *this, siteIdx, tmplIdx, spawnTurn, state, hasCombatPresence, commitClaimsOut != nullptr,
            requiredBoarding, enumeratedCaptureGain);
        if ((requiredBoarding != nullptr && !capComp.ferryBoarding) ||
            (state.ferryWork != nullptr && state.ferryWork->exhausted))
            return out;
        out.capperGain = capComp.gain;
        out.usedCapperFerrySeat = capComp.usedFerrySeat;
        out.usedBoughtCapperTransport = capComp.usedBoughtTr;
        out.ferryBoarding = capComp.ferryBoarding;
        CombatEvalResult combatRes;
        std::vector<std::int32_t> combatUnlockClaims;
        bool hasCombatUnlockClaims = false;
        if (evaluateCombatGainCached(siteIdx, tmplIdx, spawnTurn, state, combatRes))
        {
            out.combatGain = combatRes.gain;
            out.arrivalTurns = combatRes.firstFireTurn;
            out.usedCombatTransport = combatRes.usedCombatTransport;
            out.usedBoughtCombatTransport = combatRes.usedBoughtCombatTransport;
            out.claimedCoverage = std::move(combatRes.claimedCoverage);
            if (out.combatGain > 0 && m_fast && !m_fast->snap().guardedFerryEnemyList.empty())
            {
                if (commitClaimsOut != nullptr)
                {
                    combatUnlockClaims.assign(state.claimedTurns.begin(), state.claimedTurns.end());
                    const MilliFunds unlockG = evaluateGuardedIslandUnlockGain(
                        siteIdx, tmplIdx, spawnTurn, out.arrivalTurns, out.claimedCoverage.span(),
                        state.coverage, state.claimedTurns, &combatUnlockClaims);
                    if (unlockG > 0)
                    {
                        out.combatGain += unlockG;
                        hasCombatUnlockClaims = true;
                    }
                }
                else
                {
                    out.combatGain += evaluateGuardedIslandUnlockGain(
                        siteIdx, tmplIdx, spawnTurn, out.arrivalTurns, out.claimedCoverage.span(),
                        state.coverage, state.claimedTurns, nullptr);
                }
            }
        }
        if (requiredBoarding == nullptr)
        {
            out.screenGain = evaluateScreenGain(
                siteIdx, tmplIdx, spawnTurn, state.directCapital, state.directVehicles,
                state.indirectCount, state.screens.additionalBodies + state.screens.assignedVehicles,
                state.coverage);
        }
        MilliFunds residualScreenGain = 0;
        MilliFunds residualCombatGain = 0;
        CombatEvalResult residualCombatRes;
        if (out.capperGain > 0 && capComp.lastTile != INVALID_TILE && capComp.lastDoneTurn < m_input.horizonTurns)
        {
            residualScreenGain = evaluateScreenGainFrom(
                siteIdx, tmplIdx, spawnTurn, capComp.lastTile, capComp.lastDoneTurn, true,
                state.directCapital, state.directVehicles, state.indirectCount,
                state.screens.additionalBodies + state.screens.assignedVehicles, state.coverage);
            if (tmpl.hasWeapons && tmpl.movementPoints > 0 &&
                evaluateCombatGainFromCached(
                    siteIdx, tmplIdx, spawnTurn, capComp.lastTile, capComp.lastDoneTurn, state, residualCombatRes))
            {
                residualCombatGain = std::max<MilliFunds>(0, residualCombatRes.gain);
            }
            const MilliFunds bestResidual = std::max(residualScreenGain, residualCombatGain);
            if (bestResidual > 0)
            {
                out.capperGain += bestResidual;
                if (residualCombatGain > residualScreenGain)
                    out.residualCombatGain = residualCombatGain;
                else
                    out.residualScreenGain = residualScreenGain;
            }
        }
        TransportComponentOut trComp;
        if (requiredBoarding == nullptr)
        {
            trComp = computeTransportScoreComponent(
                *this, siteIdx, tmplIdx, spawnTurn, state, commitClaimsOut != nullptr);
            out.transportGain = trComp.gain;
        }
        DynamicBitMask newlyRescuedMask;
        if (requiredBoarding == nullptr && tmpl.canResupplyUnits && !m_input.fuelEndangeredUnits.empty())
        {
            const DynamicBitMask emptyRescuedMask;
            const DynamicBitMask & rescuedMask = state.supportReservationMask ? *state.supportReservationMask : emptyRescuedMask;
            out.resupplyGain = evaluateResupplyGain(siteIdx, tmplIdx, spawnTurn, rescuedMask, &newlyRescuedMask);
        }
        // Conserve single-unit action economy: each unit performs one primary role (capture, combat, screen, transport, or resupply).
        const auto selectedRoleValue = [&] {
            return requiredBoarding != nullptr ? out.capperGain :
                std::max({out.capperGain, out.combatGain, out.screenGain, out.transportGain, out.resupplyGain});
        };
        out.utility = selectedRoleValue();

        const DynamicBitMask emptyAbsorbedMask;
        const DynamicBitMask & absorbedE0Mask = state.absorbedE0StrikerMask
            ? *state.absorbedE0StrikerMask : emptyAbsorbedMask;
        const CachedE0Outcome e0 = computeE0PadOutcome(siteIdx, tmplIdx, spawnTurn, state.coverage, absorbedE0Mask);
        if (e0.anyPadEvent)
        {
            MilliFunds oneTurnSiteHoldValue = 0;
            const auto & snap = m_fast ? m_fast->snap() : FastCache::DynamicSnapshot{};
            if (m_fast && static_cast<std::size_t>(siteIdx) < snap.siteOneTurnHoldValue.size())
            {
                oneTurnSiteHoldValue = snap.siteOneTurnHoldValue[static_cast<std::size_t>(siteIdx)];
            }
            else
            {
                const auto & site = m_input.sites[static_cast<std::size_t>(siteIdx)];
                std::int32_t ownSiteCount = 0;
                for (const auto & s : m_input.sites)
                    if (s.owner == OwnerSign::Ours) ++ownSiteCount;
                const MilliFunds incomeHold = ownSiteCount > 0 ? m_input.nextTurnIncome / ownSiteCount : 0;
                const MilliFunds strategicHold = m_input.horizonTurns > 1
                    ? std::max<MilliFunds>(
                          0, ownStrategicCaptureLoss(site.tile, 0, m_input.horizonTurns) -
                              ownStrategicCaptureLoss(site.tile, 1, m_input.horizonTurns))
                    : 0;
                oneTurnSiteHoldValue = std::max(incomeHold, strategicHold);
            }
            out.absorbedE0StrikerMask = e0.absorbedKillerMask;
            out.survivingCapital = unitCost - e0.ourSpawnLoss;
            if (e0.remHp <= 0.0 || out.survivingCapital <= 0)
            {
                out.survivingCapital = 0;
                out.screenGain = 0;
                out.transportGain = 0;
                out.resupplyGain = 0;
                const MilliFunds holdCredit =
                    (e0.anyCapperReaches && !e0.unspentCapperFree) ? oneTurnSiteHoldValue : 0;
                out.capperGain = 0;
                out.combatGain = 0;
                out.utility = std::max<MilliFunds>(
                    0, holdCredit + e0.enemyCounterLoss + e0.absorbedAltThreat - unitCost);
            }
            else
            {
                const double frac = e0.remHp / UNIFIED_PROD_FULL_HP;
                out.coveredReliefShare = frac;
                out.capperGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.capperGain) * frac));
                out.combatGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.combatGain) * frac));
                out.screenGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.screenGain) * frac));
                out.transportGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.transportGain) * frac));
                out.resupplyGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.resupplyGain) * frac));
                const MilliFunds bestRole = selectedRoleValue();
                const MilliFunds holdCredit =
                    (e0.anyCapperReaches || e0.anyE1CapperReaches) ? oneTurnSiteHoldValue : 0;
                const MilliFunds idleCost = (!tmpl.hasWeapons && !tmpl.canCapture && bestRole <= 0)
                    ? unitCost : e0.ourSpawnLoss;
                out.utility = std::max<MilliFunds>(
                    0, bestRole + holdCredit + e0.enemyCounterLoss + e0.absorbedAltThreat - idleCost);
            }
        }
        // Only the selected surviving role reserves the opportunities it was paid for.
        const MilliFunds roleValue = selectedRoleValue();
        if (roleValue > 0 && out.survivingCapital > 0)
        {
            if (out.capperGain == roleValue)
            {
                out.role = ProductionRole::Capture;
                const bool resCombatWins = out.residualCombatGain > 0;
                out.usedResidualCombat = resCombatWins;
                out.usedResidualScreen = !resCombatWins && (out.residualScreenGain > 0);
                if (resCombatWins)
                {
                    out.arrivalTurns = residualCombatRes.firstFireTurn;
                    out.claimedCoverage = std::move(residualCombatRes.claimedCoverage);
                }
                else
                {
                    out.claimedCoverage.clear();
                }
                if (commitClaimsOut != nullptr)
                {
                    if (capComp.deltasRef != nullptr)
                    {
                        if (commitClaimsOut->data() != state.claimedTurns.data())
                            commitClaimsOut->assign(state.claimedTurns.begin(), state.claimedTurns.end());
                        for (const auto & [pi, newTurn] : *capComp.deltasRef)
                        {
                            if (pi < commitClaimsOut->size())
                                (*commitClaimsOut)[pi] = newTurn;
                        }
                    }
                    else
                    {
                        *commitClaimsOut = std::move(capComp.localClaims);
                    }
                }
            }
            else if (out.transportGain == roleValue)
            {
                out.role = ProductionRole::Transport;
                out.usedCombatTransport = false;
                if (trComp.reservedPassengers)
                    out.supportReservationMask = *trComp.reservedPassengers;
                out.transportCapperSeats = trComp.usedCapperSeats;
                if (trComp.claimedRef != nullptr)
                    out.claimedCoverage = *trComp.claimedRef;
                else
                    out.claimedCoverage = std::move(trComp.localClaimed);
                if (commitClaimsOut != nullptr)
                {
                    if (trComp.deltasRef != nullptr)
                    {
                        if (commitClaimsOut->data() != state.claimedTurns.data())
                            commitClaimsOut->assign(state.claimedTurns.begin(), state.claimedTurns.end());
                        for (const auto & [pi, newTurn] : *trComp.deltasRef)
                        {
                            if (pi < commitClaimsOut->size())
                                (*commitClaimsOut)[pi] = newTurn;
                        }
                    }
                    else
                    {
                        *commitClaimsOut = std::move(trComp.localClaims);
                    }
                }
            }
            else if (out.combatGain == roleValue)
            {
                out.role = ProductionRole::Combat;
                if (commitClaimsOut != nullptr && hasCombatUnlockClaims)
                    *commitClaimsOut = std::move(combatUnlockClaims);
            }
            else if (out.resupplyGain == roleValue)
            {
                out.role = ProductionRole::Resupply;
                out.supportReservationMask = newlyRescuedMask;
                out.usedCombatTransport = false;
            }
            else
            {
                out.role = ProductionRole::Screen;
                out.usedCombatTransport = false;
            }
        }
        if (out.role != ProductionRole::Capture)
        {
            out.usedCapperFerrySeat = -1;
            out.usedBoughtCapperTransport = false;
            out.ferryBoarding.reset();
            out.residualScreenGain = 0;
            out.usedResidualScreen = false;
            out.residualCombatGain = 0;
            out.usedResidualCombat = false;
        }
        if (out.role != ProductionRole::Combat)
        {
            out.usedCombatTransport = false;
            out.usedBoughtCombatTransport = false;
        }
        if (out.role != ProductionRole::Resupply && out.role != ProductionRole::Transport)
            out.supportReservationMask.clear();
        return out;
    }

    std::vector<UnifiedProductionModel::CandidateScore> UnifiedProductionModel::paretoScoresForSite(
        int siteIdx, MilliFunds budget, std::int32_t spawnTurn, const ProductionSearchState & state) const
    {
        const auto & site = m_input.sites[static_cast<std::size_t>(siteIdx)];
        std::vector<CandidateScore> scored;
        scored.reserve(site.buildableTemplateIndices.size());
        for (const int ti : site.buildableTemplateIndices)
        {
            if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                continue;
            if (templateCostFor(siteIdx, ti, spawnTurn) > budget)
                continue;
            const auto sc = scoreSiteTemplate(siteIdx, ti, spawnTurn, state, nullptr);
            if (sc.utility > 0)
                scored.push_back(sc);
        }
        std::ranges::sort(scored, [](const CandidateScore & a, const CandidateScore & b) {
            if (a.utility != b.utility)
                return a.utility > b.utility;
            if (a.cost != b.cost)
                return a.cost < b.cost;
            return a.templateIndex < b.templateIndex;
        });
        return scored;
    }

    std::vector<int> UnifiedProductionModel::paretoTemplatesForSite(
        int siteIdx, MilliFunds budget, std::int32_t spawnTurn, const ProductionSearchState & state) const
    {
        const auto combined = paretoScoresForSite(siteIdx, budget, spawnTurn, state);
        std::vector<int> ids;
        ids.reserve(combined.size());
        for (const auto & sc : combined)
            ids.push_back(sc.templateIndex);
        return ids;
    }

    namespace
    {
        template <typename BeforeState, typename OutcomeT, typename FlagsT>
        void populateScalarDirtyFlagsCommon(
            const ProductionModelInput & input, std::int32_t totalFrontDirectSlots, bool hasFast,
            const BeforeState & before, const OutcomeT & after, FlagsT & d)
        {
            d.directCapChanged = (after.directCapital != before.directCapital);
            d.directVehChanged = (after.directVehicles != before.directVehicles);
            const bool hadCombat =
                before.directCapital > 0 || before.combatCount > 0 || input.totalFriendlyCombatCapital > 0;
            const bool hasCombat =
                after.directCapital > 0 || after.combatCount > 0 || input.totalFriendlyCombatCapital > 0;
            d.combatPresenceChanged = (hadCombat != hasCombat);
            d.screensChanged = (after.screens.additionalBodies != before.screens.additionalBodies ||
                                after.screens.assignedVehicles != before.screens.assignedVehicles);
            d.indirectChanged = (after.indirectCount != before.indirectCount);
            d.directChokeChanged = totalFrontDirectSlots > 0 &&
                (d.directVehChanged || d.directCapChanged || d.screensChanged || d.indirectChanged);
            if (d.directChokeChanged && hasFast)
            {
                const std::int32_t maxGroundBefore = before.directVehicles +
                    before.screens.additionalBodies + before.screens.assignedVehicles + before.indirectCount;
                const std::int32_t maxGroundAfter = after.directVehicles +
                    after.screens.additionalBodies + after.screens.assignedVehicles + after.indirectCount;
                if (maxGroundBefore <= totalFrontDirectSlots && maxGroundAfter <= totalFrontDirectSlots)
                    d.directChokeChanged = false;
            }
            d.aaChanged = (after.antiAirCapital != before.antiAirCapital);
            d.navalChanged = !(after.naval == before.naval);
            d.combatTransportSlotsChanged = (after.combatTransportSlots != before.combatTransportSlots ||
                                             after.boughtCombatTransportSlots != before.boughtCombatTransportSlots ||
                                             after.boughtCombatTrSiteMask != before.boughtCombatTrSiteMask);
            d.supportReservationsChanged = (after.supportReservationMask != before.supportReservationMask);
            d.capperTransportSlotsChanged = (after.boughtCapperTransportSlots != before.boughtCapperTransportSlots ||
                                             after.boughtTotalCapperTransportSlots != before.boughtTotalCapperTransportSlots ||
                                             after.capperCount != before.capperCount);
            d.capperFerrySeatsChanged = after.capperFerrySeatState != before.capperFerrySeatState ||
                after.ferryBoardings != before.ferryBoardings;
            d.absorbedE0Changed = (after.absorbedE0StrikerMask != before.absorbedE0StrikerMask);
            const std::size_t nComps = std::max(before.frontBoughtCap.size(), after.frontBoughtCap.size());
            for (std::size_t c = 0; c < nComps; ++c)
            {
                const MilliFunds bCap = c < before.frontBoughtCap.size() ? before.frontBoughtCap[c] : 0;
                const MilliFunds aCap = c < after.frontBoughtCap.size() ? after.frontBoughtCap[c] : 0;
                if (aCap != bCap)
                    d.frontCapChangedMask.set(c);
            }
        }
    } // namespace

    void UnifiedProductionModel::populateScalarDirtyFlags(
        const GreedyScalarSnapshot & before, const GreedyTurnOutcome & after, IncrementalDirtyFlags & d) const
    {
        populateScalarDirtyFlagsCommon(m_input, m_totalFrontDirectSlots, m_fast != nullptr, before, after, d);
    }

    void UnifiedProductionModel::populateScalarDirtyFlags(
        const GreedyTurnOutcome & before, const GreedyTurnOutcome & after, IncrementalDirtyFlags & d) const
    {
        populateScalarDirtyFlagsCommon(m_input, m_totalFrontDirectSlots, m_fast != nullptr, before, after, d);
    }

    bool UnifiedProductionModel::canStageCapperFerryBase(int siteIdx, int tmplIdx, const GreedyTurnOutcome & st,
                                                         const CandidateScore & sc, std::int32_t additionalCappers,
                                                         std::int32_t spawnTurn) const
    {
        if (!m_fast || !m_fast->anyTransportTemplate ||
            sc.survivingCapital <= 0 ||
            tmplIdx < 0 || tmplIdx >= static_cast<int>(m_input.templates.size()))
        {
            return false;
        }
        const auto & snap = m_fast->snap();
        if (!snap.transportTablesReady)
            return false;
        const auto & t = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        if (!t.isTransporter || t.loadingPlace <= 0)
            return false;
        const std::size_t stKey =
            static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
        if (stKey >= snap.transportBySiteTmpl.size())
            return false;
        const auto & tsd = snap.transportBySiteTmpl[stKey];
        const std::int32_t boughtCappers =
            std::max<std::int32_t>(0, st.capperCount - m_input.friendlyCapperCount);
        const MilliFunds trCost = templateCostFor(siteIdx, tmplIdx, spawnTurn);
        return tsd.boughtCapperSourceBit >= 0 && (boughtCappers > 0 || additionalCappers > 0) &&
            trCost > 0 && tsd.maxInterceptLoss < trCost;
    }

    UnifiedProductionModel::IncrementalDirtyFlags UnifiedProductionModel::computeDirtyFlags(
        const GreedyScalarSnapshot & before, const GreedyTurnOutcome & after, const CandidateScore & sc) const
    {
        IncrementalDirtyFlags d;
        if (sc.survivingCapital > 0)
        {
            if (sc.role == ProductionRole::Capture || sc.role == ProductionRole::Transport ||
                sc.usedCombatTransport ||
                (sc.role == ProductionRole::Combat && m_fast && !m_fast->snap().guardedFerryEnemyList.empty()))
            {
                d.claimsChanged = true;
            }
            if (sc.role == ProductionRole::Combat || sc.role == ProductionRole::Transport ||
                (sc.role == ProductionRole::Capture && sc.usedResidualCombat))
            {
                for (const auto & c : sc.effectiveClaimedCoverage())
                {
                    if (c.frac > 0.0 || c.acceleratesCoveredRelief() || c.stopTurn > 0)
                    {
                        d.covOrStopChangedMask.set(c.enemyIdx);
                        if (c.frac > 0.0 && c.enemyIdx < m_input.enemies.size() && c.enemyIdx < after.coverage.size() &&
                            after.coverage[c.enemyIdx] >= 1.0)
                        {
                            const auto & enemy = m_input.enemies[c.enemyIdx];
                            d.liveAirCoverageChanged |= !enemy.isProjected && enemy.hp > 0.0 &&
                                ProdInternal::isAirUnitType(enemy.unitType, enemy.bypassesGroundScreen);
                            if (m_fast && m_fast->neutralContestEnemyMask.test(c.enemyIdx))
                                d.neutralContestCoverageChanged = true;
                        }
                    }
                }
            }
        }
        populateScalarDirtyFlags(before, after, d);
        return d;
    }

    UnifiedProductionModel::IncrementalDirtyFlags UnifiedProductionModel::computeDirtyFlags(
        const GreedyTurnOutcome & before, const GreedyTurnOutcome & after, const CandidateScore & sc) const
    {
        return computeDirtyFlags(snapshotScalars(before), after, sc);
    }

    UnifiedProductionModel::IncrementalDirtyFlags UnifiedProductionModel::computeStateDiff(
        const GreedyTurnOutcome & before, const GreedyTurnOutcome & after) const
    {
        IncrementalDirtyFlags d;
        const std::size_t nEnemies = std::min(before.coverage.size(), after.coverage.size());
        for (std::size_t ei = 0; ei < nEnemies; ++ei)
        {
            const bool covDiff =
                std::bit_cast<std::uint64_t>(before.coverage[ei]) != std::bit_cast<std::uint64_t>(after.coverage[ei]);
            const bool stopDiff =
                ei < before.threatStopTurns.size() && ei < after.threatStopTurns.size() &&
                before.threatStopTurns[ei] != after.threatStopTurns[ei];
            if (covDiff || stopDiff)
                d.covOrStopChangedMask.set(ei);
            if (covDiff && ei < m_input.enemies.size() && (before.coverage[ei] < 1.0) != (after.coverage[ei] < 1.0))
            {
                const auto & enemy = m_input.enemies[ei];
                d.liveAirCoverageChanged |= !enemy.isProjected && enemy.hp > 0.0 &&
                    ProdInternal::isAirUnitType(enemy.unitType, enemy.bypassesGroundScreen);
                if (m_fast && m_fast->neutralContestEnemyMask.test(ei))
                    d.neutralContestCoverageChanged = true;
            }
        }
        auto oldBand = before.coveredRelief.begin();
        auto newBand = after.coveredRelief.begin();
        while (oldBand != before.coveredRelief.end() || newBand != after.coveredRelief.end())
        {
            if (newBand == after.coveredRelief.end() ||
                (oldBand != before.coveredRelief.end() && oldBand->enemyIdx < newBand->enemyIdx))
            {
                d.covOrStopChangedMask.set((oldBand++)->enemyIdx);
            }
            else if (oldBand == before.coveredRelief.end() || newBand->enemyIdx < oldBand->enemyIdx)
            {
                d.covOrStopChangedMask.set((newBand++)->enemyIdx);
            }
            else
            {
                if (*oldBand != *newBand)
                    d.covOrStopChangedMask.set(oldBand->enemyIdx);
                ++oldBand;
                ++newBand;
            }
        }
        d.claimsChanged = (before.claims != after.claims);
        populateScalarDirtyFlags(before, after, d);
        return d;
    }

    std::uint8_t UnifiedProductionModel::dirtyComponentMask(
        int siteIdx, int tmplIdx, std::int32_t spawnTurn, const IncrementalDirtyFlags & dirty,
        const DynamicBitMask & combatBoardMask) const
    {
        if (!m_fast)
            return CachedTemplateScore::VALID_ALL;
        const auto & snap = m_fast->snap();
        const std::size_t sIdx = static_cast<std::size_t>(siteIdx);
        const int sComp = (siteIdx >= 0 && sIdx < snap.siteFrontComp.size())
            ? snap.siteFrontComp[sIdx] : -1;
        const bool frontCapDirty = sComp >= 0 && dirty.frontCapChangedMask.test(static_cast<std::size_t>(sComp));
        if (spawnTurn > 0 && siteIdx >= 0 && sIdx < snap.siteOverrunTurn.size() &&
            snap.siteOverrunTurn[sIdx] <= spawnTurn &&
            (dirty.covOrStopChangedMask.any() || frontCapDirty))
        {
            return CachedTemplateScore::VALID_ALL;
        }
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        const std::size_t stKey =
            static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
        std::uint8_t dirtyMask = 0;
        if (tmpl.canCapture && tmpl.captureRate > 0 && tmpl.movementPoints > 0)
        {
            const bool hasAnyBoardTr = snap.totalWaitingLiveTransportSlots > 0 || m_fast->anyTransportTemplate;
            const bool guardCapDirty = hasAnyBoardTr &&
                !snap.guardedFerryEnemyList.empty() &&
                ((stKey < snap.waitingTransportBySiteCapTmpl.size() &&
                  !snap.waitingTransportBySiteCapTmpl[stKey].empty()) ||
                 (stKey < snap.boughtTransportBySiteCapTmpl.size() &&
                  !snap.boughtTransportBySiteCapTmpl[stKey].empty())) &&
                dirty.covOrStopChangedMask.intersects(snap.guardedFerryEnemyMask);
            const bool hqGuardCapDirty = !snap.hqGuardEnemyList.empty() &&
                dirty.covOrStopChangedMask.intersects(snap.hqGuardEnemyMask);
            const bool neutralContestCapDirty = dirty.neutralContestCoverageChanged;
            const bool doomCapDirty = !snap.capperDoomEnemyList.empty() &&
                dirty.covOrStopChangedMask.intersects(snap.capperDoomEnemyMask);
            if (dirty.claimsChanged || dirty.combatPresenceChanged ||
                dirty.capperTransportSlotsChanged ||
                (dirty.capperFerrySeatsChanged && hasAnyBoardTr) ||
                guardCapDirty || hqGuardCapDirty || neutralContestCapDirty || doomCapDirty)
            {
                dirtyMask |= CachedTemplateScore::VALID_CAP;
            }
        }
        if (tmpl.isTransporter && tmpl.loadingPlace > 0)
        {
            bool trCovDirty = false;
            if (stKey < snap.transportBySiteTmpl.size())
            {
                const auto & tsd = snap.transportBySiteTmpl[stKey];
                trCovDirty = tsd.combatCovMask.any() && dirty.covOrStopChangedMask.intersects(tsd.combatCovMask);
            }
            if (dirty.claimsChanged || dirty.combatTransportSlotsChanged ||
                dirty.capperTransportSlotsChanged || dirty.supportReservationsChanged || trCovDirty)
                dirtyMask |= CachedTemplateScore::VALID_TR;
        }
        if (tmpl.canResupplyUnits && !m_input.fuelEndangeredUnits.empty() && dirty.supportReservationsChanged)
            dirtyMask |= CachedTemplateScore::VALID_RESUP;
        if (!tmpl.ignoresCollision && tmpl.canMoveAndFire && tmpl.movementPoints > 0 &&
            static_cast<std::size_t>(tmplIdx) < m_fast->groundEnemyStrikersByTmpl.size() &&
            m_fast->groundEnemyStrikersByTmpl[static_cast<std::size_t>(tmplIdx)] > 0)
        {
            if (dirty.directCapChanged || dirty.directVehChanged || dirty.screensChanged || dirty.indirectChanged ||
                dirty.covOrStopChangedMask.intersects(m_fast->liveGroundMobileMask))
                dirtyMask |= CachedTemplateScore::VALID_SCR;
        }
        if (tmpl.hasWeapons && tmpl.movementPoints > 0)
        {
            const auto & sc = *m_fast->sc;
            const bool hasBoardLegs =
                (stKey < snap.waitingTransportCombatBySiteTmpl.size() &&
                 !snap.waitingTransportCombatBySiteTmpl[stKey].empty()) ||
                (stKey < snap.boughtTransportCombatBySiteTmpl.size() &&
                 !snap.boughtTransportCombatBySiteTmpl[stKey].empty());
            if (dirty.liveAirCoverageChanged || stKey >= sc.siteTmplCombatMeta.size() || sc.siteTmplPrecomputed[stKey] == 0 ||
                stKey >= snap.dynSiteTmplCombat.size() || !snap.dynSiteTmplCombat[stKey].ready ||
                (hasBoardLegs && (dirty.combatTransportSlotsChanged ||
                 (combatBoardMask.any() && (dirty.claimsChanged || dirty.covOrStopChangedMask.any())))))
            {
                dirtyMask |= CachedTemplateScore::VALID_CBT;
            }
            else
            {
                const auto & meta = sc.siteTmplCombatMeta[stKey];
                const auto & dyn = snap.dynSiteTmplCombat[stKey];
                const std::size_t turnBkt = static_cast<std::size_t>(
                    std::clamp<std::int32_t>(spawnTurn, 0, static_cast<std::int32_t>(PROD_WAVE_BUCKETS - 1)));
                const bool isNaval = ProdInternal::isNavalUnitType(tmpl.unitType);
                const bool isIndirect = !tmpl.canMoveAndFire && tmpl.maxRange > 1;
                const bool isGroundDirect = tmpl.canMoveAndFire && tmpl.minRange == 1 && !isNaval &&
                    ProdInternal::isGroundDomainUnit(tmpl.unitType, tmpl.bypassesGroundDefense);
                const bool aaHit = dirty.aaChanged && m_input.enemyAirCapital > 0 &&
                    !ProdInternal::isAirUnitType(tmpl.unitType, tmpl.bypassesGroundDefense) &&
                    (meta.hasAirAaFactoryCounter || (hasBoardLegs && combatBoardMask.any()));
                const bool antiSubHit = dirty.navalChanged && meta.hasSubAntiSubFactoryCounter &&
                    m_input.enemySubCapital > 0;
                const bool groundAntiFlakHit = dirty.directCapChanged && meta.hasGroundAntiFlakFactoryCounter &&
                    ProdInternal::isAirUnitType(tmpl.unitType, tmpl.bypassesGroundDefense);
                const bool antiStealthHit = dirty.navalChanged && meta.hasAntiStealthFactoryCounter &&
                    tmpl.isStealthCapable;
                const bool guardUnlockClaimsDirty = (dirty.claimsChanged && !snap.guardedFerryEnemyList.empty() &&
                    (isIndirect ? dyn.activeCovMaskUnion[turnBkt] : dyn.activeCovMask[turnBkt][0])
                        .intersects(snap.guardedFerryEnemyMask)) ||
                    (!snap.guardedFerryEnemyList.empty() && !snap.hqGuardEnemyList.empty() &&
                     dirty.covOrStopChangedMask.intersects(snap.hqGuardEnemyMask));
                const bool overmatchFrontHit = frontCapDirty &&
                    siteIdx >= 0 && sIdx < snap.siteHasOvermatchFront.size() &&
                    snap.siteHasOvermatchFront[sIdx] != 0;
                const bool zoneClaimsDirty = dirty.claimsChanged && isIndirect &&
                    stKey < snap.indirectZoneTargets.size() && !snap.indirectZoneTargets[stKey].empty();
                if (isIndirect)
                {
                    if (dirty.covOrStopChangedMask.intersects(dyn.activeCovMaskUnion[turnBkt]) ||
                        dirty.directCapChanged || dirty.directVehChanged ||
                        dirty.screensChanged || dirty.indirectChanged ||
                        (isNaval && dirty.navalChanged) || aaHit || antiSubHit || antiStealthHit ||
                        guardUnlockClaimsDirty || zoneClaimsDirty || overmatchFrontHit)
                    {
                        dirtyMask |= CachedTemplateScore::VALID_CBT;
                    }
                }
                else
                {
                    if (dirty.covOrStopChangedMask.intersects(dyn.activeCovMask[turnBkt][0]) ||
                        (isGroundDirect && dirty.directChokeChanged) ||
                        (isNaval && dirty.navalChanged) || aaHit || antiSubHit || groundAntiFlakHit ||
                        antiStealthHit || guardUnlockClaimsDirty || overmatchFrontHit)
                    {
                        dirtyMask |= CachedTemplateScore::VALID_CBT;
                    }
                }
            }
        }
        if (static_cast<std::size_t>(siteIdx) < m_fast->siteHasE0PadEvent.size() &&
            m_fast->siteHasE0PadEvent[static_cast<std::size_t>(siteIdx)] != 0)
        {
            const std::size_t si = static_cast<std::size_t>(siteIdx);
            if (spawnTurn == 0)
            {
                if (dirty.absorbedE0Changed)
                    dirtyMask |= CachedTemplateScore::VALID_E0;
            }
            else
            {
                if (dirty.covOrStopChangedMask.intersects(m_fast->sc->siteE0StrikerMask[si]) ||
                    (spawnTurn == 1 && dirty.covOrStopChangedMask.intersects(m_fast->sc->siteE1CapperMask[si])))
                {
                    dirtyMask |= CachedTemplateScore::VALID_E0;
                }
            }
        }
        return dirtyMask;
    }

    UnifiedProductionModel::CachedE0Outcome UnifiedProductionModel::computeE0PadOutcome(
        int siteIdx, int tmplIdx, std::int32_t spawnTurn, std::span<const double> coverage,
        const DynamicBitMask & absorbedE0StrikerMask) const
    {
        CachedE0Outcome res;
        const auto & site = m_input.sites[static_cast<std::size_t>(siteIdx)];
        const bool mayHavePadEvent = site.owner == OwnerSign::Ours &&
            (m_fast ? (static_cast<std::size_t>(siteIdx) < m_fast->siteHasE0PadEvent.size() &&
                       m_fast->siteHasE0PadEvent[static_cast<std::size_t>(siteIdx)] != 0)
                    : (!site.enemyCanStrikeInE0.empty() ||
                       (spawnTurn == 0 && !site.enemyCapperCanStepInE0.empty()) ||
                       (spawnTurn == 1 && !site.enemyCapperCanStepInE1.empty())));
        if (!mayHavePadEvent)
            return res;
        const bool profOn = m_fast && m_fast->prof.enabled;
        FastCache::ScopedTimer e0Timer(profOn, m_fast ? &m_fast->prof.e0Ns : nullptr);
        const DynamicBitMask emptyMask;
        const std::size_t stKey =
            static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
        if (spawnTurn == 0 && m_fast && stKey < m_fast->sc->siteTmplE0Spawn0Ready.size())
        {
            auto & sc = *m_fast->sc;
            const std::size_t sIdx = static_cast<std::size_t>(siteIdx);
            bool anyRelevantAbsorbed = absorbedE0StrikerMask.intersects(sc.siteE0StrikerMask[sIdx]);
            if (!anyRelevantAbsorbed && absorbedE0StrikerMask.any())
            {
                for (const std::size_t ei : m_fast->siteE0Cappers[sIdx])
                {
                    if (absorbedE0StrikerMask.test(ei))
                    {
                        anyRelevantAbsorbed = true;
                        break;
                    }
                }
            }
            if (anyRelevantAbsorbed)
            {
                auto & strikers = m_fast->scratchE0Strikers;
                strikers.assign(m_fast->siteE0Strikers[sIdx].begin(), m_fast->siteE0Strikers[sIdx].end());
                return simulateE0Outcome(
                    *this, siteIdx, tmplIdx, spawnTurn, strikers, &m_fast->siteE0Cappers[sIdx], nullptr,
                    coverage, absorbedE0StrikerMask);
            }
            const FastCache::E0Spawn0Result * cachedPtr = nullptr;
            if (sc.siteTmplE0Spawn0Ready[stKey] != 0)
            {
                cachedPtr = &sc.siteTmplE0Spawn0[stKey];
            }
            else if (m_fast->isParallelWorker || sc.frozen)
            {
                if (const auto wit = m_fast->workerSiteTmplE0Spawn0.find(stKey);
                    wit != m_fast->workerSiteTmplE0Spawn0.end())
                {
                    cachedPtr = &wit->second;
                }
            }
            if (cachedPtr == nullptr)
            {
                auto & strikers = m_fast->scratchE0Strikers;
                strikers.assign(m_fast->siteE0Strikers[sIdx].begin(), m_fast->siteE0Strikers[sIdx].end());
                const CachedE0Outcome computed = simulateE0Outcome(
                    *this, siteIdx, tmplIdx, spawnTurn, strikers, &m_fast->siteE0Cappers[sIdx], nullptr,
                    coverage, emptyMask);
                FastCache::E0Spawn0Result cached;
                cached.remHp = computed.remHp;
                cached.ourSpawnLoss = computed.ourSpawnLoss;
                cached.enemyCounterLoss = computed.enemyCounterLoss;
                cached.absorbedAltThreat = computed.absorbedAltThreat;
                cached.absorbedKillerMask = computed.absorbedKillerMask;
                cached.anyPadEvent = computed.anyPadEvent;
                cached.anyCapperReaches = computed.anyCapperReaches;
                cached.unspentCapperFree = computed.unspentCapperFree;
                cached.anyE1CapperReaches = computed.anyE1CapperReaches;
                if (m_fast->isParallelWorker || sc.frozen)
                {
                    cachedPtr = &m_fast->workerSiteTmplE0Spawn0.emplace(stKey, cached).first->second;
                }
                else
                {
                    sc.siteTmplE0Spawn0[stKey] = cached;
                    sc.siteTmplE0Spawn0Ready[stKey] = 1;
                    cachedPtr = &sc.siteTmplE0Spawn0[stKey];
                }
            }
            const auto & cached = *cachedPtr;
            res.remHp = cached.remHp;
            res.ourSpawnLoss = cached.ourSpawnLoss;
            res.enemyCounterLoss = cached.enemyCounterLoss;
            res.absorbedAltThreat = cached.absorbedAltThreat;
            res.absorbedKillerMask = cached.absorbedKillerMask;
            res.anyPadEvent = cached.anyPadEvent;
            res.anyCapperReaches = cached.anyCapperReaches;
            res.unspentCapperFree = cached.unspentCapperFree;
            res.anyE1CapperReaches = cached.anyE1CapperReaches;
            return res;
        }
        if (spawnTurn > 0 && m_fast)
        {
            const std::size_t sIdx = static_cast<std::size_t>(siteIdx);
            auto & strikers = m_fast->scratchE0Strikers;
            strikers.clear();
            for (const std::size_t ei : m_fast->siteE0Strikers[sIdx])
            {
                if (e0StrikerEffectiveHp(m_input, spawnTurn, coverage, ei) > 0.0)
                    strikers.push_back(ei);
            }
            const std::vector<std::size_t> * e1Caps =
                spawnTurn == 1 ? &m_fast->siteE1Cappers[sIdx] : nullptr;
            return simulateE0Outcome(
                *this, siteIdx, tmplIdx, spawnTurn, strikers, nullptr, e1Caps, coverage, emptyMask);
        }
        std::vector<std::size_t> strikers;
        for (std::size_t ei = 0; ei < site.enemyCanStrikeInE0.size() && ei < m_input.enemies.size(); ++ei)
        {
            if (site.enemyCanStrikeInE0[ei] != 0 &&
                e0StrikerEffectiveHp(m_input, spawnTurn, coverage, ei) > 0.0)
            {
                strikers.push_back(ei);
            }
        }
        std::vector<std::size_t> e0Caps;
        if (spawnTurn == 0)
        {
            for (std::size_t ei = 0; ei < site.enemyCapperCanStepInE0.size() && ei < m_input.enemies.size(); ++ei)
            {
                if (site.enemyCapperCanStepInE0[ei] != 0)
                    e0Caps.push_back(ei);
            }
        }
        std::vector<std::size_t> e1Caps;
        if (spawnTurn == 1)
        {
            for (std::size_t ei = 0; ei < site.enemyCapperCanStepInE1.size() && ei < m_input.enemies.size(); ++ei)
            {
                if (site.enemyCapperCanStepInE1[ei] != 0)
                    e1Caps.push_back(ei);
            }
        }
        const std::vector<std::size_t> * e0Ptr = spawnTurn == 0 ? &e0Caps : nullptr;
        const std::vector<std::size_t> * e1Ptr = spawnTurn == 1 ? &e1Caps : nullptr;
        return simulateE0Outcome(
            *this, siteIdx, tmplIdx, spawnTurn, strikers,
            e0Ptr, e1Ptr,
            coverage, spawnTurn == 0 ? absorbedE0StrikerMask : emptyMask);
    }

    void UnifiedProductionModel::finalizeCachedTemplateScore(
        int siteIdx, int tmplIdx, std::int32_t spawnTurn, CachedTemplateScore & slot) const
    {
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        const MilliFunds unitCost = templateCostFor(siteIdx, tmplIdx, spawnTurn);
        CandidateScore & out = slot.finalized;
        out.templateIndex = tmplIdx;
        out.role = ProductionRole::None;
        out.cost = unitCost;
        out.survivingCapital = unitCost;
        const MilliFunds rawResScreen = std::max<MilliFunds>(0, slot.rawResidualScreen);
        const MilliFunds rawResCombat = std::max<MilliFunds>(0, slot.rawResidualCombat);
        out.capperGain = slot.rawCapper + std::max(rawResScreen, rawResCombat);
        out.combatGain = slot.rawCombat;
        out.screenGain = slot.rawScreen;
        out.transportGain = slot.rawTransport;
        out.resupplyGain = slot.rawResupply;
        out.arrivalTurns = slot.combatArrival;
        out.usedCombatTransport = false;
        out.usedBoughtCombatTransport = false;
        out.usedCapperFerrySeat = -1;
        out.usedBoughtCapperTransport = false;
        out.residualScreenGain = 0;
        out.usedResidualScreen = false;
        out.residualCombatGain = 0;
        out.usedResidualCombat = false;
        out.supportReservationMask.clear();
        out.absorbedE0StrikerMask.clear();
        out.utility = std::max({out.capperGain, out.combatGain, out.screenGain, out.transportGain, out.resupplyGain});
        if (slot.e0.anyPadEvent)
        {
            const auto & snap = m_fast->snap();
            const MilliFunds oneTurnSiteHoldValue =
                (m_fast && static_cast<std::size_t>(siteIdx) < snap.siteOneTurnHoldValue.size())
                ? snap.siteOneTurnHoldValue[static_cast<std::size_t>(siteIdx)]
                : 0;
            out.absorbedE0StrikerMask = slot.e0.absorbedKillerMask;
            out.survivingCapital = unitCost - slot.e0.ourSpawnLoss;
            if (slot.e0.remHp <= 0.0 || out.survivingCapital <= 0)
            {
                out.survivingCapital = 0;
                out.screenGain = 0;
                out.transportGain = 0;
                out.resupplyGain = 0;
                const MilliFunds holdCredit =
                    (slot.e0.anyCapperReaches && !slot.e0.unspentCapperFree) ? oneTurnSiteHoldValue : 0;
                out.capperGain = 0;
                out.combatGain = 0;
                out.utility = std::max<MilliFunds>(
                    0, holdCredit + slot.e0.enemyCounterLoss + slot.e0.absorbedAltThreat - unitCost);
            }
            else
            {
                const double frac = slot.e0.remHp / UNIFIED_PROD_FULL_HP;
                out.coveredReliefShare = frac;
                out.capperGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.capperGain) * frac));
                out.combatGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.combatGain) * frac));
                out.screenGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.screenGain) * frac));
                out.transportGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.transportGain) * frac));
                out.resupplyGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.resupplyGain) * frac));
                const MilliFunds bestRole = std::max({out.capperGain, out.combatGain, out.screenGain, out.transportGain, out.resupplyGain});
                const MilliFunds holdCredit =
                    (slot.e0.anyCapperReaches || slot.e0.anyE1CapperReaches) ? oneTurnSiteHoldValue : 0;
                const MilliFunds idleCost = (!tmpl.hasWeapons && !tmpl.canCapture && bestRole <= 0)
                    ? unitCost : slot.e0.ourSpawnLoss;
                out.utility = std::max<MilliFunds>(
                    0, bestRole + holdCredit + slot.e0.enemyCounterLoss + slot.e0.absorbedAltThreat - idleCost);
            }
        }
        const MilliFunds roleValue = std::max({out.capperGain, out.combatGain, out.screenGain, out.transportGain, out.resupplyGain});
        if (roleValue > 0 && out.survivingCapital > 0)
        {
            if (out.capperGain == roleValue)
                out.role = ProductionRole::Capture;
            else if (out.transportGain == roleValue)
            {
                out.role = ProductionRole::Transport;
                out.supportReservationMask = slot.transportPassengerMask;
                out.transportCapperSeats = slot.transportCapperSeats;
            }
            else if (out.combatGain == roleValue)
                out.role = ProductionRole::Combat;
            else if (out.resupplyGain == roleValue)
            {
                out.role = ProductionRole::Resupply;
                out.supportReservationMask = slot.resupplyMask;
            }
            else
                out.role = ProductionRole::Screen;
        }
        out.usedCombatTransport = (out.role == ProductionRole::Combat) && slot.combatUsedTransport;
        out.usedBoughtCombatTransport = (out.role == ProductionRole::Combat) && slot.combatUsedBoughtTransport;
        out.usedCapperFerrySeat = (out.role == ProductionRole::Capture) ? slot.capperUsedFerrySeat : -1;
        out.usedBoughtCapperTransport = (out.role == ProductionRole::Capture) && slot.capperUsedBoughtTransport;
        out.ferryBoarding = out.role == ProductionRole::Capture ? slot.capperFerryBoarding : std::nullopt;
        const bool resCombatWins = (out.role == ProductionRole::Capture) && (rawResCombat > rawResScreen) && (rawResCombat > 0);
        out.residualCombatGain = resCombatWins ? rawResCombat : 0;
        out.usedResidualCombat = resCombatWins;
        out.residualScreenGain = (out.role == ProductionRole::Capture && !resCombatWins) ? rawResScreen : 0;
        out.usedResidualScreen = (out.role == ProductionRole::Capture && !resCombatWins) && (rawResScreen > 0);
        if (resCombatWins)
            out.arrivalTurns = slot.residualCombatArrival;
        if (!m_fast || !m_fast->skipClaimedCopy)
        {
            if (out.role == ProductionRole::Transport)
                out.claimedCoverage = slot.transportClaimed;
            else if (out.role == ProductionRole::Capture)
                out.claimedCoverage = resCombatWins ? slot.residualCombatClaimed : SmallClaimedCoverage{};
            else
                out.claimedCoverage = slot.combatClaimed;
        }
    }

    UnifiedProductionModel::CandidateScore UnifiedProductionModel::scoreSiteTemplateIncremental(
        int siteIdx, int tmplIdx, std::int32_t spawnTurn,
        const GreedyTurnOutcome & state, CachedTemplateScore & slot, const ProductionFerryWork * ferryWork) const
    {
        if (slot.validMask == CachedTemplateScore::VALID_ALL)
            return slot.finalized;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        const MilliFunds unitCost = templateCostFor(siteIdx, tmplIdx, spawnTurn);
        if (unitCost <= 0 || !m_fast)
        {
            const auto score = quotePurchaseReadOnly(siteIdx, tmplIdx, spawnTurn, state, ferryWork);
            if (ferryWork != nullptr && ferryWork->exhausted)
                return score;
            slot.finalized = score;
            slot.validMask = CachedTemplateScore::VALID_ALL;
            return slot.finalized;
        }
        const auto & snap = m_fast->snap();
        const MilliFunds fbCap = frontBoughtCapAt(snap.siteFrontComp, siteIdx, state.frontBoughtCap);
        if (spawnTurn > 0 && isSiteOverrunAt(siteIdx, spawnTurn, state.coverage, fbCap))
        {
            slot.finalized = CandidateScore{};
            slot.finalized.templateIndex = tmplIdx;
            slot.finalized.cost = unitCost;
            slot.validMask = CachedTemplateScore::VALID_ALL;
            return slot.finalized;
        }
        const ProductionSearchState evalState = searchStateFromOutcome(state, siteIdx, ferryWork);
        const bool capWasDirty = (slot.validMask & CachedTemplateScore::VALID_CAP) == 0;
        const bool cbtWasDirty = (slot.validMask & CachedTemplateScore::VALID_CBT) == 0;
        const bool scrWasDirty = (slot.validMask & CachedTemplateScore::VALID_SCR) == 0;
        if (capWasDirty)
        {
            const bool hasCombatPresence =
                state.directCapital > 0 || state.combatCount > 0 || m_input.totalFriendlyCombatCapital > 0;
            const CapperComponentOut capComp = computeCapperScoreComponent(
                *this, siteIdx, tmplIdx, spawnTurn, evalState, hasCombatPresence, false);
            if (ferryWork != nullptr && ferryWork->exhausted)
                return {};
            slot.rawCapper = capComp.gain;
            slot.capperUsedFerrySeat = capComp.usedFerrySeat;
            slot.capperUsedBoughtTransport = capComp.usedBoughtTr;
            slot.capperFerryBoarding = capComp.ferryBoarding;
            slot.capperLastTile = capComp.lastTile;
            slot.capperLastDoneTurn = capComp.lastDoneTurn;
        }
        if ((slot.validMask & CachedTemplateScore::VALID_CBT) == 0)
        {
            slot.rawCombat = 0;
            slot.combatArrival = UNIFIED_PROD_UNREACHABLE_TURNS;
            slot.combatUsedTransport = false;
            slot.combatUsedBoughtTransport = false;
            if (!m_fast->skipClaimedCopy)
                slot.combatClaimed.clear();
            CombatEvalResult combatRes;
            if (evaluateCombatGainCached(siteIdx, tmplIdx, spawnTurn, evalState, combatRes))
            {
                slot.rawCombat = combatRes.gain;
                slot.combatArrival = combatRes.firstFireTurn;
                slot.combatUsedTransport = combatRes.usedCombatTransport;
                slot.combatUsedBoughtTransport = combatRes.usedBoughtCombatTransport;
                if (slot.rawCombat > 0 && !snap.guardedFerryEnemyList.empty())
                {
                    slot.rawCombat += evaluateGuardedIslandUnlockGain(
                        siteIdx, tmplIdx, spawnTurn, slot.combatArrival, combatRes.claimedCoverage.span(),
                        state.coverage, state.claims, nullptr);
                }
                if (!m_fast->skipClaimedCopy)
                    slot.combatClaimed = std::move(combatRes.claimedCoverage);
            }
        }
        if (scrWasDirty)
        {
            slot.rawScreen = evaluateScreenGain(
                siteIdx, tmplIdx, spawnTurn, state.directCapital, state.directVehicles,
                state.indirectCount, state.screens.additionalBodies + state.screens.assignedVehicles,
                state.coverage);
        }
        if (capWasDirty || scrWasDirty)
        {
            slot.rawResidualScreen =
                (slot.rawCapper > 0 && slot.capperLastTile != INVALID_TILE &&
                 slot.capperLastDoneTurn < m_input.horizonTurns)
                ? evaluateScreenGainFrom(
                      siteIdx, tmplIdx, spawnTurn, slot.capperLastTile, slot.capperLastDoneTurn, true,
                      state.directCapital, state.directVehicles, state.indirectCount,
                      state.screens.additionalBodies + state.screens.assignedVehicles, state.coverage)
                : 0;
        }
        if (capWasDirty || cbtWasDirty)
        {
            slot.rawResidualCombat = 0;
            slot.residualCombatArrival = UNIFIED_PROD_UNREACHABLE_TURNS;
            if (!m_fast->skipClaimedCopy)
                slot.residualCombatClaimed.clear();
            if (slot.rawCapper > 0 && slot.capperLastTile != INVALID_TILE &&
                slot.capperLastDoneTurn < m_input.horizonTurns &&
                tmpl.hasWeapons && tmpl.movementPoints > 0)
            {
                CombatEvalResult resCbt;
                if (evaluateCombatGainFromCached(
                        siteIdx, tmplIdx, spawnTurn, slot.capperLastTile, slot.capperLastDoneTurn, evalState, resCbt))
                {
                    slot.rawResidualCombat = std::max<MilliFunds>(0, resCbt.gain);
                    slot.residualCombatArrival = resCbt.firstFireTurn;
                    if (!m_fast->skipClaimedCopy)
                        slot.residualCombatClaimed = std::move(resCbt.claimedCoverage);
                }
            }
        }
        if ((slot.validMask & CachedTemplateScore::VALID_TR) == 0)
        {
            slot.rawTransport = 0;
            if (!m_fast->skipClaimedCopy)
                slot.transportClaimed.clear();
            TransportComponentOut trComp = computeTransportScoreComponent(
                *this, siteIdx, tmplIdx, spawnTurn, evalState, false);
            slot.rawTransport = trComp.gain;
            slot.transportPassengerMask = trComp.reservedPassengers ? *trComp.reservedPassengers : DynamicBitMask{};
            slot.transportCapperSeats = trComp.usedCapperSeats;
            if (!m_fast->skipClaimedCopy && trComp.claimedRef != nullptr)
                slot.transportClaimed = *trComp.claimedRef;
        }
        if ((slot.validMask & CachedTemplateScore::VALID_RESUP) == 0)
        {
            slot.rawResupply = 0;
            slot.resupplyMask.clear();
            if (tmpl.canResupplyUnits && !m_input.fuelEndangeredUnits.empty())
            {
                slot.rawResupply = evaluateResupplyGain(
                    siteIdx, tmplIdx, spawnTurn, state.supportReservationMask, &slot.resupplyMask);
            }
        }
        if ((slot.validMask & CachedTemplateScore::VALID_E0) == 0)
            slot.e0 = computeE0PadOutcome(siteIdx, tmplIdx, spawnTurn, state.coverage, state.absorbedE0StrikerMask);
        slot.validMask = CachedTemplateScore::VALID_ALL;
        finalizeCachedTemplateScore(siteIdx, tmplIdx, spawnTurn, slot);
        return slot.finalized;
    }

} // namespace Coordinator
