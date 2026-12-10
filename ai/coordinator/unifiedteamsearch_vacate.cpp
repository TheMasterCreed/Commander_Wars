#include "ai/coordinator/unifiedteamsearch_internal.h"

namespace Coordinator
{
    namespace
    {
        constexpr int RANK_DIRECT_SPECIAL_TIER = 2;
        constexpr int RANK_DIRECT_SWAP_TIER = 1;
        constexpr std::size_t COUPLED_PAIR_MIN_SIZE = 2U;

        void collectBestTermExtensions(
            UnifiedSearchContext & ctx,
            const std::vector<int> & chainTeam,
            int slotA,
            int slotB,
            int termSlot,
            const std::function<void(std::vector<int> &&)> & addTrial)
        {
            const auto & tAct = ctx.problem.actors()[static_cast<std::size_t>(termSlot)];
            const int baseTermOpt = chainTeam[static_cast<std::size_t>(termSlot)];
            const int origTermOpt = ctx.out.bestTeam[static_cast<std::size_t>(termSlot)];
            const std::size_t mapCells = ctx.gridCells;
            std::vector<std::uint8_t> chainOccupied(mapCells, 0);
            for (std::size_t s = 0; s < ctx.problem.actors().size(); ++s)
            {
                if (static_cast<int>(s) == termSlot)
                {
                    continue;
                }
                const auto & sCand = ctx.problem.actors()[s].candidates[static_cast<std::size_t>(chainTeam[s])];
                if (!isTransportLoadBundle(sCand.source.bundle) && ctx.onSearchGrid(sCand.destination))
                {
                    chainOccupied[ctx.gridCell(sCand.destination)] = 1;
                }
            }
            (void)slotA;
            (void)slotB;
            std::unordered_map<DirectRegimeKey, std::pair<VacateRankKey, int>, DirectRegimeKeyHash> bestTermByKey;
            for (int tOpt = 0; tOpt < static_cast<int>(tAct.candidates.size()); ++tOpt)
            {
                if (tOpt == baseTermOpt || tOpt == origTermOpt)
                {
                    continue;
                }
                const auto & cT = tAct.candidates[static_cast<std::size_t>(tOpt)];
                if (!cT.plannable || isTransportLoadBundle(cT.source.bundle) ||
                    isMultiOrSingleUnloadBundle(cT.source.bundle) ||
                    ctx.isDisallowedNoopCondUnload(tAct, cT) ||
                    ctx.isDisallowedPartialCapAbandonAt(tAct, cT) ||
                    !ctx.breakthroughDepsMetBest(termSlot, cT))
                {
                    continue;
                }
                if (ctx.onSearchGrid(cT.destination) && chainOccupied[ctx.gridCell(cT.destination)] != 0)
                {
                    continue;
                }
                const auto tKey = ctx.rankVacateCandidate(termSlot, tOpt);
                const auto [rCap, rFire, rSafe, rOffProp, rOffFac, rInRing, rStars, rNegDist] = tKey;
                (void)rCap;
                (void)rFire;
                (void)rNegDist;
                const DirectRegimeKey dk{
                    cT.targetUnitId,
                    static_cast<std::uint8_t>(cT.capture.has_value() ? 1 : 0),
                    0,
                    0,
                    static_cast<std::uint8_t>(rSafe),
                    static_cast<std::uint8_t>(rOffProp),
                    static_cast<std::uint8_t>(rOffFac),
                    static_cast<std::uint8_t>(rInRing),
                    static_cast<std::uint8_t>(cT.destination == cT.origin ? 1 : 0),
                    static_cast<std::int8_t>(rStars),
                };
                auto dIt = bestTermByKey.find(dk);
                if (dIt == bestTermByKey.end() || tKey > dIt->second.first ||
                    (tKey == dIt->second.first && tOpt < dIt->second.second))
                {
                    bestTermByKey[dk] = {tKey, tOpt};
                }
            }
            std::vector<std::pair<VacateRankKey, int>> sortedTerms;
            sortedTerms.reserve(bestTermByKey.size());
            for (const auto & [_, entry] : bestTermByKey)
            {
                sortedTerms.push_back(entry);
            }
            std::stable_sort(sortedTerms.begin(), sortedTerms.end(), [](const auto & a, const auto & b) {
                if (a.first != b.first)
                {
                    return a.first > b.first;
                }
                return a.second < b.second;
            });
            for (const auto & [_, tOpt] : sortedTerms)
            {
                std::vector<int> altChain = chainTeam;
                altChain[static_cast<std::size_t>(termSlot)] = tOpt;
                if (ctx.allowedByPrior(altChain))
                {
                    addTrial(std::move(altChain));
                }
            }
        }

        std::uint32_t nextStamp(std::vector<std::uint32_t> & stamps, std::size_t size, std::uint32_t & gen)
        {
            if (stamps.size() != size)
            {
                stamps.assign(size, 0U);
                gen = 1U;
                return gen;
            }
            if (++gen == 0U)
            {
                std::fill(stamps.begin(), stamps.end(), 0U);
                gen = 1U;
            }
            return gen;
        }

        bool isTileStamped(const UnifiedSearchContext & ctx,
                           const std::vector<std::uint32_t> & gridStamp,
                           std::uint32_t gen,
                           const std::vector<TilePoint> & offGrid,
                           TilePoint tile)
        {
            if (ctx.onSearchGrid(tile))
                return gridStamp[ctx.gridCell(tile)] == gen;
            return tileInVec(offGrid, tile);
        }

        bool stampTileUnique(const UnifiedSearchContext & ctx,
                             std::vector<std::uint32_t> & gridStamp,
                             std::uint32_t gen,
                             std::vector<TilePoint> & offGrid,
                             TilePoint tile)
        {
            if (ctx.onSearchGrid(tile))
            {
                const std::size_t cell = ctx.gridCell(tile);
                if (gridStamp[cell] == gen)
                    return false;
                gridStamp[cell] = gen;
                return true;
            }
            if (tileInVec(offGrid, tile))
                return false;
            offGrid.push_back(tile);
            return true;
        }

        void recordDisplacementOccupantTile(
            const UnifiedSearchContext & ctx,
            std::vector<DisplacementTileOccupant> & index,
            std::uint32_t gen,
            int slot,
            TilePoint tile,
            bool & noOverlap)
        {
            index.push_back({{tile.x, tile.y}, slot});
            if (!ctx.onSearchGrid(tile))
            {
                noOverlap = false;
                return;
            }
            const std::size_t cell = ctx.gridCell(tile);
            if (ctx.dispCellStamp[cell] != gen)
            {
                ctx.dispCellStamp[cell] = gen;
                ctx.dispCellSlot[cell] = slot;
            }
            else if (ctx.dispCellSlot[cell] != slot)
            {
                ctx.dispCellSlot[cell] = UnifiedSearchContext::MULTI_OCCUPANT_CELL;
                noOverlap = false;
            }
        }

        void indexDisplacementOccupants(
            const UnifiedSearchContext & ctx, std::span<const int> baseTeam)
        {
            auto & index = ctx.displacementOccupants;
            index.clear();
            index.reserve(ctx.problem.actors().size());
            const std::uint32_t gen = nextStamp(ctx.dispCellStamp, ctx.gridCells, ctx.dispOccupancyGen);
            if (ctx.dispCellSlot.size() != ctx.gridCells)
                ctx.dispCellSlot.resize(ctx.gridCells);
            bool noOverlap = true;
            for (const auto & actor : ctx.problem.actors())
            {
                const int slot = actor.canonicalSlot;
                if (slot < 0 || static_cast<std::size_t>(slot) >= baseTeam.size())
                {
                    noOverlap = false;
                    continue;
                }
                const int choice = baseTeam[static_cast<std::size_t>(slot)];
                if (choice < 0 || static_cast<std::size_t>(choice) >= actor.candidates.size())
                {
                    noOverlap = false;
                    continue;
                }
                const auto & candidate = actor.candidates[static_cast<std::size_t>(choice)];
                if (isTransportLoadBundle(candidate.source.bundle))
                    continue;
                recordDisplacementOccupantTile(ctx, index, gen, slot, candidate.destination, noOverlap);
                if (isMultiOrSingleUnloadBundle(candidate.source.bundle))
                {
                    forEachUnloadTile(candidate, [&](TilePoint uTile) {
                        if (uTile != candidate.destination)
                            recordDisplacementOccupantTile(ctx, index, gen, slot, uTile, noOverlap);
                    });
                }
            }
            // Preserve the original actor order among holders of the same tile.
            std::ranges::stable_sort(index, {}, &DisplacementTileOccupant::coordinates);
            ctx.dispBaseTeamHasNoOverlap = noOverlap;
        }

        int lookupFastDisplacementOccupant(
            const UnifiedSearchContext & ctx,
            const std::vector<DisplacementTileOccupant> & index,
            std::span<const std::uint8_t> locked,
            int skipSlot,
            TilePoint checkT)
        {
            if (ctx.onSearchGrid(checkT))
            {
                const std::size_t cell = ctx.gridCell(checkT);
                if (ctx.dispCellStamp[cell] != ctx.dispOccupancyGen)
                    return NO_REPLY_PASS_ACTOR;
                const int occ = ctx.dispCellSlot[cell];
                if (occ != UnifiedSearchContext::MULTI_OCCUPANT_CELL)
                {
                    const auto occIdx = static_cast<std::size_t>(occ);
                    return (occ != skipSlot && (occIdx >= locked.size() || locked[occIdx] == 0))
                        ? occ
                        : NO_REPLY_PASS_ACTOR;
                }
            }
            const auto coordinates = std::pair{checkT.x, checkT.y};
            auto occupant = std::ranges::lower_bound(index, coordinates, {}, &DisplacementTileOccupant::coordinates);
            for (; occupant != index.end() && occupant->coordinates == coordinates; ++occupant)
            {
                const auto slotIndex = static_cast<std::size_t>(occupant->slot);
                if (occupant->slot != skipSlot && (slotIndex >= locked.size() || locked[slotIndex] == 0))
                    return occupant->slot;
            }
            return NO_REPLY_PASS_ACTOR;
        }

        void inspectDisplacementTileOcc(
            const UnifiedSearchContext & ctx,
            std::span<const int> trialTeam,
            const std::vector<DisplacementTileOccupant> * index,
            std::span<const std::uint8_t> locked,
            const std::vector<std::uint32_t> & ancestorGridStamp,
            std::uint32_t ancestorGen,
            const std::vector<TilePoint> & ancestorOffGrid,
            int skipSlot,
            TilePoint checkT,
            int & nextV,
            TilePoint & vTile,
            bool & multiOccConflict)
        {
            if (isTileStamped(ctx, ancestorGridStamp, ancestorGen, ancestorOffGrid, checkT))
                return;
            const int slot = (index == nullptr)
                ? ctx.occupantSlotInTeam(trialTeam, checkT, skipSlot, locked)
                : lookupFastDisplacementOccupant(ctx, *index, locked, skipSlot, checkT);
            if (slot < 0)
                return;
            if (nextV < 0)
            {
                nextV = slot;
                vTile = checkT;
            }
            else if (nextV != slot)
            {
                multiOccConflict = true;
            }
        }

        void collectBackwardFactoryRefills(
            UnifiedSearchContext & ctx,
            TilePoint efTile,
            int holderSlot,
            TilePoint tileToRefill,
            std::vector<std::uint8_t> & inRefill,
            std::vector<std::pair<int, int>> & curRefill,
            std::vector<std::vector<std::pair<int, int>>> & refillChains)
        {
            for (const int relSlot : ctx.order)
            {
                if (inRefill[static_cast<std::size_t>(relSlot)] != 0)
                {
                    continue;
                }
                const auto & relActor = ctx.problem.actors()[static_cast<std::size_t>(relSlot)];
                std::vector<std::pair<VacateRankKey, int>> candRefills;
                for (int optR = 0; optR < static_cast<int>(relActor.candidates.size()); ++optR)
                {
                    const auto & cR = relActor.candidates[static_cast<std::size_t>(optR)];
                    if (!cR.plannable || cR.destination != tileToRefill ||
                        isTransportLoadBundle(cR.source.bundle) ||
                        ctx.isDisallowedNoopCondUnload(relActor, cR) ||
                        ctx.isDisallowedPartialCapAbandonAt(relActor, cR) ||
                        !ctx.breakthroughDepsMetBest(relSlot, cR))
                    {
                        continue;
                    }
                    if (hasAnyConditionalUnload(relActor, cR))
                    {
                        continue;
                    }
                    candRefills.emplace_back(ctx.rankVacateCandidate(relSlot, optR), optR);
                }
                if (candRefills.empty())
                {
                    continue;
                }
                std::stable_sort(candRefills.begin(), candRefills.end(),
                                 [](const auto & a, const auto & b) {
                                     if (a.first != b.first)
                                     {
                                         return a.first > b.first;
                                     }
                                     return a.second < b.second;
                                 });
                const TilePoint vacatedByRel =
                    relActor.candidates[static_cast<std::size_t>(ctx.out.bestTeam[static_cast<std::size_t>(relSlot)])].destination;
                for (const auto & [_, optR] : candRefills)
                {
                    if (relSlot == holderSlot)
                    {
                        continue;
                    }
                    curRefill.emplace_back(relSlot, optR);
                    inRefill[static_cast<std::size_t>(relSlot)] = 1;
                    refillChains.push_back(curRefill);
                    if (ctx.isEnemyFactoryTile(vacatedByRel) && vacatedByRel != efTile)
                    {
                        collectBackwardFactoryRefills(ctx, efTile, holderSlot, vacatedByRel,
                                                      inRefill, curRefill, refillChains);
                    }
                    inRefill[static_cast<std::size_t>(relSlot)] = 0;
                    curRefill.pop_back();
                }
            }
        }

        std::vector<int> collectSafeRetreatOptsFor(UnifiedSearchContext & ctx, int slot)
        {
            using RetreatKey = std::tuple<int, int, int, int>;
            struct SafeRec
            {
                RetreatKey key;
                int opt;
                int off;
                int ring;
                int negDist;
                int stars;
            };
            std::vector<SafeRec> allSafe;
            const auto & actor = ctx.problem.actors()[static_cast<std::size_t>(slot)];
            const int ki = actor.knowledgeUnitIndex;
            const auto [uMinR, uMaxR] = ctx.evaluator.unitRangePublic(ki);
            const auto & enemiesForKi = ctx.evaluator.enemyPositionsFor(ki);
            for (int opt = 0; opt < static_cast<int>(actor.candidates.size()); ++opt)
            {
                const auto & c = actor.candidates[static_cast<std::size_t>(opt)];
                if (!c.plannable || !ctx.isSafeForBestTeam(c, slot) ||
                    ctx.isDisallowedNoopCondUnload(actor, c) ||
                    ctx.isDisallowedPartialCapAbandonAt(actor, c))
                {
                    continue;
                }
                if (ctx.teamIndex.destinationTaken(ctx.out.bestTeam, slot, c.destination))
                {
                    continue;
                }
                const int off = ctx.isFriendlyFactoryTile(c.destination) ? 0 : 1;
                const int stars = ctx.actorDefenseStars(ki, c.destination);
                int ring = 0;
                if (uMinR > 1 && !enemiesForKi.empty())
                {
                    ring = std::ranges::any_of(enemiesForKi, [&](TilePoint e) {
                        const int d = manhattanDistance(c.destination, e);
                        return d >= uMinR && d <= uMaxR;
                    }) ? 1 : 0;
                }
                const int dist = !enemiesForKi.empty() ? ctx.evaluator.enemyPathDistance(ki, c.destination) : 0;
                allSafe.push_back({RetreatKey{off, ring, -dist, stars}, opt, off, ring, -dist, stars});
            }
            std::stable_sort(allSafe.begin(), allSafe.end(), [](const SafeRec & a, const SafeRec & b) {
                if (a.key != b.key)
                {
                    return a.key > b.key;
                }
                return a.opt < b.opt;
            });
            std::vector<int> safeOpts;
            for (const auto & rec : allSafe)
            {
                bool dominated = false;
                for (const auto & other : allSafe)
                {
                    if (other.opt == rec.opt)
                    {
                        continue;
                    }
                    if (other.off >= rec.off && other.ring >= rec.ring &&
                        other.negDist >= rec.negDist && other.stars >= rec.stars &&
                        (other.off > rec.off || other.ring > rec.ring ||
                         other.negDist > rec.negDist || other.stars > rec.stars))
                    {
                        dominated = true;
                        break;
                    }
                }
                if (!dominated)
                {
                    safeOpts.push_back(rec.opt);
                }
            }
            if (safeOpts.size() == 1 && allSafe.size() >= COUPLED_PAIR_MIN_SIZE)
            {
                const TilePoint firstDest = actor.candidates[static_cast<std::size_t>(safeOpts[0])].destination;
                for (const auto & rec : allSafe)
                {
                    if (rec.opt != safeOpts[0] &&
                        actor.candidates[static_cast<std::size_t>(rec.opt)].destination != firstDest)
                    {
                        safeOpts.push_back(rec.opt);
                        break;
                    }
                }
            }
            return safeOpts;
        }

        void recordEscapeRegimeCandidate(
            const CombatTerrain & local,
            std::span<const std::pair<std::int32_t, TilePoint>> activeE0Shots,
            const MasterCandidate & c,
            std::vector<TilePoint> & rTiles,
            std::vector<std::int32_t> & fTgts,
            std::vector<TilePoint> & cTiles,
            std::vector<std::int32_t> & e0Set)
        {
            if (!tileInVec(rTiles, c.destination))
                rTiles.push_back(c.destination);
            if (c.targetUnitId != NO_UNIT && std::ranges::find(fTgts, c.targetUnitId) == fTgts.end())
                fTgts.push_back(c.targetUnitId);
            if (c.capture.has_value() && !tileInVec(cTiles, c.destination))
                cTiles.push_back(c.destination);
            for (const auto & [eShooterIdx, eFiringTile] : activeE0Shots)
            {
                const int eEngId = (eShooterIdx >= 0 && static_cast<std::size_t>(eShooterIdx) < local.units.size())
                    ? local.units[static_cast<std::size_t>(eShooterIdx)].engineUnitId : NO_UNIT;
                if (((c.targetUnitId != NO_UNIT && c.targetUnitId == eEngId) || c.destination == eFiringTile) &&
                    std::ranges::find(e0Set, eShooterIdx) == e0Set.end())
                    e0Set.push_back(eShooterIdx);
            }
        }

        bool areSlotsCoupledForEscape(
            const std::vector<std::vector<TilePoint>> & regimeTiles,
            const std::vector<std::vector<std::int32_t>> & bindingE0Shooters,
            const std::vector<std::vector<std::int32_t>> & fireTargets,
            const std::vector<std::vector<TilePoint>> & capTiles,
            int slotA,
            int slotB)
        {
            const auto sA = static_cast<std::size_t>(slotA);
            const auto sB = static_cast<std::size_t>(slotB);
            for (const TilePoint rt : regimeTiles[sA])
            {
                if (tileInVec(regimeTiles[sB], rt))
                    return true;
            }
            for (const std::int32_t e0 : bindingE0Shooters[sA])
            {
                if (std::ranges::find(bindingE0Shooters[sB], e0) != bindingE0Shooters[sB].end())
                    return true;
            }
            for (const std::int32_t tgt : fireTargets[sA])
            {
                if (std::ranges::find(fireTargets[sB], tgt) != fireTargets[sB].end())
                    return true;
            }
            for (const TilePoint ct : capTiles[sA])
            {
                if (tileInVec(capTiles[sB], ct))
                    return true;
            }
            return false;
        }

        struct CoupledLockOption
        {
            int choice;
            std::size_t destinationId;
            int protectedOccSlot{NO_REPLY_PASS_ACTOR};
            std::int32_t targetUnitId{NO_UNIT};
            std::uint64_t e0Mask{0};
            std::vector<std::int32_t> extraE0;
        };

        struct CoupledComponentLocks
        {
            static constexpr std::size_t E0_MASK_BITS = 64;
            static constexpr std::size_t INVALID_DEST_ID = std::numeric_limits<std::size_t>::max();
            std::vector<std::vector<CoupledLockOption>> optionsByIndex;
            std::vector<std::size_t> curDestIds;
            std::vector<std::int32_t> curTargetIds;
            std::vector<std::uint64_t> curE0Masks;
            std::vector<std::vector<std::int32_t>> curExtraE0;
            std::vector<std::vector<std::vector<std::uint8_t>>> optCanCoupleIdx;
            std::vector<std::uint8_t> indexHasEnemyHqCap;
            std::vector<std::uint8_t> claimedDestinations;
            std::vector<std::uint8_t> inSubSlotMask;
            std::vector<std::pair<int, int>> lockedMoves;
            std::vector<std::size_t> chosenOptIdx;
            std::vector<std::uint8_t> connVisited;
            std::vector<std::size_t> connQueue;
            std::vector<int> resolvedTeamBuf;
            bool subHasEnemyHqCap{false};

            static void addE0ShooterBit(
                std::int32_t shooterIdx,
                std::vector<std::int32_t> & uniqueE0,
                std::uint64_t & maskOut,
                std::vector<std::int32_t> & extraOut)
            {
                const auto it = std::ranges::find(uniqueE0, shooterIdx);
                std::size_t bitIdx = 0;
                if (it == uniqueE0.end())
                {
                    bitIdx = uniqueE0.size();
                    uniqueE0.push_back(shooterIdx);
                }
                else
                {
                    bitIdx = static_cast<std::size_t>(std::distance(uniqueE0.begin(), it));
                }
                if (bitIdx < E0_MASK_BITS)
                    maskOut |= (std::uint64_t{1} << bitIdx);
                else if (std::ranges::find(extraOut, shooterIdx) == extraOut.end())
                    extraOut.push_back(shooterIdx);
            }

            static void collectCandidateE0Bits(
                const CombatTerrain & local,
                std::span<const std::pair<std::int32_t, TilePoint>> activeE0Shots,
                const MasterCandidate & cand,
                std::vector<std::int32_t> & uniqueE0,
                std::uint64_t & maskOut,
                std::vector<std::int32_t> & extraOut)
            {
                for (const auto & [eShooterIdx, eFiringTile] : activeE0Shots)
                {
                    const int eEngId = (eShooterIdx >= 0 && static_cast<std::size_t>(eShooterIdx) < local.units.size())
                        ? local.units[static_cast<std::size_t>(eShooterIdx)].engineUnitId : NO_UNIT;
                    if ((cand.targetUnitId != NO_UNIT && cand.targetUnitId == eEngId) || cand.destination == eFiringTile)
                        addE0ShooterBit(eShooterIdx, uniqueE0, maskOut, extraOut);
                }
            }

            bool areChosenMovesCoupled(
                std::size_t idxA, std::size_t optIdxA, std::size_t idxB, std::size_t optIdxB) const
            {
                const auto & optA = optionsByIndex[idxA][optIdxA];
                const auto & optB = optionsByIndex[idxB][optIdxB];
                const std::size_t curDA = curDestIds[idxA];
                const std::size_t curDB = curDestIds[idxB];
                if ((curDB != INVALID_DEST_ID && optA.destinationId == curDB) ||
                    (curDA != INVALID_DEST_ID && optB.destinationId == curDA) ||
                    (curDA != INVALID_DEST_ID && curDA == curDB))
                {
                    return true;
                }
                const std::int32_t curTA = curTargetIds[idxA];
                const std::int32_t curTB = curTargetIds[idxB];
                if (optA.targetUnitId != NO_UNIT && (optA.targetUnitId == optB.targetUnitId || optA.targetUnitId == curTB))
                    return true;
                if (curTA != NO_UNIT && (curTA == optB.targetUnitId || curTA == curTB))
                    return true;
                if (((optA.e0Mask | curE0Masks[idxA]) & (optB.e0Mask | curE0Masks[idxB])) != 0)
                    return true;
                if ((!optA.extraE0.empty() || !curExtraE0[idxA].empty()) &&
                    (!optB.extraE0.empty() || !curExtraE0[idxB].empty()))
                {
                    const auto matchesB = [&](std::int32_t s) {
                        return std::ranges::find(optB.extraE0, s) != optB.extraE0.end() ||
                            std::ranges::find(curExtraE0[idxB], s) != curExtraE0[idxB].end();
                    };
                    for (const std::int32_t s : optA.extraE0)
                    {
                        if (matchesB(s))
                            return true;
                    }
                    for (const std::int32_t s : curExtraE0[idxA])
                    {
                        if (matchesB(s))
                            return true;
                    }
                }
                return false;
            }

            bool isChosenTupleConnected(std::span<const std::size_t> subIndices)
            {
                const std::size_t k = subIndices.size();
                if (k <= 1)
                    return true;
                connVisited.assign(k, 0);
                connQueue.clear();
                connVisited[0] = 1;
                connQueue.push_back(0);
                std::size_t head = 0;
                while (head < connQueue.size())
                {
                    const std::size_t cur = connQueue[head++];
                    const std::size_t idxA = subIndices[cur];
                    const std::size_t optA = chosenOptIdx[cur];
                    for (std::size_t nxt = 0; nxt < k; ++nxt)
                    {
                        if (connVisited[nxt] != 0)
                            continue;
                        if (areChosenMovesCoupled(idxA, optA, subIndices[nxt], chosenOptIdx[nxt]))
                        {
                            connVisited[nxt] = 1;
                            connQueue.push_back(nxt);
                        }
                    }
                }
                return connQueue.size() == k;
            }

            CoupledComponentLocks(const UnifiedSearchContext & ctx,
                                  std::span<const int> component,
                                  const std::vector<std::vector<int>> & regimeOpts,
                                  std::span<const std::pair<std::int32_t, TilePoint>> activeE0Shots)
                : optionsByIndex(component.size()),
                  curDestIds(component.size(), INVALID_DEST_ID),
                  curTargetIds(component.size(), NO_UNIT),
                  curE0Masks(component.size(), 0),
                  curExtraE0(component.size()),
                  optCanCoupleIdx(component.size()),
                  indexHasEnemyHqCap(component.size(), 0),
                  inSubSlotMask(ctx.problem.actors().size(), 0)
            {
                // Intern complete tile coordinates so equality is identical even for off-grid tiles.
                std::map<std::pair<std::int32_t, std::int32_t>, std::size_t> destinationIds;
                const auto internTile = [&](TilePoint tile) {
                    const auto [it, inserted] = destinationIds.try_emplace({tile.x, tile.y}, destinationIds.size());
                    (void)inserted;
                    return it->second;
                };
                std::vector<std::int32_t> uniqueE0;
                for (std::size_t idx = 0; idx < component.size(); ++idx)
                {
                    const auto slot = static_cast<std::size_t>(component[idx]);
                    const auto & actor = ctx.problem.actors()[slot];
                    const int curCh = ctx.out.bestTeam[slot];
                    if (curCh >= 0 && curCh < static_cast<int>(actor.candidates.size()))
                    {
                        const auto & curCand = actor.candidates[static_cast<std::size_t>(curCh)];
                        curDestIds[idx] = internTile(curCand.destination);
                        curTargetIds[idx] = curCand.targetUnitId;
                        collectCandidateE0Bits(
                            ctx.local, activeE0Shots, curCand, uniqueE0, curE0Masks[idx], curExtraE0[idx]);
                    }
                    const int ki = actor.knowledgeUnitIndex;
                    for (const auto & s : ctx.bestEconEval.shots)
                    {
                        if (s.targetKnowledge == ki && s.shooterIndex >= 0)
                            addE0ShooterBit(s.shooterIndex, uniqueE0, curE0Masks[idx], curExtraE0[idx]);
                    }
                    auto & options = optionsByIndex[idx];
                    options.reserve(regimeOpts[slot].size());
                    for (const int choice : regimeOpts[slot])
                    {
                        const auto & cand = actor.candidates[static_cast<std::size_t>(choice)];
                        const TilePoint tile = cand.destination;
                        const std::size_t destId = internTile(tile);
                        const bool hqCap = cand.capture.has_value() && ctx.isEnemyHqTile(tile);
                        if (hqCap)
                            indexHasEnemyHqCap[idx] = 1;
                        int protectedOcc = NO_REPLY_PASS_ACTOR;
                        const int occ = ctx.occupantSlotAt(tile, static_cast<int>(slot));
                        if (occ >= 0)
                        {
                            const auto & occAct = ctx.problem.actors()[static_cast<std::size_t>(occ)];
                            const int occCh = ctx.out.bestTeam[static_cast<std::size_t>(occ)];
                            if (occCh >= 0 && occCh < static_cast<int>(occAct.candidates.size()) &&
                                ctx.isProtectedPartialCapperAt(
                                    occAct, occAct.candidates[static_cast<std::size_t>(occCh)].destination))
                            {
                                protectedOcc = occ;
                            }
                        }
                        std::uint64_t optE0Mask = 0;
                        std::vector<std::int32_t> optExtraE0;
                        collectCandidateE0Bits(ctx.local, activeE0Shots, cand, uniqueE0, optE0Mask, optExtraE0);
                        options.push_back(
                            {choice, destId, protectedOcc, cand.targetUnitId, optE0Mask, std::move(optExtraE0)});
                    }
                }
                for (std::size_t idxA = 0; idxA < component.size(); ++idxA)
                {
                    const std::size_t nA = optionsByIndex[idxA].size();
                    optCanCoupleIdx[idxA].assign(nA, std::vector<std::uint8_t>(component.size(), 0));
                    for (std::size_t oiA = 0; oiA < nA; ++oiA)
                    {
                        for (std::size_t idxB = 0; idxB < component.size(); ++idxB)
                        {
                            if (idxA == idxB)
                                continue;
                            for (std::size_t oiB = 0; oiB < optionsByIndex[idxB].size(); ++oiB)
                            {
                                if (areChosenMovesCoupled(idxA, oiA, idxB, oiB))
                                {
                                    optCanCoupleIdx[idxA][oiA][idxB] = 1;
                                    break;
                                }
                            }
                        }
                    }
                }
                claimedDestinations.resize(destinationIds.size());
                lockedMoves.reserve(component.size());
                chosenOptIdx.reserve(component.size());
                connVisited.reserve(component.size());
                connQueue.reserve(component.size());
                resolvedTeamBuf.reserve(ctx.problem.actors().size());
            }
        };

        void searchSubgraphAssignments(
            UnifiedSearchContext & ctx,
            std::span<const int> component,
            std::span<const std::size_t> subIndices,
            std::size_t pos,
            CoupledComponentLocks & locks,
            std::unordered_set<std::vector<int>, TeamVectorHash> & seenComp,
            std::vector<std::vector<int>> & batchTrials,
            bool & compWon)
        {
            if (compWon || ctx.work < ctx.replayTariff)
                return;
            if (pos == subIndices.size())
            {
                // Prune disconnected K >= 3 chosen-move tuples before displacement resolution or evaluation.
                if (!locks.isChosenTupleConnected(subIndices))
                    return;
                if (ctx.resolveDisplacementsForLockedTeam(ctx.out.bestTeam, locks.lockedMoves, locks.resolvedTeamBuf) &&
                    !ctx.isKnownLosingTeam(locks.resolvedTeamBuf) &&
                    seenComp.insert(locks.resolvedTeamBuf).second)
                {
                    batchTrials.push_back(locks.resolvedTeamBuf);
                    if (batchTrials.size() >= UNIFIED_PARALLEL_CHUNK_SIZE &&
                        ctx.runBatchFirstImprovement(batchTrials))
                    {
                        compWon = true;
                    }
                }
                return;
            }
            const std::size_t compIdx = subIndices[pos];
            const int slot = component[compIdx];
            const auto & opts = locks.optionsByIndex[compIdx];
            for (std::size_t oi = 0; oi < opts.size(); ++oi)
            {
                const auto & opt = opts[oi];
                if (locks.claimedDestinations[opt.destinationId])
                    continue;
                if (!locks.subHasEnemyHqCap && opt.protectedOccSlot >= 0 &&
                    locks.inSubSlotMask[static_cast<std::size_t>(opt.protectedOccSlot)] == 0)
                {
                    continue;
                }
                // Incremental zero-degree prune: skip option if it cannot couple with any chosen or future vertex in subIndices.
                bool canConnect = false;
                for (std::size_t prev = 0; prev < pos; ++prev)
                {
                    if (locks.areChosenMovesCoupled(subIndices[prev], locks.chosenOptIdx[prev], compIdx, oi))
                    {
                        canConnect = true;
                        break;
                    }
                }
                if (!canConnect)
                {
                    for (std::size_t fut = pos + 1; fut < subIndices.size(); ++fut)
                    {
                        if (locks.optCanCoupleIdx[compIdx][oi][subIndices[fut]] != 0)
                        {
                            canConnect = true;
                            break;
                        }
                    }
                }
                if (!canConnect)
                    continue;
                locks.claimedDestinations[opt.destinationId] = 1;
                locks.lockedMoves.emplace_back(slot, opt.choice);
                locks.chosenOptIdx.push_back(oi);
                searchSubgraphAssignments(ctx, component, subIndices, pos + 1, locks, seenComp, batchTrials, compWon);
                locks.chosenOptIdx.pop_back();
                locks.lockedMoves.pop_back();
                locks.claimedDestinations[opt.destinationId] = 0;
                if (compWon || ctx.work < ctx.replayTariff)
                    return;
            }
        }

        // Canonical Wernicke ESU: visits every connected targetK-vertex induced subgraph exactly once without caps.
        void enumerateConnectedSubgraphsEsu(
            UnifiedSearchContext & ctx,
            std::span<const int> component,
            const std::vector<std::vector<std::size_t>> & compAdj,
            std::size_t root,
            std::size_t targetK,
            std::vector<std::size_t> & sub,
            const std::vector<std::size_t> & ext,
            std::vector<std::uint8_t> & inSub,
            std::vector<std::uint16_t> & subNbrCount,
            CoupledComponentLocks & locks,
            std::unordered_set<std::vector<int>, TeamVectorHash> & seenComp,
            std::vector<std::vector<int>> & batchTrials,
            bool & compWon)
        {
            if (compWon || ctx.work < ctx.replayTariff)
                return;
            if (sub.size() == targetK)
            {
                bool anyDirty = false;
                bool hasHqCap = false;
                for (const std::size_t idx : sub)
                {
                    if (ctx.dirtyCoupledSlots[static_cast<std::size_t>(component[idx])] != 0)
                        anyDirty = true;
                    if (locks.indexHasEnemyHqCap[idx] != 0)
                        hasHqCap = true;
                }
                if (anyDirty)
                {
                    locks.subHasEnemyHqCap = hasHqCap;
                    for (const std::size_t idx : sub)
                        locks.inSubSlotMask[static_cast<std::size_t>(component[idx])] = 1;
                    searchSubgraphAssignments(ctx, component, sub, 0, locks, seenComp, batchTrials, compWon);
                    for (const std::size_t idx : sub)
                        locks.inSubSlotMask[static_cast<std::size_t>(component[idx])] = 0;
                }
                return;
            }
            for (std::size_t ei = 0; ei < ext.size(); ++ei)
            {
                if (compWon || ctx.work < ctx.replayTariff)
                    return;
                const std::size_t w = ext[ei];
                std::vector<std::size_t> nextExt;
                nextExt.reserve(ext.size() - ei + compAdj[w].size());
                for (std::size_t j = ei + 1; j < ext.size(); ++j)
                    nextExt.push_back(ext[j]);
                for (const std::size_t u : compAdj[w])
                {
                    if (u > root && inSub[u] == 0 && subNbrCount[u] == 0)
                        nextExt.push_back(u);
                }
                sub.push_back(w);
                inSub[w] = 1;
                for (const std::size_t u : compAdj[w])
                    ++subNbrCount[u];
                enumerateConnectedSubgraphsEsu(
                    ctx, component, compAdj, root, targetK, sub, nextExt, inSub, subNbrCount,
                    locks, seenComp, batchTrials, compWon);
                for (const std::size_t u : compAdj[w])
                    --subNbrCount[u];
                inSub[w] = 0;
                sub.pop_back();
            }
        }

        bool tryReleaseHandoffShooterSet(
            UnifiedSearchContext & ctx,
            int slotA,
            int optA,
            const MasterCandidate & candA,
            std::span<const int> releaseSlots)
        {
            ctx.trialBuf.assign(ctx.out.bestTeam.begin(), ctx.out.bestTeam.end());
            ctx.trialBuf[static_cast<std::size_t>(slotA)] = optA;
            for (const int s : releaseSlots)
            {
                const auto & actorB = ctx.problem.actors()[static_cast<std::size_t>(s)];
                const int waitB = findInPlaceHoldOrCaptureCandidate(actorB);
                if (waitB == NO_CANDIDATE)
                {
                    return false;
                }
                ctx.trialBuf[static_cast<std::size_t>(s)] = waitB;
            }
            for (const int s : releaseSlots)
            {
                const auto & actorB = ctx.problem.actors()[static_cast<std::size_t>(s)];
                const TilePoint dB =
                    actorB.candidates[static_cast<std::size_t>(ctx.trialBuf[static_cast<std::size_t>(s)])].destination;
                if (openRefinementDestinationTaken(ctx.problem, ctx.trialBuf, s, dB))
                {
                    return false;
                }
            }
            if (openRefinementDestinationTaken(ctx.problem, ctx.trialBuf, slotA, candA.destination))
            {
                return false;
            }
            if (!ctx.allowedByPrior(ctx.trialBuf))
            {
                return false;
            }
            ReplyPassEvaluation econEval;
            const auto score = ctx.evaluator.evaluate(ctx.trialBuf, &ctx.out.bestScore, &econEval);
            if (score.strictlyBetterThan(ctx.out.bestScore))
            {
                ctx.evaluator.commitLastEvalTransportTargets();
                ctx.setBestTeam(ctx.trialBuf);
                ctx.out.bestScore = score;
                ctx.out.bestFireOrders.clear();
                ctx.setBestEconEval(std::move(econEval));
                ++ctx.out.pairImprovements;
                for (const int s : releaseSlots)
                {
                    if (std::ranges::find(ctx.releasedByHandoff, s) == ctx.releasedByHandoff.end())
                    {
                        ctx.releasedByHandoff.push_back(s);
                    }
                }
                return true;
            }
            return false;
        }

        void inspectUnloadDropConflictB(
            const UnifiedSearchContext & ctx,
            const MasterCandidate & candA,
            std::span<const TilePoint> unloadTilesA,
            const MasterCandidate & cB,
            int slotB,
            TilePoint uTileB,
            bool & dropCollidesA,
            bool & allDropsFreeB)
        {
            if (uTileB == cB.destination)
            {
                return;
            }
            if (uTileB == candA.destination ||
                (!unloadTilesA.empty() && tileInVec(std::vector<TilePoint>(unloadTilesA.begin(), unloadTilesA.end()), uTileB)))
            {
                dropCollidesA = true;
            }
            if (ctx.teamIndex.destinationTaken(ctx.out.bestTeam, slotB, uTileB))
            {
                allDropsFreeB = false;
            }
        }

        void collectUnloadTileAndBlocker(
            const UnifiedSearchContext & ctx,
            const MasterCandidate & candA,
            int slotA,
            TilePoint uTile,
            std::vector<TilePoint> & unloadTilesA,
            int & slotB,
            bool & multiDistinctOcc)
        {
            unloadTilesA.push_back(uTile);
            if (uTile == candA.destination)
            {
                return;
            }
            const int occD = ctx.occupantSlotAt(uTile, slotA);
            if (occD >= 0)
            {
                if (slotB < 0)
                {
                    slotB = occD;
                }
                else if (slotB != occD)
                {
                    multiDistinctOcc = true;
                }
            }
        }

        void tryAddDesiredOpenCaptureOpt(
            const UnifiedSearchContext & ctx,
            const MasterActor & capper,
            int capSlot,
            int opt,
            std::vector<int> & desiredOpts)
        {
            if (opt < 0 || opt >= static_cast<int>(capper.candidates.size()) ||
                opt == ctx.out.bestTeam[static_cast<std::size_t>(capSlot)])
            {
                return;
            }
            const auto & c = capper.candidates[static_cast<std::size_t>(opt)];
            if (!c.plannable || !c.capture.has_value() ||
                ctx.isDisallowedPartialCapAbandonAt(capper, c))
            {
                return;
            }
            if (std::ranges::find(desiredOpts, opt) == desiredOpts.end())
            {
                desiredOpts.push_back(opt);
            }
        }
    }

    VacateRankKey UnifiedSearchContext::rankVacateCandidateWithEnemies(
        int uSlot, const MasterCandidate & c, std::span<const TilePoint> enemiesForSlot) const
    {
        const auto & uActor = problem.actors()[static_cast<std::size_t>(uSlot)];
        const int kiU = uActor.knowledgeUnitIndex;
        const auto [minRU, maxRU] = evaluator.unitRangePublic(kiU);
        const int isCap = c.capture.has_value() ? 1 : 0;
        const int isFire = (c.targetUnitId != NO_UNIT || isMissileLaunchBundle(c.source.bundle)) ? 1 : 0;
        const int safe = isSafeForBestTeam(c, uSlot) ? 1 : 0;
        const int offFac = isFriendlyFactoryTile(c.destination) ? 0 : 1;
        const int offProp = isUnownedPropTile(c.destination) ? 0 : 1;
        int inRing = 0;
        if (minRU > 1 && !enemiesForSlot.empty())
        {
            const bool ring = std::ranges::any_of(enemiesForSlot, [&](TilePoint e) {
                const int d = manhattanDistance(c.destination, e);
                return d >= minRU && d <= maxRU;
            });
            const bool jammed = evaluator.isJammedInReachableBlindSpot(kiU, c.destination, minRU, out.bestTeam);
            inRing = (ring && !jammed) ? 1 : 0;
        }
        const int defStars = (local.defense && kiU >= 0 && kiU < static_cast<int>(local.units.size()))
            ? local.defense(kiU, c.destination).stars : 0;
        int objDist = 0;
        if (uActor.stockRow == NO_STOCK_ROW && !enemiesForSlot.empty())
        {
            int bestEnemyState = UNIFIED_UNREACHABLE_COST;
            for (const TilePoint e : enemiesForSlot)
            {
                bestEnemyState = std::min(bestEnemyState, turnSteppedState(kiU, c.destination, e, false));
            }
            objDist = bestEnemyState < UNIFIED_UNREACHABLE_COST ? bestEnemyState : UNIFIED_UNREACHABLE_COST;
        }
        else if (!unownedStrategicProps.empty() || !unownedProps.empty())
        {
            int bestPropState = UNIFIED_UNREACHABLE_COST;
            for (const TilePoint sp : unownedStrategicProps)
            {
                bestPropState = std::min(bestPropState, turnSteppedState(kiU, c.destination, sp, false));
            }
            if (bestPropState >= UNIFIED_UNREACHABLE_COST)
            {
                for (const TilePoint up : unownedProps)
                {
                    bestPropState = std::min(bestPropState, turnSteppedState(kiU, c.destination, up, false));
                }
            }
            objDist = bestPropState < UNIFIED_UNREACHABLE_COST ? bestPropState : 0;
        }
        return VacateRankKey{isCap, isFire, safe, offProp, offFac, inRing, defStars, -objDist};
    }

    const std::vector<TilePoint> & UnifiedSearchContext::cachedVacateEnemies() const
    {
        if (vacateEnemyVersion != bestTeamVersion)
        {
            vacateEnemies = evaluator.liveEnemyPositions(out.bestTeam);
            vacateEnemyVersion = bestTeamVersion;
        }
        return vacateEnemies;
    }

    VacateRankKey UnifiedSearchContext::rankVacateCandidate(int slot, int option) const
    {
        const auto & enemies = cachedVacateEnemies();
        if (vacateRanksBySlot.empty())
            vacateRanksBySlot.resize(problem.actors().size());
        const auto & actor = problem.actors()[static_cast<std::size_t>(slot)];
        auto & ranks = vacateRanksBySlot[static_cast<std::size_t>(slot)];
        if (ranks.empty())
            ranks.resize(actor.candidates.size());
        auto & entry = ranks[static_cast<std::size_t>(option)];
        if (entry.teamVersion != bestTeamVersion)
        {
            entry.rank = rankVacateCandidateWithEnemies(
                slot, actor.candidates[static_cast<std::size_t>(option)], enemies);
            entry.teamVersion = bestTeamVersion;
        }
        return entry.rank;
    }

    bool UnifiedSearchContext::resolveDisplacementsForLockedTeam(
        const std::vector<int> & baseTeam,
        std::span<const std::pair<int, int>> lockedMoves,
        std::vector<int> & outTeam) const
    {
        const std::size_t nActors = problem.actors().size();
        outTeam = baseTeam;
        auto & scratch = dispScratch;
        scratch.locked.assign(nActors, 0);
        scratch.claimedTiles.clear();
        scratch.claimedOffGrid.clear();
        const std::uint32_t claimedGen = nextStamp(scratch.claimedGridStamp, gridCells, scratch.claimedGen);
        bool lockedHasHqCap = false;
        for (const auto & [s, opt] : lockedMoves)
        {
            if (s < 0 || static_cast<std::size_t>(s) >= nActors)
                return false;
            const auto & act = problem.actors()[static_cast<std::size_t>(s)];
            if (opt < 0 || opt >= static_cast<int>(act.candidates.size()) ||
                scratch.locked[static_cast<std::size_t>(s)] != 0)
            {
                return false;
            }
            const auto & c = act.candidates[static_cast<std::size_t>(opt)];
            if (!c.plannable ||
                const_cast<UnifiedSearchContext *>(this)->isDisallowedNoopCondUnload(act, c) ||
                isDisallowedPartialCapAbandonAt(act, c))
            {
                return false;
            }
            if (c.capture.has_value() && isEnemyHqTile(c.destination))
                lockedHasHqCap = true;
            outTeam[static_cast<std::size_t>(s)] = opt;
            scratch.locked[static_cast<std::size_t>(s)] = 1;
            if (!isTransportLoadBundle(c.source.bundle))
            {
                if (!stampTileUnique(*this, scratch.claimedGridStamp, claimedGen, scratch.claimedOffGrid, c.destination))
                    return false;
                scratch.claimedTiles.push_back(c.destination);
                if (isMultiOrSingleUnloadBundle(c.source.bundle))
                {
                    bool dropConflict = false;
                    forEachUnloadTile(c, [&](TilePoint uTile) {
                        if (dropConflict || uTile == c.destination)
                            return;
                        if (!stampTileUnique(*this, scratch.claimedGridStamp, claimedGen, scratch.claimedOffGrid, uTile))
                        {
                            dropConflict = true;
                            return;
                        }
                        scratch.claimedTiles.push_back(uTile);
                    });
                    if (dropConflict)
                        return false;
                }
            }
        }

        const std::vector<DisplacementTileOccupant> * occupiedTiles = nullptr;
        if (&baseTeam == &out.bestTeam)
        {
            // Outgoing choices change only when a slot becomes locked, so the base grid index stays authoritative.
            if (displacementOccupancyVersion != bestTeamVersion)
            {
                indexDisplacementOccupants(*this, baseTeam);
                displacementOccupancyVersion = bestTeamVersion;
            }
            occupiedTiles = &displacementOccupants;
        }

        scratch.displacedSlots.clear();
        if (occupiedTiles != nullptr)
        {
            const std::uint32_t dispGen = nextStamp(scratch.displacedStamp, nActors, scratch.displacedGen);
            for (const TilePoint tile : scratch.claimedTiles)
            {
                if (onSearchGrid(tile))
                {
                    const std::size_t cell = gridCell(tile);
                    if (dispCellStamp[cell] != dispOccupancyGen)
                        continue;
                    const int occ = dispCellSlot[cell];
                    if (occ != MULTI_OCCUPANT_CELL)
                    {
                        const auto occIdx = static_cast<std::size_t>(occ);
                        if (scratch.locked[occIdx] == 0 && scratch.displacedStamp[occIdx] != dispGen)
                        {
                            scratch.displacedStamp[occIdx] = dispGen;
                            scratch.displacedSlots.push_back(occ);
                        }
                        continue;
                    }
                }
                const auto coords = std::pair{tile.x, tile.y};
                auto it = std::ranges::lower_bound(*occupiedTiles, coords, {}, &DisplacementTileOccupant::coordinates);
                for (; it != occupiedTiles->end() && it->coordinates == coords; ++it)
                {
                    const auto occIdx = static_cast<std::size_t>(it->slot);
                    if (scratch.locked[occIdx] == 0 && scratch.displacedStamp[occIdx] != dispGen)
                    {
                        scratch.displacedStamp[occIdx] = dispGen;
                        scratch.displacedSlots.push_back(it->slot);
                    }
                }
            }
            if (scratch.displacedSlots.size() > 1)
                std::sort(scratch.displacedSlots.begin(), scratch.displacedSlots.end());
        }
        else
        {
            for (std::size_t s = 0; s < nActors; ++s)
            {
                if (scratch.locked[s] != 0)
                    continue;
                const auto & act = problem.actors()[s];
                const int ch = outTeam[s];
                if (ch < 0 || ch >= static_cast<int>(act.candidates.size()))
                    continue;
                const auto & c = act.candidates[static_cast<std::size_t>(ch)];
                if (isTransportLoadBundle(c.source.bundle))
                    continue;
                bool displaced = isTileStamped(
                    *this, scratch.claimedGridStamp, claimedGen, scratch.claimedOffGrid, c.destination);
                if (!displaced && isMultiOrSingleUnloadBundle(c.source.bundle))
                {
                    forEachUnloadTile(c, [&](TilePoint uTile) {
                        if (isTileStamped(*this, scratch.claimedGridStamp, claimedGen, scratch.claimedOffGrid, uTile))
                            displaced = true;
                    });
                }
                if (displaced)
                    scratch.displacedSlots.push_back(static_cast<int>(s));
            }
        }

        if (!scratch.displacedSlots.empty())
        {
            if (scratch.parentSlot.size() != nActors)
            {
                scratch.parentSlot.resize(nActors);
                scratch.parentOpt.resize(nActors);
                scratch.bestEdgeKey.resize(nActors);
                scratch.bestEdgeOpt.resize(nActors);
            }
        }

        for (const int startSlot : scratch.displacedSlots)
        {
            if (scratch.locked[static_cast<std::size_t>(startSlot)] != 0)
                continue;
            const auto & startAct = problem.actors()[static_cast<std::size_t>(startSlot)];
            if (!unifiedCanChangeSlot(problem, startAct))
                return false;
            const int startCh = outTeam[static_cast<std::size_t>(startSlot)];
            if (!lockedHasHqCap && startCh >= 0 && startCh < static_cast<int>(startAct.candidates.size()) &&
                isProtectedPartialCapperAt(startAct, startAct.candidates[static_cast<std::size_t>(startCh)].destination))
            {
                return false;
            }
            const std::uint32_t visGen = nextStamp(scratch.visitedStamp, nActors, scratch.visitedGen);
            scratch.visitedStamp[static_cast<std::size_t>(startSlot)] = visGen;
            scratch.parentSlot[static_cast<std::size_t>(startSlot)] = NO_REPLY_PASS_ACTOR;
            scratch.parentOpt[static_cast<std::size_t>(startSlot)] = NO_CANDIDATE;
            scratch.bfsQueue.clear();
            scratch.bfsQueue.push_back(startSlot);
            std::size_t qHead = 0;
            int termSlot = NO_REPLY_PASS_ACTOR;
            int termOpt = NO_CANDIDATE;
            VacateRankKey bestTermKey{-1, -1, -1, -1, -1, -1, -1, std::numeric_limits<int>::min()};

            while (qHead < scratch.bfsQueue.size() && termSlot < 0)
            {
                const std::size_t layerEnd = scratch.bfsQueue.size();
                for (; qHead < layerEnd; ++qHead)
                {
                    const int u = scratch.bfsQueue[qHead];
                    const auto & uAct = problem.actors()[static_cast<std::size_t>(u)];
                    const int curUOpt = outTeam[static_cast<std::size_t>(u)];
                    const std::uint32_t ancGen = nextStamp(scratch.ancestorGridStamp, gridCells, scratch.ancestorGen);
                    scratch.ancestorOffGrid.clear();
                    for (int anc = scratch.parentSlot[static_cast<std::size_t>(u)]; anc >= 0;
                         anc = scratch.parentSlot[static_cast<std::size_t>(anc)])
                    {
                        const auto & ancAct = problem.actors()[static_cast<std::size_t>(anc)];
                        const int ancCh = outTeam[static_cast<std::size_t>(anc)];
                        if (ancCh >= 0 && ancCh < static_cast<int>(ancAct.candidates.size()))
                        {
                            stampTileUnique(*this, scratch.ancestorGridStamp, ancGen, scratch.ancestorOffGrid,
                                            ancAct.candidates[static_cast<std::size_t>(ancCh)].destination);
                        }
                    }
                    const std::uint32_t eGen = nextStamp(scratch.edgeStamp, nActors, scratch.edgeGen);
                    for (int opt = 0; opt < static_cast<int>(uAct.candidates.size()); ++opt)
                    {
                        if (opt == curUOpt)
                            continue;
                        const auto & c = uAct.candidates[static_cast<std::size_t>(opt)];
                        if (!c.plannable ||
                            const_cast<UnifiedSearchContext *>(this)->isDisallowedNoopCondUnload(uAct, c) ||
                            isDisallowedPartialCapAbandonAt(uAct, c) ||
                            !breakthroughDepsMetBest(u, c) ||
                            hasAnyConditionalUnload(uAct, c))
                        {
                            continue;
                        }
                        const bool isLoad = isTransportLoadBundle(c.source.bundle);
                        const bool isUnload = isMultiOrSingleUnloadBundle(c.source.bundle);
                        if (isLoad)
                        {
                            if (isForwardRendezvousLoad(c) && !isForwardRendezvousTransportAt(outTeam, c.origin, c))
                                continue;
                            const auto key = rankVacateCandidate(u, opt);
                            if (termSlot < 0 || key > bestTermKey ||
                                (key == bestTermKey && (u < termSlot || (u == termSlot && opt < termOpt))))
                            {
                                termSlot = u;
                                termOpt = opt;
                                bestTermKey = key;
                            }
                            continue;
                        }
                        if (isTileStamped(*this, scratch.claimedGridStamp, claimedGen, scratch.claimedOffGrid, c.destination))
                            continue;
                        bool claimedDropConflict = false;
                        int nextV = NO_REPLY_PASS_ACTOR;
                        TilePoint vTile = INVALID_TILE;
                        bool multiOccConflict = false;
                        inspectDisplacementTileOcc(
                            *this, outTeam, occupiedTiles, scratch.locked,
                            scratch.ancestorGridStamp, ancGen, scratch.ancestorOffGrid,
                            u, c.destination, nextV, vTile, multiOccConflict);
                        if (isUnload)
                        {
                            forEachUnloadTile(c, [&](TilePoint uTile) {
                                if (uTile == c.destination)
                                    return;
                                if (isTileStamped(*this, scratch.claimedGridStamp, claimedGen, scratch.claimedOffGrid, uTile))
                                {
                                    claimedDropConflict = true;
                                    return;
                                }
                                inspectDisplacementTileOcc(
                                    *this, outTeam, occupiedTiles, scratch.locked,
                                    scratch.ancestorGridStamp, ancGen, scratch.ancestorOffGrid,
                                    u, uTile, nextV, vTile, multiOccConflict);
                            });
                        }
                        if (claimedDropConflict)
                            continue;
                        if (nextV < 0 && !multiOccConflict)
                        {
                            const auto key = rankVacateCandidate(u, opt);
                            if (termSlot < 0 || key > bestTermKey ||
                                (key == bestTermKey && (u < termSlot || (u == termSlot && opt < termOpt))))
                            {
                                termSlot = u;
                                termOpt = opt;
                                bestTermKey = key;
                            }
                            continue;
                        }
                        if (termSlot >= 0 || multiOccConflict || nextV < 0 ||
                            scratch.visitedStamp[static_cast<std::size_t>(nextV)] == visGen)
                        {
                            continue;
                        }
                        const auto & vAct = problem.actors()[static_cast<std::size_t>(nextV)];
                        if (!unifiedCanChangeSlot(problem, vAct) ||
                            (!lockedHasHqCap && isProtectedPartialCapperAt(vAct, vTile)))
                        {
                            continue;
                        }
                        const auto key = rankVacateCandidate(u, opt);
                        const auto nvIdx = static_cast<std::size_t>(nextV);
                        if (scratch.edgeStamp[nvIdx] != eGen || key > scratch.bestEdgeKey[nvIdx] ||
                            (key == scratch.bestEdgeKey[nvIdx] && opt < scratch.bestEdgeOpt[nvIdx]))
                        {
                            scratch.edgeStamp[nvIdx] = eGen;
                            scratch.bestEdgeKey[nvIdx] = key;
                            scratch.bestEdgeOpt[nvIdx] = opt;
                        }
                    }
                    if (termSlot < 0)
                    {
                        for (const int candV : order)
                        {
                            const auto cvIdx = static_cast<std::size_t>(candV);
                            if (scratch.edgeStamp[cvIdx] != eGen || scratch.visitedStamp[cvIdx] == visGen)
                                continue;
                            scratch.visitedStamp[cvIdx] = visGen;
                            scratch.parentSlot[cvIdx] = u;
                            scratch.parentOpt[cvIdx] = scratch.bestEdgeOpt[cvIdx];
                            scratch.bfsQueue.push_back(candV);
                        }
                    }
                }
            }
            if (termSlot < 0)
                return false;
            scratch.chainMoves.clear();
            scratch.chainMoves.emplace_back(termSlot, termOpt);
            for (int cur = termSlot; cur != startSlot; cur = scratch.parentSlot[static_cast<std::size_t>(cur)])
            {
                scratch.chainMoves.emplace_back(scratch.parentSlot[static_cast<std::size_t>(cur)],
                                                scratch.parentOpt[static_cast<std::size_t>(cur)]);
            }
            for (const auto & [cSlot, cOpt] : scratch.chainMoves)
            {
                outTeam[static_cast<std::size_t>(cSlot)] = cOpt;
                scratch.locked[static_cast<std::size_t>(cSlot)] = 1;
                const auto & c = problem.actors()[static_cast<std::size_t>(cSlot)]
                    .candidates[static_cast<std::size_t>(cOpt)];
                if (!isTransportLoadBundle(c.source.bundle))
                {
                    if (stampTileUnique(*this, scratch.claimedGridStamp, claimedGen, scratch.claimedOffGrid, c.destination))
                        scratch.claimedTiles.push_back(c.destination);
                    else
                        return false;
                    if (isMultiOrSingleUnloadBundle(c.source.bundle))
                    {
                        bool chainDropOverlap = false;
                        forEachUnloadTile(c, [&](TilePoint uTile) {
                            if (chainDropOverlap || uTile == c.destination)
                                return;
                            if (stampTileUnique(*this, scratch.claimedGridStamp, claimedGen, scratch.claimedOffGrid, uTile))
                                scratch.claimedTiles.push_back(uTile);
                            else
                                chainDropOverlap = true;
                        });
                        if (chainDropOverlap)
                            return false;
                    }
                }
            }
        }

        if (occupiedTiles != nullptr && dispBaseTeamHasNoOverlap)
        {
            // Unlocked actors keep pairwise-disjoint baseTeam tiles, so only claimedTiles need overlap verification.
            for (const TilePoint tile : scratch.claimedTiles)
            {
                if (!onSearchGrid(tile))
                    continue;
                const std::size_t cell = gridCell(tile);
                if (dispCellStamp[cell] == dispOccupancyGen)
                {
                    const int occ = dispCellSlot[cell];
                    if (occ >= 0 && scratch.locked[static_cast<std::size_t>(occ)] == 0)
                        return false;
                }
            }
            return allowedByPrior(outTeam);
        }

        const std::uint32_t finalGen = nextStamp(scratch.finalOccGridStamp, gridCells, scratch.finalOccGen);
        scratch.finalOccOffGrid.clear();
        for (std::size_t s = 0; s < nActors; ++s)
        {
            const auto & act = problem.actors()[s];
            const int ch = outTeam[s];
            if (ch < 0 || ch >= static_cast<int>(act.candidates.size()))
                return false;
            const auto & c = act.candidates[static_cast<std::size_t>(ch)];
            if (isTransportLoadBundle(c.source.bundle))
                continue;
            if (!stampTileUnique(*this, scratch.finalOccGridStamp, finalGen, scratch.finalOccOffGrid, c.destination))
                return false;
            if (isMultiOrSingleUnloadBundle(c.source.bundle))
            {
                bool dropOverlap = false;
                forEachUnloadTile(c, [&](TilePoint uTile) {
                    if (dropOverlap || uTile == c.destination)
                        return;
                    if (!stampTileUnique(*this, scratch.finalOccGridStamp, finalGen, scratch.finalOccOffGrid, uTile))
                        dropOverlap = true;
                });
                if (dropOverlap)
                    return false;
            }
        }
        return allowedByPrior(outTeam);
    }

    void UnifiedSearchContext::collectAugmentingVacateTrials(
        int slotA, int optA, int slotB, std::vector<std::vector<int>> & outTrials)
    {
        outTrials.clear();
        const auto & actorA = problem.actors()[static_cast<std::size_t>(slotA)];
        const auto & actorB = problem.actors()[static_cast<std::size_t>(slotB)];
        const auto & candA = actorA.candidates[static_cast<std::size_t>(optA)];
        const bool isUnloadA = isMultiOrSingleUnloadBundle(candA.source.bundle);
        std::vector<TilePoint> unloadTilesA;
        if (isUnloadA)
        {
            forEachUnloadTile(candA, [&](TilePoint uTile) { unloadTilesA.push_back(uTile); });
        }
        const TilePoint curDestA =
            actorA.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotA)])].destination;
        std::unordered_set<std::vector<int>, TeamVectorHash> seenLocal;
        const auto addTrial = [&](std::vector<int> && trial) {
            if (isKnownLosingTeam(trial))
            {
                return;
            }
            if (seenLocal.insert(trial).second)
            {
                outTrials.push_back(std::move(trial));
            }
        };
        std::unordered_map<DirectRegimeKey, std::pair<VacateRankKey, int>, DirectRegimeKeyHash> bestDirectByKey;
        std::unordered_map<int, std::pair<VacateRankKey, int>> bestPushPerOcc;
        std::vector<std::pair<VacateRankKey, int>> directSpecialOpts;
        std::vector<std::tuple<TilePoint, int, std::size_t>> directSpecialWaitPos;
        int bestSwapOpt = NO_CANDIDATE;
        VacateRankKey bestSwapKey{};

        for (int optB = 0; optB < static_cast<int>(actorB.candidates.size()); ++optB)
        {
            if (optB == out.bestTeam[static_cast<std::size_t>(slotB)])
            {
                continue;
            }
            const auto & cB = actorB.candidates[static_cast<std::size_t>(optB)];
            if (!cB.plannable || cB.destination == candA.destination ||
                isDisallowedNoopCondUnload(actorB, cB) ||
                isDisallowedPartialCapAbandonAt(actorB, cB) ||
                !breakthroughDepsMetBest(slotB, cB))
            {
                continue;
            }
            if (hasAnyConditionalUnload(actorB, cB) &&
                !areConditionalUnloadPassengersLoaded(actorB, cB, out.bestTeam, slotA))
            {
                continue;
            }
            if (!unloadTilesA.empty() && tileInVec(unloadTilesA, cB.destination))
            {
                continue;
            }
            const bool isLoadB = isTransportLoadBundle(cB.source.bundle);
            if (isLoadB && isForwardRendezvousLoad(cB) && !isForwardRendezvousTransportAt(out.bestTeam, cB.origin, cB))
            {
                continue;
            }
            const bool isUnloadB = isMultiOrSingleUnloadBundle(cB.source.bundle);
            bool dropCollidesA = false;
            bool allDropsFreeB = true;
            if (isUnloadB)
            {
                forEachUnloadTile(cB, [&](TilePoint uTileB) {
                    inspectUnloadDropConflictB(
                        *this, candA, unloadTilesA, cB, slotB, uTileB, dropCollidesA, allDropsFreeB);
                });
            }
            if (dropCollidesA)
            {
                continue;
            }
            const auto key = rankVacateCandidate(slotB, optB);
            const bool directFree = isLoadB ||
                (!teamIndex.destinationTaken(out.bestTeam, slotB, cB.destination) && allDropsFreeB);
            const bool swapsWithA = !isLoadB && cB.destination == curDestA && allDropsFreeB;
            if (directFree || swapsWithA)
            {
                if (cB.capture.has_value() || isEnemyFactoryTile(cB.destination) || isLoadB ||
                    isUnloadB || isRepairOrSupportBundle(cB.source.bundle) ||
                    isMissileLaunchBundle(cB.source.bundle) ||
                    tileInVec(friendlyRepairSites, cB.destination))
                {
                    if (cB.source.bundle.components.empty() && cB.targetUnitId == NO_UNIT && !cB.capture.has_value())
                    {
                        const int fuelB = cB.source.movementFuelCost >= 0
                            ? cB.source.movementFuelCost : std::max(0, cB.source.movementCost);
                        auto itW = std::ranges::find_if(directSpecialWaitPos, [&](const auto & e) {
                            return std::get<0>(e) == cB.destination && std::get<1>(e) == fuelB;
                        });
                        if (itW == directSpecialWaitPos.end())
                        {
                            directSpecialWaitPos.emplace_back(cB.destination, fuelB, directSpecialOpts.size());
                            directSpecialOpts.emplace_back(key, optB);
                        }
                        else
                        {
                            auto & slotEntry = directSpecialOpts[std::get<2>(*itW)];
                            if (key > slotEntry.first || (key == slotEntry.first && optB < slotEntry.second))
                                slotEntry = {key, optB};
                        }
                    }
                    else
                    {
                        directSpecialOpts.emplace_back(key, optB);
                    }
                }
                else if (swapsWithA)
                {
                    if (bestSwapOpt == NO_CANDIDATE || key > bestSwapKey ||
                        (key == bestSwapKey && optB < bestSwapOpt))
                    {
                        bestSwapOpt = optB;
                        bestSwapKey = key;
                    }
                }
                else
                {
                    const auto [rCap, rFire, rSafe, rOffProp, rOffFac, rInRing, rStars, rNegDist] = key;
                    (void)rCap;
                    (void)rFire;
                    (void)rNegDist;
                    const DirectRegimeKey dk{
                        cB.targetUnitId,
                        static_cast<std::uint8_t>(cB.capture.has_value() ? 1 : 0),
                        static_cast<std::uint8_t>(isLoadB ? 1 : 0),
                        static_cast<std::uint8_t>(isUnloadB ? 1 : 0),
                        static_cast<std::uint8_t>(rSafe),
                        static_cast<std::uint8_t>(rOffProp),
                        static_cast<std::uint8_t>(rOffFac),
                        static_cast<std::uint8_t>(rInRing),
                        static_cast<std::uint8_t>(cB.destination == cB.origin ? 1 : 0),
                        static_cast<std::int8_t>(rStars),
                    };
                    auto it = bestDirectByKey.find(dk);
                    if (it == bestDirectByKey.end() || key > it->second.first ||
                        (key == it->second.first && optB < it->second.second))
                    {
                        bestDirectByKey[dk] = {key, optB};
                    }
                }
            }
            else if (!isLoadB)
            {
                const int occC = occupantSlotAt(cB.destination, slotB);
                if (occC >= 0 && occC != slotA &&
                    unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(occC)]))
                {
                    if (!cB.capture.has_value() && cB.targetUnitId == NO_UNIT &&
                        isProtectedPartialCapperAt(problem.actors()[static_cast<std::size_t>(occC)], cB.destination))
                    {
                        continue;
                    }
                    auto it = bestPushPerOcc.find(occC);
                    if (it == bestPushPerOcc.end() || key > it->second.first ||
                        (key == it->second.first && optB < it->second.second))
                    {
                        bestPushPerOcc[occC] = {key, optB};
                    }
                }
            }
        }

        struct RankedDirectOpt
        {
            VacateRankKey key{};
            int priorityTier{0};
            int opt{NO_CANDIDATE};
        };
        std::vector<RankedDirectOpt> orderedDirect;
        orderedDirect.reserve(directSpecialOpts.size() + bestDirectByKey.size() + 1);
        for (const auto & [specialKey, optB] : directSpecialOpts)
        {
            orderedDirect.push_back({specialKey, RANK_DIRECT_SPECIAL_TIER, optB});
        }
        if (bestSwapOpt != NO_CANDIDATE)
        {
            orderedDirect.push_back({bestSwapKey, RANK_DIRECT_SWAP_TIER, bestSwapOpt});
        }
        for (const auto & [_, entry] : bestDirectByKey)
        {
            orderedDirect.push_back({entry.first, 0, entry.second});
        }
        std::stable_sort(orderedDirect.begin(), orderedDirect.end(), [](const RankedDirectOpt & a, const RankedDirectOpt & b) {
            if (a.priorityTier != b.priorityTier)
            {
                return a.priorityTier > b.priorityTier;
            }
            if (a.key != b.key)
            {
                return a.key > b.key;
            }
            return a.opt < b.opt;
        });
        for (const RankedDirectOpt & rd : orderedDirect)
        {
            std::vector<int> trial = out.bestTeam;
            trial[static_cast<std::size_t>(slotA)] = optA;
            trial[static_cast<std::size_t>(slotB)] = rd.opt;
            if (allowedByPrior(trial))
            {
                addTrial(std::move(trial));
            }
        }

        for (const int occC : order)
        {
            const auto it = bestPushPerOcc.find(occC);
            if (it == bestPushPerOcc.end())
            {
                continue;
            }
            const std::array<std::pair<int, int>, 2> lockedPair{{{slotA, optA}, {slotB, it->second.second}}};
            std::vector<int> chainTeam;
            if (!resolveDisplacementsForLockedTeam(out.bestTeam, lockedPair, chainTeam))
            {
                continue;
            }
            addTrial(std::vector<int>(chainTeam));
            int termSlot = -1;
            for (const int s : order)
            {
                if (s == slotA || s == slotB)
                {
                    continue;
                }
                if (chainTeam[static_cast<std::size_t>(s)] != out.bestTeam[static_cast<std::size_t>(s)])
                {
                    termSlot = s;
                }
            }
            if (termSlot >= 0)
            {
                collectBestTermExtensions(*this, chainTeam, slotA, slotB, termSlot, addTrial);
            }
        }
    }

    void UnifiedSearchContext::runUnownedPropertyBlockerVacatePass()
    {
        if (work < replayTariff)
        {
            return;
        }
        std::vector<std::vector<int>> vacateTrials;
        for (const int capSlot : order)
        {
            if (work < replayTariff)
            {
                break;
            }
            const auto & capActor = problem.actors()[static_cast<std::size_t>(capSlot)];
            if (capActor.stockRow == NO_STOCK_ROW)
            {
                continue;
            }
            for (int optCap = 0; optCap < static_cast<int>(capActor.candidates.size()); ++optCap)
            {
                if (optCap == out.bestTeam[static_cast<std::size_t>(capSlot)])
                {
                    continue;
                }
                if (work < replayTariff)
                {
                    break;
                }
                const auto & candCap = capActor.candidates[static_cast<std::size_t>(optCap)];
                if (!candCap.plannable || !candCap.capture.has_value() ||
                    isDisallowedPartialCapAbandonAt(capActor, candCap))
                {
                    continue;
                }
                const int bSlot = occupantSlotAt(candCap.destination, capSlot);
                if (bSlot < 0)
                {
                    continue;
                }
                const auto & blocker = problem.actors()[static_cast<std::size_t>(bSlot)];
                if (!unifiedCanChangeSlot(problem, blocker))
                {
                    continue;
                }
                const auto & curBlockerCand =
                    blocker.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(bSlot)])];
                if (curBlockerCand.capture.has_value() ||
                    isProtectedPartialCapperAt(blocker, candCap.destination))
                {
                    continue;
                }
                collectAugmentingVacateTrials(capSlot, optCap, bSlot, vacateTrials);
                bool freedCap = false;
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
                        freedCap = true;
                        return true;
                    });
                if (freedCap)
                {
                    ++out.pairImprovements;
                }
            }
        }
    }

    namespace
    {
        void syncSeenVacatePass(
            std::uint64_t bestVersion, std::uint64_t & seenVersion,
            std::unordered_set<std::vector<int>, TeamVectorHash> & seenLosing)
        {
            if (bestVersion != seenVersion)
            {
                seenLosing.clear();
                seenVersion = bestVersion;
            }
        }

        void flushUnblockedVacateTrials(
            UnifiedSearchContext & ctx, std::vector<std::vector<int>> & unblockedTrials,
            std::uint64_t & seenVersion,
            std::unordered_set<std::vector<int>, TeamVectorHash> & seenLosing)
        {
            if (unblockedTrials.empty())
                return;
            syncSeenVacatePass(ctx.bestTeamVersion, seenVersion, seenLosing);
            bool improvedUnblocked = false;
            ctx.runParallelCandidates(
                unblockedTrials.size(), ctx.out.bestScore,
                [&]() { return ctx.evaluator.evalCount() < ctx.maxEvals && ctx.work >= ctx.replayTariff; },
                [&](std::vector<int> & buf, std::size_t ui) { buf = unblockedTrials[ui]; },
                [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                    ReplyPassEvaluation && econEval) {
                    const std::vector<int> prevTeam = ctx.out.bestTeam;
                    const UnifiedTeamScore prevScore = ctx.out.bestScore;
                    ctx.setBestTeam(trial);
                    ctx.out.bestScore = score;
                    ctx.out.bestFireOrders.clear();
                    ctx.setBestEconEval(std::move(econEval));
                    ++ctx.out.pairImprovements;
                    ctx.markVacateDeltaDirty(prevTeam, prevScore);
                    improvedUnblocked = true;
                    return true;
                });
            if (!improvedUnblocked && ctx.evaluator.evalCount() < ctx.maxEvals && ctx.work >= ctx.replayTariff)
                seenLosing.insert(unblockedTrials.begin(), unblockedTrials.end());
            else
                syncSeenVacatePass(ctx.bestTeamVersion, seenVersion, seenLosing);
            unblockedTrials.clear();
        }
    } // namespace

    int UnifiedSearchContext::runGeneralVacateAndCyclePass()
    {
        if (bestTeamVersion == lastVacateVersion)
        {
            return 0;
        }
        syncDirtyVacateSlots();
        const int beforeImp = out.pairImprovements;
        bool hitBudgetStop = false;
        std::vector<std::vector<int>> vacateTrials;
        std::vector<std::vector<int>> unblockedTrials;
        // Deduplicate symmetric swaps/cycles within the same bestTeamVersion when persistent losing cache is disabled.
        std::unordered_set<std::vector<int>, TeamVectorHash> seenPassLosing;
        std::uint64_t seenPassVersion = bestTeamVersion;
        if (slotVacateCleanVersion.size() != problem.actors().size() ||
            slotVacateCleanEpoch != evaluator.primaryStateEpoch() ||
            slotVacateCleanFireOrders != out.bestFireOrders)
        {
            slotVacateCleanVersion.assign(problem.actors().size(), 0);
            slotVacateCleanEpoch = evaluator.primaryStateEpoch();
            slotVacateCleanFireOrders = out.bestFireOrders;
        }
        for (const int slotA : order)
        {
            if (evaluator.evalCount() >= maxEvals || work < replayTariff)
            {
                hitBudgetStop = true;
                break;
            }
            const std::uint64_t slotStartVersion = bestTeamVersion;
            const std::uint64_t slotStartEpoch = evaluator.primaryStateEpoch();
            if (slotVacateCleanEpoch != slotStartEpoch || slotVacateCleanFireOrders != out.bestFireOrders)
            {
                slotVacateCleanVersion.assign(problem.actors().size(), 0);
                slotVacateCleanEpoch = slotStartEpoch;
                slotVacateCleanFireOrders = out.bestFireOrders;
            }
            if (!disableDirtyDescent &&
                slotVacateCleanVersion[static_cast<std::size_t>(slotA)] == slotStartVersion)
            {
                continue;
            }
            if (dirtyVacateSlots[static_cast<std::size_t>(slotA)] == 0)
            {
                continue;
            }
            const auto & actorA = problem.actors()[static_cast<std::size_t>(slotA)];
            const int curOptA = out.bestTeam[static_cast<std::size_t>(slotA)];
            const auto & curCandA = actorA.candidates[static_cast<std::size_t>(curOptA)];
            const auto curRankA = rankVacateCandidate(slotA, curOptA);
            const auto [cCapA, cFireA, cSafeA, cOffPropA, cOffFacA, cInRingA, cStarsA, cNegDistA] = curRankA;
            (void)cCapA;
            (void)cFireA;
            const bool curOnOwnFac = isFriendlyFactoryTile(curCandA.destination);
            std::vector<int> pairOptsA;
            pairOptsA.reserve(actorA.candidates.size());
            struct BlockedTileEntry
            {
                TilePoint tile{INVALID_TILE};
                VacateRankKey key{};
                int opt{NO_CANDIDATE};
            };
            std::vector<BlockedTileEntry> bestBlockedByTile;
            const std::uint32_t blkGen = nextStamp(blockedTileStamp, gridCells, blockedTileGen);
            if (blockedTileIdx.size() != gridCells)
                blockedTileIdx.resize(gridCells);
            for (int optA = 0; optA < static_cast<int>(actorA.candidates.size()); ++optA)
            {
                if (optA == curOptA)
                {
                    continue;
                }
                const auto & c = actorA.candidates[static_cast<std::size_t>(optA)];
                if (!c.plannable || isDisallowedPartialCapAbandonAt(actorA, c) ||
                    isDisallowedNoopCondUnload(actorA, c) || !breakthroughDepsMetBest(slotA, c))
                {
                    continue;
                }
                const bool isLoadedUnload = isMultiOrSingleUnloadBundle(c.source.bundle) &&
                    !hasAnyConditionalUnload(actorA, c);
                const bool isEnemyFacTakeover = !isTransportLoadBundle(c.source.bundle) &&
                    isEnemyFactoryTile(c.destination) && occupantSlotAt(c.destination, slotA) >= 0;
                if (c.capture.has_value() || c.targetUnitId != NO_UNIT || isLoadedUnload ||
                    isEnemyFacTakeover || isMissileLaunchBundle(c.source.bundle))
                {
                    pairOptsA.push_back(optA);
                    continue;
                }
                if (isTransportLoadBundle(c.source.bundle))
                {
                    continue;
                }
                if (isFriendlyFactoryTile(c.destination) && !curOnOwnFac)
                {
                    continue;
                }
                const int occ = occupantSlotAt(c.destination, slotA);
                if (occ < 0)
                {
                    continue;
                }
                const auto & occActor = problem.actors()[static_cast<std::size_t>(occ)];
                if (!unifiedCanChangeSlot(problem, occActor))
                {
                    continue;
                }
                const auto & occCand = occActor.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(occ)])];
                if (occCand.capture.has_value() || isProtectedPartialCapperAt(occActor, c.destination))
                {
                    continue;
                }
                const auto rk = rankVacateCandidate(slotA, optA);
                const auto [rCap, rFire, rSafe, rOffProp, rOffFac, rInRing, rStars, rNegDist] = rk;
                (void)rCap;
                (void)rFire;
                if (!curOnOwnFac &&
                    rSafe <= cSafeA && rOffProp <= cOffPropA && rOffFac <= cOffFacA &&
                    rInRing <= cInRingA && rStars <= cStarsA && rNegDist <= cNegDistA)
                {
                    continue;
                }
                if (occCand.targetUnitId != NO_UNIT &&
                    rSafe <= cSafeA && rInRing <= cInRingA && rStars <= cStarsA)
                {
                    continue;
                }
                if (onSearchGrid(c.destination))
                {
                    const std::size_t cell = gridCell(c.destination);
                    if (blockedTileStamp[cell] != blkGen)
                    {
                        blockedTileStamp[cell] = blkGen;
                        blockedTileIdx[cell] = bestBlockedByTile.size();
                        bestBlockedByTile.push_back({c.destination, rk, optA});
                    }
                    else
                    {
                        auto & entry = bestBlockedByTile[blockedTileIdx[cell]];
                        if (rk > entry.key || (rk == entry.key && optA < entry.opt))
                        {
                            entry.key = rk;
                            entry.opt = optA;
                        }
                    }
                }
                else
                {
                    auto bIt = std::ranges::find_if(bestBlockedByTile, [&](const BlockedTileEntry & e) {
                        return e.tile == c.destination;
                    });
                    if (bIt == bestBlockedByTile.end())
                    {
                        bestBlockedByTile.push_back({c.destination, rk, optA});
                    }
                    else if (rk > bIt->key || (rk == bIt->key && optA < bIt->opt))
                    {
                        bIt->key = rk;
                        bIt->opt = optA;
                    }
                }
            }
            std::stable_sort(bestBlockedByTile.begin(), bestBlockedByTile.end(),
                             [](const BlockedTileEntry & a, const BlockedTileEntry & b) {
                                 if (a.key != b.key)
                                 {
                                     return a.key > b.key;
                                 }
                                 return a.opt < b.opt;
                             });
            for (const BlockedTileEntry & be : bestBlockedByTile)
            {
                if (std::ranges::find(pairOptsA, be.opt) == pairOptsA.end())
                {
                    pairOptsA.push_back(be.opt);
                }
            }
            unblockedTrials.clear();
            for (const int optA : pairOptsA)
            {
                if (optA == out.bestTeam[static_cast<std::size_t>(slotA)])
                {
                    continue;
                }
                if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                {
                    hitBudgetStop = true;
                    break;
                }
                const auto & candA = actorA.candidates[static_cast<std::size_t>(optA)];
                if (!candA.plannable)
                {
                    continue;
                }
                const bool isUnloadA = isMultiOrSingleUnloadBundle(candA.source.bundle);
                int slotB = occupantSlotAt(candA.destination, slotA);
                bool multiDistinctOcc = false;
                std::vector<TilePoint> unloadTilesA;
                if (isUnloadA)
                {
                    forEachUnloadTile(candA, [&](TilePoint uTile) {
                        collectUnloadTileAndBlocker(
                            *this, candA, slotA, uTile, unloadTilesA, slotB, multiDistinctOcc);
                    });
                }
                if (slotB < 0)
                {
                    bool allFreeA = !teamIndex.destinationTaken(out.bestTeam, slotA, candA.destination);
                    for (const TilePoint uTile : unloadTilesA)
                    {
                        if (uTile != candA.destination && teamIndex.destinationTaken(out.bestTeam, slotA, uTile))
                        {
                            allFreeA = false;
                        }
                    }
                    if ((candA.capture.has_value() || candA.targetUnitId != NO_UNIT || isUnloadA ||
                         isMissileLaunchBundle(candA.source.bundle)) && allFreeA)
                    {
                        syncSeenVacatePass(bestTeamVersion, seenPassVersion, seenPassLosing);
                        trialBuf.assign(out.bestTeam.begin(), out.bestTeam.end());
                        trialBuf[static_cast<std::size_t>(slotA)] = optA;
                        if (!isKnownLosingTeam(trialBuf) &&
                            !seenPassLosing.contains(trialBuf) && allowedByPrior(trialBuf))
                        {
                            unblockedTrials.push_back(trialBuf);
                        }
                    }
                    continue;
                }
                flushUnblockedVacateTrials(*this, unblockedTrials, seenPassVersion, seenPassLosing);
                if (optA == out.bestTeam[static_cast<std::size_t>(slotA)])
                {
                    continue;
                }
                if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                {
                    hitBudgetStop = true;
                    break;
                }
                if (multiDistinctOcc)
                {
                    syncSeenVacatePass(bestTeamVersion, seenPassVersion, seenPassLosing);
                    const std::array<std::pair<int, int>, 1> lockedA{{{slotA, optA}}};
                    std::vector<int> multiTeam;
                    if (resolveDisplacementsForLockedTeam(out.bestTeam, lockedA, multiTeam) &&
                        !isKnownLosingTeam(multiTeam) &&
                        !seenPassLosing.contains(multiTeam))
                    {
                        ReplyPassEvaluation econEval;
                        const std::uint64_t multiPrimaryEpoch = evaluator.primaryStateEpoch();
                        const std::uint64_t multiTieBreakEpoch = evaluator.tieBreakStateEpoch();
                        const auto score = evaluator.evaluate(multiTeam, &out.bestScore, &econEval);
                        if (score.strictlyBetterThan(out.bestScore))
                        {
                            const std::vector<int> prevTeam = out.bestTeam;
                            const UnifiedTeamScore prevScore = out.bestScore;
                            evaluator.commitLastEvalTransportTargets();
                            syncLosingTeamsCache();
                            setBestTeam(multiTeam);
                            out.bestScore = score;
                            out.bestFireOrders.clear();
                            setBestEconEval(std::move(econEval));
                            ++out.pairImprovements;
                            markVacateDeltaDirty(prevTeam, prevScore);
                            syncSeenVacatePass(bestTeamVersion, seenPassVersion, seenPassLosing);
                        }
                        else
                        {
                            recordLosingTeam(multiTeam, multiPrimaryEpoch, multiTieBreakEpoch, score, out.bestScore);
                            seenPassLosing.insert(multiTeam);
                        }
                    }
                    continue;
                }
                if (!unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(slotB)]))
                {
                    continue;
                }
                const auto & actorB = problem.actors()[static_cast<std::size_t>(slotB)];
                bool hitsProtectedCapper = isProtectedPartialCapperAt(actorB, candA.destination);
                if (!hitsProtectedCapper)
                {
                    for (const TilePoint uTile : unloadTilesA)
                    {
                        if (isProtectedPartialCapperAt(actorB, uTile))
                        {
                            hitsProtectedCapper = true;
                            break;
                        }
                    }
                }
                if (!candA.capture.has_value() && candA.targetUnitId == NO_UNIT && hitsProtectedCapper)
                {
                    continue;
                }
                syncSeenVacatePass(bestTeamVersion, seenPassVersion, seenPassLosing);
                collectAugmentingVacateTrials(slotA, optA, slotB, vacateTrials);
                std::erase_if(vacateTrials, [&](const std::vector<int> & t) { return seenPassLosing.contains(t); });
                if (vacateTrials.empty())
                {
                    continue;
                }
                bool improvedChain = false;
                const std::vector<int> prevChainTeam = out.bestTeam;
                const UnifiedTeamScore prevChainScore = out.bestScore;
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
                        improvedChain = true;
                        return true;
                    });
                if (improvedChain)
                {
                    ++out.pairImprovements;
                    markVacateDeltaDirty(prevChainTeam, prevChainScore);
                    syncSeenVacatePass(bestTeamVersion, seenPassVersion, seenPassLosing);
                }
                else if (evaluator.evalCount() < maxEvals && work >= replayTariff)
                {
                    seenPassLosing.insert(vacateTrials.begin(), vacateTrials.end());
                }
            }
            flushUnblockedVacateTrials(*this, unblockedTrials, seenPassVersion, seenPassLosing);
            if (!hitBudgetStop && bestTeamVersion == slotStartVersion &&
                evaluator.primaryStateEpoch() == slotStartEpoch &&
                slotVacateCleanFireOrders == out.bestFireOrders &&
                evaluator.evalCount() < maxEvals && work >= replayTariff)
            {
                slotVacateCleanVersion[static_cast<std::size_t>(slotA)] = slotStartVersion;
            }
        }
        bool allSlotsCleanAtHead = !hitBudgetStop &&
            slotVacateCleanEpoch == evaluator.primaryStateEpoch() &&
            slotVacateCleanFireOrders == out.bestFireOrders;
        if (allSlotsCleanAtHead && !disableDirtyDescent)
        {
            for (const int s : order)
            {
                if (slotVacateCleanVersion[static_cast<std::size_t>(s)] != bestTeamVersion)
                {
                    allSlotsCleanAtHead = false;
                    break;
                }
            }
        }
        else
        {
            allSlotsCleanAtHead = false;
        }
        if ((out.pairImprovements == beforeImp || allSlotsCleanAtHead) && !hitBudgetStop)
        {
            lastVacateVersion = bestTeamVersion;
            lastVacateTeam = out.bestTeam;
            lastVacateFireOrders = out.bestFireOrders;
            lastVacateScore = out.bestScore;
            hasLastVacateState = true;
        }
        return out.pairImprovements - beforeImp;
    }

    void UnifiedSearchContext::runEnemyFactoryRefillPass()
    {
        if (enemyFactories.empty() || evaluator.evalCount() >= maxEvals || work < replayTariff)
        {
            return;
        }
        for (const TilePoint efTile : enemyFactories)
        {
            if (evaluator.evalCount() >= maxEvals || work < replayTariff)
            {
                break;
            }
            const int holderSlot = occupantSlotAt(efTile, -1);
            if (holderSlot >= 0)
            {
                const auto & holder = problem.actors()[static_cast<std::size_t>(holderSlot)];
                if (!unifiedCanChangeSlot(problem, holder))
                {
                    continue;
                }
                std::vector<int> holderMoveOpts;
                int bestFreeSafe = NO_CANDIDATE;
                VacateRankKey bestFreeSafeKey{};
                int bestFreeUnsafe = NO_CANDIDATE;
                VacateRankKey bestFreeUnsafeKey{};
                std::map<std::int32_t, std::pair<VacateRankKey, int>> bestFireByTgt;
                std::unordered_map<int, std::pair<VacateRankKey, int>> bestPushByOcc;
                for (int optH = 0; optH < static_cast<int>(holder.candidates.size()); ++optH)
                {
                    if (optH == out.bestTeam[static_cast<std::size_t>(holderSlot)])
                    {
                        continue;
                    }
                    const auto & cH = holder.candidates[static_cast<std::size_t>(optH)];
                    if (!cH.plannable || cH.destination == efTile ||
                        isDisallowedNoopCondUnload(holder, cH) ||
                        isDisallowedPartialCapAbandonAt(holder, cH) ||
                        !breakthroughDepsMetBest(holderSlot, cH))
                    {
                        continue;
                    }
                    if (hasAnyConditionalUnload(holder, cH))
                    {
                        continue;
                    }
                    const auto key = rankVacateCandidate(holderSlot, optH);
                    if (cH.capture.has_value() || isEnemyFactoryTile(cH.destination))
                    {
                        holderMoveOpts.push_back(optH);
                    }
                    else if (cH.targetUnitId != NO_UNIT)
                    {
                        auto it = bestFireByTgt.find(cH.targetUnitId);
                        if (it == bestFireByTgt.end() || key > it->second.first ||
                            (key == it->second.first && optH < it->second.second))
                        {
                            bestFireByTgt[cH.targetUnitId] = {key, optH};
                        }
                    }
                    else if (!teamIndex.destinationTaken(out.bestTeam, holderSlot, cH.destination))
                    {
                        if (isSafeForBestTeam(cH, holderSlot))
                        {
                            if (bestFreeSafe == NO_CANDIDATE || key > bestFreeSafeKey ||
                                (key == bestFreeSafeKey && optH < bestFreeSafe))
                            {
                                bestFreeSafe = optH;
                                bestFreeSafeKey = key;
                            }
                        }
                        else if (bestFreeUnsafe == NO_CANDIDATE || key > bestFreeUnsafeKey ||
                                 (key == bestFreeUnsafeKey && optH < bestFreeUnsafe))
                        {
                            bestFreeUnsafe = optH;
                            bestFreeUnsafeKey = key;
                        }
                    }
                    else
                    {
                        const int occ = occupantSlotAt(cH.destination, holderSlot);
                        if (occ >= 0 && unifiedCanChangeSlot(problem, problem.actors()[static_cast<std::size_t>(occ)]))
                        {
                            auto it = bestPushByOcc.find(occ);
                            if (it == bestPushByOcc.end() || key > it->second.first ||
                                (key == it->second.first && optH < it->second.second))
                            {
                                bestPushByOcc[occ] = {key, optH};
                            }
                        }
                    }
                }
                for (const auto & [_, entry] : bestFireByTgt)
                {
                    holderMoveOpts.push_back(entry.second);
                }
                if (bestFreeSafe != NO_CANDIDATE)
                {
                    holderMoveOpts.push_back(bestFreeSafe);
                }
                else if (bestFreeUnsafe != NO_CANDIDATE)
                {
                    holderMoveOpts.push_back(bestFreeUnsafe);
                }
                for (const int occ : order)
                {
                    if (const auto it = bestPushByOcc.find(occ); it != bestPushByOcc.end())
                    {
                        holderMoveOpts.push_back(it->second.second);
                    }
                }
                if (holderMoveOpts.empty())
                {
                    continue;
                }
                std::vector<std::pair<VacateRankKey, int>> rankedHolderOpts;
                rankedHolderOpts.reserve(holderMoveOpts.size());
                for (const int optH : holderMoveOpts)
                {
                    rankedHolderOpts.emplace_back(
                        rankVacateCandidate(holderSlot, optH),
                        optH);
                }
                std::stable_sort(rankedHolderOpts.begin(), rankedHolderOpts.end(),
                                 [](const auto & a, const auto & b) {
                                     if (a.first != b.first)
                                     {
                                         return a.first > b.first;
                                     }
                                     return a.second < b.second;
                                 });
                for (std::size_t hi = 0; hi < rankedHolderOpts.size(); ++hi)
                {
                    holderMoveOpts[hi] = rankedHolderOpts[hi].second;
                }

                std::vector<std::vector<std::pair<int, int>>> refillChains;
                std::vector<std::pair<int, int>> curRefill;
                std::vector<std::uint8_t> inRefill(problem.actors().size(), 0);
                inRefill[static_cast<std::size_t>(holderSlot)] = 1;
                collectBackwardFactoryRefills(*this, efTile, holderSlot, efTile, inRefill, curRefill, refillChains);
                std::vector<std::vector<int>> handoffTrials;
                std::unordered_set<std::vector<int>, TeamVectorHash> seenHandoffs;
                for (const auto & rChain : refillChains)
                {
                    for (const int optH : holderMoveOpts)
                    {
                        std::vector<std::pair<int, int>> lockedAll = rChain;
                        lockedAll.emplace_back(holderSlot, optH);
                        std::vector<int> resolvedTeam;
                        if (resolveDisplacementsForLockedTeam(out.bestTeam, lockedAll, resolvedTeam) &&
                            !isKnownLosingTeam(resolvedTeam) &&
                            seenHandoffs.insert(resolvedTeam).second)
                        {
                            handoffTrials.push_back(std::move(resolvedTeam));
                        }
                    }
                }
                bool handedOff = false;
                runParallelCandidates(
                    handoffTrials.size(), out.bestScore,
                    [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                    [&](std::vector<int> & buf, std::size_t hi) { buf = handoffTrials[hi]; },
                    [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                        ReplyPassEvaluation && econEval) {
                        setBestTeam(trial);
                        out.bestScore = score;
                        out.bestFireOrders.clear();
                        setBestEconEval(std::move(econEval));
                        handedOff = true;
                        return true;
                    });
                if (handedOff)
                {
                    ++out.pairImprovements;
                }
            }
            else
            {
                std::vector<std::pair<int, int>> occupyOpts;
                for (const int relSlot : order)
                {
                    const auto & relActor = problem.actors()[static_cast<std::size_t>(relSlot)];
                    for (int optR = 0; optR < static_cast<int>(relActor.candidates.size()); ++optR)
                    {
                        if (optR == out.bestTeam[static_cast<std::size_t>(relSlot)])
                        {
                            continue;
                        }
                        const auto & cR = relActor.candidates[static_cast<std::size_t>(optR)];
                        if (!cR.plannable || cR.destination != efTile ||
                            isTransportLoadBundle(cR.source.bundle) ||
                            isDisallowedNoopCondUnload(relActor, cR) ||
                            isDisallowedPartialCapAbandonAt(relActor, cR) ||
                            !breakthroughDepsMetBest(relSlot, cR))
                        {
                            continue;
                        }
                        occupyOpts.emplace_back(relSlot, optR);
                    }
                }
                bool blockedOpenFac = false;
                runParallelCandidates(
                    occupyOpts.size(), out.bestScore,
                    [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                    [&](std::vector<int> & buf, std::size_t oi) {
                        buf[static_cast<std::size_t>(occupyOpts[oi].first)] = occupyOpts[oi].second;
                    },
                    [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                        ReplyPassEvaluation && econEval) {
                        setBestTeam(trial);
                        out.bestScore = score;
                        out.bestFireOrders.clear();
                        setBestEconEval(std::move(econEval));
                        blockedOpenFac = true;
                        return true;
                    });
                if (blockedOpenFac)
                {
                    ++out.pairImprovements;
                }
            }
        }
    }

    void UnifiedSearchContext::runOpenCaptureHelperPass()
    {
        if (evaluator.evalCount() >= maxEvals || work < replayTariff)
        {
            return;
        }
        for (const int capSlot : order)
        {
            if (evaluator.evalCount() >= maxEvals || work < replayTariff)
            {
                break;
            }
            const auto & capper = problem.actors()[static_cast<std::size_t>(capSlot)];
            if (capper.stockRow == NO_STOCK_ROW)
            {
                continue;
            }
            std::vector<int> desiredOpts;
            if (!stockProposed.empty() && capSlot < static_cast<int>(stockProposed.size()))
            {
                tryAddDesiredOpenCaptureOpt(
                    *this, capper, capSlot, stockProposed[static_cast<std::size_t>(capSlot)], desiredOpts);
            }
            for (int opt = 0; opt < static_cast<int>(capper.candidates.size()); ++opt)
            {
                tryAddDesiredOpenCaptureOpt(*this, capper, capSlot, opt, desiredOpts);
            }
            if (desiredOpts.empty())
            {
                continue;
            }
            for (const int desiredOpt : desiredOpts)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                {
                    break;
                }
                if (desiredOpt == out.bestTeam[static_cast<std::size_t>(capSlot)])
                {
                    continue;
                }
                const TilePoint capDest = capper.candidates[static_cast<std::size_t>(desiredOpt)].destination;
                if (teamIndex.destinationTaken(out.bestTeam, capSlot, capDest))
                {
                    continue;
                }
                const TilePoint curCapDest =
                    capper.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(capSlot)])].destination;
                bool capImproved = false;
                for (const int helperSlot : order)
                {
                    if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                    {
                        break;
                    }
                    const auto & helper = problem.actors()[static_cast<std::size_t>(helperSlot)];
                    if (helperSlot == capSlot)
                    {
                        continue;
                    }
                    std::vector<int> helperOpts;
                    for (int optH = 0; optH < static_cast<int>(helper.candidates.size()); ++optH)
                    {
                        if (optH == out.bestTeam[static_cast<std::size_t>(helperSlot)])
                        {
                            continue;
                        }
                        const auto & candH = helper.candidates[static_cast<std::size_t>(optH)];
                        if (!candH.plannable || candH.destination == capDest ||
                            isDisallowedNoopCondUnload(helper, candH) ||
                            isDisallowedPartialCapAbandonAt(helper, candH))
                        {
                            continue;
                        }
                        const bool takesVacatedCapTile = candH.destination == curCapDest && curCapDest != capDest;
                        if (!takesVacatedCapTile &&
                            teamIndex.destinationTaken(out.bestTeam, helperSlot, candH.destination))
                        {
                            continue;
                        }
                        if (!takesVacatedCapTile && candH.targetUnitId == NO_UNIT &&
                            !evaluator.canScreenCaptureTile(helper.knowledgeUnitIndex, candH.destination, capDest))
                        {
                            continue;
                        }
                        helperOpts.push_back(optH);
                    }
                    std::stable_sort(helperOpts.begin(), helperOpts.end(), [&](int a, int b) {
                        const bool vacA = helper.candidates[static_cast<std::size_t>(a)].destination == curCapDest;
                        const bool vacB = helper.candidates[static_cast<std::size_t>(b)].destination == curCapDest;
                        if (vacA != vacB)
                        {
                            return vacA > vacB;
                        }
                        return a < b;
                    });
                    runParallelCandidates(
                        helperOpts.size(), out.bestScore,
                        [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                        [&](std::vector<int> & buf, std::size_t hi) {
                            buf[static_cast<std::size_t>(capSlot)] = desiredOpt;
                            buf[static_cast<std::size_t>(helperSlot)] = helperOpts[hi];
                        },
                        [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                            ReplyPassEvaluation && econEval) {
                            setBestTeam(trial);
                            out.bestScore = score;
                            out.bestFireOrders.clear();
                            setBestEconEval(std::move(econEval));
                            ++out.pairImprovements;
                            capImproved = true;
                            return false;
                        });
                    if (capImproved)
                    {
                        break;
                    }
                }
                if (capImproved)
                {
                    break;
                }
            }
        }
    }

    void UnifiedSearchContext::runE0RetreatAndPlugSwapPass()
    {
        if (evaluator.evalCount() >= maxEvals || work < replayTariff || !bestEconEval.valued())
        {
            return;
        }
        const auto actorTakesE0Damage = [&](int slot) {
            for (const auto & ae : bestEconEval.actors)
            {
                if (ae.actorSlot == slot)
                {
                    return ae.stepsAfterReply < ae.stepsAfterOwnActions;
                }
            }
            return false;
        };
        for (const int slotA : order)
        {
            if (evaluator.evalCount() >= maxEvals || work < replayTariff)
            {
                break;
            }
            const auto & actorA = problem.actors()[static_cast<std::size_t>(slotA)];
            const auto & curCandA = actorA.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotA)])];
            if (curCandA.capture.has_value() || !actorTakesE0Damage(slotA))
            {
                continue;
            }
            const std::vector<int> safeOptsA = collectSafeRetreatOptsFor(*this, slotA);
            if (safeOptsA.empty())
            {
                continue;
            }

            // Pass A: simultaneous retreat for E0-exposed pairs and K-unit chains via displacement resolver.
            bool passAImproved = false;
            for (const int slotB : order)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                {
                    break;
                }
                if (slotB == slotA)
                {
                    continue;
                }
                const auto & actorB = problem.actors()[static_cast<std::size_t>(slotB)];
                const auto & curCandB = actorB.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotB)])];
                if (curCandB.capture.has_value() || isSafeForBestTeam(curCandB, slotB))
                {
                    continue;
                }
                const std::vector<int> safeOptsB = collectSafeRetreatOptsFor(*this, slotB);
                if (safeOptsB.empty())
                {
                    continue;
                }
                std::vector<std::vector<int>> retreatTrials;
                std::unordered_set<std::vector<int>, TeamVectorHash> seenRetreat;
                for (const int optA : safeOptsA)
                {
                    const TilePoint destA = actorA.candidates[static_cast<std::size_t>(optA)].destination;
                    for (const int optB : safeOptsB)
                    {
                        const TilePoint destB = actorB.candidates[static_cast<std::size_t>(optB)].destination;
                        if (destA == destB)
                        {
                            continue;
                        }
                        const std::array<std::pair<int, int>, 2> lockedPair{{{slotA, optA}, {slotB, optB}}};
                        std::vector<int> resolvedTeam;
                        if (resolveDisplacementsForLockedTeam(out.bestTeam, lockedPair, resolvedTeam) &&
                            !isKnownLosingTeam(resolvedTeam) &&
                            seenRetreat.insert(resolvedTeam).second)
                        {
                            retreatTrials.push_back(std::move(resolvedTeam));
                        }
                    }
                }
                if (runBatchFirstImprovement(retreatTrials))
                {
                    passAImproved = true;
                    break;
                }
            }

            // Pass B: unrestricted plug-swap for any teammate into plugTile while slotA retreats (supports K-unit displacements).
            const auto & latestCurA = actorA.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotA)])];
            if (!latestCurA.capture.has_value() && actorTakesE0Damage(slotA))
            {
                const TilePoint plugTile = latestCurA.destination;
                const std::vector<int> latestSafeA = passAImproved ? collectSafeRetreatOptsFor(*this, slotA) : safeOptsA;
                for (const int slotB : order)
                {
                    if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                    {
                        break;
                    }
                    if (slotB == slotA)
                    {
                        continue;
                    }
                    const auto & actorB = problem.actors()[static_cast<std::size_t>(slotB)];
                    if (!unifiedCanChangeSlot(problem, actorB) ||
                        isProtectedPartialCapperAt(
                            actorB,
                            actorB.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotB)])].destination))
                    {
                        continue;
                    }
                    std::vector<int> plugOptsB;
                    for (int optB = 0; optB < static_cast<int>(actorB.candidates.size()); ++optB)
                    {
                        const auto & cB = actorB.candidates[static_cast<std::size_t>(optB)];
                        if (cB.plannable && !cB.capture.has_value() && cB.destination == plugTile &&
                            !isTransportLoadBundle(cB.source.bundle) &&
                            !isDisallowedPartialCapAbandonAt(actorB, cB) &&
                            breakthroughDepsMetBest(slotB, cB))
                        {
                            plugOptsB.push_back(optB);
                        }
                    }
                    if (plugOptsB.empty())
                    {
                        continue;
                    }
                    std::vector<std::vector<int>> plugTrials;
                    std::unordered_set<std::vector<int>, TeamVectorHash> seenPlug;
                    for (const int optB : plugOptsB)
                    {
                        for (const int optA : latestSafeA)
                        {
                            const TilePoint destA = actorA.candidates[static_cast<std::size_t>(optA)].destination;
                            if (destA == plugTile)
                            {
                                continue;
                            }
                            const std::array<std::pair<int, int>, 2> lockedPlug{{{slotA, optA}, {slotB, optB}}};
                            std::vector<int> resolvedTeam;
                            if (resolveDisplacementsForLockedTeam(out.bestTeam, lockedPlug, resolvedTeam) &&
                                !isKnownLosingTeam(resolvedTeam) &&
                                seenPlug.insert(resolvedTeam).second)
                            {
                                plugTrials.push_back(std::move(resolvedTeam));
                            }
                        }
                    }
                    bool plugImproved = false;
                    runParallelCandidates(
                        plugTrials.size(), out.bestScore,
                        [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                        [&](std::vector<int> & buf, std::size_t pi) { buf = plugTrials[pi]; },
                        [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                            ReplyPassEvaluation && econEval) {
                            setBestTeam(trial);
                            out.bestScore = score;
                            out.bestFireOrders.clear();
                            setBestEconEval(std::move(econEval));
                            ++out.pairImprovements;
                            plugImproved = true;
                            return false;
                        });
                    if (plugImproved)
                    {
                        break;
                    }
                }
            }
        }

        // Group K >= 2 exposed E0 actors with no pairwise win into simultaneous connected evacuation.
        if (work >= replayTariff)
        {
            std::vector<int> exposedSlots;
            std::vector<std::vector<int>> exposedSafeOpts;
            for (const int slot : order)
            {
                const auto & act = problem.actors()[static_cast<std::size_t>(slot)];
                const auto & curC = act.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slot)])];
                if (curC.capture.has_value() || !actorTakesE0Damage(slot))
                {
                    continue;
                }
                const std::vector<int> sOpts = collectSafeRetreatOptsFor(*this, slot);
                if (!sOpts.empty())
                {
                    exposedSlots.push_back(slot);
                    exposedSafeOpts.push_back(sOpts);
                }
            }
            if (exposedSlots.size() > COUPLED_PAIR_MIN_SIZE)
            {
                std::vector<std::pair<int, int>> lockedAll;
                std::vector<TilePoint> usedDests;
                bool okCluster = true;
                for (std::size_t ei = 0; ei < exposedSlots.size(); ++ei)
                {
                    const auto & act = problem.actors()[static_cast<std::size_t>(exposedSlots[ei])];
                    int chosen = NO_CANDIDATE;
                    for (const int opt : exposedSafeOpts[ei])
                    {
                        const TilePoint d = act.candidates[static_cast<std::size_t>(opt)].destination;
                        if (!tileInVec(usedDests, d))
                        {
                            chosen = opt;
                            usedDests.push_back(d);
                            break;
                        }
                    }
                    if (chosen == NO_CANDIDATE)
                    {
                        okCluster = false;
                        break;
                    }
                    lockedAll.emplace_back(exposedSlots[ei], chosen);
                }
                std::vector<int> clusterTeam;
                if (okCluster && resolveDisplacementsForLockedTeam(out.bestTeam, lockedAll, clusterTeam))
                {
                    ReplyPassEvaluation econEval;
                    const auto score = evaluator.evaluate(clusterTeam, &out.bestScore, &econEval);
                    if (score.strictlyBetterThan(out.bestScore))
                    {
                        evaluator.commitLastEvalTransportTargets();
                        setBestTeam(clusterTeam);
                        out.bestScore = score;
                        out.bestFireOrders.clear();
                        setBestEconEval(std::move(econEval));
                        ++out.pairImprovements;
                    }
                }
            }
        }
    }

    int UnifiedSearchContext::runCoupledComponentEscapePass()
    {
        if (bestTeamVersion == lastCoupledVersion)
        {
            return 0;
        }
        const int beforeImp = out.pairImprovements;
        if (evaluator.evalCount() >= maxEvals || work < replayTariff || order.size() < COUPLED_PAIR_MIN_SIZE)
        {
            return 0;
        }
        const std::size_t nActors = problem.actors().size();
        syncDirtyCoupledSlots();
        std::vector<std::vector<int>> regimeOpts(nActors);
        std::vector<std::vector<std::int32_t>> fireTargets(nActors);
        std::vector<std::vector<TilePoint>> capTiles(nActors);
        std::vector<std::vector<TilePoint>> regimeTiles(nActors);
        std::vector<std::vector<std::int32_t>> bindingE0Shooters(nActors);
        std::vector<std::pair<std::int32_t, TilePoint>> activeE0Shots;
        activeE0Shots.reserve(bestEconEval.shots.size());
        for (const auto & s : bestEconEval.shots)
        {
            if (s.shooterIndex >= 0)
            {
                activeE0Shots.emplace_back(s.shooterIndex, s.firingTile);
            }
        }

        for (const int slot : order)
        {
            const auto & act = problem.actors()[static_cast<std::size_t>(slot)];
            const int curOpt = out.bestTeam[static_cast<std::size_t>(slot)];
            if (curOpt < 0 || curOpt >= static_cast<int>(act.candidates.size()))
            {
                continue;
            }
            const auto & curCand = act.candidates[static_cast<std::size_t>(curOpt)];
            const int ki = act.knowledgeUnitIndex;
            std::map<std::int32_t, std::pair<VacateRankKey, int>> bestFireByTgt;
            std::vector<std::pair<TilePoint, std::pair<VacateRankKey, int>>> bestCapByTile;
            int bestSafeOpt = NO_CANDIDATE;
            VacateRankKey bestSafeKey{};
            int bestCoverOpt = NO_CANDIDATE;
            std::tuple<int, int, int> bestCoverKey{-1, -1, std::numeric_limits<int>::min()};
            int bestRingOpt = NO_CANDIDATE;
            VacateRankKey bestRingKey{};
            int bestOriginOpt = NO_CANDIDATE;
            VacateRankKey bestOriginKey{};
            auto & fTgts = fireTargets[static_cast<std::size_t>(slot)];
            auto & cTiles = capTiles[static_cast<std::size_t>(slot)];
            auto & rTiles = regimeTiles[static_cast<std::size_t>(slot)];
            auto & e0Set = bindingE0Shooters[static_cast<std::size_t>(slot)];
            for (const auto & s : bestEconEval.shots)
            {
                if (s.targetKnowledge == ki && s.shooterIndex >= 0 &&
                    std::ranges::find(e0Set, s.shooterIndex) == e0Set.end())
                {
                    e0Set.push_back(s.shooterIndex);
                }
            }
            for (int opt = 0; opt < static_cast<int>(act.candidates.size()); ++opt)
            {
                if (opt == curOpt)
                {
                    continue;
                }
                const auto & c = act.candidates[static_cast<std::size_t>(opt)];
                if (!c.plannable || isTransportLoadBundle(c.source.bundle) ||
                    isMultiOrSingleUnloadBundle(c.source.bundle) ||
                    isDisallowedPartialCapAbandonAt(act, c) ||
                    isDisallowedNoopCondUnload(act, c) ||
                    !breakthroughDepsMetBest(slot, c))
                {
                    continue;
                }
                const auto rk = rankVacateCandidate(slot, opt);
                const auto [rCap, rFire, rSafe, rOffProp, rOffFac, rInRing, rStars, rNegDist] = rk;
                (void)rFire;
                (void)rOffProp;
                (void)rOffFac;
                if (c.targetUnitId != NO_UNIT)
                {
                    auto it = bestFireByTgt.find(c.targetUnitId);
                    if (it == bestFireByTgt.end() || rk > it->second.first ||
                        (rk == it->second.first && opt < it->second.second))
                    {
                        bestFireByTgt[c.targetUnitId] = {rk, opt};
                    }
                }
                else if (rCap != 0)
                {
                    auto it = std::ranges::find_if(bestCapByTile, [&](const auto & e) { return e.first == c.destination; });
                    if (it == bestCapByTile.end())
                    {
                        bestCapByTile.push_back({c.destination, {rk, opt}});
                    }
                    else if (rk > it->second.first || (rk == it->second.first && opt < it->second.second))
                    {
                        it->second = {rk, opt};
                    }
                }
                else
                {
                    if (rSafe != 0 && (bestSafeOpt == NO_CANDIDATE || rk > bestSafeKey ||
                                       (rk == bestSafeKey && opt < bestSafeOpt)))
                    {
                        bestSafeOpt = opt;
                        bestSafeKey = rk;
                    }
                    if (rSafe != 0)
                    {
                        const auto ck = std::tuple{rStars, rInRing, rNegDist};
                        if (bestCoverOpt == NO_CANDIDATE || ck > bestCoverKey ||
                            (ck == bestCoverKey && opt < bestCoverOpt))
                        {
                            bestCoverOpt = opt;
                            bestCoverKey = ck;
                        }
                    }
                    if (rSafe != 0 && rInRing != 0 &&
                        (bestRingOpt == NO_CANDIDATE || rk > bestRingKey ||
                         (rk == bestRingKey && opt < bestRingOpt)))
                    {
                        bestRingOpt = opt;
                        bestRingKey = rk;
                    }
                    if (c.destination == c.origin && curCand.destination != curCand.origin &&
                        (bestOriginOpt == NO_CANDIDATE || rk > bestOriginKey ||
                         (rk == bestOriginKey && opt < bestOriginOpt)))
                    {
                        bestOriginOpt = opt;
                        bestOriginKey = rk;
                    }
                }
            }
            auto & opts = regimeOpts[static_cast<std::size_t>(slot)];
            const auto pushUnique = [&](int o) {
                if (o != NO_CANDIDATE && o != curOpt && std::ranges::find(opts, o) == opts.end())
                {
                    opts.push_back(o);
                }
            };
            std::vector<std::pair<VacateRankKey, int>> rankedSpecial;
            rankedSpecial.reserve(bestFireByTgt.size() + bestCapByTile.size());
            for (const auto & [_, entry] : bestFireByTgt)
            {
                rankedSpecial.push_back(entry);
            }
            for (const auto & [_, entry] : bestCapByTile)
            {
                rankedSpecial.push_back(entry);
            }
            std::stable_sort(rankedSpecial.begin(), rankedSpecial.end(), [](const auto & a, const auto & b) {
                if (a.first != b.first)
                {
                    return a.first > b.first;
                }
                return a.second < b.second;
            });
            for (const auto & [_, o] : rankedSpecial)
            {
                pushUnique(o);
            }
            pushUnique(bestSafeOpt);
            pushUnique(bestCoverOpt);
            pushUnique(bestRingOpt);
            pushUnique(bestOriginOpt);

            // Derive coupling strictly from curOpt plus selected regimeOpts so unrelated units never merge into one clique.
            recordEscapeRegimeCandidate(local, activeE0Shots, curCand, rTiles, fTgts, cTiles, e0Set);
            for (const int o : opts)
            {
                recordEscapeRegimeCandidate(
                    local, activeE0Shots, act.candidates[static_cast<std::size_t>(o)], rTiles, fTgts, cTiles, e0Set);
            }
        }

        bool hitBudgetStop = false;
        std::vector<std::vector<int>> adj(nActors);
        for (std::size_t ia = 0; ia < order.size(); ++ia)
        {
            const int slotA = order[ia];
            const auto & optsA = regimeOpts[static_cast<std::size_t>(slotA)];
            if (optsA.empty())
            {
                continue;
            }
            const auto & actA = problem.actors()[static_cast<std::size_t>(slotA)];
            for (std::size_t ib = ia + 1; ib < order.size(); ++ib)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                {
                    hitBudgetStop = true;
                    break;
                }
                const int slotB = order[ib];
                const auto & optsB = regimeOpts[static_cast<std::size_t>(slotB)];
                if (optsB.empty() || !areSlotsCoupledForEscape(
                        regimeTiles, bindingE0Shooters, fireTargets, capTiles, slotA, slotB))
                {
                    continue;
                }
                adj[static_cast<std::size_t>(slotA)].push_back(slotB);
                adj[static_cast<std::size_t>(slotB)].push_back(slotA);
                if (dirtyCoupledSlots[static_cast<std::size_t>(slotA)] == 0 &&
                    dirtyCoupledSlots[static_cast<std::size_t>(slotB)] == 0)
                {
                    continue;
                }
                const auto & actB = problem.actors()[static_cast<std::size_t>(slotB)];
                const int curA = out.bestTeam[static_cast<std::size_t>(slotA)];
                const int curB = out.bestTeam[static_cast<std::size_t>(slotB)];
                std::vector<std::vector<int>> pairTrials;
                std::unordered_set<std::vector<int>, TeamVectorHash> seenPair;
                for (const int optA : optsA)
                {
                    if (optA == curA)
                    {
                        continue;
                    }
                    const TilePoint dA = actA.candidates[static_cast<std::size_t>(optA)].destination;
                    const int occA = occupantSlotAt(dA, slotA);
                    if (occA >= 0 && occA != slotB)
                    {
                        continue;
                    }
                    for (const int optB : optsB)
                    {
                        if (optB == curB)
                        {
                            continue;
                        }
                        const TilePoint dB = actB.candidates[static_cast<std::size_t>(optB)].destination;
                        if (dA == dB)
                        {
                            continue;
                        }
                        const int occB = occupantSlotAt(dB, slotB);
                        if (occB >= 0 && occB != slotA)
                        {
                            continue;
                        }
                        std::vector<int> trial = out.bestTeam;
                        trial[static_cast<std::size_t>(slotA)] = optA;
                        trial[static_cast<std::size_t>(slotB)] = optB;
                        if (isKnownLosingTeam(trial))
                        {
                            continue;
                        }
                        if (!allowedByPrior(trial))
                        {
                            continue;
                        }
                        if (seenPair.insert(trial).second)
                        {
                            pairTrials.push_back(std::move(trial));
                        }
                    }
                }
                if (pairTrials.empty())
                {
                    continue;
                }
                bool pairWon = false;
                runParallelCandidates(
                    pairTrials.size(), out.bestScore,
                    [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                    [&](std::vector<int> & buf, std::size_t vi) { buf = pairTrials[vi]; },
                    [&](std::size_t, const std::vector<int> & trial, const UnifiedTeamScore & score,
                        ReplyPassEvaluation && econEval) {
                        setBestTeam(trial);
                        out.bestScore = score;
                        out.bestFireOrders.clear();
                        setBestEconEval(std::move(econEval));
                        pairWon = true;
                        return true;
                    });
                if (pairWon)
                {
                    ++out.pairImprovements;
                    return out.pairImprovements - beforeImp;
                }
            }
            if (hitBudgetStop)
            {
                break;
            }
        }

        // Generalize to K >= 3 connected coupled components bounded by live work.
        if (!hitBudgetStop && work >= replayTariff)
        {
            // A fixed actor's destination and unload tiles cannot be claimed by any locked move.
            // The displacement resolver would reject every such completion.
            std::vector<TilePoint> fixedTiles;
            for (const auto & actor : problem.actors())
            {
                if (unifiedCanChangeSlot(problem, actor))
                    continue;
                const int choice = out.bestTeam[static_cast<std::size_t>(actor.canonicalSlot)];
                if (choice < 0 || choice >= static_cast<int>(actor.candidates.size()))
                    continue;
                const auto & chosen = actor.candidates[static_cast<std::size_t>(choice)];
                if (isTransportLoadBundle(chosen.source.bundle))
                    continue;
                fixedTiles.push_back(chosen.destination);
                forEachUnloadTile(chosen, [&](TilePoint tile) { fixedTiles.push_back(tile); });
            }
            if (!fixedTiles.empty())
            {
                for (const int slot : order)
                {
                    const auto & actor = problem.actors()[static_cast<std::size_t>(slot)];
                    auto & options = regimeOpts[static_cast<std::size_t>(slot)];
                    std::erase_if(options, [&](int option) {
                        const auto & candidate = actor.candidates[static_cast<std::size_t>(option)];
                        return tileInVec(fixedTiles, candidate.destination);
                    });
                }
            }
            std::vector<std::uint8_t> compVisited(nActors, 0);
            for (const int seedSlot : order)
            {
                if (work < replayTariff)
                {
                    hitBudgetStop = true;
                    break;
                }
                if (compVisited[static_cast<std::size_t>(seedSlot)] != 0 ||
                    adj[static_cast<std::size_t>(seedSlot)].empty())
                {
                    continue;
                }
                std::vector<int> component;
                std::queue<int> bfs;
                compVisited[static_cast<std::size_t>(seedSlot)] = 1;
                bfs.push(seedSlot);
                while (!bfs.empty())
                {
                    const int u = bfs.front();
                    bfs.pop();
                    if (!regimeOpts[static_cast<std::size_t>(u)].empty())
                        component.push_back(u);
                    for (const int v : adj[static_cast<std::size_t>(u)])
                    {
                        if (compVisited[static_cast<std::size_t>(v)] == 0)
                        {
                            compVisited[static_cast<std::size_t>(v)] = 1;
                            bfs.push(v);
                        }
                    }
                }
                if (component.size() <= COUPLED_PAIR_MIN_SIZE)
                {
                    continue;
                }
                const bool anyCompDirty = std::ranges::any_of(component, [&](int s) {
                    return dirtyCoupledSlots[static_cast<std::size_t>(s)] != 0;
                });
                if (!anyCompDirty)
                {
                    continue;
                }
                CoupledComponentLocks locks(*this, component, regimeOpts, activeE0Shots);
                std::vector<int> localIndexBySlot(nActors, NO_CANDIDATE);
                for (std::size_t li = 0; li < component.size(); ++li)
                    localIndexBySlot[static_cast<std::size_t>(component[li])] = static_cast<int>(li);
                std::vector<std::vector<std::size_t>> compAdj(component.size());
                for (std::size_t li = 0; li < component.size(); ++li)
                {
                    for (const int nbSlot : adj[static_cast<std::size_t>(component[li])])
                    {
                        const int nbLocal = localIndexBySlot[static_cast<std::size_t>(nbSlot)];
                        if (nbLocal >= 0 && static_cast<std::size_t>(nbLocal) != li)
                            compAdj[li].push_back(static_cast<std::size_t>(nbLocal));
                    }
                    std::ranges::sort(compAdj[li]);
                    compAdj[li].erase(std::unique(compAdj[li].begin(), compAdj[li].end()), compAdj[li].end());
                }
                std::vector<std::vector<int>> batchTrials;
                std::unordered_set<std::vector<int>, TeamVectorHash> seenComp;
                std::vector<std::size_t> sub;
                std::vector<std::uint8_t> inSub(component.size(), 0);
                std::vector<std::uint16_t> subNbrCount(component.size(), 0);
                bool compWon = false;
                for (std::size_t targetK = COUPLED_PAIR_MIN_SIZE + 1;
                     targetK <= component.size() && !compWon && work >= replayTariff;
                     ++targetK)
                {
                    for (std::size_t root = 0; root + targetK <= component.size() && !compWon && work >= replayTariff; ++root)
                    {
                        std::vector<std::size_t> ext;
                        for (const std::size_t u : compAdj[root])
                        {
                            if (u > root)
                                ext.push_back(u);
                        }
                        sub.clear();
                        sub.push_back(root);
                        inSub[root] = 1;
                        for (const std::size_t u : compAdj[root])
                            ++subNbrCount[u];
                        enumerateConnectedSubgraphsEsu(
                            *this, component, compAdj, root, targetK, sub, ext, inSub, subNbrCount,
                            locks, seenComp, batchTrials, compWon);
                        for (const std::size_t u : compAdj[root])
                            --subNbrCount[u];
                        inSub[root] = 0;
                    }
                    if (!compWon && !batchTrials.empty() && runBatchFirstImprovement(batchTrials))
                        compWon = true;
                }
                if (work < replayTariff || evaluator.evalCount() >= maxEvals)
                    hitBudgetStop = true;
                if (compWon)
                {
                    return out.pairImprovements - beforeImp;
                }
            }
        }
        if (out.pairImprovements == beforeImp && !hitBudgetStop)
        {
            lastCoupledVersion = bestTeamVersion;
            lastCoupledTeam = out.bestTeam;
            lastCoupledFireOrders = out.bestFireOrders;
            lastCoupledScore = out.bestScore;
            hasLastCoupledState = true;
        }
        return out.pairImprovements - beforeImp;
    }

    void UnifiedSearchContext::runFireHandoffPass()
    {
        releasedByHandoff.clear();
        if (evaluator.evalCount() < maxEvals && work >= replayTariff)
        {
            for (const int slotA : order)
            {
                if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                {
                    break;
                }
                const auto & actorA = problem.actors()[static_cast<std::size_t>(slotA)];
                const int curA = out.bestTeam[static_cast<std::size_t>(slotA)];
                if (actorA.candidates[static_cast<std::size_t>(curA)].targetUnitId != NO_UNIT)
                {
                    continue;
                }
                for (int optA = 0; optA < static_cast<int>(actorA.candidates.size()); ++optA)
                {
                    if (evaluator.evalCount() >= maxEvals || work < replayTariff)
                    {
                        break;
                    }
                    const auto & candA = actorA.candidates[static_cast<std::size_t>(optA)];
                    if (!candA.plannable || candA.targetUnitId == NO_UNIT)
                    {
                        continue;
                    }
                    const int blocker = occupantSlotAt(candA.destination, slotA);
                    std::vector<int> sameTargetShooters;
                    int weakestShooterSlot = -1;
                    std::int32_t weakestDmg = std::numeric_limits<std::int32_t>::max();
                    for (const int slotB : order)
                    {
                        if (slotB == slotA)
                        {
                            continue;
                        }
                        const auto & actorB = problem.actors()[static_cast<std::size_t>(slotB)];
                        const auto & candB = actorB.candidates[static_cast<std::size_t>(out.bestTeam[static_cast<std::size_t>(slotB)])];
                        if (candB.targetUnitId != candA.targetUnitId)
                        {
                            continue;
                        }
                        sameTargetShooters.push_back(slotB);
                        const auto * compB = singleComponentOf(candB.source.bundle);
                        const std::int32_t dmgB = (compB && compB->kind == ComponentKind::Fire)
                            ? compB->fire.damageSteps : 0;
                        if (dmgB < weakestDmg)
                        {
                            weakestDmg = dmgB;
                            weakestShooterSlot = slotB;
                        }
                    }
                    if (weakestShooterSlot < 0)
                    {
                        continue;
                    }
                    if (blocker >= 0 &&
                        std::ranges::find(sameTargetShooters, blocker) == sameTargetShooters.end())
                    {
                        continue;
                    }
                    bool handedOff = false;
                    if (sameTargetShooters.size() >= COUPLED_PAIR_MIN_SIZE &&
                        evaluator.evalCount() < maxEvals && work >= replayTariff)
                    {
                        handedOff = tryReleaseHandoffShooterSet(*this, slotA, optA, candA, sameTargetShooters);
                    }
                    if (!handedOff && evaluator.evalCount() < maxEvals && work >= replayTariff)
                    {
                        const std::array<int, 1> single{blocker >= 0 ? blocker : weakestShooterSlot};
                        handedOff = tryReleaseHandoffShooterSet(*this, slotA, optA, candA, single);
                    }
                    if (handedOff)
                    {
                        break;
                    }
                }
            }
        }
        for (const int slot : releasedByHandoff)
        {
            if (evaluator.evalCount() >= maxEvals || work < replayTariff)
            {
                break;
            }
            const auto & member = problem.actors()[static_cast<std::size_t>(slot)];
            const int currentOpt = out.bestTeam[static_cast<std::size_t>(slot)];
            const std::vector<int> candidates = shortlistForActor(member, slot, currentOpt);
            int chosenOpt = currentOpt;
            runParallelCandidates(
                candidates.size(), out.bestScore,
                [&]() { return evaluator.evalCount() < maxEvals && work >= replayTariff; },
                [&](std::vector<int> & buf, std::size_t ci) { buf[static_cast<std::size_t>(slot)] = candidates[ci]; },
                [&](std::size_t ci, const std::vector<int> &, const UnifiedTeamScore & score,
                    ReplyPassEvaluation && econEval) {
                    out.bestScore = score;
                    chosenOpt = candidates[ci];
                    out.bestFireOrders.clear();
                    setBestEconEval(std::move(econEval));
                    return true;
                });
            if (chosenOpt != currentOpt)
            {
                setBestTeamSlot(slot, chosenOpt);
                ++out.pairImprovements;
            }
        }
    }
}
