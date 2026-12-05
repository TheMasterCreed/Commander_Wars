#include "ai/coordinator/unifiedteamvalue.h"
#include "ai/coordinator/coordinatorcommon.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <type_traits>

namespace Coordinator
{
    struct ForwardCombatHelper;
    namespace
    {
        constexpr int INFINITE_AMMO_SENTINEL = -1;
        constexpr double NO_WALL_HP_REDUCTION_THRESHOLD = 0.0;

        struct FwdUnitEntry
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            TilePoint initTile{INVALID_TILE};
            double hp{0.0};
            MilliFunds cost{0};
            int grid{-1};
            int move{0};
            int minR{1};
            int maxR{1};
            int readyTurn{1};
            bool hasWeapons{false};
            bool canMoveAndFire{true};
            bool canRangeCounter{false};
            bool ignoresCollision{false};
            bool mustVacateProp{false};
            bool capper{false};
            bool firedInE0{false};
            bool usedInF1Ret{false};
            bool fleeingE0{false};
            bool revealedAtF0End{false};
        };

        struct ForwardArcCandidate
        {
            std::size_t shooterIdx{0};
            std::size_t targetIdx{0};
            std::int32_t firstTurn{1};
            std::int32_t safeEnd{1};
            std::int64_t cap{0};
            MilliFunds targetCap{0};
            MilliFunds netGain{0};
            bool consumesMeleeSlot{false};
            int maxMeleeSlots{static_cast<int>(ENTRY_DIRECTIONS.size())};
            double shotHit{0.0};
        };

        int unitMaxAmmoSteps(const CombatPawn & p)
        {
            if (p.maxAmmoByWeapon.empty())
                return std::numeric_limits<int>::max();
            int best = 0;
            for (std::size_t w = 0; w < p.maxAmmoByWeapon.size(); ++w)
            {
                if (p.maxAmmoByWeapon[w] <= 0 && (w >= p.ammoByWeapon.size() || p.ammoByWeapon[w] == INFINITE_AMMO_SENTINEL))
                    return std::numeric_limits<int>::max();
                if (w < p.ammoByWeapon.size())
                    best = std::max(best, p.ammoByWeapon[w] < 0 ? std::numeric_limits<int>::max() : p.ammoByWeapon[w]);
            }
            return best;
        }

    } // namespace

    void UnifiedTeamEvaluator::precomputeForwardEnemies(StaticCache & cache, bool forEnemy)
    {
        auto & targetVec = forEnemy ? cache.forwardFriendlies : cache.forwardEnemies;
        targetVec.clear();
        if (!m_local.weapon && !m_local.weaponSlots)
            return;
        const auto & sourceUnits = forEnemy ? cache.friendlyUnits : cache.enemyUnits;
        targetVec.reserve(sourceUnits.size());
        for (const auto & [uKi, uTile] : sourceUnits)
        {
            const auto & up = m_local.units[static_cast<std::size_t>(uKi)];
            if (!up.present || (up.enemy == forEnemy) || up.replacementCost <= 0 || up.tile == INVALID_TILE)
                continue;
            const auto [uMinR, uMaxR] = unitAttackRange(uKi);
            const bool canMoveFire = unitCanMoveAndFire(uKi);
            const bool canRangeCtr = unitCanCounterOnRangeAttacks(uKi);
            const bool screenable = uMinR <= 1 && !up.ignoresCollision;
            std::int32_t adjOpen = UNIFIED_PROD_OPEN_ADJACENT_SLOTS;
            const int uGrid = pawnTravelGrid(up);
            if (uGrid >= 0 && static_cast<std::size_t>(uGrid) < m_local.grids.size() && screenable)
            {
                const auto & grid = m_local.grids[static_cast<std::size_t>(uGrid)];
                std::int32_t openCount = 0;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector step = entryStep(dir);
                    const int ax = uTile.x + step.dx;
                    const int ay = uTile.y + step.dy;
                    if (grid.onGrid(ax, ay) && tileEnterable(grid, {ax, ay}))
                        ++openCount;
                }
                adjOpen = std::max<std::int32_t>(1, openCount);
            }
            targetVec.push_back(ForwardEnemySummary{
                .ki = uKi,
                .initialTile = uTile,
                .cost = up.replacementCost,
                .move = std::max(0, up.movement),
                .minRange = uMinR,
                .maxRange = uMaxR,
                .directAttackSlots = adjOpen,
                .canMoveAndFire = canMoveFire,
                .canCounterOnRangeAttacks = canRangeCtr,
                .screenableByDirect = screenable,
                .capper = up.capper,
                .fullFirstStrikeThreat = 0,
                .fullCapThreatPerTurn = 0,
            });
        }
    }

    TerrainDefenseRule UnifiedTeamEvaluator::bestMeleeFiringDefense(
        int ki, TilePoint from, TilePoint target, int move, int maxCostBudget) const
    {
        if (!m_local.defense)
            return TerrainDefenseRule{};
        if (move <= 0)
            return m_local.defense(ki, from);
        const int gridId = (ki >= 0 && static_cast<std::size_t>(ki) < m_local.units.size())
            ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(ki)]) : -1;
        const int effGrid = effectiveGridId(gridId);
        bool foundReachable = false;
        TerrainDefenseRule bestReach{};
        bool foundAny = false;
        TerrainDefenseRule bestAny{};
        for (const EntryDirection dir : ENTRY_DIRECTIONS)
        {
            const StepVector step = entryStep(dir);
            const TilePoint adj{target.x + step.dx, target.y + step.dy};
            if (adj.x < 0 || adj.x >= m_local.width || adj.y < 0 || adj.y >= m_local.height)
                continue;
            if (effGrid >= 0 && !tileEnterable(m_local.grids[static_cast<std::size_t>(effGrid)], adj))
                continue;
            const TerrainDefenseRule def = m_local.defense(ki, adj);
            if (!foundAny || def.stars > bestAny.stars)
            {
                foundAny = true;
                bestAny = def;
            }
            if ((!foundReachable || def.stars > bestReach.stars) &&
                (adj == from || gridTileDistance(effGrid, from, adj, false) <= maxCostBudget))
            {
                foundReachable = true;
                bestReach = def;
            }
        }
        if (foundReachable)
            return bestReach;
        if (foundAny)
            return bestAny;
        return m_local.defense(ki, from);
    }

    struct ForwardCombatHelper
    {
        static void collectDialReachableUnoccupied(
            const UnifiedTeamEvaluator & self, const MobilityCostGrid & grid,
            TilePoint origin, int moveBudget, bool ignoresCollision,
            std::uint32_t oppGen, const std::vector<std::uint32_t> & oppGenGrid,
            std::uint32_t sameGen, const std::vector<std::uint32_t> & sameGenGrid,
            int maxFiniteCost, std::vector<TilePoint> & out)
        {
            out.clear();
            const int width = self.m_local.width;
            const int height = self.m_local.height;
            if (moveBudget <= 0 || width <= 0 || height <= 0 || !grid.onGrid(origin.x, origin.y))
                return;
            const std::uint32_t gen = self.nextBfsGen();
            const std::size_t bucketCount = static_cast<std::size_t>(std::clamp(maxFiniteCost, 1, moveBudget)) + 1;
            const std::size_t startIdx = static_cast<std::size_t>(origin.y) * static_cast<std::size_t>(width) +
                static_cast<std::size_t>(origin.x);
            self.m_bfsGen[startIdx] = gen;
            self.m_bfsDist[startIdx] = 0;
            const auto run = [&](auto & buckets) {
                using Cell = typename std::remove_reference_t<decltype(buckets[0])>::value_type;
                buckets[0].push_back(static_cast<Cell>(startIdx));
                std::size_t remaining = 1;
                int curD = 0;
                while (remaining > 0)
                {
                    const std::size_t curB = static_cast<std::size_t>(curD) % bucketCount;
                    while (!buckets[curB].empty())
                    {
                        const std::size_t curIdx = buckets[curB].back();
                        buckets[curB].pop_back();
                        --remaining;
                        if (curD > self.m_bfsDist[curIdx])
                            continue;
                        const int cx = static_cast<int>(curIdx % static_cast<std::size_t>(width));
                        const int cy = static_cast<int>(curIdx / static_cast<std::size_t>(width));
                        if (cx != origin.x || cy != origin.y)
                        {
                            if ((oppGen == 0 || oppGenGrid[curIdx] != oppGen) && (sameGen == 0 || sameGenGrid[curIdx] != sameGen))
                                out.push_back({cx, cy});
                        }
                        for (const EntryDirection dir : ENTRY_DIRECTIONS)
                        {
                            const StepVector sv = entryStep(dir);
                            const int nx = cx + sv.dx;
                            const int ny = cy + sv.dy;
                            if (nx < 0 || nx >= width || ny < 0 || ny >= height || !grid.onGrid(nx, ny))
                                continue;
                            const std::size_t nIdx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(width) +
                                static_cast<std::size_t>(nx);
                            if (!ignoresCollision && oppGen != 0 && oppGenGrid[nIdx] == oppGen)
                                continue;
                            const std::int32_t stepC = grid.cost(nx, ny, dir);
                            if (stepC < 0 || stepC > moveBudget - curD)
                                continue;
                            const int nd = curD + stepC;
                            if (self.m_bfsGen[nIdx] != gen || nd < self.m_bfsDist[nIdx])
                            {
                                self.m_bfsGen[nIdx] = gen;
                                self.m_bfsDist[nIdx] = nd;
                                buckets[static_cast<std::size_t>(nd) % bucketCount].push_back(static_cast<Cell>(nIdx));
                                ++remaining;
                            }
                        }
                    }
                    if (curD == moveBudget)
                        break;
                    ++curD;
                }
            };
            if (self.m_fast && bucketCount <= self.m_fast->floodDialBuckets.size() &&
                self.m_cellCount <= std::numeric_limits<std::uint32_t>::max())
            {
                auto & buckets = self.m_fast->floodDialBuckets;
                for (std::size_t b = 0; b < bucketCount; ++b)
                    buckets[b].clear();
                run(buckets);
            }
            else
            {
                std::vector<std::vector<std::size_t>> buckets(bucketCount);
                run(buckets);
            }
        }

        static int repairStepsAt(const UnifiedTeamEvaluator & self, int ki, TilePoint t)
        {
            if (!self.m_local.repairStepsOnTerrain)
                return 0;
            return std::max<int>(0, self.m_local.repairStepsOnTerrain(ki, t));
        }

        static void appendUnitEntry(
            const UnifiedTeamEvaluator & self,
            const ReplyPassEvaluation & eval,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            const F1RetaliationResult * f1Res,
            std::span<const std::uint8_t> f1UsedMask,
            std::span<const TilePoint> f1MovedPos,
            std::span<const std::uint8_t> enemyDetMask,
            bool applyStockCommitments,
            std::size_t ki,
            bool ownSide,
            std::vector<FwdUnitEntry> & ours,
            std::vector<FwdUnitEntry> & opps)
        {
            const auto & p = self.m_local.units[ki];
            if (state.aliveAfterReply[ki] == 0)
                return;
            if (!p.enemy && state.isLoadBundled[ki] != 0)
                return;
            double hp = state.hpAfterReply[ki];
            TilePoint pos = state.posAfterReply[ki];
            if (!p.enemy && f1Res != nullptr && f1UsedMask[ki] != 0)
            {
                if (f1MovedPos[ki] != INVALID_TILE)
                    pos = f1MovedPos[ki];
                if (const auto outcome = f1Res->friendlyAfterF1.find(static_cast<int>(ki)); outcome != f1Res->friendlyAfterF1.end())
                    hp = outcome->second;
            }
            if (p.enemy && f1Res != nullptr && enemyDetMask[ki] == 0)
            {
                if (const auto itF1 = f1Res->enemyAfterF1.find(static_cast<int>(ki)); itF1 != f1Res->enemyAfterF1.end())
                    hp = itF1->second;
            }
            if (hp <= 0.0 || pos == INVALID_TILE)
                return;
            const auto [minR, maxR] = self.unitAttackRange(static_cast<int>(ki));
            int readyTurn = 1;
            bool mustVacate = false;
            if (!p.enemy)
            {
                if (f1Res != nullptr && f1UsedMask[ki] != 0)
                    readyTurn = 2;
                const int slot = state.actorSlotForKi[ki];
                if (slot != NO_UNIT)
                {
                    const auto & actor = eval.actors[static_cast<std::size_t>(slot)];
                    const auto & member = self.m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                    const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                    if (member.stockRow != NO_STOCK_ROW && cand.capture.has_value() && cand.capture->turnsUntilOwned > 0)
                        readyTurn = std::max(readyTurn, 1 + cand.capture->turnsUntilOwned);
                }
                if (applyStockCommitments && self.m_static->friendlyFactoryIdxByCell.size() == self.m_cellCount &&
                    pos.x >= 0 && pos.x < self.m_local.width && pos.y >= 0 && pos.y < self.m_local.height)
                {
                    const std::size_t c = static_cast<std::size_t>(pos.y) * static_cast<std::size_t>(self.m_local.width) +
                        static_cast<std::size_t>(pos.x);
                    if (self.m_static->friendlyFactoryIdxByCell[c] >= 0)
                        mustVacate = true;
                }
                if (applyStockCommitments)
                {
                    for (const auto & comm : self.m_lastStockCommitments)
                    {
                        if (comm.firstTile == pos && comm.firstTurn <= 1)
                            mustVacate = true;
                    }
                }
            }
            else if (f1Res != nullptr && enemyDetMask[ki] != 0)
            {
                readyTurn = 1;
            }
            FwdUnitEntry e;
            e.ki = static_cast<int>(ki);
            e.pos = pos;
            e.initTile = p.tile;
            e.hp = hp;
            e.cost = p.replacementCost;
            e.grid = UnifiedTeamEvaluator::pawnTravelGrid(p);
            e.move = std::max(0, p.movement);
            e.minR = minR;
            e.maxR = maxR;
            e.readyTurn = readyTurn;
            e.hasWeapons = self.unitHasNativeWeapon(static_cast<int>(ki)) && e.cost > 0;
            e.canMoveAndFire = self.unitCanMoveAndFire(static_cast<int>(ki));
            e.canRangeCounter = self.unitCanCounterOnRangeAttacks(static_cast<int>(ki));
            e.ignoresCollision = p.ignoresCollision;
            e.mustVacateProp = mustVacate;
            e.capper = p.capper;
            e.firedInE0 = state.firedInE0[ki] != 0;
            e.usedInF1Ret = (!p.enemy && f1Res != nullptr && f1UsedMask[ki] != 0);
            if (ownSide)
                ours.push_back(e);
            else
                opps.push_back(e);
        }

        static int minBreachTurnsFor(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & att, const FwdUnitEntry & tgt,
            std::uint32_t wallGen, const std::vector<std::uint32_t> & wallGrid,
            const std::vector<int> & wallKiGrid, int & openSlotsOut)
        {
            openSlotsOut = static_cast<int>(ENTRY_DIRECTIONS.size());
            if (att.ignoresCollision || att.minR > 1 || att.move <= 0 || att.grid < 0)
                return 0;
            const auto & grid = self.m_local.grids[static_cast<std::size_t>(att.grid)];
            int freeSlots = 0;
            int minTurns = 0;
            bool anyReach = false;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector sv = entryStep(dir);
                const TilePoint sq{tgt.pos.x + sv.dx, tgt.pos.y + sv.dy};
                if (!grid.onGrid(sq.x, sq.y) || !UnifiedTeamEvaluator::tileEnterable(grid, sq))
                    continue;
                const std::size_t sIdx = static_cast<std::size_t>(sq.y) * static_cast<std::size_t>(self.m_local.width) +
                    static_cast<std::size_t>(sq.x);
                if (wallGrid[sIdx] != wallGen)
                {
                    ++freeSlots;
                    if (sq == att.pos || self.boundedCanReachGoalOnOcc(
                            att.ki, att.grid, att.pos, sq, att.move, wallGen, INVALID_TILE, wallGrid, wallKiGrid))
                    {
                        anyReach = true;
                    }
                }
            }
            openSlotsOut = std::max(1, freeSlots);
            if (!anyReach && freeSlots == 0)
                minTurns = 1;
            return minTurns;
        }

        static std::int32_t computeSafeEndAt(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> defenders,
            int horizon,
            const FwdUnitEntry & u,
            TilePoint firePos,
            std::vector<std::int32_t> & safeEndMemo)
        {
            const std::size_t fCell = (firePos.x >= 0 && firePos.x < self.m_local.width &&
                                       firePos.y >= 0 && firePos.y < self.m_local.height)
                ? static_cast<std::size_t>(firePos.y) * static_cast<std::size_t>(self.m_local.width) +
                      static_cast<std::size_t>(firePos.x)
                : self.m_cellCount;
            if (fCell < safeEndMemo.size() && safeEndMemo[fCell] >= 0)
                return safeEndMemo[fCell];
            std::vector<std::pair<std::int32_t, double>> threats;
            const TerrainDefenseRule uDef = self.m_local.defense ? self.m_local.defense(u.ki, firePos) : TerrainDefenseRule{};
            for (const auto & d : defenders)
            {
                if (!d.hasWeapons || d.hp <= 0.0)
                    continue;
                const double oBase = self.maxWeaponBaseDamage(d.ki, u.ki, d.minR);
                if (oBase <= 0.0)
                    continue;
                const double oHit = engineShotDamage(terrainReducedDamage(uDef, oBase, d.hp, ceilHpSteps(u.hp)));
                if (oHit <= 0.0)
                    continue;
                const int mt = self.unitAttackRingTurnSteppedTurns(d.ki, d.pos, firePos, d.move, d.minR, d.maxR);
                if (mt >= UNIFIED_UNREACHABLE_COST)
                    continue;
                std::int32_t cT = horizon;
                if (d.canMoveAndFire)
                    cT = std::max<std::int32_t>(1, mt);
                else if (mt == 0)
                    cT = 1;
                else if (d.move > 0)
                    cT = 1 + std::max<std::int32_t>(1, mt);
                if (cT < horizon)
                    threats.emplace_back(cT, oHit);
            }
            std::int32_t safeEnd = horizon;
            double simRem = u.hp;
            for (std::int32_t t = 1; t < horizon; ++t)
            {
                for (const auto & [cT, hitVal] : threats)
                {
                    if (cT <= t)
                        simRem = engineHpAfterReply(simRem, hitVal);
                }
                if (simRem <= NO_WALL_HP_REDUCTION_THRESHOLD)
                {
                    safeEnd = t;
                    break;
                }
            }
            if (fCell < safeEndMemo.size())
                safeEndMemo[fCell] = safeEnd;
            return safeEnd;
        }

        static bool canPullbackToCover(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> defenders,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            std::span<const std::uint8_t> coverClaimed,
            const FwdUnitEntry & att,
            const FwdUnitEntry & tgt,
            MilliFunds arcNetLoss,
            std::size_t & coverIdxOut)
        {
            coverIdxOut = defenders.size();
            if (tgt.grid < 0 || static_cast<std::size_t>(tgt.grid) >= self.m_local.grids.size() || tgt.move <= 0)
                return false;
            const auto & grid = self.m_local.grids[static_cast<std::size_t>(tgt.grid)];
            const int maxStep = std::max(1, self.gridMaxFiniteCost(tgt.grid));
            std::vector<TilePoint> escTiles;
            const std::vector<std::uint32_t> emptyOpp;
            collectDialReachableUnoccupied(
                self, grid,
                tgt.pos, tgt.move, tgt.ignoresCollision,
                0, emptyOpp, defOccGen, defOccGrid, maxStep, escTiles);
            if (escTiles.empty())
                return false;
            for (std::size_t ci = 0; ci < defenders.size(); ++ci)
            {
                if (coverClaimed[ci] != 0)
                    continue;
                const auto & c = defenders[ci];
                if (c.ki == tgt.ki || !c.hasWeapons || c.hp <= 0.0 || c.usedInF1Ret || c.readyTurn > 1)
                    continue;
                const double cBase = self.maxWeaponBaseDamage(c.ki, att.ki, c.minR);
                if (cBase <= 0.0)
                    continue;
                const int cMove = c.canMoveAndFire ? c.move : 0;
                const TerrainDefenseRule attDef = self.m_local.defense
                    ? self.m_local.defense(att.ki, att.pos) : TerrainDefenseRule{};
                const double rawRet = terrainReducedDamage(attDef, cBase, c.hp, ceilHpSteps(att.hp));
                const double retHit = engineShotDamage(rawRet);
                const MilliFunds attRetLoss = combatCapitalLoss(att.cost, att.hp, engineHpAfterReply(att.hp, retHit));
                if (attRetLoss < arcNetLoss && engineHpAfterReply(att.hp, retHit) > 0.0)
                    continue;
                for (const TilePoint q : escTiles)
                {
                    const TerrainDefenseRule qDef = self.m_local.defense
                        ? self.m_local.defense(tgt.ki, q) : TerrainDefenseRule{};
                    const double qBase = self.maxWeaponBaseDamage(att.ki, tgt.ki, att.minR);
                    const double qHit = qBase > 0.0
                        ? engineShotDamage(terrainReducedDamage(qDef, qBase, att.hp, ceilHpSteps(tgt.hp))) : 0.0;
                    const double qAfter = engineHpAfterReply(tgt.hp, qHit);
                    if (qHit <= 0.0 || qAfter <= 0.0)
                        continue;
                    bool sqCovered = true;
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const StepVector sv = entryStep(dir);
                        const TilePoint fireSq{q.x + sv.dx, q.y + sv.dy};
                        if (att.maxR == 1 && !grid.onGrid(fireSq.x, fireSq.y))
                            continue;
                        const TilePoint checkSq = (att.maxR > 1) ? q : fireSq;
                        const int md = manhattanDistance(c.pos, checkSq);
                        const bool reaches = (cMove == 0)
                            ? (md >= c.minR && md <= c.maxR)
                            : (self.unitAttackRingTurnSteppedTurns(c.ki, c.pos, checkSq, cMove, c.minR, c.maxR) <= 1);
                        if (!reaches)
                        {
                            sqCovered = false;
                            break;
                        }
                        if (att.maxR > 1)
                            break;
                    }
                    if (sqCovered)
                    {
                        coverIdxOut = ci;
                        return true;
                    }
                }
            }
            return false;
        }

        static void markStealthF0Visibility(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> attackers,
            std::vector<FwdUnitEntry> & defenders)
        {
            for (auto & d : defenders)
            {
                if (d.ki < 0 || static_cast<std::size_t>(d.ki) >= self.m_local.units.size())
                    continue;
                if (!self.m_local.units[static_cast<std::size_t>(d.ki)].isStealthed)
                    continue;
                d.revealedAtF0End = std::ranges::any_of(attackers, [&](const FwdUnitEntry & a) {
                    return manhattanDistance(a.pos, d.pos) <= 1;
                });
            }
        }

        static bool canTargetEvadeFasterAttacker(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & s,
            const FwdUnitEntry & d,
            int ft,
            std::uint32_t oppOccGen,
            const std::vector<std::uint32_t> & oppOccGrid,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid)
        {
            if (ft <= 1 || d.move <= 0 || d.usedInF1Ret || s.move >= d.move || d.grid < 0 ||
                static_cast<std::size_t>(d.grid) >= self.m_local.grids.size())
                return false;
            if (s.maxR <= 1 && !s.capper && !d.fleeingE0)
                return false;
            const auto & dGrid = self.m_local.grids[static_cast<std::size_t>(d.grid)];
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector sv = entryStep(dir);
                const TilePoint n{d.pos.x + sv.dx, d.pos.y + sv.dy};
                if (!dGrid.onGrid(n.x, n.y) || !UnifiedTeamEvaluator::tileEnterable(dGrid, n))
                    continue;
                const std::size_t idx = static_cast<std::size_t>(n.y) * static_cast<std::size_t>(self.m_local.width) +
                    static_cast<std::size_t>(n.x);
                if (!d.ignoresCollision && ((oppOccGen != 0 && oppOccGrid[idx] == oppOccGen) ||
                    (defOccGen != 0 && defOccGrid[idx] == defOccGen)))
                    continue;
                return true;
            }
            return false;
        }

        static bool indirectCoversFromTileT1(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & s,
            const FwdUnitEntry & d)
        {
            if (s.maxR <= 1 || s.readyTurn != 1 || s.mustVacateProp || d.initTile == INVALID_TILE)
                return false;
            if (!s.canMoveAndFire)
            {
                const int md = manhattanDistance(s.pos, d.initTile);
                return md >= s.minR && md <= s.maxR;
            }
            if (s.move <= 0)
            {
                const int md = manhattanDistance(s.pos, d.initTile);
                return md >= s.minR && md <= s.maxR;
            }
            return self.unitAttackRingTurnSteppedTurns(s.ki, s.pos, d.initTile, s.move, s.minR, s.maxR) <= 1;
        }

        static MilliFunds computeUncoveredWingmanPenalty(
            const UnifiedTeamEvaluator & self,
            int horizon,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::size_t si,
            std::size_t di,
            int mc,
            double sAfterSame,
            MilliFunds arcNet,
            std::int32_t & effFt,
            std::vector<std::uint8_t> & allyMatchedWingman)
        {
            if (defenders.size() < 2 || sAfterSame <= 0.0 || arcNet <= 0)
                return 0;
            const auto & s = shooters[si];
            const auto & d = defenders[di];
            if (!s.canMoveAndFire && mc > 0)
                return 0;
            const TilePoint targetPos = (s.minR > 1 || mc == 0) ? s.pos : d.pos;
            const TerrainDefenseRule sWingmanDef = ((s.minR > 1 || mc == 0) && self.m_local.defense)
                ? self.m_local.defense(s.ki, s.pos) : TerrainDefenseRule{};
            std::vector<std::pair<MilliFunds, std::size_t>> wingmanThreats;
            for (std::size_t wi = 0; wi < defenders.size(); ++wi)
            {
                if (wi == di)
                    continue;
                const auto & w = defenders[wi];
                if (!w.hasWeapons || w.hp <= 0.0 || w.usedInF1Ret)
                    continue;
                const double wBase = self.maxWeaponBaseDamage(w.ki, s.ki, w.minR);
                if (wBase <= 0.0)
                    continue;
                const int wMove = w.canMoveAndFire ? w.move : 0;
                const int wTurns = self.unitAttackRingTurnSteppedTurns(w.ki, w.pos, targetPos, wMove, w.minR, w.maxR);
                if (wTurns > 1)
                    continue;
                const double rawW = terrainReducedDamage(sWingmanDef, wBase, w.hp, ceilHpSteps(sAfterSame));
                const double wHit = engineShotDamage(rawW);
                if (wHit <= 0.0)
                    continue;
                const double sAfterW = engineHpAfterReply(sAfterSame, wHit);
                const MilliFunds sLossW = combatCapitalLoss(s.cost, sAfterSame, sAfterW);
                MilliFunds wCtrLoss = 0;
                if (sAfterW > 0.0 && self.unitCanCounterAtDistance(s.ki, w.minR))
                {
                    const double sCtrW = self.maxWeaponBaseDamage(s.ki, w.ki, w.minR);
                    if (sCtrW > 0.0)
                    {
                        const double rawWC = sameActionCounterDamage(
                            TerrainDefenseRule{}, sCtrW, sAfterSame, rawW, ceilHpSteps(w.hp));
                        wCtrLoss = combatCapitalLoss(
                            w.cost, w.hp, engineHpAfterReply(w.hp, engineShotDamage(rawWC)));
                    }
                }
                const MilliFunds wNet = sLossW - wCtrLoss;
                if (wNet > 0)
                    wingmanThreats.emplace_back(wNet, wi);
            }
            if (wingmanThreats.empty())
                return 0;
            std::stable_sort(wingmanThreats.begin(), wingmanThreats.end(), [](const auto & a, const auto & b) {
                return a.first != b.first ? a.first > b.first : a.second < b.second;
            });
            std::fill(allyMatchedWingman.begin(), allyMatchedWingman.end(), 0);
            MilliFunds uncoveredNet = 0;
            for (const auto & [wNet, wi] : wingmanThreats)
            {
                const auto & w = defenders[wi];
                std::size_t bestAi = shooters.size();
                int bestAFt = horizon;
                double bestAHit = 0.0;
                for (std::size_t ai = 0; ai < shooters.size(); ++ai)
                {
                    if (ai == si || allyMatchedWingman[ai] != 0)
                        continue;
                    const auto & ally = shooters[ai];
                    if (!ally.hasWeapons || ally.usedInF1Ret || ally.readyTurn >= horizon)
                        continue;
                    const double aBase = self.maxWeaponBaseDamage(ally.ki, w.ki, ally.minR);
                    if (aBase <= 0.0)
                        continue;
                    const int aMc = self.attackRingPathCost(ally.ki, ally.pos, w.pos, ally.minR, ally.maxR);
                    int aFt = horizon;
                    if (ally.canMoveAndFire)
                    {
                        if (aMc == 0)
                            aFt = ally.readyTurn;
                        else if (ally.move > 0)
                        {
                            const int mt = aMc <= ally.move ? 1
                                : self.unitAttackRingTurnSteppedTurns(ally.ki, ally.pos, w.pos, ally.move, ally.minR, ally.maxR);
                            if (mt < UNIFIED_UNREACHABLE_COST)
                                aFt = std::max(ally.readyTurn, ally.readyTurn - 1 + mt);
                        }
                    }
                    else if (aMc == 0 && !ally.mustVacateProp)
                    {
                        aFt = ally.readyTurn;
                    }
                    if (aFt >= horizon)
                        continue;
                    const double aRaw = terrainReducedDamage(TerrainDefenseRule{}, aBase, ally.hp, ceilHpSteps(w.hp));
                    const double aHit = engineShotDamage(aRaw);
                    if (aHit <= 0.0)
                        continue;
                    const double wAfterA = engineHpAfterReply(w.hp, aHit);
                    const MilliFunds wLossA = combatCapitalLoss(w.cost, w.hp, wAfterA);
                    MilliFunds aCtr = 0;
                    const int aDist = aMc == 0 ? std::clamp(manhattanDistance(ally.pos, w.pos), ally.minR, ally.maxR) : ally.maxR;
                    if (wAfterA > 0.0 && self.unitCanCounterAtDistance(w.ki, aDist))
                    {
                        const double wRetA = self.maxWeaponBaseDamage(w.ki, ally.ki, aDist);
                        if (wRetA > 0.0)
                        {
                            const double rawAC = sameActionCounterDamage(
                                TerrainDefenseRule{}, wRetA, w.hp, aRaw, ceilHpSteps(ally.hp));
                            aCtr = combatCapitalLoss(ally.cost, ally.hp, engineHpAfterReply(ally.hp, engineShotDamage(rawAC)));
                        }
                    }
                    if (wLossA > aCtr && (aFt < bestAFt || (aFt == bestAFt && aHit > bestAHit)))
                    {
                        bestAi = ai;
                        bestAFt = aFt;
                        bestAHit = aHit;
                    }
                }
                if (bestAi < shooters.size())
                {
                    allyMatchedWingman[bestAi] = 1;
                    effFt = std::max(effFt, bestAFt);
                    const double wRemHp = engineHpAfterReply(w.hp, bestAHit);
                    if (wRemHp > 0.0)
                    {
                        const double wBase = self.maxWeaponBaseDamage(w.ki, s.ki, w.minR);
                        const double rawWR = terrainReducedDamage(sWingmanDef, wBase, wRemHp, ceilHpSteps(sAfterSame));
                        const double wHitR = engineShotDamage(rawWR);
                        const double sAfterWR = engineHpAfterReply(sAfterSame, wHitR);
                        const MilliFunds sLossWR = combatCapitalLoss(s.cost, sAfterSame, sAfterWR);
                        MilliFunds wCtrR = 0;
                        if (sAfterWR > 0.0 && self.unitCanCounterAtDistance(s.ki, w.minR))
                        {
                            const double sCtrW = self.maxWeaponBaseDamage(s.ki, w.ki, w.minR);
                            if (sCtrW > 0.0)
                            {
                                const double rawWCR = sameActionCounterDamage(
                                    TerrainDefenseRule{}, sCtrW, sAfterSame, rawWR, ceilHpSteps(wRemHp));
                                wCtrR = combatCapitalLoss(w.cost, wRemHp, engineHpAfterReply(wRemHp, engineShotDamage(rawWCR)));
                            }
                        }
                        const MilliFunds remWNet = std::max<MilliFunds>(0, sLossWR - wCtrR);
                        if (remWNet > 0)
                        {
                            checkedAdd(uncoveredNet, remWNet);
                            if (uncoveredNet >= arcNet)
                                return arcNet;
                        }
                    }
                }
                else
                {
                    checkedAdd(uncoveredNet, wNet);
                    if (uncoveredNet >= arcNet)
                        return arcNet;
                }
            }
            return std::min(arcNet, uncoveredNet);
        }

        static MilliFunds solveSideFlow(
            std::size_t leftCount, std::size_t rightCount, std::vector<TeamValueDetail::BipartiteFlowArc> arcs,
            TeamValueDetail::BipartiteFlowScratch & scratch, UnifiedTeamEvaluator::FastCache::ForwardFlowMemo * memo)
        {
            if (memo != nullptr && memo->total.has_value() && scratch.leftProfit.size() == leftCount &&
                scratch.rightProfit.size() == rightCount && memo->arcs == arcs)
            {
                return *memo->total;
            }
            if (memo != nullptr)
                memo->total.reset();
            const MilliFunds total = TeamValueDetail::solveMaxWeightBipartiteFlowWithScratch(
                leftCount, rightCount, arcs, scratch);
            if (memo != nullptr)
            {
                memo->arcs = std::move(arcs);
                memo->total = total;
            }
            return total;
        }

        static MilliFunds buildSideFlow(
            const UnifiedTeamEvaluator & self,
            UnifiedTeamEvaluator::FastCache::ForwardFlowMemo * memo, int horizon,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::span<const std::int32_t> attMinStrikeTurn,
            std::span<const double> attPostStrikeHp,
            std::span<const std::int64_t> attRemFlowShare,
            std::uint32_t defOccGen, const std::vector<std::uint32_t> & defOccGrid,
            const std::vector<int> & defKiGrid,
            std::vector<MilliFunds> & rightProfitOut,
            std::vector<std::int64_t> & rightUsedOut,
            std::vector<MilliFunds> & leftProfitOut,
            std::vector<std::int32_t> & bestTurnOut,
            std::vector<std::int32_t> & primaryTurnOut,
            std::vector<int> & primaryTargetOut,
            std::vector<double> & t1StrikeDmgOut,
            std::vector<std::int32_t> & defCausalStrikeTurnOut,
            std::vector<double> & defPostStrikeHpOut)
        {
            const std::size_t sCount = shooters.size();
            const std::size_t dCount = defenders.size();
            bestTurnOut.assign(dCount, horizon);
            primaryTurnOut.assign(sCount, horizon);
            primaryTargetOut.assign(sCount, NO_UNIT);
            t1StrikeDmgOut.assign(dCount, 0.0);
            defCausalStrikeTurnOut.assign(dCount, horizon);
            defPostStrikeHpOut.resize(dCount);
            for (std::size_t di = 0; di < dCount; ++di)
                defPostStrikeHpOut[di] = defenders[di].hp;
            if (sCount == 0 || dCount == 0)
            {
                rightProfitOut.assign(dCount, 0);
                rightUsedOut.assign(dCount, 0);
                leftProfitOut.assign(sCount, 0);
                return 0;
            }
            std::vector<ForwardArcCandidate> candidates;
            std::vector<ForwardArcCandidate> indirectArcs;
            candidates.reserve(sCount * dCount);
            std::vector<int> openMeleeSlotsByDef(dCount, static_cast<int>(ENTRY_DIRECTIONS.size()));

            std::vector<std::uint8_t> defVisible(dCount, 1);
            for (std::size_t di = 0; di < dCount; ++di)
            {
                const int dKi = defenders[di].ki;
                if (dKi >= 0 && static_cast<std::size_t>(dKi) < self.m_local.units.size() &&
                    self.m_local.units[static_cast<std::size_t>(dKi)].isStealthed)
                {
                    defVisible[di] = defenders[di].revealedAtF0End ? 1 : 0;
                }
            }
            std::vector<std::uint8_t> pullbackCoverClaimed(dCount, 0);
            std::vector<std::uint8_t> allyMatchedWingman(sCount, 0);

            for (std::size_t si = 0; si < sCount; ++si)
            {
                const auto & s = shooters[si];
                if (!s.hasWeapons || s.readyTurn >= horizon)
                    continue;
                for (std::size_t di = 0; di < dCount; ++di)
                {
                    if (defVisible[di] == 0)
                        continue;
                    const auto & d = defenders[di];
                    const double dBaseHp = d.hp;
                    if (dBaseHp <= 0.0 || d.cost <= 0)
                        continue;
                    const double baseDmg = self.maxWeaponBaseDamage(s.ki, d.ki, s.minR);
                    if (baseDmg <= 0.0)
                        continue;
                    const int mc = self.attackRingPathCost(s.ki, s.pos, d.pos, s.minR, s.maxR);
                    std::int32_t ft = horizon;
                    if (mc < UNIFIED_UNREACHABLE_COST)
                    {
                        if (s.canMoveAndFire)
                        {
                            if (mc == 0)
                                ft = s.readyTurn;
                            else if (s.move > 0)
                            {
                                const int mt = mc <= s.move ? 1
                                    : self.unitAttackRingTurnSteppedTurns(s.ki, s.pos, d.pos, s.move, s.minR, s.maxR);
                                if (mt < UNIFIED_UNREACHABLE_COST)
                                    ft = std::max(s.readyTurn, s.readyTurn - 1 + mt);
                            }
                        }
                        else if (mc == 0 && !s.mustVacateProp)
                        {
                            ft = s.readyTurn;
                        }
                        else if (s.move > 0)
                        {
                            const int mt = mc <= s.move ? 1
                                : self.unitAttackRingTurnSteppedTurns(s.ki, s.pos, d.pos, s.move, s.minR, s.maxR);
                            if (mt < UNIFIED_UNREACHABLE_COST)
                                ft = s.readyTurn + std::max(1, mt);
                        }
                    }
                    bool usedFromTileT1 = false;
                    if (ft >= horizon || canTargetEvadeFasterAttacker(self, s, d, ft, 0, defOccGrid, defOccGen, defOccGrid))
                    {
                        if (d.fleeingE0 && indirectCoversFromTileT1(self, s, d) &&
                            std::max<std::int32_t>(2, s.readyTurn + 1) < horizon)
                        {
                            ft = std::max<std::int32_t>(2, s.readyTurn + 1);
                            usedFromTileT1 = true;
                        }
                        else
                        {
                            continue;
                        }
                    }
                    int meleeSlots = static_cast<int>(ENTRY_DIRECTIONS.size());
                    if (!usedFromTileT1 && !s.ignoresCollision && s.minR == 1 && mc > 0)
                    {
                        const int bt = minBreachTurnsFor(self, s, d, defOccGen, defOccGrid, defKiGrid, meleeSlots);
                        openMeleeSlotsByDef[di] = std::min(openMeleeSlotsByDef[di], meleeSlots);
                        ft += bt;
                        if (ft == 1 && s.canMoveAndFire &&
                            !self.canMoverReachAttackOccupied(s.ki, s.pos, d.pos, s.move, s.minR, s.maxR,
                                                              defOccGen, INVALID_TILE, defOccGrid, defKiGrid))
                        {
                            ft = std::max<std::int32_t>(ft, 2);
                        }
                        if (ft >= horizon)
                            continue;
                    }
                    // Apply causal pre-strike damage only if opponent struck strictly by turn ft (no Turn-2+ E1 leaks).
                    double sEffHp = s.hp;
                    std::int64_t remFlowMax = TeamValueDetail::BIPARTITE_FLOW_SCALE;
                    if (!attMinStrikeTurn.empty() && ft >= attMinStrikeTurn[si])
                    {
                        sEffHp = attPostStrikeHp[si];
                        remFlowMax = attRemFlowShare[si];
                    }
                    if (sEffHp <= 0.0 || remFlowMax <= 0)
                        continue;
                    const TilePoint dEffTile = usedFromTileT1 ? d.initTile : d.pos;
                    const TerrainDefenseRule dDef = self.m_local.defense ? self.m_local.defense(d.ki, dEffTile) : TerrainDefenseRule{};
                    const int dRep = usedFromTileT1 ? 0 : repairStepsAt(self, d.ki, d.pos);
                    const double dDefHp = (dRep > 0 && dBaseHp < UNIFIED_HP_STEPS_DOUBLE)
                        ? std::min(UNIFIED_HP_STEPS_DOUBLE, dBaseHp + static_cast<double>(dRep) * static_cast<double>(ft))
                        : dBaseHp;
                    const bool sStationary = usedFromTileT1 || (mc == 0 && !s.mustVacateProp);
                    const double rawHit = terrainReducedDamage(dDef, baseDmg, sEffHp, ceilHpSteps(dDefHp));
                    const double hit = engineShotDamage(rawHit);
                    if (hit <= 0.0)
                        continue;
                    const double dAfter = engineHpAfterReply(dDefHp, hit);
                    const MilliFunds dLoss = combatCapitalLoss(d.cost, dDefHp, dAfter);
                    if (dLoss <= 0)
                        continue;
                    const int fireDist = sStationary ? std::clamp(manhattanDistance(s.pos, dEffTile), s.minR, s.maxR) : s.maxR;
                    MilliFunds sCtr = 0;
                    double sAfterSame = sEffHp;
                    if (d.hasWeapons && dAfter > 0.0 && self.unitCanCounterAtDistance(d.ki, fireDist))
                    {
                        const double retB = self.maxWeaponBaseDamage(d.ki, s.ki, fireDist);
                        if (retB > 0.0)
                        {
                            TerrainDefenseRule sDef{};
                            if (fireDist == 1 && s.canMoveAndFire && !usedFromTileT1)
                                sDef = self.bestMeleeFiringDefense(s.ki, s.pos, d.pos, s.move, std::max(1, s.move));
                            if (sStationary && self.m_local.defense)
                            {
                                const TerrainDefenseRule pDef = self.m_local.defense(s.ki, s.pos);
                                if (pDef.stars > sDef.stars)
                                    sDef = pDef;
                            }
                            const double rawC = sameActionCounterDamage(sDef, retB, dDefHp, rawHit, ceilHpSteps(sEffHp));
                            sAfterSame = engineHpAfterReply(sEffHp, engineShotDamage(rawC));
                            sCtr = combatCapitalLoss(s.cost, sEffHp, sAfterSame);
                        }
                    }
                    MilliFunds net = dLoss - sCtr;
                    if (net <= 0)
                        continue;
                    if (!usedFromTileT1 && (s.canMoveAndFire || ft > 1))
                    {
                        net -= computeUncoveredWingmanPenalty(
                            self, horizon, shooters, defenders, si, di, mc, sAfterSame, net, ft, allyMatchedWingman);
                        if (net <= 0 || ft >= horizon)
                            continue;
                    }
                    if (!attMinStrikeTurn.empty() && ft >= 2 && d.move >= s.move)
                    {
                        std::size_t covIdx = dCount;
                        if (canPullbackToCover(
                                self, defenders, defOccGen, defOccGrid, pullbackCoverClaimed, s, d, net, covIdx))
                        {
                            if (covIdx < dCount)
                                pullbackCoverClaimed[covIdx] = 1;
                            continue;
                        }
                    }
                    const MilliFunds dLiveCap = combatCapitalLoss(d.cost, dBaseHp, 0.0);
                    if (dLiveCap <= 0)
                        continue;
                    const double share = std::min(1.0, static_cast<double>(net) / static_cast<double>(dLiveCap));
                    const std::int64_t cap = std::clamp<std::int64_t>(
                        std::llround(share * static_cast<double>(remFlowMax)),
                        1, remFlowMax);
                    bestTurnOut[di] = std::min(bestTurnOut[di], ft);
                    ForwardArcCandidate arc{si, di, ft, horizon, cap, dLiveCap, net, s.minR == 1, meleeSlots, hit};
                    candidates.push_back(arc);
                    if (s.minR > 1)
                        indirectArcs.push_back(arc);
                    if (ft == 1)
                        t1StrikeDmgOut[di] = std::max(t1StrikeDmgOut[di], hit);
                }
            }
            if (candidates.empty())
            {
                rightProfitOut.assign(dCount, 0);
                rightUsedOut.assign(dCount, 0);
                leftProfitOut.assign(sCount, 0);
                return 0;
            }

            std::stable_sort(candidates.begin(), candidates.end(), [](const ForwardArcCandidate & a, const ForwardArcCandidate & b) {
                if (a.netGain != b.netGain)
                    return a.netGain > b.netGain;
                return std::tuple{a.firstTurn, a.shooterIdx, a.targetIdx} <
                    std::tuple{b.firstTurn, b.shooterIdx, b.targetIdx};
            });
            std::vector<int> meleeSlotsUsed(dCount, 0);
            std::vector<TeamValueDetail::BipartiteFlowArc> flowArcs;
            flowArcs.reserve(candidates.size() * 2);
            for (const auto & c : candidates)
            {
                if (c.consumesMeleeSlot)
                {
                    if (meleeSlotsUsed[c.targetIdx] >= c.maxMeleeSlots)
                        continue;
                    ++meleeSlotsUsed[c.targetIdx];
                }
                const MilliFunds profit = (c.targetCap * (horizon - c.firstTurn)) / horizon;
                if (profit > 0)
                    flowArcs.push_back({c.shooterIdx, c.targetIdx, c.cap, profit});
            }

            std::size_t totalLeft = sCount;
            std::vector<std::size_t> extraOwner;
            if (!indirectArcs.empty())
            {
                std::vector<std::int32_t> indMinTurn(sCount, horizon);
                for (const auto & ia : indirectArcs)
                    indMinTurn[ia.shooterIdx] = std::min(indMinTurn[ia.shooterIdx], ia.firstTurn);
                std::vector<std::int32_t> safeEndMemo(self.m_cellCount, -1);
                for (std::size_t si = 0; si < sCount; ++si)
                {
                    const std::int32_t firstT = indMinTurn[si];
                    if (firstT >= horizon - 1)
                        continue;
                    const auto & s = shooters[si];
                    const int maxShots = unitMaxAmmoSteps(self.m_local.units[static_cast<std::size_t>(s.ki)]);
                    if (maxShots <= 1)
                        continue;
                    std::fill(safeEndMemo.begin(), safeEndMemo.end(), -1);
                    const std::int32_t safeEnd = computeSafeEndAt(self, defenders, horizon, s, s.pos, safeEndMemo);
                    const int extraCap = std::min<int>(maxShots - 1, safeEnd - firstT - 1);
                    for (int step = 1; step <= extraCap; ++step)
                    {
                        const std::int32_t t = firstT + step;
                        const std::size_t vLeft = totalLeft++;
                        extraOwner.push_back(si);
                        for (const auto & ia : indirectArcs)
                        {
                            if (ia.shooterIdx != si || ia.firstTurn > t || t >= safeEnd)
                                continue;
                            const MilliFunds profT = (ia.targetCap * (horizon - t)) / horizon;
                            if (profT > 0)
                                flowArcs.push_back({vLeft, ia.targetIdx, ia.cap, profT});
                        }
                    }
                }
            }

            TeamValueDetail::BipartiteFlowScratch localScratch;
            auto & scratch = memo != nullptr ? memo->scratch : localScratch;
            const MilliFunds flowTotal = solveSideFlow(totalLeft, dCount, std::move(flowArcs), scratch, memo);
            rightProfitOut = scratch.rightProfit;
            rightUsedOut = scratch.rightUsedFlow;
            leftProfitOut.assign(scratch.leftProfit.begin(), scratch.leftProfit.begin() + static_cast<std::ptrdiff_t>(sCount));
            for (std::size_t k = 0; k < extraOwner.size(); ++k)
            {
                const std::size_t ownerSi = extraOwner[k];
                if (ownerSi < sCount && sCount + k < scratch.leftProfit.size())
                    checkedAdd(leftProfitOut[ownerSi], scratch.leftProfit[sCount + k]);
            }
            std::vector<double> chosenShotHit(sCount, 0.0);
            for (std::size_t si = 0; si < sCount; ++si)
            {
                if (si < scratch.leftPrimaryRight.size() && scratch.leftPrimaryRight[si] >= 0)
                {
                    const std::size_t di = static_cast<std::size_t>(scratch.leftPrimaryRight[si]);
                    primaryTargetOut[si] = static_cast<int>(di);
                    for (const auto & c : candidates)
                    {
                        if (c.shooterIdx == si && c.targetIdx == di)
                        {
                            primaryTurnOut[si] = c.firstTurn;
                            chosenShotHit[si] = c.shotHit;
                            if (c.firstTurn < defCausalStrikeTurnOut[di])
                                defCausalStrikeTurnOut[di] = c.firstTurn;
                            break;
                        }
                    }
                }
            }
            for (std::size_t si = 0; si < sCount; ++si)
            {
                const int diSigned = primaryTargetOut[si];
                if (diSigned < 0 || chosenShotHit[si] <= 0.0)
                    continue;
                const std::size_t di = static_cast<std::size_t>(diSigned);
                if (primaryTurnOut[si] <= defCausalStrikeTurnOut[di])
                    defPostStrikeHpOut[di] = std::max(0.0, engineHpAfterReply(defPostStrikeHpOut[di], chosenShotHit[si]));
            }
            return flowTotal;
        }

        using E0EscapeKey = std::tuple<int, int, MilliFunds, int, int>;

        static MilliFunds e0FleeProfitableNetAt(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & u,
            const FwdUnitEntry & target,
            TilePoint q,
            int mc,
            const TerrainDefenseRule & qDef)
        {
            const double bDmg = self.maxWeaponBaseDamage(u.ki, target.ki, u.minR);
            if (bDmg <= 0.0)
                return 0;
            const bool stationaryU = (mc == 0 && !u.mustVacateProp);
            const int uRepSteps = stationaryU ? repairStepsAt(self, u.ki, u.pos) : 0;
            double uFireHp = u.hp;
            if (uRepSteps > 0 && u.hp < UNIFIED_HP_STEPS_DOUBLE)
                uFireHp = std::min(UNIFIED_HP_STEPS_DOUBLE, u.hp + static_cast<double>(uRepSteps));
            const double rawH = terrainReducedDamage(qDef, bDmg, uFireHp, ceilHpSteps(target.hp));
            const double h = engineShotDamage(rawH);
            if (h <= 0.0)
                return 0;
            const double eAfter = engineHpAfterReply(target.hp, h);
            const MilliFunds eLoss = combatCapitalLoss(target.cost, target.hp, eAfter);
            if (eLoss <= 0)
                return 0;
            const int fireDist = stationaryU
                ? std::clamp(manhattanDistance(u.pos, q), u.minR, u.maxR)
                : u.maxR;
            MilliFunds uCtr = 0;
            if (eAfter > 0.0 && self.unitCanCounterAtDistance(target.ki, fireDist))
            {
                const double retD = self.maxWeaponBaseDamage(target.ki, u.ki, fireDist);
                if (retD > 0.0)
                {
                    TerrainDefenseRule fDef{};
                    if (fireDist == 1 && u.canMoveAndFire)
                        fDef = self.bestMeleeFiringDefense(u.ki, u.pos, q, u.move, std::max(1, u.move));
                    if (stationaryU && self.m_local.defense)
                    {
                        const TerrainDefenseRule uPosDef = self.m_local.defense(u.ki, u.pos);
                        if (uPosDef.stars > fDef.stars)
                            fDef = uPosDef;
                    }
                    const double rawC = sameActionCounterDamage(fDef, retD, target.hp, rawH, ceilHpSteps(uFireHp));
                    uCtr = combatCapitalLoss(u.cost, uFireHp, engineHpAfterReply(uFireHp, engineShotDamage(rawC)));
                }
            }
            return std::max<MilliFunds>(0, eLoss - uCtr);
        }

        static E0EscapeKey e0FleeScoreTile(
            const UnifiedTeamEvaluator & self,
            int horizon,
            const FwdUnitEntry & le,
            const std::vector<const FwdUnitEntry *> & damagingOurs,
            TilePoint q,
            const E0EscapeKey & floorKey,
            bool & pruned)
        {
            pruned = false;
            const TerrainDefenseRule qDef = self.m_local.defense ? self.m_local.defense(le.ki, q) : TerrainDefenseRule{};
            int minTurn = horizon;
            int minCost = UNIFIED_UNREACHABLE_COST;
            MilliFunds maxF1Net = 0;
            for (const FwdUnitEntry * up : damagingOurs)
            {
                const auto & u = *up;
                const int mc = self.attackRingPathCost(u.ki, u.pos, q, u.minR, u.maxR);
                if (mc >= UNIFIED_UNREACHABLE_COST)
                    continue;
                int ft = horizon;
                if (u.canMoveAndFire)
                {
                    if (mc == 0)
                        ft = u.readyTurn;
                    else if (u.move > 0)
                    {
                        const int mt = mc <= u.move ? 1
                            : self.unitAttackRingTurnSteppedTurns(u.ki, u.pos, q, u.move, u.minR, u.maxR);
                        if (mt < UNIFIED_UNREACHABLE_COST)
                            ft = std::max(u.readyTurn, u.readyTurn - 1 + mt);
                    }
                }
                else if (u.readyTurn == 1 && !u.mustVacateProp && mc == 0 &&
                         manhattanDistance(u.pos, q) >= u.minR && manhattanDistance(u.pos, q) <= u.maxR)
                {
                    ft = 1;
                }
                else if (u.move > 0)
                {
                    const int mt = mc <= u.move ? 1
                        : self.unitAttackRingTurnSteppedTurns(u.ki, u.pos, q, u.move, u.minR, u.maxR);
                    if (mt < UNIFIED_UNREACHABLE_COST)
                        ft = u.readyTurn + std::max(1, mt);
                }
                if (ft >= horizon)
                    continue;
                if (ft == 1)
                {
                    const MilliFunds f1Net = e0FleeProfitableNetAt(self, u, le, q, mc, qDef);
                    if (f1Net <= 0)
                        continue;
                    maxF1Net = std::max(maxF1Net, f1Net);
                }
                minCost = std::min(minCost, mc);
                minTurn = std::min(minTurn, ft);
                const int safeFlag = maxF1Net == 0 ? 1 : 0;
                const int effTurn = safeFlag != 0 ? minTurn : 1;
                if (std::tuple{safeFlag, effTurn, -maxF1Net} <
                    std::tuple{std::get<0>(floorKey), std::get<1>(floorKey), std::get<2>(floorKey)})
                {
                    pruned = true;
                    return {safeFlag, effTurn, -maxF1Net, minCost, 0};
                }
            }
            const int safeFlag = maxF1Net == 0 ? 1 : 0;
            const int effTurn = safeFlag != 0 ? minTurn : 1;
            return {safeFlag, effTurn, -maxF1Net, minCost, qDef.stars};
        }

        static void applyEnemyE0Flee(
            const UnifiedTeamEvaluator & self,
            int horizon,
            std::span<const FwdUnitEntry> ours,
            std::vector<FwdUnitEntry> & opps,
            std::uint32_t occOurGen, const std::vector<std::uint32_t> & occOurGenGrid,
            std::uint32_t occOppGen, std::vector<std::uint32_t> & occOppGenGrid,
            std::vector<int> & occOppKiGrid)
        {
            std::vector<TilePoint> escapeTiles;
            std::vector<const FwdUnitEntry *> damagingOurs;
            for (auto & le : opps)
            {
                if (le.firedInE0 || le.usedInF1Ret || le.move <= 0 || le.grid < 0)
                    continue;
                if (static_cast<std::size_t>(le.grid) >= self.m_local.grids.size())
                    continue;
                if (le.ki >= 0 && static_cast<std::size_t>(le.ki) < self.m_knowledge.units().size() &&
                    self.m_knowledge.units()[static_cast<std::size_t>(le.ki)].capturePoints > 0)
                    continue;
                const TerrainDefenseRule initEDef = self.m_local.defense ? self.m_local.defense(le.ki, le.pos) : TerrainDefenseRule{};
                const FwdUnitEntry * threateningU = nullptr;
                for (const auto & u : ours)
                {
                    if (!u.hasWeapons || u.readyTurn > 1 || (!u.canMoveAndFire && u.mustVacateProp))
                        continue;
                    const int mc = self.attackRingPathCost(u.ki, u.pos, le.pos, u.minR, u.maxR);
                    const bool hitsF1 = u.canMoveAndFire
                        ? (mc == 0 || (u.move > 0 && mc <= u.move))
                        : (mc == 0 && manhattanDistance(u.pos, le.pos) >= u.minR && manhattanDistance(u.pos, le.pos) <= u.maxR);
                    if (!hitsF1)
                        continue;
                    if (e0FleeProfitableNetAt(self, u, le, le.pos, mc, initEDef) > 0)
                    {
                        threateningU = &u;
                        break;
                    }
                }
                if (threateningU == nullptr)
                    continue;
                collectDialReachableUnoccupied(
                    self, self.m_local.grids[static_cast<std::size_t>(le.grid)],
                    le.pos, le.move, le.ignoresCollision,
                    occOurGen, occOurGenGrid, occOppGen, occOppGenGrid,
                    self.gridMaxFiniteCost(le.grid), escapeTiles);
                if (escapeTiles.empty())
                    continue;
                damagingOurs.clear();
                damagingOurs.push_back(threateningU);
                for (const auto & u : ours)
                {
                    if (&u != threateningU && u.hasWeapons && self.maxWeaponBaseDamage(u.ki, le.ki, u.minR) > 0.0)
                        damagingOurs.push_back(&u);
                }
                TilePoint bestQ = le.pos;
                bool dummyPruned = false;
                const E0EscapeKey minKey{0, 0, std::numeric_limits<MilliFunds>::min(), std::numeric_limits<int>::min(), 0};
                E0EscapeKey bestSc = e0FleeScoreTile(self, horizon, le, damagingOurs, le.pos, minKey, dummyPruned);
                for (const TilePoint q : escapeTiles)
                {
                    bool pruned = false;
                    const E0EscapeKey sc = e0FleeScoreTile(self, horizon, le, damagingOurs, q, bestSc, pruned);
                    if (!pruned && sc > bestSc)
                    {
                        bestSc = sc;
                        bestQ = q;
                    }
                }
                if (bestQ != le.pos)
                {
                    if (le.pos.x >= 0 && le.pos.x < self.m_local.width && le.pos.y >= 0 && le.pos.y < self.m_local.height)
                    {
                        const std::size_t oldIdx = static_cast<std::size_t>(le.pos.y) * static_cast<std::size_t>(self.m_local.width) +
                            static_cast<std::size_t>(le.pos.x);
                        if (occOppKiGrid[oldIdx] == le.ki)
                            occOppGenGrid[oldIdx] = 0;
                    }
                    le.pos = bestQ;
                    le.fleeingE0 = (std::get<0>(bestSc) != 0);
                    if (bestQ.x >= 0 && bestQ.x < self.m_local.width && bestQ.y >= 0 && bestQ.y < self.m_local.height)
                    {
                        const std::size_t newIdx = static_cast<std::size_t>(bestQ.y) * static_cast<std::size_t>(self.m_local.width) +
                            static_cast<std::size_t>(bestQ.x);
                        occOppGenGrid[newIdx] = occOppGen;
                        occOppKiGrid[newIdx] = le.ki;
                    }
                }
            }
        }

        static bool enemyUnitPinnedOnOwnFactoryAtE0End(
            const UnifiedTeamEvaluator & self,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            std::size_t ki,
            TilePoint pos)
        {
            const auto & up = self.m_local.units[ki];
            if (up.movement <= 0 || state.firedInE0[ki] != 0)
                return true;
            if (self.m_local.grids.empty())
                return false;
            const int effGrid = self.effectiveGridId(UnifiedTeamEvaluator::pawnTravelGrid(up));
            if (effGrid < 0)
                return false;
            const std::uint32_t oppGen = self.nextOccFriendlyGen();
            const std::uint32_t pinnedSameGen = self.nextOccEnemyGen();
            for (std::size_t oKi = 0; oKi < self.m_local.units.size(); ++oKi)
            {
                if (oKi == ki || state.aliveAfterReply[oKi] == 0)
                    continue;
                const auto & op = self.m_local.units[oKi];
                if (!op.enemy && state.isLoadBundled[oKi] != 0)
                    continue;
                const TilePoint opPos = state.posAfterReply[oKi];
                if (opPos.x < 0 || opPos.x >= self.m_local.width || opPos.y < 0 || opPos.y >= self.m_local.height)
                    continue;
                const std::size_t c = static_cast<std::size_t>(opPos.y) * static_cast<std::size_t>(self.m_local.width) +
                    static_cast<std::size_t>(opPos.x);
                if (!op.enemy)
                {
                    self.m_occFriendlyGen[c] = oppGen;
                    self.m_occFriendlyKi[c] = static_cast<int>(oKi);
                }
                else if (op.movement <= 0 || state.firedInE0[oKi] != 0)
                {
                    self.m_occEnemyGen[c] = pinnedSameGen;
                    self.m_occEnemyKi[c] = static_cast<int>(oKi);
                }
            }
            std::vector<TilePoint> escTiles;
            collectDialReachableUnoccupied(
                self, self.m_local.grids[static_cast<std::size_t>(effGrid)],
                pos, up.movement, up.ignoresCollision,
                oppGen, self.m_occFriendlyGen,
                pinnedSameGen, self.m_occEnemyGen,
                std::max(1, self.gridMaxFiniteCost(effGrid)), escTiles);
            return escTiles.empty();
        }
    };

    MilliFunds UnifiedTeamEvaluator::computeSideForwardCombat(
        const ReplyPassEvaluation & eval,
        const PostReplyBoardState & state,
        const F1RetaliationResult * f1Res,
        std::span<const int> vacateKills,
        bool applyStockCommitments,
        bool forEnemy) const
    {
        (void)vacateKills;
        if ((!m_local.weapon && !m_local.weaponSlots) || !m_static)
            return 0;
        const int horizon = m_stockField.horizonTurns() > 0
            ? m_stockField.horizonTurns() : DEFAULT_ECONOMIC_RELEVANCE_HORIZON;

        std::vector<std::uint8_t> f1UsedMask(m_unitCount, 0);
        std::vector<TilePoint> f1MovedPos(m_unitCount, INVALID_TILE);
        std::vector<std::uint8_t> enemyDetMask(m_unitCount, 0);
        if (f1Res != nullptr)
        {
            for (const int uKi : f1Res->usedFriendlies)
            {
                if (uKi >= 0 && static_cast<std::size_t>(uKi) < m_unitCount)
                    f1UsedMask[static_cast<std::size_t>(uKi)] = 1;
            }
            for (const auto & [uKi, nPos] : f1Res->friendlyNextPos)
            {
                if (uKi >= 0 && static_cast<std::size_t>(uKi) < m_unitCount)
                    f1MovedPos[static_cast<std::size_t>(uKi)] = nPos;
            }
            for (const int eKi : f1Res->deterredShooters)
            {
                if (eKi >= 0 && static_cast<std::size_t>(eKi) < m_unitCount)
                    enemyDetMask[static_cast<std::size_t>(eKi)] = 1;
            }
        }

        std::vector<FwdUnitEntry> ours;
        std::vector<FwdUnitEntry> opps;
        ours.reserve(m_unitCount);
        opps.reserve(m_unitCount);

        for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
        {
            const auto & p = m_local.units[ki];
            ForwardCombatHelper::appendUnitEntry(
                *this, eval, state, f1Res, f1UsedMask, f1MovedPos, enemyDetMask,
                applyStockCommitments, ki, p.enemy == forEnemy, ours, opps);
        }

        const std::uint32_t occOurGen = forEnemy ? nextOccEnemyGen() : nextOccFriendlyGen();
        const std::uint32_t occOppGen = forEnemy ? nextOccFriendlyGen() : nextOccEnemyGen();
        auto & occOurGenGrid = forEnemy ? m_occEnemyGen : m_occFriendlyGen;
        auto & occOurKiGrid = forEnemy ? m_occEnemyKi : m_occFriendlyKi;
        auto & occOppGenGrid = forEnemy ? m_occFriendlyGen : m_occEnemyGen;
        auto & occOppKiGrid = forEnemy ? m_occFriendlyKi : m_occEnemyKi;

        // Every surviving non-allied unit blocks enemy passage unless the mover has ignoresCollision.
        for (const auto & u : ours)
        {
            if (u.pos.x >= 0 && u.pos.x < m_local.width && u.pos.y >= 0 && u.pos.y < m_local.height)
            {
                const std::size_t c = static_cast<std::size_t>(u.pos.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(u.pos.x);
                occOurGenGrid[c] = occOurGen;
                occOurKiGrid[c] = u.ki;
            }
        }
        for (const auto & o : opps)
        {
            if (o.pos.x >= 0 && o.pos.x < m_local.width && o.pos.y >= 0 && o.pos.y < m_local.height)
            {
                const std::size_t c = static_cast<std::size_t>(o.pos.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(o.pos.x);
                occOppGenGrid[c] = occOppGen;
                occOppKiGrid[c] = o.ki;
            }
        }

        ForwardCombatHelper::markStealthF0Visibility(*this, ours, opps);
        ForwardCombatHelper::markStealthF0Visibility(*this, opps, ours);

        if (!forEnemy)
        {
            ForwardCombatHelper::applyEnemyE0Flee(
                *this, horizon, ours, opps, occOurGen, occOurGenGrid, occOppGen, occOppGenGrid, occOppKiGrid);
        }

        std::vector<MilliFunds> ourRightProfit;
        std::vector<std::int64_t> ourRightUsed;
        std::vector<MilliFunds> ourLeftProfit;
        std::vector<std::int32_t> bestOurTurnOnOpp;
        std::vector<std::int32_t> ourPrimaryTurn;
        std::vector<int> ourPrimaryTarget;
        std::vector<double> t1HitOnOpp;
        std::vector<std::int32_t> oppCausalTurn;
        std::vector<double> oppCausalPostHp;
        const MilliFunds dOurs = ForwardCombatHelper::buildSideFlow(
            *this, m_fast ? &m_fast->openingFlow : nullptr, horizon, ours, opps, {}, {}, {},
            occOppGen, occOppGenGrid, occOppKiGrid,
            ourRightProfit, ourRightUsed, ourLeftProfit, bestOurTurnOnOpp, ourPrimaryTurn, ourPrimaryTarget,
            t1HitOnOpp, oppCausalTurn, oppCausalPostHp);

        std::vector<std::int64_t> oppRemFlow(opps.size(), TeamValueDetail::BIPARTITE_FLOW_SCALE);
        for (std::size_t oi = 0; oi < opps.size(); ++oi)
        {
            if (oppCausalTurn[oi] < horizon)
                oppRemFlow[oi] = std::max<std::int64_t>(0, TeamValueDetail::BIPARTITE_FLOW_SCALE - ourRightUsed[oi]);
        }
        (void)t1HitOnOpp;

        std::vector<MilliFunds> oppRightProfit;
        std::vector<std::int64_t> oppRightUsed;
        std::vector<MilliFunds> oppLeftProfit;
        std::vector<std::int32_t> bestOppTurnOnOur;
        std::vector<std::int32_t> oppPrimaryTurn;
        std::vector<int> oppPrimaryTarget;
        std::vector<double> t1HitOnOur;
        std::vector<std::int32_t> dummyOurCausalT;
        std::vector<double> dummyOurPostHp;
        const MilliFunds dOpps = ForwardCombatHelper::buildSideFlow(
            *this, m_fast ? &m_fast->replyFlow : nullptr, horizon, opps, ours, oppCausalTurn, oppCausalPostHp, oppRemFlow,
            occOurGen, occOurGenGrid, occOurKiGrid,
            oppRightProfit, oppRightUsed, oppLeftProfit, bestOppTurnOnOur, oppPrimaryTurn, oppPrimaryTarget,
            t1HitOnOur, dummyOurCausalT, dummyOurPostHp);
        (void)t1HitOnOur;
        (void)oppRightUsed;
        (void)dummyOurCausalT;
        (void)dummyOurPostHp;

        if (!forEnemy && m_fast)
        {
            auto & ov = m_fast->overmatch;
            ov.friendlyOvermatchLoss.assign(m_unitCount, 0);
            ov.friendlyOvermatchTurn.assign(m_unitCount, horizon);
            ov.friendlyConcededMask.assign(m_unitCount, 0);
            ov.friendlyUncommittedMask.assign(m_unitCount, 1);
            ov.enemyOvermatchLoss.assign(m_unitCount, 0);
            ov.enemyOvermatchTurn.assign(m_unitCount, horizon);
            ov.enemyConcededMask.assign(m_unitCount, 0);
            for (std::size_t fi = 0; fi < ours.size(); ++fi)
            {
                const int ki = ours[fi].ki;
                if (ki < 0 || static_cast<std::size_t>(ki) >= m_unitCount)
                    continue;
                const MilliFunds fLoss = oppRightProfit[fi];
                ov.friendlyOvermatchLoss[static_cast<std::size_t>(ki)] = fLoss;
                ov.friendlyOvermatchTurn[static_cast<std::size_t>(ki)] = bestOppTurnOnOur[fi];
                if (ourLeftProfit[fi] > 0)
                    ov.friendlyUncommittedMask[static_cast<std::size_t>(ki)] = 0;
                if (fLoss > 0 && fLoss > ourLeftProfit[fi])
                    ov.friendlyConcededMask[static_cast<std::size_t>(ki)] = 1;
            }
            for (std::size_t ei = 0; ei < opps.size(); ++ei)
            {
                const int ki = opps[ei].ki;
                if (ki < 0 || static_cast<std::size_t>(ki) >= m_unitCount)
                    continue;
                const MilliFunds eLoss = ourRightProfit[ei];
                ov.enemyOvermatchLoss[static_cast<std::size_t>(ki)] = eLoss;
                ov.enemyOvermatchTurn[static_cast<std::size_t>(ki)] = bestOurTurnOnOpp[ei];
                if (eLoss > 0 && eLoss > oppLeftProfit[ei])
                    ov.enemyConcededMask[static_cast<std::size_t>(ki)] = 1;
            }
        }
        return dOurs - dOpps;
    }

    MilliFunds UnifiedTeamEvaluator::computeForwardBoardCoverageValue(
        const ReplyPassEvaluation & eval,
        const F1RetaliationResult * f1Res,
        std::span<const int> vacateKills,
        bool applyStockCommitments) const
    {
        const PostReplyBoardState state =
            (m_fast && m_fast->postReplyState.sourceEval == &eval && vacateKills.empty() && f1Res == nullptr)
            ? m_fast->postReplyState
            : buildPostReplyBoardState(
                  eval, vacateKills,
                  f1Res != nullptr ? std::span<const int>(f1Res->deterredShooters) : std::span<const int>{});
        return computeSideForwardCombat(eval, state, f1Res, vacateKills, applyStockCommitments, false);
    }

    std::optional<MilliFunds> UnifiedTeamEvaluator::computeSideOpenSiteValue(
        const ReplyPassEvaluation & eval, const PostReplyBoardState & state, bool forEnemy) const
    {
        if (m_productionModel == nullptr || !m_productionModel->valid() || !m_static)
            return 0;
        const auto & prodIn = m_productionModel->input();

        MilliFunds spentOnServices = 0;
        if (!forEnemy)
        {
            for (const auto & actor : eval.actors)
            {
                if (actor.stepsAfterOwnActions <= 0)
                    continue;
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                for (const auto & comp : cand.source.bundle.components)
                {
                    if (comp.kind == ComponentKind::Service && comp.service.repairFundsCost > 0)
                        checkedAdd(spentOnServices, comp.service.repairFundsCost);
                }
            }
        }

        const auto & ownSites = forEnemy ? m_static->enemyFactories : m_static->friendlyFactories;
        if (ownSites.empty())
            return 0;
        const auto & siteIdxByCell = forEnemy ? m_static->enemyFactoryIdxByCell : m_static->friendlyFactoryIdxByCell;
        std::vector<std::uint8_t> occOwn(ownSites.size(), 0);

        for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
        {
            const auto & up = m_local.units[ki];
            if (!up.enemy && state.isLoadBundled[ki] != 0)
                continue;
            const bool aliveAtBuild = forEnemy ? (state.aliveAfterReply[ki] != 0) : (state.aliveAfterOwn[ki] != 0);
            if (!aliveAtBuild)
                continue;
            const TilePoint pos = forEnemy ? state.posAfterReply[ki] : state.posAfterOwn[ki];
            if (pos.x < 0 || pos.x >= m_local.width || pos.y < 0 || pos.y >= m_local.height)
                continue;
            const std::size_t cell = static_cast<std::size_t>(pos.y) * static_cast<std::size_t>(m_local.width) +
                static_cast<std::size_t>(pos.x);
            if (cell < siteIdxByCell.size())
            {
                const std::int32_t sIdx = siteIdxByCell[cell];
                if (sIdx >= 0 && static_cast<std::size_t>(sIdx) < occOwn.size())
                {
                    if (!forEnemy || !up.enemy ||
                        ForwardCombatHelper::enemyUnitPinnedOnOwnFactoryAtE0End(*this, state, ki, pos))
                    {
                        occOwn[static_cast<std::size_t>(sIdx)] = 1;
                    }
                }
            }
        }

        DynamicBitMask openMask;
        std::vector<TilePoint> openOwnSites;
        openOwnSites.reserve(ownSites.size());
        for (std::size_t i = 0; i < ownSites.size(); ++i)
        {
            if (occOwn[i] == 0)
            {
                openOwnSites.push_back(ownSites[i]);
                openMask.set(i);
            }
        }
        if (openOwnSites.empty())
            return 0;

        MilliFunds baseFunds = prodIn.currentFunds;
        if (forEnemy)
        {
            if (const auto modeledDawn = m_productionModel->enemyProjectedDawnFunds())
                baseFunds = *modeledDawn;
            else
            {
                const MilliFunds enemyModelFunds = m_productionModel->enemySpendableFunds();
                baseFunds = enemyModelFunds > 0 ? enemyModelFunds : std::max<MilliFunds>(0, m_local.enemyFunds);
            }
        }
        const MilliFunds spendable = std::max<MilliFunds>(0, baseFunds - spentOnServices);
        // Candidate batches are synchronous. Workers may read completed quotes
        // while the main evaluator is idle and defer misses for canonical replay.
        FastCache::OpenSiteCacheKey key{std::move(openMask), spendable, forEnemy};
        const auto * cached = m_masterOwner == nullptr ? m_fast.get() : m_masterOwner->m_fast.get();
        if (cached != nullptr)
        {
            if (const auto it = cached->openSiteValueCache.find(key); it != cached->openSiteValueCache.end())
                return it->second;
        }
        if (m_isWorkerClone)
        {
            m_workerNeedsMainThread = true;
            return std::nullopt;
        }
        bool exhausted = false;
        const MilliFunds value = forEnemy
            ? m_productionModel->enemyMarginalOpenSitesValue(openOwnSites, spendable, &m_work, &exhausted)
            : m_productionModel->marginalOpenSitesValue(openOwnSites, spendable, {}, &m_work, &exhausted);
        if (exhausted)
            return std::nullopt;
        if (m_fast != nullptr)
            m_fast->openSiteValueCache.emplace(std::move(key), value);
        return value;
    }

    MilliFunds UnifiedTeamEvaluator::computeProductionOpenSiteValue(
        const ReplyPassEvaluation & eval, std::span<const int> deterredShooters) const
    {
        const PostReplyBoardState state =
            (m_fast && m_fast->postReplyState.sourceEval == &eval && deterredShooters.empty())
            ? m_fast->postReplyState
            : buildPostReplyBoardState(eval, {}, deterredShooters);
        const auto own = computeSideOpenSiteValue(eval, state, false);
        if (!own)
            return 0;
        const auto enemy = computeSideOpenSiteValue(eval, state, true);
        return enemy ? *own - *enemy : 0;
    }
} // namespace Coordinator
