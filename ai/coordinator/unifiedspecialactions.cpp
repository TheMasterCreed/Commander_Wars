#include "ai/coordinator/unifiedspecialactions.h"

#include "ai/coordinator/unifiedproduction.h"

#include <algorithm>
#include <cmath>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Coordinator
{
    namespace
    {
        constexpr std::int64_t MAX_DENSE_SILO_CELLS = 262144;

        struct SiloCenterAccum
        {
            MilliFunds enemyLoss{0};
            MilliFunds friendlyLoss{0};
            bool hitsUnmovedFriendly{false};
            bool killsOrCripplesEnemy{false};
            bool hasCandidateEnemy{false};
        };

        std::int64_t encodeTileKey(int mapWidth, TilePoint t) noexcept
        {
            return static_cast<std::int64_t>(t.y) * static_cast<std::int64_t>(mapWidth) +
                   static_cast<std::int64_t>(t.x);
        }

        template <typename KeyT>
        void recordSiloCellHit(
            SiloCenterAccum & acc, std::vector<KeyT> & touchedCandidates, KeyT key,
            MilliFunds delta, bool isEnemy, bool unmovedFriendlyHit, bool cripsOrKills)
        {
            if (isEnemy)
            {
                if (!acc.hasCandidateEnemy)
                {
                    acc.hasCandidateEnemy = true;
                    touchedCandidates.push_back(key);
                }
                acc.enemyLoss += delta;
                acc.killsOrCripplesEnemy |= cripsOrKills;
            }
            else
            {
                acc.friendlyLoss += delta;
                acc.hitsUnmovedFriendly |= unmovedFriendlyHit;
            }
        }

        void accumulateUnitBlast(const SpecialActionUnit & unit,
                                 int mapWidth,
                                 int mapHeight,
                                 std::int32_t damageSteps,
                                 std::int32_t blastRadius,
                                 bool specialDestruction,
                                 auto && visitCenter)
        {
            if (unit.hpSteps <= 0 || unit.tile.x < 0 || unit.tile.y < 0 ||
                unit.tile.x >= mapWidth || unit.tile.y >= mapHeight)
            {
                return;
            }
            const MilliFunds delta = specialDamageCapitalDelta(
                unit.replacementCost, unit.hpSteps, damageSteps, specialDestruction,
                unit.realHp, unit.loadedCargoCapital);
            if (delta <= 0)
            {
                return;
            }
            const std::int32_t minAfter = specialDestruction ? 0 : UNIFIED_NONLETHAL_MIN_HP_STEPS;
            const bool cripsOrKills =
                unit.isEnemy && std::max(minAfter, unit.hpSteps - damageSteps) <= UNIFIED_NONLETHAL_MIN_HP_STEPS;
            const bool unmovedFriendlyHit = !unit.isEnemy && !unit.hasMoved;
            const int yLo = std::max(0, unit.tile.y - blastRadius);
            const int yHi = std::min(mapHeight - 1, unit.tile.y + blastRadius);
            for (int cy = yLo; cy <= yHi; ++cy)
            {
                const int rem = blastRadius - std::abs(cy - unit.tile.y);
                const int xLo = std::max(0, unit.tile.x - rem);
                const int xHi = std::min(mapWidth - 1, unit.tile.x + rem);
                for (int cx = xLo; cx <= xHi; ++cx)
                {
                    visitCenter(cx, cy, delta, unit.isEnemy, unmovedFriendlyHit, cripsOrKills);
                }
            }
        }

        void considerSiloCenter(TilePoint center, const SiloCenterAccum & acc, SiloStrikeQuote & best)
        {
            if (!acc.hasCandidateEnemy || acc.enemyLoss <= 0)
            {
                return;
            }
            const MilliFunds net = acc.enemyLoss - acc.friendlyLoss;
            const bool better = net > best.netValue ||
                (net == best.netValue && net > 0 &&
                 std::tuple{-acc.friendlyLoss, acc.enemyLoss, -center.y, -center.x} >
                     std::tuple{-best.friendlyLoss, best.enemyLoss, -best.targetCenter.y, -best.targetCenter.x});
            if (better)
            {
                best.targetCenter = center;
                best.netValue = net;
                best.enemyLoss = acc.enemyLoss;
                best.friendlyLoss = acc.friendlyLoss;
                best.hitsUnmovedFriendly = acc.hitsUnmovedFriendly;
                best.killsOrCripplesEnemy = acc.killsOrCripplesEnemy;
            }
        }
    } // namespace

    MilliFunds specialDamageCapitalDelta(MilliFunds replacementCost,
                                         std::int32_t hpStepsBefore,
                                         std::int32_t damageSteps,
                                         bool specialDestruction,
                                         double realHpBefore,
                                         MilliFunds loadedCargoCapital)
    {
        if (replacementCost <= 0 || hpStepsBefore <= 0 || damageSteps <= 0)
        {
            return 0;
        }
        const double hpBefore = realHpBefore >= 0.0 ? realHpBefore : static_cast<double>(hpStepsBefore);
        if (hpBefore <= 0.0)
        {
            return 0;
        }
        double hpAfter = static_cast<double>(hpStepsBefore - damageSteps);
        if (!specialDestruction && hpAfter <= UNIFIED_NONLETHAL_MIN_REAL_HP)
        {
            hpAfter = UNIFIED_NONLETHAL_MIN_REAL_HP;
        }
        hpAfter = std::max(0.0, hpAfter);
        const double lostHp = std::max(0.0, hpBefore - hpAfter);
        MilliFunds loss = static_cast<MilliFunds>(std::llround(
            (static_cast<double>(replacementCost) * lostHp) / static_cast<double>(UNIT_HP_STEPS)));
        if (specialDestruction && hpAfter <= 0.0 && loadedCargoCapital > 0)
        {
            loss += loadedCargoCapital;
        }
        return loss;
    }

    SiloStrikeQuote evaluateBestSiloStrike(int mapWidth,
                                           int mapHeight,
                                           TilePoint actorOrigin,
                                           TilePoint siloTile,
                                           MilliFunds actorCost,
                                           std::int32_t actorHpSteps,
                                           std::span<const SpecialActionUnit> boardUnits,
                                           bool specialDestruction,
                                           std::int32_t damageSteps,
                                           std::int32_t blastRadius)
    {
        SiloStrikeQuote best;
        if (mapWidth <= 0 || mapHeight <= 0 || damageSteps <= 0 || blastRadius < 0)
        {
            return best;
        }
        double actorRealHp = UNIFIED_UNSPECIFIED_REAL_HP;
        MilliFunds actorCargoCapital = 0;
        for (const auto & unit : boardUnits)
        {
            if (unit.tile == actorOrigin && !unit.isEnemy)
            {
                actorRealHp = unit.realHp;
                actorCargoCapital = unit.loadedCargoCapital;
                break;
            }
        }
        // Replace launching unit at its origin with its post-move position on the silo pad.
        std::vector<SpecialActionUnit> adjustedUnits;
        adjustedUnits.reserve(boardUnits.size() + 1);
        for (const auto & unit : boardUnits)
        {
            if (unit.tile == actorOrigin)
            {
                continue;
            }
            adjustedUnits.push_back(unit);
        }
        if (siloTile.x >= 0 && siloTile.y >= 0 && siloTile.x < mapWidth && siloTile.y < mapHeight &&
            actorHpSteps > 0)
        {
            adjustedUnits.push_back(SpecialActionUnit{
                .tile = siloTile,
                .replacementCost = actorCost,
                .hpSteps = actorHpSteps,
                .isEnemy = false,
                .hasMoved = true,
                .needsSupplyRefill = false,
                .engineUnitId = NO_UNIT,
                .realHp = actorRealHp,
                .loadedCargoCapital = actorCargoCapital,
                .isExactOwner = true,
            });
        }

        const std::int64_t totalCells = static_cast<std::int64_t>(mapWidth) * static_cast<std::int64_t>(mapHeight);
        if (totalCells <= MAX_DENSE_SILO_CELLS)
        {
            std::vector<SiloCenterAccum> gridAccum(static_cast<std::size_t>(totalCells));
            std::vector<std::size_t> touchedCandidates;
            for (const auto & unit : adjustedUnits)
            {
                accumulateUnitBlast(
                    unit, mapWidth, mapHeight, damageSteps, blastRadius, specialDestruction,
                    [&](int cx, int cy, MilliFunds delta, bool isEnemy, bool unmovedFriendlyHit, bool cripsOrKills) {
                        const std::size_t idx =
                            static_cast<std::size_t>(cy) * static_cast<std::size_t>(mapWidth) +
                            static_cast<std::size_t>(cx);
                        recordSiloCellHit(
                            gridAccum[idx], touchedCandidates, idx, delta, isEnemy, unmovedFriendlyHit, cripsOrKills);
                    });
            }
            std::ranges::sort(touchedCandidates);
            for (const std::size_t idx : touchedCandidates)
            {
                const int cx = static_cast<int>(idx % static_cast<std::size_t>(mapWidth));
                const int cy = static_cast<int>(idx / static_cast<std::size_t>(mapWidth));
                considerSiloCenter(TilePoint{cx, cy}, gridAccum[idx], best);
            }
        }
        else
        {
            std::unordered_map<std::int64_t, SiloCenterAccum> sparseAccum;
            std::vector<std::int64_t> touchedCandidates;
            for (const auto & unit : adjustedUnits)
            {
                accumulateUnitBlast(
                    unit, mapWidth, mapHeight, damageSteps, blastRadius, specialDestruction,
                    [&](int cx, int cy, MilliFunds delta, bool isEnemy, bool unmovedFriendlyHit, bool cripsOrKills) {
                        const std::int64_t key = encodeTileKey(mapWidth, TilePoint{cx, cy});
                        recordSiloCellHit(
                            sparseAccum[key], touchedCandidates, key, delta, isEnemy, unmovedFriendlyHit, cripsOrKills);
                    });
            }
            std::ranges::sort(touchedCandidates);
            for (const std::int64_t key : touchedCandidates)
            {
                const int cx = static_cast<int>(key % static_cast<std::int64_t>(mapWidth));
                const int cy = static_cast<int>(key / static_cast<std::int64_t>(mapWidth));
                considerSiloCenter(TilePoint{cx, cy}, sparseAccum[key], best);
            }
        }
        return best;
    }

    AreaBuildingActionQuote evaluateAreaBuildingAction(std::span<const TilePoint> targetTiles,
                                                       std::span<const SpecialActionUnit> boardUnits,
                                                       std::int32_t damageSteps,
                                                       GameEnums::BuildingTarget targetMode,
                                                       bool specialDestruction)
    {
        AreaBuildingActionQuote quote;
        if (targetTiles.empty() || damageSteps == 0)
        {
            return quote;
        }
        std::vector<TilePoint> sortedTiles(targetTiles.begin(), targetTiles.end());
        std::ranges::sort(sortedTiles, [](TilePoint a, TilePoint b) {
            return std::tie(a.y, a.x) < std::tie(b.y, b.x);
        });
        sortedTiles.erase(std::unique(sortedTiles.begin(), sortedTiles.end()), sortedTiles.end());

        for (const auto & unit : boardUnits)
        {
            if (unit.hpSteps <= 0 || unit.tile == INVALID_TILE)
            {
                continue;
            }
            if (!std::binary_search(sortedTiles.begin(), sortedTiles.end(), unit.tile,
                                    [](TilePoint a, TilePoint b) { return std::tie(a.y, a.x) < std::tie(b.y, b.x); }))
            {
                continue;
            }
            if (damageSteps < 0)
            {
                if (unit.isEnemy || !unit.isExactOwner || targetMode == GameEnums::BuildingTarget_Enemy)
                {
                    continue;
                }
                // Native heal action sets HP to min(10, getHpRounded() + healAmount).
                const double hpBefore = unit.realHp >= 0.0 ? unit.realHp : static_cast<double>(unit.hpSteps);
                const double hpAfter = std::min(
                    static_cast<double>(UNIT_HP_STEPS),
                    static_cast<double>(unit.hpSteps) + static_cast<double>(-damageSteps));
                const double healHp = std::max(0.0, hpAfter - hpBefore);
                quote.netValue += static_cast<MilliFunds>(std::llround(
                    (static_cast<double>(unit.replacementCost) * healHp) / static_cast<double>(UNIT_HP_STEPS)));
                if (healHp <= 0.0 && unit.needsSupplyRefill)
                {
                    quote.refillsFullHpFriendly = true;
                }
                continue;
            }
            if (unit.isEnemy)
            {
                if (targetMode == GameEnums::BuildingTarget_Own)
                {
                    continue;
                }
                const MilliFunds loss = specialDamageCapitalDelta(
                    unit.replacementCost, unit.hpSteps, damageSteps, specialDestruction,
                    unit.realHp, unit.loadedCargoCapital);
                quote.enemyLoss += loss;
                quote.maxEnemyUnitCost = std::max(quote.maxEnemyUnitCost, unit.replacementCost);
                const std::int32_t minAfter = specialDestruction ? 0 : UNIFIED_NONLETHAL_MIN_HP_STEPS;
                if (std::max(minAfter, unit.hpSteps - damageSteps) <= UNIFIED_NONLETHAL_MIN_HP_STEPS)
                {
                    quote.killsOrCripplesEnemy = true;
                }
            }
            else if (targetMode == GameEnums::BuildingTarget_All || targetMode == GameEnums::BuildingTarget_Own)
            {
                quote.friendlyLoss += specialDamageCapitalDelta(
                    unit.replacementCost, unit.hpSteps, damageSteps, specialDestruction,
                    unit.realHp, unit.loadedCargoCapital);
            }
        }
        if (damageSteps > 0)
        {
            quote.netValue = quote.enemyLoss - quote.friendlyLoss;
        }
        return quote;
    }

    QString selectZeroCostDoorUnit(const UnifiedProductionModel & baseModel,
                                   TilePoint doorSpawnTile,
                                   const QStringList & legalUnitIds)
    {
        if (legalUnitIds.isEmpty())
        {
            return {};
        }
        if (legalUnitIds.size() == 1 || !baseModel.valid())
        {
            return legalUnitIds.front();
        }
        ProductionModelInput inp = baseModel.input();
        inp.sites.clear();

        UnifiedProductionSite doorSite;
        doorSite.tile = doorSpawnTile;
        doorSite.owner = OwnerSign::Ours;

        MilliFunds maxDoorCost = 0;
        for (int ti = 0; ti < static_cast<int>(inp.templates.size()); ++ti)
        {
            const auto & tmpl = inp.templates[static_cast<std::size_t>(ti)];
            if (legalUnitIds.contains(tmpl.unitId))
            {
                doorSite.buildableTemplateIndices.push_back(ti);
                maxDoorCost = std::max(maxDoorCost, tmpl.cost);
            }
        }
        if (doorSite.buildableTemplateIndices.empty())
        {
            return legalUnitIds.front();
        }
        inp.currentFunds = std::max<MilliFunds>(1, maxDoorCost);
        inp.nextTurnIncome = 0;
        inp.sites.push_back(std::move(doorSite));

        UnifiedProductionModel doorModel(std::move(inp));
        int bestTi = -1;
        MilliFunds bestScore = -1;
        MilliFunds bestCost = -1;
        for (const int ti : doorModel.input().sites.front().buildableTemplateIndices)
        {
            const MilliFunds val = doorModel.zeroCostSpawnHorizonValue(doorSpawnTile, ti);
            const MilliFunds cost = doorModel.input().templates[static_cast<std::size_t>(ti)].cost;
            if (val > bestScore || (val == bestScore && cost > bestCost))
            {
                bestScore = val;
                bestCost = cost;
                bestTi = ti;
            }
        }
        if (bestTi >= 0 && bestTi < static_cast<int>(doorModel.input().templates.size()))
        {
            return doorModel.input().templates[static_cast<std::size_t>(bestTi)].unitId;
        }
        return legalUnitIds.front();
    }
}
