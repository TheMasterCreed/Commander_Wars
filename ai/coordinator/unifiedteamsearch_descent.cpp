#include "ai/coordinator/unifiedteamsearch_internal.h"

namespace Coordinator
{
    namespace
    {
        int candidateMoveFuel(const MasterCandidate & cand)
        {
            return cand.source.movementFuelCost >= 0
                ? cand.source.movementFuelCost
                : std::max(0, cand.source.movementCost);
        }

        bool isNoOpSupportAllRation(
            const MasterAssignmentProblem & problem,
            const CombatTerrain & local,
            std::span<const int> bestTeam,
            const MasterActor & member,
            int slot,
            const MasterCandidate & c)
        {
            if (c.source.bundle.components.size() != 1)
            {
                return false;
            }
            const auto & comp = c.source.bundle.components.front();
            if (comp.kind != ComponentKind::Service ||
                comp.service.serviceKind != ServiceActionKind::SupportAll ||
                comp.service.supportAction != SupportActionCode::Ration ||
                comp.service.repairHealSteps != 0 ||
                comp.service.repairFundsCost != 0)
            {
                return false;
            }
            for (std::size_t ki = 0; ki < local.units.size(); ++ki)
            {
                if (static_cast<int>(ki) == member.knowledgeUnitIndex)
                {
                    continue;
                }
                const auto & u = local.units[ki];
                if (!u.present || u.enemy)
                {
                    continue;
                }
                TilePoint adjPos = u.tile;
                bool movedOrFired = false;
                bool loaded = false;
                for (const auto & pAct : problem.actors())
                {
                    if (pAct.knowledgeUnitIndex != static_cast<int>(ki))
                    {
                        continue;
                    }
                    const int pSlot = pAct.canonicalSlot;
                    if (pSlot != slot && pSlot >= 0 && static_cast<std::size_t>(pSlot) < bestTeam.size())
                    {
                        const int pOpt = bestTeam[static_cast<std::size_t>(pSlot)];
                        if (pOpt >= 0 && static_cast<std::size_t>(pOpt) < pAct.candidates.size())
                        {
                            const auto & pCand = pAct.candidates[static_cast<std::size_t>(pOpt)];
                            if (isTransportLoadBundle(pCand.source.bundle))
                            {
                                loaded = true;
                            }
                            else
                            {
                                adjPos = pCand.destination;
                                movedOrFired = candidateMoveFuel(pCand) > 0 || pCand.targetUnitId != NO_UNIT;
                            }
                        }
                    }
                    break;
                }
                if (loaded || adjPos == INVALID_TILE || manhattanDistance(adjPos, c.destination) != 1)
                {
                    continue;
                }
                if (movedOrFired)
                {
                    return false;
                }
                if (u.maxFuel > 0 && (u.fuel < u.maxFuel || u.dailyFuelCost.value_or(0) > 0))
                {
                    return false;
                }
                if ((u.maxAmmoByWeapon[0] > 0 && u.ammoByWeapon[0] >= 0 && u.ammoByWeapon[0] < u.maxAmmoByWeapon[0]) ||
                    (u.maxAmmoByWeapon[1] > 0 && u.ammoByWeapon[1] >= 0 && u.ammoByWeapon[1] < u.maxAmmoByWeapon[1]))
                {
                    return false;
                }
            }
            return true;
        }
    }

    void UnifiedSearchContext::pickBestRepairSiteOption(
        const MasterActor & member,
        int ki,
        const std::vector<int> & pool,
        std::span<const TilePoint> actorEnemies,
        const std::function<void(int)> & addOpt)
    {
        for (const TilePoint site : friendlyRepairSites)
        {
            if (local.canRepairOnTerrain && !local.canRepairOnTerrain(ki, site))
            {
                continue;
            }
            int bestSiteOpt = NO_CANDIDATE;
            auto bestSiteKey = std::tuple{std::numeric_limits<int>::max(), std::numeric_limits<int>::min(),
                                          std::numeric_limits<int>::max()};
            for (const int opt : pool)
            {
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                const int d = turnSteppedState(ki, c.destination, site, false);
                if (d >= UNIFIED_UNREACHABLE_COST)
                {
                    continue;
                }
                const int stars = actorDefenseStars(ki, c.destination);
                const int eDist = !actorEnemies.empty() ? evaluator.enemyPathDistance(ki, c.destination) : 0;
                const auto key = std::tuple{d, -stars, eDist};
                if (key < bestSiteKey)
                {
                    bestSiteKey = key;
                    bestSiteOpt = opt;
                }
            }
            if (bestSiteOpt != NO_CANDIDATE)
            {
                addOpt(bestSiteOpt);
            }
        }
    }

    void UnifiedSearchContext::appendRepairAndSupportOptions(
        const MasterActor & member,
        int ki,
        const std::vector<int> & safePositionals,
        const std::vector<int> & exposedPositionals,
        bool needsFuelReturn,
        bool isDamaged,
        const std::function<void(int)> & addOpt)
    {
        const auto & actorEnemies = evaluator.enemyPositionsFor(ki);
        if (!friendlyRepairSites.empty() && (isDamaged || needsFuelReturn))
        {
            if (!safePositionals.empty())
            {
                pickBestRepairSiteOption(member, ki, safePositionals, actorEnemies, addOpt);
            }
            if (needsFuelReturn && !exposedPositionals.empty())
            {
                pickBestRepairSiteOption(member, ki, exposedPositionals, actorEnemies, addOpt);
            }
        }
        if (needsFuelReturn && (!safePositionals.empty() || !exposedPositionals.empty()))
        {
            int bestSupOpt = NO_CANDIDATE;
            int bestSupDist = std::numeric_limits<int>::max();
            const std::vector<int> & supPool = !safePositionals.empty() ? safePositionals : exposedPositionals;
            for (std::size_t sKi = 0; sKi < local.units.size(); ++sKi)
            {
                if (static_cast<int>(sKi) == ki)
                {
                    continue;
                }
                const auto & sp = local.units[sKi];
                if (!sp.present || sp.enemy || !sp.supportsUnits || sp.tile == INVALID_TILE)
                {
                    continue;
                }
                for (const int opt : supPool)
                {
                    const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                    const int d = turnSteppedState(ki, c.destination, sp.tile, true);
                    if (d < UNIFIED_UNREACHABLE_COST && d < bestSupDist)
                    {
                        bestSupDist = d;
                        bestSupOpt = opt;
                    }
                }
            }
            if (bestSupOpt != NO_CANDIDATE)
            {
                addOpt(bestSupOpt);
            }
        }
        if (ki >= 0 && ki < static_cast<int>(local.units.size()) &&
            (local.units[static_cast<std::size_t>(ki)].supportsUnits ||
             local.units[static_cast<std::size_t>(ki)].autoRation) &&
            !safePositionals.empty())
        {
            int bestNeedOpt = NO_CANDIDATE;
            std::tuple<int, int, int, MilliFunds> bestNeedKey{
                std::numeric_limits<int>::max(), std::numeric_limits<int>::max(),
                std::numeric_limits<int>::max(), 0};
            int bestFollowOpt = NO_CANDIDATE;
            std::tuple<int, int, MilliFunds> bestFollowKey{
                std::numeric_limits<int>::max(), std::numeric_limits<int>::max(), 0};
            for (std::size_t aKi = 0; aKi < local.units.size(); ++aKi)
            {
                if (static_cast<int>(aKi) == ki)
                {
                    continue;
                }
                const auto & ap = local.units[aKi];
                if (!ap.present || ap.enemy || ap.carrying || ap.tile == INVALID_TILE)
                {
                    continue;
                }
                TilePoint aPos = ap.tile;
                if (aKi < slotByKi.size() && slotByKi[aKi] >= 0)
                {
                    const int aSlot = slotByKi[aKi];
                    const auto & aAct = problem.actors()[static_cast<std::size_t>(aSlot)];
                    const int aCh = out.bestTeam[static_cast<std::size_t>(aSlot)];
                    if (aCh >= 0 && aCh < static_cast<int>(aAct.candidates.size()))
                    {
                        const auto & aCand = aAct.candidates[static_cast<std::size_t>(aCh)];
                        if (isTransportLoadBundle(aCand.source.bundle))
                        {
                            continue;
                        }
                        aPos = aCand.destination;
                    }
                }
                const int concededRank = evaluator.isUnitConceded(static_cast<int>(aKi)) ? 1 : 0;
                const int aDaily = ap.dailyFuelCost.value_or(0);
                const int aMoveStep = std::max(1, std::max(ap.movement, ap.movementBeforeFuel));
                const bool lowFuel = ap.maxFuel > 0 &&
                    (aDaily > 0
                         ? static_cast<std::int64_t>(ap.fuel) * 2 <= ap.maxFuel
                         : (ap.fuel <= aMoveStep * 2 || computeNeedsFuelReturn(static_cast<int>(aKi))));
                const bool damaged = ap.realHp > 0.0 && ceilHpSteps(ap.realHp) < UNIT_HP_STEPS;
                if (lowFuel || damaged)
                {
                    for (const int opt : safePositionals)
                    {
                        const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                        const int d = turnSteppedState(ki, c.destination, aPos, true);
                        if (d >= UNIFIED_UNREACHABLE_COST)
                        {
                            continue;
                        }
                        const auto key = std::tuple{concededRank, lowFuel ? 0 : 1, d, -ap.replacementCost};
                        if (key < bestNeedKey)
                        {
                            bestNeedKey = key;
                            bestNeedOpt = opt;
                        }
                    }
                }
                else if (ap.hasNativeWeapon && (ap.maxFuel > 0 || !ap.maxAmmoByWeapon.empty()))
                {
                    for (const int opt : safePositionals)
                    {
                        const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                        const int d = turnSteppedState(ki, c.destination, aPos, true);
                        if (d >= UNIFIED_UNREACHABLE_COST)
                        {
                            continue;
                        }
                        const auto key = std::tuple{concededRank, d, -ap.replacementCost};
                        if (key < bestFollowKey)
                        {
                            bestFollowKey = key;
                            bestFollowOpt = opt;
                        }
                    }
                }
            }
            if (bestNeedOpt != NO_CANDIDATE)
            {
                addOpt(bestNeedOpt);
            }
            else if (bestFollowOpt != NO_CANDIDATE)
            {
                addOpt(bestFollowOpt);
            }
        }
    }

    void UnifiedSearchContext::appendSupportScreenAndThreatOptions(
        const MasterActor & member,
        int ki,
        const std::vector<int> & positionals,
        const std::vector<int> & safePositionals,
        const std::function<void(int)> & addOpt)
    {
        if (member.stockRow != NO_STOCK_ROW || bestEconEval.shots.empty() ||
            ki < 0 || ki >= static_cast<int>(local.units.size()))
        {
            return;
        }
        const int slot = member.canonicalSlot;
        const auto [uMinR, uMaxR] = evaluator.unitRangePublic(ki);
        const auto & actorEnemies = evaluator.enemyPositionsFor(ki);
        if (uMinR <= 1 && !safePositionals.empty())
        {
            const int uMove = std::max(0, local.units[static_cast<std::size_t>(ki)].movement);
            if (uMove <= 0)
            {
                return;
            }
            if (cachedThreatVersion != econEvalVersion)
            {
                cachedThreatEntries.clear();
                cachedThreatEntries.reserve(bestEconEval.shots.size() * 2U);
                for (const auto & s : bestEconEval.shots)
                {
                    const MilliFunds stake = std::max<MilliFunds>(0, s.targetCapital - s.counterCapital);
                    if (s.firingTile != INVALID_TILE)
                    {
                        cachedThreatEntries.push_back({stake, s.firingTile, -1});
                    }
                    if (s.target < bestEconEval.actors.size())
                    {
                        const auto & hitAct = bestEconEval.actors[s.target];
                        if (hitAct.actorSlot >= 0 &&
                            hitAct.actorSlot < static_cast<int>(problem.actors().size()))
                        {
                            const auto & hitMem = problem.actors()[static_cast<std::size_t>(hitAct.actorSlot)];
                            if (hitAct.candidateIndex >= 0 &&
                                hitAct.candidateIndex < static_cast<int>(hitMem.candidates.size()))
                            {
                                cachedThreatEntries.push_back(
                                    {stake,
                                     hitMem.candidates[static_cast<std::size_t>(hitAct.candidateIndex)].destination,
                                     hitAct.actorSlot});
                            }
                        }
                    }
                }
                std::stable_sort(cachedThreatEntries.begin(), cachedThreatEntries.end(),
                                 [](const CachedThreatEntry & a, const CachedThreatEntry & b) {
                                     return a.stake > b.stake;
                                 });
                cachedThreatVersion = econEvalVersion;
            }
            std::vector<TilePoint> uniqueThreats;
            uniqueThreats.reserve(cachedThreatEntries.size());
            for (const auto & entry : cachedThreatEntries)
            {
                if (entry.ownerSlot == slot)
                {
                    continue;
                }
                if (!tileInVec(uniqueThreats, entry.tile))
                {
                    uniqueThreats.push_back(entry.tile);
                }
            }
            for (const TilePoint t : uniqueThreats)
            {
                int bestCloseOpt = NO_CANDIDATE;
                auto bestCloseKey = std::tuple{std::numeric_limits<int>::min(),
                                               std::numeric_limits<int>::min(),
                                               std::numeric_limits<int>::min()};
                int bestDefOpt = NO_CANDIDATE;
                auto bestDefKey = std::tuple{std::numeric_limits<int>::min(),
                                             std::numeric_limits<int>::min(),
                                             std::numeric_limits<int>::min()};
                for (const int opt : safePositionals)
                {
                    const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                    const int tDist = turnSteppedRingState(ki, c.destination, t, uMinR, uMaxR);
                    if (tDist > uMove)
                    {
                        continue;
                    }
                    const int stars = local.defense ? local.defense(ki, c.destination).stars : 0;
                    const int eDist = !actorEnemies.empty() ? evaluator.enemyPathDistance(ki, c.destination) : 0;
                    const auto closeKey = std::tuple{-tDist, stars, -eDist};
                    if (closeKey > bestCloseKey)
                    {
                        bestCloseKey = closeKey;
                        bestCloseOpt = opt;
                    }
                    const auto defKey = std::tuple{stars, -tDist, -eDist};
                    if (defKey > bestDefKey)
                    {
                        bestDefKey = defKey;
                        bestDefOpt = opt;
                    }
                }
                if (bestCloseOpt != NO_CANDIDATE)
                {
                    addOpt(bestCloseOpt);
                }
                if (bestDefOpt != NO_CANDIDATE)
                {
                    addOpt(bestDefOpt);
                }
            }
        }
        else if (uMinR > 1 && !positionals.empty())
        {
            if (cachedFiringTilesVersion != econEvalVersion)
            {
                std::vector<std::pair<MilliFunds, TilePoint>> firingTiles;
                firingTiles.reserve(bestEconEval.shots.size());
                for (const auto & s : bestEconEval.shots)
                {
                    if (s.firingTile == INVALID_TILE)
                    {
                        continue;
                    }
                    const MilliFunds stake = std::max<MilliFunds>(0, s.targetCapital - s.counterCapital);
                    firingTiles.emplace_back(stake, s.firingTile);
                }
                std::stable_sort(firingTiles.begin(), firingTiles.end(),
                                 [](const auto & a, const auto & b) { return a.first > b.first; });
                cachedUniqueFiringTiles.clear();
                for (const auto & [_, ft] : firingTiles)
                {
                    if (!tileInVec(cachedUniqueFiringTiles, ft))
                    {
                        cachedUniqueFiringTiles.push_back(ft);
                    }
                }
                cachedFiringTilesVersion = econEvalVersion;
            }
            if (cachedUniqueFiringTiles.empty())
            {
                return;
            }
            // Precompute firing-tile coverage once per positional option instead of O(F^2 * P).
            std::vector<int> coveredCountByPos(positionals.size(), 0);
            std::vector<int> offFacByPos(positionals.size(), 0);
            std::vector<int> safeByPos(positionals.size(), 0);
            std::vector<int> starsByPos(positionals.size(), 0);
            std::vector<std::uint8_t> jammedByPos(positionals.size(), 0);
            for (std::size_t pi = 0; pi < positionals.size(); ++pi)
            {
                const auto & c = member.candidates[static_cast<std::size_t>(positionals[pi])];
                if (evaluator.isJammedInReachableBlindSpot(ki, c.destination, uMinR, out.bestTeam))
                {
                    jammedByPos[pi] = 1;
                    continue;
                }
                int covered = 0;
                for (const TilePoint uft : cachedUniqueFiringTiles)
                {
                    const int d = manhattanDistance(c.destination, uft);
                    if (d >= uMinR && d <= uMaxR)
                    {
                        ++covered;
                    }
                }
                coveredCountByPos[pi] = covered;
                offFacByPos[pi] = isFriendlyFactoryTile(c.destination) ? 0 : 1;
                safeByPos[pi] = isSafeCand(c) ? 1 : 0;
                starsByPos[pi] = local.defense ? local.defense(ki, c.destination).stars : 0;
            }
            std::vector<int> bestCovers;
            std::vector<int> bestSafeCovers;
            for (const TilePoint ft : cachedUniqueFiringTiles)
            {
                bestCovers.clear();
                bestSafeCovers.clear();
                auto bestCoverKey = std::tuple{std::numeric_limits<int>::min(), std::numeric_limits<int>::min(),
                                               std::numeric_limits<int>::min(), std::numeric_limits<int>::min()};
                auto bestSafeCoverKey = std::tuple{std::numeric_limits<int>::min(), std::numeric_limits<int>::min(),
                                                   std::numeric_limits<int>::min()};
                for (std::size_t pi = 0; pi < positionals.size(); ++pi)
                {
                    if (jammedByPos[pi] != 0)
                    {
                        continue;
                    }
                    const int opt = positionals[pi];
                    const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                    const int dist = manhattanDistance(c.destination, ft);
                    if (dist < uMinR || dist > uMaxR)
                    {
                        continue;
                    }
                    const auto key = std::tuple{
                        offFacByPos[pi], coveredCountByPos[pi], safeByPos[pi], starsByPos[pi]};
                    if (key > bestCoverKey)
                    {
                        bestCoverKey = key;
                        bestCovers.clear();
                    }
                    if (key == bestCoverKey)
                        bestCovers.push_back(opt);
                    if (safeByPos[pi] != 0)
                    {
                        const auto safeKey = std::tuple{
                            offFacByPos[pi], coveredCountByPos[pi], starsByPos[pi]};
                        if (safeKey > bestSafeCoverKey)
                        {
                            bestSafeCoverKey = safeKey;
                            bestSafeCovers.clear();
                        }
                        if (safeKey == bestSafeCoverKey)
                            bestSafeCovers.push_back(opt);
                    }
                }
                for (const int opt : bestCovers)
                    addOpt(opt);
                for (const int opt : bestSafeCovers)
                    addOpt(opt);
            }
        }
    }

    bool UnifiedSearchContext::isInF1FiringBand(
        TilePoint dest, std::span<const TilePoint> f1Enemies, int uMinR, int uMaxR) const
    {
        for (const TilePoint e : f1Enemies)
        {
            const int d = manhattanDistance(dest, e);
            if (d >= uMinR && d <= uMaxR)
            {
                return true;
            }
        }
        for (const TilePoint uf : unownedFactories)
        {
            const int d = manhattanDistance(dest, uf);
            if (d >= uMinR && d <= uMaxR)
            {
                return true;
            }
        }
        for (const TilePoint ef : enemyFactories)
        {
            const int d = manhattanDistance(dest, ef);
            if (d >= uMinR && d <= uMaxR)
            {
                return true;
            }
        }
        return false;
    }

    void UnifiedSearchContext::addTopFrontOptionsForAnchor(
        const MasterActor & member,
        int ki,
        TilePoint anchor,
        int uMinR,
        int uMaxR,
        const std::vector<int> & pool,
        const std::function<void(int)> & addOpt)
    {
        using FrontKey = std::tuple<int, int, int>;
        struct FrontRec
        {
            FrontKey key;
            int opt;
            int off;
            int negD;
            int stars;
        };
        std::vector<FrontRec> recs;
        recs.reserve(pool.size());
        for (const int opt : pool)
        {
            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
            const int d = turnSteppedRingState(ki, c.destination, anchor, uMinR, uMaxR);
            if (d >= UNIFIED_UNREACHABLE_COST)
            {
                continue;
            }
            const int offFactory = isFriendlyFactoryTile(c.destination) ? 0 : 1;
            const int stars = actorDefenseStars(ki, c.destination);
            recs.push_back({FrontKey{offFactory, -d, stars}, opt, offFactory, -d, stars});
        }
        std::stable_sort(recs.begin(), recs.end(), [](const FrontRec & a, const FrontRec & b) {
            return a.key > b.key;
        });
        // Sorted descending by (off, negD, stars): linear skyline retains every non-dominated tile.
        int maxStarsOff1 = std::numeric_limits<int>::min();
        int maxStarsOff0 = std::numeric_limits<int>::min();
        int groupPendingStars1 = std::numeric_limits<int>::min();
        int groupPendingStars0 = std::numeric_limits<int>::min();
        std::pair<int, int> prevPair{std::numeric_limits<int>::min(), std::numeric_limits<int>::min()};
        for (const auto & rec : recs)
        {
            const std::pair<int, int> curPair{rec.off, rec.negD};
            if (curPair != prevPair)
            {
                maxStarsOff1 = std::max(maxStarsOff1, groupPendingStars1);
                maxStarsOff0 = std::max(maxStarsOff0, groupPendingStars0);
                prevPair = curPair;
            }
            const int skyline = rec.off != 0 ? maxStarsOff1 : std::max(maxStarsOff1, maxStarsOff0);
            if (rec.stars > skyline)
            {
                addOpt(rec.opt);
                if (rec.off != 0)
                {
                    groupPendingStars1 = std::max(groupPendingStars1, rec.stars);
                }
                else
                {
                    groupPendingStars0 = std::max(groupPendingStars0, rec.stars);
                }
            }
        }
    }

    void UnifiedSearchContext::appendFiringBandAndFrontOptions(
        const MasterActor & member,
        int ki,
        int uMinR,
        int uMaxR,
        bool indirectActor,
        const std::vector<TilePoint> & liveActorEnemies,
        const std::vector<int> & safePositionals,
        const std::vector<int> & exposedPositionals,
        const std::function<void(int)> & addOpt)
    {
        const bool isMoveOrFireIndirect = (uMaxR > 1) &&
            (uMinR > 1 || (ki >= 0 && static_cast<std::size_t>(ki) < knowledge.units().size() &&
                           !knowledge.units()[static_cast<std::size_t>(ki)].canMoveAndFire));
        if (isMoveOrFireIndirect && (!safePositionals.empty() || !exposedPositionals.empty()))
        {
            const std::vector<TilePoint> & f1Enemies = indirectActor
                ? liveActorEnemies
                : cachedVacateEnemies();
            for (const int opt : safePositionals)
            {
                if (isInF1FiringBand(member.candidates[static_cast<std::size_t>(opt)].destination,
                                     f1Enemies, uMinR, uMaxR))
                {
                    addOpt(opt);
                }
            }
            for (const int opt : exposedPositionals)
            {
                if (isInF1FiringBand(member.candidates[static_cast<std::size_t>(opt)].destination,
                                     f1Enemies, uMinR, uMaxR))
                {
                    addOpt(opt);
                }
            }
        }

        if (member.stockRow == NO_STOCK_ROW || evaluator.isUnitConceded(ki))
        {
            for (const TilePoint anchor : evaluator.alternateFrontAnchorsFor(ki))
            {
                if (!safePositionals.empty())
                {
                    addTopFrontOptionsForAnchor(member, ki, anchor, uMinR, uMaxR, safePositionals, addOpt);
                }
                if (!exposedPositionals.empty())
                {
                    addTopFrontOptionsForAnchor(member, ki, anchor, uMinR, uMaxR, exposedPositionals, addOpt);
                }
            }
        }
    }

    void UnifiedSearchContext::addBestTransportTargetOption(
        const MasterActor & member,
        int ki,
        TilePoint tTarget,
        const std::vector<int> & pool,
        const std::function<void(int)> & addOpt)
    {
        int bestOpt = NO_CANDIDATE;
        std::tuple<int, int, int> bestKey{std::numeric_limits<int>::min(),
                                          std::numeric_limits<int>::min(),
                                          std::numeric_limits<int>::min()};
        for (const int opt : pool)
        {
            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
            const int d = evaluator.transportPathDistanceToTarget(ki, c.destination, tTarget);
            if (d >= UNIFIED_UNREACHABLE_COST)
            {
                continue;
            }
            const int offFactory = isFriendlyFactoryTile(c.destination) ? 0 : 1;
            const int stars = actorDefenseStars(ki, c.destination);
            const std::tuple<int, int, int> key{offFactory, -d, stars};
            if (key > bestKey)
            {
                bestKey = key;
                bestOpt = opt;
            }
        }
        if (bestOpt != NO_CANDIDATE)
        {
            addOpt(bestOpt);
        }
    }

    static void addParetoStagingOptionsForGoal(
        UnifiedSearchContext & ctx,
        const MasterActor & member,
        int ki,
        int trMove,
        int stageHorizon,
        const std::vector<int> & safePositionals,
        TilePoint anchor,
        int capKi,
        int capMove,
        TilePoint goal,
        bool useGenericObj,
        const std::function<void(int)> & addOpt)
    {
        const int walkGoalState = useGenericObj
            ? UNIFIED_UNREACHABLE_COST
            : ctx.turnSteppedState(capKi, anchor, goal, false);
        const int walkGoalTurns = walkGoalState < UNIFIED_UNREACHABLE_COST
            ? UnifiedSearchContext::stateToTurns(walkGoalState, capMove) : UNIFIED_UNREACHABLE_COST;
        struct StageRec
        {
            int totalTurn{UNIFIED_UNREACHABLE_COST};
            int pT{UNIFIED_UNREACHABLE_COST};
            int sailState{UNIFIED_UNREACHABLE_COST};
            int stars{0};
            int loadWalk{UNIFIED_UNREACHABLE_COST};
            int opt{NO_CANDIDATE};
        };
        std::vector<StageRec> recs;
        for (const int opt : safePositionals)
        {
            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
            if (c.destination == anchor || ctx.isFriendlyFactoryTile(c.destination))
            {
                continue;
            }
            const int loadWalk = ctx.turnSteppedState(capKi, anchor, c.destination, false);
            if (loadWalk >= UNIFIED_UNREACHABLE_COST)
            {
                continue;
            }
            const int pT = UnifiedSearchContext::stateToTurns(loadWalk, capMove);
            if (pT >= stageHorizon)
            {
                continue;
            }
            const int sailState = useGenericObj
                ? ctx.evaluator.transportObjectivePathDistance(ki, c.destination, true)
                : ctx.evaluator.transportPathDistanceToTarget(ki, c.destination, goal);
            if (sailState >= UNIFIED_UNREACHABLE_COST)
            {
                continue;
            }
            const int sailStartTurn = std::max(1, pT);
            const int totalTurn = sailStartTurn + UnifiedSearchContext::stateToTurns(sailState, trMove);
            if (totalTurn >= stageHorizon)
            {
                continue;
            }
            if (!useGenericObj && walkGoalTurns < UNIFIED_UNREACHABLE_COST && totalTurn >= walkGoalTurns)
            {
                continue;
            }
            const int stars = ctx.actorDefenseStars(ki, c.destination);
            recs.push_back({totalTurn, pT, sailState, stars, loadWalk, opt});
        }
        if (recs.empty())
        {
            return;
        }
        std::stable_sort(recs.begin(), recs.end(), [](const StageRec & a, const StageRec & b) {
            return std::tuple{a.pT, a.sailState, -a.stars, a.loadWalk} <
                   std::tuple{b.pT, b.sailState, -b.stars, b.loadWalk};
        });
        int bestSailSoFar = UNIFIED_UNREACHABLE_COST;
        for (const auto & r : recs)
        {
            if (r.sailState < bestSailSoFar)
            {
                bestSailSoFar = r.sailState;
                addOpt(r.opt);
            }
        }
    }

    std::pair<int, int> UnifiedSearchContext::addBestStealthRevealAndApproach(
        const MasterActor & member,
        int ki,
        const RememberedStealthEnemy & re,
        const std::vector<int> & pool,
        const std::function<void(int)> & addOpt)
    {
        int bestRevealOpt = NO_CANDIDATE;
        int bestRevealCovered = 0;
        std::tuple<int, int, int, int> bestRevealKey{
            std::numeric_limits<int>::min(), std::numeric_limits<int>::min(),
            std::numeric_limits<int>::min(), std::numeric_limits<int>::min()};
        int bestApproachOpt = NO_CANDIDATE;
        int bestApproachPath = UNIFIED_UNREACHABLE_COST;
        std::tuple<int, int, int, int> bestApproachKey{
            std::numeric_limits<int>::min(), std::numeric_limits<int>::min(),
            std::numeric_limits<int>::min(), std::numeric_limits<int>::min()};
        for (const int opt : pool)
        {
            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
            int covered = 0;
            int minPath = UNIFIED_UNREACHABLE_COST;
            for (const TilePoint bt : re.beliefTiles)
            {
                if (manhattanDistance(c.destination, bt) <= 1)
                {
                    ++covered;
                }
                if (ki >= 0)
                {
                    const int pd = turnSteppedState(ki, c.destination, bt, true);
                    if (pd < minPath)
                    {
                        minPath = pd;
                    }
                }
            }
            const int offFactory = isFriendlyFactoryTile(c.destination) ? 0 : 1;
            const int stars = actorDefenseStars(ki, c.destination);
            const std::tuple<int, int, int, int> revealKey{covered, offFactory, -minPath, stars};
            if (revealKey > bestRevealKey)
            {
                bestRevealKey = revealKey;
                bestRevealOpt = opt;
                bestRevealCovered = covered;
            }
            if (minPath < UNIFIED_UNREACHABLE_COST)
            {
                const std::tuple<int, int, int, int> approachKey{-minPath, offFactory, covered, stars};
                if (approachKey > bestApproachKey)
                {
                    bestApproachKey = approachKey;
                    bestApproachOpt = opt;
                    bestApproachPath = minPath;
                }
            }
        }
        if (bestRevealOpt != NO_CANDIDATE)
        {
            addOpt(bestRevealOpt);
        }
        if (bestApproachOpt != NO_CANDIDATE && bestApproachOpt != bestRevealOpt)
        {
            addOpt(bestApproachOpt);
        }
        return {bestRevealCovered, bestApproachPath};
    }

    void UnifiedSearchContext::appendTransportAndStealthOptions(
        const MasterActor & member,
        int ki,
        bool isTransportActor,
        const std::vector<int> & safePositionals,
        const std::vector<int> & exposedPositionals,
        const std::function<void(int)> & addOpt)
    {
        if (isTransportActor)
        {
            for (const TilePoint tTarget : evaluator.transportTopTargets(ki))
            {
                if (!safePositionals.empty())
                {
                    addBestTransportTargetOption(member, ki, tTarget, safePositionals, addOpt);
                }
                if (!exposedPositionals.empty())
                {
                    addBestTransportTargetOption(member, ki, tTarget, exposedPositionals, addOpt);
                }
            }

            if (ki >= 0 && ki < static_cast<int>(local.units.size()) &&
                local.units[static_cast<std::size_t>(ki)].loadedUnitCount == 0 &&
                !unownedProps.empty() && !safePositionals.empty())
            {
                const auto & trPawn = local.units[static_cast<std::size_t>(ki)];
                int sampleCapKi = NO_UNIT;
                int sampleCapMove = 0;
                for (const int pKi : trPawn.compatiblePassengerKis)
                {
                    if (pKi >= 0 && pKi < static_cast<int>(local.units.size()) &&
                        local.units[static_cast<std::size_t>(pKi)].capper &&
                        local.units[static_cast<std::size_t>(pKi)].movement > sampleCapMove)
                    {
                        sampleCapKi = pKi;
                        sampleCapMove = local.units[static_cast<std::size_t>(pKi)].movement;
                    }
                }
                if (sampleCapKi == NO_UNIT)
                {
                    for (int uKi = 0; uKi < static_cast<int>(local.units.size()); ++uKi)
                    {
                        if (local.units[static_cast<std::size_t>(uKi)].capper &&
                            local.units[static_cast<std::size_t>(uKi)].movement > sampleCapMove)
                        {
                            sampleCapKi = uKi;
                            sampleCapMove = local.units[static_cast<std::size_t>(uKi)].movement;
                        }
                    }
                }
                std::vector<std::tuple<TilePoint, int, int>> stageAnchors;
                for (const TilePoint ff : friendlyFactories)
                {
                    if (sampleCapKi != NO_UNIT && sampleCapMove > 0)
                    {
                        stageAnchors.emplace_back(ff, sampleCapKi, sampleCapMove);
                    }
                }
                for (const int pKi : trPawn.compatiblePassengerKis)
                {
                    if (pKi < 0 || pKi >= static_cast<int>(local.units.size()))
                    {
                        continue;
                    }
                    const auto & pp = local.units[static_cast<std::size_t>(pKi)];
                    if (!pp.present || pp.enemy || !pp.capper || pp.carrying || pp.movement <= 0)
                    {
                        continue;
                    }
                    TilePoint pPos = pp.tile;
                    if (static_cast<std::size_t>(pKi) < slotByKi.size() && slotByKi[static_cast<std::size_t>(pKi)] >= 0)
                    {
                        const int pSlot = slotByKi[static_cast<std::size_t>(pKi)];
                        const auto & pAct = problem.actors()[static_cast<std::size_t>(pSlot)];
                        const int pCh = out.bestTeam[static_cast<std::size_t>(pSlot)];
                        if (pCh >= 0 && pCh < static_cast<int>(pAct.candidates.size()))
                        {
                            const auto & pCand = pAct.candidates[static_cast<std::size_t>(pCh)];
                            if (isTransportLoadBundle(pCand.source.bundle))
                            {
                                continue;
                            }
                            pPos = pCand.destination;
                        }
                    }
                    if (pPos != INVALID_TILE)
                    {
                        stageAnchors.emplace_back(pPos, pKi, pp.movement);
                    }
                }
                const int stageHorizon = field.horizonTurns() > 0
                    ? field.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;
                const int trMove = std::max(1, trPawn.movement);
                for (const auto & [anchor, capKi, capMove] : stageAnchors)
                {
                    addParetoStagingOptionsForGoal(*this, member, ki, trMove, stageHorizon, safePositionals,
                                                   anchor, capKi, capMove, INVALID_TILE, true, addOpt);
                    for (const TilePoint sp : unownedStrategicProps)
                    {
                        addParetoStagingOptionsForGoal(*this, member, ki, trMove, stageHorizon, safePositionals,
                                                       anchor, capKi, capMove, sp, false, addOpt);
                    }
                }
            }
        }

        if (!local.rememberedStealthEnemies.empty() && (!safePositionals.empty() || !exposedPositionals.empty()))
        {
            for (const auto & re : local.rememberedStealthEnemies)
            {
                if (re.beliefTiles.empty())
                {
                    continue;
                }
                const bool isStealthHunter = ki >= 0 &&
                    static_cast<std::size_t>(ki) < re.friendlyBaseDamage.size() &&
                    re.friendlyBaseDamage[static_cast<std::size_t>(ki)] > 0.0;
                if (!safePositionals.empty())
                {
                    const auto [safeCovered, safePath] =
                        addBestStealthRevealAndApproach(member, ki, re, safePositionals, addOpt);
                    if (isStealthHunter && !exposedPositionals.empty() &&
                        (safeCovered == 0 || safePath >= UNIFIED_UNREACHABLE_COST))
                    {
                        addBestStealthRevealAndApproach(member, ki, re, exposedPositionals, addOpt);
                    }
                }
                else
                {
                    addBestStealthRevealAndApproach(member, ki, re, exposedPositionals, addOpt);
                }
            }
        }
    }

    void UnifiedSearchContext::appendShortlistDirectAndStockOptions(
        const MasterActor & member,
        int slot,
        const std::function<void(int)> & addOpt)
    {
        if (!stockProposed.empty() && slot < static_cast<int>(stockProposed.size()))
        {
            addOpt(stockProposed[static_cast<std::size_t>(slot)]);
        }
        if (member.stockRow != NO_STOCK_ROW && member.knowledgeUnitIndex >= 0 &&
            static_cast<std::size_t>(member.knowledgeUnitIndex) < knowledge.units().size() &&
            knowledge.units()[static_cast<std::size_t>(member.knowledgeUnitIndex)].capturePoints > 0)
        {
            addOpt(findStayCaptureCandidate(member));
        }
        const int holdOpt = findInPlaceHoldOrCaptureCandidate(member);
        addOpt(holdOpt);
        if (holdOpt == NO_CANDIDATE || !member.candidates[static_cast<std::size_t>(holdOpt)].capture.has_value() ||
            !isSafeCand(member.candidates[static_cast<std::size_t>(holdOpt)]))
        {
            addOpt(findInPlaceWaitCandidate(member));
        }
    }

    PosRankTuple UnifiedSearchContext::computeShortlistPosRank(
        const MasterActor & member,
        int ki,
        int opt,
        bool indirectActor,
        bool hasDeadF0Enemies,
        bool isTransportActor,
        TilePoint trWinningTarget,
        std::span<const TilePoint> actorEnemies,
        std::span<const TilePoint> liveActorEnemies,
        std::span<const TilePoint> stealthHunterBeliefTiles,
        int uMinR,
        int uMaxR)
    {
        const auto & c = member.candidates[static_cast<std::size_t>(opt)];
        const int offFactory = isFriendlyFactoryTile(c.destination) ? 0 : 1;
        int inRing = 0;
        if (indirectActor && !liveActorEnemies.empty())
        {
            const bool ring = std::ranges::any_of(liveActorEnemies, [&](TilePoint e) {
                const int d = manhattanDistance(c.destination, e);
                return d >= uMinR && d <= uMaxR;
            });
            const bool jammed = evaluator.isJammedInReachableBlindSpot(ki, c.destination, uMinR, out.bestTeam);
            if (jammed)
            {
                inRing = -1;
            }
            else if (ring)
            {
                inRing = 1;
            }
            else
            {
                inRing = 0;
            }
        }
        int minDist = 0;
        if (member.stockRow == NO_STOCK_ROW)
        {
            if (!actorEnemies.empty())
            {
                minDist = evaluator.enemyPathDistance(ki, c.destination);
                if (indirectActor && hasDeadF0Enemies && minDist == 0)
                {
                    int liveMin = UNIFIED_UNREACHABLE_COST;
                    for (const TilePoint e : liveActorEnemies)
                    {
                        liveMin = std::min(liveMin, turnSteppedRingState(ki, c.destination, e, uMinR, uMaxR));
                    }
                    if (liveMin < UNIFIED_UNREACHABLE_COST)
                    {
                        minDist = liveMin;
                    }
                }
            }
            else if (!unownedProps.empty())
            {
                minDist = evaluator.combatObjectivePathDistance(ki, c.destination);
            }
        }
        else if (!unownedProps.empty())
        {
            minDist = evaluator.unownedPropertyPathDistance(ki, c.destination);
        }
        else if (!actorEnemies.empty())
        {
            minDist = evaluator.enemyPathDistance(ki, c.destination);
        }
        if (!stealthHunterBeliefTiles.empty())
        {
            int stealthMin = UNIFIED_UNREACHABLE_COST;
            for (const TilePoint bt : stealthHunterBeliefTiles)
            {
                stealthMin = std::min(stealthMin, turnSteppedState(ki, c.destination, bt, true));
            }
            if (stealthMin < UNIFIED_UNREACHABLE_COST &&
                (actorEnemies.empty() || minDist >= UNIFIED_UNREACHABLE_COST || stealthMin < minDist))
            {
                minDist = stealthMin;
            }
        }
        if (minDist >= UNIFIED_UNREACHABLE_COST && evaluator.hasFriendlyTransports())
        {
            minDist = evaluator.transportObjectivePathDistance(ki, c.destination);
        }
        if (isTransportActor)
        {
            const int trDist = trWinningTarget != INVALID_TILE
                ? evaluator.transportPathDistanceToTarget(ki, c.destination, trWinningTarget)
                : evaluator.transportObjectivePathDistance(ki, c.destination);
            if (trDist < UNIFIED_UNREACHABLE_COST)
            {
                minDist = trDist;
            }
        }
        const int stars = actorDefenseStars(ki, c.destination);
        return PosRankTuple{offFactory, inRing, -minDist, stars};
    }

    void UnifiedSearchContext::sortShortlistPositionals(
        const MasterActor & member,
        int ki,
        std::vector<int> & list,
        std::vector<PosRankTuple> * outRanks,
        bool indirectActor,
        bool hasDeadF0Enemies,
        bool isTransportActor,
        TilePoint trWinningTarget,
        std::span<const TilePoint> actorEnemies,
        std::span<const TilePoint> liveActorEnemies,
        std::span<const TilePoint> stealthHunterBeliefTiles,
        int uMinR,
        int uMaxR)
    {
        slPosKeyed.clear();
        slPosKeyed.reserve(list.size());
        for (std::size_t i = 0; i < list.size(); ++i)
        {
            slPosKeyed.emplace_back(
                computeShortlistPosRank(member, ki, list[i], indirectActor, hasDeadF0Enemies, isTransportActor,
                                        trWinningTarget, actorEnemies, liveActorEnemies, stealthHunterBeliefTiles,
                                        uMinR, uMaxR),
                i);
        }
        std::sort(slPosKeyed.begin(), slPosKeyed.end(), [](const auto & a, const auto & b) {
            return a.first != b.first ? (a.first > b.first) : (a.second < b.second);
        });
        slPosSorted.clear();
        slPosSorted.reserve(list.size());
        if (outRanks != nullptr)
        {
            outRanks->clear();
            outRanks->reserve(list.size());
        }
        for (const auto & [r, idx] : slPosKeyed)
        {
            slPosSorted.push_back(list[idx]);
            if (outRanks != nullptr)
            {
                outRanks->push_back(r);
            }
        }
        list.assign(slPosSorted.begin(), slPosSorted.end());
    }

    bool UnifiedSearchContext::computeNeedsFuelReturn(int ki)
    {
        if (ki < 0 || ki >= static_cast<int>(local.units.size()))
        {
            return false;
        }
        const auto & up = local.units[static_cast<std::size_t>(ki)];
        if (up.maxFuel <= 0)
        {
            return false;
        }
        const int daily = up.dailyFuelCost.value_or(0);
        int bestRepState = UNIFIED_UNREACHABLE_COST;
        for (const TilePoint site : friendlyRepairSites)
        {
            if (local.canRepairOnTerrain && !local.canRepairOnTerrain(ki, site))
            {
                continue;
            }
            const int st = turnSteppedState(ki, up.tile, site, false);
            if (st < bestRepState)
            {
                bestRepState = st;
            }
        }
        const int moveStep = std::max(1, std::max(up.movement, up.movementBeforeFuel));
        if (daily <= 0)
        {
            return bestRepState < UNIFIED_UNREACHABLE_COST &&
                up.fuel <= bestRepState + static_cast<std::int64_t>(moveStep) * 2;
        }
        const auto fuelMargin = (static_cast<std::int64_t>(moveStep) + daily) * 2;
        const auto returnNeed = bestRepState < UNIFIED_UNREACHABLE_COST
            ? bestRepState + static_cast<std::int64_t>(stateToTurns(bestRepState, moveStep)) * daily
            : up.maxFuel;
        return up.fuel <= returnNeed + fuelMargin;
    }

    void UnifiedSearchContext::appendShortlistStrategicAndFinalPositionals(
        const MasterActor & member,
        int ki,
        int currentOpt,
        std::span<const int> safePositionals,
        std::span<const int> exposedPositionals,
        std::span<const PosRankTuple> exposedRanks,
        const std::function<void(int)> & addOpt)
    {
        if (member.stockRow != NO_STOCK_ROW && !unownedStrategicProps.empty() && !member.candidates.empty())
        {
            for (const TilePoint sp : unownedStrategicProps)
            {
                const int originDist = turnSteppedState(ki, member.candidates.front().origin, sp, false);
                if (originDist >= UNIFIED_UNREACHABLE_COST)
                {
                    continue;
                }
                int bestStratOpt = NO_CANDIDATE;
                std::tuple<int, int, int> bestKey{std::numeric_limits<int>::min(),
                                                  std::numeric_limits<int>::min(),
                                                  std::numeric_limits<int>::min()};
                for (const int opt : safePositionals)
                {
                    const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                    const int d = turnSteppedState(ki, c.destination, sp, false);
                    if (d >= originDist)
                    {
                        continue;
                    }
                    const int offFac = isFriendlyFactoryTile(c.destination) ? 0 : 1;
                    const int stars = actorDefenseStars(ki, c.destination);
                    const std::tuple<int, int, int> key{offFac, -d, stars};
                    if (key > bestKey)
                    {
                        bestKey = key;
                        bestStratOpt = opt;
                    }
                }
                if (bestStratOpt != NO_CANDIDATE)
                {
                    addOpt(bestStratOpt);
                }
            }
        }
        if (hasActiveHazard)
        {
            const bool curInHazard = currentOpt >= 0 &&
                currentOpt < static_cast<int>(member.candidates.size()) &&
                isActiveHazardTile(member.candidates[static_cast<std::size_t>(currentOpt)].destination);
            if (curInHazard)
            {
                if (!safePositionals.empty())
                {
                    addOpt(safePositionals.front());
                }
                else
                {
                    for (const int opt : exposedPositionals)
                    {
                        if (!isActiveHazardTile(member.candidates[static_cast<std::size_t>(opt)].destination))
                        {
                            addOpt(opt);
                            break;
                        }
                    }
                }
            }
        }
        for (const int opt : safePositionals)
        {
            addOpt(opt);
        }
        if (!exposedPositionals.empty())
        {
            slStagingRanked.clear();
            slStagingRanked.reserve(exposedPositionals.size());
            for (std::size_t ei = 0; ei < exposedPositionals.size(); ++ei)
            {
                const int opt = exposedPositionals[ei];
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                const auto [offF, inRingR, negMinDistR, starsR] = exposedRanks[ei];
                const int liveShooters = teamIndex.countLiveShooters(c);
                const MilliFunds expVal = c.source.valuation.valid ? c.source.valuation.continuation.exposure : 0;
                slStagingRanked.emplace_back(
                    StagingKeyTuple{offF, expVal, -liveShooters, inRingR, negMinDistR, starsR},
                    opt);
            }
            std::stable_sort(slStagingRanked.begin(), slStagingRanked.end(),
                             [](const auto & a, const auto & b) { return a.first > b.first; });
            for (const auto & [_, sOpt] : slStagingRanked)
            {
                addOpt(sOpt);
            }
        }
    }

    std::vector<int> UnifiedSearchContext::shortlistForActor(const MasterActor & member, int slot, int currentOpt)
    {
        std::vector<int> picked;
        slSeen.assign(member.candidates.size(), 0);
        const auto addOpt = [&](int opt) {
            if (opt < 0 || opt >= static_cast<int>(member.candidates.size()) || opt == currentOpt ||
                slSeen[static_cast<std::size_t>(opt)] != 0)
                return;
            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
            if (!c.plannable || !breakthroughDepsMetBest(slot, c) ||
                isDisallowedPartialCapAbandonAt(member, c) ||
                teamIndex.destinationTaken(out.bestTeam, slot, c.destination))
                return;
            slSeen[static_cast<std::size_t>(opt)] = 1;
            picked.push_back(opt);
        };

        if (slot >= 0 && static_cast<std::size_t>(slot) < slotKillerOpt.size() &&
            slotKillerOpt[static_cast<std::size_t>(slot)] != NO_UNIT)
        {
            addOpt(slotKillerOpt[static_cast<std::size_t>(slot)]);
        }
        appendShortlistDirectAndStockOptions(member, slot, addOpt);
        if (currentOpt >= 0 && currentOpt < static_cast<int>(member.candidates.size()))
        {
            const auto & curCand = member.candidates[static_cast<std::size_t>(currentOpt)];
            if (curCand.targetUnitId == NO_UNIT && !curCand.capture.has_value())
            {
                for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                {
                    const auto & fc = member.candidates[static_cast<std::size_t>(opt)];
                    if (fc.plannable && fc.destination == curCand.destination && fc.targetUnitId != NO_UNIT)
                    {
                        addOpt(opt);
                    }
                }
            }
        }

        slFires.clear();
        slPositionals.clear();
        slOffGridCapturableDests.clear();
        auto & fires = slFires;
        auto & positionals = slPositionals;
        auto & offGridCapturableDests = slOffGridCapturableDests;
        bool hasCapturableDests = false;
        if (member.stockRow != NO_STOCK_ROW)
        {
            if (++curCapStamp == 0)
            {
                std::fill(capturableDestStamp.begin(), capturableDestStamp.end(), 0);
                curCapStamp = 1;
            }
            for (const auto & c : member.candidates)
            {
                if (c.plannable && c.capture.has_value())
                {
                    hasCapturableDests = true;
                    if (onSearchGrid(c.destination))
                    {
                        capturableDestStamp[gridCell(c.destination)] = curCapStamp;
                    }
                    else
                    {
                        offGridCapturableDests.push_back(c.destination);
                    }
                }
            }
        }
        const auto isCapturableDest = [&](TilePoint t) -> bool {
            if (!hasCapturableDests)
            {
                return false;
            }
            if (onSearchGrid(t))
            {
                return capturableDestStamp[gridCell(t)] == curCapStamp;
            }
            return tileInVec(offGridCapturableDests, t);
        };

        std::vector<int> capAndFacOpts;
        for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
        {
            if (opt == currentOpt || slSeen[static_cast<std::size_t>(opt)] != 0)
            {
                continue;
            }
            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
            if (!c.plannable || !breakthroughDepsMetBest(slot, c))
            {
                continue;
            }
            if (isTransportLoadBundle(c.source.bundle))
            {
                if (!isForwardRendezvousLoad(c) || isForwardRendezvousTransportAt(out.bestTeam, c.origin, c))
                {
                    addOpt(opt);
                }
                continue;
            }
            if (isRepairOrSupportBundle(c.source.bundle) || isMissileLaunchBundle(c.source.bundle))
            {
                bool skipDuplicateRation = false;
                if (!isCapturableDest(c.destination) &&
                    isNoOpSupportAllRation(problem, local, out.bestTeam, member, slot, c))
                {
                    for (const auto & w : member.candidates)
                    {
                        if (w.plannable && isPureWaitCandidate(w) &&
                            w.destination == c.destination && w.origin == c.origin &&
                            candidateMoveFuel(w) == candidateMoveFuel(c) && breakthroughDepsMetBest(slot, w))
                        {
                            skipDuplicateRation = true;
                            break;
                        }
                    }
                }
                if (!skipDuplicateRation)
                {
                    addOpt(opt);
                }
                continue;
            }
            if (isMultiOrSingleUnloadBundle(c.source.bundle))
            {
                if (!areConditionalUnloadPassengersLoaded(member, c, out.bestTeam))
                {
                    continue;
                }
                bool allTilesFree = !teamIndex.destinationTaken(out.bestTeam, slot, c.destination);
                if (allTilesFree)
                {
                    forEachUnloadTile(c, [&](TilePoint uTile) {
                        if (uTile != c.destination && teamIndex.destinationTaken(out.bestTeam, slot, uTile))
                        {
                            allTilesFree = false;
                        }
                    });
                }
                if (allTilesFree)
                {
                    addOpt(opt);
                }
                continue;
            }
            if (teamIndex.destinationTaken(out.bestTeam, slot, c.destination))
            {
                continue;
            }
            if (c.capture.has_value() || isEnemyFactoryTile(c.destination))
            {
                capAndFacOpts.push_back(opt);
            }
            else if (c.targetUnitId != NO_UNIT)
            {
                fires.push_back(opt);
            }
            else if (!isCapturableDest(c.destination))
            {
                positionals.push_back(opt);
            }
        }
        if (capAndFacOpts.size() > 1)
        {
            std::stable_sort(capAndFacOpts.begin(), capAndFacOpts.end(), [&](int a, int b) {
                return captureSeedRank(member.candidates[static_cast<std::size_t>(a)], properties, knowledge) >
                       captureSeedRank(member.candidates[static_cast<std::size_t>(b)], properties, knowledge);
            });
        }
        for (const int opt : capAndFacOpts)
        {
            addOpt(opt);
        }

        const auto fireKey = [&](const MasterCandidate & c) -> MilliFunds {
            if (isTerrainTargetId(c.targetUnitId))
            {
                return std::max(c.immediateValue.economicValue, evaluator.breakableTerrainStake(c.targetUnitId));
            }
            return c.immediateValue.economicValue;
        };
        if (fires.size() > 1)
        {
            slKeyedFires.clear();
            slKeyedFires.reserve(fires.size());
            for (std::size_t i = 0; i < fires.size(); ++i)
            {
                const int opt = fires[i];
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                slKeyedFires.push_back({fireKey(c), isSafeCand(c), i, opt});
            }
            std::sort(slKeyedFires.begin(), slKeyedFires.end(),
                      [](const KeyedFireScratch & a, const KeyedFireScratch & b) {
                          if (a.key != b.key)
                          {
                              return a.key > b.key;
                          }
                          if (a.safe != b.safe)
                          {
                              return a.safe > b.safe;
                          }
                          return a.origIndex < b.origIndex;
                      });
            for (std::size_t i = 0; i < slKeyedFires.size(); ++i)
            {
                fires[i] = slKeyedFires[i].opt;
            }
        }
        slSeenFireTargets.clear();
        for (const int opt : fires)
        {
            const int tid = member.candidates[static_cast<std::size_t>(opt)].targetUnitId;
            if (std::ranges::find(slSeenFireTargets, tid) != slSeenFireTargets.end())
            {
                continue;
            }
            slSeenFireTargets.push_back(tid);
            addOpt(opt);
        }
        for (const int opt : fires)
        {
            addOpt(opt);
        }

        const int ki = member.knowledgeUnitIndex;
        const auto [uMinR, uMaxR] = evaluator.unitRangePublic(ki);
        const bool indirectActor = member.stockRow == NO_STOCK_ROW && uMinR > 1;
        const auto & actorEnemies = evaluator.enemyPositionsFor(ki);
        const std::vector<TilePoint> emptyLiveEnemies;
        const std::vector<TilePoint> & liveActorEnemies = indirectActor
            ? cachedVacateEnemies()
            : emptyLiveEnemies;
        const bool hasDeadF0Enemies = indirectActor && !liveActorEnemies.empty() &&
            liveActorEnemies.size() < actorEnemies.size();
        bool isTransportActor = false;
        TilePoint trWinningTarget = INVALID_TILE;
        if (ki >= 0 && ki < static_cast<int>(local.units.size()) &&
            local.units[static_cast<std::size_t>(ki)].transportCapacity &&
            local.units[static_cast<std::size_t>(ki)].loadingPlace > 0 &&
            evaluator.hasFriendlyTransports())
        {
            const auto & trP = local.units[static_cast<std::size_t>(ki)];
            bool hasLiveCompatibleCargo = false;
            for (const std::int32_t cKi : trP.compatiblePassengerKis)
            {
                if (cKi >= 0 && static_cast<std::size_t>(cKi) < local.units.size() &&
                    local.units[static_cast<std::size_t>(cKi)].present &&
                    !local.units[static_cast<std::size_t>(cKi)].enemy)
                {
                    hasLiveCompatibleCargo = true;
                    break;
                }
            }
            const TilePoint candTrTarget = evaluator.transportWinningTarget(ki);
            isTransportActor = !trP.hasNativeWeapon || trP.loadedUnitCount > 0 ||
                (hasLiveCompatibleCargo && candTrTarget != INVALID_TILE);
            if (isTransportActor)
            {
                trWinningTarget = candTrTarget;
            }
        }
        std::vector<TilePoint> stealthHunterBeliefTiles;
        if (!local.rememberedStealthEnemies.empty() && !indirectActor &&
            member.stockRow == NO_STOCK_ROW && !isTransportActor && ki >= 0)
        {
            for (const auto & re : local.rememberedStealthEnemies)
            {
                if (re.beliefTiles.empty() ||
                    static_cast<std::size_t>(ki) >= re.friendlyBaseDamage.size() ||
                    re.friendlyBaseDamage[static_cast<std::size_t>(ki)] <= 0.0)
                {
                    continue;
                }
                for (const TilePoint bt : re.beliefTiles)
                {
                    if (!tileInVec(stealthHunterBeliefTiles, bt))
                    {
                        stealthHunterBeliefTiles.push_back(bt);
                    }
                }
            }
        }

        slSafePositionals.clear();
        slExposedPositionals.clear();
        auto & safePositionals = slSafePositionals;
        auto & exposedPositionals = slExposedPositionals;
        safePositionals.reserve(positionals.size());
        for (const int opt : positionals)
        {
            const auto & c = member.candidates[static_cast<std::size_t>(opt)];
            if (isSafeCand(c) && !isActiveHazardTile(c.destination))
            {
                safePositionals.push_back(opt);
            }
            else
            {
                exposedPositionals.push_back(opt);
            }
        }
        slExposedRanks.clear();
        auto & exposedRanks = slExposedRanks;
        sortShortlistPositionals(member, ki, safePositionals, nullptr, indirectActor, hasDeadF0Enemies,
                                 isTransportActor, trWinningTarget, actorEnemies, liveActorEnemies,
                                 stealthHunterBeliefTiles, uMinR, uMaxR);
        sortShortlistPositionals(member, ki, exposedPositionals, &exposedRanks, indirectActor, hasDeadF0Enemies,
                                 isTransportActor, trWinningTarget, actorEnemies, liveActorEnemies,
                                 stealthHunterBeliefTiles, uMinR, uMaxR);

        const bool isDamaged = ki >= 0 && ki < static_cast<int>(knowledge.units().size()) &&
            knowledge.units()[static_cast<std::size_t>(ki)].hpRounded < UNIT_HP_STEPS;
        const bool needsFuelReturn = computeNeedsFuelReturn(ki);

        appendRepairAndSupportOptions(member, ki, safePositionals, exposedPositionals,
                                      needsFuelReturn, isDamaged, addOpt);
        appendSupportScreenAndThreatOptions(member, ki, positionals, safePositionals, addOpt);
        appendFiringBandAndFrontOptions(member, ki, uMinR, uMaxR, indirectActor, liveActorEnemies,
                                        safePositionals, exposedPositionals, addOpt);
        appendTransportAndStealthOptions(member, ki, isTransportActor, safePositionals,
                                         exposedPositionals, addOpt);
        appendShortlistStrategicAndFinalPositionals(member, ki, currentOpt, safePositionals,
                                                    exposedPositionals, exposedRanks, addOpt);
        return picked;
    }

    void UnifiedSearchContext::runCoordinateDescent(bool enforceSweepCap)
    {
        if (!enforceSweepCap && bestTeamVersion == lastDescentVersion)
        {
            return;
        }
        syncDirtyDescentFromExternal();
        std::size_t consecutiveUnchanged = 0;
        bool stoppedEarly = false;
        std::vector<int> dropMutatedSlots;
        for (int sweep = 0;; ++sweep)
        {
            if (work < replayTariff)
            {
                stoppedEarly = true;
                break;
            }
            if ((enforceSweepCap ? (sweep > 0) : true) &&
                (evaluator.evalCount() >= maxEvals || (enforceSweepCap && work < sweepWorkFloor)))
            {
                stoppedEarly = true;
                break;
            }
            if (!disableDirtyDescent && !anyDirtyDescentSlot())
            {
                break;
            }
            if (disableDirtyDescent && sweep > 0 && consecutiveUnchanged >= order.size())
            {
                break;
            }
            bool sweepChanged = false;
            ++out.sweeps;
            for (std::size_t idx = 0; idx < order.size(); ++idx)
            {
                if (disableDirtyDescent && sweep > 0 && consecutiveUnchanged >= order.size())
                {
                    break;
                }
                if (work < replayTariff)
                {
                    stoppedEarly = true;
                    break;
                }
                if ((enforceSweepCap ? (sweep > 0) : true) &&
                    (evaluator.evalCount() >= maxEvals || (enforceSweepCap && work < sweepWorkFloor)))
                {
                    stoppedEarly = true;
                    break;
                }
                const int slot = order[idx];
                if (!disableDirtyDescent && dirtyDescentSlots[static_cast<std::size_t>(slot)] == 0)
                {
                    continue;
                }
                const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
                const int currentOpt = out.bestTeam[static_cast<std::size_t>(slot)];
                const UnifiedTeamScore preSlotScore = out.bestScore;
                const std::vector<CombatFireOrder> preSlotFireOrders = out.bestFireOrders;
                const std::vector<int> preSlotTeamSnapshot = out.bestTeam;
                dropMutatedSlots.clear();
                const std::vector<int> candidates = shortlistForActor(member, slot, currentOpt);
                trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                int chosenOpt = currentOpt;
                std::vector<int> validOpts;
                std::vector<int> candBatchIdx;
                UnifiedTeamScore batchFloor;
                const UnifiedTeamScore * batchFloorPtr = nullptr;
                std::int64_t batchStartWork = 0;
                std::uint64_t batchPrimaryEpoch = evaluator.primaryStateEpoch();
                std::uint64_t batchTieBreakEpoch = evaluator.tieBreakStateEpoch();
                const std::uint64_t prefilterPrimaryEpoch = batchPrimaryEpoch;
                const std::uint64_t prefilterTieBreakEpoch = batchTieBreakEpoch;
                const bool hasPrefilterPrimary = out.bestScore.valid;
                const auto prefilterPrimaryKey = hasPrefilterPrimary
                    ? out.bestScore.primaryRankingKey() : UnifiedTeamScore::PrimaryRankingKey{};
                bool skippedByLosingCache = false;
                bool skippedTieBreakDependent = false;
                bool ranParallel = false;
                std::size_t curChunkStart = 0;
                std::size_t curChunkEnd = 0;
                if (canParallelBatch(candidates.size()))
                {
                    validOpts.reserve(candidates.size());
                    candBatchIdx.assign(candidates.size(), -1);
                    for (std::size_t ci = 0; ci < candidates.size(); ++ci)
                    {
                        const int candOpt = candidates[ci];
                        trialBuf[static_cast<std::size_t>(slot)] = candOpt;
                        bool tbDep = false;
                        // Fire candidates may still win via reversed fire orders or partner-drop retries.
                        if (member.candidates[static_cast<std::size_t>(candOpt)].targetUnitId == NO_UNIT &&
                            isKnownLosingTeam(trialBuf, &tbDep))
                        {
                            skippedByLosingCache = true;
                            skippedTieBreakDependent = skippedTieBreakDependent || tbDep;
                            continue;
                        }
                        if (allowedByPrior(trialBuf))
                        {
                            candBatchIdx[ci] = static_cast<int>(validOpts.size());
                            validOpts.push_back(candOpt);
                        }
                    }
                    trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                    if (canParallelBatch(validOpts.size()))
                    {
                        ranParallel = true;
                        curChunkStart = validOpts.size();
                        curChunkEnd = 0;
                    }
                }
                const auto descentPrefilterInvalidated = [&]() {
                    if (!skippedByLosingCache)
                        return false;
                    if (evaluator.primaryStateEpoch() != prefilterPrimaryEpoch)
                        return true;
                    return skippedTieBreakDependent && evaluator.tieBreakStateEpoch() != prefilterTieBreakEpoch &&
                        (!hasPrefilterPrimary || !out.bestScore.valid ||
                         out.bestScore.primaryRankingKey() == prefilterPrimaryKey);
                };
                bool baseMutatedByDrop = false;
                bool brokeCandidateLoop = false;
                for (std::size_t ci = 0; ci < candidates.size(); ++ci)
                {
                    if (work < replayTariff)
                    {
                        stoppedEarly = true;
                        brokeCandidateLoop = true;
                        break;
                    }
                    if ((enforceSweepCap ? (sweep > 0) : true) &&
                        (evaluator.evalCount() >= maxEvals || (enforceSweepCap && work < sweepWorkFloor)))
                    {
                        stoppedEarly = true;
                        brokeCandidateLoop = true;
                        break;
                    }
                    const int opt = candidates[ci];
                    trialBuf[static_cast<std::size_t>(slot)] = opt;
                    ReplyPassEvaluation econEval;
                    UnifiedTeamScore score;
                    bool usedWorker = false;
                    int winnerBatchIdx = -1;
                    std::uint64_t itemPrimaryEpoch = evaluator.primaryStateEpoch();
                    std::uint64_t itemTieBreakEpoch = evaluator.tieBreakStateEpoch();
                    if (ranParallel && !baseMutatedByDrop)
                    {
                        const int bIdx = candBatchIdx[ci];
                        if (bIdx < 0)
                        {
                            continue;
                        }
                        const std::size_t bIdxSz = static_cast<std::size_t>(bIdx);
                        if (bIdxSz >= curChunkEnd)
                        {
                            const std::size_t remValid = validOpts.size() - bIdxSz;
                            const std::size_t chunkLen = std::min(UNIFIED_PARALLEL_CHUNK_SIZE, remValid);
                            if (canParallelBatch(chunkLen))
                            {
                                curChunkStart = bIdxSz;
                                curChunkEnd = bIdxSz + chunkLen;
                                batchFloor = out.bestScore;
                                batchFloorPtr = batchFloor.valid ? &batchFloor : nullptr;
                                batchStartWork = work;
                                batchPrimaryEpoch = evaluator.primaryStateEpoch();
                                batchTieBreakEpoch = evaluator.tieBreakStateEpoch();
                                evaluateBatchOnPool(chunkLen, batchFloorPtr, batchStartWork,
                                                    [&](std::vector<int> & wTrial, std::size_t chunkOffset) {
                                                        wTrial.assign(out.bestTeam.begin(), out.bestTeam.end());
                                                        wTrial[static_cast<std::size_t>(slot)] =
                                                            validOpts[curChunkStart + chunkOffset];
                                                    });
                            }
                            else
                            {
                                ranParallel = false;
                            }
                        }
                        if (ranParallel)
                        {
                            winnerBatchIdx = static_cast<int>(bIdxSz - curChunkStart);
                            itemPrimaryEpoch = evaluator.primaryStateEpoch();
                            itemTieBreakEpoch = evaluator.tieBreakStateEpoch();
                            if (itemPrimaryEpoch == batchPrimaryEpoch)
                            {
                                score = resolveBatchItem(
                                    batchResults[static_cast<std::size_t>(winnerBatchIdx)], trialBuf,
                                    &out.bestScore, batchFloorPtr, batchStartWork, econEval, &usedWorker,
                                    itemTieBreakEpoch != batchTieBreakEpoch);
                            }
                            else
                            {
                                score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval);
                            }
                        }
                        else
                        {
                            itemPrimaryEpoch = evaluator.primaryStateEpoch();
                            itemTieBreakEpoch = evaluator.tieBreakStateEpoch();
                            score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval);
                        }
                    }
                    else
                    {
                        if (member.candidates[static_cast<std::size_t>(opt)].targetUnitId == NO_UNIT &&
                            isKnownLosingTeam(trialBuf))
                        {
                            continue;
                        }
                        if (!allowedByPrior(trialBuf))
                        {
                            continue;
                        }
                        itemPrimaryEpoch = evaluator.primaryStateEpoch();
                        itemTieBreakEpoch = evaluator.tieBreakStateEpoch();
                        score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval);
                    }
                    if (score.strictlyBetterThan(out.bestScore))
                    {
                        if (usedWorker && winnerBatchIdx >= 0)
                        {
                            evaluator.commitWorkerTransportTargets(
                                batchResults[static_cast<std::size_t>(winnerBatchIdx)]);
                        }
                        else
                        {
                            evaluator.commitLastEvalTransportTargets();
                        }
                        syncLosingTeamsCache();
                        if (descentPrefilterInvalidated())
                        {
                            ranParallel = false;
                        }
                        out.bestScore = score;
                        chosenOpt = opt;
                        out.bestFireOrders.clear();
                        setBestEconEval(std::move(econEval));
                        continue;
                    }
                    recordLosingTeam(
                        trialBuf,
                        usedWorker ? batchPrimaryEpoch : itemPrimaryEpoch,
                        usedWorker ? batchTieBreakEpoch : itemTieBreakEpoch,
                        score, out.bestScore);
                    const auto & triedCand = member.candidates[static_cast<std::size_t>(opt)];
                    if (score.valid && triedCand.targetUnitId != NO_UNIT && work >= replayTariff)
                    {
                        std::vector<CombatFireOrder> revOrders = evaluator.buildDefaultFireOrders(trialBuf);
                        bool hasPartnerEdge = false;
                        for (auto & fo : revOrders)
                        {
                            if (fo.first == member.engineUnitId || fo.second == member.engineUnitId)
                            {
                                std::swap(fo.first, fo.second);
                                hasPartnerEdge = true;
                            }
                        }
                        if (hasPartnerEdge)
                        {
                            ReplyPassEvaluation revEval;
                            const auto revScore = evaluator.evaluate(trialBuf, &out.bestScore, &revEval, revOrders, false);
                            if (revScore.strictlyBetterThan(out.bestScore))
                            {
                                evaluator.commitLastEvalTransportTargets();
                                syncLosingTeamsCache();
                                if (descentPrefilterInvalidated())
                                {
                                    ranParallel = false;
                                }
                                out.bestScore = revScore;
                                chosenOpt = opt;
                                setBestEconEval(std::move(revEval));
                                out.bestFireOrders = std::move(revOrders);
                                continue;
                            }
                        }
                    }
                    if (!score.valid && triedCand.targetUnitId != NO_UNIT && work >= replayTariff)
                    {
                        std::vector<int> sameTargetShooters;
                        std::vector<std::pair<int, int>> dropAllWaitOpts;
                        for (const auto & other : problem.actors())
                        {
                            const int oSlot = other.canonicalSlot;
                            if (oSlot == slot || !unifiedCanChangeSlot(problem, other))
                            {
                                continue;
                            }
                            const int oCur = out.bestTeam[static_cast<std::size_t>(oSlot)];
                            if (oCur < 0 || oCur >= static_cast<int>(other.candidates.size()))
                            {
                                continue;
                            }
                            const auto & oCand = other.candidates[static_cast<std::size_t>(oCur)];
                            if (oCand.targetUnitId != triedCand.targetUnitId)
                            {
                                continue;
                            }
                            int oNonFireOpt = NO_CANDIDATE;
                            for (int k = 0; k < static_cast<int>(other.candidates.size()); ++k)
                            {
                                const auto & kc = other.candidates[static_cast<std::size_t>(k)];
                                if (kc.plannable && kc.targetUnitId == NO_UNIT && kc.destination == oCand.destination &&
                                    kc.destination != triedCand.destination)
                                {
                                    oNonFireOpt = k;
                                    break;
                                }
                            }
                            if (oNonFireOpt == NO_CANDIDATE)
                            {
                                const int wOpt = findInPlaceHoldOrCaptureCandidate(other);
                                if (wOpt != NO_CANDIDATE &&
                                    other.candidates[static_cast<std::size_t>(wOpt)].destination != triedCand.destination &&
                                    !openRefinementDestinationTaken(problem, trialBuf, oSlot,
                                                                    other.candidates[static_cast<std::size_t>(wOpt)].destination))
                                {
                                    oNonFireOpt = wOpt;
                                }
                            }
                            if (oNonFireOpt != NO_CANDIDATE)
                            {
                                dropAllWaitOpts.emplace_back(oSlot, oNonFireOpt);
                            }
                        }
                        bool droppedPartner = false;
                        for (const auto & [oSlot, oNonFireOpt] : dropAllWaitOpts)
                        {
                            if (work < replayTariff)
                            {
                                break;
                            }
                            std::vector<int> dropTrial = trialBuf;
                            dropTrial[static_cast<std::size_t>(oSlot)] = oNonFireOpt;
                            if (!allowedByPrior(dropTrial))
                            {
                                continue;
                            }
                            ReplyPassEvaluation dropEval;
                            const auto dropScore = evaluator.evaluate(dropTrial, &out.bestScore, &dropEval);
                            if (dropScore.strictlyBetterThan(out.bestScore))
                            {
                                evaluator.commitLastEvalTransportTargets();
                                syncLosingTeamsCache();
                                setBestTeam(dropTrial);
                                out.bestScore = dropScore;
                                out.bestFireOrders.clear();
                                setBestEconEval(std::move(dropEval));
                                trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                                chosenOpt = opt;
                                sweepChanged = true;
                                baseMutatedByDrop = true;
                                dropMutatedSlots.push_back(oSlot);
                                droppedPartner = true;
                                break;
                            }
                        }
                        if (!droppedPartner && dropAllWaitOpts.size() >= 2 && work >= replayTariff)
                        {
                            std::vector<int> multiDropTrial = trialBuf;
                            for (const auto & [oSlot, oNonFireOpt] : dropAllWaitOpts)
                            {
                                multiDropTrial[static_cast<std::size_t>(oSlot)] = oNonFireOpt;
                            }
                            if (allowedByPrior(multiDropTrial))
                            {
                                ReplyPassEvaluation dropEval;
                                const auto dropScore = evaluator.evaluate(multiDropTrial, &out.bestScore, &dropEval);
                                if (dropScore.strictlyBetterThan(out.bestScore))
                                {
                                    evaluator.commitLastEvalTransportTargets();
                                    syncLosingTeamsCache();
                                    setBestTeam(multiDropTrial);
                                    out.bestScore = dropScore;
                                    out.bestFireOrders.clear();
                                    setBestEconEval(std::move(dropEval));
                                    trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                                    chosenOpt = opt;
                                    sweepChanged = true;
                                    baseMutatedByDrop = true;
                                    for (const auto & [oSlot, oNonFireOpt] : dropAllWaitOpts)
                                    {
                                        (void)oNonFireOpt;
                                        dropMutatedSlots.push_back(oSlot);
                                    }
                                }
                            }
                        }
                    }
                }
                if (!brokeCandidateLoop)
                {
                    dirtyDescentSlots[static_cast<std::size_t>(slot)] = 0;
                }
                if (chosenOpt != currentOpt)
                {
                    setBestTeamSlot(slot, chosenOpt);
                    if (slot >= 0)
                    {
                        const auto sIdx = static_cast<std::size_t>(slot);
                        if (slotKillerOpt.size() <= sIdx)
                            slotKillerOpt.resize(sIdx + 1, NO_UNIT);
                        slotKillerOpt[sIdx] = chosenOpt;
                    }
                    sweepChanged = true;
                    consecutiveUnchanged = 0;
                }
                else if (baseMutatedByDrop)
                {
                    consecutiveUnchanged = 0;
                }
                else if (!brokeCandidateLoop)
                {
                    ++consecutiveUnchanged;
                }
                else
                {
                    consecutiveUnchanged = 0;
                }
                if (chosenOpt != currentOpt || baseMutatedByDrop)
                {
                    if (out.bestFireOrders != preSlotFireOrders)
                    {
                        markAllSlotsDirty();
                    }
                    else
                    {
                        if (chosenOpt != currentOpt)
                        {
                            markTransitionDirty(slot, currentOpt, chosenOpt, preSlotScore, out.bestScore);
                        }
                        for (const int dSlot : dropMutatedSlots)
                        {
                            if (dSlot >= 0 && static_cast<std::size_t>(dSlot) < dirtyDescentSlots.size())
                            {
                                dirtyDescentSlots[static_cast<std::size_t>(dSlot)] = 1;
                                markTransitionDirty(dSlot, preSlotTeamSnapshot[static_cast<std::size_t>(dSlot)],
                                                    out.bestTeam[static_cast<std::size_t>(dSlot)],
                                                    preSlotScore, out.bestScore);
                            }
                        }
                        if (baseMutatedByDrop)
                        {
                            dirtyDescentSlots[static_cast<std::size_t>(slot)] = 1;
                        }
                    }
                    if (!baseMutatedByDrop && !brokeCandidateLoop && !disableDirtyDescent &&
                        dirtyDescentSlots[static_cast<std::size_t>(slot)] != 0)
                    {
                        // Self only re-runs when a global shift could alter bestScore tie-breaks.
                        if (!hasGlobalScoreShift(preSlotScore, out.bestScore))
                            dirtyDescentSlots[static_cast<std::size_t>(slot)] = 0;
                    }
                }
            }
            if (!sweepChanged || (!disableDirtyDescent && !anyDirtyDescentSlot()) ||
                (disableDirtyDescent && consecutiveUnchanged >= order.size()))
            {
                break;
            }
        }
        lastDescentTeam = out.bestTeam;
        lastDescentFireOrders = out.bestFireOrders;
        lastDescentScore = out.bestScore;
        hasLastDescentState = true;
        if (!stoppedEarly)
        {
            lastDescentVersion = bestTeamVersion;
            std::fill(dirtyDescentSlots.begin(), dirtyDescentSlots.end(), 0);
        }
    }
}
