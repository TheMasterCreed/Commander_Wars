#include "ai/coordinator/combatforecast.h"

namespace Coordinator
{
    namespace
    {
        using ReachHeapEntry = std::pair<std::int32_t, int>;

        bool compareReachHeapEntry(const ReachHeapEntry & a, const ReachHeapEntry & b)
        {
            return a.first > b.first;
        }

        template <typename PushFn, typename PayFn>
        bool relaxBlockedNeighborCells(const CombatTerrain & terrain,
                                       const CombatPosPawn & pawn,
                                       const MobilityCostGrid & grid,
                                       std::span<const CombatPosPawn> units,
                                       std::span<const int> cells,
                                       bool hasBirthSites,
                                       bool useCache,
                                       std::vector<std::int32_t> & costs,
                                       std::int32_t cost,
                                       int curCell,
                                       bool & exhausted,
                                       PushFn & pushFn, PayFn & pay)
        {
            if (cost != costs[curCell])
            {
                return true;
            }
            if (!useCache && !pay(ENTRY_DIRECTION_COUNT))
            {
                exhausted = true;
                return false;
            }
            const int x = curCell % terrain.width;
            const int y = curCell / terrain.width;
            for (const auto direction : ENTRY_DIRECTIONS)
            {
                const auto step = entryStep(direction);
                const TilePoint next{x + step.dx, y + step.dy};
                const auto price = grid.cost(next.x, next.y, direction);
                if (price < 0 || price > pawn.movement - cost)
                {
                    continue;
                }
                const int slot = static_cast<int>(static_cast<std::size_t>(next.y) * terrain.width + next.x);
                const auto occupant = cells[slot];
                if (!pawn.ignoresCollision &&
                    ((occupant != NO_UNIT && !units[occupant].enemy) ||
                     (hasBirthSites && terrain.friendlyBirthSites.contains({next.x, next.y}))))
                {
                    continue;
                }
                const std::int32_t nextCost = cost + price;
                if (costs[slot] >= 0 && costs[slot] <= nextCost)
                {
                    continue;
                }
                costs[slot] = nextCost;
                pushFn(nextCost, slot);
            }
            return true;
        }

        struct BlockedDialPusher
        {
            std::vector<std::vector<int>> & buckets;

            void operator()(std::int32_t nc, int sl) const
            {
                buckets[static_cast<std::size_t>(nc)].push_back(sl);
            }
        };

        struct BlockedHeapPusher
        {
            std::vector<ReachHeapEntry> & heap;

            void operator()(std::int32_t nc, int sl) const
            {
                heap.emplace_back(nc, sl);
                std::push_heap(heap.begin(), heap.end(), compareReachHeapEntry);
            }
        };

        struct RecruitMoveCostQuery
        {
            CombatReplyPosition & position;
            int gun;

            int operator()(TilePoint from) const
            {
                return position.movementCost(gun, from);
            }
        };

        struct RecruitDefenseQuery
        {
            const CombatTerrain & terrain;
            int gun;

            TerrainDefenseRule operator()(TilePoint from) const
            {
                return terrain.defense(gun, from);
            }
        };

        struct OrderedLaneMoveCostQuery
        {
            CombatReplyPosition & position;

            int operator()(const OpeningLaneState &, int actor, TilePoint to, std::int64_t &) const
            {
                return position.movementCost(actor, to);
            }
        };

        struct CombatReplyPlanner
        {
            const CombatTerrain & terrain;
            const ResolvedPlanReply & resolved;
            CombatReplyPosition & position;
            PlanReplyRun & run;
            std::span<const int> targetUnits;
            std::span<const OneActionTarget> targets;
            std::span<const std::size_t> shooterOffsets;
            std::span<const std::size_t> edgeTargets;
            std::vector<CombatReplyPair> & activePairs;
            std::vector<std::array<int, 2>> & counterLoad;
            std::vector<bool> & spent;
            std::vector<TilePoint> & reserved;
            std::vector<double> & realHp;
            std::vector<TilePoint> & firedFrom;
            FlatIntMap<int> & enemyReplyHp;
            CombatEncirclement & trap;
            bool contain;
            OrderedOpeningReplay & prefix;
            OpeningLaneState & orderedState;
            std::optional<OpeningLaneAction> & prepared;
            bool & incompleteOpening;
            FlatIntMap<double> *realAfter;
            std::vector<LethalFiringThreat> *lethalThreats;
            CaptureChips *captureChips;
            std::optional<OpeningRecruitFight> *recruitFight;
            std::vector<TilePoint> *alternativeFiringSquares;
            std::vector<OpeningRecruitWindow> *openingWindows;
            std::vector<OpeningLaneAction> *servicedShots;
            std::vector<int> *counterWeapons;
            std::optional<std::span<const OpeningLaneShot>> fixedShots;
            const ReplyWaveExclusions & exclusions;

            static constexpr double NATIVE_HIT_SANITY_LIMIT = 10000.0;
            static constexpr double HP_TEN_SCALE = 10.0;

            double counterDamage(const ResolvedReplyShot & shot, int shooter, TilePoint from,
                                 int after, double targetBefore, double rawPrimary) const
            {
                if (shot.counterRawBase < 0 || after <= 0)
                {
                    return 0.0;
                }
                return terrain.defense
                    ? engineShotDamage(sameActionCounterDamage(
                          terrain.defense(shooter, from), shot.counterRawBase, targetBefore, rawPrimary,
                          shot.pricedHpSteps))
                    : hpScaledBase(shot.counterRawBase, after);
            }

            double shooterRealHp(int shooter, int pricedSteps, bool onBuilding) const
            {
                if (terrain.orderedOpening)
                {
                    return terrain.orderedOpening->afterService.at(shooter).hp / HP_TEN_SCALE;
                }
                const auto changed = resolved.own.targetRealAfter.find(shooter);
                double hp = terrain.units[shooter].realHp;
                if (changed != resolved.own.targetRealAfter.end())
                {
                    hp = changed->second;
                }
                else if (const auto legacy = resolved.own.chain.chain.find(shooter);
                         legacy != resolved.own.chain.chain.end())
                {
                    hp = legacy->second.after;
                }
                if (hp < 0)
                {
                    return static_cast<double>(pricedSteps);
                }
                if (onBuilding && ceilHpSteps(hp) < pricedSteps)
                {
                    hp = std::min<double>(UNIT_HP_STEPS, hp + BUILDING_REPAIR_STEPS);
                }
                return hp;
            }

            int counterSteps(const CombatReplyPair & pair, int shooter, double damage) const
            {
                const int hp = pair.shot.pricedHpSteps;
                const double before = shooterRealHp(shooter, hp, pair.facts->onOwnBuilding);
                return hp - ceilHpSteps(engineHpAfterReply(before, damage));
            }

            void reserveContainmentPosts()
            {
                const int loan = terrain.openingRecruitTarget ? terrain.openingRecruitTarget->shooter : NO_UNIT;
                const bool wasSpent = loan != NO_UNIT && spent.at(loan);
                if (loan != NO_UNIT)
                {
                    spent[loan] = true;
                }
                position.reserveExits(trap.targetKnowledge, spent, reserved, trap);
                if (loan != NO_UNIT)
                {
                    spent[loan] = wasSpent;
                }
            }

            void tryNewborn(bool afterAll, bool beforeBlocks = false)
            {
                const auto * target = terrain.openingRecruitTarget;
                if (!target || incompleteOpening || !prefix.complete())
                {
                    return;
                }
                if (!recruitFight || !terrain.workLeft || !terrain.defense)
                {
                    incompleteOpening = true;
                    return;
                }
                if (*recruitFight)
                {
                    return;
                }
                const int firedPrefix = static_cast<int>(firedFrom.size());
                const bool collect = target->afterStockFires == OpeningRecruitTarget::COLLECT;
                if (collect)
                {
                    if (afterAll && !(contain && trap.openerKnowledge == NO_UNIT && !trap.blockOrders.empty()))
                    {
                        return;
                    }
                }
                else if (beforeBlocks != target->beforeBlockOrders ||
                         afterAll != (target->afterStockFires == OpeningRecruitTarget::AFTER_ALL) ||
                         (!afterAll && target->afterStockFires != firedPrefix))
                {
                    return;
                }
                const int gun = target->shooter;
                if (gun < 0 || gun >= static_cast<int>(terrain.units.size()))
                {
                    incompleteOpening = true;
                    return;
                }
                if (spent[gun] || reserved[gun] != INVALID_TILE)
                {
                    return;
                }
                const auto & pawn = terrain.units[gun];
                bool complete = true;
                const auto options = openingRecruitShots(
                    gun, pawn.tile, target->factory, terrain.width, terrain.height, target->minRange, target->maxRange,
                    pawn.grid >= 0, terrain.orderedOpening ? orderedState[gun].hp / HP_TEN_SCALE : target->stockHp,
                    HP_TEN_SCALE, pawn.replacementCost, target->recruitCost,
                    terrain.orderedOpening ? orderedState[gun].rounds : target->stockLoad, target->recruitLoad,
                    target->defense, RecruitMoveCostQuery{position, gun}, target->powers,
                    RecruitDefenseQuery{terrain, gun}, *terrain.workLeft, complete);
                if (!complete || position.exhausted())
                {
                    incompleteOpening = true;
                    return;
                }
                if (collect)
                {
                    if (!openingWindows)
                    {
                        incompleteOpening = true;
                        return;
                    }
                    const int time = afterAll ? OpeningRecruitTarget::AFTER_ALL : firedPrefix;
                    for (const auto & shot : options)
                    {
                        openingWindows->push_back({time, shot.from, beforeBlocks});
                    }
                    return;
                }
                if (alternativeFiringSquares)
                {
                    for (const auto & shot : options)
                    {
                        alternativeFiringSquares->push_back(shot.from);
                    }
                }
                auto selected = options.end();
                for (auto it = options.begin(); it != options.end(); ++it)
                {
                    if (target->from == INVALID_TILE || target->from == it->from)
                    {
                        selected = it;
                        break;
                    }
                }
                if (selected == options.end())
                {
                    return;
                }
                *recruitFight = *selected;
                spent[gun] = true;
                position.applyOpeningFight(*selected);
                if (terrain.orderedOpening)
                {
                    auto & a = orderedState[gun];
                    a.at = selected->from;
                    a.hp = static_cast<int>(std::lround(HP_TEN_SCALE * selected->stockAfter));
                    a.spent = true;
                    if (a.fuel >= 0)
                    {
                        a.fuel -= selected->movementCost;
                    }
                    if (!debitOpeningLaneRound(a.rounds, selected->weapon))
                    {
                        incompleteOpening = true;
                        return;
                    }
                }
                const int hp = ceilHpSteps(selected->stockAfter);
                enemyReplyHp[gun] = hp;
                if (realAfter)
                {
                    (*realAfter)[gun] = selected->stockAfter;
                }
                const auto found = std::lower_bound(run.pool.begin(), run.pool.end(), gun);
                if (found != run.pool.end() && *found == gun)
                {
                    run.poolHp[found - run.pool.begin()] = hp;
                }
            }

            ResolvedReplyShot resolveShotFromTile(CombatReplyPair & pair, const PlanReplyEntry & entry,
                                                  int id, std::size_t s, std::size_t t,
                                                  bool focus, TilePoint from) const
            {
                auto base = *pair.base;
                const int distance = manhattanDistance(from, entry.destination);
                if ((focus || terrain.terrainAwareFiringTile) && terrain.weapon && distance != pair.facts->distance)
                {
                    base.rawBase = terrain.weapon(id, targetUnits[t], distance);
                    base.withAmmo = base.rawBase;
                }
                if (!terrain.orderedOpening && terrain.weaponSlots &&
                    drawsCounter(pair.facts->direct, from, entry.destination))
                {
                    base.counterRawBase = supportWeapon(terrain, targetUnits[t], id, distance, counterLoad[t]).base;
                }
                auto shot = resolveReplyShot(*pair.facts, base, run.poolHp[s], from, entry.destination);
                if (terrain.orderedOpening)
                {
                    shot.pricedHpSteps = ceilHpSteps(orderedState[id].hp / HP_TEN_SCALE);
                }
                return shot;
            }

            struct FiringTileScorer
            {
                CombatReplyPlanner & planner;
                CombatReplyPair & pair;
                const PlanReplyEntry & entry;
                int id;
                std::size_t s;
                std::size_t t;
                bool focus;

                std::pair<double, int> operator()(TilePoint from) const
                {
                    if (!focus && !planner.terrain.terrainAwareFiringTile)
                    {
                        return std::pair{0.0, 0};
                    }
                    const auto defended = planner.resolveShotFromTile(pair, entry, id, s, t, focus, from);
                    if (!pricedShotPossible(defended.resolution))
                    {
                        return std::pair{std::numeric_limits<double>::infinity(), 0};
                    }
                    const double damage = pricedTerrainDamage(
                        entry.pFacts->terrain, defended, defended.pricedHpSteps, ceilHpSteps(planner.realHp[t]));
                    const int after = ceilHpSteps(engineHpAfterReply(planner.realHp[t], engineShotDamage(damage)));
                    const double counter = planner.counterDamage(defended, id, from, after, planner.realHp[t], damage);
                    const auto rule = planner.terrain.defense ? planner.terrain.defense(id, from) : TerrainDefenseRule{};
                    const int hp = defended.pricedHpSteps;
                    if (focus)
                    {
                        const double before = planner.shooterRealHp(id, hp, pair.facts->onOwnBuilding);
                        const double remaining = engineHpAfterReply(before, counter);
                        pair.firingOptions.push_back({from, planner.position.movementCost(id, from), rule.stars,
                                                      hp - ceilHpSteps(remaining), before - remaining});
                    }
                    return std::pair{counter, terrainDefenseBonus(rule, hp)};
                }
            };

            bool edgeAllowed(std::size_t edge, std::size_t s, std::size_t t)
            {
                auto & pair = activePairs[edge];
                if (run.pool[s] == exclusions.reassignedShooter && targetUnits[t] == exclusions.reopenedTarget)
                    return false;
                if (fixedShots && (firedFrom.size() >= fixedShots->size() ||
                    (*fixedShots)[firedFrom.size()].shooter != run.pool[s] ||
                    (*fixedShots)[firedFrom.size()].target != targetUnits[t]))
                    return false;
                const auto * forced = prefix.next();
                if (forced && (run.pool[s] != forced->shot.shooter || targetUnits[t] != forced->shot.target))
                {
                    return false;
                }
                if (terrain.policy == TacticalReply::BypassUnit && terrain.replyTarget != NO_UNIT &&
                    targets[t].unitId == terrain.replyTarget)
                {
                    return false;
                }
                if (terrain.policy == TacticalReply::InfantryCapture && terrain.units[run.pool[s]].capper)
                {
                    return false;
                }
                if (terrain.policy == TacticalReply::PreserveCapture && terrain.units[run.pool[s]].carrying)
                {
                    return false;
                }
                if (!pair.facts || spent[run.pool[s]] || run.poolHp[s] <= 0 || position.exhausted())
                {
                    return false;
                }
                const int id = run.pool[s];
                if (terrain.openingRecruitTarget && terrain.openingRecruitTarget->shooter == id)
                {
                    return false;
                }
                if (terrain.policy == TacticalReply::WaitOnProperty && terrain.units[id].engineUnitId == terrain.replyTarget)
                {
                    return false;
                }
                const bool focus = contain && trap.targetKnowledge == targetUnits[t];
                if (focus && (trap.openerKnowledge != NO_UNIT ||
                              (terrain.containShooter != NO_UNIT && terrain.containShooter != id)))
                {
                    return false;
                }
                const auto & entry = resolved.entries[t];
                pair.firingOptions.clear();
                pair.vacates.clear();
                TilePoint fixed = reserved[id];
                if (forced)
                    fixed = forced->shot.from;
                else if (fixedShots)
                    fixed = (*fixedShots)[firedFrom.size()].from;
                else if (focus && terrain.containFrom != INVALID_TILE)
                    fixed = terrain.containFrom;
                const bool canHandoff = !terrain.orderedOpening && !contain && !terrain.openingRecruitTarget;
                pair.firing = position.firingTile(*pair.facts, fixed,
                    FiringTileScorer{*this, pair, entry, id, s, t, focus}, canHandoff ? &spent : nullptr, &pair.vacates,
                    exclusions.forbiddenFiringTiles);
                if (pair.firing == INVALID_TILE)
                {
                    return false;
                }
                if (forced)
                {
                    if (!terrain.workLeft || std::lround(HP_TEN_SCALE * realHp[t]) != forced->targetBefore ||
                        !position.sameLivingRoster(orderedState))
                    {
                        incompleteOpening = true;
                        return false;
                    }
                    if (!prepared)
                    {
                        auto trial = orderedState;
                        const int protectedGun = terrain.orderedOpening->reservedShooter;
                        if (terrain.openingRecruitTarget && protectedGun != terrain.openingRecruitTarget->shooter)
                        {
                            incompleteOpening = true;
                            return false;
                        }
                        OrderedLaneMoveCostQuery moveQuery{position};
                        prepared = applyOpeningLaneShot(trial, forced->shot, protectedGun, moveQuery,
                                                        terrain.orderedOpening->exchange, *terrain.workLeft);
                        if (!prepared)
                        {
                            incompleteOpening = true;
                            return false;
                        }
                    }
                }
                pair.shot = resolveShotFromTile(pair, entry, id, s, t, focus, pair.firing);
                pair.native.reset();
                if (terrain.orderedOpening && !forced)
                {
                    const int victim = targetUnits[t];
                    if (!terrain.workLeft || orderedState[victim].hp != std::lround(realHp[t] * HP_TEN_SCALE))
                    {
                        incompleteOpening = true;
                        return false;
                    }
                    pair.native = terrain.orderedOpening->exchange(orderedState, OpeningLaneShot{id, victim, pair.firing},
                                                                   *terrain.workLeft);
                    if (!pair.native || !std::isfinite(pair.native->hit) || !std::isfinite(pair.native->counter) ||
                        pair.native->hit > NATIVE_HIT_SANITY_LIMIT || pair.native->counter > NATIVE_HIT_SANITY_LIMIT)
                    {
                        incompleteOpening = true;
                        return false;
                    }
                    if (pair.native->hit < 0)
                    {
                        return false;
                    }
                }
                if (!pair.native && !pricedShotPossible(pair.shot.resolution))
                {
                    return false;
                }
                if (reserved[id] != INVALID_TILE && pair.native)
                {
                    if (static_cast<int>(std::max(0.0, pair.native->counter)) >= orderedState[id].hp)
                    {
                        return false;
                    }
                }
                else if (reserved[id] != INVALID_TILE)
                {
                    const double damage = pricedTerrainDamage(
                        entry.pFacts->terrain, pair.shot, pair.shot.pricedHpSteps, ceilHpSteps(realHp[t]));
                    const int after = ceilHpSteps(engineHpAfterReply(realHp[t], engineShotDamage(damage)));
                    if (counterSteps(pair, id, counterDamage(pair.shot, id, pair.firing, after, realHp[t], damage)) >=
                        pair.shot.pricedHpSteps)
                    {
                        return false;
                    }
                }
                return true;
            }

            double edgePrimaryDamage(std::size_t edge, std::size_t t, std::int32_t hp)
            {
                auto & pair = activePairs[edge];
                const auto & shot = pair.shot;
                if (prefix.next() && prepared)
                {
                    return prepared->native.hit;
                }
                const double damage = pair.native
                    ? pair.native->hit
                    : pricedTerrainDamage(resolved.entries[t].pFacts->terrain, shot, shot.pricedHpSteps, hp);
                pair.rawPrimary = damage;
                if (captureChips && terrain.policy == TacticalReply::Economic && firedFrom.empty() &&
                    terrain.units[targetUnits[t]].capper)
                {
                    pair.firstHitRemaining = engineHpAfterReply(realHp[t], engineShotDamage(damage));
                }
                return damage;
            }

            MilliFunds edgeCounterDamage(std::size_t edge, std::size_t s, std::size_t t, std::int32_t hp)
            {
                const auto & pair = activePairs[edge];
                if (prefix.next() && prepared)
                {
                    return combatCapitalLoss(pair.facts->cost, prepared->shooterBefore / HP_TEN_SCALE,
                                             prepared->shooterAfter / HP_TEN_SCALE);
                }
                if (terrain.ownFire)
                {
                    const int i = run.pool[s];
                    const double before = shooterRealHp(i, pair.shot.pricedHpSteps, pair.facts->onOwnBuilding);
                    const double rawCounter = pair.native
                        ? engineShotDamage(pair.native->counter)
                        : counterDamage(pair.shot, i, pair.firing, hp, realHp[t], pair.rawPrimary);
                    const MilliFunds counter =
                        combatCapitalLoss(pair.facts->cost, before, engineHpAfterReply(before, rawCounter));
                    const double left = pair.firstHitRemaining;
                    if (captureChips && firedFrom.empty() && left > 0 && ceilHpSteps(left) < ceilHpSteps(realHp[t]) &&
                        terrain.pay(1))
                    {
                        const int victim = targets[t].unitId;
                        CaptureChip offered{i, pair.firing, realHp[t], left,
                                            combatCapitalLoss(targets[t].cost, realHp[t], left),
                                            counter, pair.facts->captureCost};
                        auto [it, fresh] = captureChips->try_emplace({victim, hp}, offered);
                        if (!fresh && offered.exchange() > it->second.exchange())
                        {
                            it->second = offered;
                        }
                    }
                    return counter;
                }
                return bookDamage(pair.facts->cost,
                                  counterSteps(pair, run.pool[s],
                                               counterDamage(pair.shot, run.pool[s], pair.firing, hp, realHp[t],
                                                             pair.rawPrimary)));
            }

            void onChosenShot(std::size_t edge, const OneActionShot & chosen)
            {
                const auto & pair = activePairs[edge];
                const int hp = pair.shot.pricedHpSteps;
                const int id = run.pool[chosen.shooter];
                const auto * expected = prefix.next();
                auto actual = prepared;
                if (!expected && pair.native)
                {
                    const int victim = targetUnits[chosen.target];
                    const auto & a = orderedState[id];
                    const auto & v = orderedState[victim];
                    auto blockIt = trap.blockOrders.end();
                    for (auto it = trap.blockOrders.begin(); it != trap.blockOrders.end(); ++it)
                    {
                        if (it->unitIndex == id && it->destination == pair.firing)
                        {
                            blockIt = it;
                            break;
                        }
                    }
                    const int cost = blockIt == trap.blockOrders.end() ? position.movementCost(id, pair.firing)
                                                                       : blockIt->movementCost;
                    if (cost < 0 || (a.fuel >= 0 && a.fuel < cost))
                    {
                        incompleteOpening = true;
                        return;
                    }
                    actual = OpeningLaneAction{
                        {id, victim, pair.firing}, *pair.native, cost, a.hp,
                        std::max(0, a.hp - static_cast<int>(std::max(0.0, pair.native->counter))), v.hp,
                        std::max(0, v.hp - static_cast<int>(pair.native->hit)), a.rounds, v.rounds, a.at, v.at};
                }
                if (expected && (!actual || !prefix.accept(*actual)))
                {
                    incompleteOpening = true;
                    return;
                }
                const double returned = actual
                    ? actual->native.counter
                    : counterDamage(pair.shot, id, pair.firing, chosen.hpStepsAfter, realHp[chosen.target],
                                    pair.rawPrimary);
                const int counter = actual ? hp - ceilHpSteps(actual->shooterAfter / HP_TEN_SCALE)
                                           : counterSteps(pair, id, returned);
                const double damage = pricedTerrainDamage(
                    resolved.entries[chosen.target].pFacts->terrain, pair.shot, hp, chosen.hpStepsBefore);
                realHp[chosen.target] = actual
                    ? actual->targetAfter / HP_TEN_SCALE
                    : engineHpAfterReply(realHp[chosen.target], engineShotDamage(damage));
                if (actual)
                {
                    if (servicedShots)
                    {
                        servicedShots->push_back(*actual);
                    }
                    const int victim = actual->shot.target;
                    auto & a = orderedState[id];
                    auto & v = orderedState[victim];
                    a.hp = actual->shooterAfter;
                    v.hp = actual->targetAfter;
                    a.at = actual->shot.from;
                    a.spent = true;
                    if (a.fuel >= 0)
                    {
                        a.fuel -= actual->moveCost;
                    }
                    if (!debitOpeningLaneRound(a.rounds, actual->native.weapon) ||
                        (actual->native.counter >= 0 && !debitOpeningLaneRound(v.rounds, actual->native.counterWeapon)) ||
                        chosen.hpStepsAfter != ceilHpSteps(realHp[chosen.target]))
                    {
                        incompleteOpening = true;
                        return;
                    }
                    prepared.reset();
                }
                int counterWeapon = -1;
                if (actual)
                {
                    counterWeapon = actual->native.counter >= 0 ? actual->native.counterWeapon : -1;
                }
                else if (chosen.hpStepsAfter > 0 && pair.shot.counterRawBase >= 0 && terrain.weaponSlots)
                {
                    const int t = targetUnits[chosen.target];
                    auto & load = counterLoad[chosen.target];
                    const int range = manhattanDistance(pair.firing, resolved.entries[chosen.target].destination);
                    counterWeapon = supportWeapon(terrain, t, id, range, load).slot;
                    spendCombatRound(load, counterWeapon);
                }
                if (counterWeapons)
                {
                    counterWeapons->push_back(counterWeapon);
                }
                spent[id] = true;
                if (realAfter)
                {
                    (*realAfter)[id] = actual
                        ? actual->shooterAfter / HP_TEN_SCALE
                        : engineHpAfterReply(shooterRealHp(id, hp, pair.facts->onOwnBuilding), returned);
                }
                enemyReplyHp[run.pool[chosen.shooter]] = std::max(0, hp - counter);
                if (lethalThreats && chosen.hpStepsAfter == 0 && pair.facts->direct &&
                    terrain.units[targetUnits[chosen.target]].capper &&
                    (pair.facts->firingTiles.size() == 1 || position.hasReachField(id)) &&
                    terrain.pay(1 + pair.facts->firingTiles.size()))
                {
                    LethalFiringThreat threat{targets[chosen.target].unitId, id, {}};
                    const auto targetTile = resolved.entries[chosen.target].destination;
                    for (const auto & from : pair.facts->firingTiles)
                    {
                        if (position.movementCost(id, from) < 0)
                        {
                            continue;
                        }
                        const int range = manhattanDistance(from, targetTile);
                        if (from != pair.firing && range != pair.facts->distance && terrain.weapon &&
                            terrain.weapon(id, targetUnits[chosen.target], range) <= 0)
                        {
                            continue;
                        }
                        if (std::find(threat.origins.begin(), threat.origins.end(), from) == threat.origins.end())
                        {
                            threat.origins.push_back(from);
                        }
                    }
                    if (!threat.origins.empty())
                    {
                        lethalThreats->push_back(std::move(threat));
                    }
                }
                for (const auto &order : pair.vacates)
                    spent[order.unitIndex] = true;
                position.applyVacates(pair.vacates);
                position.apply(run.pool[chosen.shooter], pair.firing, hp > counter,
                               targetUnits[chosen.target], chosen.hpStepsAfter > 0);
                firedFrom.push_back(pair.firing);
                if (contain && targets[chosen.target].unitId == trap.target && trap.openerKnowledge == NO_UNIT)
                {
                    trap.opener = terrain.units[id].engineUnitId;
                    trap.openerKnowledge = id;
                    trap.firingTile = pair.firing;
                    trap.counterSteps = counter;
                    trap.firingOptions = pair.firingOptions;
                    tryNewborn(false, true);
                    reserveContainmentPosts();
                }
                else if (reserved[id] != INVALID_TILE)
                {
                    for (auto & order : trap.blockOrders)
                    {
                        if (order.unitIndex == id)
                        {
                            order.fired = true;
                        }
                    }
                }
                tryNewborn(false);
            }

            int victimPriority(std::size_t shooter, std::size_t victim) const
            {
                if (prefix.next() || fixedShots)
                {
                    return 1;
                }
                if (contain)
                {
                    return targets[victim].unitId == trap.target && trap.openerKnowledge == NO_UNIT ? 1 : 0;
                }
                if (terrain.policy == TacticalReply::Economic || terrain.policy == TacticalReply::PreserveCapture ||
                    terrain.policy == TacticalReply::InfantryCapture || terrain.policy == TacticalReply::BypassUnit ||
                    terrain.policy == TacticalReply::WaitOnProperty)
                {
                    return 0;
                }
                const auto at = resolved.entries[victim].destination;
                const int index = targetUnits[victim];
                if (terrain.policy == TacticalReply::ClearGuard)
                {
                    return at == terrain.guardedHQ ? 2 : 0;
                }
                if (terrain.policy == TacticalReply::InterruptCapture)
                {
                    return 0;
                }
                if (terrain.policy == TacticalReply::TargetUnit &&
                    (terrain.replyTarget == NO_UNIT || targets[victim].unitId != terrain.replyTarget))
                {
                    return 0;
                }
                // Never force a shooter to abandon an active capture below economic net break-even.
                bool shooterAbandonsCapture = false;
                for (std::size_t e = shooterOffsets[shooter]; e < shooterOffsets[shooter + 1]; ++e)
                {
                    if (edgeTargets[e] == victim)
                    {
                        const auto * f = activePairs[e].facts;
                        shooterAbandonsCapture =
                            (f != nullptr && f->interruption != CaptureInterruption::None && f->captureCost > 0);
                        break;
                    }
                }
                if (shooterAbandonsCapture)
                {
                    return 0;
                }
                if (terrain.policy == TacticalReply::TargetUnit)
                {
                    return 1;
                }
                const bool vehicle = !terrain.units[index].capper;
                const bool infantry = terrain.units[run.pool[shooter]].capper;
                return (!infantry && vehicle) ? 1 : 0;
            }
        };

        struct EdgeAllowedAdapter
        {
            CombatReplyPlanner & planner;
            bool operator()(std::size_t edge, std::size_t s, std::size_t t) const
            {
                return planner.edgeAllowed(edge, s, t);
            }
        };

        struct EdgePrimaryAdapter
        {
            CombatReplyPlanner & planner;
            double operator()(std::size_t edge, std::size_t, std::size_t t, std::int32_t hp) const
            {
                return planner.edgePrimaryDamage(edge, t, hp);
            }
        };

        struct EdgeCounterAdapter
        {
            CombatReplyPlanner & planner;
            MilliFunds operator()(std::size_t edge, std::size_t s, std::size_t t, std::int32_t hp) const
            {
                return planner.edgeCounterDamage(edge, s, t, hp);
            }
        };

        struct EdgeCaptureCostAdapter
        {
            const std::vector<CombatReplyPair> & activePairs;
            MilliFunds operator()(std::size_t edge, std::size_t, std::size_t) const
            {
                return activePairs[edge].facts->captureCost;
            }
        };

        struct ShotRecorderAdapter
        {
            CombatReplyPlanner & planner;
            void operator()(std::size_t edge, const OneActionShot & chosen) const
            {
                planner.onChosenShot(edge, chosen);
            }
        };

        struct VictimPriorityAdapter
        {
            const CombatReplyPlanner & planner;
            int operator()(std::size_t shooter, std::size_t victim) const
            {
                return planner.victimPriority(shooter, victim);
            }
        };
    }

    LoadedCombatWeapon supportWeapon(const CombatTerrain &terrain, int actor, int target, int distance,
                                            const std::array<int,2> &load)
    {
        const auto slotsAtRange = terrain.weaponSlots ? terrain.weaponSlots(actor,target,distance) :
                                                       std::array<double,2>{terrain.weapon(actor,target,distance),-1.};
        LoadedCombatWeapon selected;
        for (int n=0;n<2;++n)
            if (load[n] != 0 && slotsAtRange[n] >= 0 && (selected.slot < 0 || slotsAtRange[n] > selected.base))
                selected = {slotsAtRange[n],n};
        return selected;
    }

    int minimumTerrainEntryCost(const MobilityCostGrid &grid)
    {
        int minimum=std::numeric_limits<int>::max();
        for(int y=0;y<grid.height();++y) for(int x=0;x<grid.width();++x)
            for(auto dir:ENTRY_DIRECTIONS)
                if(const auto cost=grid.cost(x,y,dir);cost>=0) minimum=std::min(minimum,cost);
        return minimum;
    }

    std::int64_t prepareCaptureMovementBounds(const CombatTerrain &terrain,std::int64_t &budget)
    {
        const auto before=budget;
        if(!terrain.movementCache) return 0;
        auto &bounds=terrain.movementCache->minimumEntryCost;
        for(const auto &grid:terrain.grids)
        {
            if(bounds.contains(&grid)) continue;
            const auto work=static_cast<std::int64_t>(grid.width())*grid.height()*ENTRY_DIRECTION_COUNT;
            if(static_cast<std::uint64_t>(work)>static_cast<std::uint64_t>(budget)) break;
            budget-=work;
            bounds.emplace(&grid,minimumTerrainEntryCost(grid));
        }
        return before-budget;
    }

    CombatReplyPosition::CombatReplyPosition(const CombatTerrain &terrain, std::span<const PlanReplyAction> actions,
                        const ResolvedPlanReply &resolved,
                        CombatMovementCache::ReplyScratch *scratch)
        : m_terrain(terrain),
          m_units(scratch ? scratch->posUnits : m_ownedUnits),
          m_cells(scratch ? scratch->posCells : m_ownedCells),
          m_reach(scratch ? scratch->posReach : m_ownedReach),
          m_reachDirty(scratch ? scratch->posReachDirty : m_ownedReachDirty),
          m_lookupKey(scratch ? scratch->posLookupKey : m_ownedLookupKey)
    {
        const std::size_t cellCount = static_cast<std::size_t>(terrain.width) * terrain.height;
        m_cells.assign(cellCount, NO_UNIT);
        clearReach();
        if (m_reach.size() != terrain.units.size())
        {
            m_reach.assign(terrain.units.size(), nullptr);
        }
        m_units.clear();
        m_units.reserve(terrain.units.size());
        for (const CombatPawn & src : terrain.units)
        {
            m_units.push_back(PosPawn{
                src.tile, src.present, src.enemy, src.ignoresCollision,
                src.grid, src.movement, src.engineUnitId, src.capper, src.carrying});
        }
        if(terrain.orderedOpening && terrain.orderedOpening->afterService.size()==m_units.size())
            for(std::size_t i=0;i<m_units.size();++i)if(m_units[i].enemy){
                const auto mp=unchangedOpeningMovement(false,terrain.units[i].movementBeforeFuel,terrain.orderedOpening->afterService[i].fuel);
                if(mp)m_units[i].movement=*mp;
            }
        for (std::size_t i = 0; i < actions.size(); ++i)
        {
            const auto &bundle = actions[i].pCandidate->bundle;
            auto &pawn = m_units.at(bundle.unitId);
            if (isTransportLoadBundle(bundle))
            {
                pawn.tile = bundle.destination;
                pawn.present = false;
            }
            else
            {
                pawn.tile = bundle.destination;
                pawn.present = resolved.targets[i].target.hp > 0;
            }
        }
        for (const auto &[index, damage] : resolved.own.chain.chain)
        {
            if (damage.after <= 0 && !isTerrainTargetId(index) &&
                index >= 0 && index < static_cast<int>(m_units.size()))
            {
                m_units.at(index).present = false;
            }
        }
        for (std::size_t i = 0; i < m_units.size(); ++i)
        {
            if (m_units[i].present)
            {
                m_cells[cell(m_units[i].tile)] = static_cast<std::int32_t>(i);
            }
        }
    }

    CombatReplyPosition::CombatReplyPosition(const CombatTerrain &terrain, std::span<const CombatPosPawn> position,
                                                std::int64_t &work)
        : m_terrain(terrain), m_ownedUnits(position.begin(), position.end()),
          m_ownedCells(static_cast<std::size_t>(terrain.width) * terrain.height, NO_UNIT),
          m_ownedReach(position.size()), m_units(m_ownedUnits), m_cells(m_ownedCells), m_reach(m_ownedReach),
          m_reachDirty(m_ownedReachDirty), m_lookupKey(m_ownedLookupKey), m_vacateWork(&work)
    {
        for (std::size_t unit = 0; unit < m_units.size(); ++unit)
        {
            if (m_units[unit].present)
                m_cells[cell(m_units[unit].tile)] = static_cast<int>(unit);
        }
    }

    CombatReplyPosition::~CombatReplyPosition()
    {
        clearReach();
    }

    bool CombatReplyPosition::sameLivingRoster(const OpeningLaneState &state) const
    {
        if(state.size()!=m_units.size())return false;
        for(std::size_t i=0;i<state.size();++i){
            const auto &p=m_units[i];const auto &v=state[i];
            if((v.hp>0)!=p.present || v.side!=static_cast<int>(p.enemy) || (p.present && v.at!=p.tile))return false;
        }
        return true;
    }

    int CombatReplyPosition::movementCost(int unit, TilePoint tile)
    {
        const auto &pawn = m_units[unit];
        if (!pawn.present || tile == INVALID_TILE)
            return UNREACHABLE;
        if (pawn.tile == tile)
            return 0;
        if (tile.x < 0 || tile.x >= m_terrain.width || tile.y < 0 || tile.y >= m_terrain.height ||
            m_cells[cell(tile)] != NO_UNIT || m_terrain.friendlyBirthSites.contains({tile.x, tile.y}))
            return UNREACHABLE;
        return travelCost(unit, tile);
    }

    bool CombatReplyPosition::pay(std::int64_t work)
    {
        if (!m_vacateWork)
            return m_terrain.pay(work);
        if (*m_vacateWork < work)
            return false;
        *m_vacateWork -= work;
        return true;
    }

    int CombatReplyPosition::travelCost(int unit, TilePoint tile)
    {
        const auto &pawn = m_units[unit];
        if (!pawn.present || pawn.grid < 0 || !m_terrain.grids[pawn.grid].onGrid(tile.x, tile.y))
            return UNREACHABLE;
        CombatMovementCache::Costs & slot = m_reach[static_cast<std::size_t>(unit)];
        if (!slot)
        {
            slot = reachable(pawn);
            m_reachDirty.push_back(unit);
        }
        return (*slot)[cell(tile)];
    }

    std::vector<CombatBlockOrder> CombatReplyPosition::buildVacateChain(
        int blocker, int follower, const std::vector<bool> &unavailable)
    {
        const auto canVacate = [&](int unit) {
            return unit != follower && !unavailable[unit] && m_units[unit].present &&
                m_units[unit].enemy && m_units[unit].grid >= 0 && m_units[unit].movement > 0;
        };
        if (!canVacate(blocker))
            return {};
        std::vector<int> parent(m_units.size(), NO_UNIT);
        std::vector<int> frontier{blocker};
        parent[blocker] = blocker;
        for (std::size_t next = 0; next < frontier.size(); ++next)
        {
            const int unit = frontier[next];
            const auto &pawn = m_units[unit];
            const bool hasFreeSteps = m_terrain.grids[pawn.grid].hasZeroCost();
            const int left = hasFreeSteps ? 0 : std::max(0, pawn.tile.x - pawn.movement);
            const int top = hasFreeSteps ? 0 : std::max(0, pawn.tile.y - pawn.movement);
            const int lastX = m_terrain.width - 1;
            const int lastY = m_terrain.height - 1;
            const int right = hasFreeSteps ? lastX : pawn.tile.x + std::min(pawn.movement, lastX - pawn.tile.x);
            const int bottom = hasFreeSteps ? lastY : pawn.tile.y + std::min(pawn.movement, lastY - pawn.tile.y);
            if (!pay(static_cast<std::int64_t>(right - left + 1) * (bottom - top + 1)))
            {
                m_exhausted = true;
                return {};
            }
            if (travelCost(unit, pawn.tile) < 0)
                continue;
            const auto &costs = *m_reach[unit];
            auto destination = INVALID_TILE;
            int bestCost = std::numeric_limits<int>::max();
            for (int y = top; y <= bottom; ++y)
            {
                for (int x = left; x <= right; ++x)
                {
                    const TilePoint tile{x, y};
                    const auto square = cell(tile);
                    const int cost = costs[square];
                    if (cost < 0 || m_terrain.friendlyBirthSites.contains({x, y}))
                        continue;
                    const int occupant = m_cells[square];
                    if (occupant == NO_UNIT && cost < bestCost)
                    {
                        destination = tile;
                        bestCost = cost;
                    }
                    else if (occupant != NO_UNIT && parent[occupant] == NO_UNIT && canVacate(occupant))
                    {
                        parent[occupant] = unit;
                        frontier.push_back(occupant);
                    }
                }
            }
            if (destination == INVALID_TILE)
                continue;
            // The last vacater frees the first reachable endpoint for the rest of the chain.
            std::vector<CombatBlockOrder> orders;
            int mover = unit;
            for (;;)
            {
                const auto &movingPawn = m_units[mover];
                orders.push_back({mover, movingPawn.engineUnitId, movingPawn.tile, destination, false,
                                  travelCost(mover, destination)});
                if (mover == blocker)
                    return orders;
                destination = movingPawn.tile;
                mover = parent[mover];
            }
        }
        return {};
    }

    const std::vector<CombatBlockOrder> & CombatReplyPosition::vacateForShot(
        int shooter, TilePoint tile, const std::vector<bool> &unavailable)
    {
        static const std::vector<CombatBlockOrder> noVacates;
        if (tile.x < 0 || tile.x >= m_terrain.width || tile.y < 0 || tile.y >= m_terrain.height)
            return noVacates;
        const int blocker = m_cells[cell(tile)];
        if (blocker == NO_UNIT || blocker == shooter || !m_units[blocker].enemy ||
            m_terrain.friendlyBirthSites.contains({tile.x, tile.y}))
            return noVacates;
        const auto [it, inserted] = m_vacateChains.try_emplace({shooter, blocker});
        if (inserted && travelCost(shooter, tile) >= 0)
            it->second = buildVacateChain(blocker, shooter, unavailable);
        return it->second;
    }

    void CombatReplyPosition::applyVacates(std::span<const CombatBlockOrder> orders)
    {
        for (const auto &order : orders)
        {
            auto &pawn = m_units[order.unitIndex];
            m_cells[cell(pawn.tile)] = NO_UNIT;
            pawn.tile = order.destination;
            m_cells[cell(pawn.tile)] = order.unitIndex;
        }
        if (!orders.empty())
            clearReach();
    }

    void CombatReplyPosition::reserveExits(int target, const std::vector<bool> &spent, std::vector<TilePoint> &reserved,
                      CombatEncirclement &trap)
    {
        const auto &victim = m_units[target];
        if (!victim.present || victim.grid < 0 || victim.ignoresCollision || victim.movement <= 0)
            return;
        refreshExits(trap);
        std::vector<TilePoint> exits;
        for (const auto &exit : trap.exits)
        {
            if (!exit.passable)
                continue;
            if (exit.unitIndex != NO_UNIT && !m_units[exit.unitIndex].enemy)
                return;
            if (exit.unitIndex == NO_UNIT || !spent[exit.unitIndex])
                exits.push_back(exit.tile);
        }
        if (exits.empty())
            return;
        struct Cover
        {
            bool feasible{};
            int abandoned{}, vehicles{}, travel{};
            std::array<int, 4> units{NO_UNIT, NO_UNIT, NO_UNIT, NO_UNIT};
            std::array<int,4> costs{};
            auto rank() const { return std::tie(abandoned, vehicles, travel, units); }
        };
        const int limit = 1 << static_cast<int>(exits.size());
        std::array<Cover, 16> solutions{};
        solutions[0].feasible = true;
        for (int i = 0; i < static_cast<int>(m_units.size()); ++i)
        {
            const auto &pawn = m_units[i];
            if (!pawn.enemy || !pawn.present || spent[i])
                continue;
            if (!m_terrain.pay(limit * static_cast<int>(exits.size())))
            {
                m_exhausted = true;
                return;
            }
            std::array<int, 4> costs{};
            for (int k = 0; k < static_cast<int>(exits.size()); ++k)
                costs[k] = movementCost(i, exits[k]);
            for (int mask = limit - 1; mask >= 0; --mask)
            {
                if (!solutions[mask].feasible)
                    continue;
                for (int k = 0; k < static_cast<int>(exits.size()); ++k)
                {
                    if ((mask & (1 << k)) || costs[k] < 0)
                        continue;
                    auto choice = solutions[mask];
                    choice.units[k] = i;
                    choice.costs[k] = costs[k];
                    choice.abandoned += pawn.carrying && pawn.tile != exits[k];
                    choice.vehicles += !pawn.capper;
                    choice.travel += costs[k];
                    auto &next = solutions[mask | (1 << k)];
                    if (!next.feasible || choice.rank() < next.rank())
                        next = choice;
                }
            }
        }
        const auto &cover = solutions[limit - 1];
        if (!cover.feasible || m_exhausted)
            return;
        for (int k = 0; k < static_cast<int>(exits.size()); ++k)
        {
            int i = cover.units[k];
            auto &pawn = m_units[i];
            trap.blockOrders.push_back({i, pawn.engineUnitId, pawn.tile, exits[k], false, cover.costs[k]});
            m_cells[cell(pawn.tile)] = NO_UNIT;
            pawn.tile = reserved[i] = exits[k];
            m_cells[cell(pawn.tile)] = i;
        }
        clearReach();
    }

    void CombatReplyPosition::refreshExits(CombatEncirclement &trap) const
    {
        trap.exits.clear();
        trap.sealed = false;
        const auto &pawn = m_units.at(trap.targetKnowledge);
        if (!pawn.present || pawn.grid < 0 || pawn.ignoresCollision)
            return;
        const auto &grid = m_terrain.grids[pawn.grid];
        bool open = false, movable = false;
        for (auto direction : ENTRY_DIRECTIONS)
        {
            const auto delta = entryStep(direction);
            TilePoint tile{pawn.tile.x + delta.dx, pawn.tile.y + delta.dy};
            if (!grid.onGrid(tile.x, tile.y))
                continue;
            const int cost = grid.cost(tile.x, tile.y, direction), occupant = m_cells[cell(tile)];
            const bool passable = cost >= 0 && cost <= pawn.movement;
            trap.exits.push_back({tile, occupant, occupant == NO_UNIT ? NO_UNIT : m_units[occupant].engineUnitId, passable});
            movable |= passable;
            open |= passable && (occupant == NO_UNIT || !m_units[occupant].enemy);
        }
        trap.sealed = movable && !open;
    }

    void CombatReplyPosition::apply(std::int32_t shooter, TilePoint firing, bool shooterSurvives, std::int32_t target,
               bool targetSurvives)
    {
        auto &pawn = m_units[shooter];
        m_cells[cell(pawn.tile)] = NO_UNIT;
        pawn.tile = firing;
        pawn.present = shooterSurvives;
        if (shooterSurvives)
            m_cells[cell(firing)] = shooter;
        if (!targetSurvives)
        {
            m_cells[cell(m_units[target].tile)] = NO_UNIT;
            m_units[target].present = false;
        }
        clearReach();
    }

    void CombatReplyPosition::applyOpeningFight(const OpeningRecruitFight &shot)
    {
        auto &pawn=m_units[shot.shooter];
        m_cells[cell(pawn.tile)]=NO_UNIT;
        pawn.tile=shot.from;
        pawn.present=shot.stockAfter>0;
        if(pawn.present) m_cells[cell(pawn.tile)]=shot.shooter;
        clearReach();
    }

    std::vector<TilePoint> CombatReplyPosition::locations() const
    {
        std::vector<TilePoint> positions;
        positions.reserve(m_units.size());
        for (const auto &unit : m_units)
            positions.push_back(unit.present ? unit.tile : INVALID_TILE);
        return positions;
    }

    void CombatReplyPosition::clearReach()
    {
        m_vacateChains.clear();
        for (const std::int32_t unit : m_reachDirty)
        {
            m_reach[static_cast<std::size_t>(unit)].reset();
        }
        m_reachDirty.clear();
    }

    CombatMovementCache::Costs CombatReplyPosition::reachable(const PosPawn &pawn)
    {
        const auto &grid = m_terrain.grids[pawn.grid];
        auto *cache = m_terrain.movementCache.get();
        const int startCell = static_cast<int>(cell(pawn.tile));
        const bool hasBirthSites = !m_terrain.friendlyBirthSites.empty();
        if (cache)
        {
            if (!pay(1))
            {
                m_exhausted = true;
                return std::make_shared<const std::vector<std::int32_t>>(m_cells.size(), UNREACHABLE);
            }
            const CombatMovementCache::UnblockedKey uKey{pawn.grid, startCell, pawn.movement};
            auto uIt = cache->unblockedFields.find(uKey);
            if (uIt == cache->unblockedFields.end())
            {
                // Static unblocked geometry: never charge variable cache-miss work so 1T/4T/8T workUsed is bit-identical.
                auto computed = std::make_shared<std::vector<std::int32_t>>(m_cells.size(), UNREACHABLE);
                auto &uCosts = *computed;
                std::vector<int> reachCells;
                static constexpr std::int32_t DIAL_MAX_MOVEMENT = 64;
                uCosts[startCell] = 0;
                if (pawn.movement >= 0 && pawn.movement <= DIAL_MAX_MOVEMENT)
                {
                    std::vector<std::vector<int>> buckets(static_cast<std::size_t>(pawn.movement) + 1);
                    buckets[0].push_back(startCell);
                    for (std::int32_t cost = 0; cost <= pawn.movement; ++cost)
                    {
                        auto & b = buckets[static_cast<std::size_t>(cost)];
                        while (!b.empty())
                        {
                            const int curCell = b.back();
                            b.pop_back();
                            if (cost != uCosts[curCell])
                                continue;
                            reachCells.push_back(curCell);
                            const int x = curCell % m_terrain.width;
                            const int y = curCell / m_terrain.width;
                            for (const auto direction : ENTRY_DIRECTIONS)
                            {
                                const auto step = entryStep(direction);
                                TilePoint next{x + step.dx, y + step.dy};
                                const auto price = grid.cost(next.x, next.y, direction);
                                if (price < 0 || price > pawn.movement - cost)
                                    continue;
                                const int slot = static_cast<int>(cell(next));
                                const std::int32_t nextCost = cost + price;
                                if (uCosts[slot] >= 0 && uCosts[slot] <= nextCost)
                                    continue;
                                uCosts[slot] = nextCost;
                                buckets[static_cast<std::size_t>(nextCost)].push_back(slot);
                            }
                        }
                    }
                }
                else
                {
                    using Entry = std::pair<std::int32_t, int>;
                    const auto cmp = [](const Entry & a, const Entry & b) { return a.first > b.first; };
                    std::vector<Entry> heap;
                    heap.emplace_back(0, startCell);
                    while (!heap.empty())
                    {
                        std::pop_heap(heap.begin(), heap.end(), cmp);
                        const auto [cost, curCell] = heap.back();
                        heap.pop_back();
                        if (cost != uCosts[curCell])
                            continue;
                        reachCells.push_back(curCell);
                        const int x = curCell % m_terrain.width;
                        const int y = curCell / m_terrain.width;
                        for (const auto direction : ENTRY_DIRECTIONS)
                        {
                            const auto step = entryStep(direction);
                            TilePoint next{x + step.dx, y + step.dy};
                            const auto price = grid.cost(next.x, next.y, direction);
                            if (price < 0 || price > pawn.movement - cost)
                                continue;
                            const int slot = static_cast<int>(cell(next));
                            const std::int32_t nextCost = cost + price;
                            if (uCosts[slot] >= 0 && uCosts[slot] <= nextCost)
                                continue;
                            uCosts[slot] = nextCost;
                            heap.emplace_back(nextCost, slot);
                            std::push_heap(heap.begin(), heap.end(), cmp);
                        }
                    }
                }
                uIt = cache->unblockedFields.emplace(
                    uKey, CombatMovementCache::UnblockedField{std::move(computed), std::move(reachCells)}).first;
            }
            if (pawn.ignoresCollision)
            {
                ++cache->hits;
                return uIt->second.costs;
            }
            auto &blocked = std::get<4>(m_lookupKey);
            blocked.clear();
            for (const int slot : uIt->second.reachableCells)
            {
                if (slot == startCell)
                    continue;
                const auto occupant = m_cells[slot];
                if ((occupant != NO_UNIT && !m_units[occupant].enemy) ||
                    (hasBirthSites && m_terrain.friendlyBirthSites.contains({slot % m_terrain.width, slot / m_terrain.width})))
                {
                    blocked.push_back(slot);
                }
            }
            if (blocked.empty())
            {
                ++cache->hits;
                return uIt->second.costs;
            }
            std::get<0>(m_lookupKey) = pawn.grid;
            std::get<1>(m_lookupKey) = startCell;
            std::get<2>(m_lookupKey) = pawn.movement;
            std::get<3>(m_lookupKey) = false;
            if (auto prior = cache->fields.find(m_lookupKey); prior != cache->fields.end())
            {
                ++cache->hits;
                return prior->second;
            }
            ++cache->misses;
        }
        auto computed = std::make_shared<std::vector<std::int32_t>>(m_cells.size(),UNREACHABLE);
        auto &costs = *computed;
        // Charge Dijkstra settlement work only on uncached boards so private worker caches never shift workUsed.
        if (!cache && !pay(static_cast<std::int64_t>(costs.size())))
        {
            m_exhausted = true;
            return computed;
        }
        static constexpr std::int32_t DIAL_MAX_MOVEMENT = 64;
        const int startCellIdx = static_cast<int>(cell(pawn.tile));
        costs[startCellIdx] = 0;
        const bool useCache = (cache != nullptr);
        const auto settle = [this](std::int64_t work) { return pay(work); };
        if (pawn.movement >= 0 && pawn.movement <= DIAL_MAX_MOVEMENT)
        {
            std::vector<std::vector<int>> buckets(static_cast<std::size_t>(pawn.movement) + 1);
            buckets[0].push_back(startCellIdx);
            BlockedDialPusher dialPush{buckets};
            for (std::int32_t cost = 0; cost <= pawn.movement && !m_exhausted; ++cost)
            {
                auto & b = buckets[static_cast<std::size_t>(cost)];
                while (!b.empty() && !m_exhausted)
                {
                    const int curCell = b.back();
                    b.pop_back();
                    if (!relaxBlockedNeighborCells(m_terrain, pawn, grid, m_units, m_cells, hasBirthSites,
                                                   useCache, costs, cost, curCell, m_exhausted, dialPush, settle))
                    {
                        break;
                    }
                }
            }
        }
        else
        {
            std::vector<ReachHeapEntry> heap;
            heap.emplace_back(0, startCellIdx);
            BlockedHeapPusher heapPush{heap};
            while (!heap.empty() && !m_exhausted)
            {
                std::pop_heap(heap.begin(), heap.end(), compareReachHeapEntry);
                const auto [cost, curCell] = heap.back();
                heap.pop_back();
                if (!relaxBlockedNeighborCells(m_terrain, pawn, grid, m_units, m_cells, hasBirthSites,
                                               useCache, costs, cost, curCell, m_exhausted, heapPush, settle))
                {
                    break;
                }
            }
        }
        if (cache && !m_exhausted)
        {
            if (cache->fields.size() >= CombatMovementCache::maxEntries)
                cache->fields.clear();
            cache->fields.emplace(m_lookupKey, computed);
        }
        return computed;
    }

    std::optional<PlanReplyRun> combatPlanReply(const ResolvedPlanReply &resolved,
                                                       std::span<const PlanReplyAction> actions,
                                                       const CombatTerrain &terrain, std::vector<TilePoint> &locations,
                                                       FlatIntMap<int> &enemyReplyHp,
                                                       CombatEncirclement *containment,
                                                       FlatIntMap<double> *realAfter,
                                                       std::vector<LethalFiringThreat> *lethalThreats,
                                                       CaptureChips *captureChips,
                                                       std::optional<OpeningRecruitFight> *recruitFight,
                                                       std::vector<TilePoint> *alternativeFiringSquares,
                                                       std::vector<OpeningRecruitWindow> *openingWindows,
                                                       std::vector<OpeningLaneAction> *servicedShots,
                                                       std::vector<int> *counterWeapons,
                                                       std::optional<std::span<const OpeningLaneShot>> fixedShots,
                                                       const ReplyWaveExclusions & exclusions)
    {
        CombatMovementCache::ReplyScratch localScratch;
        CombatMovementCache::ReplyScratch &scratch =
            terrain.movementCache ? terrain.movementCache->replyScratch : localScratch;
        CombatReplyPosition position(terrain, actions, resolved, &scratch);
        if (realAfter)
        {
            for (int i = 0; i < static_cast<int>(terrain.units.size()); ++i)
                if (terrain.units[i].enemy && terrain.units[i].present && terrain.units[i].realHp >= 0)
                    (*realAfter)[i] = terrain.units[i].realHp;
            for (const auto &[i, hp] : resolved.own.targetRealAfter)
                if (!isTerrainTargetId(i))
                    (*realAfter)[i] = hp;
        }
        PlanReplyRun run;
        for (const auto &[index, damage] : resolved.own.chain.chain)
            if (!isTerrainTargetId(index))
                enemyReplyHp[index] = damage.after;
        run.pool.reserve(resolved.startHp.size());
        run.poolHp.reserve(resolved.startHp.size());
        for (const auto &[index, startHp] : resolved.startHp)
        {
            run.pool.push_back(index);
            const auto changed = resolved.own.chain.chain.find(index);
            run.poolHp.push_back(changed == resolved.own.chain.chain.end() ? startHp : changed->second.after);
        }
        auto &targetUnits = scratch.targetUnits;
        targetUnits.clear();
        targetUnits.reserve(actions.size() + terrain.observedDefenders.size());
        for(const auto &action:actions){
            targetUnits.push_back(action.pCandidate->bundle.unitId);
        }
        for(const auto &defender:terrain.observedDefenders){
            targetUnits.push_back(defender.knowledgeIndex);
        }
        if(targetUnits.size()!=resolved.targets.size())return std::nullopt;
        // All defenders share the same E0 resource timeline, including those
        // whose F0 shot is part of this plan rather than the observed prefix.
        auto &counterLoad = scratch.counterLoad;
        counterLoad.clear();
        counterLoad.reserve(targetUnits.size());
        for(std::size_t i=0;i<targetUnits.size();++i){
            auto rounds=terrain.units.at(targetUnits[i]).ammoByWeapon;
            if(i<resolved.own.ownShots.size()){
                const auto &own=resolved.own.ownShots[i];
                if(own.target!=NO_UNIT)spendCombatRound(rounds,own.report.weapon);
            }
            counterLoad.push_back(rounds);
        }
        if (!terrain.pay(static_cast<std::int64_t>(resolved.targets.size()) * (1 + run.pool.size()) * (1 + run.pool.size()) +
                         static_cast<std::int64_t>(terrain.width) * terrain.height))
            return std::nullopt;
        using Pair = CombatReplyPair;
        const std::size_t shooterCount = run.pool.size();
        constexpr std::size_t NO_POOL_POS = std::numeric_limits<std::size_t>::max();
        auto &poolPosByUnit = scratch.poolPosByUnit;
        poolPosByUnit.assign(terrain.units.size(), NO_POOL_POS);
        for (std::size_t s = 0; s < shooterCount; ++s)
        {
            const int uid = run.pool[s];
            if (uid >= 0 && uid < static_cast<int>(poolPosByUnit.size()))
                poolPosByUnit[static_cast<std::size_t>(uid)] = s;
        }
        const auto poolSlotOf = [&](int shooterIndex) -> std::size_t {
            if (shooterIndex >= 0 && shooterIndex < static_cast<int>(poolPosByUnit.size()))
            {
                const std::size_t pos = poolPosByUnit[static_cast<std::size_t>(shooterIndex)];
                if (pos != NO_POOL_POS)
                    return pos;
            }
            return static_cast<std::size_t>(
                std::lower_bound(run.pool.begin(), run.pool.end(), shooterIndex) - run.pool.begin());
        };
        auto &shooterCounts = scratch.shooterCounts;
        auto &lastTarget = scratch.lastTarget;
        auto &targets = scratch.targets;
        shooterCounts.assign(shooterCount, 0);
        lastTarget.assign(shooterCount, NO_POOL_POS);
        targets.clear();
        targets.reserve(resolved.targets.size());
        for (std::size_t t = 0; t < resolved.targets.size(); ++t)
        {
            targets.push_back(resolved.targets[t].target);
            const auto &entry = resolved.entries[t];
            for (const auto slot : entry.shooterSlots)
            {
                const auto &facts = entry.pFacts->tile->shooters[slot];
                const auto counter = entry.pFacts->shots[slot].counterRawBase;
                if (!std::isfinite(counter) || counter > std::numeric_limits<std::int32_t>::max())
                    return std::nullopt;
                const std::size_t s = poolSlotOf(facts.shooterIndex);
                if (lastTarget[s] != t)
                {
                    lastTarget[s] = t;
                    ++shooterCounts[s];
                }
            }
        }
        auto &shooterOffsets = scratch.shooterOffsets;
        shooterOffsets.assign(shooterCount + 1, 0);
        for (std::size_t s = 0; s < shooterCount; ++s)
            shooterOffsets[s + 1] = shooterOffsets[s] + shooterCounts[s];
        const std::size_t totalEdges = shooterOffsets[shooterCount];
        auto &edgeTargets = scratch.edgeTargets;
        auto &activePairs = scratch.activePairs;
        auto &writeCursor = scratch.writeCursor;
        edgeTargets.assign(totalEdges, 0);
        if (activePairs.size() < totalEdges)
            activePairs.resize(totalEdges);
        for (std::size_t ei = 0; ei < totalEdges; ++ei)
            activePairs[ei].reset();
        writeCursor.assign(shooterOffsets.begin(),
                           shooterOffsets.begin() + static_cast<std::ptrdiff_t>(shooterCount));
        std::fill(lastTarget.begin(), lastTarget.end(), NO_POOL_POS);
        for (std::size_t t = 0; t < resolved.targets.size(); ++t)
        {
            const auto &entry = resolved.entries[t];
            for (const auto slot : entry.shooterSlots)
            {
                const auto &facts = entry.pFacts->tile->shooters[slot];
                const std::size_t s = poolSlotOf(facts.shooterIndex);
                std::size_t edgeIdx = 0;
                if (lastTarget[s] == t)
                {
                    edgeIdx = writeCursor[s] - 1;
                }
                else
                {
                    lastTarget[s] = t;
                    edgeIdx = writeCursor[s]++;
                    edgeTargets[edgeIdx] = t;
                }
                auto & cell = activePairs[edgeIdx];
                cell.facts = &facts;
                cell.base = &entry.pFacts->shots[slot];
            }
        }
        auto &shooterAllowed = scratch.shooterAllowed;
        shooterAllowed.assign(shooterCount, 1);
        for (std::size_t s = 0; s < shooterCount; ++s)
        {
            const int id = run.pool[s];
            if (run.poolHp[s] <= 0 || std::ranges::find(exclusions.withdrawn, id) != exclusions.withdrawn.end() ||
                (terrain.policy == TacticalReply::InfantryCapture && terrain.units[id].capper) ||
                (terrain.policy == TacticalReply::PreserveCapture && terrain.units[id].carrying) ||
                (terrain.policy == TacticalReply::WaitOnProperty && terrain.units[id].engineUnitId == terrain.replyTarget) ||
                (terrain.openingRecruitTarget && terrain.openingRecruitTarget->shooter == id))
            {
                shooterAllowed[s] = 0;
            }
        }
        CombatEncirclement trap;
        bool contain = false;
        auto &spent = scratch.spent;
        auto &reserved = scratch.reserved;
        auto &realHp = scratch.realHp;
        spent.assign(terrain.units.size(), false);
        reserved.assign(terrain.units.size(), INVALID_TILE);
        realHp.clear();
        realHp.reserve(resolved.targets.size());
        for (std::size_t t = 0; t < resolved.targets.size(); ++t)
        {
            realHp.push_back(targets[t].hp);
            if (terrain.policy == TacticalReply::ContainUnit && terrain.replyTarget != NO_UNIT &&
                targets[t].unitId == terrain.replyTarget)
            {
                contain = true;
                trap.target = terrain.replyTarget;
                trap.targetKnowledge = targetUnits[t];
                trap.center = resolved.entries[t].destination;
            }
        }
        auto & firedFrom = scratch.firedFrom;
        firedFrom.clear();
        bool incompleteOpening = false;
        const auto * ordered = terrain.orderedOpening;
        const auto orders = ordered ? std::span<const OpeningLaneAction>(ordered->prefix)
                                    : std::span<const OpeningLaneAction>{};
        OrderedOpeningReplay prefix(orders);
        OpeningLaneState orderedState;
        std::optional<OpeningLaneAction> prepared;
        if (ordered)
        {
            if (!position.sameLivingRoster(ordered->afterService) || !terrain.workLeft || !ordered->exchange)
                return std::nullopt;
            orderedState = ordered->afterService;
            for (std::size_t i = 0; i < orderedState.size(); ++i)
            {
                if (terrain.units[i].enemy)
                {
                    enemyReplyHp[i] = ceilHpSteps(orderedState[i].hp / 10.0);
                    if (realAfter)
                        (*realAfter)[i] = orderedState[i].hp / 10.0;
                }
            }
        }
        CombatReplyPlanner planner{
            terrain, resolved, position, run, targetUnits, targets, shooterOffsets, edgeTargets,
            activePairs, counterLoad, spent, reserved, realHp, firedFrom, enemyReplyHp,
            trap, contain, prefix, orderedState, prepared, incompleteOpening,
            realAfter, lethalThreats, captureChips, recruitFight,
            alternativeFiringSquares, openingWindows, servicedShots, counterWeapons, fixedShots, exclusions};
        planner.tryNewborn(false);
        run.reply = oneActionReplySparse(
            targets, run.pool, shooterOffsets, edgeTargets,
            EdgeAllowedAdapter{planner},
            EdgePrimaryAdapter{planner},
            EdgeCounterAdapter{planner},
            EdgeCaptureCostAdapter{activePairs},
            ShotRecorderAdapter{planner},
            VictimPriorityAdapter{planner},
            static_cast<bool>(terrain.ownFire), shooterAllowed);
        if (position.exhausted())
            return std::nullopt;
        if (contain && trap.targetKnowledge != NO_UNIT)
        {
            if (trap.openerKnowledge == NO_UNIT)
                planner.reserveContainmentPosts();
            if (position.exhausted())
                return std::nullopt;
        }
        planner.tryNewborn(true);
        if (incompleteOpening || !prefix.complete() || (fixedShots && firedFrom.size() != fixedShots->size()))
            return std::nullopt;
        if (contain && trap.targetKnowledge!=NO_UNIT)
        {
            position.refreshExits(trap);
            if (containment) *containment=std::move(trap);
        }
        locations = position.locations();
        for (std::size_t i = 0; i < firedFrom.size(); ++i)
            run.reply.shots[i].firingTile = firedFrom[i];
        return run;
    }

    std::optional<PlanReplyRun> combatPlanReply(const ResolvedPlanReply &resolved,
                                                       std::span<const PlanReplyAction> actions,
                                                       const CombatTerrain &terrain, std::vector<TilePoint> &locations,
                                                       std::map<int, int> &enemyReplyHp,
                                                       CombatEncirclement *containment,
                                                       std::map<int,double> *realAfter,
                                                       std::vector<LethalFiringThreat> *lethalThreats,
                                                       CaptureChips *captureChips,
                                                       std::optional<OpeningRecruitFight> *recruitFight,
                                                       std::vector<TilePoint> *alternativeFiringSquares,
                                                       std::vector<OpeningRecruitWindow> *openingWindows,
                                                       std::vector<OpeningLaneAction> *servicedShots,
                                                       std::vector<int> *counterWeapons)
    {
        FlatIntMap<int> flatEnemyHp;
        flatEnemyHp.reserve(enemyReplyHp.size());
        for (const auto & [k, v] : enemyReplyHp)
            flatEnemyHp.emplace(k, v);
        FlatIntMap<double> flatRealAfter;
        if (realAfter != nullptr)
        {
            flatRealAfter.reserve(realAfter->size());
            for (const auto & [k, v] : *realAfter)
                flatRealAfter.emplace(k, v);
        }
        auto run = combatPlanReply(
            resolved, actions, terrain, locations, flatEnemyHp, containment,
            realAfter != nullptr ? &flatRealAfter : nullptr, lethalThreats, captureChips,
            recruitFight, alternativeFiringSquares, openingWindows, servicedShots, counterWeapons);
        enemyReplyHp.clear();
        for (const auto & [k, v] : flatEnemyHp)
            enemyReplyHp.emplace(k, v);
        if (realAfter != nullptr)
        {
            realAfter->clear();
            for (const auto & [k, v] : flatRealAfter)
                realAfter->emplace(k, v);
        }
        return run;
    }
}
