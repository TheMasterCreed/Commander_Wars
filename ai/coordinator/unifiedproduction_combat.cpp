#include "ai/coordinator/unifiedproduction_internal.h"

namespace Coordinator
{
    namespace
    {
        using Access = UnifiedProductionInternalAccess;
        using FastCache = Access::FastCache;
        using CombatEvalResult = Access::CombatEvalResult;
        using NavalState = Access::NavalState;
        using ProductionSearchState = Access::ProductionSearchState;

        bool cellOnLandmass(const ProductionModelInput & input, const std::vector<std::int32_t> & exactFwd,
                            const std::vector<std::int32_t> * footFwd, TilePoint p) noexcept
        {
            if (p.x < 0 || p.x >= input.width || p.y < 0 || p.y >= input.height)
                return false;
            const std::size_t idx =
                static_cast<std::size_t>(p.y) * static_cast<std::size_t>(input.width) +
                static_cast<std::size_t>(p.x);
            if (idx < exactFwd.size() && exactFwd[idx] < std::numeric_limits<std::int32_t>::max())
                return true;
            if (footFwd != nullptr && idx < footFwd->size() &&
                (*footFwd)[idx] < std::numeric_limits<std::int32_t>::max())
            {
                return true;
            }
            if (footFwd == nullptr)
            {
                static constexpr TilePoint ADJ_DIRS[] = {{0, -1}, {-1, 0}, {1, 0}, {0, 1}};
                for (const TilePoint d : ADJ_DIRS)
                {
                    const int nx = p.x + d.x;
                    const int ny = p.y + d.y;
                    if (nx < 0 || nx >= input.width || ny < 0 || ny >= input.height)
                        continue;
                    const std::size_t nIdx =
                        static_cast<std::size_t>(ny) * static_cast<std::size_t>(input.width) +
                        static_cast<std::size_t>(nx);
                    if (nIdx < exactFwd.size() && exactFwd[nIdx] < std::numeric_limits<std::int32_t>::max())
                        return true;
                }
            }
            return false;
        }

        void computeMaroonedLandmassBounds(const UnifiedProductionModel & model, int siteIdx,
                                         const ProductionUnitTemplate & tmpl,
                                         const std::vector<std::int32_t> * exactFwd,
                                         bool & outMarooned, std::int32_t & landMinX,
                                         std::int32_t & landMaxX, std::int32_t & landMinY,
                                         std::int32_t & landMaxY)
        {
            const auto & input = Access::input(model);
            outMarooned = false;
            landMinX = input.width;
            landMaxX = -1;
            landMinY = input.height;
            landMaxY = -1;
            const bool isGroundCombatTmpl = ProdInternal::isGroundDomainUnit(tmpl.unitType, tmpl.bypassesGroundDefense);
            if (!isGroundCombatTmpl || exactFwd == nullptr || exactFwd->empty() ||
                input.width <= 0 || input.height <= 0)
            {
                return;
            }
            const std::size_t gridCount = input.grids.size();
            const std::vector<std::int32_t> * footFwd = nullptr;
            for (const auto & ct : input.templates)
            {
                if (ct.canCapture && ProdInternal::isGroundDomainUnit(ct.unitType, ct.bypassesGroundDefense) &&
                    ct.gridId >= 0 && ct.gridId < static_cast<int>(gridCount))
                {
                    footFwd = Access::getSiteForward(model, ct.gridId, siteIdx);
                    if (footFwd != nullptr && !footFwd->empty())
                        break;
                }
            }
            bool hasLandmassTarget = false;
            for (const auto & prop : input.properties)
            {
                if (prop.owner != OwnerSign::Ours && !prop.blocked && prop.tile != INVALID_TILE &&
                    cellOnLandmass(input, *exactFwd, footFwd, prop.tile))
                {
                    hasLandmassTarget = true;
                    break;
                }
            }
            if (!hasLandmassTarget)
            {
                for (const auto & site : input.sites)
                {
                    if (site.owner != OwnerSign::Ours && site.tile != INVALID_TILE &&
                        cellOnLandmass(input, *exactFwd, footFwd, site.tile))
                    {
                        hasLandmassTarget = true;
                        break;
                    }
                }
            }
            if (!hasLandmassTarget)
            {
                for (const auto & enemy : input.enemies)
                {
                    if (enemy.hp > 0.0 && enemy.tile != INVALID_TILE &&
                        ProdInternal::isGroundDomainUnit(enemy.unitType, enemy.bypassesGroundScreen) &&
                        cellOnLandmass(input, *exactFwd, footFwd, enemy.tile))
                    {
                        hasLandmassTarget = true;
                        break;
                    }
                }
            }
            if (!hasLandmassTarget)
            {
                outMarooned = true;
                for (std::int32_t cy = 0; cy < input.height; ++cy)
                {
                    const std::size_t rowOff = static_cast<std::size_t>(cy) * static_cast<std::size_t>(input.width);
                    for (std::int32_t cx = 0; cx < input.width; ++cx)
                    {
                        const std::size_t idx = rowOff + static_cast<std::size_t>(cx);
                        if (idx < exactFwd->size() && (*exactFwd)[idx] < std::numeric_limits<std::int32_t>::max())
                        {
                            landMinX = std::min(landMinX, cx);
                            landMaxX = std::max(landMaxX, cx);
                            landMinY = std::min(landMinY, cy);
                            landMaxY = std::max(landMaxY, cy);
                        }
                    }
                }
            }
        }

        bool isEscapableOffshoreNaval(const UnifiedProductionModel & model, const ProductionUnitTemplate & tmpl,
                                      const ProductionEnemyUnit & enemy, const std::vector<std::int32_t> * exactFwd,
                                      std::int32_t mt, std::int32_t minSetup, std::int32_t landMinX,
                                      std::int32_t landMaxX, std::int32_t landMinY, std::int32_t landMaxY,
                                      std::int32_t minR, std::int32_t maxR, bool hasSpatialRange, std::int32_t scanMaxR)
        {
            const auto & input = Access::input(model);
            if (!ProdInternal::isNavalUnitType(enemy.unitType) || enemy.movementPoints <= 0)
                return false;
            const std::int32_t escapeTurns = std::max<std::int32_t>(1, mt + minSetup);
            if (enemy.gridId < 0 || enemy.gridId >= static_cast<int>(input.grids.size()))
                return true;
            const auto & eGrid = input.grids[static_cast<std::size_t>(enemy.gridId)];
            const std::vector<std::int32_t> * eTs = eGrid.maxEdgeCost() > 1
                ? Access::getTurnSteppedTurns(model, enemy.gridId, enemy.tile, enemy.movementPoints) : nullptr;
            const std::vector<std::int32_t> * eFwd =
                eTs == nullptr ? Access::getTileForward(model, enemy.gridId, enemy.tile) : nullptr;
            const std::size_t mapCells =
                static_cast<std::size_t>(input.width) * static_cast<std::size_t>(input.height);
            const bool hasValidTurns = eTs != nullptr && eTs->size() >= mapCells;
            const bool hasValidFwd = eFwd != nullptr && eFwd->size() >= mapCells;
            if (!hasValidTurns && !hasValidFwd)
                return true;
            for (std::int32_t qy = 0; qy < input.height; ++qy)
            {
                const std::size_t qRowOff = static_cast<std::size_t>(qy) * static_cast<std::size_t>(input.width);
                for (std::int32_t qx = 0; qx < input.width; ++qx)
                {
                    const std::size_t qIdx = qRowOff + static_cast<std::size_t>(qx);
                    std::int32_t eTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                    if (hasValidTurns)
                    {
                        eTurns = (*eTs)[qIdx];
                    }
                    else
                    {
                        const std::int32_t c = (*eFwd)[qIdx];
                        if (c < std::numeric_limits<std::int32_t>::max())
                            eTurns = c == 0 ? 0 : (c + enemy.movementPoints - 1) / enemy.movementPoints;
                    }
                    if (eTurns > escapeTurns)
                        continue;
                    const std::int32_t dxBox = std::max<std::int32_t>(0, std::max(landMinX - qx, qx - landMaxX));
                    const std::int32_t dyBox = std::max<std::int32_t>(0, std::max(landMinY - qy, qy - landMaxY));
                    if (dxBox + dyBox > scanMaxR)
                        return true;
                    bool inLandmassFireEnvelope = false;
                    const int px0 = std::max(0, qx - scanMaxR);
                    const int px1 = std::min(input.width - 1, qx + scanMaxR);
                    const int py0 = std::max(0, qy - scanMaxR);
                    const int py1 = std::min(input.height - 1, qy + scanMaxR);
                    for (int py = py0; py <= py1 && !inLandmassFireEnvelope; ++py)
                    {
                        const std::size_t pRowOff = static_cast<std::size_t>(py) * static_cast<std::size_t>(input.width);
                        for (int px = px0; px <= px1; ++px)
                        {
                            if ((*exactFwd)[pRowOff + static_cast<std::size_t>(px)] == std::numeric_limits<std::int32_t>::max())
                                continue;
                            const int d = manhattanDistance(TilePoint{px, py}, TilePoint{qx, qy});
                            const auto [sqMinR, sqMaxR] = hasSpatialRange
                                ? Access::templateRangeAt(model, tmpl, TilePoint{px, py})
                                : std::pair{minR, maxR};
                            if (d >= sqMinR && d <= sqMaxR)
                            {
                                inLandmassFireEnvelope = true;
                                break;
                            }
                        }
                    }
                    if (!inLandmassFireEnvelope)
                        return true;
                }
            }
            return false;
        }

        void populateFactoryCountersForSiteTmpl(const UnifiedProductionModel & model, int siteIdx, int tmplIdx,
                                                std::size_t stKey, const ProductionUnitTemplate & tmpl,
                                                const std::vector<std::int32_t> * exactFwd)
        {
            const auto & input = Access::input(model);
            auto & fast = Access::fast(model);
            auto & sc = *fast.sc;
            auto & entries = sc.factoryCounters[stKey];
            entries.clear();
            bool hasAa = false;
            bool hasSub = false;
            bool hasGroundAntiFlak = false;
            bool hasAntiStealth = false;
            MilliFunds enemyStealthVulnCap = 0;
            const bool tmplIsAir = ProdInternal::isAirUnitType(tmpl.unitType, tmpl.bypassesGroundDefense);
            if (tmpl.isStealthCapable)
            {
                for (std::size_t ei = 0; ei < input.enemies.size(); ++ei)
                {
                    const auto & e = input.enemies[ei];
                    if (e.hp <= 0.0 || e.isProjected || e.replacementCost <= 0)
                        continue;
                    if (ei < tmpl.baseDamageVsEnemy.size() && tmpl.baseDamageVsEnemy[ei] > 0.0 &&
                        !Access::enemyCanStrikeTemplate(model, tmpl, ei, e))
                    {
                        enemyStealthVulnCap += static_cast<MilliFunds>(std::llround(
                            (static_cast<double>(e.replacementCost) * e.hp) / UNIFIED_PROD_FULL_HP));
                    }
                }
            }
            for (int eSiteIdx = 0; eSiteIdx < static_cast<int>(fast.siteCount); ++eSiteIdx)
            {
                const auto & eSite = input.sites[static_cast<std::size_t>(eSiteIdx)];
                if (eSite.owner != OwnerSign::Enemy)
                    continue;
                std::int32_t sReachTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                if (eSite.tile.x >= 0 && eSite.tile.x < input.width &&
                    eSite.tile.y >= 0 && eSite.tile.y < input.height)
                {
                    const std::size_t cell =
                        static_cast<std::size_t>(eSite.tile.y) * static_cast<std::size_t>(input.width) +
                        static_cast<std::size_t>(eSite.tile.x);
                    sReachTurns = Access::exactMoveTurns(
                        model, tmpl.gridId, input.sites[static_cast<std::size_t>(siteIdx)].tile, cell,
                        tmpl.movementPoints, exactFwd);
                }
                if (sReachTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    continue;
                const MilliFunds baseSiteBudget =
                    eSite.ownerAvailableFunds > 0 ? eSite.ownerAvailableFunds : input.nextTurnIncome;
                const MilliFunds counterOwnerIncome =
                    eSite.ownerIncome > 0 ? eSite.ownerIncome : input.nextTurnIncome;
                const MilliFunds singleTurnSiteBudget = eSite.ownerLiquidFunds > 0
                    ? std::max({eSite.ownerLiquidFunds, baseSiteBudget, counterOwnerIncome})
                    : std::max(baseSiteBudget, counterOwnerIncome);
                const MilliFunds netPerTurn = eSite.ownerNetPerTurnIncome > 0 ? eSite.ownerNetPerTurnIncome : 0;
                const MilliFunds siteBudget = std::max(
                    singleTurnSiteBudget,
                    baseSiteBudget + static_cast<MilliFunds>(std::max<std::int32_t>(0, sReachTurns - 1)) * netPerTurn);
                const std::int32_t ourCorridorTurns = Access::siteToSiteAttackTurns(model, siteIdx, eSiteIdx, tmpl);
                for (const int cti : eSite.buildableTemplateIndices)
                {
                    if (cti < 0 || cti >= static_cast<int>(fast.tmplCount))
                        continue;
                    const auto & ct = input.templates[static_cast<std::size_t>(cti)];
                    const bool ctIsAir = ProdInternal::isAirUnitType(ct.unitType, ct.bypassesGroundDefense);
                    const bool withinEqualCost = ct.cost <= tmpl.cost;
                    const bool affordableHardCounter = (ctIsAir == tmplIsAir) &&
                        singleTurnSiteBudget > 0 && ct.cost <= singleTurnSiteBudget;
                    const bool affordableIndirectCounter = !ct.canMoveAndFire && ct.maxRange >= 2 && withinEqualCost;
                    if (!ct.hasWeapons || (!ct.canMoveAndFire && !affordableIndirectCounter) ||
                        ct.cost <= 0 || (!withinEqualCost && !affordableHardCounter))
                    {
                        continue;
                    }
                    const bool isAirVsGround = !tmplIsAir && ctIsAir;
                    if (isAirVsGround && input.enemyAirCapital <= 0)
                        continue;
                    const bool isStealthCounter = ct.isStealthCapable;
                    if (isStealthCounter && input.enemySubCapital <= 0)
                        continue;
                    if (siteBudget > 0 && ct.cost > siteBudget)
                        continue;
                    const std::int32_t ctCorridorTurns = Access::siteToSiteAttackTurns(model, eSiteIdx, siteIdx, ct);
                    if (ctCorridorTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    if (static_cast<std::size_t>(tmplIdx) >= ct.baseDamageVsTemplate.size() ||
                        static_cast<std::size_t>(cti) >= tmpl.baseDamageVsTemplate.size())
                    {
                        continue;
                    }
                    const bool ctCanHitStealthed = !tmpl.isStealthCapable ||
                        (static_cast<std::size_t>(tmplIdx) < ct.canAttackStealthedTemplate.size()
                             ? (ct.canAttackStealthedTemplate[static_cast<std::size_t>(tmplIdx)] != 0)
                             : ct.canMoveAndFire);
                    if (!ctCanHitStealthed)
                        continue;
                    const double ctStrike = ct.baseDamageVsTemplate[static_cast<std::size_t>(tmplIdx)];
                    if (ctStrike <= 0.0)
                        continue;
                    const double myDmg = tmpl.baseDamageVsTemplate[static_cast<std::size_t>(cti)];
                    const double ctRet =
                        ProdInternal::canDefenderCounter(tmpl.minRange, ct.minRange, ct.maxRange, ct.canCounterOnRangeAttacks)
                        ? std::max(0.0, ctStrike) : 0.0;
                    const double myCounter =
                        (tmpl.hasWeapons &&
                         ProdInternal::canDefenderCounter(ct.minRange, tmpl.minRange, tmpl.maxRange, tmpl.canCounterOnRangeAttacks))
                        ? std::max(0.0, myDmg) : 0.0;
                    ProductionEnemyUnit ctEnemy;
                    ctEnemy.replacementCost = ct.cost;
                    ctEnemy.hp = UNIFIED_PROD_FULL_HP;
                    ctEnemy.movementPoints = ct.movementPoints;
                    ctEnemy.minRange = ct.minRange;
                    ctEnemy.maxRange = ct.maxRange;
                    ctEnemy.canMoveAndFire = ct.canMoveAndFire;
                    ctEnemy.canCounterOnRangeAttacks = ct.canCounterOnRangeAttacks;
                    ctEnemy.bypassesGroundScreen = ct.bypassesGroundDefense;
                    ctEnemy.defenseBonusPct = ct.defenseBonusPct;
                    ctEnemy.unitType = ct.unitType;
                    ctEnemy.ignoresCollision = ct.ignoresCollision;
                    const double myTrade = Access::modelFirstStrikeNetTrade(model, tmpl, ctEnemy, myDmg, ctRet, tmpl.minRange);
                    if (!withinEqualCost && myTrade > 0.0)
                        continue;
                    const bool slowerMeleeCannotCatch =
                        tmpl.canMoveAndFire && ct.maxRange <= 1 && !ctIsAir &&
                        !ct.isStealthCapable && ctCorridorTurns > ourCorridorTurns;
                    if (slowerMeleeCannotCatch || (tmpl.canMoveAndFire && ctCorridorTurns > ourCorridorTurns && myTrade > 0.0))
                        continue;
                    const double ctThreat = Access::modelEnemyFirstStrikeNetThreat(model, tmpl, ctEnemy, ctStrike, myCounter, ct.minRange);
                    const double rawExcess = std::max(0.0, ctThreat - std::max(0.0, myTrade));
                    if (!withinEqualCost && rawExcess <= static_cast<double>(ct.cost - tmpl.cost))
                        continue;
                    const double ctHitHp = ctThreat > 0.0
                        ? std::min(UNIFIED_PROD_FULL_HP, ctStrike / UNIFIED_PROD_HP_PERCENT_PER_STEP)
                        : 0.0;
                    if (rawExcess <= 0.0 && ctHitHp <= 0.0)
                        continue;
                    const MilliFunds aaThresh = isAirVsGround ? (input.enemyAirCapital + ct.cost / 2) : -1;
                    const MilliFunds subThresh = isStealthCounter ? (input.enemySubCapital + ct.cost / 2) : -1;
                    const bool isGroundCounterVsAir =
                        tmplIsAir && ProdInternal::isGroundDomainUnit(ct.unitType, ct.bypassesGroundDefense);
                    const MilliFunds groundDeterThresh =
                        isGroundCounterVsAir ? (input.enemyDirectCapital + ct.cost / 2) : -1;
                    const bool isAntiStealthVsStealth =
                        tmpl.isStealthCapable && !ct.isStealthCapable && ctCanHitStealthed;
                    MilliFunds existingNonStealthPreyCap = 0;
                    if (isAntiStealthVsStealth)
                    {
                        for (const auto & fu : input.friendlyCombatUnits)
                        {
                            if (fu.liveCapital <= 0 || fu.templateIndex < 0 ||
                                static_cast<std::size_t>(fu.templateIndex) >= fast.tmplCount)
                            {
                                continue;
                            }
                            const auto & preyTmpl = input.templates[static_cast<std::size_t>(fu.templateIndex)];
                            if (preyTmpl.isStealthCapable ||
                                static_cast<std::size_t>(fu.templateIndex) >= ct.baseDamageVsTemplate.size())
                            {
                                continue;
                            }
                            const double ctVsPrey = ct.baseDamageVsTemplate[static_cast<std::size_t>(fu.templateIndex)];
                            if (ctVsPrey <= 0.0)
                                continue;
                            const double preyRet =
                                (preyTmpl.hasWeapons &&
                                 static_cast<std::size_t>(cti) < preyTmpl.baseDamageVsTemplate.size() &&
                                 ProdInternal::canDefenderCounter(ct.minRange, preyTmpl.minRange, preyTmpl.maxRange,
                                                                  preyTmpl.canCounterOnRangeAttacks))
                                ? std::max(0.0, preyTmpl.baseDamageVsTemplate[static_cast<std::size_t>(cti)])
                                : 0.0;
                            ProductionEnemyUnit preyEnemy;
                            preyEnemy.replacementCost = preyTmpl.cost;
                            preyEnemy.hp = UNIFIED_PROD_FULL_HP;
                            preyEnemy.movementPoints = preyTmpl.movementPoints;
                            preyEnemy.minRange = preyTmpl.minRange;
                            preyEnemy.maxRange = preyTmpl.maxRange;
                            preyEnemy.canMoveAndFire = preyTmpl.canMoveAndFire;
                            preyEnemy.canCounterOnRangeAttacks = preyTmpl.canCounterOnRangeAttacks;
                            preyEnemy.bypassesGroundScreen = preyTmpl.bypassesGroundDefense;
                            preyEnemy.defenseBonusPct = preyTmpl.defenseBonusPct;
                            preyEnemy.unitType = preyTmpl.unitType;
                            preyEnemy.ignoresCollision = preyTmpl.ignoresCollision;
                            if (Access::modelFirstStrikeNetTrade(model, ct, preyEnemy, ctVsPrey, preyRet, ct.minRange) > 0.0)
                                existingNonStealthPreyCap += fu.liveCapital;
                        }
                    }
                    const MilliFunds stealthVulnThresh = isAntiStealthVsStealth
                        ? std::max<MilliFunds>(0, enemyStealthVulnCap - ct.cost / 2)
                        : -1;
                    if (aaThresh >= 0) hasAa = true;
                    if (subThresh >= 0) hasSub = true;
                    if (groundDeterThresh >= 0) hasGroundAntiFlak = true;
                    if (isAntiStealthVsStealth) hasAntiStealth = true;
                    entries.push_back({
                        sReachTurns,
                        aaThresh,
                        subThresh,
                        ProdInternal::isGroundDomainUnit(ct.unitType, ct.bypassesGroundDefense) &&
                            !ct.ignoresCollision && !ct.isStealthCapable && ct.maxRange <= 1,
                        rawExcess,
                        1 + ctCorridorTurns + ((ctCorridorTurns > 0 && !ct.canMoveAndFire) ? 1 : 0),
                        ctHitHp,
                        eSiteIdx,
                        cti,
                        groundDeterThresh,
                        isGroundCounterVsAir,
                        stealthVulnThresh,
                        existingNonStealthPreyCap,
                        isAntiStealthVsStealth
                    });
                }
            }
            if (stKey < sc.siteTmplCombatMeta.size())
            {
                auto & thresholds = sc.siteTmplCombatMeta[stKey].factoryAntiAirThresholds;
                thresholds.clear();
                if (hasAa)
                {
                    for (const auto & entry : entries)
                    {
                        if (entry.airAaThreshold >= 0)
                            thresholds.push_back(entry.airAaThreshold);
                    }
                    std::ranges::sort(thresholds);
                    thresholds.erase(std::ranges::unique(thresholds).begin(), thresholds.end());
                }
                sc.siteTmplCombatMeta[stKey].hasAirAaFactoryCounter = hasAa;
                sc.siteTmplCombatMeta[stKey].hasSubAntiSubFactoryCounter = hasSub;
                sc.siteTmplCombatMeta[stKey].hasGroundAntiFlakFactoryCounter = hasGroundAntiFlak;
                sc.siteTmplCombatMeta[stKey].hasAntiStealthFactoryCounter = hasAntiStealth;
            }
        }
    } // namespace

    void UnifiedProductionModel::ensureSiteTmplPrecomputed(int siteIdx, int tmplIdx) const
    {
        if (!m_fast || siteIdx < 0 || tmplIdx < 0 ||
            static_cast<std::size_t>(siteIdx) >= m_fast->siteCount ||
            static_cast<std::size_t>(tmplIdx) >= m_fast->tmplCount)
            return;
        auto & sc = *m_fast->sc;
        const std::size_t stKey =
            static_cast<std::size_t>(siteIdx) * m_fast->tmplCount + static_cast<std::size_t>(tmplIdx);
        if (stKey < sc.siteTmplPrecomputed.size() && sc.siteTmplPrecomputed[stKey] != 0)
            return;
        if (m_fast->isParallelWorker || sc.frozen)
            return;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        const std::size_t gridCount = m_input.grids.size();
        const int effGrid = (tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(gridCount))
            ? tmpl.gridId : -1;
        const std::vector<std::int32_t> * exactFwd =
            (tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(gridCount))
            ? getSiteForward(tmpl.gridId, siteIdx) : nullptr;
        const std::vector<std::int32_t> * exactSteppedTurns = nullptr;
        if (tmpl.movementPoints > 0 && tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(gridCount) &&
            m_input.grids[static_cast<std::size_t>(tmpl.gridId)].maxEdgeCost() > 1)
        {
            const TilePoint sTile = m_input.sites[static_cast<std::size_t>(siteIdx)].tile;
            exactSteppedTurns = getTurnSteppedTurns(tmpl.gridId, sTile, tmpl.movementPoints);
        }
        const std::vector<std::int32_t> * effFwd =
            effGrid >= 0 ? getSiteForward(effGrid, siteIdx) : nullptr;
        const int minR = std::max<std::int32_t>(1, tmpl.minRange);
        const int maxR = std::max<std::int32_t>(minR, tmpl.maxRange);
        const bool hasSpatialRange = !tmpl.tileMaxRange.empty();
        const int scanMaxR = hasSpatialRange ? std::max(maxR, tmpl.maxPossibleRange) : maxR;
        const std::size_t enemyCount = m_input.enemies.size();
        const std::size_t flatBase = stKey * enemyCount;
        for (std::size_t ei = 0; ei < enemyCount; ++ei)
        {
            const TilePoint enemyTile = m_input.enemies[ei].tile;
            if (enemyTile == INVALID_TILE)
                continue;
            const std::size_t flat = flatBase + ei;
            const int x0 = std::max(0, enemyTile.x - scanMaxR);
            const int x1 = std::min(m_input.width - 1, enemyTile.x + scanMaxR);
            const int y0 = std::max(0, enemyTile.y - scanMaxR);
            const int y1 = std::min(m_input.height - 1, enemyTile.y + scanMaxR);
            if (exactSteppedTurns != nullptr && !exactSteppedTurns->empty())
            {
                std::int32_t bestT = UNIFIED_PROD_UNREACHABLE_TURNS;
                for (int y = y0; y <= y1; ++y)
                {
                    for (int x = x0; x <= x1; ++x)
                    {
                        const int d = manhattanDistance({x, y}, enemyTile);
                        const auto [sqMinR, sqMaxR] = hasSpatialRange ? templateRangeAt(tmpl, {x, y}) : std::pair{minR, maxR};
                        if (d < sqMinR || d > sqMaxR) continue;
                        const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) + static_cast<std::size_t>(x);
                        if (idx < exactSteppedTurns->size() && (*exactSteppedTurns)[idx] < bestT)
                            bestT = (*exactSteppedTurns)[idx];
                    }
                }
                if (bestT < UNIFIED_PROD_UNREACHABLE_TURNS)
                    sc.siteToEnemyMoveTurns[flat] = bestT;
            }
            else if (tmpl.movementPoints > 0 && exactFwd != nullptr && !exactFwd->empty())
            {
                std::int32_t bestC = std::numeric_limits<std::int32_t>::max();
                for (int y = y0; y <= y1; ++y)
                {
                    for (int x = x0; x <= x1; ++x)
                    {
                        const int d = manhattanDistance({x, y}, enemyTile);
                        const auto [sqMinR, sqMaxR] = hasSpatialRange ? templateRangeAt(tmpl, {x, y}) : std::pair{minR, maxR};
                        if (d < sqMinR || d > sqMaxR) continue;
                        const std::int32_t c = (*exactFwd)[static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) + static_cast<std::size_t>(x)];
                        if (c < bestC) bestC = c;
                    }
                }
                if (bestC < std::numeric_limits<std::int32_t>::max())
                    sc.siteToEnemyMoveTurns[flat] = (bestC + tmpl.movementPoints - 1) / tmpl.movementPoints;
            }
            if (effFwd != nullptr && !effFwd->empty())
            {
                std::int32_t bestTurn = UNIFIED_PROD_UNREACHABLE_TURNS;
                std::int32_t bestC = std::numeric_limits<std::int32_t>::max();
                TilePoint bestT = INVALID_TILE;
                for (int y = y0; y <= y1; ++y)
                {
                    for (int x = x0; x <= x1; ++x)
                    {
                        const int d = manhattanDistance({x, y}, enemyTile);
                        const auto [sqMinR, sqMaxR] = hasSpatialRange ? templateRangeAt(tmpl, {x, y}) : std::pair{minR, maxR};
                        if (d < sqMinR || d > sqMaxR) continue;
                        const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) + static_cast<std::size_t>(x);
                        if (idx >= effFwd->size()) continue;
                        const std::int32_t c = (*effFwd)[idx];
                        if (c >= std::numeric_limits<std::int32_t>::max()) continue;
                        const std::int32_t t = (exactSteppedTurns != nullptr && idx < exactSteppedTurns->size())
                            ? (*exactSteppedTurns)[idx] : 0;
                        if (t < bestTurn || (t == bestTurn && c < bestC))
                        {
                            bestTurn = t;
                            bestC = c;
                            bestT = {x, y};
                        }
                    }
                }
                sc.siteToEnemyBestSq[flat] = bestT;
            }
        }
        if (stKey < sc.siteTmplCombatMeta.size() && tmpl.hasWeapons && tmpl.movementPoints > 0)
        {
            auto & meta = sc.siteTmplCombatMeta[stKey];
            meta.targetableEnemies.clear();
            meta.firstTargetAmbushPool.clear();
            meta.counterEnemies.clear();
            meta.covRelevantEnemies.clear();
            meta.stopRelevantEnemies.clear();
            meta.covRelevantMask.clear();
            meta.maxFrontSlots = std::max<std::int32_t>(1, m_totalFrontDirectSlots);
            std::int32_t landMinX = 0;
            std::int32_t landMaxX = -1;
            std::int32_t landMinY = 0;
            std::int32_t landMaxY = -1;
            computeMaroonedLandmassBounds(*this, siteIdx, tmpl, exactFwd, meta.maroonedGroundLandmass,
                                          landMinX, landMaxX, landMinY, landMaxY);
            const TilePoint siteTile = m_input.sites[static_cast<std::size_t>(siteIdx)].tile;
            const bool hasLiveAirEnemy = m_fast->hasLiveAirEnemy;
            std::vector<std::uint8_t> covMark(enemyCount, 0);
            for (std::size_t ei = 0; ei < enemyCount; ++ei)
            {
                const auto & enemy = m_input.enemies[ei];
                if (enemy.hp <= 0.0 || enemy.replacementCost <= 0)
                    continue;
                const double baseDmg = ei < tmpl.baseDamageVsEnemy.size()
                    ? tmpl.baseDamageVsEnemy[ei] : UNIFIED_PROD_UNCOMPUTED_DAMAGE;
                const double retDmg = ei < tmpl.returnDamageFromEnemy.size() ? tmpl.returnDamageFromEnemy[ei] : 0.0;
                const double enemyStrike = (ei < tmpl.enemyFirstStrikeVsMe.size() && enemyCanStrikeTemplate(tmpl, ei, enemy))
                    ? tmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                const double ourCounter = ei < tmpl.counterDamageWhenStruck.size() ? tmpl.counterDamageWhenStruck[ei] : 0.0;
                const std::int32_t mt = sc.siteToEnemyMoveTurns[flatBase + ei];
                if (enemy.tile != INVALID_TILE && baseDmg > 0.0 && mt < UNIFIED_PROD_UNREACHABLE_TURNS)
                {
                    const TilePoint firstSq = sc.siteToEnemyBestSq[flatBase + ei];
                    const std::int32_t minSetup = (!tmpl.canMoveAndFire && mt > 0) ? 1 : 0;
                    const std::int32_t enemyTurnsToSite = enemyAttackTurnsToTile(ei, siteTile);
                    const bool enemyCanSeeOrHit = !tmpl.isStealthCapable || enemyStrike > 0.0;
                    // Indirects cannot claim movement superiority via maxRange reach; require direct move-and-fire reach or strictly faster MP.
                    const bool enemyFasterOnTerrain = enemyCanSeeOrHit &&
                        (enemy.canMoveAndFire
                             ? (enemyTurnsToSite < mt ||
                                (enemyTurnsToSite == mt && enemy.movementPoints > tmpl.movementPoints))
                             : (enemy.movementPoints > tmpl.movementPoints));
                    const bool fasterFlank = enemy.canMoveAndFire && enemyFasterOnTerrain &&
                        enemy.directAttackSlots > 1 && !enemy.canCapture &&
                        modelFirstStrikeNetTrade(tmpl, enemy, baseDmg, retDmg, tmpl.minRange) >
                            modelEnemyFirstStrikeNetThreat(tmpl, enemy, enemyStrike, ourCounter, enemy.minRange);
                    bool openFieldMobile = !tmpl.canMoveAndFire && enemy.movementPoints > 0 &&
                        enemy.directAttackSlots > 1;
                    // Targets pinned inside [minRange, maxRange] on a small island cannot flee out of indirect arc.
                    if (openFieldMobile && firstSq != INVALID_TILE &&
                        enemy.gridId >= 0 && enemy.gridId < static_cast<int>(m_input.grids.size()) &&
                        m_input.width > 0 && m_input.height > 0)
                    {
                        const std::size_t mapCells =
                            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
                        if (const auto * ef = getTileForward(enemy.gridId, enemy.tile);
                            ef != nullptr && ef->size() >= mapCells)
                        {
                            bool canFleeOutOfRange = false;
                            for (std::int32_t cy = 0; cy < m_input.height && !canFleeOutOfRange; ++cy)
                            {
                                const std::size_t rowOff =
                                    static_cast<std::size_t>(cy) * static_cast<std::size_t>(m_input.width);
                                for (std::int32_t cx = 0; cx < m_input.width; ++cx)
                                {
                                    if ((*ef)[rowOff + static_cast<std::size_t>(cx)] ==
                                        std::numeric_limits<std::int32_t>::max())
                                    {
                                        continue;
                                    }
                                    const std::int32_t d = manhattanDistance(TilePoint{cx, cy}, firstSq);
                                    if (d < tmpl.minRange || d > tmpl.maxRange)
                                    {
                                        canFleeOutOfRange = true;
                                        break;
                                    }
                                }
                            }
                            if (!canFleeOutOfRange)
                                openFieldMobile = false;
                        }
                    }
                    const bool fasterFleeing = enemyFasterOnTerrain &&
                        (retDmg <= 0.0 ||
                         (fasterFlank &&
                          modelEnemyFirstStrikeNetThreat(tmpl, enemy, enemyStrike, ourCounter, enemy.minRange) <= 0.0));
                    const bool specAir = enemy.isProjected &&
                        ProdInternal::isAirUnitType(enemy.unitType, enemy.bypassesGroundScreen) && !hasLiveAirEnemy;
                    const bool indRet = !tmpl.canMoveAndFire && enemy.canMoveAndFire && firstSq != INVALID_TILE &&
                        (enemyAttackTurnsToTile(ei, firstSq) - enemy.spawnDelayTurns) <= 1;
                    const std::uint32_t ambOff = static_cast<std::uint32_t>(meta.firstTargetAmbushPool.size());
                    if (!tmpl.canMoveAndFire && firstSq != INVALID_TILE &&
                        static_cast<std::size_t>(tmplIdx) < sc.tmplAmbushAlways.size())
                    {
                        for (const auto & amb : sc.tmplAmbushAlways[static_cast<std::size_t>(tmplIdx)])
                        {
                            const std::int32_t attT = enemyAttackTurnsToTile(static_cast<std::size_t>(amb.ej), firstSq);
                            if (attT < UNIFIED_PROD_UNREACHABLE_TURNS)
                                meta.firstTargetAmbushPool.push_back({amb.ej, attT, amb.strike, false});
                        }
                        for (const auto & amb : sc.tmplAmbushUnscreened[static_cast<std::size_t>(tmplIdx)])
                        {
                            const std::int32_t attT = enemyAttackTurnsToTile(static_cast<std::size_t>(amb.ej), firstSq);
                            if (attT < UNIFIED_PROD_UNREACHABLE_TURNS)
                                meta.firstTargetAmbushPool.push_back({amb.ej, attT, amb.strike, true});
                        }
                    }
                    const std::uint32_t ambLen = static_cast<std::uint32_t>(meta.firstTargetAmbushPool.size()) - ambOff;
                    const bool escapableOffshoreNaval = meta.maroonedGroundLandmass &&
                        isEscapableOffshoreNaval(*this, tmpl, enemy, exactFwd, mt, minSetup, landMinX, landMaxX,
                                                 landMinY, landMaxY, minR, maxR, hasSpatialRange, scanMaxR);
                    meta.targetableEnemies.push_back(FastCache::TargetableEnemyEntry{
                        static_cast<int>(ei), mt, minSetup, enemy.spawnDelayTurns + 1, firstSq,
                        baseDmg, retDmg, enemyStrike, ourCounter, ambOff, ambLen, fasterFlank, openFieldMobile,
                        fasterFleeing, specAir, indRet, escapableOffshoreNaval});
                    meta.stopRelevantEnemies.push_back(ei);
                    meta.maxFrontSlots = std::max(meta.maxFrontSlots, enemy.directAttackSlots);
                    covMark[ei] = 1;
                }
                const bool specAirEnemy = enemy.isProjected &&
                    ProdInternal::isAirUnitType(enemy.unitType, enemy.bypassesGroundScreen) && !hasLiveAirEnemy;
                const bool delayedOrExpensiveProjected = enemy.isProjected &&
                    (enemy.spawnDelayTurns > 0 || enemy.replacementCost > tmpl.cost);
                if (enemyStrike > 0.0 && !specAirEnemy && !delayedOrExpensiveProjected)
                {
                    const bool hasEnemyPos = enemy.tile != INVALID_TILE;
                    const std::int32_t eReachTurns = hasEnemyPos ? mt : 1;
                    if (!hasEnemyPos || eReachTurns < UNIFIED_PROD_UNREACHABLE_TURNS)
                    {
                        const std::int32_t enemyTurnsToUs = hasEnemyPos
                            ? enemyAttackTurnsToTile(ei, siteTile)
                            : UNIFIED_PROD_UNREACHABLE_TURNS;
                        const double preNetTrade = modelFirstStrikeNetTrade(tmpl, enemy, baseDmg, retDmg, tmpl.minRange);
                        const bool needsEngageCheck = hasEnemyPos && tmpl.canMoveAndFire && enemy.canMoveAndFire;
                        meta.counterEnemies.push_back(FastCache::CounterEnemyEntry{
                            ei, eReachTurns, enemyTurnsToUs, enemyStrike, ourCounter, preNetTrade,
                            hasEnemyPos,
                            !enemy.ignoresCollision && enemy.maxRange <= 1 &&
                                !(ProdInternal::isAirUnitType(enemy.unitType, enemy.bypassesGroundScreen) && enemy.gridId < 0),
                            needsEngageCheck});
                        covMark[ei] = 1;
                    }
                }
            }
            if (!tmpl.canMoveAndFire && static_cast<std::size_t>(tmplIdx) < sc.tmplAmbushAlways.size())
            {
                for (const auto & amb : sc.tmplAmbushAlways[static_cast<std::size_t>(tmplIdx)])
                    covMark[static_cast<std::size_t>(amb.ej)] = 1;
                for (const auto & amb : sc.tmplAmbushUnscreened[static_cast<std::size_t>(tmplIdx)])
                    covMark[static_cast<std::size_t>(amb.ej)] = 1;
            }
            for (std::size_t ei = 0; ei < enemyCount; ++ei)
            {
                if (covMark[ei] != 0)
                {
                    meta.covRelevantEnemies.push_back(ei);
                    meta.covRelevantMask.set(ei);
                }
            }
        }
        if (stKey < sc.siteTmplHasReachableCapProp.size() &&
            tmpl.canCapture && tmpl.captureRate > 0 && tmpl.movementPoints > 0)
        {
            std::uint8_t reachable = 0;
            for (const int p : m_fast->activeCapperProps)
            {
                if (travelTurnsSiteToProp(siteIdx, p, tmpl) < UNIFIED_PROD_UNREACHABLE_TURNS)
                {
                    reachable = 1;
                    break;
                }
            }
            sc.siteTmplHasReachableCapProp[stKey] = reachable;
        }
        if (tmpl.hasWeapons && tmpl.movementPoints > 0 && stKey < sc.factoryCounters.size())
            populateFactoryCountersForSiteTmpl(*this, siteIdx, tmplIdx, stKey, tmpl, exactFwd);
        if (stKey < sc.siteTmplPrecomputed.size())
            sc.siteTmplPrecomputed[stKey] = 1;
    }

    void UnifiedProductionModel::ensureDynSiteTmplCombat(int siteIdx, int tmplIdx) const
    {
        if (!m_fast || m_fast->isParallelWorker || !m_fast->mutableDynSnap ||
            siteIdx < 0 || tmplIdx < 0 ||
            static_cast<std::size_t>(siteIdx) >= m_fast->siteCount ||
            static_cast<std::size_t>(tmplIdx) >= m_fast->tmplCount)
        {
            return;
        }
        const std::size_t stKey =
            static_cast<std::size_t>(siteIdx) * m_fast->tmplCount + static_cast<std::size_t>(tmplIdx);
        auto & snapMut = m_fast->editSnap();
        if (stKey >= snapMut.dynSiteTmplCombat.size())
            return;
        auto & dyn = snapMut.dynSiteTmplCombat[stKey];
        if (dyn.ready)
            return;
        auto & sc = *m_fast->sc;
        if (stKey < sc.siteTmplPrecomputed.size() && sc.siteTmplPrecomputed[stKey] == 0)
            ensureSiteTmplPrecomputed(siteIdx, tmplIdx);
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        if (!tmpl.hasWeapons || tmpl.movementPoints <= 0 || stKey >= sc.siteTmplCombatMeta.size())
        {
            dyn.ready = true;
            return;
        }
        const auto & meta = sc.siteTmplCombatMeta[stKey];
        const std::int32_t horizon = m_input.horizonTurns;
        const std::size_t enemyCount = m_input.enemies.size();

        dyn.inHorizonCounterIndices.clear();
        dyn.baseCounterThreat.clear();
        dyn.inHorizonCounterIndices.reserve(meta.counterEnemies.size());
        dyn.baseCounterThreat.reserve(meta.counterEnemies.size());
        for (std::size_t ci = 0; ci < meta.counterEnemies.size(); ++ci)
        {
            const auto & ce = meta.counterEnemies[ci];
            if (ce.hasEnemyPos && 1 + ce.eReachTurns >= horizon)
                continue;
            dyn.inHorizonCounterIndices.push_back(static_cast<std::uint16_t>(ci));
            const auto & enemy = m_input.enemies[ce.ei];
            const double baseCov = ce.ei < snapMut.baseEnemyCoverage.size() ? snapMut.baseEnemyCoverage[ce.ei] : 0.0;
            const double remaining = enemyRemainingShare(enemy, baseCov);
            double counterThreat = 0.0;
            if (remaining > 0.0)
            {
                counterThreat = ProdInternal::inlineEnemyFirstStrikeNetThreat(
                    tmpl, enemy, enemy.hp * remaining, ce.enemyStrike, ce.ourCounter, enemy.minRange,
                    m_input.useAdvanceWars4DamageFormula, m_input.terrainDefensePerStarPct,
                    m_input.hpDefenseReduction);
            }
            dyn.baseCounterThreat.push_back(counterThreat);
        }

        std::vector<std::uint8_t> markUnscr(enemyCount, 0);
        std::vector<std::uint8_t> markScr(enemyCount, 0);
        std::vector<std::uint8_t> markStop(enemyCount, 0);
        for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
        {
            const std::int32_t wTurn = static_cast<std::int32_t>(wb);
            dyn.waveTargetIndices[wb].clear();
            dyn.waveTargetEnemyIds[wb].clear();
            dyn.waveStopEnemyIds[wb].clear();
            std::fill(markUnscr.begin(), markUnscr.end(), 0);
            std::fill(markScr.begin(), markScr.end(), 0);
            std::fill(markStop.begin(), markStop.end(), 0);
            for (std::size_t ti = 0; ti < meta.targetableEnemies.size(); ++ti)
            {
                const auto & te = meta.targetableEnemies[ti];
                const std::int32_t minFire =
                    std::max(wTurn + 1 + te.firstMoveTurns + te.minSetupTurn, te.earliestEngage + te.minSetupTurn);
                if (minFire >= horizon)
                    continue;
                dyn.waveTargetIndices[wb].push_back(static_cast<std::uint16_t>(ti));
                dyn.waveTargetEnemyIds[wb].push_back(static_cast<std::uint16_t>(te.ei));
                markUnscr[static_cast<std::size_t>(te.ei)] = 1;
                markScr[static_cast<std::size_t>(te.ei)] = 1;
                markStop[static_cast<std::size_t>(te.ei)] = 1;
            }
            for (const std::uint16_t ci : dyn.inHorizonCounterIndices)
            {
                const auto & ce = meta.counterEnemies[ci];
                markUnscr[ce.ei] = 1;
                if (!ce.skippedWhenScreened)
                    markScr[ce.ei] = 1;
            }
            if (static_cast<std::size_t>(tmplIdx) < sc.tmplHardCounters.size())
            {
                for (const auto & hc : sc.tmplHardCounters[static_cast<std::size_t>(tmplIdx)])
                {
                    if (hc.ej >= 0 && static_cast<std::size_t>(hc.ej) < enemyCount)
                    {
                        markUnscr[static_cast<std::size_t>(hc.ej)] = 1;
                        markStop[static_cast<std::size_t>(hc.ej)] = 1;
                        if (!hc.skippedWhenScreened)
                            markScr[static_cast<std::size_t>(hc.ej)] = 1;
                    }
                }
            }
            for (std::size_t ei = 0; ei < enemyCount; ++ei)
            {
                if (markStop[ei] != 0)
                    dyn.waveStopEnemyIds[wb].push_back(static_cast<std::uint16_t>(ei));
            }
            // Keep both ambush lists for indirects regardless of screened flag since sacrificial screens can exhaust mid-sim.
            if (!tmpl.canMoveAndFire && !dyn.waveTargetIndices[wb].empty() &&
                static_cast<std::size_t>(tmplIdx) < sc.tmplAmbushAlways.size())
            {
                for (const auto & amb : sc.tmplAmbushAlways[static_cast<std::size_t>(tmplIdx)])
                {
                    markUnscr[static_cast<std::size_t>(amb.ej)] = 1;
                    markScr[static_cast<std::size_t>(amb.ej)] = 1;
                }
                for (const auto & amb : sc.tmplAmbushUnscreened[static_cast<std::size_t>(tmplIdx)])
                {
                    markUnscr[static_cast<std::size_t>(amb.ej)] = 1;
                    markScr[static_cast<std::size_t>(amb.ej)] = 1;
                }
            }
            dyn.activeCovEnemies[wb][0].clear();
            dyn.activeCovEnemies[wb][1].clear();
            DynamicBitMask m0;
            DynamicBitMask m1;
            for (std::size_t ei = 0; ei < enemyCount; ++ei)
            {
                if (markUnscr[ei] != 0)
                {
                    dyn.activeCovEnemies[wb][0].push_back(ei);
                    m0.set(ei);
                }
                if (markScr[ei] != 0)
                {
                    dyn.activeCovEnemies[wb][1].push_back(ei);
                    m1.set(ei);
                }
            }
            dyn.activeCovMask[wb][0] = m0;
            dyn.activeCovMask[wb][1] = m1;
            DynamicBitMask mUnion = m0;
            mUnion.orWith(m1);
            dyn.activeCovMaskUnion[wb] = std::move(mUnion);
        }
        // Publish ready last so readers never observe partial dynamic tables.
        dyn.ready = true;
    }

    namespace
    {
        using SmallClaimedCoverage = Access::SmallClaimedCoverage;

        struct CombatSimContext
        {
            const UnifiedProductionModel & model;
            const ProductionModelInput & input;
            FastCache & fast;
            const FastCache::DynamicSnapshot & snap;
            FastCache::StaticCache & sc;
            int siteIdx{0};
            int tmplIdx{0};
            std::size_t stKey{0};
            std::int32_t spawnTurn{0};
            std::int32_t horizon{0};
            MilliFunds unitCost{0};
            const ProductionUnitTemplate & tmpl;
            const FastCache::SiteTmplCombatMeta & meta;
            const FastCache::DynSiteTmplCombat & dyn;
            std::span<const double> coverage;
            std::span<const std::int32_t> threatStopTurns;
            std::span<const CoveredReliefBand> coveredRelief;
            TilePoint siteTile{INVALID_TILE};
            bool isNavalTmpl{false};
            bool isGroundDirect{false};
            bool isIndirect{false};
            bool indirectProtectedByScreen{false};
            bool hasDirectParity{false};
            bool congestedIndirect{false};
            bool canUseCombatBoard{false};
            bool hasUncoveredLiveAir{false};
            std::int32_t domainFrontSlots{0};
            std::int32_t totalScreenBodies{0};
            std::int32_t simulAttackers{0};
            std::int32_t reqScreenBodies{0};
            MilliFunds minScreenUnitCost{0};
            std::int32_t domainIndirectCount{0};
            std::int32_t indirectTargetCap{1};
            std::int32_t effDirectVehicles{0};
            MilliFunds friendlyDirectCapital{0};
            MilliFunds friendlyAntiAirCapital{0};
            NavalState effNaval{};
            bool hasSplitAmmo{false};
            std::int32_t & remAmmo;
            std::int32_t & remAmmo1;
            std::int32_t & remAmmo2;
            std::vector<std::uint8_t> & engaged;
            DynamicBitMask & replyUsedMask;
        };

        struct TargetPickState
        {
            int bestEi{-1};
            double bestRate{0.0};
            double bestGain{0.0};
            double bestDenialGain{0.0};
            SmallClaimedCoverage bestRelief;
            double bestAfterHp{0.0};
            std::int32_t bestAfterScreenBodies{0};
            double bestClaimedFrac{0.0};
            std::int32_t bestEndTurn{0};
            std::int32_t bestFireTurn{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::int32_t bestAmmoSpent{0};
            TilePoint bestEngageSq{INVALID_TILE};
            bool bestOpenFieldMobile{false};
            bool bestFromBoard{false};
            bool bestFromBoughtBoard{false};
            bool bestBoardScreened{false};
        };

        double shotTimeFracAt(std::int32_t horizon, std::int32_t turn) noexcept
        {
            if (turn >= horizon)
                return 0.0;
            if (horizon <= 0)
                return 1.0;
            return static_cast<double>(horizon - std::max<std::int32_t>(0, turn - 1)) /
                static_cast<double>(horizon);
        }

        constexpr double MIN_THREAT_HP_NORM = 1e-9;

        double marginalThreatStreamAt(const std::vector<MilliFunds> & threatFromTurn,
                                      double uncovered, double prevStream, std::int32_t turn,
                                      bool includeAccelRelief = true) noexcept
        {
            const double baseStream =
                (turn > 0 && static_cast<std::size_t>(turn) < threatFromTurn.size())
                ? static_cast<double>(threatFromTurn[static_cast<std::size_t>(turn)]) : 0.0;
            const double accel = includeAccelRelief
                ? std::max(0.0, baseStream - prevStream) * (1.0 - uncovered)
                : 0.0;
            return baseStream * uncovered + accel;
        }

        double capTurnsAtHp(const ProductionEnemyUnit & enemy, std::int32_t capturePointsToCapture,
                            std::int32_t horizon, double hp) noexcept
        {
            if (hp <= 0.0)
                return static_cast<double>(horizon);
            const double effRate = std::max(
                1.0, (static_cast<double>(enemy.captureRate) * std::ceil(hp)) / UNIFIED_PROD_FULL_HP);
            return std::ceil(static_cast<double>(capturePointsToCapture) / effRate);
        }

        // Non-lethal capper hits save only capture-turn delay (after repair), never full linear stake.
        double incrementalDenialFrac(const ProductionEnemyUnit & enemy, std::int32_t capturePointsToCapture,
                                     std::int32_t horizon, std::int32_t simTurn,
                                     double startEnemyHp, double threatHpNorm,
                                     double netProgressHp, double afterEnemyHp,
                                     double & creditedDenialFrac) noexcept
        {
            const double maxFrac = std::min(1.0, startEnemyHp / threatHpNorm);
            if (maxFrac <= 0.0 || creditedDenialFrac >= maxFrac)
                return 0.0;
            if (!enemy.canCapture || enemy.captureRate <= 0)
            {
                const double delta = std::min(maxFrac - creditedDenialFrac, std::max(0.0, netProgressHp / threatHpNorm));
                creditedDenialFrac += delta;
                return delta;
            }
            double targetFrac = maxFrac;
            if (afterEnemyHp > 0.0)
            {
                const double repSteps = ProdInternal::enemyRepairSteps(enemy);
                const double effAfterHp = std::min(UNIFIED_PROD_FULL_HP, afterEnemyHp + repSteps);
                const double baseTurns = capTurnsAtHp(enemy, capturePointsToCapture, horizon, startEnemyHp);
                const double afterTurns = capTurnsAtHp(enemy, capturePointsToCapture, horizon, effAfterHp);
                const double delayTurns = std::max(0.0, afterTurns - baseTurns);
                const double remTurns = static_cast<double>(std::max<std::int32_t>(1, horizon - simTurn));
                targetFrac = std::min(maxFrac, maxFrac * (delayTurns / remTurns));
            }
            const double delta = std::max(0.0, targetFrac - creditedDenialFrac);
            creditedDenialFrac += delta;
            return delta;
        }

        std::uint8_t slotForEnemy(const ProductionUnitTemplate & tmpl, bool hasSplitAmmo, int enemyIdx) noexcept
        {
            if (!hasSplitAmmo || enemyIdx < 0 || static_cast<std::size_t>(enemyIdx) >= tmpl.weaponSlotVsEnemy.size())
                return 0;
            const std::uint8_t sl = tmpl.weaponSlotVsEnemy[static_cast<std::size_t>(enemyIdx)];
            if (sl == 1 && tmpl.maxAmmo1 >= 0)
                return 1;
            if (sl == 2 && tmpl.maxAmmo2 >= 0)
                return 2;
            return 0;
        }

        std::int32_t ammoLeftForEnemy(const CombatSimContext & ctx, int enemyIdx) noexcept
        {
            const std::uint8_t sl = slotForEnemy(ctx.tmpl, ctx.hasSplitAmmo, enemyIdx);
            if (sl == 1)
                return ctx.remAmmo1;
            if (sl == 2)
                return ctx.remAmmo2;
            return ctx.remAmmo;
        }

        bool hasAnyAmmoLeft(const CombatSimContext & ctx) noexcept
        {
            return ctx.hasSplitAmmo ? (ctx.remAmmo1 > 0 || ctx.remAmmo2 > 0 || ctx.remAmmo > 0) : (ctx.remAmmo > 0);
        }

        const std::vector<std::pair<std::int32_t, TilePoint>> * computeTarget2MovesForTile(
            CombatSimContext & ctx, TilePoint origin)
        {
            if (ctx.tmpl.gridId < 0 || ctx.tmpl.gridId >= static_cast<int>(ctx.input.grids.size()) ||
                origin.x < 0 || origin.x >= ctx.input.width || origin.y < 0 || origin.y >= ctx.input.height)
            {
                return nullptr;
            }
            const std::int32_t minR = std::max<std::int32_t>(1, ctx.tmpl.minRange);
            const std::int32_t maxR = std::max<std::int32_t>(minR, ctx.tmpl.maxRange);
            const bool hasSpatialRange = !ctx.tmpl.tileMaxRange.empty();
            const std::int32_t scanMaxR = hasSpatialRange ? std::max(maxR, ctx.tmpl.maxPossibleRange) : maxR;
            const Target2MoveKey key{
                ctx.tmpl.gridId, hasSpatialRange ? -(ctx.tmplIdx + 1) : minR, scanMaxR,
                ctx.tmpl.movementPoints, origin.x, origin.y};
            if (const auto it = ctx.sc.target2MoveCache.find(key); it != ctx.sc.target2MoveCache.end())
                return &it->second;
            const bool useWorkerCache = ctx.fast.isParallelWorker || ctx.sc.frozen;
            if (useWorkerCache)
            {
                if (const auto wit = ctx.fast.workerTarget2MoveCache.find(key);
                    wit != ctx.fast.workerTarget2MoveCache.end())
                {
                    return &wit->second;
                }
            }
            const std::vector<std::int32_t> * fwdPtr = Access::getTileForward(ctx.model, ctx.tmpl.gridId, origin);
            std::vector<std::pair<std::int32_t, TilePoint>> table(
                ctx.input.enemies.size(), {UNIFIED_PROD_UNREACHABLE_TURNS, INVALID_TILE});
            if (fwdPtr != nullptr && !fwdPtr->empty())
            {
                const auto & fwd = *fwdPtr;
                const auto & grid = ctx.input.grids[static_cast<std::size_t>(ctx.tmpl.gridId)];
                const std::vector<std::int32_t> * tsPtr =
                    grid.maxEdgeCost() > 1
                    ? Access::getTurnSteppedTurns(ctx.model, ctx.tmpl.gridId, origin, ctx.tmpl.movementPoints)
                    : nullptr;
                const bool originEnterable = grid.tileEnterable(origin.x, origin.y);
                for (std::size_t ei = 0; ei < ctx.input.enemies.size(); ++ei)
                {
                    const TilePoint enemyTile = ctx.input.enemies[ei].tile;
                    if (enemyTile == INVALID_TILE)
                        continue;
                    table[ei] = Access::findBestEnemyApproachSquare(
                        ctx.model, origin, enemyTile, ctx.tmpl, fwd, tsPtr, originEnterable,
                        minR, maxR, hasSpatialRange, scanMaxR);
                }
            }
            if (useWorkerCache)
            {
                auto wit = ctx.fast.workerTarget2MoveCache.emplace(key, std::move(table)).first;
                return &wit->second;
            }
            auto it = ctx.sc.target2MoveCache.emplace(key, std::move(table)).first;
            return &it->second;
        }

        std::tuple<TilePoint, std::int32_t, std::int32_t> findNearestRefuelFrom(
            const CombatSimContext & ctx, TilePoint fromTile)
        {
            TilePoint bestPad = INVALID_TILE;
            std::int32_t bestFuel = UNIFIED_PROD_UNREACHABLE_TURNS;
            std::int32_t bestTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
            if (fromTile.x < 0 || fromTile.x >= ctx.input.width ||
                fromTile.y < 0 || fromTile.y >= ctx.input.height ||
                ctx.tmpl.gridId < 0 || ctx.tmpl.gridId >= static_cast<int>(ctx.input.grids.size()) ||
                ctx.tmpl.movementPoints <= 0)
            {
                return {bestPad, bestFuel, bestTurns};
            }
            const std::vector<std::int32_t> * fromFwd = Access::getTileForward(ctx.model, ctx.tmpl.gridId, fromTile);
            if (fromFwd == nullptr || fromFwd->empty())
                return {bestPad, bestFuel, bestTurns};
            for (int s = 0; s < static_cast<int>(ctx.input.sites.size()); ++s)
            {
                const auto & ownS = ctx.input.sites[static_cast<std::size_t>(s)];
                if (ownS.owner != OwnerSign::Ours || ownS.tile.x < 0 || ownS.tile.x >= ctx.input.width ||
                    ownS.tile.y < 0 || ownS.tile.y >= ctx.input.height)
                {
                    continue;
                }
                if (std::ranges::find(ownS.buildableTemplateIndices, ctx.tmplIdx) == ownS.buildableTemplateIndices.end())
                    continue;
                const std::size_t pCell =
                    static_cast<std::size_t>(ownS.tile.y) * static_cast<std::size_t>(ctx.input.width) +
                    static_cast<std::size_t>(ownS.tile.x);
                if (pCell >= fromFwd->size() || (*fromFwd)[pCell] >= std::numeric_limits<std::int32_t>::max())
                    continue;
                const std::int32_t rFuel = (*fromFwd)[pCell];
                const std::int32_t rTurns = Access::exactMoveTurns(
                    ctx.model, ctx.tmpl.gridId, fromTile, pCell, ctx.tmpl.movementPoints, fromFwd);
                if (rTurns < bestTurns || (rTurns == bestTurns && rFuel < bestFuel))
                {
                    bestPad = ownS.tile;
                    bestFuel = rFuel;
                    bestTurns = rTurns;
                }
            }
            return {bestPad, bestFuel, bestTurns};
        }

        void applyCoveringHardCounterAt(CombatSimContext & ctx, double & hp, TilePoint sq, int skipEi,
                                        bool screened, bool useBaseCov, std::int32_t atTurn)
        {
            if (hp <= 0.0 || sq == INVALID_TILE)
                return;
            const HardCounterSqKey hcKey{ctx.tmplIdx, sq.x, sq.y, screened};
            const std::vector<std::pair<int, double>> * hcListPtr = nullptr;
            if (const auto hcIt = ctx.sc.hardCounterAtSqCache.find(hcKey); hcIt != ctx.sc.hardCounterAtSqCache.end())
            {
                hcListPtr = &hcIt->second;
            }
            else if (ctx.fast.isParallelWorker || ctx.sc.frozen)
            {
                if (const auto wit = ctx.fast.workerHardCounterAtSqCache.find(hcKey);
                    wit != ctx.fast.workerHardCounterAtSqCache.end())
                {
                    hcListPtr = &wit->second;
                }
            }
            if (hcListPtr == nullptr)
            {
                std::vector<std::pair<int, double>> list;
                const auto & hardCounters = ctx.sc.tmplHardCounters[static_cast<std::size_t>(ctx.tmplIdx)];
                for (const auto & hc : hardCounters)
                {
                    if (screened && hc.skippedWhenScreened)
                        continue;
                    bool parkedInRange = false;
                    if (!hc.canMoveAndFire)
                    {
                        const auto & rep = ctx.input.enemies[static_cast<std::size_t>(hc.ej)];
                        const int repDist = manhattanDistance(rep.tile, sq);
                        parkedInRange = repDist >= rep.minRange && repDist <= rep.maxRange;
                        if (!parkedInRange)
                            continue;
                    }
                    if (!parkedInRange &&
                        Access::enemyAttackTurnsToTile(ctx.model, static_cast<std::size_t>(hc.ej), sq) >
                            COVER_HARD_COUNTER_RADIUS_TURNS)
                    {
                        continue;
                    }
                    list.emplace_back(hc.ej, hc.rawHit);
                }
                std::ranges::sort(list, [](const auto & a, const auto & b) { return a.second > b.second; });
                if (ctx.fast.isParallelWorker || ctx.sc.frozen)
                    hcListPtr = &ctx.fast.workerHardCounterAtSqCache.emplace(hcKey, std::move(list)).first->second;
                else
                    hcListPtr = &ctx.sc.hardCounterAtSqCache.emplace(hcKey, std::move(list)).first->second;
            }
            double bestScaledHit = 0.0;
            const double ourDefF = Access::modelUnitDefenseFactor(ctx.model, ctx.tmpl, 0, hp);
            for (const auto & [ej, rawHit] : *hcListPtr)
            {
                if (rawHit * ourDefF <= bestScaledHit)
                    break;
                const std::size_t uEj = static_cast<std::size_t>(ej);
                if (ej == skipEi || ctx.engaged[uEj] != 0 || uEj >= ctx.input.enemies.size())
                    continue;
                const auto & rep = ctx.input.enemies[uEj];
                if (rep.isProjected)
                    continue;
                const double baseC = uEj < ctx.snap.baseEnemyCoverage.size() ? ctx.snap.baseEnemyCoverage[uEj] : 0.0;
                double c = baseC;
                if (!useBaseCov && uEj < ctx.coverage.size() && ctx.coverage[uEj] > baseC)
                {
                    const std::int32_t stopT = uEj < ctx.threatStopTurns.size() ? ctx.threatStopTurns[uEj] : ctx.horizon;
                    if (stopT <= atTurn)
                        c = ctx.coverage[uEj];
                }
                const double rem = Access::enemyRemainingShare(ctx.model, rep, c);
                if (rem <= 0.0)
                    continue;
                const double eStrike = uEj < ctx.tmpl.enemyFirstStrikeVsMe.size()
                    ? ctx.tmpl.enemyFirstStrikeVsMe[uEj] : 0.0;
                const double ourCounter = uEj < ctx.tmpl.counterDamageWhenStruck.size()
                    ? ctx.tmpl.counterDamageWhenStruck[uEj] : 0.0;
                if (ProdInternal::inlineEnemyFirstStrikeNetThreatAtHp(
                        ctx.tmpl, rep, hp, rep.hp * rem, eStrike, ourCounter, rep.minRange,
                        ctx.input.useAdvanceWars4DamageFormula, ctx.input.terrainDefensePerStarPct,
                        ctx.input.hpDefenseReduction) <= 0.0)
                {
                    continue;
                }
                const double effHit = rawHit * rem * ourDefF;
                if (effHit > bestScaledHit)
                    bestScaledHit = effHit;
            }
            const double worstHardHit = std::min(hp, bestScaledHit);
            if (worstHardHit > 0.0)
                hp = std::max(0.0, hp - worstHardHit);
        }

        void applyEnemyOwnTurnReply(const CombatSimContext & ctx, const ProductionEnemyUnit & enemy,
                                    double eStrike, double counterDmg, bool speculativeUnbuiltAir,
                                    double threatStreamAtTurn, double startEnemyHp, double threatHpNorm,
                                    std::int32_t simTurn, double bookFrac,
                                    double & simHp, double & simEnemyHp,
                                    double & minEnemyHpReached, double & remainingCapHp,
                                    double & creditedDenialFrac,
                                    double & targetGain, double & targetDenialGain)
        {
            const double ourDefF = Access::modelUnitDefenseFactor(ctx.model, ctx.tmpl, 0, simHp);
            const double eHitHp = std::min(
                simHp, (eStrike * (simEnemyHp / UNIFIED_PROD_FULL_HP) * ourDefF) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
            if (eHitHp <= 0.0)
                return;
            const double afterUs = std::max(0.0, simHp - eHitHp);
            const double eUsLoss = (static_cast<double>(ctx.unitCost) * eHitHp) / UNIFIED_PROD_FULL_HP;
            double cCapLoss = 0.0;
            double cDenial = 0.0;
            double afterE = simEnemyHp;
            double cCredited = 0.0;
            double trialDenialFrac = creditedDenialFrac;
            bool countered = false;
            if (afterUs > 0.0 && counterDmg > 0.0 &&
                ProdInternal::canDefenderCounter(enemy.minRange, ctx.tmpl.minRange, ctx.tmpl.maxRange,
                                                 ctx.tmpl.canCounterOnRangeAttacks))
            {
                const double cHp = std::min(
                    simEnemyHp,
                    (counterDmg * (afterUs / UNIFIED_PROD_FULL_HP) *
                     Access::modelDefenderFactor(ctx.model, enemy, simEnemyHp)) /
                        UNIFIED_PROD_HP_PERCENT_PER_STEP);
                afterE = std::max(0.0, simEnemyHp - cHp);
                const double cProgress = std::max(0.0, minEnemyHpReached - afterE);
                cCredited = std::min(remainingCapHp, cHp);
                cCapLoss = speculativeUnbuiltAir
                    ? 0.0
                    : (static_cast<double>(enemy.replacementCost) * cCredited) / UNIFIED_PROD_FULL_HP;
                const double cDenialFrac = incrementalDenialFrac(
                    enemy, ctx.input.capturePointsToCapture, ctx.horizon, simTurn,
                    startEnemyHp, threatHpNorm, cProgress, afterE, trialDenialFrac);
                cDenial = threatStreamAtTurn * cDenialFrac;
                countered = true;
            }
            if (eUsLoss <= cCapLoss)
                return;
            // Enemy-initiated attacks cannot manufacture net-positive gain via counter-fire denial.
            const double effDenial = std::min(cDenial, std::max(0.0, (eUsLoss - cCapLoss) * bookFrac));
            if (countered)
            {
                minEnemyHpReached = std::min(minEnemyHpReached, afterE);
                remainingCapHp = std::max(0.0, remainingCapHp - cCredited);
                creditedDenialFrac = trialDenialFrac;
                simEnemyHp = afterE;
            }
            simHp = afterUs;
            targetGain += (cCapLoss - eUsLoss) * bookFrac + effDenial;
            targetDenialGain += effDenial;
        }

        void applyFastApproachAmbush(const CombatSimContext & ctx, const ProductionEnemyUnit & enemy,
                                     double eStrike, double counterDmg, bool speculativeUnbuiltAir,
                                     double threatStreamAtTurn, double startEnemyHp, double threatHpNorm,
                                     std::int32_t simTurn, double bookFrac,
                                     double & simHp, double & simEnemyHp,
                                     double & creditedDenialFrac,
                                     double & targetGain, double & targetDenialGain)
        {
            if (eStrike <= 0.0 || simEnemyHp <= 0.0)
                return;
            const double dealtToUs = std::min(
                simHp,
                (eStrike * (simEnemyHp / UNIFIED_PROD_FULL_HP) *
                 Access::modelUnitDefenseFactor(ctx.model, ctx.tmpl, 0, simHp)) /
                    UNIFIED_PROD_HP_PERCENT_PER_STEP);
            const double afterUs = std::max(0.0, simHp - dealtToUs);
            const double usLoss = (static_cast<double>(ctx.unitCost) * dealtToUs) / UNIFIED_PROD_FULL_HP;
            double cHp = 0.0;
            double cCapGain = 0.0;
            double cDenial = 0.0;
            double trialDenialFrac = creditedDenialFrac;
            if (ProdInternal::canDefenderCounter(enemy.minRange, ctx.tmpl.minRange, ctx.tmpl.maxRange,
                                                 ctx.tmpl.canCounterOnRangeAttacks) &&
                afterUs > 0.0)
            {
                cHp = counterDmg > 0.0
                    ? std::min(simEnemyHp,
                               (counterDmg * (afterUs / UNIFIED_PROD_FULL_HP) *
                                Access::modelDefenderFactor(ctx.model, enemy, simEnemyHp)) /
                                   UNIFIED_PROD_HP_PERCENT_PER_STEP)
                    : 0.0;
                cCapGain = speculativeUnbuiltAir
                    ? 0.0
                    : (static_cast<double>(enemy.replacementCost) * cHp) / UNIFIED_PROD_FULL_HP;
                const double afterE = std::max(0.0, simEnemyHp - cHp);
                const double cDenialFrac = incrementalDenialFrac(
                    enemy, ctx.input.capturePointsToCapture, ctx.horizon, simTurn,
                    startEnemyHp, threatHpNorm, cHp, afterE, trialDenialFrac);
                cDenial = threatStreamAtTurn * cDenialFrac;
            }
            // Enemy declines an ambush whose expected trade loses capital against our counter-fire.
            if (usLoss <= cCapGain)
                return;
            const double effDenial = std::min(cDenial, std::max(0.0, (usLoss - cCapGain) * bookFrac));
            simHp = afterUs;
            simEnemyHp = std::max(0.0, simEnemyHp - cHp);
            creditedDenialFrac = trialDenialFrac;
            targetGain += (cCapGain - usLoss) * bookFrac + effDenial;
            targetDenialGain += effDenial;
        }

        std::int32_t factoryCounterArriveAtTile(const CombatSimContext & ctx,
                                                const FastCache::FactoryCounterEntry & fc,
                                                TilePoint targetSq)
        {
            if (targetSq == INVALID_TILE || fc.enemySiteIdx < 0 || fc.counterTmplIdx < 0 ||
                static_cast<std::size_t>(fc.counterTmplIdx) >= ctx.input.templates.size() ||
                ctx.input.width <= 0 || ctx.input.height <= 0)
            {
                return ctx.spawnTurn + fc.counterArriveTurns;
            }
            const auto & ct = ctx.input.templates[static_cast<std::size_t>(fc.counterTmplIdx)];
            if (ct.movementPoints <= 0 || ct.gridId < 0 || ct.gridId >= static_cast<int>(ctx.input.grids.size()) ||
                fc.enemySiteIdx >= static_cast<int>(ctx.input.sites.size()))
            {
                return UNIFIED_PROD_UNREACHABLE_TURNS;
            }
            const std::vector<std::int32_t> * ctFwd = Access::getSiteForward(ctx.model, ct.gridId, fc.enemySiteIdx);
            const std::int32_t ctMinR = std::max<std::int32_t>(1, ct.minRange);
            const std::int32_t ctMaxR = std::max(ctMinR, ct.maxRange);
            const std::int32_t ctTurns = Access::exactMoveTurnsToRing(
                ctx.model, ct.gridId, ctx.input.sites[static_cast<std::size_t>(fc.enemySiteIdx)].tile, targetSq,
                ctMinR, ctMaxR, ct.movementPoints, nullptr, ctFwd);
            if (ctTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                return UNIFIED_PROD_UNREACHABLE_TURNS;
            return ctx.spawnTurn + 1 + ctTurns + ((ctTurns > 0 && !ct.canMoveAndFire) ? 1 : 0);
        }

        struct CoveredReliefResult
        {
            double netGain{0.0};
            double denialGain{0.0};
            double afterHp{0.0};
            std::int32_t endTurn{0};
            SmallClaimedCoverage relief;
        };

        std::vector<CoveredReliefBand> availableReliefBands(std::span<const CoveredReliefBand> bands,
                                                           std::size_t enemy, double covered,
                                                           std::int32_t fallbackStop)
        {
            std::vector<CoveredReliefBand> available;
            const auto first = std::ranges::lower_bound(bands, enemy, {}, &CoveredReliefBand::enemyIdx);
            const auto last = std::ranges::upper_bound(bands, enemy, {}, &CoveredReliefBand::enemyIdx);
            double cursor = 0.0;
            for (auto it = first; it != last && cursor < covered; ++it)
            {
                const auto begin = std::clamp(it->begin, cursor, covered);
                const auto end = std::clamp(it->end, begin, covered);
                if (cursor < begin)
                    available.push_back({enemy, cursor, begin, fallbackStop});
                if (begin < end)
                    available.push_back({enemy, begin, end, it->stopTurn});
                cursor = end;
            }
            if (cursor < covered)
                available.push_back({enemy, cursor, covered, fallbackStop});
            // Coverage stores HP mass, so shots may advance the latest
            // remaining stop before advancing a share already stopped earlier.
            const auto latestFirst = [](const auto & a, const auto & b) { return a.stopTurn > b.stopTurn; };
            if (!std::ranges::is_sorted(available, latestFirst))
                std::ranges::stable_sort(available, latestFirst);
            return available;
        }

        double bookCoveredRelief(std::span<const CoveredReliefBand> available, std::size_t & nextBand,
                                 double & cursor, double progress, std::int32_t turn, std::int32_t horizon,
                                 SmallClaimedCoverage & edits)
        {
            const auto book = shotTimeFracAt(horizon, turn);
            double delta = 0.0;
            while (progress > 0.0 && nextBand < available.size())
            {
                const auto & band = available[nextBand];
                const auto begin = std::max(cursor, band.begin);
                const auto mass = std::min(progress, band.end - begin);
                const auto end = std::min(band.end, begin + mass);
                const auto oldBook = shotTimeFracAt(horizon, band.stopTurn);
                if (end > begin && book > oldBook)
                {
                    delta += (end - begin) * (book - oldBook);
                    edits.push_back({band.enemyIdx, 0.0, turn, begin, end});
                }
                cursor = end;
                progress -= mass;
                if (end >= band.end)
                {
                    ++nextBand;
                    if (nextBand < available.size())
                        cursor = available[nextBand].begin;
                }
            }
            return delta;
        }

        CoveredReliefResult evaluateCoveredEnemyRelief(
            const CombatSimContext & ctx, const ProductionEnemyUnit & enemy,
            std::size_t ei, double cov, std::int32_t prevStopTurn,
            std::int32_t fireTurn, double curHp, std::int32_t startAmmo,
            TilePoint bestSq, double baseDmg, double retDmg,
            bool openFieldMobile, bool fasterFleeingEnemy,
            bool speculativeUnbuiltAir, bool indirectCanBeRetaliated,
            bool screenIntactNow, double eStrike, bool useBaseCoverage = false)
        {
            CoveredReliefResult out;
            out.afterHp = curHp;
            out.endTurn = fireTurn;
            if (cov <= 0.0 || speculativeUnbuiltAir ||
                enemy.hp <= 0.0 || enemy.replacementCost <= 0 || baseDmg <= 0.0)
            {
                return out;
            }
            const double coveredShare = std::min(1.0, std::max(0.0, cov));
            const auto bands = useBaseCoverage ? std::span<const CoveredReliefBand>{} : ctx.coveredRelief;
            const auto & threatFromTurn = Access::enemyThreatFromTurn(ctx.model)[ei];
            const auto & perTurnThreats = Access::enemyPerTurnThreat(ctx.model);
            const double perTurnThreat = ei < perTurnThreats.size()
                ? static_cast<double>(perTurnThreats[ei]) : 0.0;
            const double prevStream =
                (prevStopTurn > 0 && static_cast<std::size_t>(prevStopTurn) < threatFromTurn.size())
                ? static_cast<double>(threatFromTurn[static_cast<std::size_t>(prevStopTurn)]) : 0.0;
            std::span<const CoveredReliefBand> available;
            std::array singleBand{CoveredReliefBand{ei, 0.0, coveredShare, prevStopTurn}};
            std::vector<CoveredReliefBand> fallback;
            if (perTurnThreat > 0.0)
            {
                const auto first = std::ranges::lower_bound(bands, ei, {}, &CoveredReliefBand::enemyIdx);
                const auto last = std::ranges::upper_bound(bands, ei, {}, &CoveredReliefBand::enemyIdx);
                if (first == last)
                    available = singleBand;
                else if (first->begin == 0.0 && std::prev(last)->end == coveredShare)
                    available = {first, last};
                else
                {
                    fallback = availableReliefBands(bands, ei, coveredShare, prevStopTurn);
                    available = fallback;
                }
            }
            std::size_t nextBand = 0;
            double reliefCursor = 0.0;
            const std::int32_t attackDist = bestSq != INVALID_TILE
                ? std::max<std::int32_t>(ctx.tmpl.minRange, manhattanDistance(bestSq, enemy.tile))
                : ctx.tmpl.minRange;
            const bool canDirectCtr = ProdInternal::canDefenderCounter(
                attackDist, enemy.minRange, enemy.maxRange, enemy.canCounterOnRangeAttacks);
            const double enemyFullHp = std::max(MIN_THREAT_HP_NORM, enemy.hp);

            double simHp = curHp;
            double simEnemyHp = enemy.hp;
            double minEnemyReached = enemy.hp;
            double remCapHp = enemy.hp;
            double creditedFullDenialFrac = 0.0;
            std::int32_t simTurn = fireTurn;
            std::int32_t simAmmo = startAmmo;
            double fullUncovRef = 0.0;
            double covReliefRaw = 0.0;
            double covDenialRaw = 0.0;
            double covAfterHp = curHp;
            std::int32_t covEndTurn = fireTurn;

            while (simTurn < ctx.horizon && simHp > 0.0 && simEnemyHp > 0.0 && simAmmo > 0)
            {
                if ((openFieldMobile || fasterFleeingEnemy) && simTurn > fireTurn)
                    break;
                const double scaledDmg =
                    baseDmg * (simHp / UNIFIED_PROD_FULL_HP) * Access::modelDefenderFactor(ctx.model, enemy, simEnemyHp);
                const double dealtHp = std::min(simEnemyHp, scaledDmg / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                if (dealtHp <= 0.0)
                    break;
                const double afterEnemyHp = std::max(0.0, simEnemyHp - dealtHp);
                const double progressHp = std::max(0.0, minEnemyReached - afterEnemyHp);
                minEnemyReached = std::min(minEnemyReached, afterEnemyHp);
                const double creditedCapHp = std::min(remCapHp, dealtHp);
                remCapHp = std::max(0.0, remCapHp - creditedCapHp);
                const double enemyCapLoss =
                    (static_cast<double>(enemy.replacementCost) * creditedCapHp) / UNIFIED_PROD_FULL_HP;
                const double baseStream =
                    (simTurn > 0 && static_cast<std::size_t>(simTurn) < threatFromTurn.size())
                    ? static_cast<double>(threatFromTurn[static_cast<std::size_t>(simTurn)]) : 0.0;
                double trialDenialFrac = creditedFullDenialFrac;
                const double fullDenialFrac = incrementalDenialFrac(
                    enemy, ctx.input.capturePointsToCapture, ctx.horizon, simTurn,
                    enemy.hp, enemyFullHp, progressHp, afterEnemyHp, trialDenialFrac);
                const double fullDenial = baseStream * fullDenialFrac;
                double ourCounterLoss = 0.0;
                double retHp = 0.0;
                if (canDirectCtr && afterEnemyHp > 0.0 && retDmg > 0.0)
                {
                    const double ourDefF = Access::modelUnitDefenseFactor(ctx.model, ctx.tmpl, 0, simHp);
                    const double scaledRet = retDmg * (afterEnemyHp / UNIFIED_PROD_FULL_HP) * ourDefF;
                    retHp = std::min(simHp, scaledRet / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                    ourCounterLoss = (static_cast<double>(ctx.unitCost) * retHp) / UNIFIED_PROD_FULL_HP;
                }
                else if (indirectCanBeRetaliated && afterEnemyHp > 0.0 && !screenIntactNow && eStrike > 0.0)
                {
                    const double ourDefF = Access::modelUnitDefenseFactor(ctx.model, ctx.tmpl, 0, simHp);
                    const double scaledStrike = eStrike * (afterEnemyHp / UNIFIED_PROD_FULL_HP) * ourDefF;
                    retHp = std::min(simHp, scaledStrike / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                    ourCounterLoss = (static_cast<double>(ctx.unitCost) * retHp) / UNIFIED_PROD_FULL_HP;
                }
                const double bookFrac = shotTimeFracAt(ctx.horizon, simTurn);
                const double fullStepNet = (enemyCapLoss - ourCounterLoss) * bookFrac + fullDenial;
                if (fullStepNet <= 0.0)
                    break;
                creditedFullDenialFrac = trialDenialFrac;
                fullUncovRef += fullStepNet;
                const double coveredProgress = coveredShare * (progressHp / enemyFullHp);
                const double accelDenial = simTurn < prevStopTurn
                    ? std::max(0.0, baseStream - prevStream) * coveredShare * fullDenialFrac : 0.0;
                // A later quote can use only the remaining dated liability.
                SmallClaimedCoverage stepRelief;
                const double dKoursSaved = perTurnThreat * bookCoveredRelief(
                    available, nextBand, reliefCursor, coveredProgress, simTurn, ctx.horizon, stepRelief);
                const double covStepNet = accelDenial + dKoursSaved - ourCounterLoss * bookFrac * coveredShare;
                if (covStepNet > 0.0)
                {
                    covReliefRaw += covStepNet;
                    covDenialRaw += accelDenial;
                    covAfterHp = std::max(0.0, simHp - retHp);
                    covEndTurn = simTurn + 1;
                    for (const auto & claim : stepRelief.span())
                        out.relief.push_back(claim);
                }
                simEnemyHp = afterEnemyHp;
                simHp = std::max(0.0, simHp - retHp);
                if (simEnemyHp > 0.0)
                {
                    const double repSteps = ProdInternal::enemyRepairSteps(enemy);
                    if (repSteps > 0.0)
                        simEnemyHp = std::min(UNIFIED_PROD_FULL_HP, simEnemyHp + repSteps);
                }
                ++simTurn;
                --simAmmo;
            }
            if (covReliefRaw > 0.0 && fullUncovRef > 0.0)
            {
                const double cappedRelief = std::min(covReliefRaw, fullUncovRef * coveredShare);
                out.netGain = cappedRelief;
                out.denialGain = std::min(covDenialRaw, cappedRelief);
                out.afterHp = covAfterHp;
                out.endTurn = covEndTurn;
            }
            return out;
        }

        double target1RiskAdjustedRate(const CombatSimContext & ctx, int targetEi, TilePoint bestSq,
                                     std::int32_t fireTurn, double targetGain, std::int32_t turnsUsed,
                                     bool screened, bool useBaseCov);

        bool simulateDirectTarget1Entry(CombatSimContext & ctx, std::uint16_t origIdx, double cov,
                                        std::int32_t prevStopTurn, bool useBaseCov,
                                        FastCache::BaseT1Entry & entryOut)
        {
            const auto & te = ctx.meta.targetableEnemies[origIdx];
            if (ctx.meta.maroonedGroundLandmass && !ctx.canUseCombatBoard && te.escapableOffshoreNaval)
                return false;
            const int ei = te.ei;
            const std::int32_t minFireCheck =
                std::max(ctx.spawnTurn + 1 + te.firstMoveTurns + te.minSetupTurn, te.earliestEngage + te.minSetupTurn);
            if (minFireCheck >= ctx.horizon)
                return false;
            const auto & enemy = ctx.input.enemies[static_cast<std::size_t>(ei)];
            const double remaining = Access::enemyRemainingShare(ctx.model, enemy, cov);
            const std::int32_t moveTurns = te.firstMoveTurns;
            const std::int32_t frontSlots = Access::totalFrontDirectSlots(ctx.model) > 0
                ? Access::totalFrontDirectSlots(ctx.model) : enemy.directAttackSlots;
            const bool congestedDirectChoke = ctx.isGroundDirect && !enemy.bypassesGroundScreen &&
                frontSlots > 0 && ctx.effDirectVehicles > frontSlots;
            const std::int32_t chokeQueueTurns = congestedDirectChoke
                ? ((ctx.effDirectVehicles - 1) / frontSlots)
                : 0;
            const std::int32_t fireTurn =
                std::max(ctx.spawnTurn + std::max<std::int32_t>(1, moveTurns) + chokeQueueTurns, te.earliestEngage);
            if (fireTurn >= ctx.horizon)
                return false;
            const TilePoint bestSq = te.firstBestSq;
            const std::int32_t startSlotAmmo = ammoLeftForEnemy(ctx, ei);
            const bool specAir = te.speculativeUnbuiltAir ||
                (!ctx.hasUncoveredLiveAir && enemy.isProjected &&
                 ProdInternal::isAirUnitType(enemy.unitType, enemy.bypassesGroundScreen));
            auto relief = evaluateCoveredEnemyRelief(
                ctx, enemy, static_cast<std::size_t>(ei), cov, prevStopTurn, fireTurn,
                UNIFIED_PROD_FULL_HP, startSlotAmmo, bestSq, te.baseDmg, te.retDmg,
                te.openFieldMobile, te.fasterFleeingEnemy, specAir,
                false, false, te.eStrike, useBaseCov);
            if (remaining <= 0.0 && relief.netGain <= 0.0)
                return false;
            const double uncovered = std::max(0.0, 1.0 - std::max(0.0, cov));
            const double arrivalBookFrac = shotTimeFracAt(ctx.horizon, fireTurn);
            const double startEnemyHp = enemy.hp * remaining;
            double simHp = UNIFIED_PROD_FULL_HP;
            double simEnemyHp = startEnemyHp;
            double creditedDenialFrac = 0.0;
            std::int32_t simTurn = fireTurn;
            std::int32_t simAmmo = startSlotAmmo;
            double targetGain = 0.0;
            double targetDenialGain = 0.0;
            const auto & threatFromTurn = Access::enemyThreatFromTurn(ctx.model)[static_cast<std::size_t>(ei)];
            const double prevStream =
                (prevStopTurn > 0 && static_cast<std::size_t>(prevStopTurn) < threatFromTurn.size())
                ? static_cast<double>(threatFromTurn[static_cast<std::size_t>(prevStopTurn)]) : 0.0;
            const double threatHpNorm = std::max(MIN_THREAT_HP_NORM, remaining * UNIFIED_PROD_FULL_HP);
            if (remaining > 0.0 && moveTurns > 1 && !enemy.canMoveAndFire && enemy.maxRange >= 2)
            {
                if (te.eStrike > 0.0 && simEnemyHp > 0.0)
                {
                    const std::int32_t moveStep = std::max<std::int32_t>(1, ctx.tmpl.movementPoints);
                    const std::int32_t ringSpan = std::max<std::int32_t>(1, enemy.maxRange - enemy.minRange + 1);
                    std::int32_t forcedShots = ringSpan / moveStep;
                    if (ctx.siteTile != INVALID_TILE)
                    {
                        const std::int32_t aDist = manhattanDistance(enemy.tile, ctx.siteTile);
                        if (aDist >= enemy.minRange && aDist <= enemy.maxRange)
                            forcedShots = std::max<std::int32_t>(1, forcedShots);
                    }
                    forcedShots = std::min(moveTurns - 1, forcedShots);
                    for (std::int32_t s = 0; s < forcedShots && simHp > 0.0; ++s)
                    {
                        const double dealtToUs = std::min(
                            simHp,
                            (te.eStrike * (simEnemyHp / UNIFIED_PROD_FULL_HP) *
                             Access::modelUnitDefenseFactor(ctx.model, ctx.tmpl, 0, simHp)) /
                                UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        simHp = std::max(0.0, simHp - dealtToUs);
                        targetGain -= ((static_cast<double>(ctx.unitCost) * dealtToUs) / UNIFIED_PROD_FULL_HP) *
                            arrivalBookFrac;
                    }
                }
            }
            else if (remaining > 0.0 && moveTurns > 1 && enemy.directAttackSlots > 1 && enemy.canMoveAndFire &&
                     Access::enemyAttackTurnsToTile(ctx.model, static_cast<std::size_t>(ei), ctx.siteTile) < moveTurns)
            {
                applyFastApproachAmbush(
                    ctx, enemy, te.eStrike, te.counterDmg, specAir,
                    marginalThreatStreamAt(threatFromTurn, uncovered, prevStream, simTurn, false),
                    startEnemyHp, threatHpNorm, simTurn, arrivalBookFrac,
                    simHp, simEnemyHp, creditedDenialFrac, targetGain, targetDenialGain);
            }
            bool coverCounterApplied = false;
            double minEnemyHpReached = simEnemyHp;
            double remainingCapHp = simEnemyHp;
            while (simTurn < ctx.horizon && simHp > 0.0 && simEnemyHp > 0.0 && simAmmo > 0)
            {
                if ((te.openFieldMobile || te.fasterFleeingEnemy) && simTurn > fireTurn)
                    break;
                const double scaledDmg =
                    te.baseDmg * (simHp / UNIFIED_PROD_FULL_HP) * Access::modelDefenderFactor(ctx.model, enemy, simEnemyHp);
                const double dealtHp = std::min(simEnemyHp, scaledDmg / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                if (dealtHp <= 0.0)
                    break;
                const double afterEnemyHp = std::max(0.0, simEnemyHp - dealtHp);
                const double netProgressHp = std::max(0.0, minEnemyHpReached - afterEnemyHp);
                minEnemyHpReached = std::min(minEnemyHpReached, afterEnemyHp);
                const double creditedCapHp = std::min(remainingCapHp, dealtHp);
                remainingCapHp = std::max(0.0, remainingCapHp - creditedCapHp);
                const double enemyCapLoss = specAir
                    ? 0.0
                    : (static_cast<double>(enemy.replacementCost) * creditedCapHp) / UNIFIED_PROD_FULL_HP;
                double trialDenialFrac = creditedDenialFrac;
                const double denialFrac = incrementalDenialFrac(
                    enemy, ctx.input.capturePointsToCapture, ctx.horizon, simTurn,
                    startEnemyHp, threatHpNorm, netProgressHp, afterEnemyHp, trialDenialFrac);
                const double denialSaved =
                    marginalThreatStreamAt(threatFromTurn, uncovered, prevStream, simTurn, false) * denialFrac;
                double ourCounterLoss = 0.0;
                double retHp = 0.0;
                if (afterEnemyHp > 0.0 && te.retDmg > 0.0)
                {
                    const double ourDefF = Access::modelUnitDefenseFactor(ctx.model, ctx.tmpl, 0, simHp);
                    const double scaledRet = te.retDmg * (afterEnemyHp / UNIFIED_PROD_FULL_HP) * ourDefF;
                    retHp = std::min(simHp, scaledRet / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                    ourCounterLoss = (static_cast<double>(ctx.unitCost) * retHp) / UNIFIED_PROD_FULL_HP;
                }
                const double bookFrac = shotTimeFracAt(ctx.horizon, simTurn);
                const double stepNet = (enemyCapLoss - ourCounterLoss) * bookFrac + denialSaved;
                if (stepNet <= 0.0)
                    break;
                creditedDenialFrac = trialDenialFrac;
                targetGain += stepNet;
                targetDenialGain += denialSaved;
                simEnemyHp = afterEnemyHp;
                simHp = std::max(0.0, simHp - retHp);
                if (simEnemyHp > 0.0)
                {
                    const double repSteps = ProdInternal::enemyRepairSteps(enemy);
                    if (repSteps > 0.0)
                        simEnemyHp = std::min(UNIFIED_PROD_FULL_HP, simEnemyHp + repSteps);
                }
                if (!coverCounterApplied && te.retDmg <= 0.0 && simEnemyHp > 0.0)
                {
                    coverCounterApplied = true;
                    applyCoveringHardCounterAt(ctx, simHp, bestSq, ei, false, useBaseCov, simTurn);
                }
                if (simHp > 0.0 && simEnemyHp > 0.0 && !(te.openFieldMobile || te.fasterFleeingEnemy) &&
                    enemy.canMoveAndFire && te.eStrike > 0.0 && simTurn + 1 < ctx.horizon)
                {
                    applyEnemyOwnTurnReply(
                        ctx, enemy, te.eStrike, te.counterDmg, specAir,
                        marginalThreatStreamAt(threatFromTurn, uncovered, prevStream, simTurn, false),
                        startEnemyHp, threatHpNorm, simTurn, bookFrac,
                        simHp, simEnemyHp, minEnemyHpReached, remainingCapHp, creditedDenialFrac,
                        targetGain, targetDenialGain);
                }
                ++simTurn;
                --simAmmo;
            }
            if (relief.netGain > 0.0)
            {
                if (targetGain <= 0.0)
                {
                    simHp = relief.afterHp;
                    simTurn = std::max(simTurn, relief.endTurn);
                }
                targetGain += relief.netGain;
                targetDenialGain += relief.denialGain;
            }
            if (!coverCounterApplied && targetGain > 0.0)
            {
                coverCounterApplied = true;
                applyCoveringHardCounterAt(ctx, simHp, bestSq, ei, false, useBaseCov, fireTurn);
            }
            if (targetGain <= 0.0)
                return false;
            const std::int32_t turnsUsed = std::max<std::int32_t>(1, simTurn - (ctx.spawnTurn + 1));
            entryOut.ei = ei;
            entryOut.origIdx = origIdx;
            entryOut.rate = target1RiskAdjustedRate(
                ctx, ei, bestSq, fireTurn, targetGain, turnsUsed, false, useBaseCov);
            entryOut.gain = targetGain;
            entryOut.denialGain = targetDenialGain;
            entryOut.relief = std::move(relief.relief);
            entryOut.afterHp = simHp;
            entryOut.claimedFrac = enemy.hp > 0.0
                ? std::max(0.0, std::min(remaining, (startEnemyHp - minEnemyHpReached) / enemy.hp))
                : 0.0;
            entryOut.endTurn = simTurn;
            entryOut.fireTurn = fireTurn;
            entryOut.ammoSpent = startSlotAmmo - simAmmo;
            entryOut.engageSq = bestSq;
            entryOut.openFieldMobile = te.openFieldMobile;
            return true;
        }

        void applyAmbushListDamage(const CombatSimContext & ctx,
                                   const std::vector<FastCache::AmbushEnemyEntry> & list,
                                   bool checkScreenWall, bool setupScreened, std::int32_t simScreenBodies,
                                   TilePoint bestSq, std::int32_t ambushWindow, double simHp,
                                   double & bestAmbushLoss, double & bestAmbushHpLoss)
        {
            for (const auto & entry : list)
            {
                const std::size_t ej = static_cast<std::size_t>(entry.ej);
                if (checkScreenWall && setupScreened &&
                    Access::enemyBlockedByScreenWall(
                        ctx.model, ej, simScreenBodies, ctx.hasDirectParity, ctx.domainFrontSlots))
                {
                    continue;
                }
                const double ambCov = ej < ctx.coverage.size() ? ctx.coverage[ej] : 0.0;
                const double ambRem = std::max(0.0, 1.0 - std::max(0.0, ambCov));
                if (ambRem <= 0.0 ||
                    Access::enemyAttackTurnsToTile(ctx.model, ej, bestSq) > ambushWindow)
                {
                    continue;
                }
                const double ambHp = ctx.input.enemies[ej].hp * ambRem;
                const double dealtToUs = std::min(
                    simHp,
                    (entry.strike * (ambHp / UNIFIED_PROD_FULL_HP) *
                     Access::modelUnitDefenseFactor(ctx.model, ctx.tmpl, 0, simHp)) /
                        UNIFIED_PROD_HP_PERCENT_PER_STEP);
                const double loss = (static_cast<double>(ctx.unitCost) * dealtToUs) / UNIFIED_PROD_FULL_HP;
                if (loss > bestAmbushLoss)
                {
                    bestAmbushLoss = loss;
                    bestAmbushHpLoss = dealtToUs;
                }
            }
        }

        void applySetupAmbushDamage(const CombatSimContext & ctx, bool screenedWall, bool firstTarget,
                                    const FastCache::TargetableEnemyEntry * tePtr, TilePoint bestSq,
                                    std::int32_t fireTurn, std::int32_t simTurn,
                                    double & simHp, std::int32_t & simScreenBodies, double & targetGain)
        {
            bool setupScreened = screenedWall;
            if (screenedWall && !ctx.hasDirectParity && ctx.simulAttackers > 0)
            {
                if (simScreenBodies - ctx.simulAttackers >= ctx.reqScreenBodies)
                {
                    targetGain -= static_cast<double>(ctx.simulAttackers) *
                        static_cast<double>(ctx.minScreenUnitCost) *
                        shotTimeFracAt(ctx.horizon, simTurn);
                    simScreenBodies -= ctx.simulAttackers;
                }
                else
                {
                    setupScreened = false;
                }
            }
            double bestAmbushLoss = 0.0;
            double bestAmbushHpLoss = 0.0;
            const std::int32_t ambushWindow = fireTurn - ctx.spawnTurn;
            if (firstTarget && tePtr != nullptr)
            {
                const std::size_t ambEnd =
                    static_cast<std::size_t>(tePtr->ambushOff) + static_cast<std::size_t>(tePtr->ambushLen);
                for (std::size_t ai = tePtr->ambushOff; ai < ambEnd; ++ai)
                {
                    const auto & entry = ctx.meta.firstTargetAmbushPool[ai];
                    if (entry.unscreenedOnly && setupScreened &&
                        Access::enemyBlockedByScreenWall(
                            ctx.model, static_cast<std::size_t>(entry.ej),
                            simScreenBodies, ctx.hasDirectParity, ctx.domainFrontSlots))
                    {
                        continue;
                    }
                    if (entry.attackTurns > ambushWindow)
                        continue;
                    const std::size_t ej = static_cast<std::size_t>(entry.ej);
                    const double ambCov = ej < ctx.coverage.size() ? ctx.coverage[ej] : 0.0;
                    const double ambRem = std::max(0.0, 1.0 - std::max(0.0, ambCov));
                    if (ambRem <= 0.0)
                        continue;
                    const double ambHp = ctx.input.enemies[ej].hp * ambRem;
                    const double dealtToUs = std::min(
                        simHp,
                        (entry.strike * (ambHp / UNIFIED_PROD_FULL_HP) *
                         Access::modelUnitDefenseFactor(ctx.model, ctx.tmpl, 0, simHp)) /
                            UNIFIED_PROD_HP_PERCENT_PER_STEP);
                    const double loss = (static_cast<double>(ctx.unitCost) * dealtToUs) / UNIFIED_PROD_FULL_HP;
                    if (loss > bestAmbushLoss)
                    {
                        bestAmbushLoss = loss;
                        bestAmbushHpLoss = dealtToUs;
                    }
                }
            }
            else
            {
                const std::size_t tmplU = static_cast<std::size_t>(ctx.tmplIdx);
                if (tmplU < ctx.sc.tmplAmbushAlways.size())
                {
                    applyAmbushListDamage(ctx, ctx.sc.tmplAmbushAlways[tmplU], false, setupScreened,
                                          simScreenBodies, bestSq, ambushWindow, simHp,
                                          bestAmbushLoss, bestAmbushHpLoss);
                }
                if (tmplU < ctx.sc.tmplAmbushUnscreened.size())
                {
                    applyAmbushListDamage(ctx, ctx.sc.tmplAmbushUnscreened[tmplU], true, setupScreened,
                                          simScreenBodies, bestSq, ambushWindow, simHp,
                                          bestAmbushLoss, bestAmbushHpLoss);
                }
            }
            simHp = std::max(0.0, simHp - bestAmbushHpLoss);
            targetGain -= bestAmbushLoss * shotTimeFracAt(ctx.horizon, simTurn);
        }

        void evaluateBoardLegCandidate(
            CombatSimContext & ctx, const FastCache::WaitingTransportCombatLeg & bleg, bool fromBought,
            bool firstTarget, std::int32_t curTurn, TilePoint curTile, double curHp,
            std::int32_t remScreenBodies,
            const std::vector<std::pair<std::int32_t, TilePoint>> * curTarget2Moves,
            TargetPickState & pick)
        {
            const int ei = static_cast<int>(bleg.enemyIdx);
            if (ctx.engaged[bleg.enemyIdx] != 0 || bleg.enemyIdx >= ctx.input.enemies.size())
                return;
            const auto & enemy = ctx.input.enemies[bleg.enemyIdx];
            const double cov = bleg.enemyIdx < ctx.coverage.size() ? ctx.coverage[bleg.enemyIdx] : 0.0;
            const double remaining = Access::enemyRemainingShare(ctx.model, enemy, cov);
            if (remaining <= 0.0)
                return;
            const double uncovered = std::max(0.0, 1.0 - std::max(0.0, cov));
            const bool boardScreened = ctx.indirectProtectedByScreen && bleg.destHasFriendlyScreen;
            std::int32_t moveTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
            TilePoint bestSq = INVALID_TILE;
            TilePoint approachFrom = INVALID_TILE;
            std::int32_t setupTurn = 0;
            if (firstTarget)
            {
                moveTurns = bleg.boardMoveTurns;
                bestSq = bleg.bestFireSq;
                approachFrom = bleg.unloadTile;
                setupTurn = bleg.indirectNeedsSetup ? 1 : 0;
            }
            else if (curTarget2Moves != nullptr)
            {
                const auto [bestMoveTurns, sq] = (*curTarget2Moves)[bleg.enemyIdx];
                moveTurns = bestMoveTurns;
                bestSq = sq;
                approachFrom = curTile;
                setupTurn = !ctx.tmpl.canMoveAndFire ? 1 : 0;
            }
            if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                return;
            const std::int32_t earliestEngage = enemy.spawnDelayTurns + 1;
            const std::int32_t fireTurn =
                std::max(curTurn + moveTurns + setupTurn, earliestEngage + setupTurn);
            if (fireTurn >= ctx.horizon)
                return;
            double simHp = curHp;
            double simEnemyHp = enemy.hp * remaining;
            std::int32_t simTurn = fireTurn;
            const std::int32_t startSlotAmmo = ammoLeftForEnemy(ctx, ei);
            std::int32_t simAmmo = startSlotAmmo;
            std::int32_t simScreenBodies = remScreenBodies;
            double targetGain = 0.0;
            double targetDenialGain = 0.0;
            const auto & threatFromTurn = Access::enemyThreatFromTurn(ctx.model)[bleg.enemyIdx];
            const std::int32_t prevStopTurn =
                bleg.enemyIdx < ctx.threatStopTurns.size() ? ctx.threatStopTurns[bleg.enemyIdx] : ctx.horizon;
            const double prevStream =
                (prevStopTurn > 0 && static_cast<std::size_t>(prevStopTurn) < threatFromTurn.size())
                ? static_cast<double>(threatFromTurn[static_cast<std::size_t>(prevStopTurn)]) : 0.0;
            const double threatHpNorm = std::max(MIN_THREAT_HP_NORM, remaining * UNIFIED_PROD_FULL_HP);
            const double arrivalBookFrac = shotTimeFracAt(ctx.horizon, fireTurn);
            if ((setupTurn > 0 || (firstTarget && !ctx.tmpl.canMoveAndFire)) && bestSq != INVALID_TILE)
            {
                applySetupAmbushDamage(ctx, boardScreened, false, nullptr, bestSq, fireTurn, simTurn,
                                       simHp, simScreenBodies, targetGain);
            }
            else if (ctx.tmpl.canMoveAndFire && approachFrom != INVALID_TILE &&
                     !enemy.canMoveAndFire && enemy.maxRange >= 2)
            {
                const std::int32_t aDist = manhattanDistance(enemy.tile, approachFrom);
                if (aDist >= enemy.minRange && aDist <= enemy.maxRange && bleg.eStrike > 0.0 && simEnemyHp > 0.0)
                {
                    const double dealtToUs = std::min(
                        simHp,
                        (bleg.eStrike * (simEnemyHp / UNIFIED_PROD_FULL_HP) *
                         Access::modelUnitDefenseFactor(ctx.model, ctx.tmpl, 0, simHp)) /
                            UNIFIED_PROD_HP_PERCENT_PER_STEP);
                    simHp = std::max(0.0, simHp - dealtToUs);
                    targetGain -= ((static_cast<double>(ctx.unitCost) * dealtToUs) / UNIFIED_PROD_FULL_HP) *
                        arrivalBookFrac;
                }
            }
            bool coverCounterApplied = false;
            const bool indirectCanBeRetaliated = firstTarget
                ? bleg.firstTargetIndirectRetaliates
                : (!ctx.tmpl.canMoveAndFire && enemy.canMoveAndFire && bestSq != INVALID_TILE &&
                   (Access::enemyAttackTurnsToTile(ctx.model, bleg.enemyIdx, bestSq) - enemy.spawnDelayTurns) <= 1);
            const double startEnemyHp = enemy.hp * remaining;
            double minEnemyHpReached = simEnemyHp;
            double remainingCapHp = simEnemyHp;
            double creditedDenialFrac = 0.0;
            while (simTurn < ctx.horizon && simHp > 0.0 && simEnemyHp > 0.0 && simAmmo > 0)
            {
                if ((bleg.openFieldMobile || bleg.fasterFleeingEnemy) && simTurn > fireTurn)
                    break;
                const double scaledDmg =
                    bleg.baseDmg * (simHp / UNIFIED_PROD_FULL_HP) *
                    Access::modelDefenderFactor(ctx.model, enemy, simEnemyHp);
                const double dealtHp = std::min(simEnemyHp, scaledDmg / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                if (dealtHp <= 0.0)
                    break;
                const double afterEnemyHp = std::max(0.0, simEnemyHp - dealtHp);
                const double netProgressHp = std::max(0.0, minEnemyHpReached - afterEnemyHp);
                minEnemyHpReached = std::min(minEnemyHpReached, afterEnemyHp);
                const double creditedCapHp = std::min(remainingCapHp, dealtHp);
                remainingCapHp = std::max(0.0, remainingCapHp - creditedCapHp);
                const bool specAir = bleg.speculativeUnbuiltAir ||
                    (!ctx.hasUncoveredLiveAir && enemy.isProjected &&
                     ProdInternal::isAirUnitType(enemy.unitType, enemy.bypassesGroundScreen));
                const double enemyCapLoss = specAir
                    ? 0.0
                    : (static_cast<double>(enemy.replacementCost) * creditedCapHp) / UNIFIED_PROD_FULL_HP;
                double trialDenialFrac = creditedDenialFrac;
                const double denialFrac = incrementalDenialFrac(
                    enemy, ctx.input.capturePointsToCapture, ctx.horizon, simTurn,
                    startEnemyHp, threatHpNorm, netProgressHp, afterEnemyHp, trialDenialFrac);
                const double denialSaved =
                    marginalThreatStreamAt(threatFromTurn, uncovered, prevStream, simTurn) * denialFrac;
                double ourCounterLoss = 0.0;
                double retHp = 0.0;
                const std::int32_t attackDist = bestSq != INVALID_TILE
                    ? std::max<std::int32_t>(ctx.tmpl.minRange, manhattanDistance(bestSq, enemy.tile))
                    : ctx.tmpl.minRange;
                if (ProdInternal::canDefenderCounter(
                        attackDist, enemy.minRange, enemy.maxRange, enemy.canCounterOnRangeAttacks) &&
                    afterEnemyHp > 0.0 && bleg.retDmg > 0.0)
                {
                    const double ourDefF = Access::modelUnitDefenseFactor(ctx.model, ctx.tmpl, 0, simHp);
                    const double scaledRet = bleg.retDmg * (afterEnemyHp / UNIFIED_PROD_FULL_HP) * ourDefF;
                    retHp = std::min(simHp, scaledRet / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                    ourCounterLoss += (static_cast<double>(ctx.unitCost) * retHp) / UNIFIED_PROD_FULL_HP;
                }
                else if (indirectCanBeRetaliated && afterEnemyHp > 0.0 && bleg.eStrike > 0.0)
                {
                    const double ourDefF = Access::modelUnitDefenseFactor(ctx.model, ctx.tmpl, 0, simHp);
                    const double scaledStrike = bleg.eStrike * (afterEnemyHp / UNIFIED_PROD_FULL_HP) * ourDefF;
                    retHp = std::min(simHp, scaledStrike / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                    ourCounterLoss += (static_cast<double>(ctx.unitCost) * retHp) / UNIFIED_PROD_FULL_HP;
                }
                const double bookFrac = shotTimeFracAt(ctx.horizon, simTurn);
                const double stepNet = (enemyCapLoss - ourCounterLoss) * bookFrac + denialSaved;
                if (stepNet <= 0.0 && (setupTurn == 0 || simTurn > fireTurn))
                    break;
                creditedDenialFrac = trialDenialFrac;
                targetGain += stepNet;
                targetDenialGain += denialSaved;
                simEnemyHp = afterEnemyHp;
                simHp = std::max(0.0, simHp - retHp);
                if (simEnemyHp > 0.0)
                {
                    const double repSteps = ProdInternal::enemyRepairSteps(enemy);
                    if (repSteps > 0.0)
                        simEnemyHp = std::min(UNIFIED_PROD_FULL_HP, simEnemyHp + repSteps);
                }
                if (firstTarget && !coverCounterApplied && bleg.retDmg <= 0.0 && simEnemyHp > 0.0)
                {
                    coverCounterApplied = true;
                    applyCoveringHardCounterAt(ctx, simHp, bestSq, ei, boardScreened, false, simTurn);
                }
                if (ctx.tmpl.canMoveAndFire && simHp > 0.0 && simEnemyHp > 0.0 &&
                    !(bleg.openFieldMobile || bleg.fasterFleeingEnemy) &&
                    enemy.canMoveAndFire && bleg.eStrike > 0.0 && simTurn + 1 < ctx.horizon)
                {
                    applyEnemyOwnTurnReply(
                        ctx, enemy, bleg.eStrike, bleg.counterDmg, specAir,
                        marginalThreatStreamAt(threatFromTurn, uncovered, prevStream, simTurn),
                        startEnemyHp, threatHpNorm, simTurn, bookFrac,
                        simHp, simEnemyHp, minEnemyHpReached, remainingCapHp, creditedDenialFrac,
                        targetGain, targetDenialGain);
                }
                ++simTurn;
                --simAmmo;
            }
            if (firstTarget && !coverCounterApplied && targetGain > 0.0)
            {
                coverCounterApplied = true;
                applyCoveringHardCounterAt(ctx, simHp, bestSq, ei, boardScreened, false, fireTurn);
            }
            if (targetGain <= 0.0)
                return;
            const std::int32_t turnsUsed = std::max<std::int32_t>(1, simTurn - curTurn);
            const double rate = firstTarget
                ? target1RiskAdjustedRate(
                      ctx, ei, bestSq, fireTurn, targetGain, turnsUsed, boardScreened, false)
                : (targetGain / static_cast<double>(turnsUsed));
            if (rate > pick.bestRate || (rate == pick.bestRate && targetGain > pick.bestGain))
            {
                pick.bestRate = rate;
                pick.bestGain = targetGain;
                pick.bestDenialGain = targetDenialGain;
                pick.bestAfterHp = simHp;
                pick.bestAfterScreenBodies = simScreenBodies;
                pick.bestClaimedFrac = enemy.hp > 0.0
                    ? std::max(0.0, std::min(remaining, (startEnemyHp - minEnemyHpReached) / enemy.hp))
                    : 0.0;
                pick.bestEndTurn = simTurn;
                pick.bestFireTurn = fireTurn;
                pick.bestAmmoSpent = startSlotAmmo - simAmmo;
                pick.bestEngageSq = bestSq;
                pick.bestOpenFieldMobile = bleg.openFieldMobile;
                pick.bestRelief.clear();
                pick.bestFromBoard = firstTarget;
                pick.bestFromBoughtBoard = firstTarget && fromBought;
                pick.bestBoardScreened = boardScreened;
                pick.bestEi = ei;
            }
        }

        void populateBoardFactoryCounters(const CombatSimContext & ctx, TilePoint firstEngageSq,
                                          std::int32_t firstFireTurn,
                                          std::vector<FastCache::FactoryCounterEntry> & out)
        {
            const std::int32_t arriveTurns = std::max<std::int32_t>(1, firstFireTurn - ctx.spawnTurn);
            const bool tmplIsAir = ProdInternal::isAirUnitType(ctx.tmpl.unitType, ctx.tmpl.bypassesGroundDefense);
            for (int eSiteIdx = 0; eSiteIdx < static_cast<int>(ctx.fast.siteCount); ++eSiteIdx)
            {
                const auto & eSite = ctx.input.sites[static_cast<std::size_t>(eSiteIdx)];
                if (eSite.owner != OwnerSign::Enemy || eSite.buildableTemplateIndices.empty())
                    continue;
                const MilliFunds baseSiteBudget =
                    eSite.ownerAvailableFunds > 0 ? eSite.ownerAvailableFunds : ctx.input.nextTurnIncome;
                const MilliFunds counterOwnerIncome =
                    eSite.ownerIncome > 0 ? eSite.ownerIncome : ctx.input.nextTurnIncome;
                const MilliFunds singleTurnSiteBudget = eSite.ownerLiquidFunds > 0
                    ? std::max({eSite.ownerLiquidFunds, baseSiteBudget, counterOwnerIncome})
                    : std::max(baseSiteBudget, counterOwnerIncome);
                const MilliFunds netPerTurn = eSite.ownerNetPerTurnIncome > 0 ? eSite.ownerNetPerTurnIncome : 0;
                const MilliFunds siteBudget = std::max(
                    singleTurnSiteBudget,
                    baseSiteBudget + static_cast<MilliFunds>(std::max<std::int32_t>(0, arriveTurns - 1)) * netPerTurn);
                for (const int cti : eSite.buildableTemplateIndices)
                {
                    if (cti < 0 || cti >= static_cast<int>(ctx.fast.tmplCount))
                        continue;
                    const auto & ct = ctx.input.templates[static_cast<std::size_t>(cti)];
                    const bool ctIsAir = ProdInternal::isAirUnitType(ct.unitType, ct.bypassesGroundDefense);
                    const bool withinEqualCost = ct.cost <= ctx.tmpl.cost;
                    const bool affordableHardCounter = (ctIsAir == tmplIsAir) &&
                        singleTurnSiteBudget > 0 && ct.cost <= singleTurnSiteBudget;
                    const bool affordableIndirectCounter = !ct.canMoveAndFire && ct.maxRange >= 2 && withinEqualCost;
                    if (!ct.hasWeapons || (!ct.canMoveAndFire && !affordableIndirectCounter) ||
                        ct.cost <= 0 || ct.movementPoints <= 0 ||
                        (!withinEqualCost && !affordableHardCounter))
                    {
                        continue;
                    }
                    const bool isAirVsGround = !tmplIsAir && ctIsAir;
                    if (isAirVsGround && ctx.input.enemyAirCapital <= 0)
                        continue;
                    const bool isStealthCounter = ct.isStealthCapable;
                    if (isStealthCounter && ctx.input.enemySubCapital <= 0)
                        continue;
                    if (siteBudget > 0 && ct.cost > siteBudget)
                        continue;
                    if (static_cast<std::size_t>(ctx.tmplIdx) >= ct.baseDamageVsTemplate.size() ||
                        static_cast<std::size_t>(cti) >= ctx.tmpl.baseDamageVsTemplate.size())
                    {
                        continue;
                    }
                    const bool ctCanHitStealthed = !ctx.tmpl.isStealthCapable ||
                        (static_cast<std::size_t>(ctx.tmplIdx) < ct.canAttackStealthedTemplate.size()
                             ? (ct.canAttackStealthedTemplate[static_cast<std::size_t>(ctx.tmplIdx)] != 0)
                             : ct.canMoveAndFire);
                    if (!ctCanHitStealthed)
                        continue;
                    const double ctStrike = ct.baseDamageVsTemplate[static_cast<std::size_t>(ctx.tmplIdx)];
                    if (ctStrike <= 0.0)
                        continue;
                    const std::vector<std::int32_t> * ctFwd =
                        (ct.gridId >= 0 && ct.gridId < static_cast<int>(ctx.input.grids.size()))
                        ? Access::getSiteForward(ctx.model, ct.gridId, eSiteIdx) : nullptr;
                    const std::int32_t ctMinR = std::max<std::int32_t>(1, ct.minRange);
                    const std::int32_t ctMaxR = std::max(ctMinR, ct.maxRange);
                    const std::int32_t ctTurnsToEngage = Access::exactMoveTurnsToRing(
                        ctx.model, ct.gridId, ctx.input.sites[static_cast<std::size_t>(eSiteIdx)].tile, firstEngageSq,
                        ctMinR, ctMaxR, ct.movementPoints, nullptr, ctFwd);
                    if (ctTurnsToEngage >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    const double myDmg = ctx.tmpl.baseDamageVsTemplate[static_cast<std::size_t>(cti)];
                    const double ctRet =
                        ProdInternal::canDefenderCounter(ctx.tmpl.minRange, ct.minRange, ct.maxRange, ct.canCounterOnRangeAttacks)
                        ? std::max(0.0, ctStrike) : 0.0;
                    const double myCounter =
                        (ctx.tmpl.hasWeapons &&
                         ProdInternal::canDefenderCounter(ct.minRange, ctx.tmpl.minRange, ctx.tmpl.maxRange, ctx.tmpl.canCounterOnRangeAttacks))
                        ? std::max(0.0, myDmg) : 0.0;
                    ProductionEnemyUnit ctEnemy;
                    ctEnemy.replacementCost = ct.cost;
                    ctEnemy.hp = UNIFIED_PROD_FULL_HP;
                    ctEnemy.defenseBonusPct = ct.defenseBonusPct;
                    ctEnemy.movementPoints = ct.movementPoints;
                    ctEnemy.minRange = ct.minRange;
                    ctEnemy.maxRange = ct.maxRange;
                    ctEnemy.canMoveAndFire = ct.canMoveAndFire;
                    ctEnemy.canCounterOnRangeAttacks = ct.canCounterOnRangeAttacks;
                    ctEnemy.bypassesGroundScreen = ct.bypassesGroundDefense;
                    ctEnemy.unitType = ct.unitType;
                    ctEnemy.ignoresCollision = ct.ignoresCollision;
                    const double myTrade = Access::modelFirstStrikeNetTrade(ctx.model, ctx.tmpl, ctEnemy, myDmg, ctRet, ctx.tmpl.minRange);
                    if (!withinEqualCost && myTrade > 0.0)
                        continue;
                    const double ctThreat = Access::modelEnemyFirstStrikeNetThreat(
                        ctx.model, ctx.tmpl, ctEnemy, ctStrike, myCounter, ct.minRange);
                    const double rawExcess = std::max(0.0, ctThreat - std::max(0.0, myTrade));
                    if (!withinEqualCost && rawExcess <= static_cast<double>(ct.cost - ctx.tmpl.cost))
                        continue;
                    const double ctHitHp = ctThreat > 0.0
                        ? std::min(UNIFIED_PROD_FULL_HP, ctStrike / UNIFIED_PROD_HP_PERCENT_PER_STEP)
                        : 0.0;
                    if (rawExcess <= 0.0 && ctHitHp <= 0.0)
                        continue;
                    const MilliFunds aaThresh = isAirVsGround ? (ctx.input.enemyAirCapital + ct.cost / 2) : -1;
                    const MilliFunds subThresh = isStealthCounter ? (ctx.input.enemySubCapital + ct.cost / 2) : -1;
                    const bool isGroundCounterVsAir =
                        tmplIsAir && ProdInternal::isGroundDomainUnit(ct.unitType, ct.bypassesGroundDefense);
                    const MilliFunds groundDeterThresh =
                        isGroundCounterVsAir ? (ctx.input.enemyDirectCapital + ct.cost / 2) : -1;
                    out.push_back({
                        firstFireTurn + ctTurnsToEngage,
                        aaThresh,
                        subThresh,
                        ProdInternal::isGroundDomainUnit(ct.unitType, ct.bypassesGroundDefense) &&
                            !ct.ignoresCollision && !ct.isStealthCapable && ct.maxRange <= 1,
                        rawExcess,
                        arriveTurns + 1 + ctTurnsToEngage + ((ctTurnsToEngage > 0 && !ct.canMoveAndFire) ? 1 : 0),
                        ctHitHp,
                        eSiteIdx,
                        cti,
                        groundDeterThresh,
                        isGroundCounterVsAir,
                        -1,
                        0,
                        false
                    });
                }
            }
        }

        struct ReplyStrikeCand
        {
            std::size_t ei{0};
            double hit{0.0};
            double net1v1{0.0};
            bool tookCounter{true};
            bool isDirect{true};
            bool nearT1Counter{false};
        };

        void considerReplyEnemyCandidate(
            const CombatSimContext & ctx, std::size_t rei, double eStrike, double ourCounter,
            bool skipScreened, bool effScreenedChain, std::int32_t targetsEngaged,
            std::int32_t remScreenBodies, TilePoint curTile, std::int32_t curTurn, double curHp,
            std::vector<ReplyStrikeCand> & cands)
        {
            const std::size_t enemyCount = ctx.input.enemies.size();
            if (rei >= enemyCount || ctx.engaged[rei] != 0)
                return;
            if (effScreenedChain && skipScreened &&
                Access::enemyBlockedByScreenWall(ctx.model, rei, remScreenBodies, ctx.hasDirectParity, ctx.domainFrontSlots))
            {
                return;
            }
            if (ctx.replyUsedMask.test(rei))
                return;
            const auto & rep = ctx.input.enemies[rei];
            const bool specAir = !ctx.hasUncoveredLiveAir && rep.isProjected &&
                ProdInternal::isAirUnitType(rep.unitType, rep.bypassesGroundScreen);
            if (rep.hp <= 0.0 || specAir ||
                (rep.isProjected && (rep.spawnDelayTurns > 0 || rep.replacementCost > ctx.unitCost)) ||
                rep.replacementCost <= 0 || eStrike <= 0.0)
            {
                return;
            }
            const std::int32_t tCounter = Access::enemyAttackTurnsToTile(ctx.model, rei, curTile);
            if (tCounter >= UNIFIED_PROD_UNREACHABLE_TURNS || curTurn < tCounter)
                return;
            const double cov = (rei < ctx.coverage.size() && ctx.coverage[rei] > 0.0) ? ctx.coverage[rei] : 0.0;
            const double rem = Access::enemyRemainingShare(ctx.model, rep, cov);
            if (rem <= 0.0)
                return;
            const double effEnemyHp = rep.hp * rem;
            const double net1v1 = ProdInternal::inlineEnemyFirstStrikeNetThreatAtHp(
                ctx.tmpl, rep, curHp, effEnemyHp, eStrike, ourCounter, rep.minRange,
                ctx.input.useAdvanceWars4DamageFormula, ctx.input.terrainDefensePerStarPct,
                ctx.input.hpDefenseReduction);
            const double hit = std::min(
                curHp,
                (eStrike * (effEnemyHp / UNIFIED_PROD_FULL_HP) *
                 Access::modelUnitDefenseFactor(ctx.model, ctx.tmpl, 0, curHp)) /
                    UNIFIED_PROD_HP_PERCENT_PER_STEP);
            if (hit <= 0.0)
                return;
            const double afterUs = std::max(0.0, curHp - hit);
            const bool tookCounter = afterUs > 0.0 && ourCounter > 0.0 && ctx.tmpl.hasWeapons &&
                ProdInternal::canDefenderCounter(
                    rep.minRange, ctx.tmpl.minRange, ctx.tmpl.maxRange, ctx.tmpl.canCounterOnRangeAttacks);
            cands.push_back({
                rei, hit, net1v1, tookCounter, rep.minRange <= 1,
                targetsEngaged == 1 && tCounter <= COVER_HARD_COUNTER_RADIUS_TURNS});
        }

        double scanFactoryReplyHit(const CombatSimContext & ctx,
                                   const std::vector<FastCache::FactoryCounterEntry> & fcVec,
                                   bool effScreenedChain, TilePoint curTile, std::int32_t curTurn)
        {
            double worstFcHit = 0.0;
            for (const auto & fc : fcVec)
            {
                if (fc.strikeHitHp <= 0.0 || fc.rawExcess <= 0.0 || 1 + fc.sReachTurns >= ctx.horizon)
                    continue;
                if (effScreenedChain && fc.skippedWhenScreened)
                    continue;
                if (fc.airAaThreshold >= 0 && ctx.friendlyAntiAirCapital >= fc.airAaThreshold)
                    continue;
                if (fc.subAntiSubThreshold >= 0 && ctx.effNaval.antiSubCapital >= fc.subAntiSubThreshold)
                    continue;
                if (fc.groundDeterThreshold >= 0 && ctx.friendlyDirectCapital >= fc.groundDeterThreshold)
                    continue;
                if (fc.isAntiStealthCounterVsStealth)
                {
                    const MilliFunds stealthPlusPrey = ctx.effNaval.stealthCapital + fc.existingNonStealthPreyCap;
                    if (stealthPlusPrey <= 0 ||
                        (fc.stealthVulnThreshold >= 0 && stealthPlusPrey <= fc.stealthVulnThreshold))
                    {
                        continue;
                    }
                }
                const std::int32_t arriveAtSq = factoryCounterArriveAtTile(ctx, fc, curTile);
                if (arriveAtSq >= ctx.horizon || curTurn < arriveAtSq)
                    continue;
                if (fc.strikeHitHp > worstFcHit)
                    worstFcHit = fc.strikeHitHp;
            }
            return worstFcHit;
        }

        void applyBetweenTargetEnemyReply(
            CombatSimContext & ctx, bool usedBoarding, bool usedBoardScreened,
            std::int32_t targetsEngaged, std::int32_t remScreenBodies, TilePoint curTile, std::int32_t curTurn,
            const std::vector<FastCache::FactoryCounterEntry> & boardFactoryCounters,
            double & curHp, double & totalOffense, double & pendingT1FocusPenalty,
            bool & factoryCounterApplied)
        {
            const bool effScreenedChain = usedBoarding ? usedBoardScreened : ctx.indirectProtectedByScreen;
            if (curTile != INVALID_TILE && (!ctx.dyn.inHorizonCounterIndices.empty() || usedBoarding))
            {
                std::vector<ReplyStrikeCand> cands;
                if (!usedBoarding)
                {
                    cands.reserve(ctx.dyn.inHorizonCounterIndices.size());
                    for (const std::uint16_t ci : ctx.dyn.inHorizonCounterIndices)
                    {
                        const auto & ce = ctx.meta.counterEnemies[ci];
                        considerReplyEnemyCandidate(
                            ctx, ce.ei, ce.enemyStrike, ce.ourCounter, ce.skippedWhenScreened,
                            effScreenedChain, targetsEngaged, remScreenBodies, curTile, curTurn, curHp, cands);
                    }
                }
                else
                {
                    cands.reserve(ctx.input.enemies.size());
                    for (std::size_t rei = 0; rei < ctx.input.enemies.size(); ++rei)
                    {
                        const auto & rep = ctx.input.enemies[rei];
                        const bool specAir = !ctx.hasUncoveredLiveAir && rep.isProjected &&
                            ProdInternal::isAirUnitType(rep.unitType, rep.bypassesGroundScreen);
                        if (rep.hp <= 0.0 || specAir ||
                            (rep.isProjected && (rep.spawnDelayTurns > 0 || rep.replacementCost > ctx.unitCost)) ||
                            rep.replacementCost <= 0)
                        {
                            continue;
                        }
                        const double eStrike = (rei < ctx.tmpl.enemyFirstStrikeVsMe.size() &&
                                                Access::enemyCanStrikeTemplate(ctx.model, ctx.tmpl, rei, rep))
                            ? ctx.tmpl.enemyFirstStrikeVsMe[rei] : 0.0;
                        if (eStrike <= 0.0)
                            continue;
                        const double ourCounter = rei < ctx.tmpl.counterDamageWhenStruck.size()
                            ? ctx.tmpl.counterDamageWhenStruck[rei] : 0.0;
                        const bool skipScr = !rep.ignoresCollision && rep.maxRange <= 1 &&
                            !(ProdInternal::isAirUnitType(rep.unitType, rep.bypassesGroundScreen) && rep.gridId < 0);
                        considerReplyEnemyCandidate(
                            ctx, rei, eStrike, ourCounter, skipScr,
                            effScreenedChain, targetsEngaged, remScreenBodies, curTile, curTurn, curHp, cands);
                    }
                }
                if (cands.size() > 1)
                {
                    std::ranges::sort(cands, [](const ReplyStrikeCand & a, const ReplyStrikeCand & b) {
                        return a.hit > b.hit;
                    });
                }
                const bool multiFocus = cands.size() >= 2;
                std::int32_t directUsed = 0;
                bool skippedT1SingleCounter = false;
                for (const auto & rc : cands)
                {
                    if (curHp <= 0.0)
                        break;
                    if (!multiFocus && rc.net1v1 <= 0.0)
                        continue;
                    if (rc.isDirect)
                    {
                        if (directUsed >= UNIFIED_PROD_OPEN_ADJACENT_SLOTS)
                            continue;
                        ++directUsed;
                    }
                    // Only skip a Target-1 counter that had net1v1 > 0 and was therefore already priced by computeTarget1MaxCounterRisk.
                    if (targetsEngaged == 1 && rc.nearT1Counter && rc.net1v1 > 0.0 && !skippedT1SingleCounter)
                    {
                        skippedT1SingleCounter = true;
                        if (rc.tookCounter)
                            ctx.replyUsedMask.set(rc.ei);
                        continue;
                    }
                    const double appliedHit = std::min(curHp, rc.hit);
                    curHp = std::max(0.0, curHp - appliedHit);
                    const double replyCapLoss =
                        (static_cast<double>(ctx.unitCost) * appliedHit) / UNIFIED_PROD_FULL_HP;
                    const double scaledReplyLoss = replyCapLoss * shotTimeFracAt(ctx.horizon, curTurn);
                    if (targetsEngaged >= 2)
                        totalOffense = std::max(0.0, totalOffense - scaledReplyLoss);
                    else if (targetsEngaged == 1)
                        pendingT1FocusPenalty += scaledReplyLoss;
                    if (rc.tookCounter)
                        ctx.replyUsedMask.set(rc.ei);
                }
            }
            if (!factoryCounterApplied && curHp > 0.0 &&
                (ctx.stKey < ctx.sc.factoryCounters.size() || !boardFactoryCounters.empty()))
            {
                double worstFcHit = 0.0;
                if (ctx.stKey < ctx.sc.factoryCounters.size())
                {
                    worstFcHit = std::max(
                        worstFcHit, scanFactoryReplyHit(ctx, ctx.sc.factoryCounters[ctx.stKey],
                                                        effScreenedChain, curTile, curTurn));
                }
                if (!boardFactoryCounters.empty())
                {
                    worstFcHit = std::max(
                        worstFcHit, scanFactoryReplyHit(ctx, boardFactoryCounters,
                                                        effScreenedChain, curTile, curTurn));
                }
                if (worstFcHit > 0.0)
                {
                    curHp = std::max(0.0, curHp - std::min(curHp, worstFcHit));
                    factoryCounterApplied = true;
                }
            }
        }

        double scanFactoryCounterRisk(const CombatSimContext & ctx,
                                      const std::vector<FastCache::FactoryCounterEntry> & fcVec,
                                      bool effIndirectScreened, TilePoint firstEngageSq,
                                      std::int32_t firstFireTurn)
        {
            double maxRisk = 0.0;
            for (const auto & fc : fcVec)
            {
                if (1 + fc.sReachTurns >= ctx.horizon)
                    continue;
                if (effIndirectScreened && fc.skippedWhenScreened)
                    continue;
                if (fc.airAaThreshold >= 0 && ctx.friendlyAntiAirCapital >= fc.airAaThreshold)
                    continue;
                if (fc.subAntiSubThreshold >= 0 && ctx.effNaval.antiSubCapital >= fc.subAntiSubThreshold)
                    continue;
                if (fc.groundDeterThreshold >= 0 && ctx.friendlyDirectCapital >= fc.groundDeterThreshold)
                    continue;
                if (fc.isAntiStealthCounterVsStealth)
                {
                    const MilliFunds stealthPlusPrey = ctx.effNaval.stealthCapital + fc.existingNonStealthPreyCap;
                    if (stealthPlusPrey <= 0 ||
                        (fc.stealthVulnThreshold >= 0 && stealthPlusPrey <= fc.stealthVulnThreshold))
                    {
                        continue;
                    }
                }
                double effExcess = fc.rawExcess;
                if (firstEngageSq != INVALID_TILE)
                {
                    const std::int32_t arriveAtSq = factoryCounterArriveAtTile(ctx, fc, firstEngageSq);
                    if (arriveAtSq >= ctx.horizon)
                        continue;
                    if (firstFireTurn < ctx.horizon && arriveAtSq > firstFireTurn)
                    {
                        const double remFrac = static_cast<double>(ctx.horizon - arriveAtSq) /
                            static_cast<double>(std::max<std::int32_t>(1, ctx.horizon - firstFireTurn));
                        effExcess *= remFrac;
                    }
                }
                if (effExcess > maxRisk)
                    maxRisk = effExcess;
            }
            return maxRisk;
        }

        double target1RiskAdjustedRate(const CombatSimContext & ctx, int targetEi, TilePoint bestSq,
                                     std::int32_t fireTurn, double targetGain, std::int32_t turnsUsed,
                                     bool screened, bool useBaseCov)
        {
            double worstCounterThreat = 0.0;
            if (ctx.stKey < ctx.sc.factoryCounters.size() && !ctx.sc.factoryCounters[ctx.stKey].empty())
            {
                worstCounterThreat = std::max(
                    worstCounterThreat,
                    scanFactoryCounterRisk(ctx, ctx.sc.factoryCounters[ctx.stKey], screened, bestSq, fireTurn));
            }
            if (bestSq != INVALID_TILE)
            {
                for (std::size_t idx = 0; idx < ctx.dyn.inHorizonCounterIndices.size(); ++idx)
                {
                    const auto & ce = ctx.meta.counterEnemies[ctx.dyn.inHorizonCounterIndices[idx]];
                    if (static_cast<int>(ce.ei) == targetEi || ctx.engaged[ce.ei] != 0)
                        continue;
                    if (screened && ce.skippedWhenScreened &&
                        Access::enemyBlockedByScreenWall(
                            ctx.model, ce.ei, ctx.totalScreenBodies, ctx.hasDirectParity, ctx.domainFrontSlots))
                    {
                        continue;
                    }
                    if (ce.needsEngageCheck &&
                        Access::enemyAttackTurnsToTile(ctx.model, ce.ei, bestSq) > COVER_HARD_COUNTER_RADIUS_TURNS)
                    {
                        continue;
                    }
                    const double cov = useBaseCov
                        ? (ce.ei < ctx.snap.baseEnemyCoverage.size() ? ctx.snap.baseEnemyCoverage[ce.ei] : 0.0)
                        : (ce.ei < ctx.coverage.size() && ctx.coverage[ce.ei] > 0.0 ? ctx.coverage[ce.ei] : 0.0);
                    if (std::bit_cast<std::uint64_t>(cov) == ctx.snap.baseEnemyCoverageBits[ce.ei])
                    {
                        worstCounterThreat = std::max(worstCounterThreat, ctx.dyn.baseCounterThreat[idx]);
                        continue;
                    }
                    const auto & enemy = ctx.input.enemies[ce.ei];
                    const double remaining = Access::enemyRemainingShare(ctx.model, enemy, cov);
                    if (remaining <= 0.0)
                        continue;
                    const double counterThreat = ProdInternal::inlineEnemyFirstStrikeNetThreat(
                        ctx.tmpl, enemy, enemy.hp * remaining, ce.enemyStrike, ce.ourCounter, enemy.minRange,
                        ctx.input.useAdvanceWars4DamageFormula, ctx.input.terrainDefensePerStarPct,
                        ctx.input.hpDefenseReduction);
                    worstCounterThreat = std::max(worstCounterThreat, counterThreat);
                }
            }
            const double riskAdjusted =
                std::max(0.0, targetGain - worstCounterThreat * shotTimeFracAt(ctx.horizon, fireTurn));
            return riskAdjusted / static_cast<double>(std::max<std::int32_t>(1, turnsUsed));
        }

        double computeTarget1MaxCounterRisk(
            const CombatSimContext & ctx, int firstTargetEi, TilePoint firstEngageSq,
            std::int32_t firstFireTurn, bool firstTargetKilled, bool usedBoarding, bool usedBoardScreened,
            bool siteHasOvermatch, MilliFunds effFrontBoughtCap,
            const std::vector<FastCache::FactoryCounterEntry> & boardFactoryCounters,
            double & combatOffense, double & totalDenialOffense)
        {
            const bool effIndirectScreened = usedBoarding ? usedBoardScreened : ctx.indirectProtectedByScreen;
            double maxCounterRisk = 0.0;
            for (std::size_t idx = 0; idx < ctx.dyn.inHorizonCounterIndices.size(); ++idx)
            {
                const auto & ce = ctx.meta.counterEnemies[ctx.dyn.inHorizonCounterIndices[idx]];
                // Skip Target 1 here because evalTarget already simulated its counter and own-turn reply.
                if (static_cast<int>(ce.ei) == firstTargetEi)
                    continue;
                if (effIndirectScreened && ce.skippedWhenScreened &&
                    Access::enemyBlockedByScreenWall(
                        ctx.model, ce.ei, ctx.totalScreenBodies, ctx.hasDirectParity, ctx.domainFrontSlots))
                {
                    continue;
                }
                if (ce.needsEngageCheck)
                {
                    const std::int32_t enemyTurnsToEngage = firstEngageSq != INVALID_TILE
                        ? Access::enemyAttackTurnsToTile(ctx.model, ce.ei, firstEngageSq)
                        : ce.enemyTurnsToUs;
                    if (enemyTurnsToEngage > COVER_HARD_COUNTER_RADIUS_TURNS)
                        continue;
                }
                const double cov = (ce.ei < ctx.coverage.size() && ctx.coverage[ce.ei] > 0.0) ? ctx.coverage[ce.ei] : 0.0;
                if (std::bit_cast<std::uint64_t>(cov) == ctx.snap.baseEnemyCoverageBits[ce.ei])
                {
                    maxCounterRisk = std::max(maxCounterRisk, ctx.dyn.baseCounterThreat[idx]);
                    continue;
                }
                const auto & enemy = ctx.input.enemies[ce.ei];
                const double remaining = Access::enemyRemainingShare(ctx.model, enemy, cov);
                double counterThreat = 0.0;
                if (remaining > 0.0)
                {
                    counterThreat = ProdInternal::inlineEnemyFirstStrikeNetThreat(
                        ctx.tmpl, enemy, enemy.hp * remaining, ce.enemyStrike, ce.ourCounter, enemy.minRange,
                        ctx.input.useAdvanceWars4DamageFormula, ctx.input.terrainDefensePerStarPct,
                        ctx.input.hpDefenseReduction);
                }
                maxCounterRisk = std::max(maxCounterRisk, counterThreat);
            }
            if (usedBoarding && firstEngageSq != INVALID_TILE)
            {
                for (std::size_t ei = 0; ei < ctx.input.enemies.size(); ++ei)
                {
                    if (static_cast<int>(ei) == firstTargetEi)
                        continue;
                    const auto & enemy = ctx.input.enemies[ei];
                    if (enemy.hp <= 0.0 || enemy.isProjected || enemy.replacementCost <= 0)
                        continue;
                    const bool skipScr = !enemy.ignoresCollision && enemy.maxRange <= 1 &&
                        !(ProdInternal::isAirUnitType(enemy.unitType, enemy.bypassesGroundScreen) && enemy.gridId < 0);
                    if (usedBoardScreened && skipScr &&
                        Access::enemyBlockedByScreenWall(
                            ctx.model, ei, ctx.totalScreenBodies, ctx.hasDirectParity, ctx.domainFrontSlots))
                    {
                        continue;
                    }
                    const double eStrike = (ei < ctx.tmpl.enemyFirstStrikeVsMe.size() &&
                                            Access::enemyCanStrikeTemplate(ctx.model, ctx.tmpl, ei, enemy))
                        ? ctx.tmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                    if (eStrike <= 0.0)
                        continue;
                    const double ourCounter = ei < ctx.tmpl.counterDamageWhenStruck.size()
                        ? ctx.tmpl.counterDamageWhenStruck[ei] : 0.0;
                    if (Access::enemyAttackTurnsToTile(ctx.model, ei, firstEngageSq) > COVER_HARD_COUNTER_RADIUS_TURNS)
                        continue;
                    const double cov = (ei < ctx.coverage.size() && ctx.coverage[ei] > 0.0) ? ctx.coverage[ei] : 0.0;
                    const double remaining = Access::enemyRemainingShare(ctx.model, enemy, cov);
                    if (remaining <= 0.0)
                        continue;
                    const double threat = ProdInternal::inlineEnemyFirstStrikeNetThreat(
                        ctx.tmpl, enemy, enemy.hp * remaining, eStrike, ourCounter, enemy.minRange,
                        ctx.input.useAdvanceWars4DamageFormula, ctx.input.terrainDefensePerStarPct,
                        ctx.input.hpDefenseReduction);
                    maxCounterRisk = std::max(maxCounterRisk, threat);
                }
            }
            if (ctx.stKey < ctx.sc.factoryCounters.size())
            {
                maxCounterRisk = std::max(
                    maxCounterRisk, scanFactoryCounterRisk(ctx, ctx.sc.factoryCounters[ctx.stKey],
                                                           effIndirectScreened, firstEngageSq, firstFireTurn));
            }
            if (!boardFactoryCounters.empty())
            {
                maxCounterRisk = std::max(
                    maxCounterRisk, scanFactoryCounterRisk(ctx, boardFactoryCounters,
                                                           effIndirectScreened, firstEngageSq, firstFireTurn));
            }
            // Conserved multi-unit focus-fire on locally overrun fronts (zero overhead on balanced/winning fronts).
            if (siteHasOvermatch && firstTargetEi >= 0 &&
                static_cast<std::size_t>(firstTargetEi) < ctx.snap.enemyLocalFriendlyCap.size())
            {
                const MilliFunds waveBudget = (ctx.spawnTurn == 0)
                    ? ctx.input.currentFunds
                    : std::max<MilliFunds>(0, ctx.input.nextTurnIncome - ctx.input.nextTurnRepairBill);
                const MilliFunds otherWaveMass =
                    static_cast<std::size_t>(ctx.siteIdx) < ctx.snap.siteOtherFrontMassCap.size()
                    ? std::min<MilliFunds>(std::max<MilliFunds>(0, waveBudget - ctx.unitCost),
                                           ctx.snap.siteOtherFrontMassCap[static_cast<std::size_t>(ctx.siteIdx)])
                    : 0;
                const MilliFunds localFriendlyCap =
                    ctx.snap.enemyLocalFriendlyCap[static_cast<std::size_t>(firstTargetEi)] +
                    std::max(effFrontBoughtCap, otherWaveMass);
                struct FocusStriker
                {
                    std::size_t ei{0};
                    double remHp{0.0};
                    double enemyStrike{0.0};
                    double ourCounter{0.0};
                    MilliFunds liveCap{0};
                    bool isDirect{true};
                };
                std::optional<double> firstTargetAfterHp;
                double shot1RetHp = 0.0;
                if (!firstTargetKilled && firstTargetEi >= 0 &&
                    static_cast<std::size_t>(firstTargetEi) < ctx.input.enemies.size())
                {
                    const auto & fEnemyInit = ctx.input.enemies[static_cast<std::size_t>(firstTargetEi)];
                    if (fEnemyInit.hp > 0.0)
                    {
                        const double fCov = (static_cast<std::size_t>(firstTargetEi) < ctx.coverage.size() &&
                                             ctx.coverage[static_cast<std::size_t>(firstTargetEi)] > 0.0)
                            ? ctx.coverage[static_cast<std::size_t>(firstTargetEi)] : 0.0;
                        const double fStartHp = fEnemyInit.hp * Access::enemyRemainingShare(ctx.model, fEnemyInit, fCov);
                        const double fBaseInit = static_cast<std::size_t>(firstTargetEi) < ctx.tmpl.baseDamageVsEnemy.size()
                            ? ctx.tmpl.baseDamageVsEnemy[static_cast<std::size_t>(firstTargetEi)] : 0.0;
                        const double fHit = std::min(
                            fStartHp,
                            (fBaseInit * Access::modelDefenderFactor(ctx.model, fEnemyInit, fStartHp)) /
                                UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        firstTargetAfterHp = std::max(0.0, fStartHp - fHit);
                        const double fRetInit = static_cast<std::size_t>(firstTargetEi) < ctx.tmpl.returnDamageFromEnemy.size()
                            ? ctx.tmpl.returnDamageFromEnemy[static_cast<std::size_t>(firstTargetEi)] : 0.0;
                        if (*firstTargetAfterHp > 0.0 && fRetInit > 0.0)
                        {
                            shot1RetHp = std::min(
                                UNIFIED_PROD_FULL_HP,
                                (fRetInit * (*firstTargetAfterHp / UNIFIED_PROD_FULL_HP) *
                                 Access::modelUnitDefenseFactor(ctx.model, ctx.tmpl, 0, UNIFIED_PROD_FULL_HP)) /
                                    UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        }
                    }
                }
                std::vector<FocusStriker> focusList;
                MilliFunds uncovLocalEnemyCap = 0;
                for (const std::size_t cIdx : ctx.dyn.inHorizonCounterIndices)
                {
                    const auto & ce = ctx.meta.counterEnemies[cIdx];
                    if (ce.needsEngageCheck)
                    {
                        const std::int32_t tEng = firstEngageSq != INVALID_TILE
                            ? Access::enemyAttackTurnsToTile(ctx.model, ce.ei, firstEngageSq)
                            : ce.enemyTurnsToUs;
                        if (tEng > COVER_HARD_COUNTER_RADIUS_TURNS)
                            continue;
                    }
                    if (effIndirectScreened && ce.skippedWhenScreened &&
                        Access::enemyBlockedByScreenWall(
                            ctx.model, ce.ei, ctx.totalScreenBodies, ctx.hasDirectParity, ctx.domainFrontSlots))
                    {
                        continue;
                    }
                    if (firstTargetKilled && static_cast<int>(ce.ei) == firstTargetEi)
                        continue;
                    const auto & enemy = ctx.input.enemies[ce.ei];
                    if (enemy.hp <= 0.0 || enemy.isProjected || enemy.replacementCost <= 0 || ce.enemyStrike <= 0.0)
                        continue;
                    const double cov = (ce.ei < ctx.coverage.size() && ctx.coverage[ce.ei] > 0.0) ? ctx.coverage[ce.ei] : 0.0;
                    const double rem = Access::enemyRemainingShare(ctx.model, enemy, cov);
                    if (rem <= 0.0)
                        continue;
                    const double effHp = (static_cast<int>(ce.ei) == firstTargetEi && firstTargetAfterHp.has_value())
                        ? *firstTargetAfterHp : (enemy.hp * rem);
                    if (effHp <= 0.0)
                        continue;
                    const MilliFunds cap = static_cast<MilliFunds>(std::llround(
                        (static_cast<double>(enemy.replacementCost) * effHp) / UNIFIED_PROD_FULL_HP));
                    if (cap <= 0)
                        continue;
                    uncovLocalEnemyCap += cap;
                    focusList.push_back({ce.ei, effHp, ce.enemyStrike, ce.ourCounter, cap, enemy.minRange <= 1});
                }
                if (focusList.size() >= 2 && uncovLocalEnemyCap > localFriendlyCap)
                {
                    const MilliFunds surplusCap = uncovLocalEnemyCap - localFriendlyCap;
                    std::ranges::sort(focusList, [](const FocusStriker & a, const FocusStriker & b) {
                        return a.enemyStrike * a.remHp > b.enemyStrike * b.remHp;
                    });
                    double simRemHp = std::max(0.0, UNIFIED_PROD_FULL_HP - shot1RetHp);
                    double focusLoss = 0.0;
                    MilliFunds spentSurplus = 0;
                    std::int32_t directUsed = 0;
                    for (const auto & fs : focusList)
                    {
                        if (simRemHp <= 0.0 || spentSurplus >= surplusCap)
                            break;
                        if (fs.isDirect)
                        {
                            if (directUsed >= UNIFIED_PROD_OPEN_ADJACENT_SLOTS)
                                continue;
                            ++directUsed;
                        }
                        const auto & enemy = ctx.input.enemies[fs.ei];
                        const double scaledS = fs.enemyStrike * (fs.remHp / UNIFIED_PROD_FULL_HP) *
                            Access::modelUnitDefenseFactor(ctx.model, ctx.tmpl, 0, simRemHp);
                        const double hitHp = std::min(simRemHp, scaledS / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        if (hitHp <= 0.0)
                            continue;
                        const double afterUs = std::max(0.0, simRemHp - hitHp);
                        const double usLoss = (static_cast<double>(ctx.unitCost) * hitHp) / UNIFIED_PROD_FULL_HP;
                        double eCtrLoss = 0.0;
                        if (afterUs > 0.0 && fs.ourCounter > 0.0 &&
                            ProdInternal::canDefenderCounter(
                                enemy.minRange, ctx.tmpl.minRange, ctx.tmpl.maxRange, ctx.tmpl.canCounterOnRangeAttacks))
                        {
                            const double enemyDef = Access::modelDefenderFactor(ctx.model, enemy, fs.remHp);
                            const double cHp = std::min(
                                fs.remHp,
                                (fs.ourCounter * (afterUs / UNIFIED_PROD_FULL_HP) * enemyDef) /
                                    UNIFIED_PROD_HP_PERCENT_PER_STEP);
                            eCtrLoss = (static_cast<double>(enemy.replacementCost) * cHp) / UNIFIED_PROD_FULL_HP;
                        }
                        focusLoss += std::max(0.0, usLoss - eCtrLoss);
                        simRemHp = afterUs;
                        spentSurplus += fs.liveCap;
                    }
                    if (focusLoss > maxCounterRisk)
                        maxCounterRisk = focusLoss;
                    // A unit killed on the first enemy focus-fire reply cannot earn Turn 2+ shots or lost-front threat denial.
                    if (simRemHp <= 0.0)
                    {
                        const auto & fEnemy = ctx.input.enemies[static_cast<std::size_t>(firstTargetEi)];
                        const double fBase = static_cast<std::size_t>(firstTargetEi) < ctx.tmpl.baseDamageVsEnemy.size()
                            ? ctx.tmpl.baseDamageVsEnemy[static_cast<std::size_t>(firstTargetEi)] : 0.0;
                        const double fRet = static_cast<std::size_t>(firstTargetEi) < ctx.tmpl.returnDamageFromEnemy.size()
                            ? ctx.tmpl.returnDamageFromEnemy[static_cast<std::size_t>(firstTargetEi)] : 0.0;
                        const double shot1Trade =
                            Access::modelFirstStrikeNetTrade(ctx.model, ctx.tmpl, fEnemy, fBase, fRet, ctx.tmpl.minRange) *
                            shotTimeFracAt(ctx.horizon, firstFireTurn);
                        if (shot1Trade < combatOffense)
                        {
                            combatOffense = shot1Trade;
                            totalDenialOffense = 0.0;
                        }
                    }
                }
            }
            return maxCounterRisk;
        }
    } // namespace

    bool UnifiedProductionModel::evaluateCombatGainCached(
        int siteIdx, int tmplIdx, std::int32_t spawnTurn, const ProductionSearchState & state,
        CombatEvalResult & outResult) const
    {
        return evaluateCombatGainFromCached(siteIdx, tmplIdx, spawnTurn, INVALID_TILE, -1, state, outResult);
    }

    bool UnifiedProductionModel::evaluateCombatGainFromCached(
        int siteIdx, int tmplIdx, std::int32_t spawnTurn, TilePoint originTile, std::int32_t startActiveTurn,
        const ProductionSearchState & state, CombatEvalResult & outResult) const
    {
        const bool isResidualOrigin = originTile != INVALID_TILE && startActiveTurn >= spawnTurn + 1;
        const std::span<const double> coverage = state.coverage;
        const MilliFunds friendlyDirectCapital = state.directCapital;
        const std::int32_t friendlyDirectVehicles = state.directVehicles;
        const std::int32_t friendlyScreenBodies = state.screens.additionalBodies;
        const std::int32_t friendlyIndirectCount = state.indirectCount;
        const MilliFunds friendlyAntiAirCapital =
            state.antiAirCapital >= 0 ? state.antiAirCapital : m_input.friendlyAntiAirCapital;
        const std::span<const std::int32_t> threatStopTurns = state.threatStopTurns;
        const NavalState * navalState = state.navalState;
        const DynamicBitMask & boughtTrSiteMask =
            state.boughtCombatTrSiteMask != nullptr ? *state.boughtCombatTrSiteMask : DynamicBitMask{};
        const DynamicBitMask combatBoardMask = makeCombatBoardMask(
            state.combatTransportSlots, state.boughtCombatTransportSlots, boughtTrSiteMask);
        const MilliFunds frontBoughtCap = state.frontBoughtCap;

        const bool profOn = m_fast && m_fast->prof.enabled;
        FastCache::ScopedTimer cbtTimer(profOn, m_fast ? &m_fast->prof.cbtNs : nullptr);
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        const MilliFunds unitCost = templateCostFor(siteIdx, tmplIdx, spawnTurn);
        if (!m_fast || !tmpl.hasWeapons || tmpl.movementPoints <= 0 || m_input.enemies.empty() ||
            (isResidualOrigin && startActiveTurn >= m_input.horizonTurns))
            return false;
        const std::size_t stKey =
            static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
        const auto & snap = m_fast->snap();
        DynamicBitMask effCombatBoardMask;
        if (!isResidualOrigin && combatBoardMask.any() && snap.transportTablesReady)
        {
            if (combatBoardMask.test(0) &&
                stKey < snap.waitingTransportCombatBySiteTmpl.size() &&
                !snap.waitingTransportCombatBySiteTmpl[stKey].empty())
            {
                effCombatBoardMask.set(0);
            }
            const bool hasBoughtReq = ((combatBoardMask.lo >> 1) != 0ULL) || !combatBoardMask.hi.empty();
            if (hasBoughtReq && stKey < snap.boughtTransportCombatBySiteTmpl.size())
            {
                for (const auto & bleg : snap.boughtTransportCombatBySiteTmpl[stKey])
                {
                    if (bleg.sourceSiteIdx >= 0)
                    {
                        const std::size_t bit = static_cast<std::size_t>(bleg.sourceSiteIdx) + 1;
                        if (combatBoardMask.test(bit))
                            effCombatBoardMask.set(bit);
                    }
                }
            }
        }
        const bool canUseCombatBoard = effCombatBoardMask.any();
        const std::int32_t fallbackMoveTurns =
            m_combatMoveTurns[static_cast<std::size_t>(siteIdx)][static_cast<std::size_t>(tmplIdx)];
        if (fallbackMoveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS && !canUseCombatBoard)
            return false;

        auto & sc = *m_fast->sc;
        if (stKey < sc.siteTmplPrecomputed.size() && sc.siteTmplPrecomputed[stKey] == 0)
            ensureSiteTmplPrecomputed(siteIdx, tmplIdx);
        if (m_fast->mutableDynSnap != nullptr && stKey < snap.dynSiteTmplCombat.size() &&
            !snap.dynSiteTmplCombat[stKey].ready)
        {
            ensureDynSiteTmplCombat(siteIdx, tmplIdx);
        }
        if (stKey >= sc.siteTmplCombatMeta.size() || stKey >= snap.dynSiteTmplCombat.size() ||
            !snap.dynSiteTmplCombat[stKey].ready)
        {
            return false;
        }
        const auto & meta = sc.siteTmplCombatMeta[stKey];
        const auto & dyn = snap.dynSiteTmplCombat[stKey];
        const std::size_t turnBucket = static_cast<std::size_t>(
            std::clamp<std::int32_t>(spawnTurn, 0, static_cast<std::int32_t>(PROD_WAVE_BUCKETS - 1)));
        if (isResidualOrigin)
        {
            const bool hasLiveTarget = std::ranges::any_of(dyn.waveTargetIndices[turnBucket], [&](std::uint16_t idx) {
                const std::size_t ei = static_cast<std::size_t>(meta.targetableEnemies[idx].ei);
                return ei < m_input.enemies.size() && !m_input.enemies[ei].isProjected;
            });
            if (!hasLiveTarget)
                return false;
        }

        const NavalState effNaval = navalState != nullptr ? *navalState : initialNavalState();
        const bool isNavalTmpl = ProdInternal::isNavalUnitType(tmpl.unitType);
        const bool isAirTmpl = ProdInternal::isAirUnitType(tmpl.unitType, tmpl.bypassesGroundDefense);
        const std::int32_t horizon = m_input.horizonTurns;
        const std::int32_t enemyCount = static_cast<std::int32_t>(m_input.enemies.size());
        const MilliFunds domainDirectCapital = isNavalTmpl ? effNaval.directCapital : friendlyDirectCapital;
        const std::int32_t domainDirectVehicles = isNavalTmpl ? effNaval.directCount : friendlyDirectVehicles;
        const std::int32_t domainIndirectCount = isNavalTmpl ? effNaval.indirectCount : friendlyIndirectCount;
        const std::int32_t domainLiveEnemyCount = isNavalTmpl ? m_liveNavalEnemyCount : m_liveGroundEnemyCount;
        const std::int32_t domainFrontSlots = isNavalTmpl ? m_navalFrontDirectSlots : m_totalFrontDirectSlots;
        const std::int32_t totalScreenBodies = isNavalTmpl
            ? (effNaval.directCount + m_input.friendlyNavalScreenBodies)
            : (friendlyDirectVehicles + friendlyScreenBodies);
        const std::int32_t directEnemyCount =
            isNavalTmpl ? m_fast->navalDirectEnemyCount : m_fast->groundDirectEnemyCount;
        const MilliFunds simulEnemyDirectCap =
            isNavalTmpl ? m_fast->navalSimulEnemyDirectCap : m_fast->groundSimulEnemyDirectCap;
        const std::int32_t simulAttackers = domainFrontSlots > 0
            ? std::min(domainFrontSlots, directEnemyCount)
            : directEnemyCount;
        const std::int32_t nextInd = domainIndirectCount + 1;
        const std::int32_t reqDirectVehicles = domainFrontSlots > 0
            ? std::min(domainFrontSlots, nextInd)
            : nextInd;
        const std::int32_t openReqScreen = isNavalTmpl ? nextInd : 2 * nextInd;
        const std::int32_t reqScreenBodies = domainFrontSlots > 0
            ? std::min(domainFrontSlots, 2 * nextInd)
            : openReqScreen;
        // Open fronts require direct armor; constrained chokes allow a deep sacrificial blocker wall to seal all lanes.
        const bool screenGeometryIntact =
            domainDirectVehicles >= reqDirectVehicles &&
            totalScreenBodies >= reqScreenBodies &&
            domainDirectCapital >= tmpl.cost * static_cast<MilliFunds>(nextInd);
        const std::int32_t reqWallBodies = domainFrontSlots > 0 ? domainFrontSlots : reqScreenBodies;
        const bool hasDirectParity =
            domainDirectCapital >= static_cast<MilliFunds>(nextInd) * simulEnemyDirectCap;
        const bool hasBodyDepth = (totalScreenBodies - simulAttackers * nextInd >= reqWallBodies);
        const bool chokeWallIntact =
            domainFrontSlots > 0 && totalScreenBodies >= reqScreenBodies && hasBodyDepth;
        const bool isIndirect = !tmpl.canMoveAndFire && tmpl.maxRange > 1;
        const bool indirectProtectedByScreen = isIndirect &&
            ((screenGeometryIntact && (hasDirectParity || hasBodyDepth)) || chokeWallIntact);
        MilliFunds minScreenUnitCost = tmpl.cost;
        if (isNavalTmpl)
            minScreenUnitCost = m_fast->minNavalScreenCost > 0 ? m_fast->minNavalScreenCost : tmpl.cost;
        else if (m_fast->minGroundScreenCost > 0)
            minScreenUnitCost = m_fast->minGroundScreenCost;
        const bool isGroundDirect = tmpl.canMoveAndFire && tmpl.minRange == 1 &&
            ProdInternal::isGroundDomainUnit(tmpl.unitType, tmpl.bypassesGroundDefense);
        const std::int32_t screenSupportedIndirects = isNavalTmpl ? totalScreenBodies : totalScreenBodies / 2;
        const std::int32_t frontSupportedIndirects = domainFrontSlots > 0
            ? std::min(screenSupportedIndirects, domainFrontSlots)
            : screenSupportedIndirects;
        const std::int32_t indirectTargetCap = std::max<std::int32_t>(
            1, std::min(frontSupportedIndirects, domainLiveEnemyCount));
        const bool congestedIndirect = isIndirect && !isAirTmpl &&
            domainIndirectCount >= indirectTargetCap;

        std::int32_t groundAhead = 0;
        if (isGroundDirect && domainFrontSlots > 0)
        {
            const std::int32_t baseDirectVeh = effectiveDirectVehicles();
            const std::int32_t baseScreens = effectiveScreenBodies();
            if (static_cast<std::size_t>(tmplIdx) < snap.liveGroundAheadByTmpl.size() &&
                snap.liveGroundAheadByTmpl[static_cast<std::size_t>(tmplIdx)] >= 0)
            {
                groundAhead = snap.liveGroundAheadByTmpl[static_cast<std::size_t>(tmplIdx)];
                const std::int32_t boughtDirect = std::max<std::int32_t>(0, friendlyDirectVehicles - baseDirectVeh);
                const MilliFunds boughtDirectCap = std::max<MilliFunds>(0, friendlyDirectCapital - m_input.friendlyDirectCapital);
                if (boughtDirect > 0 && boughtDirectCap >= unitCost * static_cast<MilliFunds>(boughtDirect))
                    groundAhead += boughtDirect;
                const std::int32_t boughtScreens = std::max<std::int32_t>(0, friendlyScreenBodies - baseScreens);
                if (boughtScreens > 0 && m_fast->minGroundScreenCost >= unitCost)
                    groundAhead += boughtScreens;
                const std::int32_t boughtIndirect = std::max<std::int32_t>(0, friendlyIndirectCount - m_input.friendlyIndirectCount);
                if (boughtIndirect > 0 && m_fast->minGroundIndirectCost >= unitCost)
                    groundAhead += boughtIndirect;
            }
            else
            {
                const MilliFunds avgDirectCost = friendlyDirectVehicles > 0
                    ? (friendlyDirectCapital / friendlyDirectVehicles) : 0;
                groundAhead = (friendlyDirectVehicles > 0 && (avgDirectCost == 0 || avgDirectCost >= unitCost))
                    ? friendlyDirectVehicles : 0;
                if (tmpl.canCapture)
                    groundAhead += friendlyScreenBodies + friendlyIndirectCount;
                else if (m_fast->minGroundIndirectCost >= unitCost)
                    groundAhead += friendlyIndirectCount;
            }
        }

        std::int32_t effAntiSubRank = 0;
        std::int32_t effGroundAntiFlakRank = 0;
        std::int32_t effStealthAntiSubRank = 0;
        if (stKey < sc.factoryCounters.size())
        {
            const auto & fcs = sc.factoryCounters[stKey];
            if (meta.hasSubAntiSubFactoryCounter && m_input.enemySubCapital > 0)
            {
                for (const auto & fc : fcs)
                {
                    if (1 + fc.sReachTurns >= horizon)
                        continue;
                    if (fc.subAntiSubThreshold >= 0 && effNaval.antiSubCapital >= fc.subAntiSubThreshold)
                        ++effAntiSubRank;
                }
            }
            if (meta.hasGroundAntiFlakFactoryCounter && isAirTmpl)
            {
                for (const auto & fc : fcs)
                {
                    if (fc.groundDeterThreshold >= 0 && friendlyDirectCapital >= fc.groundDeterThreshold)
                        ++effGroundAntiFlakRank;
                }
            }
            if (meta.hasAntiStealthFactoryCounter && tmpl.isStealthCapable)
            {
                for (const auto & fc : fcs)
                {
                    if (fc.isAntiStealthCounterVsStealth)
                    {
                        const MilliFunds stealthPlusPrey = effNaval.stealthCapital + fc.existingNonStealthPreyCap;
                        if (stealthPlusPrey <= 0 ||
                            (fc.stealthVulnThreshold >= 0 && stealthPlusPrey <= fc.stealthVulnThreshold))
                        {
                            ++effStealthAntiSubRank;
                        }
                    }
                }
            }
        }

        bool hasUncoveredLiveAir = false;
        if (m_fast->hasLiveAirEnemy)
        {
            for (int ei = 0; ei < enemyCount; ++ei)
            {
                const auto & enemy = m_input.enemies[static_cast<std::size_t>(ei)];
                if (enemy.isProjected || enemy.hp <= 0.0 ||
                    !ProdInternal::isAirUnitType(enemy.unitType, enemy.bypassesGroundScreen))
                {
                    continue;
                }
                const double cov = static_cast<std::size_t>(ei) < coverage.size()
                    ? coverage[static_cast<std::size_t>(ei)] : 0.0;
                if (enemyRemainingShare(enemy, cov) > 0.0)
                {
                    hasUncoveredLiveAir = true;
                    break;
                }
            }
        }

        CombatCacheKeyView combatView;
        combatView.siteIdx = siteIdx;
        combatView.tmplIdx = tmplIdx;
        combatView.spawnTurn = spawnTurn;
        combatView.originTile = isResidualOrigin ? originTile : INVALID_TILE;
        combatView.startActiveTurn = isResidualOrigin ? startActiveTurn : -1;
        combatView.indirectScreened = indirectProtectedByScreen;
        combatView.hasDirectParity = hasDirectParity;
        combatView.hasUncoveredLiveAir = hasUncoveredLiveAir;
        combatView.combatBoardMask = effCombatBoardMask.view();
        combatView.effSacrificialBodies = (indirectProtectedByScreen && !hasDirectParity)
            ? std::max<std::int32_t>(0, totalScreenBodies - simulAttackers * domainIndirectCount)
            : 0;
        combatView.effScreenWallBodies = indirectProtectedByScreen ? totalScreenBodies : 0;
        combatView.effDirectVehicles = (isGroundDirect && domainFrontSlots > 0 && groundAhead > domainFrontSlots)
            ? groundAhead : 0;
        combatView.effIndirectCap = (isIndirect && !isAirTmpl) ? indirectTargetCap : 0;
        combatView.effIndirectCount = isIndirect ? domainIndirectCount : 0;
        combatView.effAntiSubRank = effAntiSubRank;
        combatView.effGroundAntiFlakRank = effGroundAntiFlakRank;
        combatView.effStealthAntiSubRank = effStealthAntiSubRank;
        // Without boarding, anti-air capital only changes which static factory
        // thresholds are met. Boarding can uncover additional counters at runtime.
        const auto & aaThresholds = meta.factoryAntiAirThresholds;
        combatView.effAntiAirState = canUseCombatBoard ? friendlyAntiAirCapital :
            static_cast<MilliFunds>(std::ranges::upper_bound(aaThresholds, friendlyAntiAirCapital) - aaThresholds.begin());
        combatView.effDomainFrontSlots = domainFrontSlots;
        combatView.effNavalState = effNaval;
        const bool siteHasOvermatch = static_cast<std::size_t>(siteIdx) < snap.siteHasOvermatchFront.size() &&
            snap.siteHasOvermatchFront[static_cast<std::size_t>(siteIdx)] != 0;
        const MilliFunds effFrontBoughtCap = siteHasOvermatch ? std::max<MilliFunds>(0, frontBoughtCap) : 0;
        // effFrontBoughtCap is only read inside std::max(effFrontBoughtCap, otherWaveMass), so values <= otherWaveMass are equivalent to 0.
        MilliFunds keyFrontBoughtCap = 0;
        if (siteHasOvermatch && effFrontBoughtCap > 0)
        {
            const MilliFunds waveBudgetKey = (spawnTurn == 0)
                ? m_input.currentFunds
                : std::max<MilliFunds>(0, m_input.nextTurnIncome - m_input.nextTurnRepairBill);
            const MilliFunds otherWaveMassKey = static_cast<std::size_t>(siteIdx) < snap.siteOtherFrontMassCap.size()
                ? std::min<MilliFunds>(std::max<MilliFunds>(0, waveBudgetKey - unitCost),
                                       snap.siteOtherFrontMassCap[static_cast<std::size_t>(siteIdx)])
                : 0;
            if (effFrontBoughtCap > otherWaveMassKey)
                keyFrontBoughtCap = effFrontBoughtCap;
        }
        combatView.effFrontBoughtCap = keyFrontBoughtCap;
        const auto & activeCovList = dyn.activeCovEnemies[turnBucket][indirectProtectedByScreen ? 1 : 0];
        auto & covBits = m_fast->scratchCoverageBits;
        const auto & waveTargetIdxList = dyn.waveTargetIndices[turnBucket];
        auto & stopBuf = m_fast->scratchStopTurns;
        if (!canUseCombatBoard)
        {
            covBits.resize(activeCovList.size());
            for (std::size_t i = 0; i < activeCovList.size(); ++i)
            {
                const std::size_t ei = activeCovList[i];
                const double c = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
                covBits[i] = std::bit_cast<std::uint64_t>(c);
            }
            if (spawnTurn >= 0 && spawnTurn < static_cast<std::int32_t>(PROD_WAVE_BUCKETS))
            {
                const auto & waveStopIds = dyn.waveStopEnemyIds[turnBucket];
                stopBuf.resize(waveStopIds.size());
                for (std::size_t i = 0; i < waveStopIds.size(); ++i)
                {
                    const std::size_t ei = static_cast<std::size_t>(waveStopIds[i]);
                    const double c = ei < coverage.size() ? coverage[ei] : 0.0;
                    std::int32_t st = (c > 0.0 && ei < threatStopTurns.size()) ? threatStopTurns[ei] : horizon;
                    if (st <= 0 || st >= horizon)
                        st = horizon;
                    stopBuf[i] = st;
                }
            }
            else
            {
                stopBuf.clear();
                stopBuf.reserve(waveTargetIdxList.size());
                for (const std::uint16_t teIdx : waveTargetIdxList)
                {
                    const auto & te = meta.targetableEnemies[teIdx];
                    const std::int32_t earliestFire = isResidualOrigin
                        ? std::max(startActiveTurn, te.earliestEngage)
                        : std::max(spawnTurn + 1 + te.firstMoveTurns + te.minSetupTurn, te.earliestEngage + te.minSetupTurn);
                    if (earliestFire >= horizon)
                        continue;
                    const std::size_t ei = static_cast<std::size_t>(te.ei);
                    const double c = ei < coverage.size() ? coverage[ei] : 0.0;
                    std::int32_t st = (c > 0.0 && ei < threatStopTurns.size()) ? threatStopTurns[ei] : horizon;
                    if (st > 0 && st < horizon)
                    {
                        const auto & tf = m_enemyThreatFromTurn[ei];
                        if (static_cast<std::size_t>(st) >= tf.size() || tf[static_cast<std::size_t>(st)] <= 0)
                            st = horizon;
                    }
                    else
                    {
                        st = horizon;
                    }
                    stopBuf.push_back(st);
                }
                if (static_cast<std::size_t>(tmplIdx) < sc.tmplHardCounters.size())
                {
                    for (const auto & hc : sc.tmplHardCounters[static_cast<std::size_t>(tmplIdx)])
                    {
                        if (hc.ej < 0 || static_cast<std::size_t>(hc.ej) >= m_input.enemies.size())
                            continue;
                        const std::size_t ej = static_cast<std::size_t>(hc.ej);
                        const double c = ej < coverage.size() ? coverage[ej] : 0.0;
                        std::int32_t st = (c > 0.0 && ej < threatStopTurns.size()) ? threatStopTurns[ej] : horizon;
                        if (st <= 0 || st >= horizon)
                            st = horizon;
                        stopBuf.push_back(st);
                    }
                }
            }
        }
        else
        {
            const std::size_t totalE = m_input.enemies.size();
            covBits.resize(totalE);
            stopBuf.resize(totalE);
            for (std::size_t ei = 0; ei < totalE; ++ei)
            {
                const double c = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
                covBits[ei] = std::bit_cast<std::uint64_t>(c);
                std::int32_t st = (c > 0.0 && ei < threatStopTurns.size()) ? threatStopTurns[ei] : horizon;
                if (st > 0 && st < horizon)
                {
                    const auto & tf = m_enemyThreatFromTurn[ei];
                    if (static_cast<std::size_t>(st) >= tf.size() || tf[static_cast<std::size_t>(st)] <= 0)
                        st = horizon;
                }
                else
                {
                    st = horizon;
                }
                stopBuf[ei] = st;
            }
        }
        const auto zoneArrivalTurn = [&](const FastCache::IndirectZoneEntry & zone) {
            const auto moveTurn = indirectProtectedByScreen ? zone.bestTurnsScreened : zone.bestTurnsUnscreened;
            if (moveTurn >= UNIFIED_PROD_UNREACHABLE_TURNS)
                return horizon;
            const auto arrival = static_cast<std::int64_t>(spawnTurn) + 1 + moveTurn + 1;
            return arrival < horizon ? static_cast<std::int32_t>(arrival) : horizon;
        };
        if (!isResidualOrigin && isIndirect && stKey < snap.indirectZoneTargets.size())
        {
            for (const auto & zone : snap.indirectZoneTargets[stKey])
            {
                const auto earliest = zoneArrivalTurn(zone);
                if (zone.propIdx < 0 || earliest >= horizon)
                    continue;
                const auto property = static_cast<std::size_t>(zone.propIdx);
                const auto claim = property < state.claimedTurns.size() ? state.claimedTurns[property] : horizon;
                // Both denial checks compare the claim against a turn in [earliest, horizon).
                stopBuf.push_back(std::clamp(claim, earliest - 1, horizon - 1));
            }
        }
        const std::int32_t effStartTurn = isResidualOrigin ? startActiveTurn : (spawnTurn + 1);
        // Bands already stopped before effStartTurn cannot pay or emit an edit.
        appendCoveredReliefKey(stopBuf, state.coveredRelief, &dyn.activeCovMaskUnion[turnBucket], effStartTurn);
        combatView.coverageBits = covBits;
        combatView.threatStopTurns = stopBuf;
        const bool needClaimedForUnlock = !snap.guardedFerryEnemyList.empty() &&
            (canUseCombatBoard ||
             dyn.activeCovMaskUnion[turnBucket].intersects(snap.guardedFerryEnemyMask));
        const bool needClaimed = !m_fast->skipClaimedCopy || needClaimedForUnlock;
        std::size_t combatKeyHash = 0;
        if (m_fast->findCombatCache(combatView, combatKeyHash, outResult, needClaimed) ||
            (m_fast->masterTomorrowReadCache != nullptr &&
             m_fast->masterTomorrowReadCache->findCombatCache(combatView, combatKeyHash, outResult, needClaimed)))
        {
            if (profOn)
                ++m_fast->prof.cbtHit;
            return true;
        }
        if (profOn)
            ++m_fast->prof.cbtMiss;

        auto & engaged = m_fast->scratchEngaged;
        engaged.assign(static_cast<std::size_t>(enemyCount), 0);
        SmallClaimedCoverage claimedCoverage;

        std::int32_t curTurn = effStartTurn;
        TilePoint curTile = isResidualOrigin ? originTile : m_input.sites[static_cast<std::size_t>(siteIdx)].tile;
        double curHp = UNIFIED_PROD_FULL_HP;
        const auto visibleDailyBurn = tmpl.dailyFuelBurn.value_or(0);
        const auto activeDailyBurn = tmpl.isStealthCapable
            ? std::max(visibleDailyBurn, tmpl.hiddenDailyFuelBurn.value_or(0)) : visibleDailyBurn;
        const bool trackFuel = tmpl.maxFuel > 0 && tmpl.dailyFuelBurn &&
            (!tmpl.isStealthCapable || tmpl.hiddenDailyFuelBurn) && activeDailyBurn > 0 &&
            tmpl.gridId >= 0 && static_cast<std::size_t>(tmpl.gridId) < m_input.grids.size();
        std::int64_t curFuel = tmpl.maxFuel;
        if (trackFuel && isResidualOrigin)
        {
            const std::int32_t elapsedTurns = std::max<std::int32_t>(0, startActiveTurn - (spawnTurn + 1));
            curFuel = std::max<std::int64_t>(0, curFuel - static_cast<std::int64_t>(elapsedTurns) * activeDailyBurn);
        }
        const bool hasSplitAmmo = !tmpl.weaponSlotVsEnemy.empty() && (tmpl.maxAmmo1 >= 0 || tmpl.maxAmmo2 >= 0);
        std::int32_t remAmmo = tmpl.maxAmmo > 0 ? tmpl.maxAmmo : horizon;
        std::int32_t remAmmo1 = tmpl.maxAmmo1 > 0 ? tmpl.maxAmmo1 : horizon;
        std::int32_t remAmmo2 = tmpl.maxAmmo2 > 0 ? tmpl.maxAmmo2 : horizon;
        std::int32_t remScreenBodies = (!hasDirectParity && domainIndirectCount > 0)
            ? std::max<std::int32_t>(0, totalScreenBodies - simulAttackers * domainIndirectCount)
            : totalScreenBodies;
        bool firstTarget = true;
        bool usedBoarding = false;
        bool usedBoughtBoarding = false;
        bool usedBoardScreened = false;
        std::vector<FastCache::FactoryCounterEntry> boardFactoryCounters;
        bool boardFactoryCountersBuilt = false;
        std::int32_t targetsEngaged = 0;
        std::int32_t firstFireTurn = UNIFIED_PROD_UNREACHABLE_TURNS;
        TilePoint firstEngageSq = INVALID_TILE;
        int firstTargetEi = -1;
        bool firstTargetKilled = false;
        DynamicBitMask replyUsedMask;
        bool factoryCounterApplied = false;
        double totalOffense = 0.0;
        double totalDenialOffense = 0.0;
        double pendingT1FocusPenalty = 0.0;

        const auto & hardCounters = sc.tmplHardCounters[static_cast<std::size_t>(tmplIdx)];
        const TilePoint siteTile = curTile;

        CombatSimContext simCtx{
            *this, m_input, *m_fast, snap, sc, siteIdx, tmplIdx, stKey, spawnTurn, horizon,
            unitCost, tmpl, meta, dyn, coverage, threatStopTurns, state.coveredRelief, siteTile, isNavalTmpl,
            isGroundDirect, isIndirect, indirectProtectedByScreen, hasDirectParity, congestedIndirect,
            canUseCombatBoard, hasUncoveredLiveAir, domainFrontSlots, totalScreenBodies, simulAttackers, reqScreenBodies,
            minScreenUnitCost, domainIndirectCount, indirectTargetCap, combatView.effDirectVehicles,
            friendlyDirectCapital, friendlyAntiAirCapital, effNaval, hasSplitAmmo, remAmmo, remAmmo1,
            remAmmo2, engaged, replyUsedMask};

        while (curTurn < horizon && curHp > 0.0 && hasAnyAmmoLeft(simCtx))
        {
            TargetPickState pick;
            pick.bestAfterHp = curHp;
            pick.bestAfterScreenBodies = remScreenBodies;
            pick.bestEndTurn = horizon;

            const bool useSitePrecomp = firstTarget && !isResidualOrigin;
            bool hcCovDirty = false;
            if (useSitePrecomp && !canUseCombatBoard && tmpl.canMoveAndFire)
            {
                for (const auto & hc : hardCounters)
                {
                    const std::size_t uEj = static_cast<std::size_t>(hc.ej);
                    if (uEj < m_input.enemies.size() && m_input.enemies[uEj].isProjected)
                        continue;
                    const double c = (uEj < coverage.size() && coverage[uEj] > 0.0) ? coverage[uEj] : 0.0;
                    if (std::bit_cast<std::uint64_t>(c) != snap.baseEnemyCoverageBits[uEj])
                    {
                        hcCovDirty = true;
                        break;
                    }
                }
            }
            if (!hcCovDirty && useSitePrecomp && !canUseCombatBoard && tmpl.canMoveAndFire)
            {
                const BaseT1Key t1Key{stKey, spawnTurn, combatView.effDirectVehicles, false, hasUncoveredLiveAir};
                auto t1It = m_fast->baseT1Cache.find(t1Key);
                if (t1It == m_fast->baseT1Cache.end())
                {
                    std::vector<FastCache::BaseT1Entry> entries;
                    entries.reserve(waveTargetIdxList.size());
                    for (const std::uint16_t origIdx : waveTargetIdxList)
                    {
                        const std::size_t ei = static_cast<std::size_t>(meta.targetableEnemies[origIdx].ei);
                        const double bCov = ei < snap.baseEnemyCoverage.size() ? snap.baseEnemyCoverage[ei] : 0.0;
                        FastCache::BaseT1Entry entry;
                        if (simulateDirectTarget1Entry(simCtx, origIdx, bCov, horizon, true, entry))
                            entries.push_back(entry);
                    }
                    std::ranges::sort(entries, [](const FastCache::BaseT1Entry & a, const FastCache::BaseT1Entry & b) {
                        if (a.rate != b.rate) return a.rate > b.rate;
                        if (a.gain != b.gain) return a.gain > b.gain;
                        return a.origIdx < b.origIdx;
                    });
                    t1It = m_fast->baseT1Cache.emplace(t1Key, std::move(entries)).first;
                }
                DynamicBitMask dirtyT1Mask;
                for (const std::uint16_t origIdx : waveTargetIdxList)
                {
                    const std::size_t ei = static_cast<std::size_t>(meta.targetableEnemies[origIdx].ei);
                    const double c = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
                    bool isDirty = std::bit_cast<std::uint64_t>(c) != snap.baseEnemyCoverageBits[ei] ||
                        (c > 0.0 && ei < m_enemyPerTurnThreat.size() && m_enemyPerTurnThreat[ei] > 0);
                    if (!isDirty && c > 0.0 && ei < threatStopTurns.size())
                    {
                        const std::int32_t st = threatStopTurns[ei];
                        if (st > 0 && st < horizon && static_cast<std::size_t>(st) < m_enemyThreatFromTurn[ei].size() &&
                            (m_enemyThreatFromTurn[ei][static_cast<std::size_t>(st)] > 0 ||
                             (ei < m_enemyPerTurnThreat.size() && m_enemyPerTurnThreat[ei] > 0)))
                        {
                            isDirty = true;
                        }
                    }
                    if (isDirty)
                        dirtyT1Mask.set(ei);
                }
                std::uint16_t bestOrigIdx = std::numeric_limits<std::uint16_t>::max();
                for (const auto & e : t1It->second)
                {
                    if (dirtyT1Mask.test(static_cast<std::size_t>(e.ei)))
                        continue;
                    pick.bestRate = e.rate;
                    pick.bestGain = e.gain;
                    pick.bestDenialGain = e.denialGain;
                    pick.bestRelief = e.relief;
                    pick.bestAfterHp = e.afterHp;
                    pick.bestClaimedFrac = e.claimedFrac;
                    pick.bestEndTurn = e.endTurn;
                    pick.bestFireTurn = e.fireTurn;
                    pick.bestAmmoSpent = e.ammoSpent;
                    pick.bestEngageSq = e.engageSq;
                    pick.bestOpenFieldMobile = e.openFieldMobile;
                    pick.bestEi = e.ei;
                    bestOrigIdx = e.origIdx;
                    break;
                }
                if (dirtyT1Mask.any())
                {
                    for (const std::uint16_t origIdx : waveTargetIdxList)
                    {
                        const std::size_t ei = static_cast<std::size_t>(meta.targetableEnemies[origIdx].ei);
                        if (!dirtyT1Mask.test(ei))
                            continue;
                        const double cov = ei < coverage.size() ? coverage[ei] : 0.0;
                        const std::int32_t prevStop = ei < threatStopTurns.size() ? threatStopTurns[ei] : horizon;
                        FastCache::BaseT1Entry cand;
                        if (!simulateDirectTarget1Entry(simCtx, origIdx, cov, prevStop, false, cand))
                            continue;
                        if (cand.rate > pick.bestRate ||
                            (cand.rate == pick.bestRate && (cand.gain > pick.bestGain ||
                             (cand.gain == pick.bestGain && cand.origIdx < bestOrigIdx))))
                        {
                            pick.bestRate = cand.rate;
                            pick.bestGain = cand.gain;
                            pick.bestDenialGain = cand.denialGain;
                            pick.bestRelief = std::move(cand.relief);
                            pick.bestAfterHp = cand.afterHp;
                            pick.bestClaimedFrac = cand.claimedFrac;
                            pick.bestEndTurn = cand.endTurn;
                            pick.bestFireTurn = cand.fireTurn;
                            pick.bestAmmoSpent = cand.ammoSpent;
                            pick.bestEngageSq = cand.engageSq;
                            pick.bestOpenFieldMobile = cand.openFieldMobile;
                            pick.bestEi = cand.ei;
                            bestOrigIdx = cand.origIdx;
                        }
                    }
                }
            }
            else
            {
                const std::vector<std::pair<std::int32_t, TilePoint>> * curTarget2Moves =
                    useSitePrecomp ? nullptr : computeTarget2MovesForTile(simCtx, curTile);
                for (const std::uint16_t teIdx : waveTargetIdxList)
                {
                    const auto & te = meta.targetableEnemies[teIdx];
                    if (meta.maroonedGroundLandmass && !canUseCombatBoard && te.escapableOffshoreNaval)
                        continue;
                    const int ei = te.ei;
                    if (engaged[static_cast<std::size_t>(ei)] != 0)
                        continue;
                    const std::int32_t minFireCheck = isResidualOrigin
                        ? std::max(startActiveTurn, te.earliestEngage)
                        : std::max(spawnTurn + 1 + te.firstMoveTurns + te.minSetupTurn, te.earliestEngage + te.minSetupTurn);
                    if (minFireCheck >= horizon)
                        continue;
                    const auto & enemy = m_input.enemies[static_cast<std::size_t>(ei)];
                    // Post-capture combat contests live enemies only, never speculative unbuilt rollout spawns.
                    if (isResidualOrigin && enemy.isProjected)
                        continue;
                    const double cov = static_cast<std::size_t>(ei) < coverage.size()
                        ? coverage[static_cast<std::size_t>(ei)] : 0.0;
                    const double remaining = enemyRemainingShare(enemy, cov);
                    const double uncovered = std::max(0.0, 1.0 - std::max(0.0, cov));
                    std::int32_t moveTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                    TilePoint precomputedBestSq = INVALID_TILE;
                    if (useSitePrecomp)
                    {
                        moveTurns = te.firstMoveTurns;
                    }
                    else if (curTarget2Moves != nullptr)
                    {
                        const auto [bestMoveTurns, sq] = (*curTarget2Moves)[static_cast<std::size_t>(ei)];
                        moveTurns = bestMoveTurns;
                        precomputedBestSq = sq;
                    }
                    if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    // Strictly faster mobile enemies across another flank (moveTurns > 1) that lose the 1v1 front-shift away instead of queuing as Target 2+.
                    if (!firstTarget && moveTurns > 1 && te.fasterFleeingFlank)
                        continue;
                    // Indirects cannot move and fire on the same turn; narrow chokepoints delay extra ground congestion.
                    const std::int32_t setupTurn = (!tmpl.canMoveAndFire && (moveTurns > 0 || !firstTarget)) ? 1 : 0;
                    const std::int32_t frontSlots = m_totalFrontDirectSlots > 0
                        ? m_totalFrontDirectSlots : enemy.directAttackSlots;
                    const bool congestedDirectChoke = isGroundDirect && !enemy.bypassesGroundScreen &&
                        frontSlots > 0 && combatView.effDirectVehicles > frontSlots;
                    std::int32_t chokeQueueTurns = congestedIndirect ? (domainIndirectCount / indirectTargetCap) : 0;
                    if (congestedDirectChoke)
                        chokeQueueTurns = (combatView.effDirectVehicles - 1) / frontSlots;
                    const std::int32_t effMoveTurns = firstTarget ? std::max<std::int32_t>(0, moveTurns - 1) : moveTurns;
                    const std::int32_t fireTurn =
                        std::max(curTurn + effMoveTurns + setupTurn + chokeQueueTurns, te.earliestEngage + setupTurn);
                    if (fireTurn >= horizon)
                        continue;

                    const TilePoint bestSq = useSitePrecomp ? te.firstBestSq : precomputedBestSq;
                    const TilePoint approachFrom = firstTarget ? siteTile : curTile;
                    const double baseDmg = te.baseDmg;
                    const double retDmg = te.retDmg;
                    const std::int32_t startSlotAmmo = ammoLeftForEnemy(simCtx, ei);
                    const std::int32_t prevStopTurn =
                        static_cast<std::size_t>(ei) < threatStopTurns.size()
                        ? threatStopTurns[static_cast<std::size_t>(ei)] : horizon;
                    const bool indirectCanBeRetaliated = useSitePrecomp
                        ? te.firstTargetIndirectRetaliates
                        : (!tmpl.canMoveAndFire && enemy.canMoveAndFire && bestSq != INVALID_TILE &&
                           (enemyAttackTurnsToTile(static_cast<std::size_t>(ei), bestSq) - enemy.spawnDelayTurns) <= 1);
                    const bool enemyBlockedAtStart =
                        enemyBlockedByScreenWall(static_cast<std::size_t>(ei), remScreenBodies, hasDirectParity, domainFrontSlots);
                    const bool covScreenIntact = indirectProtectedByScreen && enemyBlockedAtStart &&
                        (hasDirectParity || remScreenBodies - simulAttackers >= reqScreenBodies);
                    auto relief = evaluateCoveredEnemyRelief(
                        simCtx, enemy, static_cast<std::size_t>(ei), cov, prevStopTurn, fireTurn,
                        curHp, startSlotAmmo, bestSq, baseDmg, retDmg,
                        te.openFieldMobile, te.fasterFleeingEnemy, te.speculativeUnbuiltAir,
                        indirectCanBeRetaliated, covScreenIntact, te.eStrike);
                    if (remaining <= 0.0 && relief.netGain <= 0.0)
                        continue;
                    const double startEnemyHp = enemy.hp * remaining;
                    double simHp = curHp;
                    double simEnemyHp = startEnemyHp;
                    double creditedDenialFrac = 0.0;
                    std::int32_t simTurn = fireTurn;
                    std::int32_t simAmmo = startSlotAmmo;
                    std::int32_t simScreenBodies = remScreenBodies;
                    double targetGain = 0.0;
                    double targetDenialGain = 0.0;
                    const auto & threatFromTurn = m_enemyThreatFromTurn[static_cast<std::size_t>(ei)];
                    const double prevStream =
                        (prevStopTurn > 0 && static_cast<std::size_t>(prevStopTurn) < threatFromTurn.size())
                        ? static_cast<double>(threatFromTurn[static_cast<std::size_t>(prevStopTurn)]) : 0.0;
                    const double threatHpNorm = std::max(MIN_THREAT_HP_NORM, remaining * UNIFIED_PROD_FULL_HP);
                    const double arrivalBookFrac = shotTimeFracAt(horizon, fireTurn);
                    const bool specAir = te.speculativeUnbuiltAir ||
                        (!hasUncoveredLiveAir && enemy.isProjected &&
                         ProdInternal::isAirUnitType(enemy.unitType, enemy.bypassesGroundScreen));
                    // Unscreened indirects spending a setup turn absorb first strike before firing; sacrificial screens absorb E0 attackers at body cost.
                    if (remaining > 0.0 && setupTurn > 0 && bestSq != INVALID_TILE)
                    {
                        applySetupAmbushDamage(simCtx, indirectProtectedByScreen, useSitePrecomp,
                                               useSitePrecomp ? &te : nullptr, bestSq,
                                               fireTurn, simTurn, simHp, simScreenBodies, targetGain);
                    }
                    else if (remaining > 0.0 && tmpl.canMoveAndFire && moveTurns > 1 && !enemy.canMoveAndFire && enemy.maxRange >= 2)
                    {
                        if (te.eStrike > 0.0 && simEnemyHp > 0.0)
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
                                    (te.eStrike * (simEnemyHp / UNIFIED_PROD_FULL_HP) * modelUnitDefenseFactor(tmpl, 0, simHp)) /
                                        UNIFIED_PROD_HP_PERCENT_PER_STEP);
                                simHp = std::max(0.0, simHp - dealtToUs);
                                targetGain -= ((static_cast<double>(unitCost) * dealtToUs) / UNIFIED_PROD_FULL_HP) *
                                    arrivalBookFrac;
                            }
                        }
                    }
                    else if (remaining > 0.0 && tmpl.canMoveAndFire && moveTurns > 1 && enemy.directAttackSlots > 1 &&
                             enemy.canMoveAndFire &&
                             enemyAttackTurnsToTile(static_cast<std::size_t>(ei), approachFrom) < moveTurns)
                    {
                        applyFastApproachAmbush(
                            simCtx, enemy, te.eStrike, te.counterDmg, specAir,
                            marginalThreatStreamAt(threatFromTurn, uncovered, prevStream, simTurn, false),
                            startEnemyHp, threatHpNorm, simTurn, arrivalBookFrac,
                            simHp, simEnemyHp, creditedDenialFrac, targetGain, targetDenialGain);
                    }
                    bool coverCounterApplied = false;
                    // Track lowest enemy HP reached so between-turn property repair cannot create phantom farming value.
                    double minEnemyHpReached = simEnemyHp;
                    double remainingCapHp = simEnemyHp;
                    while (simTurn < horizon && simHp > 0.0 && simEnemyHp > 0.0 && simAmmo > 0)
                    {
                        if ((te.openFieldMobile || te.fasterFleeingEnemy) && simTurn > fireTurn)
                            break;
                        const double scaledDmg =
                            baseDmg * (simHp / UNIFIED_PROD_FULL_HP) * modelDefenderFactor(enemy, simEnemyHp);
                        const double dealtHp = std::min(simEnemyHp, scaledDmg / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        if (dealtHp <= 0.0)
                            break;
                        const double afterEnemyHp = std::max(0.0, simEnemyHp - dealtHp);
                        const double netProgressHp = std::max(0.0, minEnemyHpReached - afterEnemyHp);
                        minEnemyHpReached = std::min(minEnemyHpReached, afterEnemyHp);
                        const double creditedCapHp = std::min(remainingCapHp, dealtHp);
                        remainingCapHp = std::max(0.0, remainingCapHp - creditedCapHp);
                        // Unbuilt speculative air when zero live air is committed yields deterrence only, never phantom dE book kills.
                        const double enemyCapLoss = specAir
                            ? 0.0
                            : (static_cast<double>(enemy.replacementCost) * creditedCapHp) / UNIFIED_PROD_FULL_HP;
                        double trialDenialFrac = creditedDenialFrac;
                        const double denialFrac = incrementalDenialFrac(
                            enemy, m_input.capturePointsToCapture, horizon, simTurn,
                            startEnemyHp, threatHpNorm, netProgressHp, afterEnemyHp, trialDenialFrac);
                        const double denialSaved =
                            marginalThreatStreamAt(threatFromTurn, uncovered, prevStream, simTurn, false) * denialFrac;
                        double ourCounterLoss = 0.0;
                        double retHp = 0.0;
                        const bool needsFollowupEnemyTurn = afterEnemyHp > 0.0 && (!te.openFieldMobile || simTurn == fireTurn);
                        const bool enemyBlockedNow =
                            enemyBlockedByScreenWall(static_cast<std::size_t>(ei), simScreenBodies, hasDirectParity, domainFrontSlots);
                        const bool screenIntactNow = indirectProtectedByScreen && enemyBlockedNow &&
                            (hasDirectParity || simScreenBodies - simulAttackers >= reqScreenBodies);
                        if (indirectProtectedByScreen && !hasDirectParity && needsFollowupEnemyTurn &&
                            !te.openFieldMobile && screenIntactNow && simulAttackers > 0)
                        {
                            ourCounterLoss += static_cast<double>(simulAttackers) * static_cast<double>(minScreenUnitCost);
                            simScreenBodies -= simulAttackers;
                        }
                        const std::int32_t attackDist = bestSq != INVALID_TILE
                            ? std::max<std::int32_t>(tmpl.minRange, manhattanDistance(bestSq, enemy.tile))
                            : tmpl.minRange;
                        if (canDefenderCounter(attackDist, enemy.minRange, enemy.maxRange, enemy.canCounterOnRangeAttacks) &&
                            afterEnemyHp > 0.0 && retDmg > 0.0)
                        {
                            const double ourDefF = modelUnitDefenseFactor(tmpl, 0, simHp);
                            const double scaledRet = retDmg * (afterEnemyHp / UNIFIED_PROD_FULL_HP) * ourDefF;
                            retHp = std::min(simHp, scaledRet / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                            ourCounterLoss += (static_cast<double>(unitCost) * retHp) / UNIFIED_PROD_FULL_HP;
                        }
                        else if (indirectCanBeRetaliated && afterEnemyHp > 0.0 && !screenIntactNow && te.eStrike > 0.0)
                        {
                            const double ourDefF = modelUnitDefenseFactor(tmpl, 0, simHp);
                            const double scaledStrike = te.eStrike * (afterEnemyHp / UNIFIED_PROD_FULL_HP) * ourDefF;
                            retHp = std::min(simHp, scaledStrike / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                            ourCounterLoss += (static_cast<double>(unitCost) * retHp) / UNIFIED_PROD_FULL_HP;
                        }
                        const double bookFrac = shotTimeFracAt(horizon, simTurn);
                        const double stepNet = (enemyCapLoss - ourCounterLoss) * bookFrac + denialSaved;
                        if (stepNet <= 0.0 && (setupTurn == 0 || simTurn > fireTurn))
                            break;
                        creditedDenialFrac = trialDenialFrac;
                        targetGain += stepNet;
                        targetDenialGain += denialSaved;
                        simEnemyHp = afterEnemyHp;
                        simHp = std::max(0.0, simHp - retHp);
                        if (simEnemyHp > 0.0)
                        {
                            const double repSteps = ProdInternal::enemyRepairSteps(enemy);
                            if (repSteps > 0.0)
                                simEnemyHp = std::min(UNIFIED_PROD_FULL_HP, simEnemyHp + repSteps);
                        }
                        if (firstTarget && !coverCounterApplied && retDmg <= 0.0 && simEnemyHp > 0.0)
                        {
                            coverCounterApplied = true;
                            applyCoveringHardCounterAt(simCtx, simHp, bestSq, ei, indirectProtectedByScreen, false, simTurn);
                        }
                        if (tmpl.canMoveAndFire && simHp > 0.0 && simEnemyHp > 0.0 &&
                            !(te.openFieldMobile || te.fasterFleeingEnemy) &&
                            enemy.canMoveAndFire && te.eStrike > 0.0 && simTurn + 1 < horizon)
                        {
                            applyEnemyOwnTurnReply(
                                simCtx, enemy, te.eStrike, te.counterDmg, specAir,
                                marginalThreatStreamAt(threatFromTurn, uncovered, prevStream, simTurn, false),
                                startEnemyHp, threatHpNorm, simTurn, bookFrac,
                                simHp, simEnemyHp, minEnemyHpReached, remainingCapHp, creditedDenialFrac,
                                targetGain, targetDenialGain);
                        }
                        ++simTurn;
                        --simAmmo;
                    }
                    if (relief.netGain > 0.0)
                    {
                        if (targetGain <= 0.0)
                        {
                            simHp = relief.afterHp;
                            simTurn = std::max(simTurn, relief.endTurn);
                        }
                        targetGain += relief.netGain;
                        targetDenialGain += relief.denialGain;
                    }
                    if (firstTarget && !coverCounterApplied && targetGain > 0.0)
                    {
                        coverCounterApplied = true;
                        applyCoveringHardCounterAt(simCtx, simHp, bestSq, ei, indirectProtectedByScreen, false, fireTurn);
                    }
                    if (targetGain <= 0.0)
                        continue;
                    const std::int32_t turnsUsed = std::max<std::int32_t>(1, simTurn - curTurn);
                    const double rate = firstTarget
                        ? target1RiskAdjustedRate(
                              simCtx, ei, bestSq, fireTurn, targetGain, turnsUsed, indirectProtectedByScreen, false)
                        : (targetGain / static_cast<double>(turnsUsed));
                    if (rate > pick.bestRate || (rate == pick.bestRate && targetGain > pick.bestGain))
                    {
                        pick.bestRate = rate;
                        pick.bestGain = targetGain;
                        pick.bestDenialGain = targetDenialGain;
                        pick.bestRelief = std::move(relief.relief);
                        pick.bestAfterHp = simHp;
                        pick.bestAfterScreenBodies = simScreenBodies;
                        pick.bestClaimedFrac = enemy.hp > 0.0
                            ? std::max(0.0, std::min(remaining, (startEnemyHp - minEnemyHpReached) / enemy.hp))
                            : 0.0;
                        pick.bestEndTurn = simTurn;
                        pick.bestFireTurn = fireTurn;
                        pick.bestAmmoSpent = startSlotAmmo - simAmmo;
                        pick.bestEngageSq = bestSq;
                        pick.bestOpenFieldMobile = te.openFieldMobile;
                        pick.bestFromBoard = false;
                        pick.bestEi = ei;
                    }
                }
                if (canUseCombatBoard && (firstTarget || usedBoarding))
                {
                    if (effCombatBoardMask.test(0) &&
                        stKey < snap.waitingTransportCombatBySiteTmpl.size())
                    {
                        for (const auto & bleg : snap.waitingTransportCombatBySiteTmpl[stKey])
                        {
                            evaluateBoardLegCandidate(simCtx, bleg, false, firstTarget, curTurn, curTile,
                                                      curHp, remScreenBodies, curTarget2Moves, pick);
                        }
                    }
                    const bool hasBoughtActive = ((effCombatBoardMask.lo >> 1) != 0ULL) || !effCombatBoardMask.hi.empty();
                    if (hasBoughtActive && stKey < snap.boughtTransportCombatBySiteTmpl.size())
                    {
                        for (const auto & bleg : snap.boughtTransportCombatBySiteTmpl[stKey])
                        {
                            if (bleg.sourceSiteIdx >= 0 &&
                                effCombatBoardMask.test(static_cast<std::size_t>(bleg.sourceSiteIdx) + 1))
                            {
                                evaluateBoardLegCandidate(simCtx, bleg, true, firstTarget, curTurn, curTile,
                                                          curHp, remScreenBodies, curTarget2Moves, pick);
                            }
                        }
                    }
                }
            }
            const double minTargetGain = !firstTarget ? pendingT1FocusPenalty : 0.0;
            if (pick.bestEi < 0 || pick.bestGain <= minTargetGain)
                break;
            if (firstTarget)
            {
                firstFireTurn = pick.bestFireTurn;
                firstEngageSq = pick.bestEngageSq != INVALID_TILE ? pick.bestEngageSq
                                                                   : m_input.enemies[static_cast<std::size_t>(pick.bestEi)].tile;
                firstTargetEi = pick.bestEi;
                const auto & fEnemy = m_input.enemies[static_cast<std::size_t>(pick.bestEi)];
                const double fCov = static_cast<std::size_t>(pick.bestEi) < coverage.size()
                    ? coverage[static_cast<std::size_t>(pick.bestEi)] : 0.0;
                const double fRem = enemyRemainingShare(fEnemy, fCov);
                firstTargetKilled = fRem > 0.0 && pick.bestClaimedFrac >= fRem &&
                    pick.bestEndTurn == pick.bestFireTurn + 1;
                usedBoarding = pick.bestFromBoard;
                usedBoughtBoarding = pick.bestFromBoughtBoard;
                usedBoardScreened = pick.bestBoardScreened;
                if (usedBoarding && !boardFactoryCountersBuilt && firstEngageSq != INVALID_TILE)
                {
                    boardFactoryCountersBuilt = true;
                    populateBoardFactoryCounters(simCtx, firstEngageSq, firstFireTurn, boardFactoryCounters);
                }
            }
            firstTarget = false;
            ++targetsEngaged;
            engaged[static_cast<std::size_t>(pick.bestEi)] = 1;
            if (pick.bestClaimedFrac > 0.0 || pick.bestDenialGain > 0.0)
                claimedCoverage.push_back({static_cast<std::size_t>(pick.bestEi), pick.bestClaimedFrac, pick.bestFireTurn});
            for (const auto & claim : pick.bestRelief.span())
                claimedCoverage.push_back(claim);
            totalOffense += pick.bestGain;
            if (targetsEngaged >= 2 && pendingT1FocusPenalty > 0.0)
            {
                totalOffense = std::max(0.0, totalOffense - pendingT1FocusPenalty);
                pendingT1FocusPenalty = 0.0;
            }
            totalDenialOffense += std::min(pick.bestGain, std::max(0.0, pick.bestDenialGain));
            const std::int32_t prevTurn = curTurn;
            const TilePoint prevTile = curTile;
            curTurn = pick.bestEndTurn;
            curHp = pick.bestAfterHp;
            remScreenBodies = pick.bestAfterScreenBodies;
            const std::uint8_t usedSlot = slotForEnemy(tmpl, hasSplitAmmo, pick.bestEi);
            if (usedSlot == 1)
                remAmmo1 = std::max<std::int32_t>(0, remAmmo1 - pick.bestAmmoSpent);
            else if (usedSlot == 2)
                remAmmo2 = std::max<std::int32_t>(0, remAmmo2 - pick.bestAmmoSpent);
            else
                remAmmo = std::max<std::int32_t>(0, remAmmo - pick.bestAmmoSpent);
            curTile = pick.bestEngageSq != INVALID_TILE ? pick.bestEngageSq
                                                         : m_input.enemies[static_cast<std::size_t>(pick.bestEi)].tile;
            // Conserve fuel endurance and RTB refuel downtime for fuel-burning air/naval/stealth templates.
            if (trackFuel && curHp > 0.0 && curTile != INVALID_TILE)
            {
                std::int32_t legFuel = 0;
                if (prevTile != INVALID_TILE && prevTile != curTile)
                {
                    if (const auto * legFwd = getTileForward(tmpl.gridId, prevTile))
                    {
                        const std::size_t dCell =
                            static_cast<std::size_t>(curTile.y) * static_cast<std::size_t>(m_input.width) +
                            static_cast<std::size_t>(curTile.x);
                        if (dCell < legFwd->size() && (*legFwd)[dCell] < std::numeric_limits<std::int32_t>::max())
                            legFuel = (*legFwd)[dCell];
                    }
                }
                const std::int32_t turnsSpent = std::max<std::int32_t>(1, curTurn - prevTurn);
                curFuel -= legFuel + static_cast<std::int64_t>(turnsSpent) * activeDailyBurn;
                if (curFuel < 0)
                {
                    const double crashLoss = (static_cast<double>(unitCost) * curHp) / UNIFIED_PROD_FULL_HP;
                    totalOffense = std::max(0.0, totalOffense - crashLoss * shotTimeFracAt(horizon, curTurn));
                    curHp = 0.0;
                }
                else
                {
                    const auto [padTile, rtbFuel, rtbTurns] = findNearestRefuelFrom(simCtx, curTile);
                    if (padTile != INVALID_TILE && rtbTurns < UNIFIED_PROD_UNREACHABLE_TURNS)
                    {
                        const auto rtbNeed = rtbFuel + static_cast<std::int64_t>(std::max(0, rtbTurns - 1)) * visibleDailyBurn;
                        if (curFuel < rtbNeed)
                        {
                            curTurn += std::max<std::int32_t>(1, rtbTurns) + 1;
                            curTile = padTile;
                            curFuel = tmpl.maxFuel;
                        }
                    }
                }
            }
            // Between targets, unengaged live enemy counters and affordable enemy factory counters strip curHp on their enemy turn.
            if (curHp > 0.0 && curTurn < horizon)
            {
                applyBetweenTargetEnemyReply(
                    simCtx, usedBoarding, usedBoardScreened, targetsEngaged, remScreenBodies,
                    curTile, curTurn, boardFactoryCounters, curHp, totalOffense,
                    pendingT1FocusPenalty, factoryCounterApplied);
            }
            if (pick.bestOpenFieldMobile && !tmpl.canMoveAndFire &&
                !(usedBoarding ? usedBoardScreened : indirectProtectedByScreen))
            {
                break;
            }
        }

        // Screened or terrain-protected indirects deny contested unowned/enemy properties and protect threatened own sites (turn-conserved).
        double combatOffense = totalOffense;
        double zoneDenialOffense = 0.0;
        if (!isResidualOrigin && isIndirect && (!m_input.properties.empty() || !m_input.ownStrategicLoss.empty()))
        {
            if (stKey < snap.indirectZoneTargets.size())
            {
                double bestPostCombatZone = 0.0;
                std::int32_t bestPostCombatTurn = UNIFIED_PROD_UNREACHABLE_TURNS;
                double bestFullZone = 0.0;
                std::int32_t bestFullZoneTurn = UNIFIED_PROD_UNREACHABLE_TURNS;
                const double postCombatHpFrac = curHp > 0.0 ? (curHp / UNIFIED_PROD_FULL_HP) : 0.0;
                for (const auto & zt : snap.indirectZoneTargets[stKey])
                {
                    const auto zoneTurn = zoneArrivalTurn(zt);
                    if (zoneTurn >= horizon)
                        continue;
                    if (zt.propIdx >= 0 && static_cast<std::size_t>(zt.propIdx) < state.claimedTurns.size() &&
                        zoneTurn > state.claimedTurns[static_cast<std::size_t>(zt.propIdx)])
                    {
                        continue;
                    }
                    const double fullRemFrac = static_cast<double>(horizon - zoneTurn) / static_cast<double>(horizon);
                    const double fullDenial =
                        (zt.fullHorizonStake * fullRemFrac) / static_cast<double>(1 + domainIndirectCount);
                    if (fullDenial > bestFullZone)
                    {
                        bestFullZone = fullDenial;
                        bestFullZoneTurn = zoneTurn;
                    }
                    bool occupiedByEngaged = false;
                    for (const std::size_t occEi : zt.occupyingEnemies)
                    {
                        if (occEi < engaged.size() && engaged[occEi] != 0)
                        {
                            occupiedByEngaged = true;
                            break;
                        }
                    }
                    if (occupiedByEngaged || postCombatHpFrac <= 0.0)
                        continue;
                    const std::int32_t effZoneTurn = combatOffense > 0.0 ? std::max(zoneTurn, curTurn) : zoneTurn;
                    if (effZoneTurn >= horizon)
                        continue;
                    if (zt.propIdx >= 0 && static_cast<std::size_t>(zt.propIdx) < state.claimedTurns.size() &&
                        effZoneTurn > state.claimedTurns[static_cast<std::size_t>(zt.propIdx)])
                    {
                        continue;
                    }
                    const double remFrac = static_cast<double>(horizon - effZoneTurn) / static_cast<double>(horizon);
                    const double postDenial =
                        (zt.fullHorizonStake * remFrac * postCombatHpFrac) /
                        static_cast<double>(1 + domainIndirectCount);
                    if (postDenial > bestPostCombatZone)
                    {
                        bestPostCombatZone = postDenial;
                        bestPostCombatTurn = effZoneTurn;
                    }
                }
                if (bestFullZone > combatOffense + bestPostCombatZone)
                {
                    combatOffense = 0.0;
                    totalDenialOffense = 0.0;
                    zoneDenialOffense = bestFullZone;
                    totalOffense = bestFullZone;
                    firstFireTurn = bestFullZoneTurn;
                    firstTargetEi = -1;
                    claimedCoverage.clear();
                }
                else if (bestPostCombatZone > 0.0)
                {
                    zoneDenialOffense = bestPostCombatZone;
                    totalOffense = combatOffense + bestPostCombatZone;
                    firstFireTurn = std::min(firstFireTurn, bestPostCombatTurn);
                }
            }
        }

        if (!isResidualOrigin && firstFireTurn >= UNIFIED_PROD_UNREACHABLE_TURNS &&
            fallbackMoveTurns < UNIFIED_PROD_UNREACHABLE_TURNS)
        {
            firstFireTurn = spawnTurn + 1 + fallbackMoveTurns + (tmpl.canMoveAndFire ? 0 : 1);
        }
        if (totalOffense <= 0.0)
        {
            outResult.gain = 0;
            outResult.firstFireTurn = firstFireTurn;
            outResult.usedCombatTransport = false;
            outResult.usedBoughtCombatTransport = false;
            if (needClaimed)
                outResult.claimedCoverage.clear();
            m_fast->insertCombatCache(combatKeyHash, combatView, 0, firstFireTurn, {}, false, false);
            return true;
        }

        // Counter-exposure against reachable in-horizon enemies and connected enemy production sites.
        const double maxCounterRisk = computeTarget1MaxCounterRisk(
            simCtx, firstTargetEi, firstEngageSq, firstFireTurn, firstTargetKilled,
            usedBoarding, usedBoardScreened, siteHasOvermatch, effFrontBoughtCap,
            boardFactoryCounters, combatOffense, totalDenialOffense);

        // Book-trade surpluses and Target-1 counter risks already carry consistent (H - (t - 1))/H arrival scaling via shotTimeFracAt.
        const double clampedDenial = std::clamp(totalDenialOffense, 0.0, std::max(0.0, combatOffense));
        const double bookOffense = std::max(0.0, combatOffense - clampedDenial);
        const double scaledCounterRisk = maxCounterRisk * shotTimeFracAt(horizon, firstFireTurn);
        const double netBook = std::max(0.0, bookOffense - scaledCounterRisk);
        const double remCounterRisk = std::max(0.0, scaledCounterRisk - bookOffense);
        const double netDenial = std::max(0.0, clampedDenial - remCounterRisk);
        const double netCombat = netBook + netDenial;
        const double netZone = std::max(0.0, zoneDenialOffense - std::max(0.0, scaledCounterRisk - combatOffense));
        const double net = netCombat + netZone;
        const MilliFunds finalNet = static_cast<MilliFunds>(std::llround(net));
        m_fast->insertCombatCache(
            combatKeyHash, combatView, finalNet, firstFireTurn, claimedCoverage.span(),
            usedBoarding, usedBoughtBoarding);
        outResult.gain = finalNet;
        outResult.firstFireTurn = firstFireTurn;
        outResult.usedCombatTransport = usedBoarding;
        outResult.usedBoughtCombatTransport = usedBoughtBoarding;
        if (needClaimed)
            outResult.claimedCoverage = std::move(claimedCoverage);
        return true;
    }

    UnifiedProductionModel::CombatEvalResult UnifiedProductionModel::evaluateCombatGain(
        int siteIdx, int tmplIdx, std::int32_t spawnTurn, const ProductionSearchState & state) const
    {
        CombatEvalResult res;
        if (evaluateCombatGainCached(siteIdx, tmplIdx, spawnTurn, state, res))
            return res;
        return {0, UNIFIED_PROD_UNREACHABLE_TURNS, false, false, {}};
    }

    void UnifiedProductionModel::applyClaimedCoverage(int tmplIdx, std::span<const ClaimedEnemyCoverage> claimed,
                          std::vector<double> & coverage,
                          std::vector<std::int32_t> & threatStopTurns,
                          std::vector<CoveredReliefBand> & coveredRelief, double reliefShare) const
    {
        (void)tmplIdx;
        std::vector<ClaimedEnemyCoverage> edits;
        std::vector<std::size_t> touched;
        for (const auto & claim : claimed)
        {
            const auto ei = claim.enemyIdx;
            if (ei >= coverage.size() || ei >= m_input.enemies.size() || claim.frac < 0.0)
                continue;
            const auto & enemy = m_input.enemies[ei];
            if (enemy.replacementCost <= 0 || enemy.hp <= 0.0)
                continue;
            if (claim.acceleratesCoveredRelief())
            {
                auto edit = claim;
                edit.reliefEnd = std::lerp(edit.reliefBegin, edit.reliefEnd, reliefShare);
                if (edit.acceleratesCoveredRelief())
                {
                    edits.push_back(edit);
                    touched.push_back(ei);
                }
                continue;
            }
            const auto before = coverage[ei];
            const auto after = std::min(1.0, before + claim.frac);
            if (before < after)
            {
                const auto first = std::ranges::lower_bound(coveredRelief, ei, {}, &CoveredReliefBand::enemyIdx);
                auto last = std::ranges::upper_bound(coveredRelief, ei, {}, &CoveredReliefBand::enemyIdx);
                if (first == last && before > 0.0)
                {
                    const auto stop = ei < threatStopTurns.size() ? threatStopTurns[ei] : m_input.horizonTurns;
                    last = std::next(coveredRelief.insert(last, {ei, 0.0, before, stop}));
                }
                // Most new damage extends the existing last date or creates
                // one bucket for a previously untouched opponent.
                if (last != coveredRelief.begin() && std::prev(last)->enemyIdx == ei &&
                    std::prev(last)->stopTurn == claim.stopTurn)
                {
                    std::prev(last)->end = after;
                }
                else
                {
                    const bool needsReorder = last != coveredRelief.begin() && std::prev(last)->enemyIdx == ei &&
                        std::prev(last)->stopTurn < claim.stopTurn;
                    coveredRelief.insert(last, {ei, before, after, claim.stopTurn});
                    if (needsReorder)
                        touched.push_back(ei);
                }
                coverage[ei] = after;
            }
            if (ei < threatStopTurns.size() && claim.stopTurn > 0 && claim.stopTurn < threatStopTurns[ei])
                threatStopTurns[ei] = claim.stopTurn;
        }
        if (touched.empty())
            return;
        std::ranges::sort(touched);
        touched.erase(std::unique(touched.begin(), touched.end()), touched.end());
        std::ranges::sort(edits, [](const auto & a, const auto & b) {
            return std::tie(a.enemyIdx, a.reliefBegin) < std::tie(b.enemyIdx, b.reliefBegin);
        });
        auto edit = edits.begin();
        for (const auto ei : touched)
        {
            auto first = std::ranges::lower_bound(coveredRelief, ei, {}, &CoveredReliefBand::enemyIdx);
            auto last = std::ranges::upper_bound(coveredRelief, ei, {}, &CoveredReliefBand::enemyIdx);
            if (first == last && coverage[ei] > 0.0)
            {
                const auto stop = ei < threatStopTurns.size() ? threatStopTurns[ei] : m_input.horizonTurns;
                first = coveredRelief.insert(first, {ei, 0.0, coverage[ei], stop});
                last = std::next(first);
            }
            std::vector<CoveredReliefBand> updated;
            updated.reserve(static_cast<std::size_t>(last - first));
            const auto add = [&](double begin, double end, std::int32_t stop) {
                if (begin < end)
                    updated.push_back({ei, begin, end, stop});
            };
            for (auto it = first; it != last; ++it)
            {
                auto cursor = it->begin;
                while (edit != edits.end() && edit->enemyIdx == ei && edit->reliefEnd <= cursor)
                    ++edit;
                while (edit != edits.end() && edit->enemyIdx == ei && edit->reliefBegin < it->end)
                {
                    const auto lo = std::max(cursor, edit->reliefBegin);
                    const auto hi = std::min(it->end, edit->reliefEnd);
                    add(cursor, lo, it->stopTurn);
                    add(lo, hi, std::min(it->stopTurn, edit->stopTurn));
                    cursor = hi;
                    if (edit->reliefEnd <= cursor)
                        ++edit;
                    if (cursor >= it->end)
                        break;
                }
                add(cursor, it->end, it->stopTurn);
            }
            canonicalizeCoveredReliefDates(updated, coverage[ei]);
            coveredRelief.insert(coveredRelief.erase(first, last), updated.begin(), updated.end());
        }
    }

} // namespace Coordinator
