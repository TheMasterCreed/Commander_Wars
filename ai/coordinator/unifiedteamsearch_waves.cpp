#include "ai/coordinator/unifiedteamsearch_internal.h"

namespace Coordinator
{
    namespace
    {
        constexpr int FORTIFIED_MIN_DEFENSE_STARS = 2;
        constexpr int BREAKTHROUGH_HIGH_PRIO = 2;
        constexpr std::size_t WAVE_MIN_ATTACKERS = 2U;

        struct CondUnloadRec
        {
            int objDist{UNIFIED_UNREACHABLE_COST};
            int destFree{0};
            int safe{0};
            int offFac{0};
            int stars{0};
            int opt{NO_CANDIDATE};
            std::vector<std::pair<int, int>> extraLoads;
            std::vector<std::pair<std::int32_t, std::int32_t>> dropKey;
            std::vector<int> passKey;
        };

        struct SailOptRec
        {
            int dropDist{UNIFIED_UNREACHABLE_COST};
            int safe{0};
            int offFac{0};
            int stars{0};
            int opt{NO_CANDIDATE};
            bool hasAction{false};
        };

        struct FwdRendezvousRec
        {
            int objDist{UNIFIED_UNREACHABLE_COST};
            int safe{0};
            int offFac{0};
            int stars{0};
            int slotTr{NO_UNIT};
            int trWaitOpt{NO_CANDIDATE};
            int slotP{NO_UNIT};
            int loadOpt{NO_CANDIDATE};
        };

        void exploreTransportChainRecursive(
            UnifiedSearchContext & ctx,
            std::vector<std::pair<int, int>> & chainLoads,
            std::vector<std::uint8_t> & inChain,
            std::vector<FwdRendezvousRec> & fwdRecs,
            int slotTr,
            int passKi)
        {
            (void)fwdRecs;
            if (ctx.evaluator.evalCount() >= ctx.maxEvals || ctx.work < ctx.replayTariff)
            {
                return;
            }
            inChain[static_cast<std::size_t>(slotTr)] = 1;
            const auto & trActor = ctx.problem.actors()[static_cast<std::size_t>(slotTr)];
            const int trKi = trActor.knowledgeUnitIndex;
            const TilePoint trWinDrop = ctx.evaluator.transportWinningTarget(trKi, true);
            const auto trTopDrops = ctx.evaluator.transportTopTargets(trKi, true);
            const bool hasDef = ctx.local.defense && trKi >= 0 && trKi < static_cast<int>(ctx.local.units.size());
            std::vector<CondUnloadRec> condUnloadRecs;
            std::vector<SailOptRec> sailRecs;
            std::vector<std::pair<int, int>> nestedLoadOpts;
            const int directLoadedKi = !chainLoads.empty()
                ? ctx.problem.actors()[static_cast<std::size_t>(chainLoads.back().first)].knowledgeUnitIndex
                : passKi;
            const TilePoint trOrigTile = ctx.actorOriginOf(trActor);

            for (int optTr = 0; optTr < static_cast<int>(trActor.candidates.size()); ++optTr)
            {
                const auto & cTr = trActor.candidates[static_cast<std::size_t>(optTr)];
                if (!cTr.plannable || ctx.isDisallowedPartialCapAbandonAt(trActor, cTr))
                {
                    continue;
                }
                if (isTransportLoadBundle(cTr.source.bundle))
                {
                    nestedLoadOpts.emplace_back(optTr, cTr.targetUnitId);
                    continue;
                }
                std::vector<std::pair<int, TilePoint>> reqConds;
                forEachConditionalUnloadPassKi(trActor, cTr, [&](int rKi, TilePoint uTile) {
                    reqConds.emplace_back(rKi, uTile);
                });
                const int safe = ctx.isSafeForBestTeam(cTr, slotTr) ? 1 : 0;
                const int offFac = ctx.isFriendlyFactoryTile(cTr.destination) ? 0 : 1;
                const int stars = hasDef ? ctx.local.defense(trKi, cTr.destination).stars : 0;
                if (!reqConds.empty())
                {
                    if (!ctx.breakthroughDepsMetBest(slotTr, cTr))
                    {
                        continue;
                    }
                    bool includesDirectKi = false;
                    int minMutableReqKi = directLoadedKi;
                    bool anyNoop = false;
                    for (const auto & [rKi, uTile] : reqConds)
                    {
                        if (rKi == directLoadedKi)
                        {
                            includesDirectKi = true;
                        }
                        if (ctx.isNoopSameTurnUnload(trKi, rKi, uTile))
                        {
                            anyNoop = true;
                            break;
                        }
                        if (rKi >= 0 && static_cast<std::size_t>(rKi) < ctx.slotByKi.size())
                        {
                            const int rSlot = ctx.slotByKi[static_cast<std::size_t>(rKi)];
                            if (rSlot >= 0 &&
                                unifiedCanChangeSlot(ctx.problem, ctx.problem.actors()[static_cast<std::size_t>(rSlot)]) &&
                                rKi < minMutableReqKi)
                            {
                                minMutableReqKi = rKi;
                            }
                        }
                    }
                    if (!includesDirectKi || anyNoop || directLoadedKi != minMutableReqKi)
                    {
                        continue;
                    }
                    std::vector<std::pair<int, int>> extraLoads;
                    bool allExtraLoadsFound = true;
                    for (const auto & [rKi, uTile] : reqConds)
                    {
                        (void)uTile;
                        if (rKi == directLoadedKi)
                        {
                            continue;
                        }
                        if (rKi < 0 || static_cast<std::size_t>(rKi) >= ctx.slotByKi.size())
                        {
                            allExtraLoadsFound = false;
                            break;
                        }
                        const int otherSlot = ctx.slotByKi[static_cast<std::size_t>(rKi)];
                        if (otherSlot < 0 || otherSlot == slotTr ||
                            inChain[static_cast<std::size_t>(otherSlot)] != 0)
                        {
                            allExtraLoadsFound = false;
                            break;
                        }
                        const bool dupExtra = std::ranges::any_of(extraLoads, [&](const auto & p) {
                            return p.first == otherSlot;
                        });
                        if (dupExtra)
                        {
                            allExtraLoadsFound = false;
                            break;
                        }
                        const auto & otherAct = ctx.problem.actors()[static_cast<std::size_t>(otherSlot)];
                        if (!unifiedCanChangeSlot(ctx.problem, otherAct))
                        {
                            allExtraLoadsFound = false;
                            break;
                        }
                        int foundLoadOpt = NO_CANDIDATE;
                        const int curOtherOpt = ctx.out.bestTeam[static_cast<std::size_t>(otherSlot)];
                        if (curOtherOpt >= 0 && curOtherOpt < static_cast<int>(otherAct.candidates.size()))
                        {
                            const auto & curC = otherAct.candidates[static_cast<std::size_t>(curOtherOpt)];
                            if (curC.plannable && isTransportLoadBundle(curC.source.bundle) &&
                                curC.targetUnitId == trActor.engineUnitId &&
                                curC.destination == trOrigTile &&
                                !ctx.isDisallowedPartialCapAbandonAt(otherAct, curC))
                            {
                                foundLoadOpt = curOtherOpt;
                            }
                        }
                        if (foundLoadOpt == NO_CANDIDATE)
                        {
                            for (int oOpt = 0; oOpt < static_cast<int>(otherAct.candidates.size()); ++oOpt)
                            {
                                const auto & oC = otherAct.candidates[static_cast<std::size_t>(oOpt)];
                                if (oC.plannable && isTransportLoadBundle(oC.source.bundle) &&
                                    oC.targetUnitId == trActor.engineUnitId &&
                                    oC.destination == trOrigTile &&
                                    !ctx.isDisallowedPartialCapAbandonAt(otherAct, oC))
                                {
                                    foundLoadOpt = oOpt;
                                    break;
                                }
                            }
                        }
                        if (foundLoadOpt == NO_CANDIDATE)
                        {
                            allExtraLoadsFound = false;
                            break;
                        }
                        extraLoads.emplace_back(otherSlot, foundLoadOpt);
                    }
                    if (!allExtraLoadsFound)
                    {
                        continue;
                    }
                    bool hitsProtectedCapper = false;
                    std::vector<std::pair<std::int32_t, std::int32_t>> dropKey;
                    forEachUnloadTile(cTr, [&](TilePoint uTile) {
                        dropKey.emplace_back(uTile.x, uTile.y);
                        const int occDrop = ctx.occupantSlotAt(uTile, slotTr);
                        if (occDrop >= 0 &&
                            ctx.isProtectedPartialCapperAt(
                                ctx.problem.actors()[static_cast<std::size_t>(occDrop)], uTile))
                        {
                            hitsProtectedCapper = true;
                        }
                    });
                    if (hitsProtectedCapper || dropKey.empty())
                    {
                        continue;
                    }
                    std::sort(dropKey.begin(), dropKey.end());
                    std::vector<int> passKey;
                    passKey.reserve(reqConds.size());
                    int objDistSum = 0;
                    int objDistCount = 0;
                    for (const auto & [rKi, uTile] : reqConds)
                    {
                        passKey.push_back(rKi);
                        const int d = (rKi >= 0 && rKi < static_cast<int>(ctx.local.units.size()) &&
                                       ctx.local.units[static_cast<std::size_t>(rKi)].capper)
                            ? ctx.evaluator.unownedPropertyPathDistance(rKi, uTile)
                            : ctx.evaluator.enemyPathDistance(rKi, uTile);
                        if (d < UNIFIED_UNREACHABLE_COST)
                        {
                            objDistSum += d;
                            ++objDistCount;
                        }
                    }
                    std::sort(passKey.begin(), passKey.end());
                    const int objDist = objDistCount > 0 ? (objDistSum / objDistCount) : UNIFIED_UNREACHABLE_COST;
                    const int destFree = ctx.teamIndex.destinationTaken(ctx.out.bestTeam, slotTr, cTr.destination) ? 0 : 1;
                    condUnloadRecs.push_back({objDist, destFree, safe, offFac, stars, optTr,
                                              std::move(extraLoads), std::move(dropKey), std::move(passKey)});
                    continue;
                }
                if (ctx.isDisallowedNoopCondUnload(trActor, cTr) || !ctx.breakthroughDepsMetBest(slotTr, cTr))
                {
                    continue;
                }
                const int dropDist = trWinDrop != INVALID_TILE
                    ? ctx.evaluator.transportPathDistanceToTarget(trKi, cTr.destination, trWinDrop)
                    : ctx.evaluator.transportObjectivePathDistance(trKi, cTr.destination, true);
                const bool hasAction = cTr.targetUnitId != NO_UNIT || cTr.capture.has_value() ||
                    isMultiOrSingleUnloadBundle(cTr.source.bundle) ||
                    isMissileLaunchBundle(cTr.source.bundle);
                sailRecs.push_back({dropDist, safe, offFac, stars, optTr, hasAction});
            }

            if (!condUnloadRecs.empty())
            {
                using DropTupleKey = std::pair<std::vector<std::pair<std::int32_t, std::int32_t>>, std::vector<int>>;
                std::map<DropTupleKey, CondUnloadRec> bestPerTarget;
                for (const auto & rec : condUnloadRecs)
                {
                    const DropTupleKey tKey{rec.dropKey, rec.passKey};
                    auto it = bestPerTarget.find(tKey);
                    if (it == bestPerTarget.end() ||
                        std::tuple{rec.destFree, rec.safe, rec.offFac, rec.stars} >
                            std::tuple{it->second.destFree, it->second.safe, it->second.offFac, it->second.stars})
                    {
                        bestPerTarget[tKey] = rec;
                    }
                }
                std::vector<CondUnloadRec> condSorted;
                condSorted.reserve(bestPerTarget.size());
                for (const auto & [_, rec] : bestPerTarget)
                {
                    condSorted.push_back(rec);
                }
                std::stable_sort(condSorted.begin(), condSorted.end(),
                                 [](const CondUnloadRec & a, const CondUnloadRec & b) {
                                     return std::tuple{-static_cast<int>(a.dropKey.size()), a.objDist, -a.destFree,
                                                       -a.safe, -a.offFac, -a.stars} <
                                            std::tuple{-static_cast<int>(b.dropKey.size()), b.objDist, -b.destFree,
                                                       -b.safe, -b.offFac, -b.stars};
                                 });
                std::vector<std::vector<int>> condTrials;
                std::unordered_set<std::vector<int>, TeamVectorHash> seenCond;
                for (const auto & rec : condSorted)
                {
                    std::vector<std::pair<int, int>> lockedMoves = chainLoads;
                    for (const auto & extra : rec.extraLoads)
                    {
                        lockedMoves.push_back(extra);
                    }
                    lockedMoves.emplace_back(slotTr, rec.opt);
                    std::vector<int> resolvedTeam;
                    if (ctx.resolveDisplacementsForLockedTeam(ctx.out.bestTeam, lockedMoves, resolvedTeam) &&
                        !ctx.isKnownLosingTeam(resolvedTeam) &&
                        seenCond.insert(resolvedTeam).second)
                    {
                        condTrials.push_back(std::move(resolvedTeam));
                    }
                }
                ctx.runParallelCandidates(
                    condTrials.size(), ctx.out.bestScore,
                    [&]() { return ctx.evaluator.evalCount() < ctx.maxEvals && ctx.work >= ctx.replayTariff; },
                    [&](std::vector<int> & buf, std::size_t ci) { buf = condTrials[ci]; },
                    [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                        ReplyPassEvaluation && econEval) {
                        ctx.setBestTeam(trial);
                        ctx.out.bestScore = score;
                        ctx.out.bestFireOrders.clear();
                        ctx.setBestEconEval(std::move(econEval));
                        ++ctx.out.pairImprovements;
                        return true;
                    });
            }

            if (!sailRecs.empty() && ctx.evaluator.evalCount() < ctx.maxEvals && ctx.work >= ctx.replayTariff)
            {
                std::vector<int> sailTryList;
                const auto addSailOpt = [&](int opt) {
                    if (opt != NO_CANDIDATE && std::ranges::find(sailTryList, opt) == sailTryList.end())
                    {
                        sailTryList.push_back(opt);
                    }
                };
                const int curOptTr = ctx.out.bestTeam[static_cast<std::size_t>(slotTr)];
                if (curOptTr >= 0 && curOptTr < static_cast<int>(trActor.candidates.size()))
                {
                    const auto & curCTr = trActor.candidates[static_cast<std::size_t>(curOptTr)];
                    if (curCTr.plannable && !isTransportLoadBundle(curCTr.source.bundle) &&
                        !hasAnyConditionalUnload(trActor, curCTr))
                    {
                        addSailOpt(curOptTr);
                    }
                }
                for (const TilePoint tDrop : trTopDrops)
                {
                    int bestOpt = NO_CANDIDATE;
                    int bestD = UNIFIED_UNREACHABLE_COST;
                    int bestTaken = 1;
                    for (const auto & rec : sailRecs)
                    {
                        const TilePoint dst = trActor.candidates[static_cast<std::size_t>(rec.opt)].destination;
                        const int taken = ctx.teamIndex.destinationTaken(ctx.out.bestTeam, slotTr, dst) ? 1 : 0;
                        const int d = ctx.evaluator.transportPathDistanceToTarget(trKi, dst, tDrop);
                        if (d < bestD || (d == bestD && taken < bestTaken))
                        {
                            bestD = d;
                            bestTaken = taken;
                            bestOpt = rec.opt;
                        }
                    }
                    addSailOpt(bestOpt);
                }
                for (const TilePoint sp : ctx.unownedStrategicProps)
                {
                    int bestOpt = NO_CANDIDATE;
                    std::tuple<int, int, int, int, int> bestKey{std::numeric_limits<int>::max(), 0, 0, 0, 0};
                    for (const auto & rec : sailRecs)
                    {
                        if (rec.hasAction)
                        {
                            continue;
                        }
                        const TilePoint dst = trActor.candidates[static_cast<std::size_t>(rec.opt)].destination;
                        const int d = ctx.evaluator.transportPathDistanceToTarget(trKi, dst, sp);
                        if (d >= UNIFIED_UNREACHABLE_COST)
                        {
                            continue;
                        }
                        const int taken = ctx.teamIndex.destinationTaken(ctx.out.bestTeam, slotTr, dst) ? 1 : 0;
                        const auto key = std::tuple{d, taken, -rec.safe, -rec.offFac, -rec.stars};
                        if (bestOpt == NO_CANDIDATE || key < bestKey)
                        {
                            bestKey = key;
                            bestOpt = rec.opt;
                        }
                    }
                    addSailOpt(bestOpt);
                }
                std::stable_sort(sailRecs.begin(), sailRecs.end(), [](const SailOptRec & a, const SailOptRec & b) {
                    return std::tuple{a.dropDist, -a.safe, -a.offFac, -a.stars, a.opt} <
                           std::tuple{b.dropDist, -b.safe, -b.offFac, -b.stars, b.opt};
                });
                for (const auto & rec : sailRecs)
                {
                    if (rec.hasAction)
                    {
                        addSailOpt(rec.opt);
                        continue;
                    }
                    bool dominated = false;
                    for (const auto & other : sailRecs)
                    {
                        if (other.opt == rec.opt || other.hasAction)
                        {
                            continue;
                        }
                        if (other.dropDist <= rec.dropDist && other.safe >= rec.safe &&
                            other.offFac >= rec.offFac && other.stars >= rec.stars &&
                            (other.dropDist < rec.dropDist || other.safe > rec.safe ||
                             other.offFac > rec.offFac || other.stars > rec.stars))
                        {
                            dominated = true;
                            break;
                        }
                    }
                    if (!dominated)
                    {
                        addSailOpt(rec.opt);
                    }
                }
                std::vector<std::vector<int>> sailTrials;
                std::unordered_set<std::vector<int>, TeamVectorHash> seenSail;
                for (const int optTr : sailTryList)
                {
                    std::vector<std::pair<int, int>> lockedMoves = chainLoads;
                    lockedMoves.emplace_back(slotTr, optTr);
                    std::vector<int> resolvedTeam;
                    if (ctx.resolveDisplacementsForLockedTeam(ctx.out.bestTeam, lockedMoves, resolvedTeam) &&
                        !ctx.isKnownLosingTeam(resolvedTeam) &&
                        seenSail.insert(resolvedTeam).second)
                    {
                        sailTrials.push_back(std::move(resolvedTeam));
                    }
                }
                ctx.runParallelCandidates(
                    sailTrials.size(), ctx.out.bestScore,
                    [&]() { return ctx.evaluator.evalCount() < ctx.maxEvals && ctx.work >= ctx.replayTariff; },
                    [&](std::vector<int> & buf, std::size_t si) { buf = sailTrials[si]; },
                    [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                        ReplyPassEvaluation && econEval) {
                        ctx.setBestTeam(trial);
                        ctx.out.bestScore = score;
                        ctx.out.bestFireOrders.clear();
                        ctx.setBestEconEval(std::move(econEval));
                        ++ctx.out.pairImprovements;
                        return true;
                    });
            }

            for (const auto & [innerLoadOpt, outerEngineId] : nestedLoadOpts)
            {
                if (ctx.evaluator.evalCount() >= ctx.maxEvals || ctx.work < ctx.replayTariff)
                {
                    break;
                }
                const int slotOuter = ctx.findActorSlotByEngineId(outerEngineId);
                if (slotOuter < 0 || inChain[static_cast<std::size_t>(slotOuter)] != 0 ||
                    !unifiedCanChangeSlot(ctx.problem, ctx.problem.actors()[static_cast<std::size_t>(slotOuter)]))
                {
                    continue;
                }
                chainLoads.emplace_back(slotTr, innerLoadOpt);
                exploreTransportChainRecursive(ctx, chainLoads, inChain, fwdRecs, slotOuter, passKi);
                chainLoads.pop_back();
            }
            inChain[static_cast<std::size_t>(slotTr)] = 0;
        }

        std::vector<std::int32_t> canonicalBlockerSet(std::span<const std::int32_t> rawIds)
        {
            std::vector<std::int32_t> ids(rawIds.begin(), rawIds.end());
            std::sort(ids.begin(), ids.end());
            ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
            return ids;
        }

        bool teamKillsAllBlockers(
            const UnifiedSearchContext & ctx,
            const std::vector<int> & teamVec,
            int skipMoverSlot,
            std::span<const std::int32_t> blockerSet,
            std::span<const std::int32_t> reqHps)
        {
            std::vector<std::int64_t> dmg(blockerSet.size(), 0);
            for (std::size_t s = 0; s < ctx.problem.actors().size(); ++s)
            {
                if (static_cast<int>(s) == skipMoverSlot)
                {
                    continue;
                }
                const auto & act = ctx.problem.actors()[s];
                const int ch = teamVec[s];
                if (ch < 0 || ch >= static_cast<int>(act.candidates.size()))
                {
                    continue;
                }
                const auto & c = act.candidates[static_cast<std::size_t>(ch)];
                if (!c.requiredKilledEnemyIds.empty())
                {
                    continue;
                }
                const auto * comp = singleComponentOf(c.source.bundle);
                if (!comp || comp->kind != ComponentKind::Fire || comp->fire.damageSteps <= 0)
                {
                    continue;
                }
                for (std::size_t b = 0; b < blockerSet.size(); ++b)
                {
                    if (c.targetUnitId == blockerSet[b])
                    {
                        dmg[b] += comp->fire.damageSteps;
                        break;
                    }
                }
            }
            for (std::size_t b = 0; b < blockerSet.size(); ++b)
            {
                if (dmg[b] < reqHps[b])
                {
                    return false;
                }
            }
            return true;
        }
    }

    void UnifiedSearchContext::runTransportChainPass()
    {
        if (!evaluator.hasFriendlyTransports() || evaluator.evalCount() >= maxEvals || work < replayTariff)
        {
            return;
        }
        std::vector<std::pair<int, int>> chainLoads;
        std::vector<std::uint8_t> inChain(problem.actors().size(), 0);
        std::vector<FwdRendezvousRec> fwdRecs;
        for (const auto & passenger : problem.actors())
        {
            const int slotP = passenger.canonicalSlot;
            if (!unifiedCanChangeSlot(problem, passenger))
            {
                continue;
            }
            if (evaluator.evalCount() >= maxEvals || work < replayTariff)
            {
                break;
            }
            const int passKi = passenger.knowledgeUnitIndex;
            for (int loadOpt = 0; loadOpt < static_cast<int>(passenger.candidates.size()); ++loadOpt)
            {
                const auto & loadCand = passenger.candidates[static_cast<std::size_t>(loadOpt)];
                if (!loadCand.plannable || !isTransportLoadBundle(loadCand.source.bundle) ||
                    isDisallowedPartialCapAbandonAt(passenger, loadCand))
                {
                    continue;
                }
                const int slotTr = findActorSlotByEngineId(loadCand.targetUnitId);
                if (slotTr < 0 || slotTr == slotP ||
                    !unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(slotTr)]))
                {
                    continue;
                }
                const auto & trActor = problem.actors()[static_cast<std::size_t>(slotTr)];
                if (loadCand.destination != actorOriginOf(trActor))
                {
                    if (loadCand.destination == loadCand.origin)
                    {
                        continue;
                    }
                    const int trKi = trActor.knowledgeUnitIndex;
                    const bool hasDef = local.defense && trKi >= 0 && trKi < static_cast<int>(local.units.size());
                    for (int optTr = 0; optTr < static_cast<int>(trActor.candidates.size()); ++optTr)
                    {
                        const auto & cTr = trActor.candidates[static_cast<std::size_t>(optTr)];
                        if (!cTr.plannable || !cTr.source.bundle.components.empty() ||
                            cTr.destination != loadCand.destination ||
                            isDisallowedPartialCapAbandonAt(trActor, cTr) ||
                            !breakthroughDepsMetBest(slotTr, cTr))
                        {
                            continue;
                        }
                        int objDist = evaluator.transportObjectivePathDistance(trKi, cTr.destination, true);
                        for (const TilePoint sp : unownedStrategicProps)
                        {
                            objDist = std::min(objDist, evaluator.transportPathDistanceToTarget(trKi, cTr.destination, sp));
                        }
                        const int safe = isSafeForBestTeam(cTr, slotTr) ? 1 : 0;
                        const int offFac = isFriendlyFactoryTile(cTr.destination) ? 0 : 1;
                        const int stars = hasDef ? local.defense(trKi, cTr.destination).stars : 0;
                        fwdRecs.push_back({objDist, safe, offFac, stars, slotTr, optTr, slotP, loadOpt});
                        break;
                    }
                    continue;
                }
                inChain[static_cast<std::size_t>(slotP)] = 1;
                chainLoads.clear();
                chainLoads.emplace_back(slotP, loadOpt);
                exploreTransportChainRecursive(*this, chainLoads, inChain, fwdRecs, slotTr, passKi);
                chainLoads.clear();
                inChain[static_cast<std::size_t>(slotP)] = 0;
            }
        }

        if (!fwdRecs.empty() && evaluator.evalCount() < maxEvals && work >= replayTariff)
        {
            std::vector<int> fwdTrSlots;
            for (const auto & rec : fwdRecs)
            {
                if (std::ranges::find(fwdTrSlots, rec.slotTr) == fwdTrSlots.end())
                {
                    fwdTrSlots.push_back(rec.slotTr);
                }
            }
            std::sort(fwdTrSlots.begin(), fwdTrSlots.end());
            for (const int trSlot : fwdTrSlots)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                {
                    break;
                }
                std::vector<FwdRendezvousRec> trFwdRecs;
                for (const auto & rec : fwdRecs)
                {
                    if (rec.slotTr == trSlot)
                    {
                        trFwdRecs.push_back(rec);
                    }
                }
                std::stable_sort(trFwdRecs.begin(), trFwdRecs.end(),
                                 [](const FwdRendezvousRec & a, const FwdRendezvousRec & b) {
                                     return std::tuple{a.objDist, -a.safe, -a.offFac, -a.stars, a.slotP, a.loadOpt} <
                                            std::tuple{b.objDist, -b.safe, -b.offFac, -b.stars, b.slotP, b.loadOpt};
                                 });
                std::vector<std::vector<int>> fwdTrials;
                std::unordered_set<std::vector<int>, TeamVectorHash> seenFwd;
                for (const auto & rec : trFwdRecs)
                {
                    std::vector<std::pair<int, int>> lockedMoves{{rec.slotTr, rec.trWaitOpt}, {rec.slotP, rec.loadOpt}};
                    std::vector<int> resolvedTeam;
                    if (resolveDisplacementsForLockedTeam(out.bestTeam, lockedMoves, resolvedTeam) &&
                        !isKnownLosingTeam(resolvedTeam) &&
                        seenFwd.insert(resolvedTeam).second)
                    {
                        fwdTrials.push_back(std::move(resolvedTeam));
                    }
                }
                // Group co-rendezvous passengers onto the same forward transport tile when capacity permits.
                const int trKi = problem.actors()[static_cast<std::size_t>(trSlot)].knowledgeUnitIndex;
                const int trSlotsAvail = (trKi >= 0 && static_cast<std::size_t>(trKi) < local.units.size())
                    ? std::max(1, local.units[static_cast<std::size_t>(trKi)].loadingPlace -
                                      local.units[static_cast<std::size_t>(trKi)].loadedUnitCount)
                    : 1;
                if (trSlotsAvail >= 2)
                {
                    std::map<std::tuple<int, std::int32_t, std::int32_t>, std::vector<FwdRendezvousRec>> byStopTile;
                    for (const auto & rec : trFwdRecs)
                    {
                        const TilePoint meetTile = problem.actors()[static_cast<std::size_t>(trSlot)]
                            .candidates[static_cast<std::size_t>(rec.trWaitOpt)].destination;
                        byStopTile[{rec.trWaitOpt, meetTile.x, meetTile.y}].push_back(rec);
                    }
                    for (const auto & [stopKey, groupRecs] : byStopTile)
                    {
                        (void)stopKey;
                        if (groupRecs.size() < 2)
                        {
                            continue;
                        }
                        std::vector<std::pair<int, int>> multiLocked;
                        multiLocked.emplace_back(trSlot, groupRecs.front().trWaitOpt);
                        std::vector<int> usedPass;
                        for (const auto & rec : groupRecs)
                        {
                            if (static_cast<int>(usedPass.size()) >= trSlotsAvail)
                            {
                                break;
                            }
                            if (std::ranges::find(usedPass, rec.slotP) == usedPass.end())
                            {
                                usedPass.push_back(rec.slotP);
                                multiLocked.emplace_back(rec.slotP, rec.loadOpt);
                            }
                        }
                        if (usedPass.size() >= 2)
                        {
                            std::vector<int> resolvedTeam;
                            if (resolveDisplacementsForLockedTeam(out.bestTeam, multiLocked, resolvedTeam) &&
                                !isKnownLosingTeam(resolvedTeam) &&
                                seenFwd.insert(resolvedTeam).second)
                            {
                                fwdTrials.push_back(std::move(resolvedTeam));
                            }
                        }
                    }
                }
                runParallelCandidates(
                    fwdTrials.size(), out.bestScore,
                    [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                    [&](std::vector<int> & buf, std::size_t fi) { buf = fwdTrials[fi]; },
                    [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                        ReplyPassEvaluation && econEval) {
                        setBestTeam(trial);
                        out.bestScore = score;
                        out.bestFireOrders.clear();
                        setBestEconEval(std::move(econEval));
                        ++out.pairImprovements;
                        return true;
                    });
            }
        }

        for (const auto & trActor : problem.actors())
        {
            if (evaluator.evalCount() >= maxEvals || work < replayTariff)
            {
                break;
            }
            const int slotTr = trActor.canonicalSlot;
            const int trKi = trActor.knowledgeUnitIndex;
            if (!unifiedCanChangeSlot(problem, trActor) ||
                trKi < 0 || static_cast<std::size_t>(trKi) >= local.units.size())
            {
                continue;
            }
            const auto & trPawn = local.units[static_cast<std::size_t>(trKi)];
            if (!trPawn.transportCapacity || trPawn.loadingPlace <= 0 || trPawn.loadedUnitCount > 0)
            {
                continue;
            }
            const int curOpt = out.bestTeam[static_cast<std::size_t>(slotTr)];
            if (curOpt < 0 || curOpt >= static_cast<int>(trActor.candidates.size()))
            {
                continue;
            }
            const std::vector<int> candidates = shortlistForActor(trActor, slotTr, curOpt);
            std::vector<int> relayOpts;
            relayOpts.reserve(candidates.size());
            for (const int opt : candidates)
            {
                if (opt != curOpt &&
                    !teamIndex.destinationTaken(out.bestTeam, slotTr,
                                                trActor.candidates[static_cast<std::size_t>(opt)].destination))
                {
                    relayOpts.push_back(opt);
                }
            }
            int chosenOpt = curOpt;
            runParallelCandidates(
                relayOpts.size(), out.bestScore,
                [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                [&](std::vector<int> & buf, std::size_t ri) { buf[static_cast<std::size_t>(slotTr)] = relayOpts[ri]; },
                [&](std::size_t ri, const std::vector<int> &, const UnifiedTeamScore & score,
                    ReplyPassEvaluation && econEval) {
                    out.bestScore = score;
                    chosenOpt = relayOpts[ri];
                    out.bestFireOrders.clear();
                    setBestEconEval(std::move(econEval));
                    return true;
                });
            if (chosenOpt != curOpt)
            {
                setBestTeamSlot(slotTr, chosenOpt);
                ++out.pairImprovements;
            }
        }
    }

    void UnifiedSearchContext::runResupplyRendezvousPass()
    {
        if (evaluator.evalCount() >= maxEvals || work < replayTariff)
            return;
        struct SupplierOpt
        {
            int slot{NO_UNIT};
            int opt{NO_CANDIDATE};
            TilePoint dest{INVALID_TILE};
            bool isSingle{false};
            int partnerKi{NO_UNIT};
            TilePoint targetTile{INVALID_TILE};
        };
        std::vector<SupplierOpt> supplierOpts;
        for (const auto & actor : problem.actors())
        {
            const int slotS = actor.canonicalSlot;
            if (!unifiedCanChangeSlot(problem, actor))
                continue;
            for (int optS = 0; optS < static_cast<int>(actor.candidates.size()); ++optS)
            {
                const auto & candS = actor.candidates[static_cast<std::size_t>(optS)];
                if (!candS.plannable || isDisallowedPartialCapAbandonAt(actor, candS) ||
                    !breakthroughDepsMetBest(slotS, candS))
                    continue;
                const auto * comp = singleComponentOf(candS.source.bundle);
                if (comp == nullptr || comp->kind != ComponentKind::Service)
                    continue;
                const auto kind = comp->service.serviceKind;
                if (kind == ServiceActionKind::SupportAll)
                {
                    supplierOpts.push_back({slotS, optS, candS.destination, false, NO_UNIT, INVALID_TILE});
                }
                else if (kind == ServiceActionKind::SupportSingle)
                {
                    supplierOpts.push_back({slotS, optS, candS.destination, true,
                                            comp->service.partnerKnowledgeIndex, comp->service.supportTargetTile});
                }
            }
        }
        if (supplierOpts.empty())
            return;
        // Jointly pair mobile resupply actions with an unmoved ally settling on an adjacent rendezvous tile.
        std::vector<int> trial;
        for (const auto & sup : supplierOpts)
        {
            if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                break;
            if (sup.dest == INVALID_TILE)
                continue;
            for (const auto & recipient : problem.actors())
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                    break;
                const int slotR = recipient.canonicalSlot;
                if (slotR == sup.slot || !unifiedCanChangeSlot(problem, recipient))
                    continue;
                const int rKi = recipient.knowledgeUnitIndex;
                if (sup.isSingle && sup.partnerKi != NO_UNIT && sup.partnerKi != rKi)
                    continue;
                if (rKi < 0 || static_cast<std::size_t>(rKi) >= local.units.size())
                    continue;
                const auto & rp = local.units[static_cast<std::size_t>(rKi)];
                const bool hasFiniteAmmo = rp.maxAmmoByWeapon[0] > 0 || rp.maxAmmoByWeapon[1] > 0;
                const bool needsNow =
                    (rp.maxFuel > 0 && (rp.fuel < rp.maxFuel || rp.dailyFuelCost.value_or(0) > 0)) ||
                    (rp.maxAmmoByWeapon[0] > 0 && rp.ammoByWeapon[0] >= 0 && rp.ammoByWeapon[0] < rp.maxAmmoByWeapon[0]) ||
                    (rp.maxAmmoByWeapon[1] > 0 && rp.ammoByWeapon[1] >= 0 && rp.ammoByWeapon[1] < rp.maxAmmoByWeapon[1]) ||
                    (sup.isSingle && rp.realHp < UNIT_HP_STEPS);
                if (!needsNow && !hasFiniteAmmo)
                    continue;
                for (int optR = 0; optR < static_cast<int>(recipient.candidates.size()); ++optR)
                {
                    if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                        break;
                    const auto & candR = recipient.candidates[static_cast<std::size_t>(optR)];
                    if (!candR.plannable || isTransportLoadBundle(candR.source.bundle) ||
                        isDisallowedPartialCapAbandonAt(recipient, candR) ||
                        !breakthroughDepsMetBest(slotR, candR))
                        continue;
                    if (!needsNow && candR.targetUnitId == NO_UNIT)
                        continue;
                    if (candR.destination == INVALID_TILE || manhattanDistance(candR.destination, sup.dest) != 1)
                        continue;
                    if (sup.isSingle && sup.targetTile != INVALID_TILE && candR.destination != sup.targetTile)
                        continue;
                    if (optR == out.bestTeam[static_cast<std::size_t>(slotR)] &&
                        sup.opt == out.bestTeam[static_cast<std::size_t>(sup.slot)])
                        continue;
                    const std::array<std::pair<int, int>, 2> locked{{{sup.slot, sup.opt}, {slotR, optR}}};
                    if (!resolveDisplacementsForLockedTeam(out.bestTeam, locked, trial))
                        continue;
                    ReplyPassEvaluation econEval;
                    const auto score = evaluator.evaluate(trial, &out.bestScore, &econEval, out.bestFireOrders);
                    if (score.strictlyBetterThan(out.bestScore))
                    {
                        evaluator.commitLastEvalTransportTargets();
                        setBestTeam(trial);
                        out.bestScore = score;
                        setBestEconEval(std::move(econEval));
                        ++out.pairImprovements;
                    }
                }
            }
        }
    }

    void UnifiedSearchContext::runEmbarkVacateDockPass()
    {
        if (!evaluator.hasFriendlyTransports() || evaluator.evalCount() >= maxEvals || work < replayTariff)
        {
            return;
        }
        for (const auto & trActor : problem.actors())
        {
            if (evaluator.evalCount() >= maxEvals || work < replayTariff)
            {
                break;
            }
            const int slotTr = trActor.canonicalSlot;
            const int trKi = trActor.knowledgeUnitIndex;
            if (!unifiedCanChangeSlot(problem, trActor) ||
                trKi < 0 || static_cast<std::size_t>(trKi) >= local.units.size())
            {
                continue;
            }
            const auto & trPawn = local.units[static_cast<std::size_t>(trKi)];
            if (!trPawn.transportCapacity || trPawn.loadingPlace <= 0 || trPawn.loadedUnitCount > 0)
            {
                continue;
            }
            const TilePoint trWinEmbark = evaluator.transportWinningTarget(trKi, false);
            if (trWinEmbark == INVALID_TILE)
            {
                continue;
            }
            const int curTrOpt = out.bestTeam[static_cast<std::size_t>(slotTr)];
            if (curTrOpt >= 0 && curTrOpt < static_cast<int>(trActor.candidates.size()) &&
                trActor.candidates[static_cast<std::size_t>(curTrOpt)].destination == trWinEmbark)
            {
                continue;
            }
            int dockOpt = NO_CANDIDATE;
            for (int optTr = 0; optTr < static_cast<int>(trActor.candidates.size()); ++optTr)
            {
                const auto & cTr = trActor.candidates[static_cast<std::size_t>(optTr)];
                if (!cTr.plannable || isTransportLoadBundle(cTr.source.bundle) ||
                    isMultiOrSingleUnloadBundle(cTr.source.bundle) ||
                    !breakthroughDepsMetBest(slotTr, cTr))
                {
                    continue;
                }
                if (cTr.destination == trWinEmbark)
                {
                    dockOpt = optTr;
                    break;
                }
            }
            if (dockOpt == NO_CANDIDATE)
            {
                continue;
            }
            const int slotBlocker = occupantSlotAt(trWinEmbark, slotTr);
            if (slotBlocker < 0)
            {
                continue;
            }
            const auto & blkActor = problem.actors()[static_cast<std::size_t>(slotBlocker)];
            if (!unifiedCanChangeSlot(problem, blkActor) ||
                isProtectedPartialCapperAt(blkActor, trWinEmbark))
            {
                continue;
            }
            const int blkKi = blkActor.knowledgeUnitIndex;
            const int blkMove = (blkKi >= 0 && static_cast<std::size_t>(blkKi) < local.units.size())
                ? std::max(1, local.units[static_cast<std::size_t>(blkKi)].movement) : 1;
            std::vector<std::tuple<int, int, int, int>> embarkStepOpts;
            for (int optB = 0; optB < static_cast<int>(blkActor.candidates.size()); ++optB)
            {
                const auto & cB = blkActor.candidates[static_cast<std::size_t>(optB)];
                if (!cB.plannable || cB.destination == trWinEmbark ||
                    isTransportLoadBundle(cB.source.bundle) || isMultiOrSingleUnloadBundle(cB.source.bundle) ||
                    isDisallowedPartialCapAbandonAt(blkActor, cB) ||
                    !breakthroughDepsMetBest(slotBlocker, cB))
                {
                    continue;
                }
                if (blkKi < 0)
                {
                    continue;
                }
                const int distBack = turnSteppedState(blkKi, cB.destination, trWinEmbark, false);
                if (distBack > blkMove)
                {
                    continue;
                }
                const int safeRank = isSafeForBestTeam(cB, slotBlocker) ? 0 : 1;
                const int facRank = isFriendlyFactoryTile(cB.destination) ? 1 : 0;
                embarkStepOpts.emplace_back(safeRank, facRank, distBack, optB);
            }
            std::stable_sort(embarkStepOpts.begin(), embarkStepOpts.end());
            std::vector<std::vector<int>> vacateTrials;
            std::unordered_set<std::vector<int>, TeamVectorHash> seenEmbark;
            for (const auto & [sRank, fRank, dBack, optB] : embarkStepOpts)
            {
                (void)sRank;
                (void)fRank;
                (void)dBack;
                const std::array<std::pair<int, int>, 2> lockedMoves{{{slotTr, dockOpt}, {slotBlocker, optB}}};
                std::vector<int> resolvedTeam;
                if (resolveDisplacementsForLockedTeam(out.bestTeam, lockedMoves, resolvedTeam) &&
                    !isKnownLosingTeam(resolvedTeam) &&
                    seenEmbark.insert(resolvedTeam).second)
                {
                    vacateTrials.push_back(std::move(resolvedTeam));
                }
            }
            std::vector<std::vector<int>> generalVacateTrials;
            collectAugmentingVacateTrials(slotTr, dockOpt, slotBlocker, generalVacateTrials);
            for (auto & trial : generalVacateTrials)
            {
                if (seenEmbark.insert(trial).second)
                {
                    vacateTrials.push_back(std::move(trial));
                }
            }
            runParallelCandidates(
                vacateTrials.size(), out.bestScore,
                [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                [&](std::vector<int> & buf, std::size_t vi) { buf = vacateTrials[vi]; },
                [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                    ReplyPassEvaluation && econEval) {
                    setBestTeam(trial);
                    out.bestScore = score;
                    out.bestFireOrders.clear();
                    setBestEconEval(std::move(econEval));
                    ++out.pairImprovements;
                    return true;
                });
        }
    }

    namespace
    {
        struct WaveAttacker
        {
            int slot{0};
            int opt{NO_CANDIDATE};
            TilePoint dest{INVALID_TILE};
            MilliFunds counterCap{0};
            std::int32_t dmgSteps{0};
            bool diesToCounter{false};
            bool offFactory{false};
            bool safe{false};
            MilliFunds exposure{0};
            int liveShooters{0};
            int stars{0};
        };

        struct TargetPriority
        {
            int targetUnitId{NO_UNIT};
            bool capturingOurHq{false};
            MilliFunds stake{0};
            std::int32_t hpSteps{UNIT_HP_STEPS};
        };

        using WaveAssignment = std::vector<std::pair<int, int>>;

        struct AttackerTileOpt
        {
            TilePoint dest{INVALID_TILE};
            std::int32_t dmgSteps{0};
            int opt{NO_CANDIDATE};
            MilliFunds exp{0};
            int shooters{0};
            int stars{0};
        };

        struct WaveTileVariant
        {
            std::int64_t dmgSum{0};
            MilliFunds expSum{0};
            int starsSum{0};
            WaveAssignment assignment;
        };

        bool compareWaveAttackers(const WaveAttacker & a, const WaveAttacker & b)
        {
            const bool aDraws = a.counterCap > 0;
            const bool bDraws = b.counterCap > 0;
            if (aDraws != bDraws)
            {
                return !aDraws;
            }
            if (a.diesToCounter != b.diesToCounter)
            {
                return !a.diesToCounter;
            }
            if (aDraws && bDraws)
            {
                const std::int64_t aEff = static_cast<std::int64_t>(a.dmgSteps) * b.counterCap;
                const std::int64_t bEff = static_cast<std::int64_t>(b.dmgSteps) * a.counterCap;
                if (aEff != bEff)
                {
                    return aEff > bEff;
                }
            }
            if (a.dmgSteps != b.dmgSteps)
            {
                return a.dmgSteps > b.dmgSteps;
            }
            if (a.counterCap != b.counterCap)
            {
                return a.counterCap < b.counterCap;
            }
            return a.slot < b.slot;
        }

        bool isDestinationFreeInTeam(
            const MasterAssignmentProblem & problem, std::span<const int> team, int skipSlot, TilePoint dest)
        {
            for (const auto & other : problem.actors())
            {
                const int s = other.canonicalSlot;
                if (s == skipSlot)
                {
                    continue;
                }
                const auto & oC = other.candidates[static_cast<std::size_t>(team[static_cast<std::size_t>(s)])];
                if (!isTransportLoadBundle(oC.source.bundle) && oC.destination == dest)
                {
                    return false;
                }
            }
            return true;
        }

        void pushUniqueWaveTrial(
            UnifiedSearchContext & ctx,
            std::unordered_set<std::vector<int>, TeamVectorHash> & seenWaveTrials,
            std::vector<std::vector<int>> & waveTrials,
            std::vector<int> && trial)
        {
            if (!ctx.isKnownLosingTeam(trial) &&
                seenWaveTrials.insert(trial).second)
            {
                waveTrials.push_back(std::move(trial));
            }
        }

        bool isFortifiedRetreatTile(const UnifiedSearchContext & ctx, int wKi, TilePoint t)
        {
            if (t == INVALID_TILE)
            {
                return false;
            }
            if (ctx.propertyAt(t) != nullptr)
            {
                return true;
            }
            return ctx.actorDefenseStars(wKi, t) >= FORTIFIED_MIN_DEFENSE_STARS;
        }

        void pushWaveTrialWithCompanion(
            UnifiedSearchContext & ctx,
            std::unordered_set<std::vector<int>, TeamVectorHash> & seenWaveTrials,
            std::vector<std::vector<int>> & waveTrials,
            const std::vector<int> & resolved,
            const WaveAssignment & locked)
        {
            std::vector<int> primaryCopy = resolved;
            pushUniqueWaveTrial(ctx, seenWaveTrials, waveTrials, std::move(primaryCopy));
            std::vector<std::pair<TilePoint, MilliFunds>> vacatedFortOrigins;
            std::vector<std::uint8_t> inLocked(ctx.problem.actors().size(), 0);
            for (const auto & [wSlot, wOpt] : locked)
            {
                if (wSlot < 0 || static_cast<std::size_t>(wSlot) >= ctx.problem.actors().size())
                {
                    continue;
                }
                inLocked[static_cast<std::size_t>(wSlot)] = 1;
                const auto & wAct = ctx.problem.actors()[static_cast<std::size_t>(wSlot)];
                const auto & wCand = wAct.candidates[static_cast<std::size_t>(wOpt)];
                const int wKi = wAct.knowledgeUnitIndex;
                if (wCand.destination == wCand.origin || !isFortifiedRetreatTile(ctx, wKi, wCand.origin))
                {
                    continue;
                }
                const MilliFunds wCost = (wKi >= 0 && wKi < static_cast<int>(ctx.local.units.size()))
                    ? ctx.local.units[static_cast<std::size_t>(wKi)].replacementCost : 0;
                auto it = std::ranges::find_if(vacatedFortOrigins, [&](const auto & p) { return p.first == wCand.origin; });
                if (it == vacatedFortOrigins.end())
                {
                    vacatedFortOrigins.emplace_back(wCand.origin, wCost);
                }
                else if (wCost > it->second)
                {
                    it->second = wCost;
                }
            }
            if (vacatedFortOrigins.empty())
            {
                return;
            }
            const auto vacatedCostAt = [&](TilePoint t) -> MilliFunds {
                for (const auto & [vt, vc] : vacatedFortOrigins)
                {
                    if (vt == t)
                    {
                        return vc;
                    }
                }
                return -1;
            };
            std::vector<int> clearedTeam = resolved;
            bool clearedAny = false;
            for (const int rSlot : ctx.order)
            {
                if (inLocked[static_cast<std::size_t>(rSlot)] != 0)
                {
                    continue;
                }
                const auto & rAct = ctx.problem.actors()[static_cast<std::size_t>(rSlot)];
                if (!unifiedCanChangeSlot(ctx.problem, rAct))
                {
                    continue;
                }
                const int rCurOpt = clearedTeam[static_cast<std::size_t>(rSlot)];
                if (rCurOpt < 0 || rCurOpt >= static_cast<int>(rAct.candidates.size()))
                {
                    continue;
                }
                const auto & rCur = rAct.candidates[static_cast<std::size_t>(rCurOpt)];
                if (isTransportLoadBundle(rCur.source.bundle) || rCur.targetUnitId != NO_UNIT ||
                    rCur.capture.has_value())
                {
                    continue;
                }
                MilliFunds hitVacCost = vacatedCostAt(rCur.destination);
                const bool curIsUnload = isMultiOrSingleUnloadBundle(rCur.source.bundle);
                if (curIsUnload)
                {
                    forEachUnloadTile(rCur, [&](TilePoint uTile) {
                        hitVacCost = std::max(hitVacCost, vacatedCostAt(uTile));
                    });
                }
                if (hitVacCost < 0)
                {
                    continue;
                }
                const int rKi = rAct.knowledgeUnitIndex;
                if (rKi < 0 || rKi >= static_cast<int>(ctx.local.units.size()))
                {
                    continue;
                }
                const auto & rp = ctx.local.units[static_cast<std::size_t>(rKi)];
                const auto [rMinR, rMaxR] = ctx.evaluator.unitRangePublic(rKi);
                (void)rMaxR;
                const bool isRearClogger = rMinR > 1 || !rp.hasNativeWeapon || rp.transportCapacity ||
                    rp.replacementCost < hitVacCost;
                if (!isRearClogger)
                {
                    continue;
                }
                int bestAltOpt = NO_CANDIDATE;
                auto bestAltKey = std::tuple{-1, -1, -1, std::numeric_limits<int>::min(), -1};
                for (int opt = 0; opt < static_cast<int>(rAct.candidates.size()); ++opt)
                {
                    if (opt == rCurOpt)
                    {
                        continue;
                    }
                    const auto & c = rAct.candidates[static_cast<std::size_t>(opt)];
                    if (!c.plannable || isTransportLoadBundle(c.source.bundle) ||
                        ctx.isDisallowedNoopCondUnload(rAct, c) ||
                        ctx.isDisallowedPartialCapAbandonAt(rAct, c) ||
                        !ctx.breakthroughDepsMetBest(rSlot, c))
                    {
                        continue;
                    }
                    if (vacatedCostAt(c.destination) >= 0 ||
                        ctx.occupantSlotInTeam(clearedTeam, c.destination, rSlot) >= 0)
                    {
                        continue;
                    }
                    const bool optIsUnload = isMultiOrSingleUnloadBundle(c.source.bundle);
                    if (optIsUnload)
                    {
                        bool unloadBad = false;
                        forEachUnloadTile(c, [&](TilePoint uT) {
                            if (uT != c.destination &&
                                (vacatedCostAt(uT) >= 0 || ctx.occupantSlotInTeam(clearedTeam, uT, rSlot) >= 0))
                            {
                                unloadBad = true;
                            }
                        });
                        if (unloadBad)
                        {
                            continue;
                        }
                    }
                    else if (!c.source.bundle.components.empty())
                    {
                        continue;
                    }
                    const int keepUnload = (curIsUnload && optIsUnload) ? 1 : 0;
                    const int safe = ctx.isSafeCand(c) ? 1 : 0;
                    const int offFac = ctx.isFriendlyFactoryTile(c.destination) ? 0 : 1;
                    const int eDist = ctx.evaluator.enemyPathDistance(rKi, c.destination);
                    const int stars = ctx.actorDefenseStars(rKi, c.destination);
                    const auto key = std::tuple{keepUnload, safe, offFac, -eDist, stars};
                    if (bestAltOpt == NO_CANDIDATE || key > bestAltKey)
                    {
                        std::vector<int> checkTeam = clearedTeam;
                        checkTeam[static_cast<std::size_t>(rSlot)] = opt;
                        if (!ctx.allowedByPrior(checkTeam))
                        {
                            continue;
                        }
                        bestAltOpt = opt;
                        bestAltKey = key;
                    }
                }
                if (bestAltOpt != NO_CANDIDATE)
                {
                    clearedTeam[static_cast<std::size_t>(rSlot)] = bestAltOpt;
                    clearedAny = true;
                }
            }
            if (clearedAny && ctx.allowedByPrior(clearedTeam))
            {
                pushUniqueWaveTrial(ctx, seenWaveTrials, waveTrials, std::move(clearedTeam));
            }
        }

        void enumWaveTileVariantsDfs(
            const std::vector<std::vector<AttackerTileOpt>> & tilesByMember,
            const std::vector<std::int64_t> & suffixMaxDmg,
            const WaveAssignment & lockedWave,
            std::int64_t minReqDmg,
            std::size_t remBudgetTrials,
            std::size_t idx,
            std::int64_t dmgSum,
            MilliFunds expSum,
            int starsSum,
            std::size_t & visitedTileNodes,
            WaveAssignment & curAssign,
            std::vector<TilePoint> & curDests,
            std::vector<WaveTileVariant> & enumeratedVariants)
        {
            if (++visitedTileNodes > remBudgetTrials || enumeratedVariants.size() >= remBudgetTrials)
            {
                return;
            }
            if (dmgSum + suffixMaxDmg[idx] < minReqDmg)
            {
                return;
            }
            const std::size_t kCount = lockedWave.size();
            if (idx == kCount)
            {
                enumeratedVariants.push_back({dmgSum, expSum, starsSum, curAssign});
                return;
            }
            const int sM = lockedWave[idx].first;
            for (const auto & e : tilesByMember[idx])
            {
                if (visitedTileNodes >= remBudgetTrials || enumeratedVariants.size() >= remBudgetTrials)
                {
                    break;
                }
                if (tileInVec(curDests, e.dest))
                {
                    continue;
                }
                curAssign.emplace_back(sM, e.opt);
                curDests.push_back(e.dest);
                enumWaveTileVariantsDfs(
                    tilesByMember, suffixMaxDmg, lockedWave, minReqDmg, remBudgetTrials,
                    idx + 1, dmgSum + e.dmgSteps, expSum + e.exp, starsSum + e.stars,
                    visitedTileNodes, curAssign, curDests, enumeratedVariants);
                curDests.pop_back();
                curAssign.pop_back();
            }
        }

        void enumWaveDepthCombinationsDfs(
            UnifiedSearchContext & ctx,
            const std::vector<int> & baseTeam,
            const std::vector<std::vector<WaveAssignment>> & perTargetWaveVariants,
            std::size_t targetDepth,
            std::size_t remUnionBudget,
            std::size_t startTarget,
            std::size_t mergedCount,
            std::size_t & unionNodes,
            bool & anyAtDepth,
            WaveAssignment & curUnion,
            std::vector<std::uint8_t> & usedUnionSlots,
            std::vector<TilePoint> & usedUnionDests,
            std::unordered_set<std::vector<int>, TeamVectorHash> & seenWaveTrials,
            std::vector<std::vector<int>> & waveTrials)
        {
            if (++unionNodes > remUnionBudget || waveTrials.size() >= remUnionBudget)
            {
                return;
            }
            if (mergedCount == targetDepth)
            {
                anyAtDepth = true;
                std::vector<int> resolvedUnion;
                if (ctx.resolveDisplacementsForLockedTeam(baseTeam, curUnion, resolvedUnion))
                {
                    pushWaveTrialWithCompanion(ctx, seenWaveTrials, waveTrials, resolvedUnion, curUnion);
                }
                return;
            }
            const std::size_t needMore = targetDepth - mergedCount;
            for (std::size_t ti = startTarget; ti + needMore <= perTargetWaveVariants.size(); ++ti)
            {
                if (unionNodes >= remUnionBudget || waveTrials.size() >= remUnionBudget)
                {
                    break;
                }
                for (const auto & v : perTargetWaveVariants[ti])
                {
                    if (unionNodes >= remUnionBudget || waveTrials.size() >= remUnionBudget)
                    {
                        break;
                    }
                    bool disjoint = true;
                    for (const auto & [s, opt] : v)
                    {
                        if (usedUnionSlots[static_cast<std::size_t>(s)] != 0)
                        {
                            disjoint = false;
                            break;
                        }
                        const TilePoint d = ctx.problem.actors()[static_cast<std::size_t>(s)]
                            .candidates[static_cast<std::size_t>(opt)].destination;
                        if (tileInVec(usedUnionDests, d))
                        {
                            disjoint = false;
                            break;
                        }
                    }
                    if (!disjoint)
                    {
                        continue;
                    }
                    const std::size_t prevUnionSize = curUnion.size();
                    const std::size_t prevDestSize = usedUnionDests.size();
                    for (const auto & [s, opt] : v)
                    {
                        usedUnionSlots[static_cast<std::size_t>(s)] = 1;
                        usedUnionDests.push_back(ctx.problem.actors()[static_cast<std::size_t>(s)]
                            .candidates[static_cast<std::size_t>(opt)].destination);
                        curUnion.emplace_back(s, opt);
                    }
                    enumWaveDepthCombinationsDfs(
                        ctx, baseTeam, perTargetWaveVariants, targetDepth, remUnionBudget,
                        ti + 1, mergedCount + 1, unionNodes, anyAtDepth, curUnion,
                        usedUnionSlots, usedUnionDests, seenWaveTrials, waveTrials);
                    for (std::size_t ui = prevUnionSize; ui < curUnion.size(); ++ui)
                    {
                        usedUnionSlots[static_cast<std::size_t>(curUnion[ui].first)] = 0;
                    }
                    curUnion.resize(prevUnionSize);
                    usedUnionDests.resize(prevDestSize);
                }
            }
        }

        void collectFocusWaveAttackersAndTargets(
            const UnifiedSearchContext & ctx,
            std::map<int, std::vector<WaveAttacker>> & attackersByTarget,
            std::vector<TargetPriority> & targets)
        {
            for (const int slot : ctx.order)
            {
                const auto & member = ctx.problem.actors()[static_cast<std::size_t>(slot)];
                const int ki = member.knowledgeUnitIndex;
                const bool hasKnown = ki >= 0 && ki < static_cast<int>(ctx.knowledge.units().size());
                const int actorHp = hasKnown ? ctx.knowledge.units()[static_cast<std::size_t>(ki)].hpRounded : UNIT_HP_STEPS;
                const MilliFunds actorCost = ki >= 0 && ki < static_cast<int>(ctx.local.units.size())
                    ? ctx.local.units[static_cast<std::size_t>(ki)].replacementCost : 0;
                std::map<int, WaveAttacker> bestOptForTarget;
                for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                {
                    const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                    if (!c.plannable || c.targetUnitId == NO_UNIT)
                    {
                        continue;
                    }
                    const auto * comp = singleComponentOf(c.source.bundle);
                    if (!comp || comp->kind != ComponentKind::Fire)
                    {
                        continue;
                    }
                    const int tgtKi = ctx.teamIndex.findKiByEngineId(c.targetUnitId);
                    const bool tgtCountersRange = tgtKi >= 0 &&
                        static_cast<std::size_t>(tgtKi) < ctx.knowledge.units().size() &&
                        ctx.knowledge.units()[static_cast<std::size_t>(tgtKi)].canCounterOnRangeAttacks;
                    const bool canTakeCounter = comp->fire.counterSteps > 0 &&
                        ((!hasKnown || ctx.knowledge.units()[static_cast<std::size_t>(ki)].minRange <= 1) || tgtCountersRange);
                    const MilliFunds counterBaseCost = actorCost > 0 ? actorCost : c.source.actor.replacementCost;
                    const MilliFunds cCap = canTakeCounter
                        ? bookDamage(counterBaseCost, comp->fire.counterSteps)
                        : 0;
                    const bool dies = canTakeCounter && actorHp > 0 && comp->fire.counterSteps >= actorHp;
                    const bool candOffFactory = !ctx.isFriendlyFactoryTile(c.destination);
                    const bool candSafe = ctx.isSafeCand(c);
                    const MilliFunds candExp = c.source.valuation.valid ? c.source.valuation.continuation.exposure : 0;
                    const int candShooters = ctx.teamIndex.countLiveShooters(c);
                    const int candStars = ctx.actorDefenseStars(ki, c.destination);
                    const WaveAttacker cand{slot, opt, c.destination, cCap, comp->fire.damageSteps, dies,
                                            candOffFactory, candSafe, candExp, candShooters, candStars};
                    auto it = bestOptForTarget.find(c.targetUnitId);
                    if (it == bestOptForTarget.end() ||
                        std::tuple{cand.offFactory, cand.safe, cand.dmgSteps, -cand.counterCap,
                                   cand.exposure, -cand.liveShooters, cand.stars} >
                            std::tuple{it->second.offFactory, it->second.safe,
                                       it->second.dmgSteps, -it->second.counterCap,
                                       it->second.exposure, -it->second.liveShooters, it->second.stars})
                    {
                        bestOptForTarget[c.targetUnitId] = cand;
                    }
                }
                for (const auto & [tgtId, att] : bestOptForTarget)
                {
                    attackersByTarget[tgtId].push_back(att);
                }
            }
            const int waveHorizon = std::max(1, ctx.field.horizonTurns());
            for (const auto & [tgtId, list] : attackersByTarget)
            {
                if (list.size() < WAVE_MIN_ATTACKERS)
                {
                    continue;
                }
                bool capturingOurHq = false;
                MilliFunds stake = 0;
                std::int32_t hp = UNIT_HP_STEPS;
                if (isTerrainTargetId(tgtId))
                {
                    stake = ctx.evaluator.breakableTerrainStake(tgtId);
                    hp = ctx.evaluator.breakableTerrainHpSteps(tgtId);
                    if (stake <= 0)
                    {
                        continue;
                    }
                }
                else
                {
                    const int ki = ctx.teamIndex.findKiByEngineId(tgtId);
                    if (ki >= 0 && ki < static_cast<int>(ctx.local.units.size()) &&
                        ki < static_cast<int>(ctx.knowledge.units().size()))
                    {
                        stake = ctx.local.units[static_cast<std::size_t>(ki)].replacementCost;
                        hp = ctx.knowledge.units()[static_cast<std::size_t>(ki)].hpRounded;
                        if (ctx.knowledge.units()[static_cast<std::size_t>(ki)].capturePoints > 0)
                        {
                            for (const auto & prop : ctx.properties)
                            {
                                if (prop.capturable && prop.capturerIndex == ki && prop.capturePoints > 0)
                                {
                                    const Relation ownerRel = ctx.knowledge.relation(prop.ownerId);
                                    if (prop.objective == ObjectiveKind::Headquarters &&
                                        (prop.ownerId == ctx.knowledge.observerId() || ownerRel == Relation::Allied))
                                    {
                                        capturingOurHq = true;
                                    }
                                    const int colSlot = ctx.field.columnSlotAt({prop.x, prop.y});
                                    if (colSlot != NO_STOCK_COLUMN)
                                    {
                                        const auto col = mirroredColumn(ctx.field.enemyColumn(colSlot));
                                        const MilliFunds swing = incomeSwing(
                                            col.income, waveHorizon, col.ownerBefore, OwnerSign::Enemy);
                                        checkedAdd(stake, swing < 0 ? -swing : swing);
                                    }
                                    break;
                                }
                            }
                        }
                    }
                }
                targets.push_back({tgtId, capturingOurHq, stake, hp});
            }
            std::stable_sort(targets.begin(), targets.end(), [](const TargetPriority & a, const TargetPriority & b) {
                return std::tuple{a.capturingOurHq, a.stake, -a.targetUnitId} >
                       std::tuple{b.capturingOurHq, b.stake, -b.targetUnitId};
            });
            for (auto & [_, list] : attackersByTarget)
            {
                std::stable_sort(list.begin(), list.end(), compareWaveAttackers);
            }
        }

        void buildSingleTargetWave(
            UnifiedSearchContext & ctx,
            const TargetPriority & tp,
            const std::vector<WaveAttacker> & list,
            const std::vector<int> & baseTeam,
            std::unordered_set<std::vector<int>, TeamVectorHash> & seenWaveTrials,
            std::vector<std::vector<int>> & waveTrials,
            std::vector<std::vector<WaveAssignment>> & perTargetWaveVariants)
        {
            ctx.trialBuf.assign(baseTeam.begin(), baseTeam.end());
            WaveAssignment lockedWave;
            std::vector<TilePoint> usedWaveDests;
            std::int64_t cumulativeDmg = 0;
            bool targetAlreadyFocused = true;
            for (const auto & att : list)
            {
                const auto & member = ctx.problem.actors()[static_cast<std::size_t>(att.slot)];
                const int kiM = member.knowledgeUnitIndex;
                int pickedOpt = NO_CANDIDATE;
                std::int32_t pickedDmg = att.dmgSteps;
                TilePoint pickedDest = INVALID_TILE;
                bool displacedThisStep = false;
                std::vector<int> displacedTeam;
                const auto slotInWave = [&](int s) {
                    return std::ranges::any_of(lockedWave, [&](const auto & p) { return p.first == s; });
                };
                const auto & attCand = member.candidates[static_cast<std::size_t>(att.opt)];
                if (!tileInVec(usedWaveDests, att.dest) &&
                    isDestinationFreeInTeam(ctx.problem, ctx.trialBuf, att.slot, att.dest) &&
                    !ctx.isDisallowedPartialCapAbandonAt(member, attCand))
                {
                    pickedOpt = att.opt;
                    pickedDest = att.dest;
                }
                else
                {
                    auto bestAltKey = std::tuple{-1, -1, std::int32_t{-1},
                                                 std::numeric_limits<MilliFunds>::min(),
                                                 std::numeric_limits<int>::min(), -1};
                    for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                    {
                        const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                        if (!c.plannable || c.targetUnitId != tp.targetUnitId ||
                            tileInVec(usedWaveDests, c.destination) ||
                            !isDestinationFreeInTeam(ctx.problem, ctx.trialBuf, att.slot, c.destination) ||
                            ctx.isDisallowedPartialCapAbandonAt(member, c))
                        {
                            continue;
                        }
                        const auto * comp = singleComponentOf(c.source.bundle);
                        if (!comp || comp->kind != ComponentKind::Fire || comp->fire.damageSteps <= 0)
                        {
                            continue;
                        }
                        const int offFac = ctx.isFriendlyFactoryTile(c.destination) ? 0 : 1;
                        const int safe = ctx.isSafeCand(c) ? 1 : 0;
                        const MilliFunds cExp = c.source.valuation.valid ? c.source.valuation.continuation.exposure : 0;
                        const int cShooters = ctx.teamIndex.countLiveShooters(c);
                        const int cStars = ctx.actorDefenseStars(kiM, c.destination);
                        const auto key = std::tuple{offFac, safe, comp->fire.damageSteps, cExp, -cShooters, cStars};
                        if (key > bestAltKey)
                        {
                            bestAltKey = key;
                            pickedOpt = opt;
                            pickedDmg = comp->fire.damageSteps;
                            pickedDest = c.destination;
                        }
                    }
                }
                if (pickedOpt == NO_CANDIDATE && unifiedCanChangeSlot(ctx.problem, member))
                {
                    int bestOccOpt = NO_CANDIDATE;
                    std::int32_t bestOccDmg = 0;
                    TilePoint bestOccDest = INVALID_TILE;
                    auto bestOccKey = std::tuple{-1, -1, std::int32_t{-1},
                                                 std::numeric_limits<MilliFunds>::min(),
                                                 std::numeric_limits<int>::min(), -1};
                    for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
                    {
                        const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                        if (!c.plannable || c.targetUnitId != tp.targetUnitId ||
                            tileInVec(usedWaveDests, c.destination) ||
                            ctx.isDisallowedPartialCapAbandonAt(member, c))
                        {
                            continue;
                        }
                        const auto * comp = singleComponentOf(c.source.bundle);
                        if (!comp || comp->kind != ComponentKind::Fire || comp->fire.damageSteps <= 0)
                        {
                            continue;
                        }
                        bool blockedByWaveOrFixed = false;
                        for (const auto & other : ctx.problem.actors())
                        {
                            const int s = other.canonicalSlot;
                            if (s == att.slot)
                            {
                                continue;
                            }
                            const auto & oC = other.candidates[static_cast<std::size_t>(ctx.trialBuf[static_cast<std::size_t>(s)])];
                            if (!isTransportLoadBundle(oC.source.bundle) && oC.destination == c.destination)
                            {
                                if (slotInWave(s) || !unifiedCanChangeSlot(ctx.problem, other))
                                {
                                    blockedByWaveOrFixed = true;
                                    break;
                                }
                            }
                        }
                        if (blockedByWaveOrFixed)
                        {
                            continue;
                        }
                        const int offFac = ctx.isFriendlyFactoryTile(c.destination) ? 0 : 1;
                        const int safe = ctx.isSafeCand(c) ? 1 : 0;
                        const MilliFunds cExp = c.source.valuation.valid ? c.source.valuation.continuation.exposure : 0;
                        const int cShooters = ctx.teamIndex.countLiveShooters(c);
                        const int cStars = ctx.actorDefenseStars(kiM, c.destination);
                        const auto key = std::tuple{offFac, safe, comp->fire.damageSteps, cExp, -cShooters, cStars};
                        if (key > bestOccKey)
                        {
                            bestOccKey = key;
                            bestOccOpt = opt;
                            bestOccDmg = comp->fire.damageSteps;
                            bestOccDest = c.destination;
                        }
                    }
                    if (bestOccOpt != NO_CANDIDATE)
                    {
                        lockedWave.emplace_back(att.slot, bestOccOpt);
                        if (ctx.resolveDisplacementsForLockedTeam(baseTeam, lockedWave, displacedTeam))
                        {
                            pickedOpt = bestOccOpt;
                            pickedDmg = bestOccDmg;
                            pickedDest = bestOccDest;
                            displacedThisStep = true;
                        }
                        else
                        {
                            lockedWave.pop_back();
                        }
                    }
                }
                if (pickedOpt == NO_CANDIDATE)
                {
                    continue;
                }
                if (displacedThisStep)
                {
                    ctx.trialBuf = std::move(displacedTeam);
                    targetAlreadyFocused = false;
                }
                else
                {
                    if (ctx.trialBuf[static_cast<std::size_t>(att.slot)] != pickedOpt)
                    {
                        targetAlreadyFocused = false;
                    }
                    ctx.trialBuf[static_cast<std::size_t>(att.slot)] = pickedOpt;
                    lockedWave.emplace_back(att.slot, pickedOpt);
                }
                usedWaveDests.push_back(pickedDest);
                cumulativeDmg += pickedDmg;
                if (lockedWave.size() >= WAVE_MIN_ATTACKERS && !targetAlreadyFocused)
                {
                    pushWaveTrialWithCompanion(ctx, seenWaveTrials, waveTrials, ctx.trialBuf, lockedWave);
                }
                if (cumulativeDmg >= tp.hpSteps)
                {
                    break;
                }
            }

            // Also evaluate non-prefix lethal subset when a skipped stronger/indirect attacker saves counter loss.
            if (cumulativeDmg < tp.hpSteps && list.size() > WAVE_MIN_ATTACKERS)
            {
                std::vector<std::pair<std::int32_t, std::size_t>> idxByDmg;
                idxByDmg.reserve(list.size());
                for (std::size_t li = 0; li < list.size(); ++li)
                {
                    idxByDmg.emplace_back(list[li].dmgSteps, li);
                }
                std::stable_sort(idxByDmg.begin(), idxByDmg.end(),
                                 [](const auto & a, const auto & b) {
                                     if (a.first != b.first)
                                     {
                                         return a.first > b.first;
                                     }
                                     return a.second < b.second;
                                 });
                WaveAssignment subsetLocked;
                std::vector<TilePoint> subsetDests;
                std::int64_t subDmg = 0;
                for (const auto & [dVal, li] : idxByDmg)
                {
                    (void)dVal;
                    const auto & att = list[li];
                    if (!tileInVec(subsetDests, att.dest))
                    {
                        subsetLocked.emplace_back(att.slot, att.opt);
                        subsetDests.push_back(att.dest);
                        subDmg += att.dmgSteps;
                        if (subDmg >= tp.hpSteps)
                        {
                            break;
                        }
                    }
                }
                if (subsetLocked.size() >= WAVE_MIN_ATTACKERS && subDmg >= tp.hpSteps)
                {
                    std::vector<int> resolvedSubset;
                    if (ctx.resolveDisplacementsForLockedTeam(baseTeam, subsetLocked, resolvedSubset))
                    {
                        pushWaveTrialWithCompanion(ctx, seenWaveTrials, waveTrials, resolvedSubset, subsetLocked);
                    }
                }
            }

            if (lockedWave.size() >= WAVE_MIN_ATTACKERS)
            {
                const std::size_t kCount = lockedWave.size();
                std::vector<std::vector<AttackerTileOpt>> tilesByMember(kCount);
                std::vector<std::int32_t> maxDmgByMember(kCount, 0);
                for (std::size_t m = 0; m < kCount; ++m)
                {
                    const int sM = lockedWave[m].first;
                    const auto & actM = ctx.problem.actors()[static_cast<std::size_t>(sM)];
                    const int kiM = actM.knowledgeUnitIndex;
                    auto & perTile = tilesByMember[m];
                    for (int opt = 0; opt < static_cast<int>(actM.candidates.size()); ++opt)
                    {
                        const auto & c = actM.candidates[static_cast<std::size_t>(opt)];
                        if (!c.plannable || c.targetUnitId != tp.targetUnitId ||
                            ctx.isDisallowedPartialCapAbandonAt(actM, c))
                        {
                            continue;
                        }
                        const auto * comp = singleComponentOf(c.source.bundle);
                        if (!comp || comp->kind != ComponentKind::Fire || comp->fire.damageSteps <= 0)
                        {
                            continue;
                        }
                        const MilliFunds cExp = c.source.valuation.valid ? c.source.valuation.continuation.exposure : 0;
                        const int cSh = ctx.teamIndex.countLiveShooters(c);
                        const int cSt = ctx.actorDefenseStars(kiM, c.destination);
                        auto it = std::ranges::find_if(perTile, [&](const AttackerTileOpt & e) {
                            return e.dest == c.destination;
                        });
                        if (it == perTile.end())
                        {
                            perTile.push_back({c.destination, comp->fire.damageSteps, opt, cExp, cSh, cSt});
                        }
                        else if (std::tuple{comp->fire.damageSteps, cExp, -cSh, cSt} >
                                 std::tuple{it->dmgSteps, it->exp, -it->shooters, it->stars})
                        {
                            *it = {c.destination, comp->fire.damageSteps, opt, cExp, cSh, cSt};
                        }
                        if (comp->fire.damageSteps > maxDmgByMember[m])
                        {
                            maxDmgByMember[m] = comp->fire.damageSteps;
                        }
                    }
                    std::stable_sort(perTile.begin(), perTile.end(),
                                     [](const AttackerTileOpt & a, const AttackerTileOpt & b) {
                                         return std::tuple{a.dmgSteps, a.exp, -a.shooters, a.stars} >
                                                std::tuple{b.dmgSteps, b.exp, -b.shooters, b.stars};
                                     });
                }
                std::vector<std::int64_t> suffixMaxDmg(kCount + 1, 0);
                for (std::size_t m = kCount; m > 0; --m)
                {
                    suffixMaxDmg[m - 1] = suffixMaxDmg[m] + maxDmgByMember[m - 1];
                }
                const std::int64_t minReqDmg = cumulativeDmg >= tp.hpSteps ? tp.hpSteps : cumulativeDmg;
                const std::size_t remBudgetTrials = static_cast<std::size_t>(std::max<std::int64_t>(
                    0, std::min<std::int64_t>(
                           static_cast<std::int64_t>(ctx.maxEvals) - static_cast<std::int64_t>(ctx.evaluator.evalCount()),
                           ctx.work / std::max<std::int64_t>(1, ctx.replayTariff))));
                std::vector<WaveTileVariant> enumeratedVariants;
                WaveAssignment curAssign;
                curAssign.reserve(kCount);
                std::vector<TilePoint> curDests;
                curDests.reserve(kCount);
                std::size_t visitedTileNodes = 0;
                enumWaveTileVariantsDfs(
                    tilesByMember, suffixMaxDmg, lockedWave, minReqDmg, remBudgetTrials,
                    0, 0, 0, 0, visitedTileNodes, curAssign, curDests, enumeratedVariants);
                // Order strictly by exact (damage, exposure, defense stars) without heuristic heavyInnerAlign pruning.
                std::stable_sort(enumeratedVariants.begin(), enumeratedVariants.end(),
                                 [](const WaveTileVariant & a, const WaveTileVariant & b) {
                                     return std::tuple{a.dmgSum, a.expSum, a.starsSum} >
                                            std::tuple{b.dmgSum, b.expSum, b.starsSum};
                                 });
                struct KeptVariantMeta
                {
                    std::vector<std::pair<std::int32_t, std::int32_t>> sortedDests;
                    std::int64_t dmgSum{0};
                    MilliFunds expSum{0};
                    int starsSum{0};
                };
                std::vector<KeptVariantMeta> keptMeta;
                std::vector<WaveAssignment> targetVariants;
                for (auto & ev : enumeratedVariants)
                {
                    std::vector<std::pair<std::int32_t, std::int32_t>> destKey;
                    destKey.reserve(ev.assignment.size());
                    for (const auto & [ws, wopt] : ev.assignment)
                    {
                        const TilePoint wd = ctx.problem.actors()[static_cast<std::size_t>(ws)]
                            .candidates[static_cast<std::size_t>(wopt)].destination;
                        destKey.emplace_back(wd.x, wd.y);
                    }
                    std::sort(destKey.begin(), destKey.end());
                    const bool dominated = std::ranges::any_of(keptMeta, [&](const KeptVariantMeta & km) {
                        return km.sortedDests == destKey &&
                               km.dmgSum >= ev.dmgSum && km.expSum >= ev.expSum &&
                               km.starsSum >= ev.starsSum;
                    });
                    if (dominated)
                    {
                        continue;
                    }
                    keptMeta.push_back({std::move(destKey), ev.dmgSum, ev.expSum, ev.starsSum});
                    std::vector<int> resolvedWave;
                    if (ctx.resolveDisplacementsForLockedTeam(baseTeam, ev.assignment, resolvedWave))
                    {
                        pushWaveTrialWithCompanion(ctx, seenWaveTrials, waveTrials, resolvedWave, ev.assignment);
                    }
                    targetVariants.push_back(std::move(ev.assignment));
                }
                if (targetVariants.empty())
                {
                    targetVariants.push_back(lockedWave);
                }
                perTargetWaveVariants.push_back(std::move(targetVariants));
            }
        }

        void polishRearSupportAfterWavePass(UnifiedSearchContext & ctx)
        {
            ctx.runTransportChainPass();
            for (const int slot : ctx.order)
            {
                if (ctx.evaluator.evalCount() >= ctx.maxEvals || ctx.work < ctx.replayTariff)
                {
                    break;
                }
                const auto & member = ctx.problem.actors()[static_cast<std::size_t>(slot)];
                if (!unifiedCanChangeSlot(ctx.problem, member))
                {
                    continue;
                }
                const int currentOpt = ctx.out.bestTeam[static_cast<std::size_t>(slot)];
                if (currentOpt < 0 || currentOpt >= static_cast<int>(member.candidates.size()))
                {
                    continue;
                }
                const auto & curCand = member.candidates[static_cast<std::size_t>(currentOpt)];
                if (curCand.targetUnitId != NO_UNIT || curCand.capture.has_value())
                {
                    continue;
                }
                const int ki = member.knowledgeUnitIndex;
                if (ki < 0 || ki >= static_cast<int>(ctx.local.units.size()))
                {
                    continue;
                }
                const auto & up = ctx.local.units[static_cast<std::size_t>(ki)];
                const auto [uMinR, uMaxR] = ctx.evaluator.unitRangePublic(ki);
                (void)uMaxR;
                if (uMinR <= 1 && up.hasNativeWeapon && !up.transportCapacity)
                {
                    continue;
                }
                const std::vector<int> candidates = ctx.shortlistForActor(member, slot, currentOpt);
                std::vector<int> rearOpts;
                rearOpts.reserve(candidates.size());
                for (const int opt : candidates)
                {
                    if (opt != currentOpt)
                    {
                        rearOpts.push_back(opt);
                    }
                }
                int chosenOpt = currentOpt;
                ctx.runParallelCandidates(
                    rearOpts.size(), ctx.out.bestScore,
                    [&]() { return ctx.evaluator.evalCount() < ctx.maxEvals && ctx.work >= ctx.replayTariff; },
                    [&](std::vector<int> & buf, std::size_t ri) { buf[static_cast<std::size_t>(slot)] = rearOpts[ri]; },
                    [&](std::size_t ri, const std::vector<int> &, const UnifiedTeamScore & score,
                        ReplyPassEvaluation && econEval) {
                        ctx.out.bestScore = score;
                        chosenOpt = rearOpts[ri];
                        ctx.out.bestFireOrders.clear();
                        ctx.setBestEconEval(std::move(econEval));
                        return true;
                    });
                if (chosenOpt != currentOpt)
                {
                    ctx.setBestTeamSlot(slot, chosenOpt);
                }
            }
        }
    }

    void UnifiedSearchContext::runFocusFireWavePass()
    {
        const int pairImprovementsBeforeWave = out.pairImprovements;
        if (evaluator.evalCount() >= maxEvals || work < replayTariff)
        {
            return;
        }
        std::map<int, std::vector<WaveAttacker>> attackersByTarget;
        std::vector<TargetPriority> targets;
        collectFocusWaveAttackersAndTargets(*this, attackersByTarget, targets);

        while (evaluator.evalCount() < maxEvals && work >= replayTariff)
        {
            const std::vector<int> baseTeam = out.bestTeam;
            UnifiedTeamScore roundBestScore = out.bestScore;
            std::vector<int> roundBestTeam;
            ReplyPassEvaluation roundBestEconEval;
            bool roundImproved = false;
            std::vector<std::vector<int>> waveTrials;
            std::unordered_set<std::vector<int>, TeamVectorHash> seenWaveTrials;
            std::vector<std::vector<WaveAssignment>> perTargetWaveVariants;

            for (const auto & tp : targets)
            {
                buildSingleTargetWave(*this, tp, attackersByTarget[tp.targetUnitId], baseTeam,
                                      seenWaveTrials, waveTrials, perTargetWaveVariants);
            }

            if (perTargetWaveVariants.size() >= WAVE_MIN_ATTACKERS)
            {
                const std::size_t remUnionBudget = static_cast<std::size_t>(std::max<std::int64_t>(
                    0, std::min<std::int64_t>(
                           static_cast<std::int64_t>(maxEvals) - static_cast<std::int64_t>(evaluator.evalCount()),
                           work / std::max<std::int64_t>(1, replayTariff))));
                std::size_t unionNodes = 0;
                WaveAssignment curUnion;
                std::vector<std::uint8_t> usedUnionSlots(problem.actors().size(), 0);
                std::vector<TilePoint> usedUnionDests;
                for (std::size_t targetDepth = WAVE_MIN_ATTACKERS;
                     targetDepth <= perTargetWaveVariants.size() &&
                     unionNodes < remUnionBudget && waveTrials.size() < remUnionBudget;
                     ++targetDepth)
                {
                    bool anyAtDepth = false;
                    enumWaveDepthCombinationsDfs(
                        *this, baseTeam, perTargetWaveVariants, targetDepth, remUnionBudget,
                        0, 0, unionNodes, anyAtDepth, curUnion, usedUnionSlots, usedUnionDests,
                        seenWaveTrials, waveTrials);
                    if (!anyAtDepth)
                    {
                        break;
                    }
                }
            }

            runParallelCandidates(
                waveTrials.size(), roundBestScore,
                [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                [&](std::vector<int> & buf, std::size_t wi) { buf = waveTrials[wi]; },
                [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                    ReplyPassEvaluation && econEval) {
                    roundBestScore = score;
                    roundBestTeam = trial;
                    roundBestEconEval = std::move(econEval);
                    roundImproved = true;
                    return true;
                });
            if (!roundImproved)
            {
                break;
            }
            setBestTeam(roundBestTeam);
            out.bestScore = roundBestScore;
            out.bestFireOrders.clear();
            setBestEconEval(std::move(roundBestEconEval));
            ++out.pairImprovements;
        }

        if (out.pairImprovements > pairImprovementsBeforeWave)
        {
            polishRearSupportAfterWavePass(*this);
        }
    }

    namespace
    {
        int wallbreakPriorityForCandidate(const UnifiedSearchContext & ctx, const MasterCandidate & c)
        {
            if (c.capture.has_value() || ctx.isEnemyFactoryTile(c.destination))
            {
                return BREAKTHROUGH_HIGH_PRIO;
            }
            if (c.targetUnitId != NO_UNIT)
            {
                return 1;
            }
            return 0;
        }

        struct BreakMover
        {
            int slot{0};
            int opt{NO_CANDIDATE};
            int prio{0};
            MilliFunds val{0};
        };

        struct KillerFireOpt
        {
            int opt{NO_CANDIDATE};
            std::size_t blockerIdx{0};
            std::int32_t dmgSteps{0};
            std::int32_t netGain{0};
            TilePoint dest{INVALID_TILE};
            int offFactory{0};
            int safe{0};
        };

        struct KillerPoolEntry
        {
            int slot{0};
            std::vector<std::int32_t> prevOn;
            std::vector<std::int32_t> maxGainPerBlocker;
            std::int32_t bestGain{0};
            std::vector<KillerFireOpt> opts;
        };

        void searchWallbreakKillersDfs(
            UnifiedSearchContext & ctx,
            std::span<const std::int32_t> blockerSet,
            std::span<const std::int32_t> reqHps,
            const BreakMover & bm,
            const std::vector<KillerPoolEntry> & pool,
            const std::vector<std::vector<std::int64_t>> & suffixTotalGain,
            const std::vector<std::vector<std::pair<std::int32_t, std::size_t>>> & gainsByBlocker,
            std::size_t startIdx,
            const std::vector<std::int64_t> & curDmg,
            std::size_t maxKillers,
            std::vector<std::pair<int, int>> & chosen,
            std::vector<TilePoint> & usedDests,
            std::vector<std::vector<int>> & pendingBatch,
            std::unordered_set<std::vector<int>, TeamVectorHash> & seenWallbreak,
            bool & improvedThisMover)
        {
            if (improvedThisMover || ctx.evaluator.evalCount() >= ctx.maxEvals || ctx.work < ctx.replayTariff)
            {
                return;
            }
            const std::size_t blockerCount = blockerSet.size();
            bool allKilled = true;
            for (std::size_t b = 0; b < blockerCount; ++b)
            {
                if (curDmg[b] < reqHps[b])
                {
                    allKilled = false;
                    break;
                }
            }
            if (allKilled)
            {
                std::vector<std::pair<int, int>> lockedMoves;
                lockedMoves.reserve(chosen.size() + 1);
                lockedMoves.emplace_back(bm.slot, bm.opt);
                for (const auto & p : chosen)
                {
                    lockedMoves.push_back(p);
                }
                std::vector<int> resolvedTeam;
                if (ctx.resolveDisplacementsForLockedTeam(ctx.out.bestTeam, lockedMoves, resolvedTeam) &&
                    teamKillsAllBlockers(ctx, resolvedTeam, bm.slot, blockerSet, reqHps) &&
                    !ctx.isKnownLosingTeam(resolvedTeam) &&
                    seenWallbreak.insert(resolvedTeam).second)
                {
                    pendingBatch.push_back(std::move(resolvedTeam));
                    if (pendingBatch.size() >= UNIFIED_PARALLEL_CHUNK_SIZE &&
                        ctx.runBatchFirstImprovement(pendingBatch))
                    {
                        improvedThisMover = true;
                    }
                }
                return;
            }
            if (chosen.size() >= maxKillers || startIdx >= pool.size())
            {
                return;
            }
            const std::size_t slotsLeft = maxKillers - chosen.size();
            for (std::size_t b = 0; b < blockerCount; ++b)
            {
                if (curDmg[b] >= reqHps[b])
                {
                    continue;
                }
                if (curDmg[b] + suffixTotalGain[startIdx][b] < reqHps[b])
                {
                    return;
                }
                std::int64_t topAdd = 0;
                std::size_t pickedCnt = 0;
                for (const auto & [gVal, pIdx] : gainsByBlocker[b])
                {
                    if (pIdx < startIdx)
                    {
                        continue;
                    }
                    topAdd += gVal;
                    if (++pickedCnt >= slotsLeft)
                    {
                        break;
                    }
                }
                if (curDmg[b] + topAdd < reqHps[b])
                {
                    return;
                }
            }
            std::vector<std::int64_t> nextDmg(blockerCount, 0);
            for (std::size_t idx = startIdx; idx < pool.size(); ++idx)
            {
                if (improvedThisMover || ctx.evaluator.evalCount() >= ctx.maxEvals || ctx.work < ctx.replayTariff)
                {
                    return;
                }
                const auto & entry = pool[idx];
                bool helpsAnyUnkilled = false;
                for (std::size_t b = 0; b < blockerCount; ++b)
                {
                    if (curDmg[b] < reqHps[b] && entry.maxGainPerBlocker[b] > 0)
                    {
                        helpsAnyUnkilled = true;
                        break;
                    }
                }
                if (!helpsAnyUnkilled)
                {
                    continue;
                }
                for (const auto & kfo : entry.opts)
                {
                    if (curDmg[kfo.blockerIdx] >= reqHps[kfo.blockerIdx] || tileInVec(usedDests, kfo.dest))
                    {
                        continue;
                    }
                    for (std::size_t b = 0; b < blockerCount; ++b)
                    {
                        nextDmg[b] = curDmg[b] - entry.prevOn[b];
                    }
                    nextDmg[kfo.blockerIdx] += kfo.dmgSteps;
                    chosen.emplace_back(entry.slot, kfo.opt);
                    usedDests.push_back(kfo.dest);
                    searchWallbreakKillersDfs(
                        ctx, blockerSet, reqHps, bm, pool, suffixTotalGain, gainsByBlocker,
                        idx + 1, nextDmg, maxKillers, chosen, usedDests,
                        pendingBatch, seenWallbreak, improvedThisMover);
                    usedDests.pop_back();
                    chosen.pop_back();
                    if (improvedThisMover || ctx.evaluator.evalCount() >= ctx.maxEvals || ctx.work < ctx.replayTariff)
                    {
                        return;
                    }
                }
            }
        }
    }

    void UnifiedSearchContext::runWallbreakReadyPass()
    {
        for (const int slot : order)
        {
            if (evaluator.evalCount() >= maxEvals || work < replayTariff)
            {
                break;
            }
            const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
            std::vector<int> readyOpts;
            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
            {
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (!c.plannable || c.requiredKilledEnemyIds.empty() ||
                    isDisallowedPartialCapAbandonAt(member, c) ||
                    !breakthroughDepsMetBest(slot, c))
                {
                    continue;
                }
                readyOpts.push_back(opt);
            }
            if (readyOpts.empty())
            {
                continue;
            }
            std::stable_sort(readyOpts.begin(), readyOpts.end(), [&](int a, int b) {
                const auto & ca = member.candidates[static_cast<std::size_t>(a)];
                const auto & cb = member.candidates[static_cast<std::size_t>(b)];
                const int pa = wallbreakPriorityForCandidate(*this, ca);
                const int pb = wallbreakPriorityForCandidate(*this, cb);
                if (pa != pb)
                {
                    return pa > pb;
                }
                return ca.immediateValue.economicValue > cb.immediateValue.economicValue;
            });
            std::vector<std::vector<int>> readyTrials;
            std::unordered_set<std::vector<int>, TeamVectorHash> seenReady;
            for (const int opt : readyOpts)
            {
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                const std::vector<std::int32_t> bSet = canonicalBlockerSet(c.requiredKilledEnemyIds);
                std::vector<std::int32_t> reqHps(bSet.size(), 0);
                for (std::size_t b = 0; b < bSet.size(); ++b)
                {
                    reqHps[b] = targetHpStepsFor(bSet[b]);
                }
                std::vector<int> resolvedTeam;
                const std::array<std::pair<int, int>, 1> lockedOne{{{slot, opt}}};
                if (!teamIndex.destinationTaken(out.bestTeam, slot, c.destination))
                {
                    resolvedTeam = out.bestTeam;
                    resolvedTeam[static_cast<std::size_t>(slot)] = opt;
                    if (!allowedByPrior(resolvedTeam))
                    {
                        continue;
                    }
                }
                else if (!resolveDisplacementsForLockedTeam(out.bestTeam, lockedOne, resolvedTeam) ||
                         !teamKillsAllBlockers(*this, resolvedTeam, slot, bSet, reqHps))
                {
                    continue;
                }
                if (!isKnownLosingTeam(resolvedTeam) &&
                    seenReady.insert(resolvedTeam).second)
                {
                    readyTrials.push_back(std::move(resolvedTeam));
                }
            }
            runBatchFirstImprovement(readyTrials);
        }
    }

    void UnifiedSearchContext::runWallbreakBlockerSetPass(std::span<const std::int32_t> blockerSet)
    {
        const std::size_t blockerCount = blockerSet.size();
        std::vector<std::int32_t> reqHps(blockerCount, 0);
        bool anyStillUnkilled = false;
        for (std::size_t b = 0; b < blockerCount; ++b)
        {
            reqHps[b] = targetHpStepsFor(blockerSet[b]);
            if (teamIndex.totalDmgOn(blockerSet[b]) < reqHps[b])
            {
                anyStillUnkilled = true;
            }
        }
        if (!anyStillUnkilled)
        {
            return;
        }

        std::vector<BreakMover> movers;
        for (const int slot : order)
        {
            const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
            int bestFacOpt = NO_CANDIDATE;
            int bestFacSub = -1;
            MilliFunds bestFacVal = std::numeric_limits<MilliFunds>::min();
            int bestOtherOpt = NO_CANDIDATE;
            int bestOtherPrio = -1;
            MilliFunds bestOtherVal = std::numeric_limits<MilliFunds>::min();
            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
            {
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (!c.plannable || c.requiredKilledEnemyIds.empty() ||
                    isDisallowedPartialCapAbandonAt(member, c) ||
                    canonicalBlockerSet(c.requiredKilledEnemyIds) != std::vector<std::int32_t>(
                        blockerSet.begin(), blockerSet.end()))
                {
                    continue;
                }
                const int occ = occupantSlotAt(c.destination, slot);
                if (occ >= 0 && !unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(occ)]))
                {
                    continue;
                }
                if (isEnemyFactoryTile(c.destination))
                {
                    int sub = 0;
                    if (c.capture.has_value())
                    {
                        sub = BREAKTHROUGH_HIGH_PRIO;
                    }
                    else if (c.targetUnitId != NO_UNIT)
                    {
                        sub = 1;
                    }
                    if (bestFacOpt == NO_CANDIDATE ||
                        std::tuple{sub, c.immediateValue.economicValue} > std::tuple{bestFacSub, bestFacVal})
                    {
                        bestFacOpt = opt;
                        bestFacSub = sub;
                        bestFacVal = c.immediateValue.economicValue;
                    }
                }
                else
                {
                    const int prio = wallbreakPriorityForCandidate(*this, c);
                    if (bestOtherOpt == NO_CANDIDATE ||
                        std::tuple{prio, c.immediateValue.economicValue} > std::tuple{bestOtherPrio, bestOtherVal})
                    {
                        bestOtherOpt = opt;
                        bestOtherPrio = prio;
                        bestOtherVal = c.immediateValue.economicValue;
                    }
                }
            }
            if (bestFacOpt != NO_CANDIDATE)
            {
                movers.push_back({slot, bestFacOpt, BREAKTHROUGH_HIGH_PRIO, bestFacVal});
            }
            if (bestOtherOpt != NO_CANDIDATE)
            {
                movers.push_back({slot, bestOtherOpt, bestOtherPrio, bestOtherVal});
            }
        }
        if (movers.empty())
        {
            return;
        }
        std::stable_sort(movers.begin(), movers.end(), [](const BreakMover & a, const BreakMover & b) {
            return std::tuple{a.prio, a.val} > std::tuple{b.prio, b.val};
        });

        for (const BreakMover & bm : movers)
        {
            if (evaluator.evalCount() >= maxEvals || work < replayTariff)
            {
                break;
            }
            const auto & breakCand = problem.actors()[static_cast<std::size_t>(bm.slot)]
                .candidates[static_cast<std::size_t>(bm.opt)];
            std::vector<std::int64_t> baseDmg(blockerCount, 0);
            for (std::size_t b = 0; b < blockerCount; ++b)
            {
                baseDmg[b] = teamIndex.totalDmgOn(blockerSet[b], bm.slot);
            }
            std::vector<KillerPoolEntry> pool;
            for (const int attSlot : order)
            {
                if (attSlot == bm.slot)
                {
                    continue;
                }
                const auto & attMember = problem.actors()[static_cast<std::size_t>(attSlot)];
                if (!unifiedCanChangeSlot(problem, attMember))
                {
                    continue;
                }
                const int curOpt = out.bestTeam[static_cast<std::size_t>(attSlot)];
                std::vector<std::int32_t> prevOn(blockerCount, 0);
                if (curOpt >= 0 && curOpt < static_cast<int>(attMember.candidates.size()))
                {
                    const auto & curC = attMember.candidates[static_cast<std::size_t>(curOpt)];
                    if (curC.capture.has_value())
                    {
                        continue;
                    }
                    if (const auto * comp = singleComponentOf(curC.source.bundle);
                        comp && comp->kind == ComponentKind::Fire)
                    {
                        for (std::size_t b = 0; b < blockerCount; ++b)
                        {
                            if (curC.targetUnitId == blockerSet[b])
                            {
                                prevOn[b] = comp->fire.damageSteps;
                                break;
                            }
                        }
                    }
                }
                std::map<std::tuple<std::size_t, std::int32_t, std::int32_t>, KillerFireOpt> byBlockerDest;
                for (int opt = 0; opt < static_cast<int>(attMember.candidates.size()); ++opt)
                {
                    if (opt == curOpt)
                    {
                        continue;
                    }
                    const auto & c = attMember.candidates[static_cast<std::size_t>(opt)];
                    if (!c.plannable || !c.requiredKilledEnemyIds.empty() ||
                        isDisallowedPartialCapAbandonAt(attMember, c) ||
                        c.destination == breakCand.destination)
                    {
                        continue;
                    }
                    std::size_t bIdx = blockerCount;
                    for (std::size_t b = 0; b < blockerCount; ++b)
                    {
                        if (c.targetUnitId == blockerSet[b])
                        {
                            bIdx = b;
                            break;
                        }
                    }
                    if (bIdx == blockerCount)
                    {
                        continue;
                    }
                    const auto * comp = singleComponentOf(c.source.bundle);
                    if (!comp || comp->kind != ComponentKind::Fire || comp->fire.damageSteps <= prevOn[bIdx])
                    {
                        continue;
                    }
                    const int offFac = isFriendlyFactoryTile(c.destination) ? 0 : 1;
                    const int safe = isSafeCand(c) ? 1 : 0;
                    const std::int32_t gain = comp->fire.damageSteps - prevOn[bIdx];
                    const KillerFireOpt kfo{opt, bIdx, comp->fire.damageSteps, gain, c.destination, offFac, safe};
                    const auto dKey = std::tuple{bIdx, c.destination.x, c.destination.y};
                    auto it = byBlockerDest.find(dKey);
                    if (it == byBlockerDest.end() ||
                        std::tuple{kfo.netGain, kfo.offFactory, kfo.safe} >
                            std::tuple{it->second.netGain, it->second.offFactory, it->second.safe})
                    {
                        byBlockerDest[dKey] = kfo;
                    }
                }
                if (byBlockerDest.empty())
                {
                    continue;
                }
                KillerPoolEntry entry;
                entry.slot = attSlot;
                entry.prevOn = std::move(prevOn);
                entry.maxGainPerBlocker.assign(blockerCount, 0);
                for (const auto & [_, kfo] : byBlockerDest)
                {
                    entry.opts.push_back(kfo);
                    entry.maxGainPerBlocker[kfo.blockerIdx] =
                        std::max(entry.maxGainPerBlocker[kfo.blockerIdx], kfo.netGain);
                    entry.bestGain = std::max(entry.bestGain, kfo.netGain);
                }
                std::stable_sort(entry.opts.begin(), entry.opts.end(),
                                 [](const KillerFireOpt & a, const KillerFireOpt & b) {
                                     return std::tuple{a.netGain, a.offFactory, a.safe} >
                                            std::tuple{b.netGain, b.offFactory, b.safe};
                                 });
                if (entry.bestGain > 0)
                {
                    pool.push_back(std::move(entry));
                }
            }
            if (pool.empty())
            {
                continue;
            }
            std::stable_sort(pool.begin(), pool.end(),
                             [](const KillerPoolEntry & a, const KillerPoolEntry & b) {
                                 return a.bestGain > b.bestGain;
                             });

            std::vector<std::vector<std::int64_t>> suffixTotalGain(
                pool.size() + 1, std::vector<std::int64_t>(blockerCount, 0));
            for (std::size_t idx = pool.size(); idx-- > 0;)
            {
                for (std::size_t b = 0; b < blockerCount; ++b)
                {
                    suffixTotalGain[idx][b] = suffixTotalGain[idx + 1][b] + pool[idx].maxGainPerBlocker[b];
                }
            }
            std::vector<std::vector<std::pair<std::int32_t, std::size_t>>> gainsByBlocker(blockerCount);
            for (std::size_t b = 0; b < blockerCount; ++b)
            {
                gainsByBlocker[b].reserve(pool.size());
                for (std::size_t idx = 0; idx < pool.size(); ++idx)
                {
                    if (pool[idx].maxGainPerBlocker[b] > 0)
                    {
                        gainsByBlocker[b].emplace_back(pool[idx].maxGainPerBlocker[b], idx);
                    }
                }
                std::stable_sort(gainsByBlocker[b].begin(), gainsByBlocker[b].end(),
                                 [](const auto & a, const auto & bPair) { return a.first > bPair.first; });
            }

            std::vector<std::pair<int, int>> chosen;
            std::vector<TilePoint> usedDests;
            usedDests.push_back(breakCand.destination);
            std::vector<std::vector<int>> pendingBatch;
            pendingBatch.reserve(UNIFIED_PARALLEL_CHUNK_SIZE);
            std::unordered_set<std::vector<int>, TeamVectorHash> seenWallbreak;
            bool improvedThisMover = false;
            for (std::size_t kCount = 1;
                 kCount <= pool.size() && !improvedThisMover &&
                 evaluator.evalCount() < maxEvals && work >= replayTariff;
                 ++kCount)
            {
                searchWallbreakKillersDfs(
                    *this, blockerSet, reqHps, bm, pool, suffixTotalGain, gainsByBlocker,
                    0, baseDmg, kCount, chosen, usedDests, pendingBatch, seenWallbreak, improvedThisMover);
                if (!improvedThisMover && runBatchFirstImprovement(pendingBatch))
                {
                    improvedThisMover = true;
                }
            }
            if (improvedThisMover)
            {
                break;
            }
        }
    }

    void UnifiedSearchContext::runWallbreakRoleSwapPass()
    {
        for (const int slotF : order)
        {
            if (evaluator.evalCount() >= maxEvals || work < replayTariff)
            {
                break;
            }
            const auto & actorF = problem.actors()[static_cast<std::size_t>(slotF)];
            const int curOptF = out.bestTeam[static_cast<std::size_t>(slotF)];
            const auto & candF = actorF.candidates[static_cast<std::size_t>(curOptF)];
            if (candF.requiredKilledEnemyIds.empty())
            {
                continue;
            }
            const std::vector<std::int32_t> sortedReqF = canonicalBlockerSet(candF.requiredKilledEnemyIds);
            std::vector<std::int32_t> reqHpsF(sortedReqF.size(), 0);
            for (std::size_t b = 0; b < sortedReqF.size(); ++b)
            {
                reqHpsF[b] = targetHpStepsFor(sortedReqF[b]);
            }
            bool swappedF = false;
            for (const std::int32_t reqId : sortedReqF)
            {
                if (swappedF || evaluator.evalCount() >= maxEvals || work < replayTariff)
                {
                    break;
                }
                const std::int32_t reqHp = targetHpStepsFor(reqId);
                std::vector<int> killerSlots;
                std::int64_t totalDmgOnReq = 0;
                for (const int s : order)
                {
                    if (s == slotF)
                    {
                        continue;
                    }
                    const auto & a = problem.actors()[static_cast<std::size_t>(s)];
                    const auto & c = a.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(s)])];
                    if (c.targetUnitId != reqId || !c.requiredKilledEnemyIds.empty())
                    {
                        continue;
                    }
                    if (const auto * comp = singleComponentOf(c.source.bundle);
                        comp && comp->kind == ComponentKind::Fire && comp->fire.damageSteps > 0)
                    {
                        killerSlots.push_back(s);
                        totalDmgOnReq += comp->fire.damageSteps;
                    }
                }
                for (const int slotK : killerSlots)
                {
                    if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                    {
                        break;
                    }
                    const auto & actorK = problem.actors()[static_cast<std::size_t>(slotK)];
                    const int curOptK = out.bestTeam[static_cast<std::size_t>(slotK)];
                    const auto & candK = actorK.candidates[static_cast<std::size_t>(curOptK)];
                    const auto * compK = singleComponentOf(candK.source.bundle);
                    const std::int32_t dmgK = (compK && compK->kind == ComponentKind::Fire) ? compK->fire.damageSteps : 0;
                    const std::int64_t otherDmgOnReq = totalDmgOnReq - dmgK;

                    int swapOptK = NO_CANDIDATE;
                    MilliFunds bestValK = std::numeric_limits<MilliFunds>::min();
                    for (int optK = 0; optK < static_cast<int>(actorK.candidates.size()); ++optK)
                    {
                        const auto & cK = actorK.candidates[static_cast<std::size_t>(optK)];
                        if (!cK.plannable || cK.requiredKilledEnemyIds.empty() ||
                            isDisallowedPartialCapAbandonAt(actorK, cK) ||
                            canonicalBlockerSet(cK.requiredKilledEnemyIds) != sortedReqF ||
                            cK.destination != candF.destination)
                        {
                            continue;
                        }
                        if (candF.targetUnitId != NO_UNIT && cK.targetUnitId != candF.targetUnitId)
                        {
                            continue;
                        }
                        if (candF.capture.has_value() != cK.capture.has_value())
                        {
                            continue;
                        }
                        if (swapOptK == NO_CANDIDATE || cK.immediateValue.economicValue > bestValK)
                        {
                            swapOptK = optK;
                            bestValK = cK.immediateValue.economicValue;
                        }
                    }
                    if (swapOptK == NO_CANDIDATE)
                    {
                        continue;
                    }

                    int swapOptF = NO_CANDIDATE;
                    auto bestKeyF = std::tuple{-1, -1, -1, std::int32_t{-1}, std::numeric_limits<MilliFunds>::min()};
                    for (int optF = 0; optF < static_cast<int>(actorF.candidates.size()); ++optF)
                    {
                        const auto & cF = actorF.candidates[static_cast<std::size_t>(optF)];
                        if (!cF.plannable || cF.targetUnitId != reqId || !cF.requiredKilledEnemyIds.empty() ||
                            isDisallowedPartialCapAbandonAt(actorF, cF) || cF.destination == candF.destination)
                        {
                            continue;
                        }
                        const bool onKDest = cF.destination == candK.destination;
                        const bool directFree = onKDest || !teamIndex.destinationTaken(out.bestTeam, slotF, cF.destination);
                        if (!directFree)
                        {
                            const int occF = occupantSlotAt(cF.destination, slotF);
                            if (occF >= 0 && !unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(occF)]))
                            {
                                continue;
                            }
                        }
                        const auto * compF = singleComponentOf(cF.source.bundle);
                        if (!compF || compF->kind != ComponentKind::Fire || otherDmgOnReq + compF->fire.damageSteps < reqHp)
                        {
                            continue;
                        }
                        const int safeF = isSafeForBestTeam(cF, slotF) ? 1 : 0;
                        const auto key = std::tuple{
                            directFree ? 1 : 0, safeF, onKDest ? 1 : 0,
                            compF->fire.damageSteps, cF.immediateValue.economicValue};
                        if (swapOptF == NO_CANDIDATE || key > bestKeyF)
                        {
                            swapOptF = optF;
                            bestKeyF = key;
                        }
                    }
                    if (swapOptF == NO_CANDIDATE)
                    {
                        continue;
                    }
                    const std::array<std::pair<int, int>, 2> lockedSwap{{{slotK, swapOptK}, {slotF, swapOptF}}};
                    std::vector<int> resolvedTeam;
                    if (!resolveDisplacementsForLockedTeam(out.bestTeam, lockedSwap, resolvedTeam) ||
                        !teamKillsAllBlockers(*this, resolvedTeam, slotK, sortedReqF, reqHpsF))
                    {
                        continue;
                    }
                    if (isKnownLosingTeam(resolvedTeam))
                    {
                        continue;
                    }
                    const std::vector<CombatFireOrder> trialOrders = evaluator.buildDefaultFireOrders(resolvedTeam);
                    ReplyPassEvaluation econEval;
                    const std::uint64_t evalPrimaryEpoch = evaluator.primaryStateEpoch();
                    const std::uint64_t evalTieBreakEpoch = evaluator.tieBreakStateEpoch();
                    const auto score = evaluator.evaluate(resolvedTeam, &out.bestScore, &econEval, trialOrders);
                    if (score.strictlyBetterThan(out.bestScore))
                    {
                        evaluator.commitLastEvalTransportTargets();
                        syncLosingTeamsCache();
                        setBestTeam(resolvedTeam);
                        out.bestScore = score;
                        out.bestFireOrders = trialOrders;
                        setBestEconEval(std::move(econEval));
                        ++out.pairImprovements;
                        swappedF = true;
                        break;
                    }
                    recordLosingTeam(resolvedTeam, evalPrimaryEpoch, evalTieBreakEpoch, score, out.bestScore);
                }
            }
        }
    }

    void UnifiedSearchContext::runWallbreakPass()
    {
        if (evaluator.evalCount() >= maxEvals || work < replayTariff)
        {
            return;
        }
        // Case A: movers whose required kills are already satisfied.
        runWallbreakReadyPass();

        // Case B: general B blockers + K killers + D ally displacements.
        std::vector<std::vector<std::int32_t>> pendingBlockerSets;
        for (const int slot : order)
        {
            const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
            for (const auto & c : member.candidates)
            {
                if (!c.plannable || c.requiredKilledEnemyIds.empty())
                {
                    continue;
                }
                const std::vector<std::int32_t> bSet = canonicalBlockerSet(c.requiredKilledEnemyIds);
                const bool anyUnkilled = std::ranges::any_of(bSet, [&](std::int32_t reqId) {
                    return teamIndex.totalDmgOn(reqId) < targetHpStepsFor(reqId);
                });
                if (anyUnkilled && std::ranges::find(pendingBlockerSets, bSet) == pendingBlockerSets.end())
                {
                    pendingBlockerSets.push_back(bSet);
                }
            }
        }
        for (const auto & blockerSet : pendingBlockerSets)
        {
            if (evaluator.evalCount() >= maxEvals || work < replayTariff)
            {
                break;
            }
            runWallbreakBlockerSetPass(blockerSet);
        }

        // Case C: wallbreak killer <-> breach-follower role-swap.
        runWallbreakRoleSwapPass();
    }

    void UnifiedSearchContext::polishSameTileWaitCandidates(bool allowUnloadAndMissile, bool testFireOrders)
    {
        if (work < replayTariff)
        {
            return;
        }
        for (const int slot : order)
        {
            if (work < replayTariff)
            {
                break;
            }
            const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
            const int curOpt = out.bestTeam[static_cast<std::size_t>(slot)];
            if (curOpt < 0 || curOpt >= static_cast<int>(member.candidates.size()))
            {
                continue;
            }
            const auto & curCand = member.candidates[static_cast<std::size_t>(curOpt)];
            const auto * curComp = singleComponentOf(curCand.source.bundle);
            if (curCand.capture.has_value() || curCand.targetUnitId != NO_UNIT ||
                isMultiOrSingleUnloadBundle(curCand.source.bundle) ||
                (curComp != nullptr && (curComp->kind == ComponentKind::Fire || curComp->kind == ComponentKind::Service)))
            {
                continue;
            }
            std::vector<int> sameTileOpts;
            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
            {
                if (opt == curOpt)
                {
                    continue;
                }
                const auto & c = member.candidates[static_cast<std::size_t>(opt)];
                if (!c.plannable || c.destination != curCand.destination ||
                    !breakthroughDepsMetBest(slot, c))
                {
                    continue;
                }
                if (isTransportLoadBundle(c.source.bundle))
                {
                    if (canLoadOntoTransportAt(out.bestTeam, c))
                    {
                        sameTileOpts.push_back(opt);
                    }
                    continue;
                }
                const auto * comp = singleComponentOf(c.source.bundle);
                const bool isFire = comp != nullptr && comp->kind == ComponentKind::Fire;
                const bool isCap = c.capture.has_value();
                const bool isMissile = allowUnloadAndMissile && isMissileLaunchBundle(c.source.bundle);
                bool isLegalUnload = false;
                if (allowUnloadAndMissile && isMultiOrSingleUnloadBundle(c.source.bundle))
                {
                    bool hasAnyDrop = false;
                    bool allFree = true;
                    forEachUnloadTile(c, [&](TilePoint uTile) {
                        hasAnyDrop = true;
                        if (uTile != c.destination && teamIndex.destinationTaken(out.bestTeam, slot, uTile))
                        {
                            allFree = false;
                        }
                    });
                    isLegalUnload = hasAnyDrop && allFree &&
                        areConditionalUnloadPassengersLoaded(member, c, out.bestTeam);
                }
                if (!isCap && !isFire && !isLegalUnload && !isMissile)
                {
                    continue;
                }
                sameTileOpts.push_back(opt);
            }
            if (sameTileOpts.empty())
            {
                continue;
            }
            if (!testFireOrders)
            {
                int chosenOpt = curOpt;
                runParallelCandidates(
                    sameTileOpts.size(), out.bestScore,
                    [&]() { return work >= replayTariff; },
                    [&](std::vector<int> & buf, std::size_t si) { buf[static_cast<std::size_t>(slot)] = sameTileOpts[si]; },
                    [&](std::size_t si, const std::vector<int> &, const UnifiedTeamScore & score,
                        ReplyPassEvaluation && econEval) {
                        out.bestScore = score;
                        chosenOpt = sameTileOpts[si];
                        out.bestFireOrders.clear();
                        setBestEconEval(std::move(econEval));
                        return true;
                    });
                if (chosenOpt != curOpt)
                {
                    setBestTeamSlot(slot, chosenOpt);
                }
            }
            else
            {
                for (const int opt : sameTileOpts)
                {
                    if (work < replayTariff)
                    {
                        break;
                    }
                    trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                    trialBuf[static_cast<std::size_t>(slot)] = opt;
                    if (!allowedByPrior(trialBuf))
                    {
                        continue;
                    }
                    const auto trialOrders = evaluator.buildDefaultFireOrders(trialBuf);
                    std::vector<CombatFireOrder> preservedOrders;
                    if (!out.bestFireOrders.empty())
                    {
                        preservedOrders = out.bestFireOrders;
                        for (const auto & edge : trialOrders)
                        {
                            if ((edge.first == member.engineUnitId || edge.second == member.engineUnitId) &&
                                std::ranges::find(preservedOrders, edge) == preservedOrders.end())
                            {
                                preservedOrders.push_back(edge);
                            }
                        }
                    }
                    const std::array<const std::vector<CombatFireOrder> *, 2> orderVariants{
                        &trialOrders,
                        (!preservedOrders.empty() && preservedOrders != trialOrders) ? &preservedOrders : nullptr};
                    for (const std::vector<CombatFireOrder> * pOrders : orderVariants)
                    {
                        if (pOrders == nullptr || work < replayTariff)
                        {
                            continue;
                        }
                        ReplyPassEvaluation econEval;
                        const auto score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval, *pOrders);
                        if (score.strictlyBetterThan(out.bestScore))
                        {
                            evaluator.commitLastEvalTransportTargets();
                            setBestTeam(trialBuf);
                            out.bestFireOrders = *pOrders;
                            out.bestScore = score;
                            setBestEconEval(std::move(econEval));
                        }
                    }
                }
            }
        }
    }

    void UnifiedSearchContext::runSameTargetFireTileSwapPass()
    {
        if (work < replayTariff)
        {
            return;
        }
        std::map<int, std::vector<int>> shootersByTarget;
        for (const int slot : order)
        {
            const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
            const int curOpt = out.bestTeam[static_cast<std::size_t>(slot)];
            const auto & curCand = member.candidates[static_cast<std::size_t>(curOpt)];
            if (curCand.targetUnitId != NO_UNIT)
            {
                shootersByTarget[curCand.targetUnitId].push_back(slot);
            }
        }
        for (const auto & [tgtId, shooterSlots] : shootersByTarget)
        {
            if (shooterSlots.size() < WAVE_MIN_ATTACKERS)
            {
                continue;
            }
            for (std::size_t i = 0; i < shooterSlots.size() && work >= replayTariff; ++i)
            {
                for (std::size_t j = i + 1; j < shooterSlots.size() && work >= replayTariff; ++j)
                {
                    const int slotA = shooterSlots[i];
                    const int slotB = shooterSlots[j];
                    const auto & actorA = problem.actors()[static_cast<std::size_t>(slotA)];
                    const auto & actorB = problem.actors()[static_cast<std::size_t>(slotB)];
                    const TilePoint destA = actorA.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotA)])].destination;
                    const TilePoint destB = actorB.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotB)])].destination;
                    if (destA == destB)
                    {
                        continue;
                    }
                    int swapOptA = NO_CANDIDATE;
                    int swapOptB = NO_CANDIDATE;
                    for (int opt = 0; opt < static_cast<int>(actorA.candidates.size()); ++opt)
                    {
                        const auto & c = actorA.candidates[static_cast<std::size_t>(opt)];
                        if (c.plannable && c.targetUnitId == tgtId && c.destination == destB)
                        {
                            swapOptA = opt;
                            break;
                        }
                    }
                    for (int opt = 0; opt < static_cast<int>(actorB.candidates.size()); ++opt)
                    {
                        const auto & c = actorB.candidates[static_cast<std::size_t>(opt)];
                        if (c.plannable && c.targetUnitId == tgtId && c.destination == destA)
                        {
                            swapOptB = opt;
                            break;
                        }
                    }
                    if (swapOptA == NO_CANDIDATE || swapOptB == NO_CANDIDATE)
                    {
                        continue;
                    }
                    trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                    trialBuf[static_cast<std::size_t>(slotA)] = swapOptA;
                    trialBuf[static_cast<std::size_t>(slotB)] = swapOptB;
                    if (!allowedByPrior(trialBuf))
                    {
                        continue;
                    }
                    const std::vector<CombatFireOrder> trialDefOrders = evaluator.buildDefaultFireOrders(trialBuf);
                    const std::vector<CombatFireOrder> altOrders{
                        CombatFireOrder{actorA.engineUnitId, actorB.engineUnitId}};
                    const std::array<std::vector<CombatFireOrder>, 2> orderChoices{trialDefOrders, altOrders};
                    for (const std::size_t k : {std::size_t{0}, std::size_t{1}})
                    {
                        if (k == 1 && orderChoices[1] == orderChoices[0])
                        {
                            break;
                        }
                        if (work < replayTariff)
                        {
                            break;
                        }
                        ReplyPassEvaluation econEval;
                        const auto score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval, orderChoices[k]);
                        if (score.strictlyBetterThan(out.bestScore))
                        {
                            evaluator.commitLastEvalTransportTargets();
                            setBestTeam(trialBuf);
                            out.bestScore = score;
                            out.bestFireOrders = orderChoices[k];
                            setBestEconEval(std::move(econEval));
                            ++out.pairImprovements;
                        }
                    }
                }
            }
        }
    }

    void UnifiedSearchContext::runPostPairConvergenceLoop(const SearchPhaseProfile * profile)
    {
        if ((out.pairImprovements <= 0 && bestTeamVersion == lastDescentVersion) ||
            evaluator.evalCount() >= maxEvals || work < replayTariff)
        {
            return;
        }
        const auto runPhase = [&](const char * name, const auto & run) {
            if (profile != nullptr)
                (*profile)(name, run);
            else
                run();
        };
        while (evaluator.evalCount() < maxEvals && work >= replayTariff)
        {
            const std::uint64_t verBefore = bestTeamVersion;
            const UnifiedTeamScore scoreBefore = out.bestScore;
            if (bestTeamVersion != lastDescentVersion)
            {
                runPhase("post_pair_descent", [&] { runCoordinateDescent(false); });
            }
            int escImp = 0;
            if (bestTeamVersion != lastVacateVersion && evaluator.evalCount() < maxEvals && work >= replayTariff)
            {
                runPhase("post_pair_general_vacate", [&] { escImp += runGeneralVacateAndCyclePass(); });
            }
            if (escImp == 0 && bestTeamVersion != lastCoupledVersion &&
                evaluator.evalCount() < maxEvals && work >= replayTariff)
            {
                runPhase("post_pair_coupled_component_escape", [&] { escImp += runCoupledComponentEscapePass(); });
            }
            const bool improved = out.bestScore.strictlyBetterThan(scoreBefore) ||
                bestTeamVersion != verBefore || escImp > 0;
            if (!improved)
            {
                break;
            }
        }
    }

    void UnifiedSearchContext::runRelayCapturePreservationPass()
    {
        if (work < replayTariff)
        {
            return;
        }
        for (const int slotA : order)
        {
            if (work < replayTariff)
            {
                break;
            }
            const auto & actorA = problem.actors()[static_cast<std::size_t>(slotA)];
            const int stayCapOptA = findStayCaptureCandidate(actorA);
            if (stayCapOptA == NO_CANDIDATE)
            {
                continue;
            }
            const int curOptA = out.bestTeam[static_cast<std::size_t>(slotA)];
            if (curOptA == stayCapOptA || curOptA < 0 || curOptA >= static_cast<int>(actorA.candidates.size()))
            {
                continue;
            }
            const auto & curCandA = actorA.candidates[static_cast<std::size_t>(curOptA)];
            if (!isProtectedPartialCapperAt(actorA, curCandA.origin))
            {
                continue;
            }
            const TilePoint originA = curCandA.origin;
            const TilePoint destA = curCandA.destination;
            const std::int32_t tgtA = curCandA.targetUnitId;
            const bool capA = curCandA.capture.has_value();
            std::vector<std::vector<int>> relayTrials;
            std::unordered_set<std::vector<int>, TeamVectorHash> seenRelay;
            for (const int slotB : order)
            {
                if (slotB == slotA)
                {
                    continue;
                }
                const auto & actorB = problem.actors()[static_cast<std::size_t>(slotB)];
                const int curOptB = out.bestTeam[static_cast<std::size_t>(slotB)];
                if (curOptB < 0 || curOptB >= static_cast<int>(actorB.candidates.size()))
                {
                    continue;
                }
                const int kiB = actorB.knowledgeUnitIndex;
                if (kiB >= 0 && static_cast<std::size_t>(kiB) < knowledge.units().size() &&
                    knowledge.units()[static_cast<std::size_t>(kiB)].capturePoints > 0)
                {
                    continue;
                }
                const auto & curCandB = actorB.candidates[static_cast<std::size_t>(curOptB)];
                if (isProtectedPartialCapperAt(actorB, curCandB.origin))
                {
                    continue;
                }
                const auto * curCompB = singleComponentOf(curCandB.source.bundle);
                const bool bCapturesOriginA = curCandB.capture.has_value() && curCandB.destination == originA;
                const bool bIsPureWait = !curCandB.capture.has_value() && curCandB.targetUnitId == NO_UNIT &&
                    !isMultiOrSingleUnloadBundle(curCandB.source.bundle) &&
                    (curCompB == nullptr || (curCompB->kind != ComponentKind::Fire && curCompB->kind != ComponentKind::Service));
                if (!bCapturesOriginA && !bIsPureWait)
                {
                    continue;
                }
                int bestOptB = NO_CANDIDATE;
                MilliFunds bestEconB = std::numeric_limits<MilliFunds>::min();
                for (int optB = 0; optB < static_cast<int>(actorB.candidates.size()); ++optB)
                {
                    const auto & cB = actorB.candidates[static_cast<std::size_t>(optB)];
                    if (!cB.plannable || cB.destination != destA ||
                        isTransportLoadBundle(cB.source.bundle) ||
                        isDisallowedNoopCondUnload(actorB, cB) ||
                        isDisallowedPartialCapAbandonAt(actorB, cB))
                    {
                        continue;
                    }
                    if (tgtA != NO_UNIT)
                    {
                        if (cB.targetUnitId != tgtA)
                        {
                            continue;
                        }
                    }
                    else if (capA)
                    {
                        if (!cB.capture.has_value())
                        {
                            continue;
                        }
                    }
                    else if (cB.targetUnitId != NO_UNIT || cB.capture.has_value())
                    {
                        continue;
                    }
                    if (bestOptB == NO_CANDIDATE || cB.immediateValue.economicValue > bestEconB)
                    {
                        bestOptB = optB;
                        bestEconB = cB.immediateValue.economicValue;
                    }
                }
                if (bestOptB == NO_CANDIDATE)
                {
                    continue;
                }
                const std::array<std::pair<int, int>, 2> lockedPair{{{slotA, stayCapOptA}, {slotB, bestOptB}}};
                std::vector<int> resolvedTeam;
                if (!resolveDisplacementsForLockedTeam(out.bestTeam, lockedPair, resolvedTeam))
                {
                    continue;
                }
                if (!isKnownLosingTeam(resolvedTeam) &&
                    seenRelay.insert(resolvedTeam).second)
                {
                    relayTrials.push_back(std::move(resolvedTeam));
                }
            }
            bool relayed = false;
            runParallelCandidates(
                relayTrials.size(), out.bestScore,
                [&]() { return work >= replayTariff; },
                [&](std::vector<int> & buf, std::size_t ri) { buf = relayTrials[ri]; },
                [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                    ReplyPassEvaluation && econEval) {
                    setBestTeam(trial);
                    out.bestScore = score;
                    out.bestFireOrders.clear();
                    setBestEconEval(std::move(econEval));
                    relayed = true;
                    return true;
                });
            if (relayed)
            {
                ++out.pairImprovements;
            }
        }
    }

    void UnifiedSearchContext::runOpenTilePositiveFirePolishPass()
    {
        if (work < replayTariff)
        {
            return;
        }
        std::vector<std::vector<int>> vacateTrials;
        for (const int slot : order)
        {
            if (work < replayTariff)
            {
                break;
            }
            const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
            const int currentOpt = out.bestTeam[static_cast<std::size_t>(slot)];
            if (currentOpt < 0 || currentOpt >= static_cast<int>(member.candidates.size()))
            {
                continue;
            }
            const auto & curCand = member.candidates[static_cast<std::size_t>(currentOpt)];
            const auto * curComp = singleComponentOf(curCand.source.bundle);
            if (curCand.capture.has_value() ||
                isMultiOrSingleUnloadBundle(curCand.source.bundle) ||
                (curComp != nullptr && (curComp->kind == ComponentKind::Fire || curComp->kind == ComponentKind::Service)))
            {
                continue;
            }
            std::unordered_map<std::int32_t, std::pair<MilliFunds, int>> bestOpenFireByTarget;
            std::vector<std::int32_t> openFireTargets;
            std::unordered_map<std::uint64_t, std::pair<MilliFunds, std::pair<int, int>>> bestBlockedFireByKey;
            std::vector<std::uint64_t> blockedFireKeys;
            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
            {
                if (opt == currentOpt)
                {
                    continue;
                }
                const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
                if (!cand.plannable || cand.targetUnitId == NO_UNIT ||
                    cand.immediateValue.economicValue <= 0 ||
                    cand.destination == curCand.destination ||
                    !breakthroughDepsMetBest(slot, cand) ||
                    isDisallowedPartialCapAbandonAt(member, cand))
                {
                    continue;
                }
                if (!teamIndex.destinationTaken(out.bestTeam, slot, cand.destination))
                {
                    auto it = bestOpenFireByTarget.find(cand.targetUnitId);
                    if (it == bestOpenFireByTarget.end())
                    {
                        bestOpenFireByTarget.emplace(cand.targetUnitId,
                                                     std::pair{cand.immediateValue.economicValue, opt});
                        openFireTargets.push_back(cand.targetUnitId);
                    }
                    else if (cand.immediateValue.economicValue > it->second.first)
                    {
                        it->second = {cand.immediateValue.economicValue, opt};
                    }
                }
                else
                {
                    const int occSlot = occupantSlotAt(cand.destination, slot);
                    if (occSlot < 0)
                    {
                        continue;
                    }
                    const auto & occActor = problem.actors()[static_cast<std::size_t>(occSlot)];
                    if (!unifiedCanChangeSlot(problem, occActor))
                    {
                        continue;
                    }
                    const auto & occCand = occActor.candidates[static_cast<std::size_t>(
                        out.bestTeam[static_cast<std::size_t>(occSlot)])];
                    if (occCand.capture.has_value() || occCand.targetUnitId != NO_UNIT ||
                        isProtectedPartialCapperAt(occActor, cand.destination))
                    {
                        continue;
                    }
                    const std::uint64_t bKey =
                        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cand.targetUnitId)) << BLOCKED_FIRE_KEY_SHIFT) |
                        static_cast<std::uint64_t>(static_cast<std::uint32_t>(occSlot));
                    auto it = bestBlockedFireByKey.find(bKey);
                    if (it == bestBlockedFireByKey.end())
                    {
                        bestBlockedFireByKey.emplace(bKey,
                                                     std::pair{cand.immediateValue.economicValue, std::pair{opt, occSlot}});
                        blockedFireKeys.push_back(bKey);
                    }
                    else if (cand.immediateValue.economicValue > it->second.first)
                    {
                        it->second = {cand.immediateValue.economicValue, {opt, occSlot}};
                    }
                }
            }
            if (!openFireTargets.empty())
            {
                std::vector<int> openFireOpts;
                openFireOpts.reserve(openFireTargets.size());
                for (const std::int32_t tid : openFireTargets)
                {
                    openFireOpts.push_back(bestOpenFireByTarget[tid].second);
                }
                std::stable_sort(openFireOpts.begin(), openFireOpts.end(), [&](int a, int b) {
                    return member.candidates[static_cast<std::size_t>(a)].immediateValue.economicValue >
                           member.candidates[static_cast<std::size_t>(b)].immediateValue.economicValue;
                });
                int openChosen = currentOpt;
                runParallelCandidates(
                    openFireOpts.size(), out.bestScore,
                    [&]() { return work >= replayTariff; },
                    [&](std::vector<int> & buf, std::size_t oi) { buf[static_cast<std::size_t>(slot)] = openFireOpts[oi]; },
                    [&](std::size_t oi, const std::vector<int> &, const UnifiedTeamScore & score,
                        ReplyPassEvaluation && econEval) {
                        out.bestScore = score;
                        openChosen = openFireOpts[oi];
                        out.bestFireOrders.clear();
                        setBestEconEval(std::move(econEval));
                        return true;
                    });
                if (openChosen != currentOpt)
                {
                    setBestTeamSlot(slot, openChosen);
                    continue;
                }
            }
            if (!blockedFireKeys.empty() && work >= replayTariff)
            {
                std::stable_sort(blockedFireKeys.begin(), blockedFireKeys.end(), [&](std::uint64_t a, std::uint64_t b) {
                    return bestBlockedFireByKey[a].first > bestBlockedFireByKey[b].first;
                });
                for (const std::uint64_t bKey : blockedFireKeys)
                {
                    if (work < replayTariff)
                    {
                        break;
                    }
                    const auto [fireOpt, occSlot] = bestBlockedFireByKey[bKey].second;
                    if (occupantSlotAt(member.candidates[static_cast<std::size_t>(fireOpt)].destination, slot) != occSlot)
                    {
                        continue;
                    }
                    collectAugmentingVacateTrials(slot, fireOpt, occSlot, vacateTrials);
                    bool vacated = false;
                    runParallelCandidates(
                        vacateTrials.size(), out.bestScore,
                        [&]() { return work >= replayTariff; },
                        [&](std::vector<int> & buf, std::size_t vi) { buf = vacateTrials[vi]; },
                        [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                            ReplyPassEvaluation && econEval) {
                            setBestTeam(trial);
                            out.bestScore = score;
                            out.bestFireOrders.clear();
                            setBestEconEval(std::move(econEval));
                            vacated = true;
                            return true;
                        });
                    if (vacated)
                    {
                        ++out.pairImprovements;
                        break;
                    }
                }
            }
        }
    }

    void UnifiedSearchContext::runFireOrderPolishPass()
    {
        const std::vector<CombatFireOrder> defaultFinalOrders = evaluator.buildDefaultFireOrders(out.bestTeam);
        if (out.bestFireOrders.empty())
        {
            out.bestFireOrders = defaultFinalOrders;
        }
        else if (out.bestFireOrders != defaultFinalOrders && work >= replayTariff)
        {
            ReplyPassEvaluation customEval;
            const auto customScore = evaluator.evaluate(out.bestTeam, nullptr, &customEval, out.bestFireOrders, false);
            ReplyPassEvaluation defEval;
            const auto defScore = evaluator.evaluate(out.bestTeam, nullptr, &defEval, defaultFinalOrders, false);
            if (!customScore.valid || (defScore.valid && !customScore.strictlyBetterThan(defScore)))
            {
                out.bestFireOrders = defaultFinalOrders;
                if (defScore.valid)
                {
                    out.bestScore = defScore;
                    setBestEconEval(std::move(defEval));
                }
            }
            else
            {
                out.bestScore = customScore;
                setBestEconEval(std::move(customEval));
            }
        }
        if (out.bestFireOrders.empty() || work < replayTariff)
        {
            return;
        }
        bool droppedRedundant = true;
        while (droppedRedundant && !out.bestFireOrders.empty() && work >= replayTariff)
        {
            droppedRedundant = false;
            for (const auto & fo : out.bestFireOrders)
            {
                for (const int dropId : {fo.first, fo.second})
                {
                    if (work < replayTariff)
                    {
                        break;
                    }
                    const int dropSlot = findActorSlotByEngineId(dropId);
                    if (dropSlot < 0 || !unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(dropSlot)]))
                    {
                        continue;
                    }
                    const auto & member = problem.actors()[static_cast<std::size_t>(dropSlot)];
                    const int curOpt = out.bestTeam[static_cast<std::size_t>(dropSlot)];
                    const auto & curCand = member.candidates[static_cast<std::size_t>(curOpt)];
                    int nonFireOpt = NO_CANDIDATE;
                    for (int k = 0; k < static_cast<int>(member.candidates.size()); ++k)
                    {
                        const auto & kc = member.candidates[static_cast<std::size_t>(k)];
                        if (kc.plannable && kc.targetUnitId == NO_UNIT && kc.destination == curCand.destination)
                        {
                            nonFireOpt = k;
                            break;
                        }
                    }
                    if (nonFireOpt == NO_CANDIDATE)
                    {
                        nonFireOpt = findInPlaceHoldOrCaptureCandidate(member);
                    }
                    if (nonFireOpt == NO_CANDIDATE || nonFireOpt == curOpt)
                    {
                        continue;
                    }
                    trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                    trialBuf[static_cast<std::size_t>(dropSlot)] = nonFireOpt;
                    if (!allowedByPrior(trialBuf))
                    {
                        continue;
                    }
                    const auto trialOrders = evaluator.buildDefaultFireOrders(trialBuf);
                    ReplyPassEvaluation econEval;
                    const auto score = evaluator.evaluate(trialBuf, &out.bestScore, &econEval, trialOrders);
                    if (score.strictlyBetterThan(out.bestScore))
                    {
                        evaluator.commitLastEvalTransportTargets();
                        setBestTeam(trialBuf);
                        out.bestFireOrders = trialOrders;
                        out.bestScore = score;
                        setBestEconEval(std::move(econEval));
                        droppedRedundant = true;
                        break;
                    }
                }
                if (droppedRedundant)
                {
                    break;
                }
            }
        }
        for (std::size_t i = 0; i < out.bestFireOrders.size(); ++i)
        {
            if (work < replayTariff)
            {
                break;
            }
            std::vector<CombatFireOrder> trialOrders = out.bestFireOrders;
            std::swap(trialOrders[i].first, trialOrders[i].second);
            ReplyPassEvaluation econEval;
            const auto score = evaluator.evaluate(out.bestTeam, &out.bestScore, &econEval, trialOrders);
            if (score.strictlyBetterThan(out.bestScore))
            {
                evaluator.commitLastEvalTransportTargets();
                out.bestFireOrders = std::move(trialOrders);
                out.bestScore = score;
                setBestEconEval(std::move(econEval));
            }
        }
    }

    void UnifiedSearchContext::polishOpenHqCaptures()
    {
        if (enemyHqCaptureActorSlots.empty() || evaluator.evalCount() >= maxEvals || work < replayTariff)
            return;
        std::vector<int> trial;
        for (const int hqSlot : enemyHqCaptureActorSlots)
        {
            if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                break;
            if (hqSlot < 0 || static_cast<std::size_t>(hqSlot) >= problem.actors().size())
                continue;
            const auto & member = problem.actors()[static_cast<std::size_t>(hqSlot)];
            if (!unifiedCanChangeSlot(problem, member))
                continue;
            const int curOpt = out.bestTeam[static_cast<std::size_t>(hqSlot)];
            for (int opt = 0; opt < static_cast<int>(member.candidates.size()); ++opt)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                    break;
                if (opt == curOpt)
                    continue;
                const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
                if (!cand.plannable || !cand.capture.has_value() || !isEnemyHqTile(cand.destination) ||
                    isDisallowedPartialCapAbandonAt(member, cand) || !breakthroughDepsMetBest(hqSlot, cand))
                    continue;
                const std::array<std::pair<int, int>, 1> locked{{{hqSlot, opt}}};
                if (!resolveDisplacementsForLockedTeam(out.bestTeam, locked, trial))
                    continue;
                ReplyPassEvaluation econEval;
                const auto score = evaluator.evaluate(trial, &out.bestScore, &econEval, out.bestFireOrders);
                if (score.strictlyBetterThan(out.bestScore))
                {
                    evaluator.commitLastEvalTransportTargets();
                    setBestTeam(trial);
                    out.bestScore = score;
                    setBestEconEval(std::move(econEval));
                    ++out.pairImprovements;
                }
            }
        }
    }

    void UnifiedSearchContext::runPostPairConvergenceAndPolish(const SearchPhaseProfile * profile)
    {
        // Same-tile polish before firing-tile swaps & convergence loop.
        polishSameTileWaitCandidates(false, false);

        // B15: Same-target firing-tile swap pass (persists winning trialOrders in out.bestFireOrders).
        runSameTargetFireTileSwapPass();

        // Law AZ: test open enemy HQ captures before convergence so distant board shifts never strand a legal HQ capture.
        polishOpenHqCaptures();

        // Post-pair convergence loop.
        runPostPairConvergenceLoop(profile);

        // Relay Capture Preservation Pass (B17).
        runRelayCapturePreservationPass();

        // B18A: Same-tile polish including Unload and Missile before open-tile fire polish.
        polishSameTileWaitCandidates(true, false);

        // B18B: Open-tile positive fire polish.
        runOpenTilePositiveFirePolishPass();

        // B19: Value-kept multi-attacker fire-order pass.
        runFireOrderPolishPass();

        // Law AZ: finish single-unit and HQ-capture polish whenever late passes mutated the board.
        polishOpenHqCaptures();
        if (bestTeamVersion != lastDescentVersion && evaluator.evalCount() < maxEvals && work >= replayTariff)
            runCoordinateDescent(false);

        // B20: Final same-tile upgrade preserving non-empty bestFireOrders.
        polishSameTileWaitCandidates(false, true);
    }
}
