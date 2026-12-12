#include "ai/coordinator/unifiedproduction_internal.h"

#include <numeric>

namespace Coordinator
{
    void canonicalizeCoveredReliefDates(std::vector<CoveredReliefBand> & bands, double covered)
    {
        if (bands.empty())
            return;
        // The simulation tracks HP mass without persistent body-part identity.
        // One bucket per physical stop date is enough for latest-stop booking.
        std::ranges::sort(bands, [](const auto & a, const auto & b) {
            return a.stopTurn != b.stopTurn ? a.stopTurn > b.stopTurn : a.begin < b.begin;
        });
        const auto enemy = bands.front().enemyIdx;
        std::size_t write = 0;
        long double coveredMass = 0.0L;
        double begin = 0.0;
        for (std::size_t i = 0; i < bands.size();)
        {
            const auto stop = bands[i].stopTurn;
            do
            {
                coveredMass += static_cast<long double>(bands[i].end) - bands[i].begin;
                ++i;
            } while (i < bands.size() && bands[i].stopTurn == stop);
            const auto end = i == bands.size() ? covered : std::clamp(static_cast<double>(coveredMass), begin, covered);
            if (end > begin)
                bands[write++] = {enemy, begin, end, stop};
            begin = end;
        }
        bands.resize(write);
    }

    void appendCoveredReliefKey(std::vector<std::int32_t> & words, std::span<const CoveredReliefBand> bands,
                                const DynamicBitMask * observed, std::int32_t earliestFire)
    {
        if (bands.empty())
            return;
        // Ordinary clock prefixes use the native turn/date fields. A negative
        // separator and fixed-width records preserve their exact boundary.
        const auto start = words.size();
        words.push_back(std::numeric_limits<std::int32_t>::min());
        for (const auto & band : bands)
        {
            if (band.stopTurn <= earliestFire || (observed && !observed->test(band.enemyIdx)))
                continue;
            const auto enemy = std::bit_cast<std::array<std::int32_t, 2>>(static_cast<std::uint64_t>(band.enemyIdx));
            const auto begin = std::bit_cast<std::array<std::int32_t, 2>>(band.begin);
            const auto end = std::bit_cast<std::array<std::int32_t, 2>>(band.end);
            words.insert(words.end(), {enemy[0], enemy[1], begin[0], begin[1], end[0], end[1], band.stopTurn});
        }
        if (words.size() == start + 1)
            words.pop_back();
    }

    void appendBoughtDeterrentsKey(std::vector<std::int32_t> & words,
                                   std::span<const BoughtDeterrentUnit> units)
    {
        if (units.empty())
            return;
        constexpr std::int32_t BOUGHT_DETER_SENTINEL = std::numeric_limits<std::int32_t>::min() + 1;
        words.push_back(BOUGHT_DETER_SENTINEL);
        for (const auto & u : units)
        {
            const auto cap = std::bit_cast<std::array<std::int32_t, 2>>(static_cast<std::int64_t>(u.survivingCapital));
            words.insert(words.end(), {u.siteIdx, u.tmplIdx, u.spawnTurn, cap[0], cap[1]});
        }
    }

    bool templateCanDeterAnyEnemySite(const ProductionModelInput & input, int tmplIdx) noexcept
    {
        if (tmplIdx < 0 || static_cast<std::size_t>(tmplIdx) >= input.templates.size())
            return false;
        const auto & ft = input.templates[static_cast<std::size_t>(tmplIdx)];
        if (!ft.hasWeapons || ft.cost <= 0 || ft.baseDamageVsTemplate.empty())
            return false;
        const auto templateCanHit = [&](const ProductionUnitTemplate & atk, int defIdx,
                                        const ProductionUnitTemplate & def) noexcept -> bool {
            if (!atk.hasWeapons || defIdx < 0 || static_cast<std::size_t>(defIdx) >= atk.baseDamageVsTemplate.size())
                return false;
            if (atk.baseDamageVsTemplate[static_cast<std::size_t>(defIdx)] <= 0.0)
                return false;
            if (def.isStealthCapable)
            {
                return static_cast<std::size_t>(defIdx) < atk.canAttackStealthedTemplate.size()
                    ? (atk.canAttackStealthedTemplate[static_cast<std::size_t>(defIdx)] != 0)
                    : atk.canMoveAndFire;
            }
            return true;
        };
        const auto enemyCounterHasHelplessOwnTarget = [&](int cti, const ProductionUnitTemplate & ct) noexcept -> bool {
            for (const auto & oSite : input.sites)
            {
                if (oSite.owner != OwnerSign::Ours)
                    continue;
                for (const int oti : oSite.buildableTemplateIndices)
                {
                    if (oti < 0 || static_cast<std::size_t>(oti) >= input.templates.size())
                        continue;
                    const auto & ot = input.templates[static_cast<std::size_t>(oti)];
                    if (!ot.hasWeapons || ot.cost <= 0)
                        continue;
                    if (templateCanHit(ct, oti, ot) && !templateCanHit(ot, cti, ct))
                        return true;
                }
            }
            return false;
        };
        for (const auto & eSite : input.sites)
        {
            if (eSite.owner != OwnerSign::Enemy)
                continue;
            for (const int cti : eSite.buildableTemplateIndices)
            {
                if (cti < 0 || static_cast<std::size_t>(cti) >= input.templates.size())
                    continue;
                const auto & ct = input.templates[static_cast<std::size_t>(cti)];
                if (!ct.hasWeapons || ct.cost <= 0 || !templateCanHit(ft, cti, ct))
                    continue;
                if (!enemyCounterHasHelplessOwnTarget(cti, ct))
                    continue;
                const double fDmg = ft.baseDamageVsTemplate[static_cast<std::size_t>(cti)];
                const double dealtHp = std::min(UNIFIED_PROD_FULL_HP, fDmg / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                const double ctAfterHp = std::max(0.0, UNIFIED_PROD_FULL_HP - dealtHp);
                const double ctLoss = (static_cast<double>(ct.cost) * dealtHp) / UNIFIED_PROD_FULL_HP;
                double fLoss = 0.0;
                if (ctAfterHp > 0.0 && templateCanHit(ct, tmplIdx, ft) &&
                    ProdInternal::canDefenderCounter(
                        std::max<std::int32_t>(1, ft.minRange), ct.minRange, ct.maxRange, ct.canCounterOnRangeAttacks))
                {
                    const double ctRet = std::max(0.0, ct.baseDamageVsTemplate[static_cast<std::size_t>(tmplIdx)]);
                    const double retHp = std::min(
                        UNIFIED_PROD_FULL_HP,
                        (ctRet * (ctAfterHp / UNIFIED_PROD_FULL_HP)) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                    fLoss = (static_cast<double>(ft.cost) * retHp) / UNIFIED_PROD_FULL_HP;
                }
                if (ctLoss <= fLoss)
                    continue;
                double ctFirstNet = 0.0;
                if (templateCanHit(ct, tmplIdx, ft))
                {
                    const double ctStrike = std::max(0.0, ct.baseDamageVsTemplate[static_cast<std::size_t>(tmplIdx)]);
                    const double fHit = std::min(UNIFIED_PROD_FULL_HP, ctStrike / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                    const double fAfter = std::max(0.0, UNIFIED_PROD_FULL_HP - fHit);
                    const double fLossFirst = (static_cast<double>(ft.cost) * fHit) / UNIFIED_PROD_FULL_HP;
                    double ctCtrLoss = 0.0;
                    if (fAfter > 0.0 && ProdInternal::canDefenderCounter(
                            std::max<std::int32_t>(1, ct.minRange), ft.minRange, ft.maxRange,
                            ft.canCounterOnRangeAttacks))
                    {
                        const double ctCtrHit = std::min(
                            UNIFIED_PROD_FULL_HP,
                            (fDmg * (fAfter / UNIFIED_PROD_FULL_HP)) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        ctCtrLoss = (static_cast<double>(ct.cost) * ctCtrHit) / UNIFIED_PROD_FULL_HP;
                    }
                    ctFirstNet = fLossFirst - ctCtrLoss;
                }
                if ((ctLoss - fLoss) > ctFirstNet)
                    return true;
            }
        }
        return false;
    }

    namespace
    {
        std::size_t combatSlotMask(const std::vector<std::uint32_t> & hashes) noexcept
        {
            return hashes.size() - 1;
        }
        struct EnemyApproachScanBest
        {
            std::int32_t bestMoveTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::int32_t bestSqTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::int32_t bestSqCost{std::numeric_limits<std::int32_t>::max()};
            TilePoint bestTile{INVALID_TILE};
        };

        void visitApproachCell(
            int x, int y, int width, TilePoint origin, std::int32_t mp, bool originEnterable,
            const std::vector<std::int32_t> & fwd, const std::vector<std::int32_t> * tsPtr,
            EnemyApproachScanBest & best) noexcept
        {
            const std::size_t idx =
                static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                static_cast<std::size_t>(x);
            if (idx >= fwd.size())
                return;
            const std::int32_t c = fwd[idx];
            if (c >= std::numeric_limits<std::int32_t>::max())
                return;
            std::int32_t t = (c == 0) ? 0 : ((c + mp - 1) / mp);
            if (tsPtr != nullptr && idx < tsPtr->size())
                t = (*tsPtr)[idx];
            if (t >= UNIFIED_PROD_UNREACHABLE_TURNS)
                return;
            if (t < best.bestSqTurns || (t == best.bestSqTurns && c < best.bestSqCost))
            {
                best.bestSqTurns = t;
                best.bestSqCost = c;
                best.bestTile = {x, y};
            }
            if (t < best.bestMoveTurns && (originEnterable || x != origin.x || y != origin.y))
                best.bestMoveTurns = t;
        }
    } // namespace

    namespace ProdInternal
    {
        void appendUnifiedProfileLine(const QString & path, const QByteArray & line)
        {
            if (path.isEmpty())
                return;
            QFile file(path);
            if (!file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
            {
                qWarning() << "UnifiedProduction profile write failed for" << path << ":" << file.errorString();
                return;
            }
            file.write(line);
        }

        MilliFunds frontBoughtCapAt(const std::vector<int> & siteFrontComp, int siteIdx,
                                    const std::vector<MilliFunds> & frontBoughtCap) noexcept
        {
            if (siteIdx < 0 || static_cast<std::size_t>(siteIdx) >= siteFrontComp.size())
                return 0;
            const int comp = siteFrontComp[static_cast<std::size_t>(siteIdx)];
            if (comp < 0 || static_cast<std::size_t>(comp) >= frontBoughtCap.size())
                return 0;
            return frontBoughtCap[static_cast<std::size_t>(comp)];
        }
        bool canDefenderCounter(std::int32_t fireDist, std::int32_t defMinR, std::int32_t defMaxR,
                                bool defCanCounterRanged) noexcept
        {
            if (defMaxR <= 0)
                return false;
            const std::int32_t effMin = std::max<std::int32_t>(1, defMinR);
            if (fireDist < effMin || fireDist > defMaxR)
                return false;
            return fireDist == 1 || defCanCounterRanged;
        }

        double inlineEnemyFirstStrikeNetThreatAtHp(
            const ProductionUnitTemplate & unit, const ProductionEnemyUnit & enemy,
            double ourCurHp, double remHp, double enemyStrikeDmg, double ourCounterDmg,
            std::int32_t fireDist, bool useAw4, double defensePerStarPct,
            bool hpDefenseReduction) noexcept
        {
            if (enemyStrikeDmg <= 0.0 || remHp <= 0.0 || ourCurHp <= 0.0)
                return 0.0;
            const double ourDefFactor = UnifiedProductionModel::combatDefenseFactor(
                unit.defenseBonusPct, 0, ourCurHp, true, useAw4, defensePerStarPct, hpDefenseReduction);
            const double scaledStrike = enemyStrikeDmg * (remHp / UNIFIED_PROD_FULL_HP) * ourDefFactor;
            const double dealtHp = std::min(ourCurHp, scaledStrike / UNIFIED_PROD_HP_PERCENT_PER_STEP);
            const double afterOurHp = std::max(0.0, ourCurHp - dealtHp);
            const double ourLoss = (static_cast<double>(unit.cost) * dealtHp) / UNIFIED_PROD_FULL_HP;
            double enemyCounterLoss = 0.0;
            if (canDefenderCounter(fireDist, unit.minRange, unit.maxRange, unit.canCounterOnRangeAttacks) &&
                afterOurHp > 0.0 && ourCounterDmg > 0.0)
            {
                const double eDefFactor = UnifiedProductionModel::combatDefenseFactor(
                    enemy.defenseBonusPct, 0, remHp, true, useAw4, defensePerStarPct, hpDefenseReduction);
                const double scaledCtr = ourCounterDmg * (afterOurHp / UNIFIED_PROD_FULL_HP) * eDefFactor;
                const double ctrHp = std::min(remHp, scaledCtr / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                enemyCounterLoss = (static_cast<double>(enemy.replacementCost) * ctrHp) / UNIFIED_PROD_FULL_HP;
            }
            return std::max(0.0, ourLoss - enemyCounterLoss);
        }

        double inlineEnemyFirstStrikeNetThreat(
            const ProductionUnitTemplate & unit, const ProductionEnemyUnit & enemy,
            double remHp, double enemyStrikeDmg, double ourCounterDmg, std::int32_t fireDist,
            bool useAw4, double defensePerStarPct, bool hpDefenseReduction) noexcept
        {
            return inlineEnemyFirstStrikeNetThreatAtHp(
                unit, enemy, UNIFIED_PROD_FULL_HP, remHp, enemyStrikeDmg, ourCounterDmg,
                fireDist, useAw4, defensePerStarPct, hpDefenseReduction);
        }
    } // namespace ProdInternal

    using namespace ProdInternal;

    bool DynamicBitMask::empty() const noexcept
    {
        if (lo != 0)
            return false;
        return std::ranges::all_of(hi, [](std::uint64_t w) { return w == 0; });
    }

    void DynamicBitMask::clear() noexcept
    {
        lo = 0;
        hi.clear();
    }

    bool DynamicBitMask::test(std::size_t bit) const noexcept
    {
        if (bit < WORD_BITS)
            return (lo & (std::uint64_t{1} << bit)) != 0;
        const std::size_t wi = (bit / WORD_BITS) - 1;
        return wi < hi.size() && (hi[wi] & (std::uint64_t{1} << (bit % WORD_BITS))) != 0;
    }

    void DynamicBitMask::set(std::size_t bit)
    {
        if (bit < WORD_BITS)
        {
            lo |= (std::uint64_t{1} << bit);
            return;
        }
        const std::size_t wi = (bit / WORD_BITS) - 1;
        if (wi >= hi.size())
            hi.resize(wi + 1, 0);
        hi[wi] |= (std::uint64_t{1} << (bit % WORD_BITS));
    }

    void DynamicBitMask::orWith(const DynamicBitMask & other)
    {
        lo |= other.lo;
        if (other.hi.size() > hi.size())
            hi.resize(other.hi.size(), 0);
        for (std::size_t i = 0; i < other.hi.size(); ++i)
            hi[i] |= other.hi[i];
    }

    bool DynamicBitMask::intersects(const DynamicBitMask & other) const noexcept
    {
        if ((lo & other.lo) != 0)
            return true;
        const std::size_t n = std::min(hi.size(), other.hi.size());
        for (std::size_t i = 0; i < n; ++i)
        {
            if ((hi[i] & other.hi[i]) != 0)
                return true;
        }
        return false;
    }

    void DynamicBitMask::normalize() noexcept
    {
        while (!hi.empty() && hi.back() == 0)
            hi.pop_back();
    }

    DynamicBitMask DynamicBitMask::fromView(const DynamicBitMaskView & v)
    {
        DynamicBitMask out;
        out.lo = v.lo;
        out.hi.assign(v.hi.begin(), v.hi.end());
        out.normalize();
        return out;
    }

    bool DynamicBitMask::equalMasks(std::uint64_t aLo, std::span<const std::uint64_t> aHi,
                                    std::uint64_t bLo, std::span<const std::uint64_t> bHi) noexcept
    {
        if (aLo != bLo)
            return false;
        const std::size_t n = std::min(aHi.size(), bHi.size());
        for (std::size_t i = 0; i < n; ++i)
        {
            if (aHi[i] != bHi[i])
                return false;
        }
        for (std::size_t i = n; i < aHi.size(); ++i)
        {
            if (aHi[i] != 0)
                return false;
        }
        for (std::size_t i = n; i < bHi.size(); ++i)
        {
            if (bHi[i] != 0)
                return false;
        }
        return true;
    }

    std::size_t DynamicBitMask::hashMask(std::uint64_t mLo, std::span<const std::uint64_t> mHi) noexcept
    {
        std::size_t h = std::hash<std::uint64_t>{}(mLo);
        std::size_t activeEnd = mHi.size();
        while (activeEnd > 0 && mHi[activeEnd - 1] == 0)
            --activeEnd;
        for (std::size_t i = 0; i < activeEnd; ++i)
            h ^= std::hash<std::uint64_t>{}(mHi[i]) + BITMASK_HASH_MIX + (h << BITMASK_HASH_SHIFT) + (h >> 2);
        return h;
    }

    bool DynamicBitMask::operator==(const DynamicBitMask & other) const noexcept
    {
        return equalMasks(lo, hi, other.lo, other.hi);
    }

    void UnifiedProductionModel::SmallClaimedCoverage::clear() noexcept
    {
        inlineCount = 0;
        overflow.clear();
    }

    void UnifiedProductionModel::SmallClaimedCoverage::push_back(const ClaimedEnemyCoverage & item)
    {
        if (inlineCount < UNIFIED_PROD_INLINE_CLAIMED_CAP && overflow.empty())
        {
            inlineItems[inlineCount++] = item;
            return;
        }
        if (overflow.empty())
        {
            overflow.reserve(UNIFIED_PROD_INLINE_CLAIMED_CAP * 2);
            for (std::uint8_t i = 0; i < inlineCount; ++i)
                overflow.push_back(inlineItems[i]);
            inlineCount = 0;
        }
        overflow.push_back(item);
    }

    std::span<const UnifiedProductionModel::ClaimedEnemyCoverage>
    UnifiedProductionModel::SmallClaimedCoverage::span() const noexcept
    {
        if (!overflow.empty())
            return overflow;
        return std::span<const ClaimedEnemyCoverage>(inlineItems.data(), inlineCount);
    }

    UnifiedProductionModel::NavalState UnifiedProductionModel::initialNavalState() const
    {
        NavalState s;
        s.directCapital = m_input.friendlyNavalDirectCapital;
        s.directCount = m_input.friendlyNavalDirectCount;
        s.indirectCount = m_input.friendlyNavalIndirectCount;
        s.stealthCapital = m_input.friendlyStealthCapital;
        return s;
    }

    DynamicBitMask UnifiedProductionModel::makeCombatBoardMask(
        std::int32_t totalSlots, std::int32_t boughtSlots, const DynamicBitMask & boughtSiteMask)
    {
        DynamicBitMask out;
        if (totalSlots > boughtSlots)
            out.set(0);
        if (boughtSlots > 0)
        {
            const std::size_t bitCount = DynamicBitMask::WORD_BITS * (1 + boughtSiteMask.hi.size());
            for (std::size_t bit = 0; bit < bitCount; ++bit)
            {
                if (boughtSiteMask.test(bit))
                    out.set(bit + 1);
            }
        }
        return out;
    }

    UnifiedProductionModel::GreedyScalarSnapshot UnifiedProductionModel::snapshotScalars(const GreedyTurnOutcome & s)
    {
        GreedyScalarSnapshot out;
        out.directCapital = s.directCapital;
        out.directVehicles = s.directVehicles;
        out.combatCount = s.combatCount;
        out.screens = s.screens;
        out.indirectCount = s.indirectCount;
        out.capperCount = s.capperCount;
        out.naval = s.naval;
        out.combatTransportSlots = s.combatTransportSlots;
        out.supportReservationMask = s.supportReservationMask;
        out.frontBoughtCap = s.frontBoughtCap;
        out.boughtCapperTransportSlots = s.boughtCapperTransportSlots;
        out.absorbedE0StrikerMask = s.absorbedE0StrikerMask;
        out.boughtTotalCapperTransportSlots = s.boughtTotalCapperTransportSlots;
        out.boughtCombatTransportSlots = s.boughtCombatTransportSlots;
        out.boughtCombatTrSiteMask = s.boughtCombatTrSiteMask;
        out.capperFerrySeatState = s.capperFerrySeatState;
        out.ferryBoardings = s.ferryBoardings;
        out.boughtDeterrents = s.boughtDeterrents;
        return out;
    }

    UnifiedProductionModel::FastCache::FastCache()
        : greedyMemo(PROD_GREEDY_MEMO_BUCKETS,
                     GreedyMemoKeyHash{&greedyMemoSiteArena, &greedyMemoCovArena, &greedyMemoClaimsArena,
                                       &greedyMemoStopArena, &greedyMemoFrontCapArena},
                     GreedyMemoKeyEq{&greedyMemoSiteArena, &greedyMemoCovArena, &greedyMemoClaimsArena,
                                     &greedyMemoStopArena, &greedyMemoFrontCapArena}),
          tomorrowCache(PROD_TOMORROW_CACHE_INITIAL_BUCKETS,
                        TomorrowCacheKeyHash{&tomorrowSiteArena, &tomorrowQcovArena, &tomorrowClaimsArena,
                                             &tomorrowStopArena, &tomorrowFrontCapArena},
                        TomorrowCacheKeyEq{&tomorrowSiteArena, &tomorrowQcovArena, &tomorrowClaimsArena,
                                           &tomorrowStopArena, &tomorrowFrontCapArena}),
          stateBoundCache(PROD_STATE_BOUND_CACHE_BUCKETS,
                          TomorrowCacheKeyHash{&subCacheSiteArena, &subCacheQcovArena, &subCacheClaimsArena,
                                               &subCacheStopArena, &subCacheFrontCapArena},
                          TomorrowCacheKeyEq{&subCacheSiteArena, &subCacheQcovArena, &subCacheClaimsArena,
                                             &subCacheStopArena, &subCacheFrontCapArena}),
          exactSubtreeCache(PROD_EXACT_SUBTREE_CACHE_BUCKETS,
                            TomorrowCacheKeyHash{&subCacheSiteArena, &subCacheQcovArena, &subCacheClaimsArena,
                                                 &subCacheStopArena, &subCacheFrontCapArena},
                            TomorrowCacheKeyEq{&subCacheSiteArena, &subCacheQcovArena, &subCacheClaimsArena,
                                               &subCacheStopArena, &subCacheFrontCapArena}),
          carryoverLpCache(PROD_CARRYOVER_CACHE_INITIAL_BUCKETS,
                           CarryoverLpKeyHash{&carrySiteArena, &carryCovArena, &carryClaimsArena,
                                              &carryStopArena, &carryFrontCapArena},
                           CarryoverLpKeyEq{&carrySiteArena, &carryCovArena, &carryClaimsArena,
                                            &carryStopArena, &carryFrontCapArena}),
          capperCache(PROD_SCORE_CACHE_INITIAL_BUCKETS,
                      CapperCacheKeyHash{&capperClaimsArena},
                      CapperCacheKeyEq{&capperClaimsArena}),
          transportCache(PROD_TRANSPORT_CACHE_INITIAL_BUCKETS),
          screenCache(PROD_SCREEN_CACHE_INITIAL_BUCKETS,
                      ScreenCacheKeyHash{&screenCovArena},
                      ScreenCacheKeyEq{&screenCovArena}),
          exactSubsetPlanCache(PROD_EXACT_PLAN_CACHE_BUCKETS)
    {
        baseT1Cache.reserve(PROD_BASE_T1_CACHE_BUCKETS);
        greedyMemoSiteArena.reserve(PROD_ARENA_INITIAL_RESERVE);
        greedyMemoCovArena.reserve(PROD_ARENA_INITIAL_RESERVE);
        greedyMemoClaimsArena.reserve(PROD_ARENA_INITIAL_RESERVE);
        greedyMemoStopArena.reserve(PROD_ARENA_INITIAL_RESERVE);
        greedyMemoFrontCapArena.reserve(PROD_ARENA_INITIAL_RESERVE);
        capperClaimsArena.reserve(PROD_ARENA_INITIAL_RESERVE);
        tomorrowSiteArena.reserve(PROD_ARENA_INITIAL_RESERVE);
        tomorrowQcovArena.reserve(PROD_ARENA_INITIAL_RESERVE);
        tomorrowClaimsArena.reserve(PROD_ARENA_INITIAL_RESERVE);
        tomorrowStopArena.reserve(PROD_ARENA_INITIAL_RESERVE);
        tomorrowFrontCapArena.reserve(PROD_ARENA_INITIAL_RESERVE);
        carrySiteArena.reserve(PROD_ARENA_INITIAL_RESERVE);
        carryCovArena.reserve(PROD_ARENA_INITIAL_RESERVE);
        carryClaimsArena.reserve(PROD_ARENA_INITIAL_RESERVE);
        carryStopArena.reserve(PROD_ARENA_INITIAL_RESERVE);
        carryFrontCapArena.reserve(PROD_ARENA_INITIAL_RESERVE);
        screenCovArena.reserve(PROD_ARENA_INITIAL_RESERVE);
        resetCombatCache();
        const QString profEnv = readUnifiedEnvString("COW_PROD_PROFILE");
        if (!profEnv.isEmpty())
        {
            prof.enabled = true;
            prof.profilePath = profEnv;
        }
    }

    UnifiedProductionModel::FastCache::~FastCache()
    {
        if (!prof.enabled || isParallelWorker || prof.planCalls <= 0)
            return;
        const QString line = QStringLiteral(
            "UNIFIED_PROF sites=%1 own=%2 tmpl=%3 enemies=%4 planCalls=%5 planMs=%6 exactCalls=%7 exhCalls=%8 "
            "leaves=%9 subHits=%10 exactMs=%11 bigCalls=%12 bigEvals=%13 bigMs=%14 tmrwHit=%15 tmrwMiss=%16 "
            "tmrwMs=%17 carryHit=%18 carryMiss=%19 carryMs=%20 cbtHit=%21 cbtMiss=%22 cbtMs=%23 capHit=%24 "
            "capMiss=%25 capMs=%26 trHit=%27 trMiss=%28 trMs=%29 scrHit=%30 scrMiss=%31 greedyCalls=%32 greedyHit=%33 greedyMs=%34 "
            "preMs=%35 preStMs=%36 preDynMs=%37\n")
                                 .arg(siteCount)
                                 .arg(ownSiteCount)
                                 .arg(tmplCount)
                                 .arg(enemyCount)
                                 .arg(prof.planCalls)
                                 .arg(static_cast<double>(prof.planNs) / PROD_PROF_NS_TO_MS, 0, 'f', 2)
                                 .arg(prof.exactCalls)
                                 .arg(prof.exactExhCalls)
                                 .arg(prof.exactLeaves)
                                 .arg(prof.submaskHits)
                                 .arg(static_cast<double>(prof.exactNs) / PROD_PROF_NS_TO_MS, 0, 'f', 2)
                                 .arg(prof.bigCalls)
                                 .arg(prof.bigEvals)
                                 .arg(static_cast<double>(prof.bigNs) / PROD_PROF_NS_TO_MS, 0, 'f', 2)
                                 .arg(prof.tmrwHit)
                                 .arg(prof.tmrwMiss)
                                 .arg(static_cast<double>(prof.tmrwNs) / PROD_PROF_NS_TO_MS, 0, 'f', 2)
                                 .arg(prof.carryHit)
                                 .arg(prof.carryMiss)
                                 .arg(static_cast<double>(prof.carryNs) / PROD_PROF_NS_TO_MS, 0, 'f', 2)
                                 .arg(prof.cbtHit)
                                 .arg(prof.cbtMiss)
                                 .arg(static_cast<double>(prof.cbtNs) / PROD_PROF_NS_TO_MS, 0, 'f', 2)
                                 .arg(prof.capHit)
                                 .arg(prof.capMiss)
                                 .arg(static_cast<double>(prof.capNs) / PROD_PROF_NS_TO_MS, 0, 'f', 2)
                                 .arg(prof.trHit)
                                 .arg(prof.trMiss)
                                 .arg(static_cast<double>(prof.trNs) / PROD_PROF_NS_TO_MS, 0, 'f', 2)
                                 .arg(prof.scrHit)
                                 .arg(prof.scrMiss)
                                 .arg(prof.greedyCalls)
                                 .arg(prof.greedyMemoHit)
                                 .arg(static_cast<double>(prof.greedyNs) / PROD_PROF_NS_TO_MS, 0, 'f', 2)
                                 .arg(static_cast<double>(prof.preNs) / PROD_PROF_NS_TO_MS, 0, 'f', 2)
                                 .arg(static_cast<double>(prof.preStNs) / PROD_PROF_NS_TO_MS, 0, 'f', 2)
                                 .arg(static_cast<double>(prof.preDynNs) / PROD_PROF_NS_TO_MS, 0, 'f', 2);
        appendUnifiedProfileLine(prof.profilePath, line.toUtf8());
        if (prof.exactCalls > 0)
        {
            const auto ms = [](std::int64_t ns) {
                return QByteArray::number(static_cast<double>(ns) / PROD_PROF_NS_TO_MS, 'f', 2);
            };
            // Branch tasks can run inline. Work includes retried branches.
            const QByteArray exactLine = "UNIFIED_EXACT_PROF sites=" + QByteArray::number(siteCount) +
                " own=" + QByteArray::number(ownSiteCount) +
                " exactCalls=" + QByteArray::number(prof.exactCalls) +
                " prepareMs=" + ms(prof.exactPreparationNs) +
                " seedMs=" + ms(prof.exactSeedNs) +
                " rootMs=" + ms(prof.exactRootNs) +
                " prewarmMs=" + ms(prof.exactPrewarmNs) +
                " taskSetupMs=" + ms(prof.exactTaskSetupNs) +
                " taskDispatchMs=" + ms(prof.exactTaskDispatchNs) +
                " taskReductionMs=" + ms(prof.exactTaskReductionNs) +
                " branchBatches=" + QByteArray::number(prof.exactBranchBatches) +
                " branchTasks=" + QByteArray::number(prof.exactBranchTasks) +
                " branchWork=" + QByteArray::number(prof.exactBranchWork) + '\n';
            appendUnifiedProfileLine(prof.profilePath, exactLine);
        }
    }

    void UnifiedProductionModel::FastCache::resetCombatCache()
    {
        combatHashes.assign(PROD_COMBAT_CACHE_INIT_SLOTS, 0);
        combatEntries.clear();
        combatCovArena.clear();
        combatStopArena.clear();
        combatClaimedArena.clear();
        combatEntryCount = 0;
    }

    void UnifiedProductionModel::FastCache::rehashCombatCache(std::size_t newSlots)
    {
        std::vector<std::uint32_t> newHashes(newSlots, 0);
        const std::size_t mask = newSlots - 1;
        const CombatCacheKeyHash hasher{&combatCovArena, &combatStopArena};
        for (std::size_t idx = 0; idx < combatEntries.size(); ++idx)
        {
            const std::size_t fullH = hasher(combatEntries[idx].key);
            std::size_t slot = fullH & mask;
            while (newHashes[slot] != 0)
                slot = (slot + 1) & mask;
            newHashes[slot] = static_cast<std::uint32_t>(idx + 1);
        }
        combatHashes = std::move(newHashes);
    }

    bool UnifiedProductionModel::FastCache::findCombatCache(
        const CombatCacheKeyView & view, std::size_t & outFullHash,
        CombatEvalResult & outResult, bool needClaimed) const
    {
        const CombatCacheKeyHash hasher{&combatCovArena, &combatStopArena};
        outFullHash = hasher(view);
        if (combatHashes.empty())
            return false;
        const std::size_t mask = combatSlotMask(combatHashes);
        const CombatCacheKeyEq eq{&combatCovArena, &combatStopArena};
        std::size_t slot = outFullHash & mask;
        while (combatHashes[slot] != 0)
        {
            const std::size_t idx = static_cast<std::size_t>(combatHashes[slot] - 1);
            const auto & ent = combatEntries[idx];
            if (eq(ent.key, view))
            {
                outResult.gain = ent.gain;
                outResult.firstFireTurn = ent.firstFireTurn;
                outResult.usedCombatTransport = ent.usedCombatTransport;
                outResult.usedBoughtCombatTransport = ent.usedBoughtCombatTransport;
                outResult.claimedCoverage.clear();
                if (needClaimed && ent.claimedSpan.len > 0)
                {
                    for (const auto & cc : resolveArenaSpan(combatClaimedArena, ent.claimedSpan))
                        outResult.claimedCoverage.push_back(cc);
                }
                return true;
            }
            slot = (slot + 1) & mask;
        }
        return false;
    }

    void UnifiedProductionModel::FastCache::insertCombatCache(
        std::size_t fullHash, const CombatCacheKeyView & view,
        MilliFunds gain, std::int32_t firstFireTurn,
        std::span<const ClaimedEnemyCoverage> claimed,
        bool usedCombatTransport, bool usedBoughtCombatTransport)
    {
        if (combatCovArena.size() > PROD_COMBAT_ARENA_MAX_ELEMS ||
            combatClaimedArena.size() > PROD_COMBAT_CLAIMED_ARENA_MAX_ELEMS ||
            (combatEntryCount * 2 >= PROD_COMBAT_CACHE_MAX_SLOTS))
        {
            resetCombatCache();
        }
        if ((combatEntryCount + 1) * 2 > combatHashes.size() &&
            combatHashes.size() < PROD_COMBAT_CACHE_MAX_SLOTS)
        {
            rehashCombatCache(combatHashes.size() * 2);
        }
        const std::size_t mask = combatSlotMask(combatHashes);
        std::size_t slot = fullHash & mask;
        while (combatHashes[slot] != 0)
            slot = (slot + 1) & mask;

        FlatCombatEntry ent;
        ent.key.siteIdx = view.siteIdx;
        ent.key.tmplIdx = view.tmplIdx;
        ent.key.spawnTurn = view.spawnTurn;
        ent.key.originTile = view.originTile;
        ent.key.startActiveTurn = view.startActiveTurn;
        ent.key.indirectScreened = view.indirectScreened;
        ent.key.hasDirectParity = view.hasDirectParity;
        ent.key.optimisticNoOtherEnemyCounter = view.optimisticNoOtherEnemyCounter;
        ent.key.combatBoardMask = DynamicBitMask::fromView(view.combatBoardMask);
        ent.key.effSacrificialBodies = view.effSacrificialBodies;
        ent.key.effScreenWallBodies = view.effScreenWallBodies;
        ent.key.effDirectVehicles = view.effDirectVehicles;
        ent.key.effIndirectCap = view.effIndirectCap;
        ent.key.effIndirectCount = view.effIndirectCount;
        ent.key.effFrontBoughtCap = view.effFrontBoughtCap;
        ent.key.effDomainFrontSlots = view.effDomainFrontSlots;
        ent.key.effNavalState = view.effNavalState;
        ent.key.covSpan = appendToArena(combatCovArena, view.coverageBits);
        ent.key.stopSpan = appendToArena(combatStopArena, view.threatStopTurns);
        ent.gain = gain;
        ent.firstFireTurn = firstFireTurn;
        ent.usedCombatTransport = usedCombatTransport;
        ent.usedBoughtCombatTransport = usedBoughtCombatTransport;
        ent.claimedSpan = appendToArena(combatClaimedArena, claimed);
        combatEntries.push_back(std::move(ent));
        combatHashes[slot] = static_cast<std::uint32_t>(combatEntries.size());
        ++combatEntryCount;
    }

    void UnifiedProductionModel::FastCache::clearDynamicCaches()
    {
        exactSubsetPlanCache.clear();
        exactSubsetSupersetBuckets.clear();
        greedyMemo.clear();
        greedyMemoSiteArena.clear();
        greedyMemoCovArena.clear();
        greedyMemoClaimsArena.clear();
        greedyMemoStopArena.clear();
        greedyMemoFrontCapArena.clear();
        tomorrowCache.clear();
        tomorrowSiteArena.clear();
        tomorrowQcovArena.clear();
        tomorrowClaimsArena.clear();
        tomorrowStopArena.clear();
        tomorrowFrontCapArena.clear();
        clearSubtreeCaches();
        carryoverLpCache.clear();
        carryRootQuotes.clear();
        carryCoverageReads.clear();
        carrySiteArena.clear();
        carryCovArena.clear();
        carryClaimsArena.clear();
        carryStopArena.clear();
        carryFrontCapArena.clear();
        capperCache.clear();
        capperClaimsArena.clear();
        transportCache.clear();
        screenCache.clear();
        screenCovArena.clear();
        baseT1Cache.clear();
        spatialDeterCache.clear();
        resetCombatCache();
    }

    UnifiedProductionModel::UnifiedProductionModel(ProductionModelInput input)
        : m_input(std::move(input))
    {
        precompute();
    }

    UnifiedProductionModel::UnifiedProductionModel(ProductionModelInput input,
                                                   std::vector<PrecomputedForwardGrid> precomputedForward)
        : m_input(std::move(input))
    {
        precompute(std::move(precomputedForward));
    }

    std::vector<int> UnifiedProductionModel::FastCache::buildFutureMemoClaimProps(
        std::span<const int> activeCapperProps, std::span<const ProductionCapturableProperty> properties,
        std::span<const std::int32_t> indirectZoneMinMoveByProp)
    {
        std::vector<int> projected;
        projected.reserve(activeCapperProps.size());
        auto active = activeCapperProps.begin();
        for (std::size_t p = 0; p < properties.size(); ++p)
        {
            const auto index = static_cast<int>(p);
            const bool isActive = active != activeCapperProps.end() && *active == index;
            if (isActive)
                ++active;
            // An existing claim can affect scheduled income or indirect zone
            // value even when the property is blocked for a new capture.
            const bool hasZone = p < indirectZoneMinMoveByProp.size() &&
                indirectZoneMinMoveByProp[p] < UNIFIED_PROD_UNREACHABLE_TURNS;
            if (isActive || properties[p].income > 0 || hasZone)
                projected.push_back(index);
        }
        return projected;
    }

    UnifiedProductionModel UnifiedProductionInternalAccess::cloneForNextWaveWithSurplusOptions(
        const UnifiedProductionModel & src, ProductionModelInput next, SurplusPrecomputeOptions opts)
    {
        std::unique_lock<std::shared_mutex> cacheLock;
        if (src.m_marginalCacheMutex)
            cacheLock = std::unique_lock<std::shared_mutex>(*src.m_marginalCacheMutex);
        if (!src.valid() || !src.m_fast || next.horizonTurns > src.m_input.horizonTurns ||
            next.grids.size() != src.m_input.grids.size() ||
            next.enemies.size() != src.m_fast->enemyCount ||
            next.properties.size() != src.m_input.properties.size() ||
            next.sites.size() != src.m_fast->siteCount ||
            next.templates.size() != src.m_fast->tmplCount)
        {
            cacheLock.unlock();
            return buildModelWithSurplusOptions(std::move(next), {}, opts);
        }
        UnifiedProductionModel out;
        out.m_input = std::move(next);
        if (!out.valid())
            return out;
        out.m_combatMoveTurns = src.m_combatMoveTurns;
        out.m_enemyForwardCost = src.m_enemyForwardCost;
        out.m_totalFrontDirectSlots = src.m_totalFrontDirectSlots;
        out.m_navalFrontDirectSlots = src.m_navalFrontDirectSlots;
        out.m_liveGroundEnemyCount = src.m_liveGroundEnemyCount;
        out.m_liveNavalEnemyCount = src.m_liveNavalEnemyCount;

        auto fast = std::make_shared<FastCache>();
        fast->surplusSkipUnthreatenedOwnSites = opts.skipUnthreatenedOwnSites;
        fast->surplusSkipAllOwnSites = opts.skipAllOwnSites;
        if (!opts.nonOwnSiteMask.empty())
            fast->surplusNonOwnSiteMask.assign(opts.nonOwnSiteMask.begin(), opts.nonOwnSiteMask.end());
        fast->sitePrices = FastCache::buildSitePriceIndex(out.m_input);
        fast->sc = src.m_fast->sc;
        fast->siteCount = src.m_fast->siteCount;
        fast->tmplCount = src.m_fast->tmplCount;
        fast->enemyCount = src.m_fast->enemyCount;
        fast->ownSiteCount = src.m_fast->ownSiteCount;
        fast->hasOwnNavalSite = src.m_fast->hasOwnNavalSite;
        fast->hasAnyStealthTemplate = src.m_fast->hasAnyStealthTemplate;
        fast->anyTransportTemplate = src.m_fast->anyTransportTemplate;
        fast->anyCombatTransportTemplate = src.m_fast->anyCombatTransportTemplate;
        fast->anyOwnCapperFactory = src.m_fast->anyOwnCapperFactory;
        fast->bestOwnCapperRate = src.m_fast->bestOwnCapperRate;
        fast->tmplCarriesCombat = src.m_fast->tmplCarriesCombat;
        fast->tmplCanDeterEnemySite = src.m_fast->tmplCanDeterEnemySite;
        fast->maxOwnBuildableCost = src.m_fast->maxOwnBuildableCost;
        fast->liveDirectEnemyCap = src.m_fast->liveDirectEnemyCap;
        fast->minGroundScreenCost = src.m_fast->minGroundScreenCost;
        fast->minGroundIndirectCost = src.m_fast->minGroundIndirectCost;
        fast->liveNavalDirectEnemyCap = src.m_fast->liveNavalDirectEnemyCap;
        fast->minNavalScreenCost = src.m_fast->minNavalScreenCost;
        fast->minNavalIndirectCost = src.m_fast->minNavalIndirectCost;
        fast->groundDirectEnemyCount = src.m_fast->groundDirectEnemyCount;
        fast->groundSimulEnemyDirectCap = src.m_fast->groundSimulEnemyDirectCap;
        fast->navalDirectEnemyCount = src.m_fast->navalDirectEnemyCount;
        fast->navalSimulEnemyDirectCap = src.m_fast->navalSimulEnemyDirectCap;
        fast->enemyDefendsProp = src.m_fast->enemyDefendsProp;
        fast->enemyContestingNeutralPropEnemies = src.m_fast->enemyContestingNeutralPropEnemies;
        fast->neutralContestEnemyList = src.m_fast->neutralContestEnemyList;
        fast->neutralContestEnemyMask = src.m_fast->neutralContestEnemyMask;
        fast->activeCapperProps = src.m_fast->activeCapperProps;
        fast->indirectZoneMinMoveByProp = src.m_fast->indirectZoneMinMoveByProp;
        fast->futureMemoClaimProps = FastCache::buildFutureMemoClaimProps(
            fast->activeCapperProps, out.m_input.properties, fast->indirectZoneMinMoveByProp);
        fast->siteMinDirectVehicleCost = src.m_fast->siteMinDirectVehicleCost;
        fast->siteMinBuildableCost = src.m_fast->siteMinBuildableCost;
        fast->siteMaxBuildableCost = src.m_fast->siteMaxBuildableCost;
        fast->siteHasE0PadEvent = src.m_fast->siteHasE0PadEvent;
        fast->siteE0Strikers = src.m_fast->siteE0Strikers;
        fast->siteE0Cappers = src.m_fast->siteE0Cappers;
        fast->siteE1Cappers = src.m_fast->siteE1Cappers;
        fast->siteBuildsOnlyAir = src.m_fast->siteBuildsOnlyAir;
        fast->siteMinArrival = src.m_fast->siteMinArrival;
        fast->sortedDirectEnemyCaps = src.m_fast->sortedDirectEnemyCaps;
        fast->sortedNavalDirectEnemyCaps = src.m_fast->sortedNavalDirectEnemyCaps;
        fast->groundEnemyStrikersByTmpl = src.m_fast->groundEnemyStrikersByTmpl;
        fast->liveGroundMobileEnemies = src.m_fast->liveGroundMobileEnemies;
        fast->liveGroundMobileMask = src.m_fast->liveGroundMobileMask;
        fast->enemyCorridorWidthByEnemy = src.m_fast->enemyCorridorWidthByEnemy;
        fast->baseIndirectZoneTargets = src.m_fast->baseIndirectZoneTargets;
        fast->baseTransportBySiteTmpl = src.m_fast->baseTransportBySiteTmpl;
        fast->liveCapperWalkFloor = src.m_fast->liveCapperWalkFloor;
        fast->ownSiteCapperWalkFloorBase = src.m_fast->ownSiteCapperWalkFloorBase;
        fast->tileToProp = src.m_fast->tileToProp;
        fast->tileToNonOwnSite = src.m_fast->tileToNonOwnSite;
        fast->tileToOwnSite = src.m_fast->tileToOwnSite;
        out.m_fast = std::move(fast);
        out.m_marginalCacheMutex = std::make_shared<std::shared_mutex>();
        if (!out.m_input.computeOwnSiteSurpluses && out.m_fast->mutableDynSnap)
        {
            const auto & srcSnap = src.m_fast->snap();
            auto & dstDyn = out.m_fast->editSnap();
            dstDyn.siteCaptureSurplusByIdx = srcSnap.siteCaptureSurplusByIdx;
            dstDyn.siteCaptureOneTimeSurplusByIdx = srcSnap.siteCaptureOneTimeSurplusByIdx;
            dstDyn.ownSiteLossSurplusByIdx = srcSnap.ownSiteLossSurplusByIdx;
            dstDyn.ownSiteLossOneTimeSurplusByIdx = srcSnap.ownSiteLossOneTimeSurplusByIdx;
        }
        cacheLock.unlock();
        out.recomputeDynamicTables();
        return out;
    }

    UnifiedProductionModel UnifiedProductionModel::cloneForNextWave(ProductionModelInput next) const
    {
        return UnifiedProductionInternalAccess::cloneForNextWaveWithSurplusOptions(*this, std::move(next), {});
    }

    UnifiedProductionModel UnifiedProductionModel::cloneForParallelWorker(bool bindMasterReadCaches) const
    {
        UnifiedProductionModel out;
        out.m_input = m_input;
        out.m_input.workLeft = nullptr;
        if (!out.valid() || !m_fast)
            return out;
        out.m_combatMoveTurns = m_combatMoveTurns;
        out.m_enemyForwardCost = m_enemyForwardCost;
        out.m_enemyPerTurnThreat = m_enemyPerTurnThreat;
        out.m_enemyThreatFromTurn = m_enemyThreatFromTurn;
        out.m_totalFrontDirectSlots = m_totalFrontDirectSlots;
        out.m_navalFrontDirectSlots = m_navalFrontDirectSlots;
        out.m_liveGroundEnemyCount = m_liveGroundEnemyCount;
        out.m_liveNavalEnemyCount = m_liveNavalEnemyCount;

        auto fast = std::make_shared<FastCache>();
        fast->isParallelWorker = true;
        fast->hasFreshCapperTerrain = m_fast->hasFreshCapperTerrain;
        fast->prof.enabled = false;
        fast->sitePrices = m_fast->sitePrices;
        fast->sc = m_fast->sc;
        fast->dynSnap = m_fast->dynSnap;
        fast->siteCount = m_fast->siteCount;
        fast->tmplCount = m_fast->tmplCount;
        fast->enemyCount = m_fast->enemyCount;
        fast->ownSiteCount = m_fast->ownSiteCount;
        fast->hasOwnNavalSite = m_fast->hasOwnNavalSite;
        fast->hasAnyStealthTemplate = m_fast->hasAnyStealthTemplate;
        fast->anyTransportTemplate = m_fast->anyTransportTemplate;
        fast->anyCombatTransportTemplate = m_fast->anyCombatTransportTemplate;
        fast->anyOwnCapperFactory = m_fast->anyOwnCapperFactory;
        fast->bestOwnCapperRate = m_fast->bestOwnCapperRate;
        fast->tmplCarriesCombat = m_fast->tmplCarriesCombat;
        fast->tmplCanDeterEnemySite = m_fast->tmplCanDeterEnemySite;
        fast->maxOwnBuildableCost = m_fast->maxOwnBuildableCost;
        fast->liveDirectEnemyCap = m_fast->liveDirectEnemyCap;
        fast->minGroundScreenCost = m_fast->minGroundScreenCost;
        fast->minGroundIndirectCost = m_fast->minGroundIndirectCost;
        fast->liveNavalDirectEnemyCap = m_fast->liveNavalDirectEnemyCap;
        fast->minNavalScreenCost = m_fast->minNavalScreenCost;
        fast->minNavalIndirectCost = m_fast->minNavalIndirectCost;
        fast->groundDirectEnemyCount = m_fast->groundDirectEnemyCount;
        fast->groundSimulEnemyDirectCap = m_fast->groundSimulEnemyDirectCap;
        fast->navalDirectEnemyCount = m_fast->navalDirectEnemyCount;
        fast->navalSimulEnemyDirectCap = m_fast->navalSimulEnemyDirectCap;
        fast->enemyDefendsProp = m_fast->enemyDefendsProp;
        fast->enemyContestingNeutralPropEnemies = m_fast->enemyContestingNeutralPropEnemies;
        fast->neutralContestEnemyList = m_fast->neutralContestEnemyList;
        fast->neutralContestEnemyMask = m_fast->neutralContestEnemyMask;
        fast->activeCapperProps = m_fast->activeCapperProps;
        fast->futureMemoClaimProps = m_fast->futureMemoClaimProps;
        fast->indirectZoneMinMoveByProp = m_fast->indirectZoneMinMoveByProp;
        fast->siteMinDirectVehicleCost = m_fast->siteMinDirectVehicleCost;
        fast->siteMinBuildableCost = m_fast->siteMinBuildableCost;
        fast->siteMaxBuildableCost = m_fast->siteMaxBuildableCost;
        fast->siteHasE0PadEvent = m_fast->siteHasE0PadEvent;
        fast->siteE0Strikers = m_fast->siteE0Strikers;
        fast->siteE0Cappers = m_fast->siteE0Cappers;
        fast->siteE1Cappers = m_fast->siteE1Cappers;
        fast->siteBuildsOnlyAir = m_fast->siteBuildsOnlyAir;
        fast->siteMinArrival = m_fast->siteMinArrival;
        fast->sortedDirectEnemyCaps = m_fast->sortedDirectEnemyCaps;
        fast->sortedNavalDirectEnemyCaps = m_fast->sortedNavalDirectEnemyCaps;
        fast->groundEnemyStrikersByTmpl = m_fast->groundEnemyStrikersByTmpl;
        fast->liveGroundMobileEnemies = m_fast->liveGroundMobileEnemies;
        fast->liveGroundMobileMask = m_fast->liveGroundMobileMask;
        fast->enemyCorridorWidthByEnemy = m_fast->enemyCorridorWidthByEnemy;
        fast->liveCapperWalkFloor = m_fast->liveCapperWalkFloor;
        fast->ownSiteCapperWalkFloorBase = m_fast->ownSiteCapperWalkFloorBase;
        fast->tileToProp = m_fast->tileToProp;
        fast->tileToNonOwnSite = m_fast->tileToNonOwnSite;
        fast->tileToOwnSite = m_fast->tileToOwnSite;
        if (bindMasterReadCaches)
        {
            fast->masterTomorrowReadCache = m_fast.get();
            fast->masterCarryReadCache = m_fast.get();
            fast->masterExactPlanReadCache = m_fast.get();
        }
        out.m_fast = std::move(fast);
        out.m_marginalCacheMutex = nullptr;
        return out;
    }

    namespace
    {
        void populateEnemySurplusTableFromModels(
            const ProductionModelInput & ownInput,
            std::vector<std::pair<std::int32_t, std::shared_ptr<UnifiedProductionModel>>> & enemyModels,
            std::int64_t * liveWorkLeft,
            UnifiedProductionInternalAccess::FastCache::EnemySurplusTable & built)
        {
            std::ranges::sort(enemyModels, [](const auto & a, const auto & b) { return a.first < b.first; });
            const std::size_t nSites = ownInput.sites.size();
            built.surplusByIdx.assign(nSites, 0);
            built.oneTimeByIdx.assign(nSites, 0);
            built.ownLossByIdx.assign(nSites, 0);
            built.ownLossOneTimeByIdx.assign(nSites, 0);
            const bool multiOwner = enemyModels.size() > 1;
            for (auto & [oid, mdl] : enemyModels)
            {
                if (!mdl || !mdl->valid())
                    continue;
                mdl->prewarmForParallelEval(false, liveWorkLeft);
                mdl->clearStoredWorkPointer();
                if (const auto * eFast = UnifiedProductionInternalAccess::fastPtr(*mdl); eFast != nullptr)
                {
                    const auto & eSnap = eFast->snap();
                    const auto & eSites = mdl->input().sites;
                    for (std::size_t si = 0; si < nSites; ++si)
                    {
                        const auto & ownSite = ownInput.sites[si];
                        const bool matchesOwnLossOwner = !multiOwner ||
                            (ownSite.owner == OwnerSign::Enemy && ownSite.ownerDawnFinance &&
                             ownSite.ownerDawnFinance->ownerId == oid);
                        for (std::size_t esi = 0; esi < eSites.size(); ++esi)
                        {
                            if (eSites[esi].tile != ownSite.tile)
                                continue;
                            if (esi < eSnap.siteCaptureSurplusByIdx.size())
                                built.surplusByIdx[si] = std::max(built.surplusByIdx[si], eSnap.siteCaptureSurplusByIdx[esi]);
                            if (esi < eSnap.siteCaptureOneTimeSurplusByIdx.size())
                                built.oneTimeByIdx[si] = std::max(built.oneTimeByIdx[si], eSnap.siteCaptureOneTimeSurplusByIdx[esi]);
                            if (matchesOwnLossOwner)
                            {
                                if (esi < eSnap.ownSiteLossSurplusByIdx.size())
                                    built.ownLossByIdx[si] = eSnap.ownSiteLossSurplusByIdx[esi];
                                if (esi < eSnap.ownSiteLossOneTimeSurplusByIdx.size())
                                    built.ownLossOneTimeByIdx[si] = eSnap.ownSiteLossOneTimeSurplusByIdx[esi];
                            }
                            break;
                        }
                    }
                }
                built.enemyModelsByOwner.emplace_back(oid, std::move(mdl));
            }
            if (built.enemyModelsByOwner.size() == 1)
                built.mirroredModel = built.enemyModelsByOwner.front().second;
        }

        std::optional<std::int32_t> enemySiteOwnerIdAt(const ProductionModelInput & input, TilePoint tile) noexcept
        {
            for (const auto & s : input.sites)
            {
                if (s.owner == OwnerSign::Enemy && s.tile == tile &&
                    s.ownerDawnFinance && s.ownerDawnFinance->ownerId >= 0)
                {
                    return s.ownerDawnFinance->ownerId;
                }
            }
            return std::nullopt;
        }
    } // namespace

    void UnifiedProductionModel::installPrecomputedEnemyModels(
        std::vector<std::pair<std::int32_t, std::shared_ptr<UnifiedProductionModel>>> enemyModels,
        std::int64_t * liveWorkLeft) const
    {
        if (!valid() || !m_fast || enemyModels.empty())
            return;
        const auto & snap = m_fast->snap();
        std::lock_guard<std::mutex> lock(*snap.enemySurplusMutex);
        if (snap.enemySurplusSnap)
            return;
        auto built = std::make_shared<FastCache::EnemySurplusTable>();
        populateEnemySurplusTableFromModels(m_input, enemyModels, liveWorkLeft, *built);
        if (!built->enemyModelsByOwner.empty())
            snap.enemySurplusSnap = std::move(built);
    }

    void UnifiedProductionModel::installPrecomputedEnemyModel(
        std::shared_ptr<UnifiedProductionModel> enemyModel, std::int64_t * liveWorkLeft) const
    {
        if (!enemyModel || !enemyModel->valid())
            return;
        std::vector<std::pair<std::int32_t, std::shared_ptr<UnifiedProductionModel>>> one;
        one.emplace_back(0, std::move(enemyModel));
        installPrecomputedEnemyModels(std::move(one), liveWorkLeft);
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

    namespace
    {
        MilliFunds scaleSiteSurplusWaves(MilliFunds surplus, MilliFunds oneTime,
                                         std::int32_t captureTurn, std::int32_t horizon)
        {
            if (surplus <= 0 && oneTime <= 0)
                return 0;
            const std::int32_t activeProductionTurns = std::max<std::int32_t>(0, horizon - captureTurn - 1);
            if (activeProductionTurns <= 0)
                return 0;
            const std::int32_t waveDenom = std::max<std::int32_t>(1, horizon - 1);
            const MilliFunds multiWave = surplus > 0
                ? static_cast<MilliFunds>(
                      (static_cast<__int128>(surplus) * activeProductionTurns * (activeProductionTurns + 1)) /
                      (static_cast<__int128>(2) * waveDenom))
                : 0;
            const MilliFunds oneTimeScaled = oneTime > 0
                ? static_cast<MilliFunds>((static_cast<__int128>(oneTime) * activeProductionTurns) / waveDenom)
                : 0;
            return scalePaybackToRelevanceHorizon(multiWave, horizon) + oneTimeScaled;
        }
    } // namespace

    MilliFunds UnifiedProductionModel::ownSiteProductionLoss(TilePoint ownTile, std::int32_t captureTurn,
                                                             std::int32_t horizon) const
    {
        if (!valid() || captureTurn < 0 || captureTurn >= horizon - 1 || !m_fast)
            return 0;
        int siteIdx = -1;
        if (!m_fast->tileToOwnSite.empty() &&
            ownTile.x >= 0 && ownTile.x < m_input.width &&
            ownTile.y >= 0 && ownTile.y < m_input.height)
        {
            const std::size_t cell =
                static_cast<std::size_t>(ownTile.y) * static_cast<std::size_t>(m_input.width) +
                static_cast<std::size_t>(ownTile.x);
            siteIdx = m_fast->tileToOwnSite[cell];
        }
        else
        {
            for (int i = 0; i < static_cast<int>(m_input.sites.size()); ++i)
            {
                if (m_input.sites[static_cast<std::size_t>(i)].tile == ownTile &&
                    m_input.sites[static_cast<std::size_t>(i)].owner == OwnerSign::Ours)
                {
                    siteIdx = i;
                    break;
                }
            }
        }
        const auto & snap = m_fast->snap();
        if (siteIdx < 0 || static_cast<std::size_t>(siteIdx) >= snap.ownSiteLossSurplusByIdx.size())
            return 0;
        const MilliFunds surplus = snap.ownSiteLossSurplusByIdx[static_cast<std::size_t>(siteIdx)];
        const MilliFunds oneTime = (static_cast<std::size_t>(siteIdx) < snap.ownSiteLossOneTimeSurplusByIdx.size())
            ? snap.ownSiteLossOneTimeSurplusByIdx[static_cast<std::size_t>(siteIdx)] : 0;
        return scaleSiteSurplusWaves(surplus, oneTime, captureTurn, horizon);
    }

    namespace
    {
        std::optional<ProductionDawnFinance> observedEnemyDawnFinance(const ProductionModelInput & input)
        {
            std::optional<ProductionDawnFinance> result;
            for (const auto & site : input.sites)
            {
                if (site.owner != OwnerSign::Enemy)
                    continue;
                // One mirrored wallet can replace legacy inputs only if all
                // mirrored factories belong to the same observed wallet.
                if (!site.ownerDawnFinance || (result && *site.ownerDawnFinance != *result))
                    return std::nullopt;
                result = site.ownerDawnFinance;
            }
            return result;
        }

        ProductionModelInput buildMirroredEnemyProductionInput(
            const ProductionModelInput & src, std::int64_t * workLeft = nullptr,
            std::optional<std::int32_t> onlyEnemyOwnerId = std::nullopt,
            bool allowFallbackProjected = true)
        {
            ProductionModelInput mirror;
            mirror.width = src.width;
            mirror.height = src.height;
            mirror.horizonTurns = src.horizonTurns;
            mirror.capturePointsToCapture = src.capturePointsToCapture;
            mirror.useAdvanceWars4DamageFormula = src.useAdvanceWars4DamageFormula;
            mirror.terrainDefensePerStarPct = src.terrainDefensePerStarPct;
            mirror.hpDefenseReduction = src.hpDefenseReduction;
            mirror.computeEnemySiteSurpluses = false;
            mirror.enemyRolloutPreprojected = true;
            mirror.disableSearchBounds = src.disableSearchBounds;
            mirror.planWorkBudget = src.planWorkBudget;
            mirror.workLeft = workLeft;
            mirror.grids = src.grids;
            mirror.immobileFerryOccupancy = src.immobileFerryOccupancy;
            for (auto & occupant : mirror.immobileFerryOccupancy)
            {
                if (occupant == FerryOccupant::Allied)
                    occupant = FerryOccupant::Hostile;
                else if (occupant == FerryOccupant::Hostile)
                    occupant = FerryOccupant::Allied;
            }
            mirror.templates = src.templates;
            for (auto & unit : mirror.templates)
            {
                for (auto & service : unit.dawnFuelServiceByCell)
                {
                    if (service.owner == OwnerSign::Ours)
                        service.owner = OwnerSign::Enemy;
                    else if (service.owner == OwnerSign::Enemy)
                        service.owner = OwnerSign::Ours;
                }
            }
            mirror.totalFriendlyCombatCapital = src.totalEnemyCombatCapital;
            mirror.totalEnemyCombatCapital = src.totalFriendlyCombatCapital;
            mirror.friendlyDirectCapital = src.enemyDirectCapital;
            mirror.enemyDirectCapital = src.friendlyDirectCapital;
            mirror.friendlyDirectVehicleCount = src.enemyDirectCount;
            mirror.enemyDirectCount = src.friendlyDirectVehicleCount;
            mirror.friendlyNavalDirectCapital = src.enemyNavalDirectCapital;
            mirror.enemyNavalDirectCapital = src.friendlyNavalDirectCapital;
            mirror.friendlyNavalDirectCount = src.enemyNavalDirectCount;
            mirror.enemyNavalDirectCount = src.friendlyNavalDirectCount;
            mirror.futureCombatCapByTurn = src.enemyFutureCombatCapByTurn;
            mirror.enemyFutureCombatCapByTurn = src.futureCombatCapByTurn;

            MilliFunds enemyFunds = 0;
            MilliFunds enemyIncome = 0;
            std::optional<ProductionDawnFinance> ownerFinance;
            mirror.sites.reserve(src.sites.size());
            for (const auto & s : src.sites)
            {
                UnifiedProductionSite ms = s;
                if (s.owner == OwnerSign::Ours)
                {
                    ms.owner = OwnerSign::Enemy;
                    ms.ownerAvailableFunds = src.currentFunds;
                    ms.ownerLiquidFunds = src.currentFunds;
                    ms.ownerIncome = src.nextTurnIncome;
                    ms.ownerNetPerTurnIncome = std::max<MilliFunds>(0, src.nextTurnIncome - src.nextTurnRepairBill);
                    ms.ownerDawnFinance = ProductionDawnFinance{
                        src.currentFunds, src.nextTurnIncome, src.nextTurnRepairBill, src.wave2RepairBill};
                }
                else if (s.owner == OwnerSign::Enemy)
                {
                    const bool belongsToOwner = !onlyEnemyOwnerId.has_value() ||
                        (s.ownerDawnFinance && s.ownerDawnFinance->ownerId == *onlyEnemyOwnerId);
                    if (belongsToOwner)
                    {
                        ms.owner = OwnerSign::Ours;
                        enemyFunds = std::max({enemyFunds, s.ownerLiquidFunds, s.ownerAvailableFunds, s.ownerIncome});
                        enemyIncome = std::max({enemyIncome, s.ownerIncome, s.ownerNetPerTurnIncome});
                        if (onlyEnemyOwnerId.has_value() && s.ownerDawnFinance)
                            ownerFinance = *s.ownerDawnFinance;
                    }
                    else
                    {
                        ms.owner = OwnerSign::Enemy;
                    }
                }
                mirror.sites.push_back(std::move(ms));
            }
            if (onlyEnemyOwnerId.has_value() && ownerFinance.has_value())
            {
                mirror.currentFunds = ownerFinance->openingFunds;
                mirror.nextTurnIncome = ownerFinance->income;
                mirror.nextTurnRepairBill = ownerFinance->nextRepair;
                mirror.wave2RepairBill = ownerFinance->secondRepair;
            }
            else if (const auto finance = onlyEnemyOwnerId.has_value()
                         ? std::optional<ProductionDawnFinance>{}
                         : observedEnemyDawnFinance(src))
            {
                mirror.currentFunds = finance->openingFunds;
                mirror.nextTurnIncome = finance->income;
                mirror.nextTurnRepairBill = finance->nextRepair;
                mirror.wave2RepairBill = finance->secondRepair;
            }
            else
            {
                mirror.currentFunds = enemyFunds;
                mirror.nextTurnIncome = enemyIncome > 0 ? enemyIncome : src.nextTurnIncome;
            }

            const bool hasFriendlyLiveCappers = src.friendlyCapperCount > 0 ||
                std::ranges::any_of(src.friendlyCombatUnits, [](const ProductionFriendlyCombatUnit & fu) {
                    return fu.liveCapital > 0 && fu.canCapture;
                });
            mirror.properties.reserve(src.properties.size());
            for (const auto & p : src.properties)
            {
                ProductionCapturableProperty mp = p;
                if (p.owner == OwnerSign::Ours)
                    mp.owner = OwnerSign::Enemy;
                else if (p.owner == OwnerSign::Enemy)
                    mp.owner = OwnerSign::Ours;
                mp.hqEliminationValue = p.enemyCaptureLossValue;
                mp.enemyCaptureLossValue = p.hqEliminationValue;
                mp.blocked = p.hasEnemyBlocked ? p.enemyBlocked : false;
                mp.enemyBlocked = p.blocked;
                mp.hasEnemyBlocked = true;
                const std::int32_t enemyClaim = p.hasEnemySequentialClaimedTurn
                    ? p.enemySequentialClaimedTurn
                    : p.enemyCapperTurn;
                mp.claimedTurn = enemyClaim < src.horizonTurns
                    ? std::max<std::int32_t>(0, enemyClaim)
                    : src.horizonTurns;
                mp.enemyCapperTurn = (hasFriendlyLiveCappers && p.claimedTurn < src.horizonTurns)
                    ? std::max<std::int32_t>(0, p.claimedTurn)
                    : UNIFIED_PROD_UNREACHABLE_TURNS;
                mp.enemySequentialClaimedTurn = p.claimedTurn;
                mp.hasEnemySequentialClaimedTurn = true;
                mirror.properties.push_back(std::move(mp));
            }

            std::vector<int> enemyTmplIndices;
            for (const auto & fu : src.friendlyCombatUnits)
            {
                if (fu.liveCapital <= 0)
                    continue;
                ProductionEnemyUnit eu;
                eu.tile = fu.tile;
                eu.gridId = fu.gridId;
                eu.replacementCost = fu.replacementCost > 0 ? fu.replacementCost : fu.liveCapital;
                eu.hp = fu.replacementCost > 0
                    ? std::clamp((UNIFIED_PROD_FULL_HP * static_cast<double>(fu.liveCapital)) /
                                     static_cast<double>(fu.replacementCost),
                                 UNIFIED_NONLETHAL_MIN_REAL_HP, UNIFIED_PROD_FULL_HP)
                    : UNIFIED_PROD_FULL_HP;
                eu.movementPoints = fu.movementPoints;
                eu.minRange = fu.minRange;
                eu.maxRange = fu.maxRange;
                eu.canMoveAndFire = fu.canMoveAndFire;
                eu.canCapture = fu.canCapture;
                eu.bypassesGroundScreen = fu.bypassesGroundDefense;
                eu.ignoresCollision = fu.ignoresCollision;
                eu.unitType = fu.unitType;
                eu.templateIndex = fu.templateIndex;
                mirror.enemies.push_back(eu);
                enemyTmplIndices.push_back(fu.templateIndex);
            }
            if (mirror.enemies.empty() && (allowFallbackProjected || src.totalFriendlyCombatCapital > 0))
            {
                const bool hasExplicitDirectRoster = src.friendlyDirectVehicleCount > 0 && src.friendlyDirectCapital > 0;
                const bool hasExplicitTotalCapital = !hasExplicitDirectRoster && src.totalFriendlyCombatCapital > 0;
                MilliFunds remDirectCap = std::max<MilliFunds>(0, src.friendlyDirectCapital);
                std::int32_t remDirectVeh = std::max<std::int32_t>(0, src.friendlyDirectVehicleCount);
                MilliFunds remCapperCap = std::max<MilliFunds>(0, src.totalFriendlyCombatCapital);
                const MilliFunds oppBudget = std::max<MilliFunds>(mirror.nextTurnIncome, src.currentFunds);
                for (const auto & ms : mirror.sites)
                {
                    if (ms.owner != OwnerSign::Enemy || ms.tile == INVALID_TILE)
                        continue;
                    const bool placeDirect = hasExplicitDirectRoster && remDirectVeh > 0 && remDirectCap > 0;
                    MilliFunds slotCap = oppBudget;
                    if (hasExplicitDirectRoster)
                        slotCap = placeDirect ? remDirectCap : remCapperCap;
                    else if (hasExplicitTotalCapital)
                        slotCap = remCapperCap;
                    if ((hasExplicitDirectRoster || hasExplicitTotalCapital) && slotCap <= 0)
                        continue;
                    int bestTi = -1;
                    MilliFunds bestCost = 0;
                    for (const int ti : ms.buildableTemplateIndices)
                    {
                        if (ti < 0 || static_cast<std::size_t>(ti) >= src.templates.size())
                            continue;
                        const auto & t = src.templates[static_cast<std::size_t>(ti)];
                        if (!t.hasWeapons || t.cost <= 0 || (slotCap > 0 && t.cost > slotCap))
                            continue;
                        if (!t.canMoveAndFire && src.friendlyIndirectCount <= 0)
                            continue;
                        if (placeDirect && (!t.canMoveAndFire || t.canCapture))
                            continue;
                        if (hasExplicitDirectRoster && !placeDirect && !t.canCapture)
                            continue;
                        if (bestTi < 0 || t.cost > bestCost)
                        {
                            bestTi = ti;
                            bestCost = t.cost;
                        }
                    }
                    if (bestTi >= 0)
                    {
                        const auto & t = src.templates[static_cast<std::size_t>(bestTi)];
                        ProductionEnemyUnit eu;
                        eu.tile = ms.tile;
                        eu.gridId = t.gridId;
                        eu.replacementCost = t.cost;
                        eu.hp = UNIFIED_PROD_FULL_HP;
                        eu.movementPoints = t.movementPoints;
                        eu.minRange = t.minRange;
                        eu.maxRange = t.maxRange;
                        eu.canMoveAndFire = t.canMoveAndFire;
                        eu.canCounterOnRangeAttacks = t.canCounterOnRangeAttacks;
                        eu.canCapture = t.canCapture;
                        eu.captureRate = t.captureRate;
                        eu.bypassesGroundScreen = t.bypassesGroundDefense;
                        eu.ignoresCollision = t.ignoresCollision;
                        eu.unitType = t.unitType;
                        eu.templateIndex = bestTi;
                        if (!hasExplicitDirectRoster && src.totalFriendlyCombatCapital <= 0)
                            eu.isProjected = true;
                        mirror.enemies.push_back(eu);
                        enemyTmplIndices.push_back(bestTi);
                        if (placeDirect)
                        {
                            remDirectCap = std::max<MilliFunds>(0, remDirectCap - t.cost);
                            --remDirectVeh;
                        }
                        else if (hasExplicitDirectRoster || hasExplicitTotalCapital)
                        {
                            remCapperCap = std::max<MilliFunds>(0, remCapperCap - t.cost);
                        }
                    }
                }
            }

            const std::size_t mEnemyCount = mirror.enemies.size();
            for (std::size_t ti = 0; ti < mirror.templates.size(); ++ti)
            {
                auto & t = mirror.templates[ti];
                t.baseDamageVsEnemy.assign(mEnemyCount, 0.0);
                t.returnDamageFromEnemy.assign(mEnemyCount, 0.0);
                t.enemyFirstStrikeVsMe.assign(mEnemyCount, 0.0);
                t.counterDamageWhenStruck.assign(mEnemyCount, 0.0);
                for (std::size_t ei = 0; ei < mEnemyCount; ++ei)
                {
                    const int eTi = enemyTmplIndices[ei];
                    if (eTi < 0 || static_cast<std::size_t>(eTi) >= src.templates.size())
                        continue;
                    const auto & et = src.templates[static_cast<std::size_t>(eTi)];
                    const double myD = static_cast<std::size_t>(eTi) < t.baseDamageVsTemplate.size()
                        ? t.baseDamageVsTemplate[static_cast<std::size_t>(eTi)] : 0.0;
                    const double eD = ti < et.baseDamageVsTemplate.size()
                        ? et.baseDamageVsTemplate[ti] : 0.0;
                    t.baseDamageVsEnemy[ei] = myD;
                    t.enemyFirstStrikeVsMe[ei] = eD;
                    t.returnDamageFromEnemy[ei] = (t.canMoveAndFire && et.canMoveAndFire) ? eD : 0.0;
                    t.counterDamageWhenStruck[ei] = (t.canMoveAndFire && et.canMoveAndFire) ? myD : 0.0;
                }
            }

            for (const auto & e : src.enemies)
            {
                if (e.hp <= 0.0 || e.isProjected)
                    continue;
                ProductionFriendlyCombatUnit fu;
                fu.tile = e.tile;
                fu.gridId = e.gridId;
                fu.movementPoints = e.movementPoints;
                fu.minRange = e.minRange;
                fu.maxRange = e.maxRange;
                fu.canMoveAndFire = e.canMoveAndFire;
                fu.canCapture = e.canCapture;
                fu.bypassesGroundDefense = e.bypassesGroundScreen;
                fu.ignoresCollision = e.ignoresCollision;
                fu.unitType = e.unitType;
                fu.replacementCost = e.replacementCost;
                fu.liveCapital = static_cast<MilliFunds>(std::llround(
                    (static_cast<double>(e.replacementCost) * e.hp) / UNIFIED_PROD_FULL_HP));
                if (e.templateIndex >= 0 && static_cast<std::size_t>(e.templateIndex) < src.templates.size())
                {
                    fu.templateIndex = e.templateIndex;
                }
                else
                {
                    // Fallback stat match avoids cost equality so asymmetric CO cost modifiers still resolve 1:1.
                    int fallbackTi = -1;
                    for (std::size_t ti = 0; ti < src.templates.size(); ++ti)
                    {
                        const auto & t = src.templates[ti];
                        if (t.movementPoints == e.movementPoints &&
                            t.minRange == e.minRange && t.maxRange == e.maxRange &&
                            t.canMoveAndFire == e.canMoveAndFire && t.canCapture == e.canCapture &&
                            t.unitType == e.unitType && t.isStealthCapable == e.isStealthCapable)
                        {
                            if (t.cost == e.replacementCost)
                            {
                                fallbackTi = static_cast<int>(ti);
                                break;
                            }
                            if (fallbackTi < 0)
                                fallbackTi = static_cast<int>(ti);
                        }
                    }
                    fu.templateIndex = fallbackTi;
                }
                mirror.friendlyCombatUnits.push_back(fu);
                if (e.tile != INVALID_TILE && e.gridId >= 0 && e.movementPoints > 0 &&
                    (e.canCapture || fu.liveCapital > 0))
                {
                    ProductionFriendlyPassenger fp;
                    fp.tile = e.tile;
                    fp.gridId = e.gridId;
                    fp.movementPoints = e.movementPoints;
                    fp.canCapture = e.canCapture;
                    fp.captureRate = e.captureRate;
                    fp.hasWeapons = fu.templateIndex >= 0
                        ? src.templates[static_cast<std::size_t>(fu.templateIndex)].hasWeapons
                        : (e.maxRange > 0);
                    fp.liveCapital = fu.liveCapital;
                    fp.templateIndex = fu.templateIndex;
                    mirror.friendlyPassengers.push_back(fp);
                }
                ++mirror.friendlyCombatUnitCount;
                if (e.canCapture)
                    ++mirror.friendlyCapperCount;
                if (!e.canMoveAndFire && e.maxRange > 1 && !ProdInternal::isNavalUnitType(e.unitType))
                    ++mirror.friendlyIndirectCount;
                if (!e.ignoresCollision && e.canMoveAndFire && e.movementPoints > 0 &&
                    (e.canCapture || e.bypassesGroundScreen))
                {
                    ++mirror.friendlyScreenBodies;
                }
            }
            return mirror;
        }
    } // namespace

    ProductionModelInput UnifiedProductionInternalAccess::buildMirroredEnemyInput(
        const ProductionModelInput & src, std::int64_t * workLeft)
    {
        return buildMirroredEnemyProductionInput(src, workLeft);
    }

    MilliFunds UnifiedProductionModel::computeAuraSideValue(MilliFunds liveCap,
                                                            std::span<const MilliFunds> futureByTurn,
                                                            MilliFunds fallbackPerTurnFlow,
                                                            double bonusFrac, std::int32_t startTurn,
                                                            std::int32_t horizon)
    {
        if (bonusFrac <= 0.0 || startTurn < 0 || startTurn >= horizon || horizon <= 0)
            return 0;
        const std::int32_t denomH = std::max<std::int32_t>(1, horizon);
        const MilliFunds safeLive = std::max<MilliFunds>(0, liveCap);
        // Class 1 live army stock scales linearly by remaining horizon fraction with no double /H.
        const MilliFunds liveAura = static_cast<MilliFunds>(std::llround(
            (static_cast<double>(safeLive) * bonusFrac * static_cast<double>(denomH - startTurn)) /
            static_cast<double>(denomH)));
        // Class 2 steady-state production turnover flow normalized once over the relevance horizon.
        double flowAuraSum = 0.0;
        for (std::int32_t tau = startTurn; tau < horizon; ++tau)
        {
            MilliFunds flow = 0;
            if (!futureByTurn.empty())
            {
                const std::size_t idx = static_cast<std::size_t>(tau);
                if (idx == 0)
                    flow = std::max<MilliFunds>(0, futureByTurn[0] - safeLive);
                else if (idx < futureByTurn.size())
                    flow = std::max<MilliFunds>(0, futureByTurn[idx] - futureByTurn[idx - 1]);
                else if (futureByTurn.size() >= 2)
                    flow = std::max<MilliFunds>(0, futureByTurn.back() - futureByTurn[futureByTurn.size() - 2]);
            }
            else
            {
                flow = std::max<MilliFunds>(0, fallbackPerTurnFlow);
            }
            flowAuraSum += static_cast<double>(flow) * bonusFrac;
        }
        const MilliFunds flowAura = scalePaybackToRelevanceHorizon(
            static_cast<MilliFunds>(std::llround(flowAuraSum)), denomH);
        return liveAura + flowAura;
    }

    MilliFunds UnifiedProductionModel::auraCaptureSideValue(MilliFunds liveCap,
                                                            const std::vector<MilliFunds> & futureByTurn,
                                                            double bonusFrac, std::int32_t startTurn,
                                                            std::int32_t horizon) const
    {
        const bool isEnemyCurve = (&futureByTurn == &m_input.enemyFutureCombatCapByTurn);
        const OwnerSign sideOwner = isEnemyCurve ? OwnerSign::Enemy : OwnerSign::Ours;
        bool hasSideSite = false;
        MilliFunds enemySiteIncome = 0;
        for (const UnifiedProductionSite & s : m_input.sites)
        {
            if (s.owner != sideOwner || s.buildableTemplateIndices.empty())
                continue;
            hasSideSite = true;
            if (isEnemyCurve && s.ownerIncome > enemySiteIncome)
                enemySiteIncome = s.ownerIncome;
        }
        const MilliFunds sideIncome = isEnemyCurve ? enemySiteIncome : m_input.nextTurnIncome;
        const MilliFunds fallbackFlow = hasSideSite ? std::max<MilliFunds>(0, sideIncome) : 0;
        return computeAuraSideValue(liveCap, futureByTurn, fallbackFlow, bonusFrac, startTurn, horizon);
    }

    MilliFunds UnifiedProductionModel::ownStrategicCaptureLoss(TilePoint ownTile, std::int32_t captureTurn,
                                                               std::int32_t horizon, bool includeScalarLoss) const
    {
        if (captureTurn < 0 || horizon <= 0 || captureTurn >= horizon)
            return 0;
        MilliFunds total = 0;
        if (includeScalarLoss)
        {
            if (const auto it = m_input.ownStrategicLoss.find({ownTile.x, ownTile.y});
                it != m_input.ownStrategicLoss.end() && it->second > 0)
            {
                total += (it->second * static_cast<MilliFunds>(horizon - captureTurn)) /
                    std::max<std::int32_t>(1, horizon);
            }
        }
        if (const auto ait = m_input.ownStrategicAuraBonusPct.find({ownTile.x, ownTile.y});
            ait != m_input.ownStrategicAuraBonusPct.end() && ait->second > 0)
        {
            const double bonusFrac = static_cast<double>(ait->second) / UNIFIED_PROD_PERCENT_SCALE;
            total += auraCaptureSideValue(m_input.totalFriendlyCombatCapital, m_input.futureCombatCapByTurn,
                                          bonusFrac, captureTurn, horizon);
            total += auraCaptureSideValue(m_input.totalEnemyCombatCapital, m_input.enemyFutureCombatCapByTurn,
                                          bonusFrac, captureTurn, horizon);
        }
        total += ownSiteProductionLoss(ownTile, captureTurn, horizon);
        return total;
    }

    MilliFunds UnifiedProductionModel::ownStrategicCaptureLoss(TilePoint ownTile, std::int32_t horizon) const
    {
        if (horizon <= 1)
            return 0;
        return ownStrategicCaptureLoss(ownTile, 1, horizon);
    }

    MilliFunds UnifiedProductionModel::enemyCaptureInterruptStrategicValue(TilePoint tile, std::int32_t baseTurn,
                                               std::int32_t delayTurns, std::int32_t horizon) const
    {
        if (!valid() || delayTurns <= 0 || horizon <= 0)
            return 0;
        const std::int32_t t0 = std::clamp<std::int32_t>(baseTurn, 0, horizon);
        if (t0 >= horizon)
            return 0;
        const std::int32_t t1 = std::min<std::int32_t>(horizon, t0 + delayTurns);
        const MilliFunds ownAt0 = ownStrategicCaptureLoss(tile, t0, horizon);
        if (ownAt0 > 0)
            return std::max<MilliFunds>(0, ownAt0 - ownStrategicCaptureLoss(tile, t1, horizon));
        const MilliFunds cbDelta = std::max<MilliFunds>(
            0, combatBonusCaptureValue(tile, t0, horizon, true) - combatBonusCaptureValue(tile, t1, horizon, true));
        const MilliFunds prodDelta = std::max<MilliFunds>(
            0, siteCaptureProductionSurplus(tile, t0, horizon, TeamSide::Enemy) -
                   siteCaptureProductionSurplus(tile, t1, horizon, TeamSide::Enemy));
        return cbDelta + prodDelta;
    }

    MilliFunds UnifiedProductionModel::enemyCaptureInterruptStrategicValue(TilePoint tile, std::int32_t delayTurns,
                                               std::int32_t horizon) const
    {
        return enemyCaptureInterruptStrategicValue(tile, 0, delayTurns, horizon);
    }

    MilliFunds UnifiedProductionModel::zeroCostSpawnHorizonValue(TilePoint siteTile, int templateIndex) const
    {
        std::unique_lock<std::shared_mutex> cacheLock;
        if (m_marginalCacheMutex)
            cacheLock = std::unique_lock<std::shared_mutex>(*m_marginalCacheMutex);
        if (!valid() || templateIndex < 0 || templateIndex >= static_cast<int>(m_input.templates.size()))
            return 0;
        const int siteIdx = findSiteIndex(siteTile, OwnerSign::Ours);
        if (siteIdx < 0)
            return 0;
        const MilliFunds unitCost = templateCostFor(siteIdx, templateIndex, 0);
        if (unitCost <= 0)
            return 0;
        ensureSiteTmplPrecomputed(siteIdx, templateIndex);
        const auto claims = buildClaimedTurns({});
        const auto cov = buildInitialCoverage();
        auto initState = initialProductionState(0, cov, claims);
        const auto searchState = searchStateFromOutcome(initState, siteIdx);
        const auto sc = scoreSiteTemplate(siteIdx, templateIndex, 0, searchState, nullptr);
        return unitCost + sc.utility;
    }

    namespace
    {
        std::shared_ptr<const UnifiedProductionInternalAccess::FastCache::EnemySurplusTable> ensureEnemySurplusTable(
            const ProductionModelInput & input,
            const UnifiedProductionInternalAccess::FastCache::DynamicSnapshot & snap,
            std::int64_t * liveWorkLeft = nullptr)
        {
            std::lock_guard<std::mutex> lock(*snap.enemySurplusMutex);
            if (!snap.enemySurplusSnap)
            {
                std::int64_t * initWork = liveWorkLeft != nullptr
                    ? liveWorkLeft
                    : (!detail::threadLocalInUnifiedPool() ? input.workLeft : nullptr);
                std::vector<std::int32_t> distinctOwners;
                for (const auto & s : input.sites)
                {
                    if (s.owner == OwnerSign::Enemy && s.ownerDawnFinance && s.ownerDawnFinance->ownerId >= 0 &&
                        std::ranges::find(distinctOwners, s.ownerDawnFinance->ownerId) == distinctOwners.end())
                    {
                        distinctOwners.push_back(s.ownerDawnFinance->ownerId);
                    }
                }
                auto built = std::make_shared<UnifiedProductionInternalAccess::FastCache::EnemySurplusTable>();
                const bool srcHasProjectedEnemies = std::ranges::any_of(
                    input.enemies, [](const ProductionEnemyUnit & e) { return e.hp > 0.0 && e.isProjected; });
                auto prepareSymmetricMirror = [&](ProductionModelInput mInp) -> ProductionModelInput {
                    if (srcHasProjectedEnemies)
                        mInp.enemyRolloutPreprojected = false;
                    return mInp;
                };
                if (distinctOwners.size() >= 2)
                {
                    std::ranges::sort(distinctOwners);
                    std::vector<std::pair<std::int32_t, std::shared_ptr<UnifiedProductionModel>>> perOwner;
                    perOwner.reserve(distinctOwners.size());
                    for (const std::int32_t oid : distinctOwners)
                    {
                        perOwner.emplace_back(
                            oid, std::make_shared<UnifiedProductionModel>(
                                     prepareSymmetricMirror(buildMirroredEnemyProductionInput(
                                         input, initWork, oid, !srcHasProjectedEnemies))));
                    }
                    populateEnemySurplusTableFromModels(input, perOwner, initWork, *built);
                }
                else
                {
                    auto enemyMdl = std::make_shared<UnifiedProductionModel>(
                        prepareSymmetricMirror(buildMirroredEnemyProductionInput(
                            input, initWork, std::nullopt, !srcHasProjectedEnemies)));
                    enemyMdl->prewarmForParallelEval(false, initWork);
                    enemyMdl->clearStoredWorkPointer();
                    if (const auto * eFast = UnifiedProductionInternalAccess::fastPtr(*enemyMdl); eFast != nullptr)
                    {
                        const auto & eSnap = eFast->snap();
                        built->surplusByIdx = eSnap.siteCaptureSurplusByIdx;
                        built->oneTimeByIdx = eSnap.siteCaptureOneTimeSurplusByIdx;
                        built->ownLossByIdx = eSnap.ownSiteLossSurplusByIdx;
                        built->ownLossOneTimeByIdx = eSnap.ownSiteLossOneTimeSurplusByIdx;
                    }
                    built->mirroredModel = std::move(enemyMdl);
                }
                snap.enemySurplusSnap = std::move(built);
            }
            return snap.enemySurplusSnap;
        }
        UnifiedProductionModel & acquireReusableEnemyWorkerClone(
            const UnifiedProductionInternalAccess::FastCache & workerFast,
            const UnifiedProductionModel & srcModel)
        {
            for (auto & entry : workerFast.reusableEnemyWorkerClones)
            {
                if (entry.srcModel == &srcModel && entry.workerClone != nullptr)
                {
                    UnifiedProductionInternalAccess::resetWorkerSearchCaches(*entry.workerClone);
                    return *entry.workerClone;
                }
            }
            auto cloned = std::make_unique<UnifiedProductionModel>(srcModel.cloneForParallelWorker(true));
            UnifiedProductionModel & ref = *cloned;
            workerFast.reusableEnemyWorkerClones.push_back({&srcModel, std::move(cloned)});
            return ref;
        }

        ProductionPlan evalEnemyPlanViaWorker(
            const UnifiedProductionInternalAccess::FastCache & hostFast,
            const UnifiedProductionModel & mdl, std::span<const TilePoint> sites,
            MilliFunds funds, std::int64_t * liveWorkLeft)
        {
            if (hostFast.isParallelWorker)
            {
                ProductionPlan cached;
                if (UnifiedProductionInternalAccess::tryLookupCachedExactPlan(mdl, sites, funds, liveWorkLeft, cached))
                    return cached;
                return acquireReusableEnemyWorkerClone(hostFast, mdl).planBuilds(sites, funds, {}, liveWorkLeft);
            }
            return mdl.planBuilds(sites, funds, {}, liveWorkLeft);
        }

        MilliFunds evalEnemyMarginalViaWorker(
            const UnifiedProductionInternalAccess::FastCache & hostFast,
            const UnifiedProductionModel & mdl, std::span<const TilePoint> sites,
            MilliFunds funds, std::int64_t * liveWorkLeft, bool * exh)
        {
            if (hostFast.isParallelWorker)
            {
                MilliFunds cached = 0;
                if (UnifiedProductionInternalAccess::tryLookupCachedMarginalOpenSites(
                        mdl, sites, funds, {}, liveWorkLeft, exh, cached))
                {
                    return cached;
                }
                return acquireReusableEnemyWorkerClone(hostFast, mdl).marginalOpenSitesValue(
                    sites, funds, {}, liveWorkLeft, exh);
            }
            return mdl.marginalOpenSitesValue(sites, funds, {}, liveWorkLeft, exh);
        }
    } // namespace

    void UnifiedProductionModel::prewarmForParallelEval(bool includeMirroredEnemy,
                                                        std::int64_t * liveWorkLeft) const
    {
        if (!valid() || !m_fast)
            return;
        for (int sIdx = 0; sIdx < static_cast<int>(m_input.sites.size()); ++sIdx)
        {
            if (m_input.sites[static_cast<std::size_t>(sIdx)].owner != OwnerSign::Ours)
                continue;
            for (const int ti : m_input.sites[static_cast<std::size_t>(sIdx)].buildableTemplateIndices)
            {
                if (ti >= 0 && static_cast<std::size_t>(ti) < m_input.templates.size())
                {
                    ensureSiteTmplPrecomputed(sIdx, ti);
                    ensureDynSiteTmplCombat(sIdx, ti);
                }
            }
        }
        if (!includeMirroredEnemy)
            return;
        const bool hasEnemyBuildable = std::ranges::any_of(m_input.sites, [](const UnifiedProductionSite & s) {
            return s.owner == OwnerSign::Enemy && !s.buildableTemplateIndices.empty();
        });
        if ((m_input.computeEnemySiteSurpluses || hasEnemyBuildable) && !m_input.templates.empty())
            static_cast<void>(ensureEnemySurplusTable(m_input, m_fast->snap(), liveWorkLeft));
    }

    std::optional<MilliFunds> UnifiedProductionModel::enemyProjectedDawnFunds() const
    {
        if (const auto finance = observedEnemyDawnFinance(m_input))
            return finance->openingFunds;
        return std::nullopt;
    }

    MilliFunds UnifiedProductionModel::enemySpendableFunds() const
    {
        if (const auto projected = enemyProjectedDawnFunds())
            return *projected;
        MilliFunds best = 0;
        for (const auto & s : m_input.sites)
        {
            if (s.owner == OwnerSign::Enemy)
                best = std::max({best, s.ownerLiquidFunds, s.ownerAvailableFunds, s.ownerIncome});
        }
        return best;
    }

    ProductionPlan UnifiedProductionModel::enemyPlanBuilds(
        std::span<const TilePoint> openEnemySites, MilliFunds spendableFunds, std::int64_t * liveWorkLeft) const
    {
        ProductionPlan empty;
        empty.remainingFunds = std::max<MilliFunds>(0, spendableFunds);
        if (openEnemySites.empty() || !valid())
            return empty;
        const bool hasEnemyBuildable = !m_input.templates.empty() &&
            std::ranges::any_of(m_input.sites, [](const UnifiedProductionSite & s) {
                return s.owner == OwnerSign::Enemy && !s.buildableTemplateIndices.empty();
            });
        if (hasEnemyBuildable && m_fast)
        {
            const auto tbl = ensureEnemySurplusTable(m_input, m_fast->snap(), liveWorkLeft);
            if (tbl && tbl->enemyModelsByOwner.size() >= 2)
            {
                std::optional<std::int32_t> commonOwner;
                bool mixed = false;
                for (const TilePoint os : openEnemySites)
                {
                    const auto oid = enemySiteOwnerIdAt(m_input, os);
                    if (!oid || (commonOwner && *commonOwner != *oid))
                    {
                        mixed = true;
                        break;
                    }
                    commonOwner = oid;
                }
                if (!mixed && commonOwner)
                {
                    for (const auto & [oid, mdl] : tbl->enemyModelsByOwner)
                    {
                        if (oid == *commonOwner && mdl && mdl->valid())
                        {
                            const MilliFunds effFunds = spendableFunds >= 0 ? spendableFunds : mdl->currentFunds();
                            return evalEnemyPlanViaWorker(*m_fast, *mdl, openEnemySites, effFunds, liveWorkLeft);
                        }
                    }
                }
            }
            if (tbl && tbl->mirroredModel && tbl->mirroredModel->valid())
            {
                const MilliFunds effFunds = spendableFunds >= 0 ? spendableFunds : tbl->mirroredModel->currentFunds();
                return evalEnemyPlanViaWorker(*m_fast, *tbl->mirroredModel, openEnemySites, effFunds, liveWorkLeft);
            }
        }
        return empty;
    }

    MilliFunds UnifiedProductionModel::enemyMarginalOpenSitesValue(
        std::span<const TilePoint> openEnemySites, MilliFunds spendableFunds, std::int64_t * liveWorkLeft,
        bool * budgetExhausted) const
    {
        if (budgetExhausted != nullptr)
            *budgetExhausted = false;
        if (openEnemySites.empty() || !valid())
            return 0;
        const bool hasEnemyBuildable = !m_input.templates.empty() &&
            std::ranges::any_of(m_input.sites, [](const UnifiedProductionSite & s) {
                return s.owner == OwnerSign::Enemy && !s.buildableTemplateIndices.empty();
            });
        if (hasEnemyBuildable && m_fast)
        {
            const auto tbl = ensureEnemySurplusTable(m_input, m_fast->snap(), liveWorkLeft);
            if (tbl && tbl->enemyModelsByOwner.size() >= 2)
            {
                if (spendableFunds == 0)
                    return 0;
                // Partition 3+ player enemy sites by owner so distinct FFA enemies never pool funds or share transports.
                MilliFunds sum = 0;
                std::vector<TilePoint> ownerSites;
                ownerSites.reserve(openEnemySites.size());
                for (const auto & [oid, mdl] : tbl->enemyModelsByOwner)
                {
                    if (!mdl || !mdl->valid())
                        continue;
                    ownerSites.clear();
                    for (const TilePoint os : openEnemySites)
                    {
                        const auto siteOid = enemySiteOwnerIdAt(m_input, os);
                        if (siteOid && *siteOid == oid)
                            ownerSites.push_back(os);
                    }
                    if (ownerSites.empty())
                        continue;
                    bool ownerExh = false;
                    checkedAdd(sum, evalEnemyMarginalViaWorker(
                        *m_fast, *mdl, ownerSites, mdl->currentFunds(), liveWorkLeft, &ownerExh));
                    if (ownerExh && budgetExhausted != nullptr)
                        *budgetExhausted = true;
                }
                for (const TilePoint os : openEnemySites)
                {
                    const auto siteOid = enemySiteOwnerIdAt(m_input, os);
                    const bool covered = siteOid && std::ranges::any_of(
                        tbl->enemyModelsByOwner,
                        [&](const auto & entry) { return entry.first == *siteOid && entry.second && entry.second->valid(); });
                    if (!covered)
                        checkedAdd(sum, enemySiteBlockDenial(os));
                }
                return sum;
            }
            if (tbl && tbl->mirroredModel && tbl->mirroredModel->valid())
            {
                const MilliFunds effFunds = spendableFunds >= 0 ? spendableFunds : tbl->mirroredModel->currentFunds();
                return evalEnemyMarginalViaWorker(
                    *m_fast, *tbl->mirroredModel, openEnemySites, effFunds, liveWorkLeft, budgetExhausted);
            }
        }
        MilliFunds sum = 0;
        for (const TilePoint os : openEnemySites)
            checkedAdd(sum, enemySiteBlockDenial(os));
        return sum;
    }

    MilliFunds UnifiedProductionModel::enemySiteProductionLoss(TilePoint enemyTile, std::int32_t captureTurn,
                                                               std::int32_t horizon) const
    {
        if (!valid() || captureTurn < 0 || captureTurn >= horizon - 1 || !m_fast || !m_input.computeEnemySiteSurpluses)
            return 0;
        int siteIdx = -1;
        for (int i = 0; i < static_cast<int>(m_input.sites.size()); ++i)
        {
            const auto & s = m_input.sites[static_cast<std::size_t>(i)];
            if (s.tile == enemyTile && s.owner == OwnerSign::Enemy)
            {
                siteIdx = i;
                break;
            }
        }
        if (siteIdx < 0)
            return 0;
        const auto tbl = ensureEnemySurplusTable(m_input, m_fast->snap());
        if (!tbl || static_cast<std::size_t>(siteIdx) >= tbl->ownLossByIdx.size())
            return 0;
        const MilliFunds surplus = tbl->ownLossByIdx[static_cast<std::size_t>(siteIdx)];
        const MilliFunds oneTime = static_cast<std::size_t>(siteIdx) < tbl->ownLossOneTimeByIdx.size()
            ? tbl->ownLossOneTimeByIdx[static_cast<std::size_t>(siteIdx)] : 0;
        return scaleSiteSurplusWaves(surplus, oneTime, captureTurn, horizon);
    }

    MilliFunds UnifiedProductionModel::siteCaptureProductionSurplus(TilePoint siteTile, std::int32_t captureTurn,
                                        std::int32_t horizon, TeamSide side) const
    {
        if (!valid() || captureTurn < 0 || captureTurn >= horizon - 1 || !m_fast)
            return 0;
        const OwnerSign excludedOwner = (side == TeamSide::Enemy) ? OwnerSign::Enemy : OwnerSign::Ours;
        int siteIdx = -1;
        if (side == TeamSide::Own && !m_fast->tileToNonOwnSite.empty() &&
            siteTile.x >= 0 && siteTile.x < m_input.width &&
            siteTile.y >= 0 && siteTile.y < m_input.height)
        {
            const std::size_t cell =
                static_cast<std::size_t>(siteTile.y) * static_cast<std::size_t>(m_input.width) +
                static_cast<std::size_t>(siteTile.x);
            siteIdx = m_fast->tileToNonOwnSite[cell];
        }
        else
        {
            for (int i = 0; i < static_cast<int>(m_input.sites.size()); ++i)
            {
                const auto & s = m_input.sites[static_cast<std::size_t>(i)];
                if (s.tile == siteTile && s.owner != excludedOwner)
                {
                    siteIdx = i;
                    break;
                }
            }
        }
        if (siteIdx < 0)
            return 0;
        const auto & snap = m_fast->snap();
        MilliFunds surplus = 0;
        MilliFunds oneTime = 0;
        if (side == TeamSide::Enemy)
        {
            if (!m_input.computeEnemySiteSurpluses)
                return 0;
            const auto tbl = ensureEnemySurplusTable(m_input, snap);
            if (!tbl || static_cast<std::size_t>(siteIdx) >= tbl->surplusByIdx.size())
                return 0;
            surplus = tbl->surplusByIdx[static_cast<std::size_t>(siteIdx)];
            oneTime = static_cast<std::size_t>(siteIdx) < tbl->oneTimeByIdx.size()
                ? tbl->oneTimeByIdx[static_cast<std::size_t>(siteIdx)] : 0;
        }
        else
        {
            if (static_cast<std::size_t>(siteIdx) >= snap.siteCaptureSurplusByIdx.size())
                return 0;
            surplus = snap.siteCaptureSurplusByIdx[static_cast<std::size_t>(siteIdx)];
            oneTime = (static_cast<std::size_t>(siteIdx) < snap.siteCaptureOneTimeSurplusByIdx.size())
                ? snap.siteCaptureOneTimeSurplusByIdx[static_cast<std::size_t>(siteIdx)] : 0;
        }
        return scaleSiteSurplusWaves(surplus, oneTime, captureTurn, horizon);
    }

    MilliFunds UnifiedProductionModel::combatBonusCaptureValue(TilePoint tile, std::int32_t ownTurn,
                                                               std::int32_t horizon, bool forEnemy,
                                                               bool includeOneShotAndHq) const
    {
        if (!valid() || ownTurn < 0 || ownTurn >= horizon)
            return 0;
        int propIdx = -1;
        if (m_fast && !m_fast->tileToProp.empty() &&
            tile.x >= 0 && tile.x < m_input.width && tile.y >= 0 && tile.y < m_input.height)
        {
            const std::size_t cell =
                static_cast<std::size_t>(tile.y) * static_cast<std::size_t>(m_input.width) +
                static_cast<std::size_t>(tile.x);
            propIdx = m_fast->tileToProp[cell];
        }
        else
        {
            for (int i = 0; i < static_cast<int>(m_input.properties.size()); ++i)
            {
                if (m_input.properties[static_cast<std::size_t>(i)].tile == tile)
                {
                    propIdx = i;
                    break;
                }
            }
        }
        if (propIdx < 0)
            return 0;
        const auto & prop = m_input.properties[static_cast<std::size_t>(propIdx)];
        const std::int32_t remTurns = std::max<std::int32_t>(0, horizon - ownTurn);
        const std::int32_t denomH = std::max<std::int32_t>(1, horizon);
        const MilliFunds propStake = forEnemy ? prop.enemyCaptureLossValue : prop.hqEliminationValue;
        MilliFunds hqGain = 0;
        if (includeOneShotAndHq && propStake > 0)
            hqGain = (propStake * remTurns) / denomH;
        MilliFunds oneShotGain = 0;
        if (includeOneShotAndHq && prop.oneShotStrategicSwing > 0)
            oneShotGain = (prop.oneShotStrategicSwing * remTurns) / denomH;
        const std::int32_t bonusPct =
            std::max<std::int32_t>(0, prop.offensiveBonus) +
            std::max<std::int32_t>(0, prop.defensiveBonus);
        if (bonusPct <= 0)
            return hqGain + oneShotGain;
        const double bonusFrac = static_cast<double>(bonusPct) / UNIFIED_PROD_PERCENT_SCALE;
        if (forEnemy)
        {
            const MilliFunds enemyGain = auraCaptureSideValue(
                m_input.totalEnemyCombatCapital, m_input.enemyFutureCombatCapByTurn, bonusFrac, ownTurn, horizon);
            MilliFunds ourLoss = 0;
            if (prop.owner == OwnerSign::Ours)
            {
                ourLoss = auraCaptureSideValue(
                    m_input.totalFriendlyCombatCapital, m_input.futureCombatCapByTurn, bonusFrac, ownTurn, horizon);
            }
            return hqGain + oneShotGain + enemyGain + ourLoss;
        }
        const MilliFunds ourGain = auraCaptureSideValue(
            m_input.totalFriendlyCombatCapital, m_input.futureCombatCapByTurn, bonusFrac, ownTurn, horizon);
        MilliFunds enemySwing = 0;
        if (prop.owner == OwnerSign::Enemy)
        {
            enemySwing = auraCaptureSideValue(
                m_input.totalEnemyCombatCapital, m_input.enemyFutureCombatCapByTurn, bonusFrac, ownTurn, horizon);
        }
        return hqGain + oneShotGain + ourGain + enemySwing;
    }

    std::vector<std::pair<TilePoint, OwnerSign>> UnifiedProductionModel::strategicCaptureTiles() const
    {
        std::vector<std::pair<TilePoint, OwnerSign>> out;
        for (const auto & prop : m_input.properties)
        {
            const bool hasCombatBonus = prop.hqEliminationValue > 0 || prop.enemyCaptureLossValue > 0 ||
                prop.oneShotStrategicSwing > 0 || prop.offensiveBonus > 0 || prop.defensiveBonus > 0;
            const bool hasProdSurplus = siteCaptureProductionSurplus(prop.tile, 0, m_input.horizonTurns) > 0;
            if (hasCombatBonus || hasProdSurplus)
                out.emplace_back(prop.tile, prop.owner);
        }
        return out;
    }

    double UnifiedProductionModel::combatDefenseFactor(double defNoTerrainPct, std::int32_t defStars, double defenderHp,
                                                       bool bypassesTerrain, bool useAw4,
                                                       double defensePerStarPct, bool hpDefenseReduction)
    {
        const double hpFrac = hpDefenseReduction
            ? (std::clamp(defenderHp, 0.0, UNIFIED_PROD_FULL_HP) / UNIFIED_PROD_FULL_HP)
            : 1.0;
        const double terrPct = (!bypassesTerrain && defStars > 0)
            ? (static_cast<double>(defStars) * defensePerStarPct * hpFrac)
            : 0.0;
        const double totalDef = std::max(1.0, UNIFIED_PROD_PERCENT_SCALE + defNoTerrainPct + terrPct);
        if (useAw4)
            return UNIFIED_PROD_PERCENT_SCALE / totalDef;
        const double rawAw13 = (2.0 * UNIFIED_PROD_PERCENT_SCALE - totalDef) / UNIFIED_PROD_PERCENT_SCALE;
        const double floorFactor = defNoTerrainPct > 0.0 ? 0.0 : UNIFIED_PROD_MIN_DEFENSE_FACTOR;
        return std::max(floorFactor, rawAw13);
    }

    double UnifiedProductionModel::defenderTerrainFactor(const ProductionEnemyUnit & enemy, double defenderHp,
                                                         bool useAw4, double defensePerStarPct,
                                                         bool hpDefenseReduction)
    {
        return combatDefenseFactor(
            enemy.defenseBonusPct, enemy.defenseStars, defenderHp, enemy.bypassesGroundScreen,
            useAw4, defensePerStarPct, hpDefenseReduction);
    }

    double UnifiedProductionModel::firstStrikeNetTrade(const ProductionUnitTemplate & unit, const ProductionEnemyUnit & enemy,
                                  double baseDmg, double returnDmg, std::int32_t fireDist,
                                  bool useAw4, double defensePerStarPct, bool hpDefenseReduction)
    {
        if (baseDmg <= 0.0 || enemy.hp <= 0.0)
            return 0.0;
        const double eDefFactor = combatDefenseFactor(
            enemy.defenseBonusPct, 0, enemy.hp, true, useAw4, defensePerStarPct, hpDefenseReduction);
        const double dealtHp = std::min(enemy.hp, (baseDmg * eDefFactor) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
        const double afterEnemyHp = std::max(0.0, enemy.hp - dealtHp);
        const double enemyCapLoss =
            (static_cast<double>(enemy.replacementCost) * dealtHp) / UNIFIED_PROD_FULL_HP;
        double ourCounterLoss = 0.0;
        if (canDefenderCounter(fireDist, enemy.minRange, enemy.maxRange, enemy.canCounterOnRangeAttacks) &&
            afterEnemyHp > 0.0 && returnDmg > 0.0)
        {
            const double ourDefFactor = combatDefenseFactor(
                unit.defenseBonusPct, 0, UNIFIED_PROD_FULL_HP, true, useAw4, defensePerStarPct, hpDefenseReduction);
            const double scaledRet = returnDmg * (afterEnemyHp / UNIFIED_PROD_FULL_HP) * ourDefFactor;
            const double retHp = std::min(UNIFIED_PROD_FULL_HP, scaledRet / UNIFIED_PROD_HP_PERCENT_PER_STEP);
            ourCounterLoss = (static_cast<double>(unit.cost) * retHp) / UNIFIED_PROD_FULL_HP;
        }
        return std::max(0.0, enemyCapLoss - ourCounterLoss);
    }

    double UnifiedProductionModel::enemyFirstStrikeNetThreat(const ProductionUnitTemplate & unit, const ProductionEnemyUnit & enemy,
                                        double enemyStrikeDmg, double ourCounterDmg,
                                        std::int32_t fireDist, bool useAw4,
                                        double defensePerStarPct, bool hpDefenseReduction)
    {
        return inlineEnemyFirstStrikeNetThreat(
            unit, enemy, enemy.hp, enemyStrikeDmg, ourCounterDmg, fireDist,
            useAw4, defensePerStarPct, hpDefenseReduction);
    }

    std::shared_ptr<const UnifiedProductionModel::FastCache::SitePriceIndex>
    UnifiedProductionModel::FastCache::buildSitePriceIndex(const ProductionModelInput & input)
    {
        auto index = std::make_shared<SitePriceIndex>(input.sites.size());
        for (std::size_t siteIndex = 0; siteIndex < input.sites.size(); ++siteIndex)
        {
            const auto & site = input.sites[siteIndex];
            const auto & buildable = site.buildableTemplateIndices;
            if (buildable.empty())
                continue;
            auto & row = (*index)[siteIndex];
            auto & prices = row.overrides;
            const auto indexOverrides = [&](std::span<const MilliFunds> overrides,
                                            MilliFunds SiteTemplatePrice::* value) {
                if (overrides.size() != buildable.size())
                    return;
                for (std::size_t choice = 0; choice < buildable.size(); ++choice)
                {
                    const int templateIndex = buildable[choice];
                    const MilliFunds overrideCost = overrides[choice];
                    if (templateIndex < 0 || static_cast<std::size_t>(templateIndex) >= input.templates.size() ||
                        overrideCost <= 0)
                        continue;
                    if (prices.empty())
                        prices.resize(input.templates.size());
                    auto & entry = prices[static_cast<std::size_t>(templateIndex)].*value;
                    // Older/modded data may list a template more than once. The first positive override wins.
                    if (entry == 0)
                        entry = overrideCost;
                }
            };
            indexOverrides(site.buildableTemplateCosts, &SiteTemplatePrice::today);
            indexOverrides(site.buildableTemplateFutureCosts.empty()
                               ? site.buildableTemplateCosts : site.buildableTemplateFutureCosts,
                           &SiteTemplatePrice::future);
            for (const int templateIndex : buildable)
            {
                if (templateIndex < 0 || static_cast<std::size_t>(templateIndex) >= input.templates.size())
                    continue;
                const auto ti = static_cast<std::size_t>(templateIndex);
                const auto & tmpl = input.templates[ti];
                const MilliFunds overrideCost = prices.empty() ? 0 : prices[ti].future;
                const MilliFunds cost = overrideCost > 0 ? overrideCost :
                    (tmpl.futureCost > 0 ? tmpl.futureCost : tmpl.cost);
                row.maxFutureBuildCost = std::max(row.maxFutureBuildCost, cost);
            }
        }
        return index;
    }

    MilliFunds UnifiedProductionModel::templateCostFor(int siteIdx, int tmplIdx, std::int32_t spawnTurn) const
    {
        if (tmplIdx < 0 || static_cast<std::size_t>(tmplIdx) >= m_input.templates.size())
            return 0;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        if (siteIdx >= 0 && static_cast<std::size_t>(siteIdx) < m_input.sites.size())
        {
            const auto siteIndex = static_cast<std::size_t>(siteIdx);
            if (m_fast != nullptr && m_fast->sitePrices != nullptr)
            {
                const auto & prices = (*m_fast->sitePrices)[siteIndex].overrides;
                if (!prices.empty())
                {
                    const auto & price = prices[static_cast<std::size_t>(tmplIdx)];
                    const MilliFunds overrideCost = spawnTurn > 0 ? price.future : price.today;
                    if (overrideCost > 0)
                        return overrideCost;
                }
            }
            else
            {
                const auto & site = m_input.sites[siteIndex];
                const auto & costVec = (spawnTurn > 0 && !site.buildableTemplateFutureCosts.empty())
                    ? site.buildableTemplateFutureCosts : site.buildableTemplateCosts;
                if (costVec.size() == site.buildableTemplateIndices.size())
                {
                    for (std::size_t bi = 0; bi < site.buildableTemplateIndices.size(); ++bi)
                    {
                        if (site.buildableTemplateIndices[bi] == tmplIdx && costVec[bi] > 0)
                            return costVec[bi];
                    }
                }
            }
        }
        if (spawnTurn > 0 && tmpl.futureCost > 0)
            return tmpl.futureCost;
        return tmpl.cost;
    }

    std::int32_t UnifiedProductionModel::templateMovePointsFor(int tmplIdx, std::int32_t spawnTurn) const
    {
        if (tmplIdx < 0 || static_cast<std::size_t>(tmplIdx) >= m_input.templates.size())
            return 0;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        if (spawnTurn > 0 && tmpl.futureMovementPoints > 0)
            return tmpl.futureMovementPoints;
        return tmpl.movementPoints;
    }

    std::int32_t UnifiedProductionModel::siteDefenseStarsFor(int siteIdx, int tmplIdx) const
    {
        if (siteIdx < 0 || static_cast<std::size_t>(siteIdx) >= m_input.sites.size())
            return 0;
        const auto & site = m_input.sites[static_cast<std::size_t>(siteIdx)];
        if (site.buildableTemplateDefenseStars.size() == site.buildableTemplateIndices.size())
        {
            for (std::size_t bi = 0; bi < site.buildableTemplateIndices.size(); ++bi)
            {
                if (site.buildableTemplateIndices[bi] == tmplIdx)
                    return site.buildableTemplateDefenseStars[bi];
            }
        }
        return site.defenseStars;
    }

    std::pair<std::int32_t, std::int32_t> UnifiedProductionModel::templateRangeAt(
        const ProductionUnitTemplate & tmpl, TilePoint sq) const
    {
        const std::int32_t baseMin = std::max<std::int32_t>(1, tmpl.minRange);
        const std::int32_t baseMax = std::max(baseMin, tmpl.maxRange);
        if (tmpl.tileMaxRange.empty() || sq.x < 0 || sq.x >= m_input.width || sq.y < 0 || sq.y >= m_input.height)
            return {baseMin, baseMax};
        const std::size_t idx =
            static_cast<std::size_t>(sq.y) * static_cast<std::size_t>(m_input.width) +
            static_cast<std::size_t>(sq.x);
        if (idx >= tmpl.tileMaxRange.size())
            return {baseMin, baseMax};
        const std::int32_t rMin = idx < tmpl.tileMinRange.size()
            ? std::max<std::int32_t>(1, static_cast<std::int32_t>(tmpl.tileMinRange[idx]))
            : baseMin;
        const std::int32_t rMax = std::max(rMin, static_cast<std::int32_t>(tmpl.tileMaxRange[idx]));
        return {rMin, rMax};
    }

    double UnifiedProductionModel::modelDefenderFactor(const ProductionEnemyUnit & enemy, double defenderHp) const
    {
        return defenderTerrainFactor(
            enemy, defenderHp, m_input.useAdvanceWars4DamageFormula,
            m_input.terrainDefensePerStarPct, m_input.hpDefenseReduction);
    }

    double UnifiedProductionModel::modelUnitDefenseFactor(
        const ProductionUnitTemplate & tmpl, std::int32_t defStars, double defenderHp) const
    {
        return combatDefenseFactor(
            tmpl.defenseBonusPct, defStars, defenderHp, tmpl.bypassesGroundDefense,
            m_input.useAdvanceWars4DamageFormula, m_input.terrainDefensePerStarPct,
            m_input.hpDefenseReduction);
    }

    double UnifiedProductionModel::modelFirstStrikeNetTrade(
        const ProductionUnitTemplate & unit, const ProductionEnemyUnit & enemy,
        double baseDmg, double returnDmg, std::int32_t fireDist) const
    {
        return firstStrikeNetTrade(
            unit, enemy, baseDmg, returnDmg, fireDist, m_input.useAdvanceWars4DamageFormula,
            m_input.terrainDefensePerStarPct, m_input.hpDefenseReduction);
    }

    double UnifiedProductionModel::modelEnemyFirstStrikeNetThreat(
        const ProductionUnitTemplate & unit, const ProductionEnemyUnit & enemy,
        double enemyStrikeDmg, double ourCounterDmg, std::int32_t fireDist) const
    {
        return enemyFirstStrikeNetThreat(
            unit, enemy, enemyStrikeDmg, ourCounterDmg, fireDist, m_input.useAdvanceWars4DamageFormula,
            m_input.terrainDefensePerStarPct, m_input.hpDefenseReduction);
    }


    void UnifiedProductionModel::rebuildPropStreamTable(std::int32_t horizonTurns)
    {
        if (!m_fast || horizonTurns <= 0)
            return;
        auto & snap = m_fast->editSnap();
        const std::size_t propCount = m_input.properties.size();
        snap.propStreamHorizon = horizonTurns;
        snap.propStreamByTurn.assign(propCount * static_cast<std::size_t>(horizonTurns), 0);
        for (std::size_t pi = 0; pi < propCount; ++pi)
        {
            const auto & prop = m_input.properties[pi];
            if (prop.blocked)
                continue;
            const MilliFunds swingPerTurn = propertyIncomeSwingPerTurn(prop);
            for (std::int32_t t = 0; t < horizonTurns; ++t)
            {
                MilliFunds total = scalePaybackToRelevanceHorizon(
                    swingPerTurn * static_cast<MilliFunds>(horizonTurns - t), horizonTurns);
                if (prop.hqEliminationValue > 0 || prop.enemyCaptureLossValue > 0 ||
                    prop.oneShotStrategicSwing > 0 || prop.offensiveBonus > 0 || prop.defensiveBonus > 0)
                {
                    total += combatBonusCaptureValue(prop.tile, t, horizonTurns);
                    if (prop.owner == OwnerSign::Neutral && prop.enemyCapperTurn < horizonTurns && t <= prop.enemyCapperTurn)
                    {
                        total += combatBonusCaptureValue(
                            prop.tile, prop.enemyCapperTurn, horizonTurns, true, !prop.singleTurnStepActivate);
                    }
                }
                total += siteCaptureProductionSurplus(prop.tile, t, horizonTurns);
                snap.propStreamByTurn[pi * static_cast<std::size_t>(horizonTurns) + static_cast<std::size_t>(t)] = total;
            }
        }
    }

    std::pair<std::int32_t, TilePoint> UnifiedProductionModel::findBestEnemyApproachSquare(
        TilePoint origin, TilePoint enemyTile, const ProductionUnitTemplate & tmpl,
        const std::vector<std::int32_t> & fwd, const std::vector<std::int32_t> * tsPtr,
        bool originEnterable, std::int32_t minR, std::int32_t maxR,
        bool hasSpatialRange, std::int32_t scanMaxR) const
    {
        EnemyApproachScanBest best;
        if (!hasSpatialRange && minR == 1 && maxR == 1)
        {
            static constexpr TilePoint MELEE_DIRS[] = {{0, -1}, {-1, 0}, {1, 0}, {0, 1}};
            for (const TilePoint d : MELEE_DIRS)
            {
                const int x = enemyTile.x + d.x;
                const int y = enemyTile.y + d.y;
                if (x >= 0 && x < m_input.width && y >= 0 && y < m_input.height)
                {
                    visitApproachCell(
                        x, y, m_input.width, origin, tmpl.movementPoints, originEnterable, fwd, tsPtr, best);
                }
            }
        }
        else
        {
            const int x0 = std::max(0, enemyTile.x - scanMaxR);
            const int x1 = std::min(m_input.width - 1, enemyTile.x + scanMaxR);
            const int y0 = std::max(0, enemyTile.y - scanMaxR);
            const int y1 = std::min(m_input.height - 1, enemyTile.y + scanMaxR);
            for (int y = y0; y <= y1; ++y)
            {
                for (int x = x0; x <= x1; ++x)
                {
                    const int d = manhattanDistance({x, y}, enemyTile);
                    const auto [sqMinR, sqMaxR] = hasSpatialRange ? templateRangeAt(tmpl, {x, y}) : std::pair{minR, maxR};
                    if (d >= sqMinR && d <= sqMaxR)
                    {
                        visitApproachCell(
                            x, y, m_input.width, origin, tmpl.movementPoints, originEnterable, fwd, tsPtr, best);
                    }
                }
            }
        }
        return {best.bestMoveTurns, best.bestTile};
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
        if (m_fast && siteIdx >= 0 && static_cast<std::size_t>(siteIdx) < m_fast->siteBuildsOnlyAir.size())
            return m_fast->siteBuildsOnlyAir[static_cast<std::size_t>(siteIdx)] != 0;
        const auto & site = m_input.sites[static_cast<std::size_t>(siteIdx)];
        bool any = false;
        for (const int ti : site.buildableTemplateIndices)
        {
            if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                continue;
            any = true;
            const auto & t = m_input.templates[static_cast<std::size_t>(ti)];
            if (!isAirUnitType(t.unitType, t.bypassesGroundDefense))
                return false;
        }
        return any;
    }

    std::int32_t UnifiedProductionModel::siteMinArrival(int siteIdx) const
    {
        if (m_fast && siteIdx >= 0 && static_cast<std::size_t>(siteIdx) < m_fast->siteMinArrival.size())
            return m_fast->siteMinArrival[static_cast<std::size_t>(siteIdx)];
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
        if (m_fast && siteIdx >= 0 && static_cast<std::size_t>(siteIdx) < m_fast->snap().siteMinCaptureArrival.size())
            return m_fast->snap().siteMinCaptureArrival[static_cast<std::size_t>(siteIdx)];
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
                const std::int32_t ownTurn = std::max<std::int32_t>(1, mv) + (prop.singleTurnStepActivate ? 0 : capTurns);
                if (ownTurn < prop.claimedTurn && ownTurn < m_input.horizonTurns && ownTurn < best)
                    best = ownTurn;
            }
        }
        return best;
    }

    std::vector<std::int32_t> UnifiedProductionModel::buildClaimedTurns(std::span<const std::int32_t> overrideTurns) const
    {
        const std::int32_t maxClaim = m_input.horizonTurns;
        std::vector<std::int32_t> claimed(m_input.properties.size(), maxClaim);
        const bool useLiveTransportClaims = m_fast && m_fast->snap().transportTablesReady;
        for (std::size_t i = 0; i < m_input.properties.size(); ++i)
        {
            std::int32_t c = (i < overrideTurns.size()) ? overrideTurns[i] : m_input.properties[i].claimedTurn;
            if (c >= m_input.horizonTurns)
                c = maxClaim;
            if (useLiveTransportClaims && i < m_fast->snap().liveTransportClaimTurns.size())
                c = std::min(c, m_fast->snap().liveTransportClaimTurns[i]);
            claimed[i] = c;
        }
        return claimed;
    }

    std::vector<double> UnifiedProductionModel::buildInitialCoverage() const
    {
        std::vector<double> cov(m_input.enemies.size(), 0.0);
        for (std::size_t i = 0; i < m_input.enemies.size(); ++i)
            cov[i] = std::clamp(m_input.enemies[i].initialFriendlyCoverage, 0.0, 1.0);
        return cov;
    }

    double UnifiedProductionModel::enemyRemainingShare(const ProductionEnemyUnit & enemy, double cov)
    {
        (void)enemy;
        // Conserves unit HP linearly across concurrent friendly attacks (zero 25% ghost HP at cov = 1).
        return std::max(0.0, 1.0 - std::max(0.0, cov));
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
        if (m_fast && m_fast->relaxPaidFerryPassengerCollisions && wave >= 0 &&
            static_cast<std::size_t>(wave) < m_fast->paidFerryRelaxedExtraIncomeByWave.size())
            inc += m_fast->paidFerryRelaxedExtraIncomeByWave[static_cast<std::size_t>(wave)];
        return inc;
    }

    UnifiedProductionModel::ProductionSearchState UnifiedProductionModel::searchStateFromOutcome(
        const GreedyTurnOutcome & s, int siteIdx, const ProductionFerryWork * ferryWork) const
    {
        ProductionSearchState out;
        out.ferryWork = ferryWork;
        out.coverage = s.coverage;
        out.claimedTurns = s.claims;
        out.directCapital = s.directCapital;
        out.directVehicles = s.directVehicles;
        out.combatCount = s.combatCount;
        out.screens = s.screens;
        out.indirectCount = s.indirectCount;
        out.capperCount = s.capperCount;
        out.threatStopTurns = s.threatStopTurns;
        out.coveredRelief = s.coveredRelief;
        out.navalState = &s.naval;
        out.combatTransportSlots = s.combatTransportSlots;
        out.supportReservationMask = &s.supportReservationMask;
        out.frontBoughtCap = (m_fast && siteIdx >= 0)
            ? ProdInternal::frontBoughtCapAt(m_fast->snap().siteFrontComp, siteIdx, s.frontBoughtCap)
            : 0;
        out.boughtCapperTransportSlots = s.boughtCapperTransportSlots;
        out.absorbedE0StrikerMask = &s.absorbedE0StrikerMask;
        out.boughtTotalCapperTransportSlots = s.boughtTotalCapperTransportSlots;
        out.boughtCombatTransportSlots = s.boughtCombatTransportSlots;
        out.boughtCombatTrSiteMask = &s.boughtCombatTrSiteMask;
        out.capperFerrySeatState = &s.capperFerrySeatState;
        out.ferryBoardings = s.ferryBoardings;
        out.boughtDeterrents = s.boughtDeterrents;
        out.optimisticNoOtherEnemyCounter = s.optimisticNoOtherEnemyCounter;
        return out;
    }

    void UnifiedProductionInternalAccess::resetWorkerSearchCaches(UnifiedProductionModel & worker)
    {
        if (!worker.m_fast)
            return;
        worker.m_fast->tomorrowCache.clear();
        worker.m_fast->tomorrowSiteArena.clear();
        worker.m_fast->tomorrowQcovArena.clear();
        worker.m_fast->tomorrowClaimsArena.clear();
        worker.m_fast->tomorrowStopArena.clear();
        worker.m_fast->tomorrowFrontCapArena.clear();
        worker.m_fast->clearSubtreeCaches();
        worker.m_fast->carryoverLpCache.clear();
        worker.m_fast->carryRootQuotes.clear();
        worker.m_fast->carryCoverageReads.clear();
        worker.m_fast->carrySiteArena.clear();
        worker.m_fast->carryCovArena.clear();
        worker.m_fast->carryClaimsArena.clear();
        worker.m_fast->carryStopArena.clear();
        worker.m_fast->carryFrontCapArena.clear();
        worker.m_fast->exactSubsetPlanCache.clear();
        worker.m_fast->exactSubsetSupersetBuckets.clear();
        worker.m_fast->greedyMemo.clear();
        worker.m_fast->greedyMemoSiteArena.clear();
        worker.m_fast->greedyMemoCovArena.clear();
        worker.m_fast->greedyMemoClaimsArena.clear();
        worker.m_fast->greedyMemoStopArena.clear();
        worker.m_fast->greedyMemoFrontCapArena.clear();
        worker.m_fast->paidFerryPassengerLoadCache.clear();
    }

} // namespace Coordinator