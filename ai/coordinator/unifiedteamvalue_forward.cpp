#include "ai/coordinator/unifiedteamvalue.h"
#include "ai/coordinator/coordinatorcommon.h"
#include "ai/coordinator/unifiedthreadpool.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <numeric>
#include <queue>
#include <tuple>
#include <type_traits>

namespace Coordinator
{
    struct ForwardCombatHelper;
    namespace
    {
        constexpr int INFINITE_AMMO_SENTINEL = -1;
        constexpr double NO_WALL_HP_REDUCTION_THRESHOLD = 0.0;
        constexpr std::size_t LETHAL_DP_MAX_ARC = 8;
        constexpr std::uint8_t FULL_MELEE_DIR_MASK = 0x0Fu;
        constexpr std::size_t WORD_BITS_SHIFT = 6;
        constexpr std::size_t WORD_BITS_MASK = TeamValueDetail::TEAM_BITS_PER_WORD - 1;
        constexpr std::size_t INITIAL_ARENA_SLOTS = 64;
        constexpr std::size_t WORKER_FWD_CACHE_MAX_ENTRIES = 65536;
        constexpr std::uint64_t SPLITMIX_INC = 0x9e3779b97f4a7c15ULL;
        constexpr std::uint64_t SPLITMIX_MUL1 = 0xbf58476d1ce4e5b9ULL;
        constexpr std::uint64_t SPLITMIX_MUL2 = 0x94d049bb133111ebULL;
        constexpr unsigned SPLITMIX_SHIFT_1 = 30;
        constexpr unsigned SPLITMIX_SHIFT_2 = 27;
        constexpr unsigned SPLITMIX_SHIFT_3 = 31;
        constexpr unsigned HASH_COMBINE_LSHIFT = 6;
        constexpr unsigned HASH_COMBINE_RSHIFT = 2;

        template <typename V>
        struct ArenaKeyMap
        {
            struct Slot
            {
                std::uint64_t hash{0};
                std::uint32_t offset{0};
                std::uint32_t len{0};
                V value{};
                bool occupied{false};
            };
            std::vector<std::uint64_t> arena;
            std::vector<Slot> table;
            std::size_t count{0};

            static std::uint64_t hashSpan(std::span<const std::uint64_t> key) noexcept
            {
                std::uint64_t h = SPLITMIX_INC ^ static_cast<std::uint64_t>(key.size());
                for (std::uint64_t w : key)
                {
                    w += SPLITMIX_INC;
                    w = (w ^ (w >> SPLITMIX_SHIFT_1)) * SPLITMIX_MUL1;
                    w = (w ^ (w >> SPLITMIX_SHIFT_2)) * SPLITMIX_MUL2;
                    w ^= (w >> SPLITMIX_SHIFT_3);
                    h ^= w + SPLITMIX_INC + (h << HASH_COMBINE_LSHIFT) + (h >> HASH_COMBINE_RSHIFT);
                }
                return h;
            }

            void ensureCapacity()
            {
                if (table.empty())
                {
                    table.resize(INITIAL_ARENA_SLOTS);
                    return;
                }
                if ((count + 1) * 2 <= table.size())
                    return;
                std::vector<Slot> old = std::move(table);
                table.assign(old.size() * 2, Slot{});
                const std::size_t mask = table.size() - 1;
                for (auto & s : old)
                {
                    if (!s.occupied)
                        continue;
                    std::size_t idx = static_cast<std::size_t>(s.hash) & mask;
                    while (table[idx].occupied)
                        idx = (idx + 1) & mask;
                    table[idx] = std::move(s);
                }
            }

            bool keysEqual(const Slot & s, std::span<const std::uint64_t> key) const noexcept
            {
                if (s.len != key.size())
                    return false;
                for (std::size_t i = 0; i < key.size(); ++i)
                {
                    if (arena[s.offset + i] != key[i])
                        return false;
                }
                return true;
            }

            const V * find(std::span<const std::uint64_t> key) const noexcept
            {
                if (table.empty())
                    return nullptr;
                const std::uint64_t h = hashSpan(key);
                const std::size_t mask = table.size() - 1;
                std::size_t idx = static_cast<std::size_t>(h) & mask;
                while (table[idx].occupied)
                {
                    if (table[idx].hash == h && keysEqual(table[idx], key))
                        return &table[idx].value;
                    idx = (idx + 1) & mask;
                }
                return nullptr;
            }

            void emplace(std::span<const std::uint64_t> key, V val)
            {
                ensureCapacity();
                const std::uint64_t h = hashSpan(key);
                const std::size_t mask = table.size() - 1;
                std::size_t idx = static_cast<std::size_t>(h) & mask;
                while (table[idx].occupied)
                {
                    if (table[idx].hash == h && keysEqual(table[idx], key))
                    {
                        table[idx].value = std::move(val);
                        return;
                    }
                    idx = (idx + 1) & mask;
                }
                const std::uint32_t off = static_cast<std::uint32_t>(arena.size());
                const std::uint32_t len = static_cast<std::uint32_t>(key.size());
                arena.insert(arena.end(), key.begin(), key.end());
                table[idx] = Slot{h, off, len, std::move(val), true};
                ++count;
            }
        };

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
            int f1ShotsUsed{0};
            int maxAmmo{std::numeric_limits<int>::max()};

            friend bool operator==(const FwdUnitEntry &, const FwdUnitEntry &) = default;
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

        struct F1ArcCandidate
        {
            std::size_t shooterIdx{0};
            std::size_t targetIdx{0};
            int mc{0};
            bool stationary{false};
            bool consumesMeleeSlot{false};
            std::uint8_t adjMask{0};
            int fireDist{1};
            double baseDmg{0.0};
            TerrainDefenseRule dDef{};
            double dDefHp{0.0};
            TerrainDefenseRule sDef{};
            MilliFunds wingmanPenalty{0};
            MilliFunds singleShotNet{0};
            MilliFunds singleShotProfit{0};
            double shotHit{0.0};
            double sAfterSame{0.0};
        };

        struct F1SideSolveResult
        {
            MilliFunds totalProfit{0};
            std::vector<MilliFunds> leftProfit;
            std::vector<MilliFunds> rightProfit;
            std::vector<std::uint8_t> shooterUsed;
            std::vector<TilePoint> shooterNextPos;
            std::vector<double> shooterPostHp;
            std::vector<std::uint8_t> shooterDiedCounter;
            std::vector<int> primaryTarget;
            std::vector<std::vector<double>> hitsOnDefender;
        };

        class DisjointSet
        {
        public:
            explicit DisjointSet(std::size_t n) : m_parent(n)
            {
                std::iota(m_parent.begin(), m_parent.end(), std::size_t{0});
            }

            std::size_t find(std::size_t x)
            {
                while (m_parent[x] != x)
                {
                    m_parent[x] = m_parent[m_parent[x]];
                    x = m_parent[x];
                }
                return x;
            }

            void unite(std::size_t a, std::size_t b)
            {
                const std::size_t ra = find(a);
                const std::size_t rb = find(b);
                if (ra != rb)
                    m_parent[rb] = ra;
            }

        private:
            std::vector<std::size_t> m_parent;
        };

        int unitMaxAmmoSteps(const CombatPawn & p, int minRange)
        {
            // Direct units set usedInF1Ret after F1 and may pair a finite cannon with an infinite secondary MG.
            if (minRange <= 1)
                return std::numeric_limits<int>::max();
            if (p.availableShots > 0 && p.availableShots < std::numeric_limits<int>::max())
                return p.availableShots;
            int best = -1;
            for (std::size_t w = 0; w < p.maxAmmoByWeapon.size() && w < p.ammoByWeapon.size(); ++w)
            {
                if (p.maxAmmoByWeapon[w] > 0 && p.ammoByWeapon[w] >= 0)
                    best = std::max(best, p.ammoByWeapon[w]);
            }
            return best >= 0 ? best : std::numeric_limits<int>::max();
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
        const auto defenseAt = [&](TilePoint at) -> TerrainDefenseRule {
            if (m_static && m_static->flatDefenseValid &&
                ki >= 0 && static_cast<std::size_t>(ki) < m_static->unitCount &&
                at.x >= 0 && at.x < m_local.width && at.y >= 0 && at.y < m_local.height)
            {
                const std::size_t cell = static_cast<std::size_t>(at.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(at.x);
                return m_static->flatDefenseTable[static_cast<std::size_t>(ki) * m_static->cellCount + cell];
            }
            return m_local.defense(ki, at);
        };
        if (move <= 0)
            return defenseAt(from);
        const int gridId = (ki >= 0 && static_cast<std::size_t>(ki) < m_local.units.size())
            ? pawnTravelGrid(m_local.units[static_cast<std::size_t>(ki)]) : -1;
        const int effGrid = effectiveGridId(gridId);
        // Reuse single forwardTurnSteppedField lookup instead of 4 reverseTileDistField queries on 1-turn budget.
        const std::vector<std::int32_t> * turnField =
            (effGrid >= 0 && move > 0 && maxCostBudget == move && gridMaxFiniteCost(effGrid) > 1)
                ? forwardTurnSteppedField(effGrid, from, move)
                : nullptr;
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
            const TerrainDefenseRule def = defenseAt(adj);
            if (!foundAny || def.stars > bestAny.stars)
            {
                foundAny = true;
                bestAny = def;
            }
            if (!foundReachable || def.stars > bestReach.stars)
            {
                bool reachable = (adj == from);
                if (!reachable)
                {
                    if (turnField != nullptr)
                    {
                        const std::size_t adjCell = static_cast<std::size_t>(adj.y) * static_cast<std::size_t>(m_local.width) +
                            static_cast<std::size_t>(adj.x);
                        reachable = adjCell < turnField->size() && (*turnField)[adjCell] <= maxCostBudget;
                    }
                    else
                    {
                        reachable = gridTileDistance(effGrid, from, adj, false) <= maxCostBudget;
                    }
                }
                if (reachable)
                {
                    foundReachable = true;
                    bestReach = def;
                }
            }
        }
        if (foundReachable)
            return bestReach;
        if (foundAny)
            return bestAny;
        return defenseAt(from);
    }

    struct UnifiedTeamEvaluator::ForwardCombatMemoState
    {
        struct UnitKey
        {
            int ki{NO_UNIT};
            TilePoint pos{INVALID_TILE};
            TilePoint initTile{INVALID_TILE};
            std::uint64_t hpBits{0};
            MilliFunds cost{0};
            int grid{NO_UNIT};
            int move{0};
            int minR{1};
            int maxR{1};
            int readyTurn{1};
            std::uint32_t flags{0};
            int f1ShotsUsed{0};
            int maxAmmo{std::numeric_limits<int>::max()};

            friend bool operator==(const UnitKey &, const UnitKey &) = default;
        };

        struct F1ArcKey
        {
            std::size_t ls{0};
            std::size_t lt{0};
            int mc{0};
            bool stationary{false};
            bool consumesMeleeSlot{false};
            std::uint8_t adjMask{0};
            int fireDist{1};
            std::uint64_t baseDmgBits{0};
            TerrainDefenseRule dDef{};
            std::uint64_t dDefHpBits{0};
            TerrainDefenseRule sDef{};
            MilliFunds wingmanPenalty{0};
            MilliFunds singleShotNet{0};
            MilliFunds singleShotProfit{0};
            std::uint64_t shotHitBits{0};
            std::uint64_t sAfterSameBits{0};

            friend bool operator==(const F1ArcKey &, const F1ArcKey &) = default;
        };

        struct WholeKey
        {
            bool forEnemy{false};
            bool hasActors{false};
            std::vector<UnitKey> ours;
            std::vector<UnitKey> opps;
            std::size_t hash{0};

            friend bool operator==(const WholeKey & a, const WholeKey & b)
            {
                return a.hash == b.hash && a.forEnemy == b.forEnemy && a.hasActors == b.hasActors &&
                       a.ours == b.ours && a.opps == b.opps;
            }
        };

        struct WholeKeyHash
        {
            std::size_t operator()(const WholeKey & k) const noexcept { return k.hash; }
        };

        struct WholeVal
        {
            MilliFunds net{0};
            F1ForwardOutcome f1Out;
            FastCache::OvermatchState overmatch;
            bool hasOvermatch{false};
            std::int64_t f1WorkSpent{0};
        };

        struct F1GroupKey
        {
            int horizon{0};
            std::vector<UnitKey> shooters;
            std::vector<MilliFunds> laterFloor;
            std::vector<UnitKey> defenders;
            std::vector<F1ArcKey> arcs;
            std::size_t hash{0};

            friend bool operator==(const F1GroupKey & a, const F1GroupKey & b)
            {
                return a.hash == b.hash && a.horizon == b.horizon && a.laterFloor == b.laterFloor &&
                       a.shooters == b.shooters && a.defenders == b.defenders && a.arcs == b.arcs;
            }
        };

        struct F1GroupKeyHash
        {
            std::size_t operator()(const F1GroupKey & k) const noexcept { return k.hash; }
        };

        struct F1GroupVal
        {
            std::vector<int> bestChoice;
            std::int64_t workSpent{0};
        };

        static std::uint64_t doubleBits(double v)
        {
            return std::bit_cast<std::uint64_t>(v == 0.0 ? 0.0 : v);
        }

        static UnitKey makeUnitKey(const FwdUnitEntry & e)
        {
            std::uint32_t fl = 0;
            const std::array bits{
                e.hasWeapons, e.canMoveAndFire, e.canRangeCounter, e.ignoresCollision, e.mustVacateProp,
                e.capper, e.firedInE0, e.usedInF1Ret, e.fleeingE0, e.revealedAtF0End};
            for (const bool b : bits)
                fl = (fl << 1) | (b ? 1U : 0U);
            return UnitKey{
                e.ki, e.pos, e.initTile, doubleBits(e.hp), e.cost, e.grid, e.move,
                e.minR, e.maxR, e.readyTurn, fl, e.f1ShotsUsed, e.maxAmmo};
        }

        static std::size_t hashUnitKey(std::size_t h, const UnitKey & e)
        {
            h = hashCombine(h, static_cast<std::size_t>(e.ki));
            h = hashCombine(h, static_cast<std::size_t>(e.pos.x));
            h = hashCombine(h, static_cast<std::size_t>(e.pos.y));
            h = hashCombine(h, static_cast<std::size_t>(e.initTile.x));
            h = hashCombine(h, static_cast<std::size_t>(e.initTile.y));
            h = hashCombine(h, static_cast<std::size_t>(e.hpBits));
            h = hashCombine(h, static_cast<std::size_t>(e.cost));
            h = hashCombine(h, static_cast<std::size_t>(e.grid));
            h = hashCombine(h, static_cast<std::size_t>(e.move));
            h = hashCombine(h, static_cast<std::size_t>(e.minR));
            h = hashCombine(h, static_cast<std::size_t>(e.maxR));
            h = hashCombine(h, static_cast<std::size_t>(e.readyTurn));
            h = hashCombine(h, static_cast<std::size_t>(e.flags));
            h = hashCombine(h, static_cast<std::size_t>(e.f1ShotsUsed));
            h = hashCombine(h, static_cast<std::size_t>(e.maxAmmo));
            return h;
        }

        static WholeKey makeWholeKey(
            bool forEnemy, bool hasActors,
            const std::vector<FwdUnitEntry> & ours, const std::vector<FwdUnitEntry> & opps)
        {
            WholeKey k;
            k.forEnemy = forEnemy;
            k.hasActors = hasActors;
            k.ours.reserve(ours.size());
            k.opps.reserve(opps.size());
            std::size_t h = hashCombine(forEnemy ? 1U : 0U, hasActors ? 1U : 0U);
            h = hashCombine(h, ours.size());
            for (const auto & e : ours)
            {
                k.ours.push_back(makeUnitKey(e));
                h = hashUnitKey(h, k.ours.back());
            }
            h = hashCombine(h, opps.size());
            for (const auto & e : opps)
            {
                k.opps.push_back(makeUnitKey(e));
                h = hashUnitKey(h, k.opps.back());
            }
            k.hash = h;
            return k;
        }

        std::unordered_map<WholeKey, WholeVal, WholeKeyHash> wholeCache;
        std::unordered_map<F1GroupKey, F1GroupVal, F1GroupKeyHash> f1GroupCache;
        std::vector<std::pair<WholeKey, WholeVal>> deltaWhole;
        std::vector<std::pair<F1GroupKey, F1GroupVal>> deltaF1Group;

        void clear()
        {
            wholeCache.clear();
            f1GroupCache.clear();
            deltaWhole.clear();
            deltaF1Group.clear();
        }
    };

    std::shared_ptr<UnifiedTeamEvaluator::ForwardCombatMemoState> UnifiedTeamEvaluator::createForwardMemoState()
    {
        return std::make_shared<ForwardCombatMemoState>();
    }

    void UnifiedTeamEvaluator::clearForwardMemoState(ForwardCombatMemoState * state)
    {
        if (state != nullptr)
            state->clear();
    }

    void UnifiedTeamEvaluator::beginWorkerForwardEval(ForwardCombatMemoState * state)
    {
        if (state == nullptr)
            return;
        // Keep exact-work wholeCache and f1GroupCache warm across worker batch candidates; only reset per-candidate deltas.
        state->deltaWhole.clear();
        state->deltaF1Group.clear();
    }

    std::shared_ptr<UnifiedTeamEvaluator::ForwardCombatMemoState> UnifiedTeamEvaluator::extractWorkerForwardDelta(
        ForwardCombatMemoState * state)
    {
        if (state == nullptr || (state->deltaWhole.empty() && state->deltaF1Group.empty()))
            return nullptr;
        auto delta = std::make_shared<ForwardCombatMemoState>();
        for (auto & [k, v] : state->deltaWhole)
            delta->wholeCache.emplace(std::move(k), std::move(v));
        for (auto & [k, v] : state->deltaF1Group)
            delta->f1GroupCache.emplace(std::move(k), std::move(v));
        state->deltaWhole.clear();
        state->deltaF1Group.clear();
        return delta;
    }

    void UnifiedTeamEvaluator::mergeForwardMemoDelta(ForwardCombatMemoState * dst, const ForwardCombatMemoState * delta)
    {
        if (dst == nullptr || delta == nullptr)
            return;
        for (const auto & [k, v] : delta->wholeCache)
            dst->wholeCache.try_emplace(k, v);
        for (const auto & [k, v] : delta->f1GroupCache)
            dst->f1GroupCache.try_emplace(k, v);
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
            if (e.usedInF1Ret)
                e.readyTurn = std::max(e.readyTurn, 2);
            e.maxAmmo = unitMaxAmmoSteps(p, minR);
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
            std::vector<std::pair<std::int32_t, double>> & threats)
        {
            threats.clear();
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
                std::int32_t cT = horizon;
                if (d.canMoveAndFire && self.unitThreatensInOneTurn(d.ki, d.pos, firePos, d.move, d.minR, d.maxR))
                {
                    cT = 1;
                }
                else
                {
                    const int mt = self.unitAttackRingTurnSteppedTurns(d.ki, d.pos, firePos, d.move, d.minR, d.maxR);
                    if (mt >= UNIFIED_UNREACHABLE_COST)
                        continue;
                    if (d.canMoveAndFire)
                        cT = std::max<std::int32_t>(1, mt);
                    else if (mt == 0)
                        cT = 1;
                    else if (d.move > 0)
                        cT = 1 + std::max<std::int32_t>(1, mt);
                }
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
            return safeEnd;
        }

        struct WingmanMatchResult
        {
            std::size_t allyIdx{0};
            int allyFt{0};
            double allyHit{0.0};
        };

        static MilliFunds computeCoverRetaliationNet(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & w,
            double wHp,
            const TerrainDefenseRule & wDef,
            int wDist,
            const FwdUnitEntry & s,
            double sHp,
            const TerrainDefenseRule & sDef)
        {
            if (wHp <= 0.0 || sHp <= 0.0)
                return 0;
            const double wBase = self.maxWeaponBaseDamage(w.ki, s.ki, wDist);
            if (wBase <= 0.0)
                return 0;
            const double rawW = terrainReducedDamage(sDef, wBase, wHp, ceilHpSteps(sHp));
            const double wHit = engineShotDamage(rawW);
            if (wHit <= 0.0)
                return 0;
            const double sAfterW = engineHpAfterReply(sHp, wHit);
            const MilliFunds sLossW = combatCapitalLoss(s.cost, sHp, sAfterW);
            MilliFunds wCtrLoss = 0;
            if (sAfterW > 0.0 && self.unitCanCounterAtDistance(s.ki, wDist))
            {
                const double sCtrW = self.maxWeaponBaseDamage(s.ki, w.ki, wDist);
                if (sCtrW > 0.0)
                {
                    const double rawWC = sameActionCounterDamage(wDef, sCtrW, sHp, rawW, ceilHpSteps(wHp));
                    wCtrLoss = combatCapitalLoss(w.cost, wHp, engineHpAfterReply(wHp, engineShotDamage(rawWC)));
                }
            }
            return std::max<MilliFunds>(0, sLossW - wCtrLoss);
        }

        static WingmanMatchResult findBestAttackerWingmanMatch(
            const UnifiedTeamEvaluator & self,
            int horizon,
            std::span<const FwdUnitEntry> shooters,
            std::size_t si,
            const FwdUnitEntry & w,
            std::span<const std::uint8_t> allyMatchedWingman)
        {
            WingmanMatchResult best{shooters.size(), horizon, 0.0};
            for (std::size_t ai = 0; ai < shooters.size(); ++ai)
            {
                if (ai == si || (!allyMatchedWingman.empty() && allyMatchedWingman[ai] != 0))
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
                if (wLossA > aCtr && (aFt < best.allyFt || (aFt == best.allyFt && aHit > best.allyHit)))
                {
                    best.allyIdx = ai;
                    best.allyFt = aFt;
                    best.allyHit = aHit;
                }
            }
            return best;
        }

        static TerrainDefenseRule fastDefenseAt(
            const UnifiedTeamEvaluator & self, int ki, TilePoint at)
        {
            if (self.m_static && self.m_static->flatDefenseValid &&
                ki >= 0 && static_cast<std::size_t>(ki) < self.m_static->unitCount &&
                at.x >= 0 && at.x < self.m_local.width && at.y >= 0 && at.y < self.m_local.height)
            {
                const std::size_t cell = static_cast<std::size_t>(at.y) * static_cast<std::size_t>(self.m_local.width) +
                    static_cast<std::size_t>(at.x);
                return self.m_static->flatDefenseTable[static_cast<std::size_t>(ki) * self.m_static->cellCount + cell];
            }
            return self.m_local.defense ? self.m_local.defense(ki, at) : TerrainDefenseRule{};
        }

        static std::uint32_t nextCoverSqGen(UnifiedTeamEvaluator::FastCache & fast)
        {
            if (fast.curCoverSqGen == std::numeric_limits<std::uint32_t>::max())
            {
                std::fill(fast.coverSqGen.begin(), fast.coverSqGen.end(), 0);
                fast.curCoverSqGen = 1;
            }
            else
            {
                ++fast.curCoverSqGen;
            }
            return fast.curCoverSqGen;
        }

        struct PullbackEscCache
        {
            std::vector<std::vector<TilePoint>> localCache;
            std::vector<std::uint8_t> localReady;
            std::vector<std::vector<TilePoint>> * cache{nullptr};
            std::vector<std::uint8_t> * ready{nullptr};

            void init(const UnifiedTeamEvaluator & self, std::size_t dCount)
            {
                if (self.m_fast != nullptr)
                {
                    cache = &self.m_fast->pullbackDefEscCache;
                    ready = &self.m_fast->pullbackDefEscReady;
                }
                else
                {
                    cache = &localCache;
                    ready = &localReady;
                }
                if (cache->size() < dCount)
                    cache->resize(dCount);
                ready->assign(dCount, 0);
            }

            const std::vector<TilePoint> & getOrCompute(
                const UnifiedTeamEvaluator & self,
                std::size_t di,
                const FwdUnitEntry & tgt,
                std::uint32_t defOccGen,
                const std::vector<std::uint32_t> & defOccGrid)
            {
                if ((*ready)[di] == 0)
                {
                    const auto & grid = self.m_local.grids[static_cast<std::size_t>(tgt.grid)];
                    const int maxStep = std::max(1, self.gridMaxFiniteCost(tgt.grid));
                    const std::vector<std::uint32_t> emptyOpp;
                    collectDialReachableUnoccupied(
                        self, grid, tgt.pos, tgt.move, tgt.ignoresCollision,
                        0, emptyOpp, defOccGen, defOccGrid, maxStep, (*cache)[di]);
                    (*ready)[di] = 1;
                }
                return (*cache)[di];
            }
        };

        static TerrainDefenseRule meleeFiringDefenseWithField(
            const UnifiedTeamEvaluator & self,
            int ki,
            TilePoint from,
            TilePoint target,
            int move,
            int effGrid,
            const std::vector<std::int32_t> * turnField)
        {
            if (turnField == nullptr || !self.m_local.defense)
                return self.bestMeleeFiringDefense(ki, from, target, move, std::max(1, move));
            const int w = self.m_local.width;
            const int h = self.m_local.height;
            const auto & grid = self.m_local.grids[static_cast<std::size_t>(effGrid)];
            bool foundReachable = false;
            TerrainDefenseRule bestReach{};
            bool foundAny = false;
            TerrainDefenseRule bestAny{};
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const TilePoint adj{target.x + step.dx, target.y + step.dy};
                if (adj.x < 0 || adj.x >= w || adj.y < 0 || adj.y >= h)
                    continue;
                if (!UnifiedTeamEvaluator::tileEnterable(grid, adj))
                    continue;
                const TerrainDefenseRule def = fastDefenseAt(self, ki, adj);
                if (!foundAny || def.stars > bestAny.stars)
                {
                    foundAny = true;
                    bestAny = def;
                }
                if (!foundReachable || def.stars > bestReach.stars)
                {
                    const std::size_t adjCell = static_cast<std::size_t>(adj.y) * static_cast<std::size_t>(w) +
                        static_cast<std::size_t>(adj.x);
                    if (adj == from || (adjCell < turnField->size() && (*turnField)[adjCell] <= move))
                    {
                        foundReachable = true;
                        bestReach = def;
                    }
                }
            }
            if (foundReachable)
                return bestReach;
            if (foundAny)
                return bestAny;
            return fastDefenseAt(self, ki, from);
        }

        static MilliFunds coverRetaliationNetAtSquare(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & c,
            double cHp,
            int cMove,
            int cMaxReach,
            int cEffGrid,
            const std::vector<std::int32_t> * cTurnField,
            const FwdUnitEntry & att,
            double attPostHp,
            TilePoint checkSq,
            MilliFunds minRequiredNet)
        {
            const int md = manhattanDistance(c.pos, checkSq);
            bool reaches = false;
            if (cMove == 0)
            {
                reaches = (md >= c.minR && md <= c.maxR);
            }
            else if (cMaxReach < 0 || md <= cMaxReach)
            {
                if (cTurnField != nullptr)
                {
                    if (md <= 1)
                    {
                        reaches = true;
                    }
                    else
                    {
                        const int w = self.m_local.width;
                        const int h = self.m_local.height;
                        for (const EntryDirection dir : ENTRY_DIRECTIONS)
                        {
                            const StepVector sv = entryStep(dir);
                            const int ax = checkSq.x + sv.dx;
                            const int ay = checkSq.y + sv.dy;
                            if (ax < 0 || ax >= w || ay < 0 || ay >= h)
                                continue;
                            const std::size_t aCell = static_cast<std::size_t>(ay) * static_cast<std::size_t>(w) +
                                static_cast<std::size_t>(ax);
                            if (aCell < cTurnField->size() && (*cTurnField)[aCell] <= cMove)
                            {
                                reaches = true;
                                break;
                            }
                        }
                    }
                }
                else
                {
                    reaches = self.unitThreatensInOneTurn(c.ki, c.pos, checkSq, cMove, c.minR, c.maxR);
                }
            }
            if (!reaches || cHp <= 0.0 || attPostHp <= 0.0)
                return 0;
            const int cDist = (cMove == 0) ? std::clamp(md, c.minR, c.maxR) : c.minR;
            const double wBase = self.maxWeaponBaseDamage(c.ki, att.ki, cDist);
            if (wBase <= 0.0)
                return 0;
            const TerrainDefenseRule checkDef = fastDefenseAt(self, att.ki, checkSq);
            const double rawW = terrainReducedDamage(checkDef, wBase, cHp, ceilHpSteps(attPostHp));
            const double wHit = engineShotDamage(rawW);
            if (wHit <= 0.0)
                return 0;
            const double sAfterW = engineHpAfterReply(attPostHp, wHit);
            const MilliFunds sLossW = combatCapitalLoss(att.cost, attPostHp, sAfterW);
            // Skip bestMeleeFiringDefense when gross retaliation already falls short of arcNetLoss.
            if (sLossW < minRequiredNet)
                return 0;
            MilliFunds wCtrLoss = 0;
            if (sAfterW > 0.0 && self.unitCanCounterAtDistance(att.ki, cDist))
            {
                const double sCtrW = self.maxWeaponBaseDamage(att.ki, c.ki, cDist);
                if (sCtrW > 0.0)
                {
                    TerrainDefenseRule cDef{};
                    if (cMove == 0)
                        cDef = fastDefenseAt(self, c.ki, c.pos);
                    else if (cMove > 0 && cDist == 1)
                        cDef = meleeFiringDefenseWithField(self, c.ki, c.pos, checkSq, cMove, cEffGrid, cTurnField);
                    const double rawWC = sameActionCounterDamage(cDef, sCtrW, attPostHp, rawW, ceilHpSteps(cHp));
                    wCtrLoss = combatCapitalLoss(c.cost, cHp, engineHpAfterReply(cHp, engineShotDamage(rawWC)));
                }
            }
            return std::max<MilliFunds>(0, sLossW - wCtrLoss);
        }

        static bool canPullbackToCover(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> defenders,
            std::size_t tgtIdx,
            PullbackEscCache & escCache,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            std::span<const std::uint8_t> coverClaimed,
            const FwdUnitEntry & att,
            const FwdUnitEntry & tgt,
            bool attStationary,
            double attPostHp,
            std::int32_t attFt,
            MilliFunds arcNetLoss,
            std::size_t & coverIdxOut)
        {
            coverIdxOut = defenders.size();
            if (arcNetLoss <= 0 || attPostHp <= 0.0 || (att.maxR > 1 && !attStationary))
                return false;
            if (tgt.grid < 0 || static_cast<std::size_t>(tgt.grid) >= self.m_local.grids.size() || tgt.move <= 0)
                return false;
            const double qBase = self.maxWeaponBaseDamage(att.ki, tgt.ki, att.minR);
            if (qBase <= 0.0)
                return false;
            const int tgtSteps = ceilHpSteps(tgt.hp);
            if (att.maxR > 1)
            {
                // Stationary indirect attacker fires from att.pos, so test cover at att.pos before scanning escape tiles.
                for (std::size_t ci = 0; ci < defenders.size(); ++ci)
                {
                    if (coverClaimed[ci] != 0)
                        continue;
                    const auto & c = defenders[ci];
                    if (c.ki == tgt.ki || !c.hasWeapons || c.hp <= 0.0 || c.usedInF1Ret || c.readyTurn > attFt ||
                        (c.f1ShotsUsed > 0 && c.f1ShotsUsed >= c.maxAmmo))
                    {
                        continue;
                    }
                    if (self.maxWeaponBaseDamage(c.ki, att.ki, c.minR) <= 0.0)
                        continue;
                    const int cMove = c.canMoveAndFire ? c.move : 0;
                    const int cEffGrid = self.effectiveGridId(c.grid);
                    const int cMinStep = cEffGrid >= 0 ? self.gridMinStepCost(cEffGrid) : 0;
                    const int cMaxReach = (cMove > 0 && cMinStep >= 1) ? (cMove / cMinStep + c.maxR) : -1;
                    if (coverRetaliationNetAtSquare(
                            self, c, c.hp, cMove, cMaxReach, cEffGrid, nullptr, att, attPostHp, att.pos, arcNetLoss) < arcNetLoss)
                        continue;
                    const auto & escTiles = escCache.getOrCompute(self, tgtIdx, tgt, defOccGen, defOccGrid);
                    for (const TilePoint q : escTiles)
                    {
                        const TerrainDefenseRule qDef = fastDefenseAt(self, tgt.ki, q);
                        const double qHit = engineShotDamage(terrainReducedDamage(qDef, qBase, att.hp, tgtSteps));
                        if (qHit > 0.0 && engineHpAfterReply(tgt.hp, qHit) > 0.0)
                        {
                            coverIdxOut = ci;
                            return true;
                        }
                    }
                    return false;
                }
                return false;
            }
            const auto & escTiles = escCache.getOrCompute(self, tgtIdx, tgt, defOccGen, defOccGrid);
            if (escTiles.empty())
                return false;
            std::vector<TilePoint> localSurvEsc;
            auto & survEscTiles = self.m_fast ? self.m_fast->pullbackSurvEscScratch : localSurvEsc;
            survEscTiles.clear();
            survEscTiles.reserve(escTiles.size());
            for (const TilePoint q : escTiles)
            {
                const TerrainDefenseRule qDef = fastDefenseAt(self, tgt.ki, q);
                const double qHit = engineShotDamage(terrainReducedDamage(qDef, qBase, att.hp, tgtSteps));
                if (qHit > 0.0 && engineHpAfterReply(tgt.hp, qHit) > 0.0)
                    survEscTiles.push_back(q);
            }
            if (survEscTiles.empty())
                return false;
            const auto & grid = self.m_local.grids[static_cast<std::size_t>(tgt.grid)];
            const int attEffGrid = self.effectiveGridId(att.grid);
            const auto * attGrid = (attEffGrid >= 0 && static_cast<std::size_t>(attEffGrid) < self.m_local.grids.size())
                ? &self.m_local.grids[static_cast<std::size_t>(attEffGrid)] : &grid;
            const int tgtMinStep = self.gridMinStepCost(tgt.grid);
            const int tgtMaxSteps = tgtMinStep >= 1 ? (tgt.move / tgtMinStep) : -1;
            const int mapWidth = self.m_local.width;
            const bool canMemoSq = self.m_fast != nullptr && self.m_fast->coverSqGen.size() == self.m_cellCount && mapWidth > 0;
            const bool hasMinDefBound = self.m_static && self.m_static->flatDefenseMinBoundValid &&
                att.ki >= 0 && static_cast<std::size_t>(att.ki) < self.m_static->unitCount && self.m_static->cellCount > 0;
            TerrainDefenseRule minDefRule{};
            if (hasMinDefBound)
            {
                minDefRule = self.m_static->flatDefenseTable[static_cast<std::size_t>(att.ki) * self.m_static->cellCount];
                minDefRule.stars = self.m_static->minDefenseStars;
            }
            const int attPostSteps = ceilHpSteps(attPostHp);
            for (std::size_t ci = 0; ci < defenders.size(); ++ci)
            {
                if (coverClaimed[ci] != 0)
                    continue;
                const auto & c = defenders[ci];
                if (c.ki == tgt.ki || !c.hasWeapons || c.hp <= 0.0 || c.usedInF1Ret || c.readyTurn > attFt ||
                    (c.f1ShotsUsed > 0 && c.f1ShotsUsed >= c.maxAmmo))
                {
                    continue;
                }
                const double cBase = self.maxWeaponBaseDamage(c.ki, att.ki, c.minR);
                if (cBase <= 0.0)
                    continue;
                if (hasMinDefBound && c.minR == c.maxR)
                {
                    const double maxRaw = terrainReducedDamage(minDefRule, cBase, c.hp, attPostSteps);
                    const MilliFunds maxGross = combatCapitalLoss(
                        att.cost, attPostHp, engineHpAfterReply(attPostHp, engineShotDamage(maxRaw)));
                    if (maxGross < arcNetLoss)
                        continue;
                }
                const int cMove = c.canMoveAndFire ? c.move : 0;
                const int cEffGrid = self.effectiveGridId(c.grid);
                const int cMinStep = cEffGrid >= 0 ? self.gridMinStepCost(cEffGrid) : 0;
                const int cMaxReach = (cMove > 0 && cMinStep >= 1) ? (cMove / cMinStep + c.maxR) : -1;
                if (tgtMaxSteps >= 0 && (cMove == 0 || cMinStep >= 1))
                {
                    const int cMaxSteps = (cMove > 0 && cMinStep >= 1) ? (cMove / cMinStep) : 0;
                    if (manhattanDistance(c.pos, tgt.pos) > tgtMaxSteps + cMaxSteps + c.maxR + 1)
                        continue;
                }
                const std::vector<std::int32_t> * cTurnField =
                    (cMove > 0 && c.minR == 1 && c.maxR == 1 && cEffGrid >= 0 && self.gridMaxFiniteCost(cEffGrid) > 1)
                        ? self.forwardTurnSteppedField(cEffGrid, c.pos, cMove)
                        : nullptr;
                const std::uint32_t sqGen = canMemoSq ? nextCoverSqGen(*self.m_fast) : 0;
                for (const TilePoint q : survEscTiles)
                {
                    const int qDist = manhattanDistance(c.pos, q);
                    if (cMove > 0 && cMaxReach >= 0 && qDist > cMaxReach + 1)
                        continue;
                    if (cMove == 0 && (qDist > c.maxR + 1 || qDist + 1 < c.minR))
                        continue;
                    bool anyEnterableFireSq = false;
                    bool sqCovered = true;
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const StepVector sv = entryStep(dir);
                        const TilePoint fireSq{q.x + sv.dx, q.y + sv.dy};
                        if (!attGrid->onGrid(fireSq.x, fireSq.y) || !UnifiedTeamEvaluator::tileEnterable(*attGrid, fireSq))
                            continue;
                        anyEnterableFireSq = true;
                        MilliFunds retNet = 0;
                        if (canMemoSq)
                        {
                            const std::size_t sqCell =
                                static_cast<std::size_t>(fireSq.y) * static_cast<std::size_t>(mapWidth) +
                                static_cast<std::size_t>(fireSq.x);
                            if (self.m_fast->coverSqGen[sqCell] == sqGen)
                            {
                                retNet = self.m_fast->coverSqVal[sqCell];
                            }
                            else
                            {
                                retNet = coverRetaliationNetAtSquare(
                                    self, c, c.hp, cMove, cMaxReach, cEffGrid, cTurnField, att, attPostHp, fireSq, arcNetLoss);
                                self.m_fast->coverSqGen[sqCell] = sqGen;
                                self.m_fast->coverSqVal[sqCell] = retNet;
                            }
                        }
                        else
                        {
                            retNet = coverRetaliationNetAtSquare(
                                self, c, c.hp, cMove, cMaxReach, cEffGrid, cTurnField, att, attPostHp, fireSq, arcNetLoss);
                        }
                        if (retNet < arcNetLoss)
                        {
                            sqCovered = false;
                            break;
                        }
                    }
                    if (sqCovered && anyEnterableFireSq)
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
            // Unarmed faster targets evade slower pursuers at ft >= 2 regardless of E0 flee state.
            if (s.maxR <= 1 && !s.capper && d.hasWeapons)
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
            return self.unitThreatensInOneTurn(s.ki, s.pos, d.initTile, s.move, s.minR, s.maxR);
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
            const TilePoint targetPos = (s.minR > 1 || mc == 0) ? s.pos : d.pos;
            const TerrainDefenseRule sWingmanDef = (s.minR > 1 || mc == 0)
                ? fastDefenseAt(self, s.ki, s.pos) : TerrainDefenseRule{};
            std::vector<std::pair<MilliFunds, std::size_t>> localWingmanThreats;
            auto & wingmanThreats = self.m_fast ? self.m_fast->wingmanThreatsScratch : localWingmanThreats;
            wingmanThreats.clear();
            for (std::size_t wi = 0; wi < defenders.size(); ++wi)
            {
                if (wi == di)
                    continue;
                const auto & w = defenders[wi];
                if (!w.hasWeapons || w.hp <= 0.0 || w.usedInF1Ret)
                    continue;
                const int wMove = w.canMoveAndFire ? w.move : 0;
                const int md = manhattanDistance(w.pos, targetPos);
                if (wMove == 0)
                {
                    if (md < w.minR || md > w.maxR)
                        continue;
                }
                else
                {
                    const int wEffGrid = self.effectiveGridId(w.grid);
                    const int wMinStep = wEffGrid >= 0 ? self.gridMinStepCost(wEffGrid) : 0;
                    if (wMinStep >= 1 && md > wMove / wMinStep + w.maxR)
                        continue;
                }
                const double wBase = self.maxWeaponBaseDamage(w.ki, s.ki, w.minR);
                if (wBase <= 0.0)
                    continue;
                // Turn-1 reachability has no turn-boundary quantization so canUnitReachAttack matches turnSteppedTurns <= 1.
                if (!self.canUnitReachAttack(w.ki, w.pos, targetPos, wMove, w.minR, w.maxR))
                    continue;
                const MilliFunds wNet = computeCoverRetaliationNet(
                    self, w, w.hp, TerrainDefenseRule{}, w.minR, s, sAfterSame, sWingmanDef);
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
                const auto wm = findBestAttackerWingmanMatch(self, horizon, shooters, si, w, allyMatchedWingman);
                if (wm.allyIdx < shooters.size())
                {
                    allyMatchedWingman[wm.allyIdx] = 1;
                    effFt = std::max(effFt, wm.allyFt);
                    const double wRemHp = engineHpAfterReply(w.hp, wm.allyHit);
                    const MilliFunds remWNet = computeCoverRetaliationNet(
                        self, w, wRemHp, TerrainDefenseRule{}, w.minR, s, sAfterSame, sWingmanDef);
                    if (remWNet > 0)
                    {
                        checkedAdd(uncoveredNet, remWNet);
                        if (uncoveredNet >= arcNet)
                            return arcNet;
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

        struct ArcReachTiming
        {
            bool reachable{false};
            bool usedFromTileT1{false};
            bool stationary{false};
            std::int32_t ft{0};
            int mc{0};
            std::uint8_t adjMask{0};
            int meleeSlots{static_cast<int>(ENTRY_DIRECTIONS.size())};
        };

        struct ArcTradeOutcome
        {
            bool valid{false};
            std::int32_t ft{0};
            double baseDmg{0.0};
            TerrainDefenseRule dDef{};
            double dDefHp{0.0};
            double rawHit{0.0};
            double hit{0.0};
            double dAfter{0.0};
            MilliFunds dLoss{0};
            int fireDist{1};
            TerrainDefenseRule sDef{};
            double sAfterSame{0.0};
            MilliFunds sCtr{0};
            MilliFunds baseNet{0};
            MilliFunds wingmanPenalty{0};
            MilliFunds net{0};
        };

        static std::uint8_t computeReachableMeleeMask(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & s,
            const FwdUnitEntry & d,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            const std::vector<int> & defKiGrid)
        {
            const int effGrid = self.effectiveGridId(s.grid);
            if (effGrid < 0 || static_cast<std::size_t>(effGrid) >= self.m_local.grids.size())
                return 0;
            const auto & grid = self.m_local.grids[static_cast<std::size_t>(effGrid)];
            std::uint8_t mask = 0;
            for (std::size_t dirIdx = 0; dirIdx < ENTRY_DIRECTIONS.size(); ++dirIdx)
            {
                const StepVector sv = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                const TilePoint adj{d.pos.x + sv.dx, d.pos.y + sv.dy};
                if (!grid.onGrid(adj.x, adj.y) || !UnifiedTeamEvaluator::tileEnterable(grid, adj))
                    continue;
                if (adj != s.pos)
                {
                    const std::size_t aIdx =
                        static_cast<std::size_t>(adj.y) * static_cast<std::size_t>(self.m_local.width) +
                        static_cast<std::size_t>(adj.x);
                    if (defOccGrid[aIdx] == defOccGen)
                        continue;
                    if (!self.boundedCanReachGoalOnOcc(
                            s.ki, s.grid, s.pos, adj, s.move, defOccGen, INVALID_TILE, defOccGrid, defKiGrid))
                    {
                        continue;
                    }
                }
                mask |= static_cast<std::uint8_t>(1u << dirIdx);
            }
            return mask;
        }

        static ArcReachTiming computeArcReachTiming(
            const UnifiedTeamEvaluator & self,
            int horizon,
            int minAllowedTurn,
            const FwdUnitEntry & s,
            const FwdUnitEntry & d,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            const std::vector<int> & defKiGrid,
            bool needMeleeMask)
        {
            ArcReachTiming out;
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
            if (ft < minAllowedTurn)
                ft = minAllowedTurn;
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
                    return out;
                }
            }
            int meleeSlots = static_cast<int>(ENTRY_DIRECTIONS.size());
            std::uint8_t adjMask = 0;
            if (!usedFromTileT1 && s.minR == 1 && mc > 0)
            {
                if (!s.ignoresCollision)
                {
                    const int bt = minBreachTurnsFor(self, s, d, defOccGen, defOccGrid, defKiGrid, meleeSlots);
                    ft += bt;
                    if (ft == 1 && s.canMoveAndFire &&
                        !self.canMoverReachAttackOccupied(s.ki, s.pos, d.pos, s.move, s.minR, s.maxR,
                                                          defOccGen, INVALID_TILE, defOccGrid, defKiGrid))
                    {
                        ft = std::max<std::int32_t>(ft, 2);
                    }
                    if (ft >= horizon)
                        return out;
                }
                if (needMeleeMask && ft == 1)
                {
                    adjMask = computeReachableMeleeMask(self, s, d, defOccGen, defOccGrid, defKiGrid);
                    if (adjMask == 0)
                    {
                        ft = std::max<std::int32_t>(ft, 2);
                        if (ft >= horizon)
                            return out;
                    }
                    else
                    {
                        meleeSlots = std::popcount(adjMask);
                    }
                }
            }
            out.reachable = true;
            out.usedFromTileT1 = usedFromTileT1;
            out.stationary = usedFromTileT1 || (mc == 0 && !s.mustVacateProp);
            out.ft = ft;
            out.mc = mc;
            out.adjMask = adjMask;
            out.meleeSlots = meleeSlots;
            return out;
        }

        static ArcTradeOutcome computeArcTrade(
            const UnifiedTeamEvaluator & self,
            int horizon,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::size_t si,
            std::size_t di,
            double sEffHp,
            double baseDmg,
            const ArcReachTiming & timing,
            std::vector<std::uint8_t> & allyMatchedWingman)
        {
            ArcTradeOutcome out;
            out.ft = timing.ft;
            const auto & s = shooters[si];
            const auto & d = defenders[di];
            const double dBaseHp = d.hp;
            const TilePoint dEffTile = timing.usedFromTileT1 ? d.initTile : d.pos;
            out.baseDmg = baseDmg;
            out.dDef = fastDefenseAt(self, d.ki, dEffTile);
            const int dRep = timing.usedFromTileT1 ? 0 : repairStepsAt(self, d.ki, d.pos);
            out.dDefHp = (dRep > 0 && dBaseHp < UNIFIED_HP_STEPS_DOUBLE)
                ? std::min(UNIFIED_HP_STEPS_DOUBLE, dBaseHp + static_cast<double>(dRep) * static_cast<double>(timing.ft))
                : dBaseHp;
            out.rawHit = terrainReducedDamage(out.dDef, baseDmg, sEffHp, ceilHpSteps(out.dDefHp));
            out.hit = engineShotDamage(out.rawHit);
            if (out.hit <= 0.0)
                return out;
            out.dAfter = engineHpAfterReply(out.dDefHp, out.hit);
            out.dLoss = combatCapitalLoss(d.cost, out.dDefHp, out.dAfter);
            if (out.dLoss <= 0)
                return out;
            out.fireDist = timing.stationary ? std::clamp(manhattanDistance(s.pos, dEffTile), s.minR, s.maxR) : s.maxR;
            out.sAfterSame = sEffHp;
            if (d.hasWeapons && out.dAfter > 0.0 && self.unitCanCounterAtDistance(d.ki, out.fireDist))
            {
                const double retB = self.maxWeaponBaseDamage(d.ki, s.ki, out.fireDist);
                if (retB > 0.0)
                {
                    if (out.fireDist == 1 && s.canMoveAndFire && !timing.usedFromTileT1)
                        out.sDef = self.bestMeleeFiringDefense(s.ki, s.pos, d.pos, s.move, std::max(1, s.move));
                    if (timing.stationary && self.m_local.defense)
                    {
                        const TerrainDefenseRule pDef = fastDefenseAt(self, s.ki, s.pos);
                        if (pDef.stars > out.sDef.stars)
                            out.sDef = pDef;
                    }
                    const double rawC = sameActionCounterDamage(
                        out.sDef, retB, out.dDefHp, out.rawHit, ceilHpSteps(sEffHp));
                    out.sAfterSame = engineHpAfterReply(sEffHp, engineShotDamage(rawC));
                    out.sCtr = combatCapitalLoss(s.cost, sEffHp, out.sAfterSame);
                }
            }
            out.baseNet = out.dLoss - out.sCtr;
            if (out.baseNet <= 0)
                return out;
            // Static Turn-0 wingman cover applies to 1-turn contact, stationary arcs, or slower targets unable to use pullback cover.
            const bool applyStaticWingman = (s.canMoveAndFire && (timing.mc <= s.move || d.move < s.move)) ||
                (timing.mc == 0 && out.ft > 1);
            if (!timing.usedFromTileT1 && applyStaticWingman)
            {
                out.wingmanPenalty = computeUncoveredWingmanPenalty(
                    self, horizon, shooters, defenders, si, di, timing.mc, out.sAfterSame, out.baseNet,
                    out.ft, allyMatchedWingman);
            }
            out.net = out.baseNet - out.wingmanPenalty;
            if (out.net <= 0 || out.ft >= horizon)
                return out;
            out.valid = true;
            return out;
        }

        static MilliFunds buildSideFlow(
            const UnifiedTeamEvaluator & self,
            UnifiedTeamEvaluator::FastCache::ForwardFlowMemo * memo, int horizon,
            int minAllowedTurn,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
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
            struct PendingFlowArc
            {
                std::size_t si{0};
                std::size_t di{0};
                ArcReachTiming timing;
                ArcTradeOutcome trade;
            };
            std::vector<PendingFlowArc> pendingArcs;
            pendingArcs.reserve(sCount * dCount);

            for (std::size_t si = 0; si < sCount; ++si)
            {
                const auto & s = shooters[si];
                if (!s.hasWeapons || s.usedInF1Ret || s.readyTurn >= horizon || s.hp <= 0.0 ||
                    (s.f1ShotsUsed > 0 && s.f1ShotsUsed >= s.maxAmmo))
                    continue;
                for (std::size_t di = 0; di < dCount; ++di)
                {
                    if (defVisible[di] == 0)
                        continue;
                    const auto & d = defenders[di];
                    if (d.hp <= 0.0 || d.cost <= 0)
                        continue;
                    const double baseDmg = self.maxWeaponBaseDamage(s.ki, d.ki, s.minR);
                    if (baseDmg <= 0.0)
                        continue;
                    const ArcReachTiming timing = computeArcReachTiming(
                        self, horizon, minAllowedTurn, s, d, defOccGen, defOccGrid, defKiGrid, false);
                    if (!timing.reachable)
                        continue;
                    const ArcTradeOutcome trade = computeArcTrade(
                        self, horizon, shooters, defenders, si, di, s.hp, baseDmg, timing, allyMatchedWingman);
                    if (!trade.valid)
                        continue;
                    pendingArcs.push_back(PendingFlowArc{si, di, timing, trade});
                }
            }
            // Resolve pullback cover chronologically (earliest ft, weakest net first) so stronger attackers keep clean strikes.
            std::stable_sort(pendingArcs.begin(), pendingArcs.end(), [](const PendingFlowArc & a, const PendingFlowArc & b) {
                return std::tuple{a.trade.ft, a.trade.net, a.si, a.di} <
                    std::tuple{b.trade.ft, b.trade.net, b.si, b.di};
            });
            PullbackEscCache pullbackEscCache;
            pullbackEscCache.init(self, dCount);
            for (const auto & pa : pendingArcs)
            {
                const std::size_t si = pa.si;
                const std::size_t di = pa.di;
                const auto & s = shooters[si];
                const auto & d = defenders[di];
                const auto & timing = pa.timing;
                const auto & trade = pa.trade;
                if (trade.ft >= 2 && d.move >= s.move)
                {
                    std::size_t covIdx = dCount;
                    if (canPullbackToCover(
                            self, defenders, di, pullbackEscCache, defOccGen, defOccGrid, pullbackCoverClaimed,
                            s, d, timing.stationary, trade.sAfterSame, trade.ft, trade.net, covIdx))
                    {
                        if (covIdx < dCount)
                            pullbackCoverClaimed[covIdx] = 1;
                        continue;
                    }
                }
                const MilliFunds dLiveCap = combatCapitalLoss(d.cost, d.hp, 0.0);
                if (dLiveCap <= 0)
                    continue;
                const double share = std::min(1.0, static_cast<double>(trade.net) / static_cast<double>(dLiveCap));
                const std::int64_t cap = std::clamp<std::int64_t>(
                    std::llround(share * static_cast<double>(TeamValueDetail::BIPARTITE_FLOW_SCALE)),
                    std::int64_t{1}, TeamValueDetail::BIPARTITE_FLOW_SCALE);
                bestTurnOut[di] = std::min(bestTurnOut[di], trade.ft);
                ForwardArcCandidate arc{
                    si, di, trade.ft, horizon, cap, dLiveCap, trade.net,
                    s.minR == 1 && timing.mc > 0, timing.meleeSlots, trade.hit};
                candidates.push_back(arc);
                if (s.minR > 1)
                    indirectArcs.push_back(arc);
                if (trade.ft == 1)
                    t1StrikeDmgOut[di] = std::max(t1StrikeDmgOut[di], trade.hit);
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
                std::vector<std::pair<std::int32_t, double>> localThreats;
                auto & threatsScratch = self.m_fast ? self.m_fast->safeEndThreatsScratch : localThreats;
                std::vector<std::int32_t> indArcSafeEnd(indirectArcs.size(), 0);
                for (std::size_t si = 0; si < sCount; ++si)
                {
                    const std::int32_t firstT = indMinTurn[si];
                    if (firstT >= horizon - 1)
                        continue;
                    const auto & s = shooters[si];
                    const int maxShots = std::max(0, s.maxAmmo - s.f1ShotsUsed);
                    if (maxShots <= 1)
                        continue;
                    const std::int32_t safeEndPos = computeSafeEndAt(self, defenders, horizon, s, s.pos, threatsScratch);
                    // Moving indirects leave s.pos to fire from the target ring, so clamp safeEnd by forward firing-ring threat.
                    std::int32_t safeEnd = 0;
                    for (std::size_t iai = 0; iai < indirectArcs.size(); ++iai)
                    {
                        const auto & ia = indirectArcs[iai];
                        if (ia.shooterIdx != si)
                            continue;
                        const int md = manhattanDistance(s.pos, defenders[ia.targetIdx].pos);
                        const bool isStationaryArc = !s.mustVacateProp && md >= s.minR && md <= s.maxR;
                        const std::int32_t arcSafeEnd = isStationaryArc
                            ? safeEndPos
                            : std::min(safeEndPos, computeSafeEndAt(self, defenders, horizon, s, defenders[ia.targetIdx].pos, threatsScratch));
                        indArcSafeEnd[iai] = arcSafeEnd;
                        safeEnd = std::max(safeEnd, arcSafeEnd);
                    }
                    const int extraCap = std::min<int>(maxShots - 1, safeEnd - firstT - 1);
                    for (int step = 1; step <= extraCap; ++step)
                    {
                        const std::int32_t t = firstT + step;
                        const std::size_t vLeft = totalLeft++;
                        extraOwner.push_back(si);
                        for (std::size_t iai = 0; iai < indirectArcs.size(); ++iai)
                        {
                            const auto & ia = indirectArcs[iai];
                            if (ia.shooterIdx != si || ia.firstTurn > t || t >= indArcSafeEnd[iai])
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
                        const TerrainDefenseRule uPosDef = fastDefenseAt(self, u.ki, u.pos);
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
            const TerrainDefenseRule qDef = fastDefenseAt(self, le.ki, q);
            // When an F1-safe tile is already known, reject F1-unsafe tiles first before any multi-turn path lookup.
            if (horizon > 1 && std::get<0>(floorKey) > 0)
            {
                for (const FwdUnitEntry * up : damagingOurs)
                {
                    const auto & u = *up;
                    if (u.readyTurn > 1)
                        continue;
                    const int md = manhattanDistance(u.pos, q);
                    if (!u.canMoveAndFire)
                    {
                        if (u.mustVacateProp || md < u.minR || md > u.maxR)
                            continue;
                        if (e0FleeProfitableNetAt(self, u, le, q, 0, qDef) > 0)
                        {
                            pruned = true;
                            return {0, 1, 0, 0, 0};
                        }
                        continue;
                    }
                    const int uEffGrid = self.effectiveGridId(u.grid);
                    const int uMinStep = uEffGrid >= 0 ? self.gridMinStepCost(uEffGrid) : 0;
                    if (uMinStep >= 1 && md > u.move / uMinStep + u.maxR)
                        continue;
                    const int mc = self.attackRingPathCost(u.ki, u.pos, q, u.minR, u.maxR);
                    if (mc <= u.move && e0FleeProfitableNetAt(self, u, le, q, mc, qDef) > 0)
                    {
                        pruned = true;
                        return {0, 1, 0, mc, 0};
                    }
                }
            }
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
                const TerrainDefenseRule initEDef = fastDefenseAt(self, le.ki, le.pos);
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

        static bool canAssignMeleeSquaresRec(
            std::span<const std::uint8_t> masks,
            std::size_t idx,
            std::uint8_t usedMask) noexcept
        {
            if (idx == masks.size())
                return true;
            std::uint8_t avail = static_cast<std::uint8_t>(masks[idx] & static_cast<std::uint8_t>(~usedMask));
            while (avail != 0)
            {
                const std::uint8_t bit = static_cast<std::uint8_t>(avail & static_cast<std::uint8_t>(-avail));
                if (canAssignMeleeSquaresRec(masks, idx + 1, static_cast<std::uint8_t>(usedMask | bit)))
                    return true;
                avail = static_cast<std::uint8_t>(avail ^ bit);
            }
            return false;
        }

        static bool canAssignMeleeSquares(std::span<const F1ArcCandidate * const> arcs) noexcept
        {
            std::array<std::uint8_t, ENTRY_DIRECTIONS.size()> masks{};
            std::size_t n = 0;
            for (const auto * a : arcs)
            {
                if (!a->consumesMeleeSlot)
                    continue;
                if (a->adjMask == 0 || n >= ENTRY_DIRECTIONS.size())
                    return false;
                masks[n++] = a->adjMask;
            }
            if (n <= 1)
                return n == 0 || masks[0] != 0;
            return canAssignMeleeSquaresRec(std::span<const std::uint8_t>(masks.data(), n), 0, 0);
        }

        static int computeF1MeleePropDist(const UnifiedTeamEvaluator & self, int effGrid, TilePoint adj, int move)
        {
            int propDist = std::numeric_limits<int>::max();
            for (const auto & prop : self.m_properties)
            {
                const TilePoint pt{prop.x, prop.y};
                const int pd = adj == pt ? 0 : self.gridTurnSteppedTurns(effGrid, adj, pt, move, true);
                if (pd < UNIFIED_UNREACHABLE_COST)
                    propDist = std::min(propDist, pd);
            }
            return propDist;
        }

        static int computeF1MeleeOtherUnitDist(
            const UnifiedTeamEvaluator & self, int effGrid, TilePoint adj, int move, int sKi, int dKi)
        {
            int otherUnitDist = std::numeric_limits<int>::max();
            for (std::size_t uKi = 0; uKi < self.m_local.units.size(); ++uKi)
            {
                const int ki = static_cast<int>(uKi);
                if (ki == sKi || ki == dKi || !self.m_local.units[uKi].present)
                    continue;
                const TilePoint uPos = self.m_local.units[uKi].tile;
                if (uPos != INVALID_TILE)
                {
                    const int ud = adj == uPos ? 0 : self.gridTurnSteppedTurns(effGrid, adj, uPos, move, true);
                    if (ud < UNIFIED_UNREACHABLE_COST)
                        otherUnitDist = std::min(otherUnitDist, ud);
                }
            }
            return otherUnitDist;
        }

        static TilePoint pickF1MeleeSquare(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & s,
            const FwdUnitEntry & d,
            std::uint8_t adjMask,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            std::span<const TilePoint> claimedSquares)
        {
            if (s.minR != 1 || !s.canMoveAndFire || adjMask == 0)
                return s.pos;
            const int effGrid = self.effectiveGridId(s.grid);
            if (effGrid < 0 || static_cast<std::size_t>(effGrid) >= self.m_local.grids.size())
                return s.pos;
            const auto & grid = self.m_local.grids[static_cast<std::size_t>(effGrid)];
            TilePoint bestSq = INVALID_TILE;
            int bestStars = std::numeric_limits<int>::min();
            int bestDist = UNIFIED_UNREACHABLE_COST;
            bool hasBestPropDist = false;
            int bestPropDist = std::numeric_limits<int>::max();
            bool hasBestOtherUnitDist = false;
            int bestOtherUnitDist = std::numeric_limits<int>::max();
            int bestCenterL1 = std::numeric_limits<int>::max();
            for (std::size_t dirIdx = 0; dirIdx < ENTRY_DIRECTIONS.size(); ++dirIdx)
            {
                if ((adjMask & static_cast<std::uint8_t>(1u << dirIdx)) == 0)
                    continue;
                const StepVector sv = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                const TilePoint adj{d.pos.x + sv.dx, d.pos.y + sv.dy};
                if (!grid.onGrid(adj.x, adj.y) || !UnifiedTeamEvaluator::tileEnterable(grid, adj))
                    continue;
                if (adj != s.pos)
                {
                    const std::size_t aIdx =
                        static_cast<std::size_t>(adj.y) * static_cast<std::size_t>(self.m_local.width) +
                        static_cast<std::size_t>(adj.x);
                    if (defOccGrid[aIdx] == defOccGen)
                        continue;
                    if (std::find(claimedSquares.begin(), claimedSquares.end(), adj) != claimedSquares.end())
                        continue;
                }
                const int stars = fastDefenseAt(self, s.ki, adj).stars;
                if (bestSq != INVALID_TILE && stars < bestStars)
                    continue;
                const int dCost = adj == s.pos ? 0 : self.gridTileDistance(effGrid, s.pos, adj, s.ignoresCollision);
                if (bestSq != INVALID_TILE && stars == bestStars && dCost > bestDist)
                    continue;
                const int centerL1 =
                    std::abs(2 * adj.x - (self.m_local.width - 1)) +
                    std::abs(2 * adj.y - (self.m_local.height - 1));
                if (bestSq == INVALID_TILE || stars > bestStars || dCost < bestDist)
                {
                    bestSq = adj;
                    bestStars = stars;
                    bestDist = dCost;
                    hasBestPropDist = false;
                    hasBestOtherUnitDist = false;
                    bestCenterL1 = centerL1;
                    continue;
                }
                if (!hasBestPropDist)
                {
                    bestPropDist = computeF1MeleePropDist(self, effGrid, bestSq, s.move);
                    hasBestPropDist = true;
                }
                const int propDist = computeF1MeleePropDist(self, effGrid, adj, s.move);
                if (propDist > bestPropDist)
                    continue;
                if (propDist < bestPropDist)
                {
                    bestSq = adj;
                    bestPropDist = propDist;
                    hasBestOtherUnitDist = false;
                    bestCenterL1 = centerL1;
                    continue;
                }
                if (!hasBestOtherUnitDist)
                {
                    bestOtherUnitDist = computeF1MeleeOtherUnitDist(self, effGrid, bestSq, s.move, s.ki, d.ki);
                    hasBestOtherUnitDist = true;
                }
                const int otherUnitDist = computeF1MeleeOtherUnitDist(self, effGrid, adj, s.move, s.ki, d.ki);
                if (otherUnitDist < bestOtherUnitDist || (otherUnitDist == bestOtherUnitDist && centerL1 < bestCenterL1))
                {
                    bestSq = adj;
                    bestOtherUnitDist = otherUnitDist;
                    bestCenterL1 = centerL1;
                }
            }
            return bestSq != INVALID_TILE ? bestSq : s.pos;
        }

        struct F1TargetStepOutcome
        {
            MilliFunds profit{0};
            double nextDefHp{0.0};
            double shooterAfterHp{0.0};
            double hit{0.0};
        };

        static F1TargetStepOutcome evalF1ShotAtHp(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & s,
            const FwdUnitEntry & d,
            const F1ArcCandidate & arc,
            double curDefHp,
            int horizon)
        {
            F1TargetStepOutcome out;
            out.nextDefHp = curDefHp;
            out.shooterAfterHp = s.hp;
            if (curDefHp <= 0.0 || horizon <= 1)
                return out;
            const double rawHit = terrainReducedDamage(arc.dDef, arc.baseDmg, s.hp, ceilHpSteps(curDefHp));
            const double hit = engineShotDamage(rawHit);
            if (hit <= 0.0)
                return out;
            const double dAfter = engineHpAfterReply(curDefHp, hit);
            const MilliFunds dLoss = combatCapitalLoss(d.cost, curDefHp, dAfter);
            if (dLoss <= 0)
                return out;
            MilliFunds sCtr = 0;
            double sAfterSame = s.hp;
            if (d.hasWeapons && dAfter > 0.0 && self.unitCanCounterAtDistance(d.ki, arc.fireDist))
            {
                const double retB = self.maxWeaponBaseDamage(d.ki, s.ki, arc.fireDist);
                if (retB > 0.0)
                {
                    const double rawC = sameActionCounterDamage(
                        arc.sDef, retB, curDefHp, rawHit, ceilHpSteps(s.hp));
                    sAfterSame = engineHpAfterReply(s.hp, engineShotDamage(rawC));
                    sCtr = combatCapitalLoss(s.cost, s.hp, sAfterSame);
                }
            }
            MilliFunds net = dLoss - sCtr;
            if (net <= 0)
                return out;
            if (arc.wingmanPenalty > 0)
                net = std::max<MilliFunds>(0, net - arc.wingmanPenalty);
            const MilliFunds profit = (net * (horizon - 1)) / horizon;
            if (profit <= 0)
                return out;
            out.profit = profit;
            out.nextDefHp = dAfter;
            out.shooterAfterHp = sAfterSame;
            out.hit = hit;
            return out;
        }

        struct F1TargetEvalResult
        {
            MilliFunds profit{0};
            double remDefHp{0.0};
            std::vector<std::pair<std::size_t, F1TargetStepOutcome>> executedShots;
        };

        struct F1TargetBnbState
        {
            const UnifiedTeamEvaluator & self;
            std::span<const FwdUnitEntry> shooters;
            const FwdUnitEntry & defender;
            std::span<const F1ArcCandidate * const> arcs;
            int horizon{DEFAULT_ECONOMIC_RELEVANCE_HORIZON};
            MilliFunds maxTargetProfit{0};
            std::int64_t * workLeft{nullptr};
            std::vector<std::size_t> order;
            std::vector<MilliFunds> zeroDefUb;
            std::vector<std::uint8_t> used;
            std::vector<std::pair<std::size_t, F1TargetStepOutcome>> curSeq;
            std::vector<std::pair<std::size_t, F1TargetStepOutcome>> bestSeq;
            MilliFunds bestProfit{0};
            double bestRemHp{0.0};

            void dfs(double curHp, MilliFunds curProfit, MilliFunds remZeroDefUb)
            {
                if (curProfit > bestProfit || (curProfit == bestProfit && curHp < bestRemHp))
                {
                    bestProfit = curProfit;
                    bestRemHp = curHp;
                    bestSeq = curSeq;
                }
                if (curHp <= 0.0 ||
                    (!self.m_disableF1Pruning && std::min(maxTargetProfit, curProfit + remZeroDefUb) <= bestProfit))
                    return;
                if (workLeft != nullptr)
                {
                    if (*workLeft <= 0)
                        return;
                    --(*workLeft);
                }
                for (std::size_t idx = 0; idx < order.size(); ++idx)
                {
                    if (used[idx] != 0)
                        continue;
                    const std::size_t j = order[idx];
                    const auto * a = arcs[j];
                    const F1TargetStepOutcome st = evalF1ShotAtHp(self, shooters[a->shooterIdx], defender, *a, curHp, horizon);
                    if (st.profit <= 0)
                        continue;
                    used[idx] = 1;
                    curSeq.emplace_back(j, st);
                    dfs(st.nextDefHp, curProfit + st.profit, remZeroDefUb - zeroDefUb[idx]);
                    curSeq.pop_back();
                    used[idx] = 0;
                    if (workLeft != nullptr && *workLeft <= 0)
                        break;
                }
            }
        };

        template <bool Reconstruct>
        static F1TargetEvalResult solveF1TargetSubset(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> shooters,
            const FwdUnitEntry & defender,
            std::span<const F1ArcCandidate * const> arcs,
            int horizon,
            std::int64_t * workLeft)
        {
            F1TargetEvalResult res;
            if (arcs.empty())
                return res;
            res.remDefHp = arcs.front()->dDefHp;
            const std::size_t p = arcs.size();
            if (p == 1)
            {
                const auto * a = arcs[0];
                res.profit = a->singleShotProfit;
                res.remDefHp = engineHpAfterReply(a->dDefHp, a->shotHit);
                if constexpr (Reconstruct)
                    res.executedShots.push_back({a->shooterIdx, {a->singleShotProfit, res.remDefHp, a->sAfterSame, a->shotHit}});
                return res;
            }
            const MilliFunds dLiveCap = combatCapitalLoss(defender.cost, defender.hp, 0.0);
            const MilliFunds maxTargetProfit = (dLiveCap * (horizon - 1)) / horizon;
            if (p <= LETHAL_DP_MAX_ARC)
            {
                const std::size_t maskCount = std::size_t{1} << p;
                struct DpEntry
                {
                    MilliFunds profit{-1};
                    double remHp{0.0};
                    std::size_t prevMask{0};
                    std::size_t lastIdx{0};
                    F1TargetStepOutcome stepOut{};
                };
                std::array<DpEntry, std::size_t{1} << LETHAL_DP_MAX_ARC> dp{};
                dp[0].profit = 0;
                dp[0].remHp = arcs[0]->dDefHp;
                std::size_t bestMask = 0;
                MilliFunds bestProfit = 0;
                double bestRemHp = arcs[0]->dDefHp;
                for (std::size_t mask = 0; mask < maskCount; ++mask)
                {
                    if (dp[mask].profit < 0)
                        continue;
                    if (dp[mask].profit > bestProfit ||
                        (dp[mask].profit == bestProfit && dp[mask].remHp < bestRemHp))
                    {
                        bestProfit = dp[mask].profit;
                        bestRemHp = dp[mask].remHp;
                        bestMask = mask;
                    }
                    // Lethal stop: once defender is at 0 HP no subsequent shot adds profit.
                    if (dp[mask].remHp <= 0.0)
                        continue;
                    for (std::size_t j = 0; j < p; ++j)
                    {
                        if ((mask & (std::size_t{1} << j)) != 0)
                            continue;
                        const std::size_t nMask = mask | (std::size_t{1} << j);
                        const auto * a = arcs[j];
                        const F1TargetStepOutcome st =
                            evalF1ShotAtHp(self, shooters[a->shooterIdx], defender, *a, dp[mask].remHp, horizon);
                        if (st.profit <= 0)
                            continue;
                        const MilliFunds nProf = dp[mask].profit + st.profit;
                        if (nProf > dp[nMask].profit ||
                            (nProf == dp[nMask].profit && st.nextDefHp < dp[nMask].remHp))
                        {
                            dp[nMask].profit = nProf;
                            dp[nMask].remHp = st.nextDefHp;
                            if constexpr (Reconstruct)
                            {
                                dp[nMask].prevMask = mask;
                                dp[nMask].lastIdx = j;
                                dp[nMask].stepOut = st;
                            }
                        }
                    }
                }
                res.profit = std::min(bestProfit, maxTargetProfit);
                res.remDefHp = bestRemHp;
                if constexpr (Reconstruct)
                {
                    std::vector<std::pair<std::size_t, F1TargetStepOutcome>> rev;
                    for (std::size_t m = bestMask; m != 0; m = dp[m].prevMask)
                    {
                        if (dp[m].stepOut.profit > 0)
                            rev.push_back({arcs[dp[m].lastIdx]->shooterIdx, dp[m].stepOut});
                    }
                    res.executedShots.assign(rev.rbegin(), rev.rend());
                    MilliFunds remTargetCap = res.profit;
                    for (auto & [sIdx, step] : res.executedShots)
                    {
                        (void)sIdx;
                        const MilliFunds booked = std::min(step.profit, remTargetCap);
                        step.profit = booked;
                        remTargetCap -= booked;
                    }
                }
                return res;
            }

            F1TargetBnbState bnb{self, shooters, defender, arcs, horizon, maxTargetProfit, workLeft};
            bnb.order.resize(p);
            std::iota(bnb.order.begin(), bnb.order.end(), std::size_t{0});
            std::stable_sort(bnb.order.begin(), bnb.order.end(), [&](std::size_t a, std::size_t b) {
                return arcs[a]->singleShotProfit > arcs[b]->singleShotProfit;
            });
            bnb.zeroDefUb.resize(p);
            MilliFunds totalZeroDefUb = 0;
            for (std::size_t idx = 0; idx < p; ++idx)
            {
                const auto * a = arcs[bnb.order[idx]];
                const double rawMax = std::max(
                    terrainReducedDamage(a->dDef, a->baseDmg, shooters[a->shooterIdx].hp, 1),
                    terrainReducedDamage(a->dDef, a->baseDmg, shooters[a->shooterIdx].hp, UNIT_HP_STEPS));
                const double hitMax = engineShotDamage(rawMax);
                const MilliFunds capLoss = combatCapitalLoss(
                    defender.cost, UNIFIED_HP_STEPS_DOUBLE, engineHpAfterReply(UNIFIED_HP_STEPS_DOUBLE, hitMax));
                const MilliFunds ub = (capLoss * (horizon - 1)) / horizon + 1;
                bnb.zeroDefUb[idx] = ub;
                totalZeroDefUb += ub;
            }
            bnb.used.assign(p, 0);
            bnb.bestRemHp = arcs[0]->dDefHp;
            double seedHp = arcs[0]->dDefHp;
            MilliFunds seedProfit = 0;
            for (std::size_t idx = 0; idx < p && seedHp > 0.0; ++idx)
            {
                const auto * a = arcs[bnb.order[idx]];
                const F1TargetStepOutcome st = evalF1ShotAtHp(self, shooters[a->shooterIdx], defender, *a, seedHp, horizon);
                if (st.profit > 0)
                {
                    seedProfit += st.profit;
                    seedHp = st.nextDefHp;
                    bnb.bestSeq.emplace_back(bnb.order[idx], st);
                }
            }
            bnb.bestProfit = seedProfit;
            bnb.bestRemHp = seedHp;
            if (bnb.bestProfit < maxTargetProfit)
                bnb.dfs(arcs[0]->dDefHp, 0, totalZeroDefUb);

            res.profit = std::min(bnb.bestProfit, maxTargetProfit);
            res.remDefHp = bnb.bestRemHp;
            if constexpr (Reconstruct)
            {
                res.executedShots.reserve(bnb.bestSeq.size());
                MilliFunds remTargetCap = res.profit;
                for (const auto & [j, st] : bnb.bestSeq)
                {
                    F1TargetStepOutcome clamped = st;
                    clamped.profit = std::min(clamped.profit, remTargetCap);
                    remTargetCap -= clamped.profit;
                    res.executedShots.emplace_back(arcs[j]->shooterIdx, clamped);
                }
            }
            return res;
        }

        struct F1ComponentArc
        {
            const F1ArcCandidate * arc{nullptr};
            std::size_t lt{0};
            MilliFunds zeroDefUb{0};
        };

        static MilliFunds computeArcZeroDefProfitUb(
            const FwdUnitEntry & s, const FwdUnitEntry & d, const F1ArcCandidate & a, int horizon)
        {
            if (horizon <= 1)
                return 0;
            const double rawMax = std::max(
                terrainReducedDamage(a.dDef, a.baseDmg, s.hp, 1),
                terrainReducedDamage(a.dDef, a.baseDmg, s.hp, UNIT_HP_STEPS));
            const double hitMax = engineShotDamage(rawMax);
            const MilliFunds capLoss = combatCapitalLoss(
                d.cost, UNIFIED_HP_STEPS_DOUBLE, engineHpAfterReply(UNIFIED_HP_STEPS_DOUBLE, hitMax));
            return (capLoss * (horizon - 1)) / horizon + 1;
        }

        struct F1ComponentSolver
        {
            static constexpr MilliFunds PRUNED_MARGIN_SENTINEL = std::numeric_limits<MilliFunds>::min() / 2;
            const UnifiedTeamEvaluator & self;
            std::span<const FwdUnitEntry> shooters;
            std::span<const FwdUnitEntry> defenders;
            int horizon{DEFAULT_ECONOMIC_RELEVANCE_HORIZON};
            std::size_t k{0};
            std::size_t m{0};
            std::vector<std::size_t> compShooters;
            std::vector<std::size_t> compTargets;
            std::vector<std::size_t> globalToLocalShooter;
            std::vector<MilliFunds> laterFloor;
            std::vector<MilliFunds> maxTargetProfit;
            std::vector<std::vector<F1ComponentArc>> shooterArcs;
            std::vector<std::size_t> firstShooterForTarget;
            std::vector<std::size_t> lastShooterForTarget;
            std::vector<MilliFunds> suffixShooterUB;
            std::vector<MilliFunds> suffixZeroDefShooterUB;
            std::vector<MilliFunds> suffixTargetZeroDef;

            std::vector<int> curChoice;
            std::vector<int> bestChoice;
            MilliFunds bestMargin{0};
            std::vector<std::vector<const F1ArcCandidate *>> assignedArcs;
            std::vector<MilliFunds> curTargetProfit;
            std::vector<MilliFunds> assignedZeroDefSum;
            std::size_t bitWords{1};
            std::vector<std::uint64_t> scratchTargetKey;
            std::vector<std::uint64_t> scratchFrontierKey;
            ArenaKeyMap<MilliFunds> targetProfitCache;
            struct FrontierMemoEntry
            {
                MilliFunds suffixGain{0};
                std::vector<int> suffixChoices;
            };
            ArenaKeyMap<FrontierMemoEntry> frontierMemo;
            std::vector<std::vector<int>> depthChildSuffix;
            std::vector<std::vector<int>> depthWaitSuffix;
            std::vector<std::vector<int>> depthBestSuffix;
            bool workExhausted{false};

            void initBuffers()
            {
                bitWords = std::max<std::size_t>(1, (k + TeamValueDetail::TEAM_BITS_PER_WORD - 1) / TeamValueDetail::TEAM_BITS_PER_WORD);
                scratchTargetKey.reserve(1 + bitWords);
                scratchFrontierKey.reserve(1 + m * (1 + bitWords));
                depthChildSuffix.resize(k + 1);
                depthWaitSuffix.resize(k + 1);
                depthBestSuffix.resize(k + 1);
                for (std::size_t d = 0; d <= k; ++d)
                {
                    depthChildSuffix[d].reserve(k - d);
                    depthWaitSuffix[d].reserve(k - d);
                    depthBestSuffix[d].reserve(k - d);
                }
            }

            MilliFunds evalAssignedTarget(std::size_t lt)
            {
                const auto & arcs = assignedArcs[lt];
                if (arcs.empty())
                    return 0;
                if (arcs.size() == 1)
                    return arcs[0]->singleShotProfit;
                scratchTargetKey.assign(1 + bitWords, 0);
                scratchTargetKey[0] = static_cast<std::uint64_t>(lt);
                for (const auto * a : arcs)
                {
                    const std::size_t ls = globalToLocalShooter[a->shooterIdx];
                    scratchTargetKey[1 + (ls >> WORD_BITS_SHIFT)] |=
                        (std::uint64_t{1} << (ls & WORD_BITS_MASK));
                }
                if (const auto * cached = targetProfitCache.find(scratchTargetKey))
                    return *cached;
                const MilliFunds profit = solveF1TargetSubset<false>(
                    self, shooters, defenders[compTargets[lt]], arcs, horizon, &self.m_work).profit;
                if (self.m_work > 0)
                    targetProfitCache.emplace(scratchTargetKey, profit);
                else
                    workExhausted = true;
                return profit;
            }

            void buildGreedyIncumbent()
            {
                struct GreedyCand
                {
                    std::size_t ls{0};
                    std::size_t lt{0};
                    const F1ArcCandidate * arc{nullptr};
                    MilliFunds margin{0};
                };
                std::vector<GreedyCand> list;
                for (std::size_t ls = 0; ls < k; ++ls)
                {
                    for (const auto & item : shooterArcs[ls])
                        list.push_back({ls, item.lt, item.arc, item.arc->singleShotProfit - laterFloor[ls]});
                }
                std::stable_sort(list.begin(), list.end(), [](const GreedyCand & a, const GreedyCand & b) {
                    if (a.margin != b.margin)
                        return a.margin > b.margin;
                    return std::tuple{a.ls, a.lt} < std::tuple{b.ls, b.lt};
                });
                std::vector<std::uint8_t> usedS(k, 0);
                std::vector<std::vector<const F1ArcCandidate *>> gArcs(m);
                std::vector<MilliFunds> gProf(m, 0);
                std::vector<int> gChoice(k, -1);
                MilliFunds gLater = 0;
                for (const auto & item : list)
                {
                    if (item.margin <= 0 || usedS[item.ls] != 0)
                        continue;
                    if (gProf[item.lt] >= maxTargetProfit[item.lt])
                        continue;
                    gArcs[item.lt].push_back(item.arc);
                    if (item.arc->consumesMeleeSlot && !canAssignMeleeSquares(gArcs[item.lt]))
                    {
                        gArcs[item.lt].pop_back();
                        continue;
                    }
                    const MilliFunds trialProf = solveF1TargetSubset<false>(
                        self, shooters, defenders[compTargets[item.lt]], gArcs[item.lt], horizon, &self.m_work).profit;
                    if (trialProf - gProf[item.lt] > laterFloor[item.ls])
                    {
                        usedS[item.ls] = 1;
                        gChoice[item.ls] = static_cast<int>(item.lt);
                        gProf[item.lt] = trialProf;
                        gLater += laterFloor[item.ls];
                    }
                    else
                    {
                        gArcs[item.lt].pop_back();
                    }
                }
                MilliFunds gTotal = -gLater;
                for (std::size_t lt = 0; lt < m; ++lt)
                    gTotal += gProf[lt];
                if (gTotal > bestMargin)
                {
                    bestMargin = gTotal;
                    bestChoice = std::move(gChoice);
                }
            }

            void buildFrontierKey(std::size_t ls)
            {
                const std::size_t prefixWords =
                    std::max<std::size_t>(1, (ls + TeamValueDetail::TEAM_BITS_PER_WORD - 1) / TeamValueDetail::TEAM_BITS_PER_WORD);
                scratchFrontierKey.clear();
                scratchFrontierKey.push_back(static_cast<std::uint64_t>(ls));
                for (std::size_t lt = 0; lt < m; ++lt)
                {
                    if (firstShooterForTarget[lt] < ls && ls <= lastShooterForTarget[lt] && !assignedArcs[lt].empty())
                    {
                        scratchFrontierKey.push_back(static_cast<std::uint64_t>(lt));
                        const std::size_t base = scratchFrontierKey.size();
                        scratchFrontierKey.resize(base + prefixWords, 0);
                        for (const auto * a : assignedArcs[lt])
                        {
                            const std::size_t prev = globalToLocalShooter[a->shooterIdx];
                            if (prev < ls)
                            {
                                scratchFrontierKey[base + (prev >> WORD_BITS_SHIFT)] |=
                                    (std::uint64_t{1} << (prev & WORD_BITS_MASK));
                            }
                        }
                    }
                }
            }

            MilliFunds search(std::size_t ls, MilliFunds curLaterLoss, bool & prunedAnyOut, std::vector<int> * bestSuffixOut)
            {
                if (ls == k)
                {
                    MilliFunds total = -curLaterLoss;
                    for (std::size_t lt = 0; lt < m; ++lt)
                        total += curTargetProfit[lt];
                    if (total > bestMargin)
                    {
                        bestMargin = total;
                        bestChoice = curChoice;
                    }
                    if (bestSuffixOut != nullptr)
                        bestSuffixOut->clear();
                    return total;
                }
                if (self.m_work <= 0)
                {
                    prunedAnyOut = true;
                    return PRUNED_MARGIN_SENTINEL;
                }
                --self.m_work;

                MilliFunds openProfitSum = 0;
                MilliFunds closedProfitSum = 0;
                MilliFunds remTargetCap = 0;
                MilliFunds openZeroDefTargetUb = 0;
                MilliFunds openAssignedZeroDefSum = 0;
                const std::size_t remRowBase = ls * m;
                for (std::size_t lt = 0; lt < m; ++lt)
                {
                    if (lastShooterForTarget[lt] < ls)
                    {
                        closedProfitSum += curTargetProfit[lt];
                    }
                    else
                    {
                        openProfitSum += curTargetProfit[lt];
                        remTargetCap += std::max<MilliFunds>(0, maxTargetProfit[lt] - curTargetProfit[lt]);
                        openAssignedZeroDefSum += std::min(maxTargetProfit[lt], assignedZeroDefSum[lt]);
                        openZeroDefTargetUb += std::min(
                            maxTargetProfit[lt], assignedZeroDefSum[lt] + suffixTargetZeroDef[remRowBase + lt]);
                    }
                }
                const MilliFunds curMargin = closedProfitSum + openProfitSum - curLaterLoss;
                const MilliFunds ubBase = curMargin + std::min(suffixShooterUB[ls], remTargetCap);
                const MilliFunds ubZeroTarget = closedProfitSum + openZeroDefTargetUb - curLaterLoss;
                const MilliFunds ubZeroShooter = closedProfitSum + openAssignedZeroDefSum - curLaterLoss + suffixZeroDefShooterUB[ls];
                const MilliFunds ub = std::min({ubBase, ubZeroTarget, ubZeroShooter});
                if (!self.m_disableF1Pruning && ub <= bestMargin)
                {
                    prunedAnyOut = true;
                    return PRUNED_MARGIN_SENTINEL;
                }

                buildFrontierKey(ls);
                if (const auto * memo = frontierMemo.find(scratchFrontierKey))
                {
                    const MilliFunds memoTotal = closedProfitSum - curLaterLoss + memo->suffixGain;
                    if (memoTotal > bestMargin)
                    {
                        bestMargin = memoTotal;
                        bestChoice = curChoice;
                        for (std::size_t idx = 0; idx < memo->suffixChoices.size() && ls + idx < k; ++idx)
                            bestChoice[ls + idx] = memo->suffixChoices[idx];
                    }
                    if (bestSuffixOut != nullptr)
                        *bestSuffixOut = memo->suffixChoices;
                    return memoTotal;
                }

                bool subPruned = false;
                MilliFunds bestSubtree = PRUNED_MARGIN_SENTINEL;
                auto & bestSubSuffix = depthBestSuffix[ls];
                bestSubSuffix.clear();

                for (const auto & item : shooterArcs[ls])
                {
                    const std::size_t lt = item.lt;
                    const auto * a = item.arc;
                    const MilliFunds prevTProf = curTargetProfit[lt];
                    if (prevTProf >= maxTargetProfit[lt])
                        continue;
                    assignedArcs[lt].push_back(a);
                    if (a->consumesMeleeSlot && !canAssignMeleeSquares(assignedArcs[lt]))
                    {
                        assignedArcs[lt].pop_back();
                        continue;
                    }
                    curTargetProfit[lt] = evalAssignedTarget(lt);
                    assignedZeroDefSum[lt] += item.zeroDefUb;
                    curChoice[ls] = static_cast<int>(lt);
                    auto & childSuffix = depthChildSuffix[ls];
                    childSuffix.clear();
                    const MilliFunds childVal = search(
                        ls + 1, curLaterLoss + laterFloor[ls], subPruned, &childSuffix);
                    if (childVal > bestSubtree)
                    {
                        bestSubtree = childVal;
                        bestSubSuffix.clear();
                        bestSubSuffix.push_back(static_cast<int>(lt));
                        bestSubSuffix.insert(bestSubSuffix.end(), childSuffix.begin(), childSuffix.end());
                    }
                    curChoice[ls] = -1;
                    assignedZeroDefSum[lt] -= item.zeroDefUb;
                    curTargetProfit[lt] = prevTProf;
                    assignedArcs[lt].pop_back();
                }

                curChoice[ls] = -1;
                auto & waitSuffix = depthWaitSuffix[ls];
                waitSuffix.clear();
                const MilliFunds waitVal = search(ls + 1, curLaterLoss, subPruned, &waitSuffix);
                if (waitVal > bestSubtree)
                {
                    bestSubtree = waitVal;
                    bestSubSuffix.clear();
                    bestSubSuffix.push_back(-1);
                    bestSubSuffix.insert(bestSubSuffix.end(), waitSuffix.begin(), waitSuffix.end());
                }

                if (bestSuffixOut != nullptr)
                    *bestSuffixOut = bestSubSuffix;

                if (subPruned || workExhausted || self.m_work <= 0)
                {
                    prunedAnyOut = true;
                }
                else
                {
                    buildFrontierKey(ls);
                    frontierMemo.emplace(
                        scratchFrontierKey,
                        FrontierMemoEntry{bestSubtree - (closedProfitSum - curLaterLoss), bestSubSuffix});
                }

                return bestSubtree;
            }
        };

        struct F1CompGroup
        {
            std::vector<std::size_t> shooterIndices;
            std::vector<std::size_t> targetIndices;
            int minKi{std::numeric_limits<int>::max()};
        };

        static void buildF1ArcsAndFloors(
            const UnifiedTeamEvaluator & self,
            int horizon,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            const std::vector<int> & defKiGrid,
            std::vector<F1ArcCandidate> & f1ArcsOut,
            std::vector<MilliFunds> & laterFloorByShooterOut,
            std::vector<std::int32_t> & bestTurnOut)
        {
            const std::size_t sCount = shooters.size();
            const std::size_t dCount = defenders.size();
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

            // Fast O(1)-per-pair F1 feasibility pre-check skips ft>=2 floor/pullback work when no F1 arc can exist.
            bool anyPossibleF1 = false;
            for (std::size_t si = 0; si < sCount && !anyPossibleF1; ++si)
            {
                const auto & s = shooters[si];
                if (!s.hasWeapons || s.usedInF1Ret || s.readyTurn > 1 || s.hp <= 0.0)
                    continue;
                for (std::size_t di = 0; di < dCount; ++di)
                {
                    if (defVisible[di] == 0)
                        continue;
                    const auto & d = defenders[di];
                    if (d.hp <= 0.0 || d.cost <= 0 || self.maxWeaponBaseDamage(s.ki, d.ki, s.minR) <= 0.0)
                        continue;
                    const int mc = self.attackRingPathCost(s.ki, s.pos, d.pos, s.minR, s.maxR);
                    const bool hitsT1 = s.canMoveAndFire
                        ? (mc == 0 || (s.move > 0 && mc <= s.move))
                        : (mc == 0 && !s.mustVacateProp);
                    if (hitsT1)
                    {
                        anyPossibleF1 = true;
                        break;
                    }
                }
            }
            if (!anyPossibleF1)
            {
                laterFloorByShooterOut.assign(sCount, 0);
                return;
            }

            std::vector<std::tuple<std::size_t, std::size_t, MilliFunds>> laterDirectProfits;
            std::vector<std::uint8_t> targetHasF1Attacker(dCount, 0);
            std::vector<std::uint8_t> allyMatchedWingman(sCount, 0);
            std::vector<std::uint8_t> pullbackCoverClaimed(dCount, 0);
            struct PendingF1FloorArc
            {
                std::size_t si{0};
                std::size_t di{0};
                ArcReachTiming timing;
                ArcTradeOutcome trade;
            };
            struct DeferredFloorTiming
            {
                std::size_t si{0};
                std::size_t di{0};
                double baseDmg{0.0};
                ArcReachTiming timing;
            };
            std::vector<DeferredFloorTiming> deferredFloorTimings;
            std::vector<PendingF1FloorArc> pendingFloorArcs;

            for (std::size_t si = 0; si < sCount; ++si)
            {
                const auto & s = shooters[si];
                if (!s.hasWeapons || s.usedInF1Ret || s.readyTurn >= horizon || s.hp <= 0.0)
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
                    const ArcReachTiming timing = computeArcReachTiming(
                        self, horizon, 0, s, d, defOccGen, defOccGrid, defKiGrid, true);
                    if (!timing.reachable)
                        continue;
                    if (timing.ft > 1 && s.minR > 1)
                        continue;
                    if (timing.ft >= 2)
                    {
                        deferredFloorTimings.push_back(DeferredFloorTiming{si, di, baseDmg, timing});
                        continue;
                    }
                    const ArcTradeOutcome trade = computeArcTrade(
                        self, horizon, shooters, defenders, si, di, s.hp, baseDmg, timing, allyMatchedWingman);
                    if (!trade.valid || (trade.ft > 1 && s.minR > 1))
                        continue;
                    if (trade.ft >= 2)
                    {
                        pendingFloorArcs.push_back(PendingF1FloorArc{si, di, timing, trade});
                        continue;
                    }
                    const MilliFunds dLiveCap = combatCapitalLoss(d.cost, dBaseHp, 0.0);
                    const MilliFunds effNet = std::min(trade.net, dLiveCap);
                    const MilliFunds profit = (effNet * (horizon - trade.ft)) / horizon;
                    if (profit <= 0)
                        continue;
                    targetHasF1Attacker[di] = 1;
                    bestTurnOut[di] = std::min(bestTurnOut[di], 1);
                    f1ArcsOut.push_back(F1ArcCandidate{
                        si, di, timing.mc, timing.stationary, (s.minR == 1 && timing.mc > 0), timing.adjMask,
                        trade.fireDist, baseDmg, trade.dDef, trade.dDefHp, trade.sDef, trade.wingmanPenalty,
                        effNet, profit, trade.hit, trade.sAfterSame});
                }
            }
            // Skip Turn-2+ trade and pullback-cover floor calculation when zero Turn-1 F1 arcs exist.
            if (f1ArcsOut.empty())
            {
                laterFloorByShooterOut.assign(sCount, 0);
                return;
            }
            std::vector<std::uint8_t> shooterHasF1Arc(sCount, 0);
            for (const auto & a : f1ArcsOut)
                shooterHasF1Arc[a.shooterIdx] = 1;
            for (const auto & dt : deferredFloorTimings)
            {
                const auto & s = shooters[dt.si];
                const ArcTradeOutcome trade = computeArcTrade(
                    self, horizon, shooters, defenders, dt.si, dt.di, s.hp, dt.baseDmg, dt.timing, allyMatchedWingman);
                if (trade.valid)
                    pendingFloorArcs.push_back(PendingF1FloorArc{dt.si, dt.di, dt.timing, trade});
            }
            std::stable_sort(pendingFloorArcs.begin(), pendingFloorArcs.end(),
                             [](const PendingF1FloorArc & a, const PendingF1FloorArc & b) {
                                 return std::tuple{a.trade.ft, a.trade.net, a.si, a.di} <
                                     std::tuple{b.trade.ft, b.trade.net, b.si, b.di};
                             });
            std::size_t neededEnd = 0;
            for (std::size_t idx = 0; idx < pendingFloorArcs.size(); ++idx)
            {
                const auto & pa = pendingFloorArcs[idx];
                if (shooterHasF1Arc[pa.si] != 0 && targetHasF1Attacker[pa.di] == 0)
                    neededEnd = idx + 1;
            }
            if (neededEnd == 0)
            {
                laterFloorByShooterOut.assign(sCount, 0);
                return;
            }
            PullbackEscCache f1PullbackEscCache;
            f1PullbackEscCache.init(self, dCount);
            for (std::size_t idx = 0; idx < neededEnd; ++idx)
            {
                const auto & pa = pendingFloorArcs[idx];
                const auto & s = shooters[pa.si];
                const auto & d = defenders[pa.di];
                if (d.move >= s.move)
                {
                    std::size_t covIdx = dCount;
                    if (canPullbackToCover(
                            self, defenders, pa.di, f1PullbackEscCache, defOccGen, defOccGrid, pullbackCoverClaimed,
                            s, d, pa.timing.stationary, pa.trade.sAfterSame, pa.trade.ft, pa.trade.net, covIdx))
                    {
                        if (covIdx < dCount)
                            pullbackCoverClaimed[covIdx] = 1;
                        continue;
                    }
                }
                const MilliFunds dLiveCap = combatCapitalLoss(d.cost, d.hp, 0.0);
                const MilliFunds effNet = std::min(pa.trade.net, dLiveCap);
                const MilliFunds profit = (effNet * (horizon - pa.trade.ft)) / horizon;
                if (profit > 0)
                    laterDirectProfits.emplace_back(pa.si, pa.di, profit);
            }
            laterFloorByShooterOut.assign(sCount, 0);
            for (const auto & [si, di, prof] : laterDirectProfits)
            {
                if (targetHasF1Attacker[di] == 0)
                    laterFloorByShooterOut[si] = std::max(laterFloorByShooterOut[si], prof);
            }
        }

        static std::vector<F1CompGroup> partitionF1Components(
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::span<const F1ArcCandidate> f1Arcs)
        {
            const std::size_t sCount = shooters.size();
            const std::size_t dCount = defenders.size();
            DisjointSet dsu(sCount + dCount);
            std::vector<std::uint8_t> shooterActive(sCount, 0);
            std::vector<std::uint8_t> targetActive(dCount, 0);
            for (const auto & arc : f1Arcs)
            {
                dsu.unite(arc.shooterIdx, sCount + arc.targetIdx);
                shooterActive[arc.shooterIdx] = 1;
                targetActive[arc.targetIdx] = 1;
            }
            std::vector<std::size_t> rootToGroup(sCount + dCount, std::numeric_limits<std::size_t>::max());
            std::vector<F1CompGroup> groups;
            for (std::size_t si = 0; si < sCount; ++si)
            {
                if (shooterActive[si] == 0)
                    continue;
                const std::size_t r = dsu.find(si);
                if (rootToGroup[r] == std::numeric_limits<std::size_t>::max())
                {
                    rootToGroup[r] = groups.size();
                    groups.emplace_back();
                }
                auto & g = groups[rootToGroup[r]];
                g.shooterIndices.push_back(si);
                g.minKi = std::min(g.minKi, shooters[si].ki);
            }
            for (std::size_t di = 0; di < dCount; ++di)
            {
                if (targetActive[di] != 0)
                    groups[rootToGroup[dsu.find(sCount + di)]].targetIndices.push_back(di);
            }
            for (auto & grp : groups)
            {
                std::stable_sort(grp.shooterIndices.begin(), grp.shooterIndices.end(), [&](std::size_t a, std::size_t b) {
                    return shooters[a].ki < shooters[b].ki;
                });
                std::stable_sort(grp.targetIndices.begin(), grp.targetIndices.end(), [&](std::size_t a, std::size_t b) {
                    return defenders[a].ki < defenders[b].ki;
                });
            }
            std::stable_sort(groups.begin(), groups.end(), [](const F1CompGroup & a, const F1CompGroup & b) {
                return a.minKi < b.minKi;
            });
            return groups;
        }

        static void recordF1ChosenShot(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::size_t si,
            std::size_t di,
            const F1ArcCandidate & arc,
            const F1TargetStepOutcome & st,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            std::vector<TilePoint> & claimedSquares,
            F1SideSolveResult & result)
        {
            const auto & s = shooters[si];
            TilePoint fireSq = s.pos;
            if (!arc.stationary && s.minR == 1)
            {
                fireSq = pickF1MeleeSquare(
                    self, s, defenders[di], arc.adjMask, defOccGen, defOccGrid, claimedSquares);
                if (fireSq != s.pos)
                    claimedSquares.push_back(fireSq);
            }
            result.totalProfit += st.profit;
            result.leftProfit[si] += st.profit;
            result.rightProfit[di] += st.profit;
            result.shooterUsed[si] = 1;
            result.shooterNextPos[si] = fireSq;
            result.shooterPostHp[si] = st.shooterAfterHp;
            result.shooterDiedCounter[si] = st.shooterAfterHp <= 0.0 ? 1 : 0;
            result.primaryTarget[si] = static_cast<int>(di);
            result.hitsOnDefender[di].push_back(st.hit);
        }

        static void solveF1MultiComponent(
            const UnifiedTeamEvaluator & self,
            int horizon,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            const F1CompGroup & grp,
            std::span<const std::vector<const F1ArcCandidate *>> arcsByGlobalShooter,
            std::span<const int> targetShooterDeg,
            std::span<const MilliFunds> laterFloorByShooter,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            std::vector<TilePoint> & claimedSquares,
            F1SideSolveResult & result)
        {
            const std::size_t gk = grp.shooterIndices.size();
            const std::size_t gm = grp.targetIndices.size();
            const std::size_t sCount = shooters.size();
            const std::size_t dCount = defenders.size();

            // Order shooters via BFS from canonical min-ki shooter to keep active-target frontier narrow.
            std::vector<std::size_t> orderedShooters;
            orderedShooters.reserve(gk);
            std::vector<std::uint8_t> visitedS(sCount, 0);
            std::vector<std::uint8_t> visitedD(dCount, 0);
            std::queue<std::size_t> bfsQ;
            bfsQ.push(grp.shooterIndices[0]);
            visitedS[grp.shooterIndices[0]] = 1;
            while (!bfsQ.empty())
            {
                const std::size_t u = bfsQ.front();
                bfsQ.pop();
                orderedShooters.push_back(u);
                for (const auto * a : arcsByGlobalShooter[u])
                {
                    if (visitedD[a->targetIdx] != 0)
                        continue;
                    visitedD[a->targetIdx] = 1;
                    for (const std::size_t nxtS : grp.shooterIndices)
                    {
                        if (visitedS[nxtS] != 0)
                            continue;
                        for (const auto * na : arcsByGlobalShooter[nxtS])
                        {
                            if (na->targetIdx == a->targetIdx)
                            {
                                visitedS[nxtS] = 1;
                                bfsQ.push(nxtS);
                                break;
                            }
                        }
                    }
                }
            }
            for (const std::size_t si : grp.shooterIndices)
            {
                if (visitedS[si] == 0)
                    orderedShooters.push_back(si);
            }

            F1ComponentSolver solver{self, shooters, defenders, horizon, gk, gm, orderedShooters, grp.targetIndices};
            solver.globalToLocalShooter.assign(sCount, gk);
            for (std::size_t ls = 0; ls < gk; ++ls)
                solver.globalToLocalShooter[orderedShooters[ls]] = ls;
            std::vector<std::size_t> globalToLocalTarget(dCount, gm);
            solver.maxTargetProfit.resize(gm);
            for (std::size_t lt = 0; lt < gm; ++lt)
            {
                const std::size_t di = grp.targetIndices[lt];
                globalToLocalTarget[di] = lt;
                const MilliFunds dLiveCap = combatCapitalLoss(defenders[di].cost, defenders[di].hp, 0.0);
                solver.maxTargetProfit[lt] = (dLiveCap * (horizon - 1)) / horizon;
            }
            solver.laterFloor.resize(gk);
            solver.shooterArcs.resize(gk);
            solver.firstShooterForTarget.assign(gm, gk);
            solver.lastShooterForTarget.assign(gm, 0);
            std::vector<MilliFunds> shooterUB(gk, 0);
            std::vector<MilliFunds> shooterZeroDefUB(gk, 0);
            for (std::size_t ls = 0; ls < gk; ++ls)
            {
                const std::size_t si = orderedShooters[ls];
                solver.laterFloor[ls] = laterFloorByShooter[si];
                const F1ArcCandidate * bestPrivate = nullptr;
                for (const auto * a : arcsByGlobalShooter[si])
                {
                    const std::size_t lt = globalToLocalTarget[a->targetIdx];
                    const MilliFunds arcZdUb = lt < gm
                        ? std::min(solver.maxTargetProfit[lt],
                                   computeArcZeroDefProfitUb(shooters[si], defenders[a->targetIdx], *a, horizon))
                        : 0;
                    if (lt < gm)
                    {
                        shooterUB[ls] = std::max(
                            shooterUB[ls],
                            std::max<MilliFunds>(0, solver.maxTargetProfit[lt] - solver.laterFloor[ls]));
                        shooterZeroDefUB[ls] = std::max(
                            shooterZeroDefUB[ls],
                            std::max<MilliFunds>(0, arcZdUb - solver.laterFloor[ls]));
                    }
                    if (targetShooterDeg[a->targetIdx] == 1)
                    {
                        if (bestPrivate == nullptr || a->singleShotProfit > bestPrivate->singleShotProfit)
                            bestPrivate = a;
                    }
                    else if (lt < gm)
                    {
                        solver.shooterArcs[ls].push_back({a, lt, arcZdUb});
                    }
                }
                if (bestPrivate != nullptr && globalToLocalTarget[bestPrivate->targetIdx] < gm)
                {
                    const std::size_t pLt = globalToLocalTarget[bestPrivate->targetIdx];
                    const MilliFunds pZdUb = std::min(
                        solver.maxTargetProfit[pLt],
                        computeArcZeroDefProfitUb(shooters[si], defenders[bestPrivate->targetIdx], *bestPrivate, horizon));
                    solver.shooterArcs[ls].push_back({bestPrivate, pLt, pZdUb});
                }
                std::stable_sort(solver.shooterArcs[ls].begin(), solver.shooterArcs[ls].end(),
                    [&](const F1ComponentArc & a, const F1ComponentArc & b) {
                        if (a.arc->singleShotProfit != b.arc->singleShotProfit)
                            return a.arc->singleShotProfit > b.arc->singleShotProfit;
                        return defenders[a.arc->targetIdx].ki < defenders[b.arc->targetIdx].ki;
                    });
                for (const auto & item : solver.shooterArcs[ls])
                {
                    solver.firstShooterForTarget[item.lt] = std::min(solver.firstShooterForTarget[item.lt], ls);
                    solver.lastShooterForTarget[item.lt] = std::max(solver.lastShooterForTarget[item.lt], ls);
                }
            }
            solver.suffixShooterUB.assign(gk + 1, 0);
            solver.suffixZeroDefShooterUB.assign(gk + 1, 0);
            solver.suffixTargetZeroDef.assign((gk + 1) * gm, 0);
            for (std::size_t ls = gk; ls-- > 0;)
            {
                solver.suffixShooterUB[ls] = solver.suffixShooterUB[ls + 1] + shooterUB[ls];
                solver.suffixZeroDefShooterUB[ls] = solver.suffixZeroDefShooterUB[ls + 1] + shooterZeroDefUB[ls];
                for (std::size_t lt = 0; lt < gm; ++lt)
                    solver.suffixTargetZeroDef[ls * gm + lt] = solver.suffixTargetZeroDef[(ls + 1) * gm + lt];
                for (const auto & item : solver.shooterArcs[ls])
                    solver.suffixTargetZeroDef[ls * gm + item.lt] += item.zeroDefUb;
            }
            solver.curChoice.assign(gk, -1);
            solver.bestChoice.assign(gk, -1);
            solver.assignedArcs.resize(gm);
            solver.curTargetProfit.assign(gm, 0);
            solver.assignedZeroDefSum.assign(gm, 0);
            using FwdMemo = UnifiedTeamEvaluator::ForwardCombatMemoState;
            const FwdMemo * masterFwd =
                (self.m_isWorkerClone && self.m_masterOwner != nullptr && self.m_masterOwner->m_fast)
                    ? self.m_masterOwner->m_fast->forwardMemo.get()
                    : nullptr;
            FwdMemo * localFwd = self.m_fast ? self.m_fast->forwardMemo.get() : nullptr;
            FwdMemo::F1GroupKey gKey;
            bool f1GroupHit = false;
            if (masterFwd != nullptr || localFwd != nullptr)
            {
                gKey.horizon = horizon;
                gKey.shooters.reserve(gk);
                gKey.defenders.reserve(gm);
                gKey.laterFloor = solver.laterFloor;
                std::size_t gh = static_cast<std::size_t>(horizon);
                for (std::size_t ls = 0; ls < gk; ++ls)
                {
                    gKey.shooters.push_back(FwdMemo::makeUnitKey(shooters[orderedShooters[ls]]));
                    gh = FwdMemo::hashUnitKey(gh, gKey.shooters.back());
                    gh = hashCombine(gh, static_cast<std::size_t>(solver.laterFloor[ls]));
                }
                for (std::size_t lt = 0; lt < gm; ++lt)
                {
                    gKey.defenders.push_back(FwdMemo::makeUnitKey(defenders[grp.targetIndices[lt]]));
                    gh = FwdMemo::hashUnitKey(gh, gKey.defenders.back());
                }
                for (std::size_t ls = 0; ls < gk; ++ls)
                {
                    for (const auto & item : solver.shooterArcs[ls])
                    {
                        const auto & a = *item.arc;
                        gKey.arcs.push_back({
                            ls, item.lt, a.mc, a.stationary, a.consumesMeleeSlot, a.adjMask,
                            a.fireDist, FwdMemo::doubleBits(a.baseDmg), a.dDef, FwdMemo::doubleBits(a.dDefHp),
                            a.sDef, a.wingmanPenalty, a.singleShotNet, a.singleShotProfit,
                            FwdMemo::doubleBits(a.shotHit), FwdMemo::doubleBits(a.sAfterSame)});
                        gh = hashCombine(gh, ls);
                        gh = hashCombine(gh, item.lt);
                        gh = hashCombine(gh, static_cast<std::size_t>(a.singleShotProfit));
                        gh = hashCombine(gh, static_cast<std::size_t>(a.adjMask));
                    }
                }
                gKey.hash = gh;
                const FwdMemo::F1GroupVal * hitVal = nullptr;
                if (masterFwd != nullptr)
                {
                    if (const auto it = masterFwd->f1GroupCache.find(gKey); it != masterFwd->f1GroupCache.end())
                        hitVal = &it->second;
                }
                if (hitVal == nullptr && localFwd != nullptr)
                {
                    if (const auto it = localFwd->f1GroupCache.find(gKey); it != localFwd->f1GroupCache.end())
                        hitVal = &it->second;
                }
                if (hitVal != nullptr && self.m_work > hitVal->workSpent)
                {
                    self.m_work -= hitVal->workSpent;
                    solver.bestChoice = hitVal->bestChoice;
                    f1GroupHit = true;
                }
            }
            if (!f1GroupHit)
            {
                const std::int64_t f1WorkBefore = self.m_work;
                solver.initBuffers();
                solver.buildGreedyIncumbent();
                bool dummyPruned = false;
                (void)solver.search(0, 0, dummyPruned, nullptr);
                if (!solver.workExhausted && self.m_work > 0 && !self.m_workerNeedsMainThread && localFwd != nullptr)
                {
                    if (self.m_isWorkerClone && localFwd->f1GroupCache.size() >= WORKER_FWD_CACHE_MAX_ENTRIES)
                        localFwd->f1GroupCache.clear();
                    FwdMemo::F1GroupVal gVal{solver.bestChoice, f1WorkBefore - self.m_work};
                    if (self.m_isWorkerClone)
                        localFwd->deltaF1Group.emplace_back(gKey, gVal);
                    localFwd->f1GroupCache.try_emplace(std::move(gKey), std::move(gVal));
                }
            }

            std::vector<std::vector<const F1ArcCandidate *>> chosenByTarget(gm);
            for (std::size_t ls = 0; ls < gk; ++ls)
            {
                const int lt = solver.bestChoice[ls];
                if (lt < 0 || static_cast<std::size_t>(lt) >= gm)
                    continue;
                for (const auto & item : solver.shooterArcs[ls])
                {
                    if (item.lt == static_cast<std::size_t>(lt))
                    {
                        chosenByTarget[item.lt].push_back(item.arc);
                        break;
                    }
                }
            }
            for (std::size_t lt = 0; lt < gm; ++lt)
            {
                if (chosenByTarget[lt].empty())
                    continue;
                const std::size_t di = grp.targetIndices[lt];
                const F1TargetEvalResult tRes = solveF1TargetSubset<true>(
                    self, shooters, defenders[di], chosenByTarget[lt], horizon, nullptr);
                for (const auto & [sIdx, st] : tRes.executedShots)
                {
                    if (st.profit <= 0)
                        continue;
                    const F1ArcCandidate * usedArc = nullptr;
                    for (const auto * a : chosenByTarget[lt])
                    {
                        if (a->shooterIdx == sIdx)
                        {
                            usedArc = a;
                            break;
                        }
                    }
                    if (usedArc != nullptr)
                    {
                        recordF1ChosenShot(
                            self, shooters, defenders, sIdx, di, *usedArc, st,
                            defOccGen, defOccGrid, claimedSquares, result);
                    }
                }
            }
        }

        static F1SideSolveResult solveSideF1(
            const UnifiedTeamEvaluator & self,
            int horizon,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            const std::vector<int> & defKiGrid,
            std::vector<std::int32_t> & bestTurnOut)
        {
            const std::size_t sCount = shooters.size();
            const std::size_t dCount = defenders.size();
            F1SideSolveResult result;
            result.leftProfit.assign(sCount, 0);
            result.rightProfit.assign(dCount, 0);
            result.shooterUsed.assign(sCount, 0);
            result.shooterNextPos.assign(sCount, INVALID_TILE);
            result.shooterPostHp.resize(sCount);
            result.shooterDiedCounter.assign(sCount, 0);
            result.primaryTarget.assign(sCount, NO_UNIT);
            result.hitsOnDefender.resize(dCount);
            for (std::size_t si = 0; si < sCount; ++si)
                result.shooterPostHp[si] = shooters[si].hp;
            bestTurnOut.assign(dCount, horizon);
            if (sCount == 0 || dCount == 0 || horizon <= 1)
                return result;

            std::vector<F1ArcCandidate> f1Arcs;
            std::vector<MilliFunds> laterFloorByShooter;
            buildF1ArcsAndFloors(
                self, horizon, shooters, defenders, defOccGen, defOccGrid, defKiGrid,
                f1Arcs, laterFloorByShooter, bestTurnOut);
            if (f1Arcs.empty())
                return result;

            // Section 8 POR: partition F1 battle groups via Union-Find and solve in canonical order.
            const std::vector<F1CompGroup> groups = partitionF1Components(shooters, defenders, f1Arcs);
            std::vector<std::vector<const F1ArcCandidate *>> arcsByGlobalShooter(sCount);
            std::vector<int> targetShooterDeg(dCount, 0);
            for (const auto & arc : f1Arcs)
            {
                arcsByGlobalShooter[arc.shooterIdx].push_back(&arc);
                ++targetShooterDeg[arc.targetIdx];
            }
            std::vector<TilePoint> claimedSquares;
            for (const auto & grp : groups)
            {
                if (grp.shooterIndices.size() == 1)
                {
                    const std::size_t si = grp.shooterIndices[0];
                    const F1ArcCandidate * bestArc = nullptr;
                    MilliFunds bestMarg = 0;
                    for (const auto * a : arcsByGlobalShooter[si])
                    {
                        const MilliFunds marg = a->singleShotProfit - laterFloorByShooter[si];
                        if (marg > bestMarg ||
                            (marg == bestMarg && bestArc != nullptr && defenders[a->targetIdx].ki < defenders[bestArc->targetIdx].ki))
                        {
                            bestMarg = marg;
                            bestArc = a;
                        }
                    }
                    if (bestArc != nullptr && bestArc->singleShotProfit > 0)
                    {
                        const std::size_t di = bestArc->targetIdx;
                        const F1TargetStepOutcome singleSt{
                            bestArc->singleShotProfit, engineHpAfterReply(bestArc->dDefHp, bestArc->shotHit),
                            bestArc->sAfterSame, bestArc->shotHit};
                        recordF1ChosenShot(
                            self, shooters, defenders, si, di, *bestArc, singleSt,
                            defOccGen, defOccGrid, claimedSquares, result);
                    }
                    continue;
                }
                solveF1MultiComponent(
                    self, horizon, shooters, defenders, grp, arcsByGlobalShooter, targetShooterDeg,
                    laterFloorByShooter, defOccGen, defOccGrid, claimedSquares, result);
            }
            return result;
        }

        static void applyF1SideOutcomeToEntries(
            const UnifiedTeamEvaluator & self,
            const F1SideSolveResult & ownF1,
            const F1SideSolveResult & oppF1,
            std::vector<FwdUnitEntry> & sideEntries,
            std::uint32_t occGen,
            std::vector<std::uint32_t> & occGenGrid,
            std::vector<int> & occKiGrid)
        {
            for (std::size_t i = 0; i < sideEntries.size(); ++i)
            {
                auto & u = sideEntries[i];
                double hp = ownF1.shooterPostHp[i];
                for (const double hit : oppF1.hitsOnDefender[i])
                    hp = std::max(0.0, engineHpAfterReply(hp, hit));
                u.hp = hp;
                if (ownF1.shooterUsed[i] != 0)
                {
                    if (ownF1.shooterNextPos[i] != INVALID_TILE)
                        u.pos = ownF1.shooterNextPos[i];
                    if (u.minR <= 1)
                    {
                        u.usedInF1Ret = true;
                        u.readyTurn = std::max(u.readyTurn, 2);
                    }
                    else
                    {
                        u.readyTurn = std::max(u.readyTurn, 2);
                        u.f1ShotsUsed = 1;
                    }
                }
                if (u.hp > 0.0 && u.pos.x >= 0 && u.pos.x < self.m_local.width &&
                    u.pos.y >= 0 && u.pos.y < self.m_local.height)
                {
                    const std::size_t c = static_cast<std::size_t>(u.pos.y) * static_cast<std::size_t>(self.m_local.width) +
                        static_cast<std::size_t>(u.pos.x);
                    occGenGrid[c] = occGen;
                    occKiGrid[c] = u.ki;
                }
            }
        }
    };

    MilliFunds UnifiedTeamEvaluator::computeSideForwardCombat(
        const ReplyPassEvaluation & eval,
        const PostReplyBoardState & state,
        const F1RetaliationResult * f1Res,
        std::span<const int> vacateKills,
        bool applyStockCommitments,
        bool forEnemy,
        F1ForwardOutcome * f1Out) const
    {
        (void)vacateKills;
        if (f1Out != nullptr)
        {
            f1Out->unitUsedInF1.assign(m_unitCount, 0);
            f1Out->unitPosAfterF1.assign(m_unitCount, INVALID_TILE);
            f1Out->unitHpAfterF1.assign(m_unitCount, UNSET_REAL_HP);
            f1Out->unitDiedInF1Counter.assign(m_unitCount, 0);
        }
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

        const ForwardCombatMemoState * masterFwd =
            (m_isWorkerClone && m_masterOwner != nullptr && m_masterOwner->m_fast)
                ? m_masterOwner->m_fast->forwardMemo.get()
                : nullptr;
        ForwardCombatMemoState * localFwd = m_fast ? m_fast->forwardMemo.get() : nullptr;
        ForwardCombatMemoState::WholeKey wholeKey;
        const bool canMemoWhole = (masterFwd != nullptr || localFwd != nullptr);
        if (canMemoWhole)
        {
            wholeKey = ForwardCombatMemoState::makeWholeKey(forEnemy, !eval.actors.empty(), ours, opps);
            const ForwardCombatMemoState::WholeVal * hitVal = nullptr;
            if (masterFwd != nullptr)
            {
                if (const auto it = masterFwd->wholeCache.find(wholeKey); it != masterFwd->wholeCache.end())
                    hitVal = &it->second;
            }
            if (hitVal == nullptr && localFwd != nullptr)
            {
                if (const auto it = localFwd->wholeCache.find(wholeKey); it != localFwd->wholeCache.end())
                    hitVal = &it->second;
            }
            if (hitVal != nullptr && m_work > hitVal->f1WorkSpent)
            {
                m_work -= hitVal->f1WorkSpent;
                if (f1Out != nullptr)
                    *f1Out = hitVal->f1Out;
                if (!forEnemy && m_fast && hitVal->hasOvermatch)
                    m_fast->overmatch = hitVal->overmatch;
                return hitVal->net;
            }
        }
        const std::int64_t wholeWorkBefore = m_work;
        F1ForwardOutcome cachedF1Out;
        F1ForwardOutcome * activeF1Out = f1Out;
        if (activeF1Out == nullptr && canMemoWhole)
        {
            cachedF1Out.unitUsedInF1.assign(m_unitCount, 0);
            cachedF1Out.unitPosAfterF1.assign(m_unitCount, INVALID_TILE);
            cachedF1Out.unitHpAfterF1.assign(m_unitCount, UNSET_REAL_HP);
            cachedF1Out.unitDiedInF1Counter.assign(m_unitCount, 0);
            activeF1Out = &cachedF1Out;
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

        if (!forEnemy && !eval.actors.empty())
        {
            ForwardCombatHelper::applyEnemyE0Flee(
                *this, horizon, ours, opps, occOurGen, occOurGenGrid, occOppGen, occOppGenGrid, occOppKiGrid);
        }

        // Simultaneous integral F1 (ft == 1) across independent Union-Find battle groups.
        std::vector<std::int32_t> bestOurF1TurnOnOpp;
        std::vector<std::int32_t> bestOppF1TurnOnOur;
        const auto ourF1 = ForwardCombatHelper::solveSideF1(
            *this, horizon, ours, opps, occOppGen, occOppGenGrid, occOppKiGrid, bestOurF1TurnOnOpp);
        const auto oppF1 = ForwardCombatHelper::solveSideF1(
            *this, horizon, opps, ours, occOurGen, occOurGenGrid, occOurKiGrid, bestOppF1TurnOnOur);

        std::vector<FwdUnitEntry> oursPostF1 = ours;
        std::vector<FwdUnitEntry> oppsPostF1 = opps;
        const std::uint32_t occOurF1Gen = forEnemy ? nextOccEnemyGen() : nextOccFriendlyGen();
        const std::uint32_t occOppF1Gen = forEnemy ? nextOccFriendlyGen() : nextOccEnemyGen();
        ForwardCombatHelper::applyF1SideOutcomeToEntries(
            *this, ourF1, oppF1, oursPostF1, occOurF1Gen, occOurGenGrid, occOurKiGrid);
        ForwardCombatHelper::applyF1SideOutcomeToEntries(
            *this, oppF1, ourF1, oppsPostF1, occOppF1Gen, occOppGenGrid, occOppKiGrid);

        if (activeF1Out != nullptr)
        {
            for (std::size_t fi = 0; fi < oursPostF1.size(); ++fi)
            {
                const int ki = oursPostF1[fi].ki;
                if (ki < 0 || static_cast<std::size_t>(ki) >= m_unitCount)
                    continue;
                const std::size_t u = static_cast<std::size_t>(ki);
                activeF1Out->unitHpAfterF1[u] = ourF1.shooterPostHp[fi];
                if (ourF1.shooterUsed[fi] != 0)
                {
                    activeF1Out->unitUsedInF1[u] = 1;
                    activeF1Out->unitPosAfterF1[u] = oursPostF1[fi].pos;
                    if (ourF1.shooterDiedCounter[fi] != 0)
                        activeF1Out->unitDiedInF1Counter[u] = 1;
                }
            }
            for (std::size_t oi = 0; oi < oppsPostF1.size(); ++oi)
            {
                const int ki = oppsPostF1[oi].ki;
                if (ki < 0 || static_cast<std::size_t>(ki) >= m_unitCount)
                    continue;
                const std::size_t u = static_cast<std::size_t>(ki);
                // Record post-F1 defender HP from ourF1 (F1) only, before E1 (oppF1) forward actions.
                double oppAfterF1Hp = opps[oi].hp;
                for (const double hit : ourF1.hitsOnDefender[oi])
                    oppAfterF1Hp = std::max(0.0, engineHpAfterReply(oppAfterF1Hp, hit));
                activeF1Out->unitHpAfterF1[u] = oppAfterF1Hp;
                if (oppF1.shooterUsed[oi] != 0)
                {
                    activeF1Out->unitUsedInF1[u] = 1;
                    activeF1Out->unitPosAfterF1[u] = oppsPostF1[oi].pos;
                }
            }
        }

        // Pass-2 (ft >= 2) stays simultaneous without speculative multi-turn preemption cliffs; Turn-1 F1 already updates PostF1 HP.
        std::vector<MilliFunds> ourRightProfit;
        std::vector<std::int64_t> ourRightUsed;
        std::vector<MilliFunds> ourLeftProfit;
        std::vector<std::int32_t> bestOurTurnOnOpp;
        std::vector<std::int32_t> ourPrimaryTurn;
        std::vector<int> ourPrimaryTarget;
        std::vector<double> t1HitOnOpp;
        std::vector<std::int32_t> oppCausalTurn;
        std::vector<double> oppCausalPostHp;
        const MilliFunds dOurs2 = ForwardCombatHelper::buildSideFlow(
            *this, m_fast ? &m_fast->openingFlow : nullptr, horizon, 2, oursPostF1, oppsPostF1,
            occOppF1Gen, occOppGenGrid, occOppKiGrid,
            ourRightProfit, ourRightUsed, ourLeftProfit, bestOurTurnOnOpp, ourPrimaryTurn, ourPrimaryTarget,
            t1HitOnOpp, oppCausalTurn, oppCausalPostHp);

        std::vector<MilliFunds> oppRightProfit;
        std::vector<std::int64_t> oppRightUsed;
        std::vector<MilliFunds> oppLeftProfit;
        std::vector<std::int32_t> bestOppTurnOnOur;
        std::vector<std::int32_t> oppPrimaryTurn;
        std::vector<int> oppPrimaryTarget;
        std::vector<double> t1HitOnOur;
        std::vector<std::int32_t> ourCausalTurn;
        std::vector<double> ourCausalPostHp;
        const MilliFunds dOpps2 = ForwardCombatHelper::buildSideFlow(
            *this, m_fast ? &m_fast->replyFlow : nullptr, horizon, 2, oppsPostF1, oursPostF1,
            occOurF1Gen, occOurGenGrid, occOurKiGrid,
            oppRightProfit, oppRightUsed, oppLeftProfit, bestOppTurnOnOur, oppPrimaryTurn, oppPrimaryTarget,
            t1HitOnOur, ourCausalTurn, ourCausalPostHp);

        const std::vector<std::int32_t> & finalOppCausalTurn = oppCausalTurn;
        const std::vector<double> & finalOppCausalPostHp = oppCausalPostHp;
        const std::vector<std::int32_t> & finalOurCausalTurn = ourCausalTurn;
        const std::vector<double> & finalOurCausalPostHp = ourCausalPostHp;

        const MilliFunds dOurs = ourF1.totalProfit + dOurs2;
        const MilliFunds dOpps = oppF1.totalProfit + dOpps2;

        if (!forEnemy && m_fast)
        {
            auto & ov = m_fast->overmatch;
            ov.friendlyOvermatchLoss.assign(m_unitCount, 0);
            ov.friendlyOvermatchTurn.assign(m_unitCount, horizon);
            ov.friendlyPostF1Hp.assign(m_unitCount, UNIFIED_HP_STEPS_DOUBLE);
            ov.friendlyCausalPostHp.assign(m_unitCount, UNIFIED_HP_STEPS_DOUBLE);
            ov.friendlyCausalTurn.assign(m_unitCount, horizon);
            ov.friendlyConcededMask.assign(m_unitCount, 0);
            ov.friendlyUncommittedMask.assign(m_unitCount, 1);
            ov.enemyOvermatchLoss.assign(m_unitCount, 0);
            ov.enemyOvermatchTurn.assign(m_unitCount, horizon);
            ov.enemyPostF1Hp.assign(m_unitCount, UNIFIED_HP_STEPS_DOUBLE);
            ov.enemyCausalPostHp.assign(m_unitCount, UNIFIED_HP_STEPS_DOUBLE);
            ov.enemyCausalTurn.assign(m_unitCount, horizon);
            ov.enemyConcededMask.assign(m_unitCount, 0);
            ov.enemyUncommittedMask.assign(m_unitCount, 1);
            for (std::size_t fi = 0; fi < ours.size(); ++fi)
            {
                const int ki = ours[fi].ki;
                if (ki < 0 || static_cast<std::size_t>(ki) >= m_unitCount)
                    continue;
                const MilliFunds fLoss = oppF1.rightProfit[fi] + oppRightProfit[fi];
                const MilliFunds fEarned = ourF1.leftProfit[fi] + ourLeftProfit[fi];
                const std::int32_t fTurn = std::min(bestOppF1TurnOnOur[fi], bestOppTurnOnOur[fi]);
                const std::size_t u = static_cast<std::size_t>(ki);
                ov.friendlyOvermatchLoss[u] = fLoss;
                ov.friendlyOvermatchTurn[u] = fTurn;
                ov.friendlyPostF1Hp[u] = oursPostF1[fi].hp;
                if (fi < finalOurCausalPostHp.size())
                    ov.friendlyCausalPostHp[u] = finalOurCausalPostHp[fi];
                if (fi < finalOurCausalTurn.size())
                    ov.friendlyCausalTurn[u] = finalOurCausalTurn[fi];
                if (fEarned > 0)
                    ov.friendlyUncommittedMask[u] = 0;
                if (fLoss > 0 && fLoss > fEarned)
                    ov.friendlyConcededMask[u] = 1;
            }
            for (std::size_t ei = 0; ei < opps.size(); ++ei)
            {
                const int ki = opps[ei].ki;
                if (ki < 0 || static_cast<std::size_t>(ki) >= m_unitCount)
                    continue;
                const MilliFunds eLoss = ourF1.rightProfit[ei] + ourRightProfit[ei];
                const MilliFunds eEarned = oppF1.leftProfit[ei] + oppLeftProfit[ei];
                const std::int32_t eTurn = std::min(bestOurF1TurnOnOpp[ei], bestOurTurnOnOpp[ei]);
                const std::size_t u = static_cast<std::size_t>(ki);
                ov.enemyOvermatchLoss[u] = eLoss;
                ov.enemyOvermatchTurn[u] = eTurn;
                ov.enemyPostF1Hp[u] = oppsPostF1[ei].hp;
                if (ei < finalOppCausalPostHp.size())
                    ov.enemyCausalPostHp[u] = finalOppCausalPostHp[ei];
                if (ei < finalOppCausalTurn.size())
                    ov.enemyCausalTurn[u] = finalOppCausalTurn[ei];
                if (eEarned > 0)
                    ov.enemyUncommittedMask[u] = 0;
                if (eLoss > 0 && eLoss > eEarned)
                    ov.enemyConcededMask[u] = 1;
            }
        }
        const MilliFunds netVal = dOurs - dOpps;
        if (canMemoWhole && m_work > 0 && !m_workerNeedsMainThread && localFwd != nullptr)
        {
            if (m_isWorkerClone && localFwd->wholeCache.size() >= WORKER_FWD_CACHE_MAX_ENTRIES)
                localFwd->wholeCache.clear();
            ForwardCombatMemoState::WholeVal val;
            val.net = netVal;
            if (activeF1Out != nullptr)
                val.f1Out = *activeF1Out;
            if (!forEnemy && m_fast)
            {
                val.overmatch = m_fast->overmatch;
                val.hasOvermatch = true;
            }
            val.f1WorkSpent = wholeWorkBefore - m_work;
            if (m_isWorkerClone)
                localFwd->deltaWhole.emplace_back(wholeKey, val);
            localFwd->wholeCache.try_emplace(std::move(wholeKey), std::move(val));
        }
        return netVal;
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

    namespace
    {
        struct BatchOpenSiteSlot
        {
            bool ready{false};
            bool exhausted{false};
            MilliFunds value{0};
            std::int64_t workUsed{0};
        };
    } // namespace

    struct UnifiedTeamEvaluator::FastCache::BatchOpenSiteDedup
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool active{false};
        std::unordered_map<FastCache::OpenSiteCacheKey, std::shared_ptr<BatchOpenSiteSlot>,
                           FastCache::OpenSiteCacheKeyHash> entries;
    };

    struct UnifiedTeamEvaluator::OpenSiteMemoDelta
    {
        struct Entry
        {
            FastCache::OpenSiteCacheKey key;
            MilliFunds value{0};
            std::int64_t workUsed{0};
        };
        std::vector<Entry> entries;
    };

    void UnifiedTeamEvaluator::setBatchOpenSiteDedup(FastCache * fast, bool active)
    {
        if (fast == nullptr)
            return;
        if (active)
        {
            if (!fast->batchOpenSiteDedup)
                fast->batchOpenSiteDedup = std::make_shared<FastCache::BatchOpenSiteDedup>();
            const std::lock_guard<std::mutex> lock(fast->batchOpenSiteDedup->mutex);
            fast->batchOpenSiteDedup->entries.clear();
            fast->batchOpenSiteDedup->active = true;
            return;
        }
        if (fast->batchOpenSiteDedup)
        {
            {
                const std::lock_guard<std::mutex> lock(fast->batchOpenSiteDedup->mutex);
                fast->batchOpenSiteDedup->active = false;
                fast->batchOpenSiteDedup->entries.clear();
            }
            fast->batchOpenSiteDedup->cv.notify_all();
        }
    }

    std::shared_ptr<UnifiedTeamEvaluator::OpenSiteMemoDelta> UnifiedTeamEvaluator::extractWorkerOpenSiteDelta(
        FastCache * fast)
    {
        if (fast == nullptr || fast->openSiteValueCache.empty())
            return {};
        auto delta = std::make_shared<OpenSiteMemoDelta>();
        delta->entries.reserve(fast->openSiteValueCache.size());
        for (const auto & [k, v] : fast->openSiteValueCache)
        {
            std::int64_t workUsed = 0;
            if (const auto wit = fast->openSiteWorkUsed.find(k); wit != fast->openSiteWorkUsed.end())
                workUsed = wit->second;
            delta->entries.push_back({k, v, workUsed});
        }
        return delta;
    }

    bool UnifiedTeamEvaluator::hasOpenSiteMemoCollision(const FastCache * dst, const OpenSiteMemoDelta * delta)
    {
        if (dst == nullptr || delta == nullptr)
            return false;
        for (const auto & entry : delta->entries)
        {
            if (dst->openSiteValueCache.contains(entry.key))
                return true;
        }
        return false;
    }

    std::int64_t UnifiedTeamEvaluator::openSiteMemoCollisionWork(const FastCache * dst, const OpenSiteMemoDelta * delta)
    {
        if (dst == nullptr || delta == nullptr)
            return 0;
        std::int64_t total = 0;
        for (const auto & entry : delta->entries)
        {
            if (dst->openSiteValueCache.contains(entry.key))
                total += entry.workUsed;
        }
        return total;
    }

    void UnifiedTeamEvaluator::mergeOpenSiteMemoDelta(FastCache * dst, const OpenSiteMemoDelta * delta)
    {
        if (dst == nullptr || delta == nullptr)
            return;
        for (const auto & entry : delta->entries)
            dst->openSiteValueCache.try_emplace(entry.key, entry.value);
    }

    std::optional<MilliFunds> UnifiedTeamEvaluator::computeSideOpenSiteValue(
        const ReplyPassEvaluation & eval, const PostReplyBoardState & state, bool forEnemy,
        MilliFunds * serviceSpendOut) const
    {
        if (serviceSpendOut != nullptr)
            *serviceSpendOut = 0;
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
            if (serviceSpendOut != nullptr)
                *serviceSpendOut = spentOnServices;
        }

        const auto & ownSites = forEnemy ? m_static->enemyFactories : m_static->friendlyFactories;
        if (ownSites.empty())
            return 0;
        const auto & siteIdxByCell = forEnemy ? m_static->enemyFactoryIdxByCell : m_static->friendlyFactoryIdxByCell;
        std::vector<std::uint8_t> localOccOwn;
        auto & occOwn = m_fast ? m_fast->openSitesOccScratch : localOccOwn;
        occOwn.assign(ownSites.size(), 0);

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
        std::vector<TilePoint> localOpenSites;
        auto & openOwnSites = m_fast ? m_fast->openSitesTileScratch : localOpenSites;
        openOwnSites.clear();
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
        // Candidate batches are synchronous; workers read frozen master quotes and solve misses on isolated clones.
        FastCache::OpenSiteCacheKey key{std::move(openMask), spendable, forEnemy};
        const auto * cached = m_masterOwner == nullptr ? m_fast.get() : m_masterOwner->m_fast.get();
        if (cached != nullptr)
        {
            if (const auto it = cached->openSiteValueCache.find(key); it != cached->openSiteValueCache.end())
                return it->second;
        }
        if (m_isWorkerClone && m_fast != nullptr)
        {
            if (const auto it = m_fast->openSiteValueCache.find(key); it != m_fast->openSiteValueCache.end())
                return it->second;
        }
        // Single-flight dedup identical chunk misses across workers while preserving exact per-worker work attribution.
        if (m_isWorkerClone && m_masterOwner != nullptr && m_masterOwner->m_fast &&
            m_masterOwner->m_fast->batchOpenSiteDedup)
        {
            auto dedup = m_masterOwner->m_fast->batchOpenSiteDedup;
            std::shared_ptr<BatchOpenSiteSlot> slot;
            bool isOwner = false;
            {
                std::unique_lock<std::mutex> lock(dedup->mutex);
                if (dedup->active)
                {
                    auto & entry = dedup->entries[key];
                    if (!entry)
                    {
                        entry = std::make_shared<BatchOpenSiteSlot>();
                        slot = entry;
                        isOwner = true;
                    }
                    else
                    {
                        slot = entry;
                        dedup->cv.wait(lock, [&] { return slot->ready || !dedup->active; });
                    }
                }
            }
            if (slot && isOwner)
            {
                const std::int64_t workBefore = m_work;
                std::int64_t localWork = workBefore;
                bool exhausted = true;
                MilliFunds value = 0;
                struct SlotPublishGuard
                {
                    FastCache::BatchOpenSiteDedup & d;
                    BatchOpenSiteSlot & s;
                    bool published{false};
                    ~SlotPublishGuard()
                    {
                        if (!published)
                        {
                            {
                                const std::lock_guard<std::mutex> lock(d.mutex);
                                s.exhausted = true;
                                s.ready = true;
                            }
                            d.cv.notify_all();
                        }
                    }
                } guard{*dedup, *slot};
                UnifiedProductionModel isolatedProd = m_productionModel->cloneForParallelWorker(true);
                value = forEnemy
                    ? isolatedProd.enemyMarginalOpenSitesValue(openOwnSites, spendable, &localWork, &exhausted)
                    : isolatedProd.marginalOpenSitesValue(openOwnSites, spendable, {}, &localWork, &exhausted);
                const std::int64_t spent = std::max<std::int64_t>(0, workBefore - localWork);
                {
                    const std::lock_guard<std::mutex> lock(dedup->mutex);
                    slot->value = value;
                    slot->workUsed = spent;
                    slot->exhausted = exhausted;
                    slot->ready = true;
                    guard.published = true;
                }
                dedup->cv.notify_all();
                m_work = localWork;
                if (exhausted)
                    return std::nullopt;
                if (m_fast != nullptr)
                {
                    m_fast->openSiteWorkUsed.emplace(key, spent);
                    m_fast->openSiteValueCache.emplace(std::move(key), value);
                }
                return value;
            }
            if (slot)
            {
                bool ready = false;
                bool exhausted = true;
                MilliFunds value = 0;
                std::int64_t spent = 0;
                {
                    const std::lock_guard<std::mutex> lock(dedup->mutex);
                    ready = slot->ready;
                    exhausted = slot->exhausted;
                    value = slot->value;
                    spent = slot->workUsed;
                }
                if (ready && !exhausted && spent < m_work)
                {
                    m_work -= spent;
                    if (m_fast != nullptr)
                    {
                        m_fast->openSiteWorkUsed.emplace(key, spent);
                        m_fast->openSiteValueCache.emplace(std::move(key), value);
                    }
                    return value;
                }
            }
        }
        // Solve misses on an isolated parallel clone so 1T, 4T, and 8T spend identical work on every uncached key.
        const std::int64_t workBefore = m_work;
        UnifiedProductionModel isolatedProd = m_productionModel->cloneForParallelWorker(true);
        bool exhausted = false;
        const MilliFunds value = forEnemy
            ? isolatedProd.enemyMarginalOpenSitesValue(openOwnSites, spendable, &m_work, &exhausted)
            : isolatedProd.marginalOpenSitesValue(openOwnSites, spendable, {}, &m_work, &exhausted);
        if (exhausted)
            return std::nullopt;
        const std::int64_t spent = std::max<std::int64_t>(0, workBefore - m_work);
        if (m_fast != nullptr)
        {
            if (m_isWorkerClone)
                m_fast->openSiteWorkUsed.emplace(key, spent);
            m_fast->openSiteValueCache.emplace(std::move(key), value);
        }
        return value;
    }

    void UnifiedTeamEvaluator::setTestDisableF1Pruning(bool disable)
    {
        if (m_disableF1Pruning != disable)
        {
            m_disableF1Pruning = disable;
            ++m_committedStateEpoch;
        }
    }

    MilliFunds UnifiedTeamEvaluator::computeProductionOpenSiteValue(
        const ReplyPassEvaluation & eval, std::span<const int> deterredShooters) const
    {
        const PostReplyBoardState state = resolvePostReplyState(eval, {}, deterredShooters);
        const auto own = computeSideOpenSiteValue(eval, state, false);
        if (!own)
            return 0;
        const auto enemy = computeSideOpenSiteValue(eval, state, true);
        return enemy ? *own - *enemy : 0;
    }

    void UnifiedTeamEvaluator::prewarmSeedOpenSiteValues(
        std::span<const std::vector<int>> seedTeams, int maxThreads)
    {
        if (seedTeams.empty() || m_productionModel == nullptr || !m_productionModel->valid() ||
            !m_static || !m_fast || m_work <= 0)
        {
            return;
        }
        const auto & prodIn = m_productionModel->input();
        struct SeedOpenSiteRequest
        {
            FastCache::OpenSiteCacheKey key;
            std::vector<TilePoint> openSites;
        };
        std::vector<SeedOpenSiteRequest> uniqueReqs;
        const auto appendUnique = [&](DynamicBitMask && mask, std::vector<TilePoint> && sites,
                                      MilliFunds spendable, bool forEnemy) {
            if (sites.empty())
                return;
            FastCache::OpenSiteCacheKey key{std::move(mask), spendable, forEnemy};
            if (m_fast->openSiteValueCache.contains(key))
                return;
            for (const auto & existing : uniqueReqs)
            {
                if (existing.key == key)
                    return;
            }
            uniqueReqs.push_back(SeedOpenSiteRequest{std::move(key), std::move(sites)});
        };

        std::vector<std::uint8_t> isActorKi(m_local.units.size(), 0);
        for (const auto & member : m_problem.actors())
        {
            if (member.knowledgeUnitIndex >= 0 &&
                static_cast<std::size_t>(member.knowledgeUnitIndex) < isActorKi.size())
            {
                isActorKi[static_cast<std::size_t>(member.knowledgeUnitIndex)] = 1;
            }
        }
        MilliFunds enemyBaseFunds = 0;
        if (const auto modeledDawn = m_productionModel->enemyProjectedDawnFunds())
        {
            enemyBaseFunds = *modeledDawn;
        }
        else
        {
            const MilliFunds enemyModelFunds = m_productionModel->enemySpendableFunds();
            enemyBaseFunds = enemyModelFunds > 0 ? enemyModelFunds : std::max<MilliFunds>(0, m_local.enemyFunds);
        }

        for (const auto & team : seedTeams)
        {
            if (team.size() != m_problem.actors().size())
                continue;
            MilliFunds spentOnServices = 0;
            std::vector<std::uint8_t> occOwn(m_static->friendlyFactories.size(), 0);
            std::vector<std::uint8_t> occEnemy(m_static->enemyFactories.size(), 0);
            for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
            {
                const auto & up = m_local.units[ki];
                if (!up.present || isActorKi[ki] != 0 || up.tile == INVALID_TILE)
                    continue;
                if (up.tile.x < 0 || up.tile.x >= m_local.width || up.tile.y < 0 || up.tile.y >= m_local.height)
                    continue;
                const std::size_t cell = static_cast<std::size_t>(up.tile.y) * static_cast<std::size_t>(m_local.width) +
                    static_cast<std::size_t>(up.tile.x);
                if (cell < m_static->friendlyFactoryIdxByCell.size())
                {
                    const std::int32_t sIdx = m_static->friendlyFactoryIdxByCell[cell];
                    if (sIdx >= 0 && static_cast<std::size_t>(sIdx) < occOwn.size())
                        occOwn[static_cast<std::size_t>(sIdx)] = 1;
                }
                if (!up.enemy && cell < m_static->enemyFactoryIdxByCell.size())
                {
                    const std::int32_t sIdx = m_static->enemyFactoryIdxByCell[cell];
                    if (sIdx >= 0 && static_cast<std::size_t>(sIdx) < occEnemy.size())
                        occEnemy[static_cast<std::size_t>(sIdx)] = 1;
                }
            }
            for (std::size_t slot = 0; slot < m_problem.actors().size(); ++slot)
            {
                const auto & member = m_problem.actors()[slot];
                const int opt = team[slot];
                if (opt < 0 || static_cast<std::size_t>(opt) >= member.candidates.size())
                    continue;
                const auto & cand = member.candidates[static_cast<std::size_t>(opt)];
                for (const auto & comp : cand.source.bundle.components)
                {
                    if (comp.kind == ComponentKind::Service && comp.service.repairFundsCost > 0)
                        checkedAdd(spentOnServices, comp.service.repairFundsCost);
                }
                if (isTransportLoadBundle(cand.source.bundle) || cand.destination == INVALID_TILE)
                    continue;
                if (cand.destination.x < 0 || cand.destination.x >= m_local.width ||
                    cand.destination.y < 0 || cand.destination.y >= m_local.height)
                    continue;
                const std::size_t cell = static_cast<std::size_t>(cand.destination.y) *
                    static_cast<std::size_t>(m_local.width) + static_cast<std::size_t>(cand.destination.x);
                if (cell < m_static->friendlyFactoryIdxByCell.size())
                {
                    const std::int32_t sIdx = m_static->friendlyFactoryIdxByCell[cell];
                    if (sIdx >= 0 && static_cast<std::size_t>(sIdx) < occOwn.size())
                        occOwn[static_cast<std::size_t>(sIdx)] = 1;
                }
                if (cell < m_static->enemyFactoryIdxByCell.size())
                {
                    const std::int32_t sIdx = m_static->enemyFactoryIdxByCell[cell];
                    if (sIdx >= 0 && static_cast<std::size_t>(sIdx) < occEnemy.size())
                        occEnemy[static_cast<std::size_t>(sIdx)] = 1;
                }
            }
            if (!m_static->friendlyFactories.empty())
            {
                DynamicBitMask mask;
                std::vector<TilePoint> sites;
                sites.reserve(m_static->friendlyFactories.size());
                for (std::size_t i = 0; i < m_static->friendlyFactories.size(); ++i)
                {
                    if (occOwn[i] == 0)
                    {
                        sites.push_back(m_static->friendlyFactories[i]);
                        mask.set(i);
                    }
                }
                appendUnique(std::move(mask), std::move(sites),
                             std::max<MilliFunds>(0, prodIn.currentFunds - spentOnServices), false);
            }
            if (!m_static->enemyFactories.empty())
            {
                DynamicBitMask mask;
                std::vector<TilePoint> sites;
                sites.reserve(m_static->enemyFactories.size());
                for (std::size_t i = 0; i < m_static->enemyFactories.size(); ++i)
                {
                    if (occEnemy[i] == 0)
                    {
                        sites.push_back(m_static->enemyFactories[i]);
                        mask.set(i);
                    }
                }
                appendUnique(std::move(mask), std::move(sites), std::max<MilliFunds>(0, enemyBaseFunds), true);
            }
        }
        if (uniqueReqs.empty())
            return;

        struct SeedQuoteResult
        {
            MilliFunds value{0};
            std::int64_t workUsed{0};
            bool exhausted{false};
        };
        std::vector<SeedQuoteResult> results(uniqueReqs.size());
        const std::int64_t startWork = m_work;
        const int effThreads = std::clamp(maxThreads, 1, UNIFIED_HARD_MAX_THREADS);
        // Each item runs on an isolated worker clone bound to frozen master caches for 1T == 4T == 8T bit-identity.
        UnifiedThreadPool::instance().parallelFor(
            static_cast<int>(uniqueReqs.size()), effThreads,
            [&](int, int itemIdx) {
                const auto & req = uniqueReqs[static_cast<std::size_t>(itemIdx)];
                UnifiedProductionModel worker = m_productionModel->cloneForParallelWorker(true);
                std::int64_t localWork = startWork;
                bool exhausted = false;
                const MilliFunds val = req.key.forEnemy
                    ? worker.enemyMarginalOpenSitesValue(req.openSites, req.key.spendable, &localWork, &exhausted)
                    : worker.marginalOpenSitesValue(req.openSites, req.key.spendable, {}, &localWork, &exhausted);
                results[static_cast<std::size_t>(itemIdx)] = {
                    val, std::max<std::int64_t>(0, startWork - localWork), exhausted};
            });
        for (std::size_t i = 0; i < uniqueReqs.size(); ++i)
        {
            if (m_work < results[i].workUsed)
            {
                m_work = 0;
                break;
            }
            m_work -= results[i].workUsed;
            if (!results[i].exhausted)
                m_fast->openSiteValueCache.emplace(std::move(uniqueReqs[i].key), results[i].value);
        }
    }
} // namespace Coordinator
