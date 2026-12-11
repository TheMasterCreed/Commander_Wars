#include "ai/coordinator/unifiedteamvalue.h"
#include "ai/coordinator/coordinatorcommon.h"
#include "ai/coordinator/unifiedthreadpool.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <numeric>
#include <queue>
#include <tuple>
#include <type_traits>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace Coordinator
{
    namespace
    {
        std::atomic<TileSweepForwardCapture *> s_tileSweepCapture{nullptr};
    } // namespace

    void setTileSweepForwardCapture(TileSweepForwardCapture * capture) noexcept
    {
        s_tileSweepCapture.store(capture, std::memory_order_release);
    }

    TileSweepForwardCapture * activeTileSweepForwardCapture() noexcept
    {
        return s_tileSweepCapture.load(std::memory_order_acquire);
    }

    namespace
    {
        inline unsigned matchingWitnessTags(const std::array<std::uint64_t, 4> & tags, std::uint64_t key) noexcept
        {
#if defined(__AVX2__) && (defined(__x86_64__) || defined(_M_X64))
            const auto packed = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(tags.data()));
            const auto hits = _mm256_cmpeq_epi64(packed, _mm256_set1_epi64x(std::bit_cast<std::int64_t>(key)));
            return static_cast<unsigned>(_mm256_movemask_pd(_mm256_castsi256_pd(hits)));
#else
            return static_cast<unsigned>(tags[0] == key) | (static_cast<unsigned>(tags[1] == key) << 1) |
                   (static_cast<unsigned>(tags[2] == key) << 2) | (static_cast<unsigned>(tags[3] == key) << 3);
#endif
        }

    }

    struct UnifiedTeamEvaluator::CoverEvalScratch
    {
        struct EligibleCoverDefender
        {
            std::size_t idx{0};
            int move{0};
            int maxMoves{0};
            int effGrid{-1};
            int maxReach{-1};
            double baseDmg{0.0};
            MilliFunds maxGrossPost{0};
            MilliFunds maxGrossFull{0};
            const std::vector<std::int32_t> * turnField{nullptr};
            int moveDist{1};
            double moveBaseDmg{0.0};
            bool moveAttCanCtr{false};
            double moveAttCtrBase{0.0};
        };

        struct ShooterCoverBase
        {
            std::size_t idx{0};
            int move{0};
            int effGrid{-1};
            int minStep{0};
            double baseDmg{0.0};
            const std::vector<std::int32_t> * turnField{nullptr};
            int moveDist{1};
            double moveBaseDmg{0.0};
            bool moveAttCanCtr{false};
            double moveAttCtrBase{0.0};
        };

        struct CoverContributor
        {
            std::size_t coverIdx{0};
            MilliFunds net{0};
        };

        struct IndirectRingEntry
        {
            TilePoint sq{INVALID_TILE};
            int moveTurns{0};
            bool isDefOcc{false};
        };

        struct SideUnitGeo
        {
            TilePoint pos{INVALID_TILE};
            int move{0};
            int effGrid{-1};
            int minStep{0};
            const std::vector<std::int32_t> * turnField{nullptr};
            bool ready{false};
        };

        struct SeeOppThreat
        {
            TilePoint pos{INVALID_TILE};
            int maxReach{-1};
        };

        enum class GridUnitStepState : std::uint8_t
        {
            Unknown,
            False,
            True,
        };

        struct OtherRangeDmgSlot
        {
            std::uint64_t key{0};
            double dmg{0.0};
            bool occupied{false};
        };

        std::vector<EligibleCoverDefender> eligibleCovers;
        std::vector<CoverContributor> sqContributors;
        std::vector<CoverContributor> bestSqContributors;
        std::vector<CoverContributor> allContributors;
        std::vector<TilePoint> ringSquares;
        std::vector<TilePoint> ringOccFallback;
        std::vector<IndirectRingEntry> ringEntries;
        std::vector<std::vector<ShooterCoverBase>> coverBaseByShooter;
        std::vector<std::uint8_t> coverBaseReady;
        std::vector<SideUnitGeo> shooterGeo;
        std::vector<SideUnitGeo> defGeo;
        std::vector<SeeOppThreat> seeOppThreats;
        std::vector<GridUnitStepState> gridAllUnitStep;
        std::size_t maxRangeDmgUnitCount{0};
        std::vector<double> maxRangeDmgCache;
        std::vector<OtherRangeDmgSlot> otherRangeDmgTable;
        std::size_t otherRangeDmgCount{0};
        std::size_t sideCellCount{0};
        std::size_t sideDefCount{0};
        std::size_t sideShooterCount{0};
        int sideHorizon{0};
        std::uint16_t sideGen{0};
        std::vector<std::uint16_t> meleeDefGen;
        std::vector<std::uint16_t> meleeDefVal;
        std::vector<TerrainDefenseRule> meleeRulePalette;
        struct SeePlyCandidate
        {
            std::size_t ui{0};
            int ki{0};
            MilliFunds margin{0};
            MilliFunds immGain{0};
            MilliFunds risk{0};
            double uAfter{0.0};
            TilePoint nextSq{INVALID_TILE};
            TilePoint meleeSq{INVALID_TILE};
            bool safe{false};
            bool isIndirect{false};
            bool stationary{false};
            int move{0};
            int maxMoves{0};
            int effGrid{-1};
            const std::vector<std::int32_t> * turnField{nullptr};
        };

        enum class SeeBoundKind : std::uint8_t
        {
            Exact = 0,
            LowerBound = 1,
            UpperBound = 2
        };

        struct SeeWitnessSlot
        {
            std::uint64_t key{0};
            std::uint64_t availShoot{0};
            std::uint64_t usedShoot{0};
            std::uint64_t availDef{0};
            std::uint64_t usedDef{0};
            double hp{0.0};
            MilliFunds value{0};
            std::uint32_t gen{0};
            SeeBoundKind bound{SeeBoundKind::Exact};
        };

        struct WitnessTable
        {
            template <class Mask> struct Payload
            {
                double hp;
                MilliFunds value;
                Mask availShoot, usedShoot, availDef, usedDef;
            };
            struct Tags { std::array<std::uint64_t, 4> keys; };
            struct Stamp
            {
                std::uint16_t generation{};
                std::uint8_t valid{}, bounds{};
            };
            std::size_t setCount;
            std::vector<Stamp> stamps;
            std::unique_ptr<Tags[]> tags;
            std::unique_ptr<Payload<std::uint32_t>[]> narrow;
            std::unique_ptr<Payload<std::uint64_t>[]> wide;
            std::uint16_t generation{};
            bool small{};

            void reset(bool useSmall, std::uint16_t gen) noexcept
            {
                if (gen <= generation)
                    std::fill(stamps.begin(), stamps.end(), Stamp{});
                generation = gen;
                small = useSmall;
            }

            unsigned matches(std::size_t base, std::uint64_t key) const noexcept
            {
                const auto set = base / 4;
                if (stamps.empty() || stamps[set].generation != generation)
                    return 0;
                return matchingWitnessTags(tags[set].keys, key) & stamps[set].valid;
            }

            SeeWitnessSlot operator[](std::size_t i) const noexcept
            {
                const auto set = i / 4;
                const auto way = i % 4;
                if (stamps.empty() || stamps[set].generation != generation || !(stamps[set].valid & (1U << way)))
                    return {};
                const auto bound = static_cast<SeeBoundKind>((stamps[set].bounds >> (way * 2)) & 3U);
                const auto decode = [&](const auto & v) -> SeeWitnessSlot {
                    return {tags[set].keys[way], v.availShoot, v.usedShoot, v.availDef, v.usedDef, v.hp, v.value, generation, bound};
                };
                return small ? decode(narrow[i]) : decode(wide[i]);
            }

            void store(
                std::size_t base,
                std::uint64_t key,
                double hp,
                MilliFunds value,
                SeeBoundKind bound,
                std::uint64_t availShoot,
                std::uint64_t usedShoot,
                std::uint64_t availDef,
                std::uint64_t usedDef)
            {
                if (stamps.empty())
                {
                    tags = std::make_unique_for_overwrite<Tags[]>(setCount);
                    stamps.resize(setCount);
                }
                const auto set = base / 4;
                auto & stamp = stamps[set];
                const auto writeAt = [&](std::size_t way) {
                    const std::size_t idx = base + way;
                    stamp.valid |= static_cast<std::uint8_t>(1U << way);
                    const auto shift = way * 2;
                    stamp.bounds = static_cast<std::uint8_t>(
                        (stamp.bounds & ~(3U << shift)) | (static_cast<unsigned>(bound) << shift));
                    tags[set].keys[way] = key;
                    const auto encode = [&]<class Mask>(std::unique_ptr<Payload<Mask>[]> & values) {
                        if (!values) values = std::make_unique_for_overwrite<Payload<Mask>[]>(setCount * 4);
                        values[idx] = {hp, value, static_cast<Mask>(availShoot), static_cast<Mask>(usedShoot),
                                       static_cast<Mask>(availDef), static_cast<Mask>(usedDef)};
                    };
                    if (small) encode(narrow);
                    else encode(wide);
                };
                if (stamp.generation != generation)
                {
                    stamp = {generation, 0, 0};
                    tags[set].keys = {};
                    writeAt(0);
                    return;
                }
                const auto run = [&]<class Mask>(std::unique_ptr<Payload<Mask>[]> & values) {
                    std::size_t victimWay = 0;
                    int worstScore = -1;
                    for (std::size_t way = 0; way < 4; ++way)
                    {
                        if (!(stamp.valid & (1U << way)))
                        {
                            victimWay = way;
                            break;
                        }
                        const auto & p = values[base + way];
                        const auto slotBound = static_cast<SeeBoundKind>((stamp.bounds >> (way * 2)) & 3U);
                        if (tags[set].keys[way] == key && p.hp == hp &&
                            p.availShoot == static_cast<Mask>(availShoot) && p.usedShoot == static_cast<Mask>(usedShoot) &&
                            p.availDef == static_cast<Mask>(availDef) && p.usedDef == static_cast<Mask>(usedDef))
                        {
                            if (bound == SeeBoundKind::Exact ||
                                (slotBound == SeeBoundKind::LowerBound && bound == SeeBoundKind::LowerBound && value > p.value) ||
                                (slotBound == SeeBoundKind::UpperBound && bound == SeeBoundKind::UpperBound && value < p.value))
                            {
                                values[base + way].value = value;
                                const auto shift = way * 2;
                                stamp.bounds = static_cast<std::uint8_t>(
                                    (stamp.bounds & ~(3U << shift)) | (static_cast<unsigned>(bound) << shift));
                            }
                            return;
                        }
                        const int depCost = std::popcount(p.usedShoot) + std::popcount(p.usedDef) +
                            std::popcount(p.availShoot) + std::popcount(p.availDef) +
                            (slotBound == SeeBoundKind::Exact ? 0 : static_cast<int>(SEE_DMG_MASK_MAX_UNITS));
                        if (depCost > worstScore)
                        {
                            worstScore = depCost;
                            victimWay = way;
                        }
                    }
                    writeAt(victimWay);
                };
                if (small) run(narrow);
                else run(wide);
            }
        };

        struct ThreatCacheSlot
        {
            std::uint64_t key{};
            std::uint64_t threatMask{};
            std::uint16_t gen{};
        };

        struct MeleeSqCacheSlot
        {
            std::array<std::uint16_t, 6> key{};
            std::uint16_t resultCell{};
            std::uint8_t fieldTag{};
        };
        static_assert(sizeof(MeleeSqCacheSlot) == 16);

        struct RingFieldStamp
        {
            const std::vector<std::int32_t> * field{nullptr};
            int minRange{0};
            int maxRange{0};
            std::uint32_t generation{0};
        };

        static constexpr std::size_t SEE_MEMO_SETS = 2048;
        static constexpr std::size_t SEE_PLYK_SETS = 16384;
        static constexpr std::size_t SEE_MEMO_WAYS = 4;
        static constexpr std::size_t SEE_MEMO_TOTAL = SEE_MEMO_SETS * SEE_MEMO_WAYS;
        static constexpr std::size_t SEE_PLYK_TOTAL = SEE_PLYK_SETS * SEE_MEMO_WAYS;
        static constexpr std::size_t THREAT_CACHE_SLOTS = 4096;
        static constexpr std::size_t MELEE_SQ_CACHE_SETS = 4096;
        static constexpr std::size_t MELEE_SQ_CACHE_WAYS = 4;
        static constexpr std::size_t MELEE_SQ_CACHE_SLOTS = MELEE_SQ_CACHE_SETS * MELEE_SQ_CACHE_WAYS;
        static constexpr std::size_t SEE_DMG_MASK_MAX_UNITS = 64;
        WitnessTable seeTable{SEE_MEMO_SETS};
        WitnessTable ply4Table{SEE_PLYK_SETS};
        WitnessTable ply3WaveTable{SEE_MEMO_SETS};
        std::vector<ThreatCacheSlot> threatCache;
        std::vector<std::vector<std::uint64_t>> wideThreatMasks;
        std::uint32_t seeMetaGen{0};
        bool seeDmgMasksValid{false};
        std::vector<MilliFunds> shootLiveCap;
        std::vector<MilliFunds> defLiveCap;
        std::vector<std::size_t> shootSeeOrder;
        std::vector<std::size_t> defSeeOrder;
        std::vector<int> shootStepReach;
        std::vector<int> defStepReach;
        std::vector<std::uint64_t> shootDmgByDefMask;
        std::vector<std::uint64_t> defDmgByShootMask;
        bool allowEvadeMemo{true};
        struct EvadeGeometry
        {
            TilePoint shooter{INVALID_TILE};
            TilePoint defender{INVALID_TILE};
            const std::vector<std::int32_t> * shooterField{nullptr};
            const std::vector<std::int32_t> * defenderField{nullptr};
            int shooterMove{0};
            int defenderMove{0};
            int minRange{0};
            int maxRange{0};

            friend bool operator==(const EvadeGeometry &, const EvadeGeometry &) = default;
        };
        struct EvadeSlot
        {
            EvadeGeometry geometry;
            int falseMax{0};
            int trueMin{std::numeric_limits<int>::max()};
        };
        struct StableGeometry
        {
            std::vector<std::uint16_t> ringMinGen;
            std::vector<std::int16_t> ringMinState;
            std::vector<std::uint16_t> shooterRingMinGen;
            std::vector<std::int16_t> shooterRingMinState;
            std::vector<std::array<MeleeSqCacheSlot, MELEE_SQ_CACHE_WAYS>> meleeSqCache;
            std::vector<RingFieldStamp> shooterRingFields;
            std::vector<RingFieldStamp> defenderRingFields;
            std::vector<EvadeSlot> evadeMemo;
            std::uint16_t nextRingGeneration{0};
        };
        StableGeometry geometry;
        struct PendingSeeCover
        {
            std::size_t ei{0};
            MilliFunds cRawNet{0};
            MilliFunds minGuar{0};
            double cPostHp{0.0};
            bool cStationary{false};
        };

        std::vector<std::uint64_t> seeUsedShoot;
        std::vector<std::uint64_t> seeUsedDef;
        std::vector<MilliFunds> seeImmGain;
        std::vector<SeePlyCandidate> seePly2Cands;
        std::vector<SeePlyCandidate> seePly3Cands;
        struct SeeExposedResponder
        {
            std::size_t candidateIndex{0};
            MilliFunds minGain{0};
        };
        std::vector<SeeExposedResponder> seePly3Exposed;
        std::vector<PendingSeeCover> pendingSeeCovers;

        struct PullbackFireSquare
        {
            TilePoint tile{INVALID_TILE};
            std::size_t cell{0};
            MilliFunds upper{0};
        };
        struct PullbackOption
        {
            std::array<PullbackFireSquare, ENTRY_DIRECTIONS.size()> squares{};
            std::size_t count{0};
            std::size_t ordinal{0};
            MilliFunds cap{0};
            MilliFunds upper{0};
            bool survives{false};
        };
        std::vector<PullbackOption> pullbackOptions;
        TeamValueDetail::BoardBitplane immobileCoverBB;
        void resetForSide(std::size_t shooterCount, std::size_t defCount, std::size_t cellCount, int horizon)
        {
            if (coverBaseByShooter.size() < shooterCount)
                coverBaseByShooter.resize(shooterCount);
            coverBaseReady.assign(shooterCount, 0);
            shooterGeo.assign(shooterCount, SideUnitGeo{});
            defGeo.assign(defCount, SideUnitGeo{});
            allContributors.clear();
            sideDefCount = defCount;
            sideShooterCount = shooterCount;
            if (sideCellCount != cellCount)
            {
                geometry.shooterRingFields.clear();
                geometry.defenderRingFields.clear();
            }
            if (geometry.shooterRingFields.size() < shooterCount)
                geometry.shooterRingFields.resize(shooterCount);
            if (geometry.defenderRingFields.size() < defCount)
                geometry.defenderRingFields.resize(defCount);
            sideCellCount = cellCount;
            sideHorizon = horizon;
            allowEvadeMemo = true;
            const std::size_t needDef = defCount * cellCount;
            const std::size_t needShoot = shooterCount * cellCount;
            const std::size_t needPairs = shooterCount * defCount;
            if (sideGen == std::numeric_limits<std::uint16_t>::max())
            {
                meleeDefGen.assign(needDef, 0);
                for (auto & slot : threatCache)
                    slot.gen = 0;
                seeMetaGen = 0;
                sideGen = 1;
            }
            else
            {
                ++sideGen;
            }
            if (geometry.ringMinGen.size() < needDef)
            {
                geometry.ringMinGen.resize(needDef, 0);
                geometry.ringMinState.resize(needDef);
            }
            if (geometry.shooterRingMinGen.size() < needShoot)
            {
                geometry.shooterRingMinGen.resize(needShoot, 0);
                geometry.shooterRingMinState.resize(needShoot);
            }
            const bool smallWitness = shooterCount <= 32 && defCount <= 32;
            meleeRulePalette.clear();
            seeTable.reset(smallWitness, sideGen);
            ply4Table.reset(smallWitness, sideGen);
            ply3WaveTable.reset(smallWitness, sideGen);
            if (geometry.ringMinState.size() < needDef)
                geometry.ringMinState.resize(needDef);
            if (geometry.shooterRingMinState.size() < needShoot)
                geometry.shooterRingMinState.resize(needShoot);
            if (meleeDefGen.size() < needDef)
                meleeDefGen.resize(needDef, 0);
            if (meleeDefVal.size() < needDef)
                meleeDefVal.resize(needDef);
            if (geometry.evadeMemo.size() < needPairs)
                geometry.evadeMemo.resize(needPairs);
        }
    };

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
        constexpr int COVER_MINCUT_INF_DIVISOR = 4;
        constexpr MilliFunds COVER_MINCUT_INF = std::numeric_limits<MilliFunds>::max() / COVER_MINCUT_INF_DIVISOR;
        constexpr int COVER_DINIC_SRC = 0;
        constexpr int COVER_DINIC_SNK = 1;
        constexpr int COVER_DINIC_BASE_NODES = 2;
        constexpr int COVER_NODES_PER_SHOOTER = 2;
        constexpr std::uint8_t COVER_TOUCH_SHARED_THRESHOLD = 2;

        enum class Pass2ArcCoverMode
        {
            SoloCovered,
            Uncovered,
            SelectiveSolo,
        };

        struct CoverDinicScratch
        {
            std::vector<int> adjHead;
            std::vector<int> edgeTo;
            std::vector<int> edgeNext;
            std::vector<MilliFunds> edgeCap;
            std::vector<int> level;
            std::vector<int> iter;
            std::vector<int> bfsQueue;
            std::vector<std::uint8_t> reachable;
        };

        struct CoverSlotThreat
        {
            std::size_t coverIdx{0};
            std::int32_t turn{0};
            MilliFunds weight{0};
            int shooterKi{0};
            std::size_t localIdx{0};
        };

        struct Pass2WaveOutcome
        {
            MilliFunds totalNet{0};
            std::vector<MilliFunds> leftProfit;
            std::vector<MilliFunds> rightProfit;
            std::vector<std::int64_t> rightUsed;
            std::vector<std::int32_t> primaryTurn;
            std::vector<int> primaryTarget;
            std::vector<std::int32_t> bestTurn;
            std::vector<double> t1StrikeDmg;
            std::vector<std::int32_t> defCausalTurn;
            std::vector<double> defPostHp;
        };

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
            MilliFunds loadedCargoCost{0};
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
            bool movedInF1{false};
            bool ammoRefilled{false};
            int f1ShotsUsed{0};
            int maxAmmo{std::numeric_limits<int>::max()};

            friend bool operator==(const FwdUnitEntry &, const FwdUnitEntry &) = default;
        };

        constexpr std::size_t FLOW_COMP_CACHE_MAX_ENTRIES = 4096U;
        constexpr std::size_t E0_FLEE_CACHE_MAX_ENTRIES = 4096U;
        constexpr std::size_t PULLBACK_ESC_CACHE_MAX_ENTRIES = 4096U;
        constexpr unsigned PULLBACK_OCC_COORD_SHIFT = 16U;

        struct ArcReachTiming
        {
            bool reachable{false};
            bool usedFromTileT1{false};
            bool stationary{false};
            bool rawFtAtLeastTwo{false};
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

        struct PendingPass2FlowArc
        {
            std::size_t si{0};
            std::size_t di{0};
            ArcReachTiming timing;
            ArcTradeOutcome trade;
            bool pullbackEligible{false};
            MilliFunds pbPen{0};
            std::int32_t pbFt{0};
            std::size_t contribStart{0};
            std::size_t contribCount{0};
            bool coverPossible{true};
        };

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

        struct FlowCompBuild
        {
            std::vector<std::size_t> lefts;
            std::vector<std::size_t> rights;
            std::vector<TeamValueDetail::BipartiteFlowArc> compArcs;
        };

        struct F1ReusableTimings
        {
            std::size_t sCount{0};
            std::size_t dCount{0};
            std::uint32_t curGen{0};
            std::vector<std::uint32_t> stamp;
            std::vector<ArcReachTiming> timings;

            void reset(std::size_t sc, std::size_t dc)
            {
                sCount = sc;
                dCount = dc;
                const std::size_t total = sc * dc;
                if (stamp.size() < total)
                {
                    stamp.assign(total, 0);
                    timings.resize(total);
                }
                ++curGen;
                if (curGen == 0)
                {
                    std::fill(stamp.begin(), stamp.end(), 0);
                    curGen = 1;
                }
            }

            void store(std::size_t si, std::size_t di, const ArcReachTiming & t)
            {
                const std::size_t idx = si * dCount + di;
                if (idx < stamp.size())
                {
                    stamp[idx] = curGen;
                    timings[idx] = t;
                }
            }

            const ArcReachTiming * lookup(std::size_t si, std::size_t di) const noexcept
            {
                if (si >= sCount || di >= dCount)
                    return nullptr;
                const std::size_t idx = si * dCount + di;
                return (idx < stamp.size() && stamp[idx] == curGen) ? &timings[idx] : nullptr;
            }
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
            bool coverAdjusted{false};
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
            std::size_t contribStart{0};
            std::size_t contribCount{0};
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
            std::vector<double> shooterShotHit;
            std::vector<MilliFunds> shooterPaidCoverUndisc;
            std::vector<std::vector<double>> hitsOnDefender;
        };

        struct F1Pass2Snapshot
        {
            F1SideSolveResult ourF1;
            F1SideSolveResult oppF1;
            MilliFunds dOurs2{0};
            MilliFunds dOpps2{0};
            MilliFunds netVal{0};
            std::vector<FwdUnitEntry> oursPostF1;
            std::vector<FwdUnitEntry> oppsPostF1;
            std::vector<std::int32_t> bestOurF1TurnOnOpp;
            std::vector<std::int32_t> bestOppF1TurnOnOur;
            std::vector<MilliFunds> ourRightProfit;
            std::vector<MilliFunds> ourLeftProfit;
            std::vector<std::int32_t> bestOurTurnOnOpp;
            std::vector<std::int32_t> ourPrimaryTurn;
            std::vector<int> ourPrimaryTarget;
            std::vector<std::int32_t> oppCausalTurn;
            std::vector<double> oppCausalPostHp;
            std::vector<MilliFunds> oppRightProfit;
            std::vector<MilliFunds> oppLeftProfit;
            std::vector<std::int32_t> bestOppTurnOnOur;
            std::vector<std::int32_t> oppPrimaryTurn;
            std::vector<int> oppPrimaryTarget;
            std::vector<std::int32_t> ourCausalTurn;
            std::vector<double> ourCausalPostHp;
        };

        class DisjointSet
        {
        public:
            DisjointSet() = default;
            explicit DisjointSet(std::size_t n) : m_parent(n)
            {
                std::iota(m_parent.begin(), m_parent.end(), std::size_t{0});
            }

            void reset(std::size_t n)
            {
                m_parent.resize(n);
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

        int unitMaxAmmoSteps(const CombatPawn & p, int minRange, bool ammoRefilled = false)
        {
            if (ammoRefilled)
            {
                int bestMax = -1;
                bool hasInfinite = false;
                for (std::size_t w = 0; w < p.maxAmmoByWeapon.size(); ++w)
                {
                    if (p.maxAmmoByWeapon[w] > 0)
                        bestMax = std::max(bestMax, p.maxAmmoByWeapon[w]);
                    else if (p.maxAmmoByWeapon[w] < 0 && w < p.ammoByWeapon.size() && p.ammoByWeapon[w] != 0)
                        hasInfinite = true;
                }
                if (minRange <= 1 && (hasInfinite || bestMax < 0))
                    return std::numeric_limits<int>::max();
                return bestMax > 0 ? bestMax : std::numeric_limits<int>::max();
            }
            // Direct units may pair a finite cannon with an infinite secondary MG (-1 means unused or infinite slot).
            if (minRange <= 1)
            {
                if (p.availableShots > 0 && p.availableShots < std::numeric_limits<int>::max())
                    return p.availableShots;
                return std::numeric_limits<int>::max();
            }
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
                return m_static->flatDefenseTable.at(static_cast<std::size_t>(ki), cell);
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
            MilliFunds loadedCargoCost{0};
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
                e.capper, e.firedInE0, e.usedInF1Ret, e.fleeingE0, e.revealedAtF0End, e.ammoRefilled};
            for (const bool b : bits)
                fl = (fl << 1) | (b ? 1U : 0U);
            return UnitKey{
                e.ki, e.pos, e.initTile, doubleBits(e.hp), e.cost, e.loadedCargoCost, e.grid, e.move,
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
            h = hashCombine(h, static_cast<std::size_t>(e.loadedCargoCost));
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

        struct FlowCompKey
        {
            std::size_t leftCount{0};
            std::size_t rightCount{0};
            std::vector<TeamValueDetail::BipartiteFlowArc> arcs;
            std::size_t hash{0};

            bool operator==(const FlowCompKey & o) const noexcept
            {
                return hash == o.hash && leftCount == o.leftCount && rightCount == o.rightCount && arcs == o.arcs;
            }
        };

        struct FlowCompKeyHash
        {
            std::size_t operator()(const FlowCompKey & k) const noexcept { return k.hash; }
        };

        struct FlowCompVal
        {
            MilliFunds totalProfit{0};
            std::vector<MilliFunds> leftProfit;
            std::vector<MilliFunds> rightProfit;
            std::vector<std::int64_t> rightUsedFlow;
            std::vector<int> leftPrimaryRight;
        };

        struct E0FleeKey
        {
            int horizon{0};
            UnitKey enemy;
            std::uint8_t enemyExtraFlags{0};
            std::vector<UnitKey> damagingOurs;
            std::vector<UnitKey> offensiveOurs;
            std::vector<UnitKey> coverOpps;
            std::vector<std::uint64_t> occBox;
            std::size_t hash{0};

            bool operator==(const E0FleeKey & o) const noexcept
            {
                return hash == o.hash && horizon == o.horizon && enemyExtraFlags == o.enemyExtraFlags &&
                    enemy == o.enemy && damagingOurs == o.damagingOurs && offensiveOurs == o.offensiveOurs &&
                    coverOpps == o.coverOpps && occBox == o.occBox;
            }
        };

        struct E0FleeKeyHash
        {
            std::size_t operator()(const E0FleeKey & k) const noexcept { return k.hash; }
        };

        struct E0FleeVal
        {
            TilePoint bestQ{INVALID_TILE};
            bool fleeingE0{false};
        };

        struct PullbackEscKey
        {
            int grid{-1};
            TilePoint pos{INVALID_TILE};
            int move{0};
            int ki{-1};
            std::vector<std::uint32_t> occBox;
            std::size_t hash{0};

            bool operator==(const PullbackEscKey & o) const noexcept
            {
                return hash == o.hash && grid == o.grid && pos == o.pos &&
                    move == o.move && ki == o.ki && occBox == o.occBox;
            }
        };

        struct PullbackEscKeyHash
        {
            std::size_t operator()(const PullbackEscKey & k) const noexcept { return k.hash; }
        };

        struct PullbackEscVal
        {
            std::vector<TilePoint> escTiles;
            TerrainDefenseRule bestDef{};
        };

        std::unordered_map<WholeKey, WholeVal, WholeKeyHash> wholeCache;
        std::unordered_map<F1GroupKey, F1GroupVal, F1GroupKeyHash> f1GroupCache;
        std::unordered_map<FlowCompKey, FlowCompVal, FlowCompKeyHash> flowCompCache;
        std::unordered_map<E0FleeKey, E0FleeVal, E0FleeKeyHash> e0FleeCache;
        std::unordered_map<PullbackEscKey, PullbackEscVal, PullbackEscKeyHash> pullbackEscCache;
        std::vector<std::pair<WholeKey, WholeVal>> deltaWhole;
        std::vector<std::pair<F1GroupKey, F1GroupVal>> deltaF1Group;
        std::vector<std::pair<FlowCompKey, FlowCompVal>> deltaFlowComp;
        std::vector<std::pair<E0FleeKey, E0FleeVal>> deltaE0Flee;
        std::vector<std::pair<PullbackEscKey, PullbackEscVal>> deltaPullbackEsc;

        void clear()
        {
            wholeCache.clear();
            f1GroupCache.clear();
            flowCompCache.clear();
            e0FleeCache.clear();
            pullbackEscCache.clear();
            deltaWhole.clear();
            deltaF1Group.clear();
            deltaFlowComp.clear();
            deltaE0Flee.clear();
            deltaPullbackEsc.clear();
        }
    };

    struct UnifiedTeamEvaluator::FastCache::ForwardCombatScratch
    {
        std::vector<std::int32_t> bestOurF1TurnOnOpp;
        std::vector<std::int32_t> bestOppF1TurnOnOur;
        CoverEvalScratch pass2CoverScratch;
        CoverEvalScratch::StableGeometry inactivePass2Geometry;
        bool pass2ScratchEnemySide{false};
        std::vector<FwdUnitEntry> oursPostF1;
        std::vector<FwdUnitEntry> oppsPostF1;
        std::vector<MilliFunds> ourRightProfit;
        std::vector<std::int64_t> ourRightUsed;
        std::vector<MilliFunds> ourLeftProfit;
        std::vector<std::int32_t> bestOurTurnOnOpp;
        std::vector<std::int32_t> ourPrimaryTurn;
        std::vector<int> ourPrimaryTarget;
        std::vector<double> t1HitOnOpp;
        std::vector<std::int32_t> oppCausalTurn;
        std::vector<double> oppCausalPostHp;
        std::vector<MilliFunds> oppRightProfit;
        std::vector<std::int64_t> oppRightUsed;
        std::vector<MilliFunds> oppLeftProfit;
        std::vector<std::int32_t> bestOppTurnOnOur;
        std::vector<std::int32_t> oppPrimaryTurn;
        std::vector<int> oppPrimaryTarget;
        std::vector<double> t1HitOnOur;
        std::vector<std::int32_t> ourCausalTurn;
        std::vector<double> ourCausalPostHp;
        std::vector<ForwardArcCandidate> candidates;
        std::vector<ForwardArcCandidate> indirectArcs;
        std::vector<std::uint8_t> defVisible;
        std::vector<UnifiedTeamEvaluator::CoverEvalScratch::CoverContributor> arcContribs;
        std::vector<TeamValueDetail::BipartiteFlowArc> flowArcs;
        std::vector<std::size_t> extraOwner;
        std::vector<std::uint8_t> coverTouchCount;
        std::vector<std::size_t> coverLastShooter;
        std::vector<std::uint8_t> coverForceSoloArc;
        std::vector<int> coverRestrictTarget;
        std::vector<int> coverStrat2Target;
        std::vector<std::uint8_t> coverDroppedMask;
        std::vector<std::uint8_t> coverPenalizedMask;
        std::vector<std::size_t> coverArcByShooter;
        std::vector<MilliFunds> coverShooterTotalP;
        std::vector<MilliFunds> coverShooterFinalNet;
        std::vector<std::int32_t> coverShooterFinalTurn;
        std::vector<std::uint8_t> coverShooterActive;
        std::vector<int> coverCompVisited;
        std::vector<std::vector<std::size_t>> coverDefToShooters;
        std::vector<std::size_t> coverCompShooters;
        std::vector<std::int32_t> coverCompTurns;
        std::vector<std::int32_t> coverUniqueTurns;
        std::vector<MilliFunds> coverCompScaledP;
        std::vector<MilliFunds> coverCompScaledCap;
        std::vector<std::uint8_t> coverCompActive;
        std::vector<std::uint8_t> coverCompBestActive;
        std::vector<CoverSlotThreat> coverSlotThreats;
        CoverDinicScratch coverDinic;
        std::vector<std::int32_t> coverSoloBestTurn;
        std::vector<double> coverSoloT1Dmg;
        std::vector<std::int32_t> coverTmpBestTurn;
        std::vector<double> coverTmpT1Dmg;
        Pass2WaveOutcome coverWave1;
        Pass2WaveOutcome coverWave2;
        Pass2WaveOutcome coverWave3;
        std::vector<double> chosenShotHit;
        std::vector<TilePoint> fleeEscapeTiles;
        std::vector<const FwdUnitEntry *> fleeDamagingOurs;
        std::vector<std::pair<const FwdUnitEntry *, int>> fleeF1Reachers;
        TeamValueDetail::BipartiteFlowScratch subFlowScratch;
        F1ReusableTimings ourF1Timings;
        F1ReusableTimings oppF1Timings;
        std::vector<PendingPass2FlowArc> pendingArcs;
        std::vector<const std::vector<TilePoint> *> pullbackEscPtrs;
        std::vector<TerrainDefenseRule> pullbackBestDefCache;
        std::vector<std::uint8_t> pullbackBestDefReady;
        UnifiedTeamEvaluator::ForwardCombatMemoState::PullbackEscKey pullbackKeyScratch;
        DisjointSet flowDsu;
        std::vector<std::uint8_t> flowLeftActive;
        std::vector<std::uint8_t> flowRightActive;
        std::vector<int> flowRootToComp;
        std::vector<FlowCompBuild> flowComps;
        std::vector<std::size_t> flowLocalLeftIdx;
        std::vector<std::size_t> flowLocalRightIdx;
        UnifiedTeamEvaluator::ForwardCombatMemoState::FlowCompKey flowCompKeyScratch;
        std::vector<std::uint8_t> f1DefVisible;
        std::vector<std::tuple<std::size_t, std::size_t, MilliFunds>> f1LaterDirectProfits;
        std::vector<std::uint8_t> f1TargetHasAttacker;
        std::vector<UnifiedTeamEvaluator::CoverEvalScratch::CoverContributor> f1ArcContribs;
        std::vector<std::uint8_t> f1CoverTouchCount;
        std::vector<std::size_t> f1CoverLastShooter;
        std::vector<DeferredFloorTiming> f1DeferredFloorTimings;
        std::vector<PendingF1FloorArc> f1PendingFloorArcs;
        std::vector<std::uint8_t> f1ShooterHasArc;
        std::vector<F1ArcCandidate> f1ArcsScratch;
        std::vector<F1ArcCandidate> f1UncovArcsScratch;
        std::vector<MilliFunds> f1LaterFloorScratch;
        F1ReusableTimings baitTrialOppTimings;
        F1Pass2Snapshot baitOppSnap;
        F1Pass2Snapshot baitOurSnap;
        F1Pass2Snapshot baitSimInitSnap;
        F1Pass2Snapshot baitSimOppSnap;
        std::vector<std::uint8_t> baitOppExcludedMask;
        std::vector<std::uint8_t> baitOurExcludedMask;
        std::vector<FwdUnitEntry> baitOursTrialBuf;
        std::vector<FwdUnitEntry> baitOppsTrialBuf;
        F1SideSolveResult baitOrigRawOppF1;
        std::vector<std::int32_t> baitOrigRawBestOppF1Turn;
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
        // Keep exact-work caches warm across worker batch candidates; cap pullbackEscCache between evals so mid-eval pointers stay valid.
        if (state->pullbackEscCache.size() >= PULLBACK_ESC_CACHE_MAX_ENTRIES)
            state->pullbackEscCache.clear();
        state->deltaWhole.clear();
        state->deltaF1Group.clear();
        state->deltaFlowComp.clear();
        state->deltaE0Flee.clear();
        state->deltaPullbackEsc.clear();
    }

    std::shared_ptr<UnifiedTeamEvaluator::ForwardCombatMemoState> UnifiedTeamEvaluator::extractWorkerForwardDelta(
        ForwardCombatMemoState * state)
    {
        if (state == nullptr || (state->deltaWhole.empty() && state->deltaF1Group.empty() &&
                                 state->deltaFlowComp.empty() && state->deltaE0Flee.empty() &&
                                 state->deltaPullbackEsc.empty()))
            return nullptr;
        auto delta = std::make_shared<ForwardCombatMemoState>();
        for (auto & [k, v] : state->deltaWhole)
            delta->wholeCache.emplace(std::move(k), std::move(v));
        for (auto & [k, v] : state->deltaF1Group)
            delta->f1GroupCache.emplace(std::move(k), std::move(v));
        for (auto & [k, v] : state->deltaFlowComp)
            delta->flowCompCache.emplace(std::move(k), std::move(v));
        for (auto & [k, v] : state->deltaE0Flee)
            delta->e0FleeCache.emplace(std::move(k), std::move(v));
        for (auto & [k, v] : state->deltaPullbackEsc)
            delta->pullbackEscCache.emplace(std::move(k), std::move(v));
        state->deltaWhole.clear();
        state->deltaF1Group.clear();
        state->deltaFlowComp.clear();
        state->deltaE0Flee.clear();
        state->deltaPullbackEsc.clear();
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
        for (const auto & [k, v] : delta->flowCompCache)
            dst->flowCompCache.try_emplace(k, v);
        for (const auto & [k, v] : delta->e0FleeCache)
            dst->e0FleeCache.try_emplace(k, v);
        for (const auto & [k, v] : delta->pullbackEscCache)
            dst->pullbackEscCache.try_emplace(k, v);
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

        static MilliFunds lethalCargoLoss(const FwdUnitEntry & u, double afterHp) noexcept
        {
            return (afterHp <= 0.0 && u.loadedCargoCost > 0) ? u.loadedCargoCost : 0;
        }

        static MilliFunds unitLiveTotalCap(const FwdUnitEntry & u, double hp) noexcept
        {
            if (hp <= 0.0)
                return 0;
            return combatCapitalLoss(u.cost, hp, 0.0) + std::max<MilliFunds>(0, u.loadedCargoCost);
        }

        static MilliFunds effectiveUnitCargoCost(
            const UnifiedTeamEvaluator & self,
            const ReplyPassEvaluation & eval,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            std::size_t ki)
        {
            const auto & p = self.m_local.units[ki];
            MilliFunds cargo = std::max<MilliFunds>(0, p.loadedCargoCost);
            if (p.enemy)
                return cargo;
            const std::size_t unitCount = self.m_local.units.size();
            const int hostSlot = state.actorSlotForKi[ki];
            if (!p.loadedCargoKis.empty() && hostSlot != NO_UNIT &&
                static_cast<std::size_t>(hostSlot) < eval.actors.size())
            {
                const auto & actor = eval.actors[static_cast<std::size_t>(hostSlot)];
                const auto & member = self.m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                const auto & comps = cand.source.bundle.components;
                std::size_t unloadedCount = 0;
                for (std::size_t ci = 0; ci < comps.size(); ++ci)
                {
                    const auto & comp = comps[ci];
                    if (comp.kind != ComponentKind::Service || comp.service.serviceKind != ServiceActionKind::Unload)
                        continue;
                    const int cKi = comp.service.cargoKnowledgeIndex;
                    if (cKi < 0 || static_cast<std::size_t>(cKi) >= unitCount)
                        continue;
                    bool seenBefore = false;
                    for (std::size_t pj = 0; pj < ci; ++pj)
                    {
                        if (comps[pj].kind == ComponentKind::Service &&
                            comps[pj].service.serviceKind == ServiceActionKind::Unload &&
                            comps[pj].service.cargoKnowledgeIndex == cKi)
                        {
                            seenBefore = true;
                            break;
                        }
                    }
                    if (seenBefore || std::ranges::find(p.loadedCargoKis, cKi) == p.loadedCargoKis.end())
                        continue;
                    ++unloadedCount;
                    const auto & cp = self.m_local.units[static_cast<std::size_t>(cKi)];
                    double cHp = UNIFIED_HP_STEPS_DOUBLE;
                    if (cp.realHp >= 0.0)
                        cHp = cp.realHp;
                    else if (static_cast<std::size_t>(cKi) < self.m_knowledge.units().size())
                        cHp = static_cast<double>(self.m_knowledge.units()[static_cast<std::size_t>(cKi)].hpRounded);
                    // Match sumNestedCargoCapital (combatterrainbuilder.cpp) integer-step rounding so full unloads leave 0.
                    const int cSteps = std::clamp(ceilHpSteps(cHp), 1, UNIT_HP_STEPS);
                    const MilliFunds cLoss =
                        (std::max<MilliFunds>(0, cp.replacementCost) * static_cast<MilliFunds>(cSteps)) / UNIT_HP_STEPS +
                        std::max<MilliFunds>(0, cp.loadedCargoCost);
                    cargo = std::max<MilliFunds>(0, cargo - cLoss);
                }
                if (unloadedCount >= p.loadedCargoKis.size())
                    cargo = 0;
            }
            if (p.transportCapacity > 0)
            {
                const qint32 hostEngineId = p.engineUnitId;
                const TilePoint hostPos = state.posAfterReply[ki];
                for (const auto & actor : eval.actors)
                {
                    const auto & member = self.m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                    const int cKi = member.knowledgeUnitIndex;
                    if (cKi < 0 || static_cast<std::size_t>(cKi) >= unitCount || static_cast<std::size_t>(cKi) == ki)
                        continue;
                    const std::size_t cU = static_cast<std::size_t>(cKi);
                    if (state.isLoadBundled[cU] == 0)
                        continue;
                    const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                    bool loadsIntoHost = false;
                    for (const auto & comp : cand.source.bundle.components)
                    {
                        if (comp.kind != ComponentKind::Service || comp.service.serviceKind != ServiceActionKind::Load)
                            continue;
                        if (comp.service.partnerKnowledgeIndex != NO_UNIT)
                        {
                            if (comp.service.partnerKnowledgeIndex == static_cast<int>(ki))
                            {
                                loadsIntoHost = true;
                                break;
                            }
                        }
                        else if ((comp.service.partnerUnitId == static_cast<std::int32_t>(ki) ||
                                  (hostEngineId != NO_UNIT && comp.service.partnerUnitId == hostEngineId)) &&
                                 (hostPos == INVALID_TILE || cand.destination == hostPos))
                        {
                            loadsIntoHost = true;
                            break;
                        }
                    }
                    if (!loadsIntoHost)
                        continue;
                    const auto & cp = self.m_local.units[cU];
                    double cHp = state.hpAfterOwn[cU];
                    if (cHp <= 0.0)
                    {
                        if (cp.realHp >= 0.0)
                            cHp = cp.realHp;
                        else if (cU < self.m_knowledge.units().size())
                            cHp = static_cast<double>(self.m_knowledge.units()[cU].hpRounded);
                    }
                    if (cHp > 0.0)
                    {
                        checkedAdd(cargo, combatCapitalLoss(cp.replacementCost, cHp, 0.0) +
                            std::max<MilliFunds>(0, cp.loadedCargoCost));
                    }
                }
            }
            return cargo;
        }

        static void appendUnitEntry(
            const UnifiedTeamEvaluator & self,
            const ReplyPassEvaluation & eval,
            const UnifiedTeamEvaluator::PostReplyBoardState & state,
            const F1RetaliationResult * f1Res,
            std::span<const std::uint8_t> f1UsedMask,
            std::span<const TilePoint> f1MovedPos,
            std::span<const std::uint8_t> enemyDetMask,
            std::span<const std::uint8_t> ammoRefilledMask,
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
            e.loadedCargoCost = effectiveUnitCargoCost(self, eval, state, ki);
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
            {
                e.readyTurn = std::max(e.readyTurn, 2);
                e.f1ShotsUsed = 1;
            }
            const bool ammoRefilled = ki < ammoRefilledMask.size() && ammoRefilledMask[ki] != 0;
            e.ammoRefilled = ammoRefilled;
            e.maxAmmo = unitMaxAmmoSteps(p, minR, ammoRefilled);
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

        static int prescanIndirectRingSquares(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & s,
            const FwdUnitEntry & d,
            int maxMoveTurnsLimit,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            std::vector<UnifiedTeamEvaluator::CoverEvalScratch::IndirectRingEntry> & outEntries)
        {
            outEntries.clear();
            const int sEffGrid = self.effectiveGridId(s.grid);
            if (s.move <= 0 || sEffGrid < 0 || static_cast<std::size_t>(sEffGrid) >= self.m_local.grids.size())
                return 0;
            const auto & sGrid = self.m_local.grids[static_cast<std::size_t>(sEffGrid)];
            const int sMinStep = self.gridMinStepCost(sEffGrid);
            const int mapWidth = self.m_local.width;
            const std::vector<std::int32_t> * sTurnField = self.forwardTurnSteppedField(sEffGrid, s.pos, s.move);
            const int x0 = std::max(0, d.pos.x - s.maxR);
            const int x1 = std::min(self.m_local.width - 1, d.pos.x + s.maxR);
            const int y0 = std::max(0, d.pos.y - s.maxR);
            const int y1 = std::min(self.m_local.height - 1, d.pos.y + s.maxR);
            int maxTurnsSeen = 0;
            for (int sy = y0; sy <= y1; ++sy)
            {
                for (int sx = x0; sx <= x1; ++sx)
                {
                    const TilePoint sq{sx, sy};
                    const int md = manhattanDistance(sq, d.pos);
                    if (md < s.minR || md > s.maxR || sq == s.pos || sq == d.pos)
                        continue;
                    if (!sGrid.onGrid(sx, sy) || !UnifiedTeamEvaluator::tileEnterable(sGrid, sq))
                        continue;
                    const std::size_t cell = mapWidth > 0
                        ? (static_cast<std::size_t>(sy) * static_cast<std::size_t>(mapWidth) + static_cast<std::size_t>(sx))
                        : 0;
                    const bool isDefOcc = defOccGen != 0 && mapWidth > 0 &&
                        cell < defOccGrid.size() && defOccGrid[cell] == defOccGen;
                    int turns = 1;
                    if (sTurnField != nullptr)
                    {
                        if (cell >= sTurnField->size())
                            continue;
                        const std::int32_t st = (*sTurnField)[cell];
                        if (st >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        turns = TeamValueDetail::turnSteppedTurns(st, s.move);
                        if (turns > maxMoveTurnsLimit)
                            continue;
                    }
                    else
                    {
                        if (sMinStep >= 1 &&
                            static_cast<std::int64_t>(manhattanDistance(s.pos, sq)) * static_cast<std::int64_t>(sMinStep) >
                                static_cast<std::int64_t>(s.move) * static_cast<std::int64_t>(maxMoveTurnsLimit))
                        {
                            continue;
                        }
                        const int sDist = self.gridTileDistance(sEffGrid, s.pos, sq, false);
                        if (sDist >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        if (sDist > s.move)
                        {
                            const int stCost = self.unitTurnSteppedState(s.ki, s.pos, sq, s.move, false);
                            if (stCost >= UNIFIED_UNREACHABLE_COST)
                                continue;
                            turns = TeamValueDetail::turnSteppedTurns(stCost, s.move);
                            if (turns > maxMoveTurnsLimit)
                                continue;
                        }
                    }
                    outEntries.push_back({sq, turns, isDefOcc});
                    if (turns > maxTurnsSeen)
                        maxTurnsSeen = turns;
                }
            }
            return maxTurnsSeen;
        }

        static bool selectIndirectRingForTurns(
            std::span<const UnifiedTeamEvaluator::CoverEvalScratch::IndirectRingEntry> entries,
            int maxMoveTurns,
            bool applyDefOcc,
            std::vector<TilePoint> & out,
            std::vector<TilePoint> & occFallback)
        {
            out.clear();
            occFallback.clear();
            for (const auto & e : entries)
            {
                if (e.moveTurns > maxMoveTurns)
                    continue;
                if (applyDefOcc && e.isDefOcc)
                {
                    if (out.empty())
                        occFallback.push_back(e.sq);
                }
                else
                {
                    out.push_back(e.sq);
                }
            }
            if (out.empty() && !occFallback.empty())
            {
                out.assign(occFallback.begin(), occFallback.end());
                return true;
            }
            return false;
        }

        static UnifiedTeamEvaluator::CoverEvalScratch & getCoverScratch(
            const UnifiedTeamEvaluator & self,
            UnifiedTeamEvaluator::CoverEvalScratch & fallback)
        {
            if (!self.m_fast)
                return fallback;
            if (!self.m_fast->coverScratch)
                self.m_fast->coverScratch = std::make_shared<UnifiedTeamEvaluator::CoverEvalScratch>();
            return *self.m_fast->coverScratch;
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
                return self.m_static->flatDefenseTable.at(static_cast<std::size_t>(ki), cell);
            }
            return self.m_local.defense ? self.m_local.defense(ki, at) : TerrainDefenseRule{};
        }

        struct PullbackEscCache
        {
            std::vector<std::vector<TilePoint>> localCache;
            std::vector<std::uint8_t> localReady;
            std::vector<const std::vector<TilePoint> *> localEscPtrs;
            std::vector<TerrainDefenseRule> localBestDefCache;
            std::vector<std::uint8_t> localBestDefReady;
            UnifiedTeamEvaluator::ForwardCombatMemoState::PullbackEscKey localKeyScratch;
            std::vector<std::vector<TilePoint>> * cache{nullptr};
            std::vector<std::uint8_t> * ready{nullptr};
            std::vector<const std::vector<TilePoint> *> * escPtrs{nullptr};
            std::vector<TerrainDefenseRule> * bestDefCache{nullptr};
            std::vector<std::uint8_t> * bestDefReady{nullptr};
            UnifiedTeamEvaluator::ForwardCombatMemoState::PullbackEscKey * keyScratch{nullptr};

            void init(
                const UnifiedTeamEvaluator & self,
                std::size_t dCount,
                UnifiedTeamEvaluator::FastCache::ForwardCombatScratch * fwdScratch = nullptr)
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
                if (fwdScratch != nullptr)
                {
                    escPtrs = &fwdScratch->pullbackEscPtrs;
                    bestDefCache = &fwdScratch->pullbackBestDefCache;
                    bestDefReady = &fwdScratch->pullbackBestDefReady;
                    keyScratch = &fwdScratch->pullbackKeyScratch;
                }
                else
                {
                    escPtrs = &localEscPtrs;
                    bestDefCache = &localBestDefCache;
                    bestDefReady = &localBestDefReady;
                    keyScratch = &localKeyScratch;
                }
                if (cache->size() < dCount)
                    cache->resize(dCount);
                ready->assign(dCount, 0);
                escPtrs->assign(dCount, nullptr);
                if (bestDefCache->size() < dCount)
                    bestDefCache->resize(dCount);
                bestDefReady->assign(dCount, 0);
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
                    using FwdMemo = UnifiedTeamEvaluator::ForwardCombatMemoState;
                    const auto & grid = self.m_local.grids[static_cast<std::size_t>(tgt.grid)];
                    const FwdMemo * masterFwd =
                        (self.m_isWorkerClone && self.m_masterOwner != nullptr && self.m_masterOwner->m_fast)
                            ? self.m_masterOwner->m_fast->forwardMemo.get()
                            : nullptr;
                    FwdMemo * localFwd = self.m_fast ? self.m_fast->forwardMemo.get() : nullptr;
                    const bool canMemo = (masterFwd != nullptr || localFwd != nullptr) &&
                        !grid.hasZeroCost() && self.m_local.width > 0 && self.m_local.height > 0 && tgt.move > 0;
                    if (canMemo)
                    {
                        auto & key = *keyScratch;
                        key.grid = tgt.grid;
                        key.pos = tgt.pos;
                        key.move = tgt.move;
                        key.ki = tgt.ki;
                        key.occBox.clear();
                        const int w = self.m_local.width;
                        const int h = self.m_local.height;
                        const int minStep = std::max(1, self.gridMinStepCost(tgt.grid));
                        const int maxR = tgt.move / minStep;
                        if (defOccGen != 0 && defOccGrid.size() >= static_cast<std::size_t>(w) * static_cast<std::size_t>(h))
                        {
                            const int y0 = std::max(0, tgt.pos.y - maxR);
                            const int y1 = std::min(h - 1, tgt.pos.y + maxR);
                            for (int y = y0; y <= y1; ++y)
                            {
                                const int dxMax = maxR - std::abs(y - tgt.pos.y);
                                const int x0 = std::max(0, tgt.pos.x - dxMax);
                                const int x1 = std::min(w - 1, tgt.pos.x + dxMax);
                                const std::size_t rowOff = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                                for (int x = x0; x <= x1; ++x)
                                {
                                    if (x == tgt.pos.x && y == tgt.pos.y)
                                        continue;
                                    if (defOccGrid[rowOff + static_cast<std::size_t>(x)] == defOccGen)
                                    {
                                        key.occBox.push_back(
                                            (static_cast<std::uint32_t>(y) << PULLBACK_OCC_COORD_SHIFT) |
                                            static_cast<std::uint32_t>(x));
                                    }
                                }
                            }
                        }
                        std::size_t kh = hashCombine(static_cast<std::size_t>(key.grid), static_cast<std::size_t>(key.move));
                        kh = hashCombine(kh, static_cast<std::size_t>(key.ki));
                        kh = hashCombine(kh, static_cast<std::size_t>(key.pos.x));
                        kh = hashCombine(kh, static_cast<std::size_t>(key.pos.y));
                        for (const std::uint32_t packed : key.occBox)
                            kh = hashCombine(kh, static_cast<std::size_t>(packed));
                        key.hash = kh;

                        const FwdMemo::PullbackEscVal * hit = nullptr;
                        if (masterFwd != nullptr)
                        {
                            if (const auto it = masterFwd->pullbackEscCache.find(key); it != masterFwd->pullbackEscCache.end())
                                hit = &it->second;
                        }
                        if (hit == nullptr && localFwd != nullptr)
                        {
                            if (const auto it = localFwd->pullbackEscCache.find(key); it != localFwd->pullbackEscCache.end())
                                hit = &it->second;
                        }
                        if (hit != nullptr)
                        {
                            (*escPtrs)[di] = &hit->escTiles;
                            (*bestDefCache)[di] = hit->bestDef;
                            (*bestDefReady)[di] = 1;
                            (*ready)[di] = 1;
                            return *(*escPtrs)[di];
                        }
                    }

                    const int maxStep = std::max(1, self.gridMaxFiniteCost(tgt.grid));
                    const std::vector<std::uint32_t> emptyOpp;
                    collectDialReachableUnoccupied(
                        self, grid, tgt.pos, tgt.move, tgt.ignoresCollision,
                        0, emptyOpp, defOccGen, defOccGrid, maxStep, (*cache)[di]);
                    // Always include staying put on tgt.pos so covered/boxed-in targets never drop to 0 cover.
                    (*cache)[di].push_back(tgt.pos);
                    TerrainDefenseRule bestDef = fastDefenseAt(self, tgt.ki, tgt.pos);
                    for (const TilePoint q : (*cache)[di])
                    {
                        const TerrainDefenseRule qDef = fastDefenseAt(self, tgt.ki, q);
                        if (qDef.stars > bestDef.stars)
                            bestDef = qDef;
                    }
                    (*bestDefCache)[di] = bestDef;
                    (*bestDefReady)[di] = 1;
                    if (canMemo && localFwd != nullptr &&
                        localFwd->pullbackEscCache.size() < PULLBACK_ESC_CACHE_MAX_ENTRIES)
                    {
                        FwdMemo::PullbackEscVal val{(*cache)[di], bestDef};
                        if (self.m_isWorkerClone)
                            localFwd->deltaPullbackEsc.emplace_back(*keyScratch, val);
                        auto [it, inserted] = localFwd->pullbackEscCache.try_emplace(*keyScratch, std::move(val));
                        (void)inserted;
                        (*escPtrs)[di] = &it->second.escTiles;
                    }
                    else
                    {
                        (*escPtrs)[di] = &(*cache)[di];
                    }
                    (*ready)[di] = 1;
                }
                return *(*escPtrs)[di];
            }

            TerrainDefenseRule getOrComputeBestDefense(
                const UnifiedTeamEvaluator & self,
                std::size_t di,
                const FwdUnitEntry & tgt,
                std::uint32_t defOccGen,
                const std::vector<std::uint32_t> & defOccGrid)
            {
                if ((*bestDefReady)[di] == 0)
                {
                    if (tgt.move > 0 && tgt.grid >= 0 && static_cast<std::size_t>(tgt.grid) < self.m_local.grids.size())
                    {
                        (void)getOrCompute(self, di, tgt, defOccGen, defOccGrid);
                    }
                    else
                    {
                        (*bestDefCache)[di] = fastDefenseAt(self, tgt.ki, tgt.pos);
                        (*bestDefReady)[di] = 1;
                    }
                }
                return (*bestDefCache)[di];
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

        static std::uint32_t nextCoverSqFullGen(UnifiedTeamEvaluator::FastCache & fast, std::size_t cellCount)
        {
            if (fast.coverSqGenFull.size() != cellCount)
            {
                fast.coverSqGenFull.assign(cellCount, 0);
                fast.coverSqBoundsFull.resize(cellCount);
                fast.curCoverSqFullGen = 1;
                return fast.curCoverSqFullGen;
            }
            if (fast.curCoverSqFullGen == std::numeric_limits<std::uint32_t>::max())
            {
                std::fill(fast.coverSqGenFull.begin(), fast.coverSqGenFull.end(), 0);
                fast.curCoverSqFullGen = 1;
            }
            else
            {
                ++fast.curCoverSqFullGen;
            }
            return fast.curCoverSqFullGen;
        }

        struct CoverBlockerOcc
        {
            std::uint32_t gen{0};
            const std::vector<std::uint32_t> * genGrid{nullptr};
            const std::vector<int> * kiGrid{nullptr};
            TilePoint ignoredTile{INVALID_TILE};
        };

        static std::int32_t ringMinTurnStateInField(
            const std::vector<std::int32_t> & field,
            int w,
            int h,
            TilePoint checkSq,
            int minR,
            int maxR,
            TilePoint * bestTileOut = nullptr)
        {
            const int effMin = std::max(1, minR);
            const int effMax = std::max(effMin, maxR);
            std::int32_t best = UNIFIED_UNREACHABLE_COST;
            TilePoint bestTile = INVALID_TILE;
            if (effMin == 1 && effMax == 1)
            {
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector sv = entryStep(dir);
                    const int ax = checkSq.x + sv.dx;
                    const int ay = checkSq.y + sv.dy;
                    if (ax < 0 || ax >= w || ay < 0 || ay >= h)
                        continue;
                    const std::size_t aCell = static_cast<std::size_t>(ay) * static_cast<std::size_t>(w) +
                        static_cast<std::size_t>(ax);
                    if (aCell < field.size() && field[aCell] < best)
                    {
                        best = field[aCell];
                        bestTile = TilePoint{ax, ay};
                    }
                }
                if (bestTileOut != nullptr)
                    *bestTileOut = bestTile;
                return best;
            }
            const int y0 = std::max(0, checkSq.y - effMax);
            const int y1 = std::min(h - 1, checkSq.y + effMax);
            for (int ay = y0; ay <= y1; ++ay)
            {
                const int ady = std::abs(ay - checkSq.y);
                const int dxMax = effMax - ady;
                const int dxMin = std::max(0, effMin - ady);
                const std::size_t rowOff = static_cast<std::size_t>(ay) * static_cast<std::size_t>(w);
                if (dxMin == 0)
                {
                    const int lx0 = std::max(0, checkSq.x - dxMax);
                    const int lx1 = std::min(w - 1, checkSq.x + dxMax);
                    for (int ax = lx0; ax <= lx1; ++ax)
                    {
                        const std::size_t aCell = rowOff + static_cast<std::size_t>(ax);
                        if (aCell < field.size() && field[aCell] < best)
                        {
                            best = field[aCell];
                            bestTile = TilePoint{ax, ay};
                        }
                    }
                }
                else
                {
                    const int lx0 = std::max(0, checkSq.x - dxMax);
                    const int lx1 = std::min(w - 1, checkSq.x - dxMin);
                    for (int ax = lx0; ax <= lx1; ++ax)
                    {
                        const std::size_t aCell = rowOff + static_cast<std::size_t>(ax);
                        if (aCell < field.size() && field[aCell] < best)
                        {
                            best = field[aCell];
                            bestTile = TilePoint{ax, ay};
                        }
                    }
                    const int rx0 = std::max(0, checkSq.x + dxMin);
                    const int rx1 = std::min(w - 1, checkSq.x + dxMax);
                    for (int ax = rx0; ax <= rx1; ++ax)
                    {
                        const std::size_t aCell = rowOff + static_cast<std::size_t>(ax);
                        if (aCell < field.size() && field[aCell] < best)
                        {
                            best = field[aCell];
                            bestTile = TilePoint{ax, ay};
                        }
                    }
                }
            }
            if (bestTileOut != nullptr)
                *bestTileOut = bestTile;
            return best;
        }

        static bool ringExceedsTurnState(
            const std::vector<std::int32_t> & field,
            int w,
            int h,
            TilePoint checkSq,
            int minR,
            int maxR,
            TilePoint pHint,
            TilePoint sPos,
            std::int64_t thresh)
        {
            const std::int32_t maxAllowed = thresh >= static_cast<std::int64_t>(UNIFIED_UNREACHABLE_COST)
                ? (UNIFIED_UNREACHABLE_COST - 1)
                : static_cast<std::int32_t>(thresh);
            const int effMin = std::max(1, minR);
            const int effMax = std::max(effMin, maxR);
            if (pHint != INVALID_TILE)
            {
                const int mdHint = manhattanDistance(pHint, checkSq);
                if (mdHint >= effMin && mdHint <= effMax)
                    return false;
            }
            if (effMin == 1 && effMax == 1)
            {
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector sv = entryStep(dir);
                    const int ax = checkSq.x + sv.dx;
                    const int ay = checkSq.y + sv.dy;
                    if (ax < 0 || ax >= w || ay < 0 || ay >= h)
                        continue;
                    const std::size_t aCell = static_cast<std::size_t>(ay) * static_cast<std::size_t>(w) +
                        static_cast<std::size_t>(ax);
                    if (aCell < field.size() && field[aCell] <= maxAllowed)
                        return false;
                }
                return true;
            }
            // Fast O(1) probe along the ring tile stepped from checkSq toward sPos before full ring scan.
            const int dx = sPos.x - checkSq.x;
            const int dy = sPos.y - checkSq.y;
            const int absDx = std::abs(dx);
            const int absDy = std::abs(dy);
            const int totalD = absDx + absDy;
            if (totalD >= effMin)
            {
                const int stepTotal = std::min(totalD, effMax);
                const int stepX = (absDx * stepTotal) / totalD;
                const int stepY = stepTotal - stepX;
                const int px = checkSq.x + (dx >= 0 ? stepX : -stepX);
                const int py = checkSq.y + (dy >= 0 ? stepY : -stepY);
                if (px >= 0 && px < w && py >= 0 && py < h)
                {
                    const std::size_t pCell = static_cast<std::size_t>(py) * static_cast<std::size_t>(w) +
                        static_cast<std::size_t>(px);
                    if (pCell < field.size() && field[pCell] <= maxAllowed)
                        return false;
                }
            }
            const int y0 = std::max(0, checkSq.y - effMax);
            const int y1 = std::min(h - 1, checkSq.y + effMax);
            for (int ay = y0; ay <= y1; ++ay)
            {
                const int ady = std::abs(ay - checkSq.y);
                const int dxMax = effMax - ady;
                const int dxMin = std::max(0, effMin - ady);
                const std::size_t rowOff = static_cast<std::size_t>(ay) * static_cast<std::size_t>(w);
                if (dxMin == 0)
                {
                    const int lx0 = std::max(0, checkSq.x - dxMax);
                    const int lx1 = std::min(w - 1, checkSq.x + dxMax);
                    for (int ax = lx0; ax <= lx1; ++ax)
                    {
                        const std::size_t aCell = rowOff + static_cast<std::size_t>(ax);
                        if (aCell < field.size() && field[aCell] <= maxAllowed)
                            return false;
                    }
                }
                else
                {
                    const int lx0 = std::max(0, checkSq.x - dxMax);
                    const int lx1 = std::min(w - 1, checkSq.x - dxMin);
                    for (int ax = lx0; ax <= lx1; ++ax)
                    {
                        const std::size_t aCell = rowOff + static_cast<std::size_t>(ax);
                        if (aCell < field.size() && field[aCell] <= maxAllowed)
                            return false;
                    }
                    const int rx0 = std::max(0, checkSq.x + dxMin);
                    const int rx1 = std::min(w - 1, checkSq.x + dxMax);
                    for (int ax = rx0; ax <= rx1; ++ax)
                    {
                        const std::size_t aCell = rowOff + static_cast<std::size_t>(ax);
                        if (aCell < field.size() && field[aCell] <= maxAllowed)
                            return false;
                    }
                }
            }
            return true;
        }

        static std::int32_t ringMinSideCached(
            const std::vector<std::int32_t> & field, int w, int h, TilePoint checkSq,
            std::size_t unitIdx, int minR, int maxR, bool isShooterSide,
            UnifiedTeamEvaluator::CoverEvalScratch * coverScratch)
        {
            if (coverScratch != nullptr && coverScratch->sideGen != 0 && w > 0 && h > 0 &&
                checkSq.x >= 0 && checkSq.x < w && checkSq.y >= 0 && checkSq.y < h)
            {
                const auto sideCount = isShooterSide ? coverScratch->sideShooterCount : coverScratch->sideDefCount;
                const auto cell = static_cast<std::size_t>(checkSq.y) * static_cast<std::size_t>(w) +
                    static_cast<std::size_t>(checkSq.x);
                if (unitIdx < sideCount && cell < coverScratch->sideCellCount)
                {
                    auto & stamps = isShooterSide ? coverScratch->geometry.shooterRingFields : coverScratch->geometry.defenderRingFields;
                    auto & stamp = stamps[unitIdx];
                    if (stamp.field != &field || stamp.minRange != minR || stamp.maxRange != maxR || stamp.generation == 0)
                    {
                        if (coverScratch->geometry.nextRingGeneration == std::numeric_limits<std::uint16_t>::max())
                        {
                            std::fill(coverScratch->geometry.shooterRingMinGen.begin(), coverScratch->geometry.shooterRingMinGen.end(), 0);
                            std::fill(coverScratch->geometry.ringMinGen.begin(), coverScratch->geometry.ringMinGen.end(), 0);
                            std::fill(coverScratch->geometry.shooterRingFields.begin(), coverScratch->geometry.shooterRingFields.end(),
                                      UnifiedTeamEvaluator::CoverEvalScratch::RingFieldStamp{});
                            std::fill(coverScratch->geometry.defenderRingFields.begin(), coverScratch->geometry.defenderRingFields.end(),
                                      UnifiedTeamEvaluator::CoverEvalScratch::RingFieldStamp{});
                            coverScratch->geometry.nextRingGeneration = 0;
                        }
                        stamp = {&field, minR, maxR, ++coverScratch->geometry.nextRingGeneration};
                    }
                    auto & genBuf = isShooterSide ? coverScratch->geometry.shooterRingMinGen : coverScratch->geometry.ringMinGen;
                    auto & stateBuf = isShooterSide ? coverScratch->geometry.shooterRingMinState : coverScratch->geometry.ringMinState;
                    const auto slot = unitIdx * coverScratch->sideCellCount + cell;
                    if (genBuf[slot] != stamp.generation)
                    {
                        const auto result = ringMinTurnStateInField(field, w, h, checkSq, minR, maxR);
                        if (result != UNIFIED_UNREACHABLE_COST && (result < 0 || result > std::numeric_limits<std::int16_t>::max()))
                            return result;
                        stateBuf[slot] = result == UNIFIED_UNREACHABLE_COST ? -1 : static_cast<std::int16_t>(result);
                        genBuf[slot] = stamp.generation;
                    }
                    return stateBuf[slot] < 0 ? UNIFIED_UNREACHABLE_COST : static_cast<std::int32_t>(stateBuf[slot]);
                }
            }
            return ringMinTurnStateInField(field, w, h, checkSq, minR, maxR);
        }

        static bool ringReachableSideCached(
            const std::vector<std::int32_t> & field, int w, int h, TilePoint checkSq,
            std::size_t unitIdx, int minR, int maxR, int cMove, int cMaxMoves, bool isShooterSide,
            UnifiedTeamEvaluator::CoverEvalScratch * coverScratch)
        {
            const std::int64_t rawLimit = static_cast<std::int64_t>(cMaxMoves) * static_cast<std::int64_t>(std::max(1, cMove));
            const std::int32_t maxAllowedState = rawLimit >= static_cast<std::int64_t>(UNIFIED_UNREACHABLE_COST)
                ? (UNIFIED_UNREACHABLE_COST - 1)
                : static_cast<std::int32_t>(rawLimit);
            return ringMinSideCached(field, w, h, checkSq, unitIdx, minR, maxR, isShooterSide, coverScratch) <=
                maxAllowedState;
        }

        static bool ringReachableCached(
            const std::vector<std::int32_t> & field,
            int w,
            int h,
            TilePoint checkSq,
            std::size_t defIdx,
            int minR,
            int maxR,
            int cMove,
            int cMaxMoves,
            UnifiedTeamEvaluator::CoverEvalScratch * coverScratch)
        {
            return ringReachableSideCached(
                field, w, h, checkSq, defIdx, minR, maxR, cMove, cMaxMoves, false, coverScratch);
        }

        static std::pair<TilePoint, TerrainDefenseRule> bestMeleeFiringSquareWithField(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & u,
            TilePoint targetSq,
            int uMove,
            int uMaxMoves,
            int uEffGrid,
            const std::vector<std::int32_t> * uTurnField)
        {
            const int w = self.m_local.width;
            const int h = self.m_local.height;
            if (uEffGrid < 0 || static_cast<std::size_t>(uEffGrid) >= self.m_local.grids.size())
                return {u.pos, fastDefenseAt(self, u.ki, u.pos)};
            const auto & grid = self.m_local.grids[static_cast<std::size_t>(uEffGrid)];
            const std::int64_t rawLimit = static_cast<std::int64_t>(std::max(1, uMaxMoves)) *
                static_cast<std::int64_t>(std::max(1, uMove));
            const std::int32_t maxAllowedState = rawLimit >= static_cast<std::int64_t>(UNIFIED_UNREACHABLE_COST)
                ? (UNIFIED_UNREACHABLE_COST - 1)
                : static_cast<std::int32_t>(rawLimit);
            bool foundReach = false;
            TilePoint bestReachSq = u.pos;
            TerrainDefenseRule bestReachDef{};
            bool foundAny = false;
            TilePoint bestAnySq = u.pos;
            TerrainDefenseRule bestAnyDef{};
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector sv = entryStep(dir);
                const TilePoint adj{targetSq.x + sv.dx, targetSq.y + sv.dy};
                if (adj.x < 0 || adj.x >= w || adj.y < 0 || adj.y >= h)
                    continue;
                if (!UnifiedTeamEvaluator::tileEnterable(grid, adj))
                    continue;
                const TerrainDefenseRule def = fastDefenseAt(self, u.ki, adj);
                const bool betterAny = !foundAny || def.stars > bestAnyDef.stars ||
                    (def.stars == bestAnyDef.stars && (adj.y < bestAnySq.y || (adj.y == bestAnySq.y && adj.x < bestAnySq.x)));
                if (betterAny)
                {
                    foundAny = true;
                    bestAnySq = adj;
                    bestAnyDef = def;
                }
                bool canReach = (adj == u.pos);
                if (!canReach && uTurnField != nullptr)
                {
                    const std::size_t cell = static_cast<std::size_t>(adj.y) * static_cast<std::size_t>(w) +
                        static_cast<std::size_t>(adj.x);
                    canReach = (cell < uTurnField->size() && (*uTurnField)[cell] <= maxAllowedState);
                }
                else if (!canReach && uMove > 0)
                {
                    const int st = self.unitTurnSteppedState(u.ki, u.pos, adj, uMove, false);
                    canReach = (st <= maxAllowedState);
                }
                if (canReach)
                {
                    const bool betterReach = !foundReach || def.stars > bestReachDef.stars ||
                        (def.stars == bestReachDef.stars && (adj.y < bestReachSq.y || (adj.y == bestReachSq.y && adj.x < bestReachSq.x)));
                    if (betterReach)
                    {
                        foundReach = true;
                        bestReachSq = adj;
                        bestReachDef = def;
                    }
                }
            }
            if (foundReach)
                return {bestReachSq, bestReachDef};
            if (foundAny)
                return {bestAnySq, bestAnyDef};
            return {u.pos, fastDefenseAt(self, u.ki, u.pos)};
        }

        static std::pair<TilePoint, TerrainDefenseRule> bestMeleeFiringSquareCached(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & u,
            TilePoint targetSq,
            int uMove,
            int uMaxMoves,
            int uEffGrid,
            const std::vector<std::int32_t> * uTurnField,
            UnifiedTeamEvaluator::CoverEvalScratch * coverScratch)
        {
            if (coverScratch == nullptr || u.ki == NO_UNIT)
                return bestMeleeFiringSquareWithField(self, u, targetSq, uMove, uMaxMoves, uEffGrid, uTurnField);
            using Scratch = UnifiedTeamEvaluator::CoverEvalScratch;
            const auto width = self.m_local.width;
            const auto height = self.m_local.height;
            constexpr auto maxCode = std::numeric_limits<std::uint16_t>::max();
            const auto fits = [&](TilePoint t) { return t.x >= 0 && t.x < width && t.y >= 0 && t.y < height; };
            if (!self.m_static || !self.m_static->flatDefenseValid || static_cast<std::size_t>(u.ki) >= self.m_static->unitCount ||
                self.m_cellCount > std::size_t{maxCode} + 1 ||
                !fits(u.pos) || !fits(targetSq) || static_cast<unsigned>(u.ki) > maxCode ||
                static_cast<unsigned>(uEffGrid) > maxCode || static_cast<unsigned>(uMove) > maxCode ||
                static_cast<unsigned>(uMaxMoves) > maxCode)
                return bestMeleeFiringSquareWithField(self, u, targetSq, uMove, uMaxMoves, uEffGrid, uTurnField);
            const auto cell = [&](TilePoint t) { return static_cast<std::uint16_t>(t.y * width + t.x); };
            const std::array<std::uint16_t, 6> key{static_cast<std::uint16_t>(u.ki), cell(u.pos), cell(targetSq),
                static_cast<std::uint16_t>(uEffGrid), static_cast<std::uint16_t>(uMove), static_cast<std::uint16_t>(uMaxMoves)};
            const std::uint8_t fieldTag = uTurnField ? 2 : 1;
            auto & cache = coverScratch->geometry.meleeSqCache;
            if (cache.empty()) cache.resize(Scratch::MELEE_SQ_CACHE_SETS);
            const auto packTile = [](TilePoint tile) {
                return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(tile.x)) <<
                        std::numeric_limits<std::uint32_t>::digits) | static_cast<std::uint32_t>(tile.y);
            };
            std::size_t hash = hashCombine(packTile(u.pos), packTile(targetSq));
            hash = hashCombine(hash, static_cast<std::size_t>(u.ki));
            hash = hashCombine(hash, static_cast<std::size_t>(uMaxMoves));
            constexpr auto setMask = Scratch::MELEE_SQ_CACHE_SETS - 1;
            constexpr auto wayMask = Scratch::MELEE_SQ_CACHE_WAYS - 1;
            const auto mixed = static_cast<std::uint64_t>(hash) * SPLITMIX_MUL1;
            auto & set = cache[(mixed >> SPLITMIX_SHIFT_3) & setMask];
            auto * replacement = &set[mixed & wayMask];
            for (auto & slot : set)
            {
                if (slot.fieldTag == fieldTag && slot.key == key)
                {
                    const int y = static_cast<int>(self.m_static->widthDivider.quotient(slot.resultCell));
                    const TilePoint sq{slot.resultCell - y * width, y};
                    return {sq, self.m_static->flatDefenseTable.at(static_cast<std::size_t>(u.ki), slot.resultCell)};
                }
                if (slot.fieldTag == 0)
                    replacement = &slot;
            }
            const auto result = bestMeleeFiringSquareWithField(self, u, targetSq, uMove, uMaxMoves, uEffGrid, uTurnField);
            *replacement = {key, cell(result.first), fieldTag};
            return result;
        }

        static UnifiedTeamEvaluator::CoverEvalScratch::SideUnitGeo getSideUnitGeo(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & u,
            std::size_t ui,
            bool isShooterSide,
            UnifiedTeamEvaluator::CoverEvalScratch * coverScratch)
        {
            const int rawMove = std::max(0, u.move);
            if (coverScratch != nullptr)
            {
                auto & vec = isShooterSide ? coverScratch->shooterGeo : coverScratch->defGeo;
                if (ui < vec.size())
                {
                    auto & g = vec[ui];
                    if (!g.ready || g.pos != u.pos || g.move != rawMove)
                    {
                        g.pos = u.pos;
                        g.move = rawMove;
                        g.effGrid = self.effectiveGridId(u.grid);
                        g.minStep = g.effGrid >= 0 ? self.gridMinStepCost(g.effGrid) : 0;
                        g.turnField = (rawMove > 0 && g.effGrid >= 0)
                            ? self.forwardTurnSteppedField(g.effGrid, u.pos, rawMove)
                            : nullptr;
                        g.ready = true;
                    }
                    return g;
                }
            }
            UnifiedTeamEvaluator::CoverEvalScratch::SideUnitGeo g{};
            g.pos = u.pos;
            g.move = rawMove;
            g.effGrid = self.effectiveGridId(u.grid);
            g.minStep = g.effGrid >= 0 ? self.gridMinStepCost(g.effGrid) : 0;
            g.turnField = (rawMove > 0 && g.effGrid >= 0)
                ? self.forwardTurnSteppedField(g.effGrid, u.pos, rawMove)
                : nullptr;
            g.ready = true;
            return g;
        }

        static bool isGridAllUnitStep(
            const UnifiedTeamEvaluator & self,
            int effGrid,
            UnifiedTeamEvaluator::CoverEvalScratch * coverScratch)
        {
            if (effGrid < 0 || static_cast<std::size_t>(effGrid) >= self.m_local.grids.size())
                return false;
            using State = UnifiedTeamEvaluator::CoverEvalScratch::GridUnitStepState;
            const std::size_t gid = static_cast<std::size_t>(effGrid);
            if (coverScratch != nullptr)
            {
                if (coverScratch->gridAllUnitStep.size() < self.m_local.grids.size())
                    coverScratch->gridAllUnitStep.resize(self.m_local.grids.size(), State::Unknown);
                if (coverScratch->gridAllUnitStep[gid] != State::Unknown)
                    return coverScratch->gridAllUnitStep[gid] == State::True;
            }
            const auto & grid = self.m_local.grids[gid];
            bool allUnit = (grid.maxEdgeCost() <= 1 && grid.width() > 0 && grid.height() > 0);
            if (allUnit)
            {
                const std::size_t cells = static_cast<std::size_t>(grid.width()) * static_cast<std::size_t>(grid.height());
                for (std::size_t cell = 0; cell < cells && allUnit; ++cell)
                {
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const std::int32_t c = grid.uncheckedCost(cell, dir);
                        if (c < 0 || c > 1)
                        {
                            allUnit = false;
                            break;
                        }
                    }
                }
            }
            if (coverScratch != nullptr)
                coverScratch->gridAllUnitStep[gid] = allUnit ? State::True : State::False;
            return allUnit;
        }

        static double fastWeaponBaseDamage(
            const UnifiedTeamEvaluator & self,
            int attKi,
            int defKi,
            int attMinR,
            int attMaxR,
            int range,
            UnifiedTeamEvaluator::CoverEvalScratch * coverScratch)
        {
            if (range == 1 || range == attMinR || coverScratch == nullptr || attKi < 0 || defKi < 0)
                return self.maxWeaponBaseDamage(attKi, defKi, range);
            if (self.m_fast && self.m_fast->hasRefilledAmmo &&
                static_cast<std::size_t>(attKi) < self.m_fast->ammoRefilledMask.size() &&
                self.m_fast->ammoRefilledMask[static_cast<std::size_t>(attKi)] != 0)
            {
                return self.maxWeaponBaseDamage(attKi, defKi, range);
            }
            const std::size_t uCount = self.m_local.units.size();
            if (static_cast<std::size_t>(attKi) >= uCount || static_cast<std::size_t>(defKi) >= uCount)
                return self.maxWeaponBaseDamage(attKi, defKi, range);
            if (range == attMaxR)
            {
                if (coverScratch->maxRangeDmgUnitCount != uCount)
                {
                    coverScratch->maxRangeDmgUnitCount = uCount;
                    coverScratch->maxRangeDmgCache.assign(uCount * uCount, -1.0);
                }
                const std::size_t flat = static_cast<std::size_t>(attKi) * uCount + static_cast<std::size_t>(defKi);
                double & cached = coverScratch->maxRangeDmgCache[flat];
                if (cached < 0.0)
                    cached = self.maxWeaponBaseDamage(attKi, defKi, range);
                return cached;
            }
            constexpr unsigned DMG_KEY_ATT_SHIFT = 32U;
            constexpr unsigned DMG_KEY_DEF_SHIFT = 16U;
            constexpr std::uint64_t DMG_KEY_LOW_MASK = 0xFFFFULL;
            constexpr std::size_t DMG_TABLE_INIT_CAP = 256;
            const std::uint64_t key =
                (static_cast<std::uint64_t>(static_cast<std::uint32_t>(attKi)) << DMG_KEY_ATT_SHIFT) |
                ((static_cast<std::uint64_t>(static_cast<std::uint32_t>(defKi)) & DMG_KEY_LOW_MASK) << DMG_KEY_DEF_SHIFT) |
                (static_cast<std::uint64_t>(static_cast<std::uint32_t>(range)) & DMG_KEY_LOW_MASK);
            auto & table = coverScratch->otherRangeDmgTable;
            if (table.empty())
                table.resize(DMG_TABLE_INIT_CAP);
            else if ((coverScratch->otherRangeDmgCount + 1) * 2 > table.size())
            {
                std::vector<UnifiedTeamEvaluator::CoverEvalScratch::OtherRangeDmgSlot> old = std::move(table);
                table.assign(old.size() * 2, {});
                const std::size_t rmask = table.size() - 1;
                for (const auto & e : old)
                {
                    if (!e.occupied)
                        continue;
                    std::size_t idx = static_cast<std::size_t>((e.key * SPLITMIX_MUL1) >> SPLITMIX_SHIFT_3) & rmask;
                    while (table[idx].occupied)
                        idx = (idx + 1) & rmask;
                    table[idx] = e;
                }
            }
            const std::size_t mask = table.size() - 1;
            std::size_t idx = static_cast<std::size_t>((key * SPLITMIX_MUL1) >> SPLITMIX_SHIFT_3) & mask;
            while (table[idx].occupied)
            {
                if (table[idx].key == key)
                    return table[idx].dmg;
                idx = (idx + 1) & mask;
            }
            const double val = self.maxWeaponBaseDamage(attKi, defKi, range);
            table[idx] = {key, val, true};
            ++coverScratch->otherRangeDmgCount;
            return val;
        }

        static void ensureSeeMeta(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch)
        {
            if (coverScratch.seeMetaGen == coverScratch.sideGen)
                return;
            coverScratch.seeMetaGen = coverScratch.sideGen;
            const std::size_t sCount = shooters.size();
            const std::size_t dCount = defenders.size();
            coverScratch.shootLiveCap.resize(sCount);
            coverScratch.shootSeeOrder.resize(sCount);
            coverScratch.shootStepReach.resize(sCount);
            for (std::size_t si = 0; si < sCount; ++si)
            {
                const auto & u = shooters[si];
                coverScratch.shootLiveCap[si] = unitLiveTotalCap(u, u.hp);
                coverScratch.shootSeeOrder[si] = si;
                int sr = 0;
                if (u.move > 0)
                {
                    const auto geo = getSideUnitGeo(self, u, si, true, &coverScratch);
                    sr = geo.minStep >= 1 ? (u.move / geo.minStep) : -1;
                }
                coverScratch.shootStepReach[si] = sr;
            }
            coverScratch.defLiveCap.resize(dCount);
            coverScratch.defSeeOrder.resize(dCount);
            coverScratch.defStepReach.resize(dCount);
            for (std::size_t di = 0; di < dCount; ++di)
            {
                const auto & u = defenders[di];
                coverScratch.defLiveCap[di] = unitLiveTotalCap(u, u.hp);
                coverScratch.defSeeOrder[di] = di;
                int sr = 0;
                if (u.move > 0)
                {
                    const auto geo = getSideUnitGeo(self, u, di, false, &coverScratch);
                    sr = geo.minStep >= 1 ? (u.move / geo.minStep) : -1;
                }
                coverScratch.defStepReach[di] = sr;
            }
            // Visit indirects then cheapest directs first so best.margin prunes expensive directs early.
            std::stable_sort(coverScratch.shootSeeOrder.begin(), coverScratch.shootSeeOrder.end(),
                [&](std::size_t a, std::size_t b) {
                    const bool aInd = shooters[a].maxR > 1;
                    const bool bInd = shooters[b].maxR > 1;
                    if (aInd != bInd)
                        return aInd;
                    return coverScratch.shootLiveCap[a] < coverScratch.shootLiveCap[b];
                });
            std::stable_sort(coverScratch.defSeeOrder.begin(), coverScratch.defSeeOrder.end(),
                [&](std::size_t a, std::size_t b) {
                    const bool aInd = defenders[a].maxR > 1;
                    const bool bInd = defenders[b].maxR > 1;
                    if (aInd != bInd)
                        return aInd;
                    return coverScratch.defLiveCap[a] < coverScratch.defLiveCap[b];
                });
            constexpr std::size_t MAX_MASK = UnifiedTeamEvaluator::CoverEvalScratch::SEE_DMG_MASK_MAX_UNITS;
            coverScratch.seeDmgMasksValid = (sCount <= MAX_MASK && dCount <= MAX_MASK);
            if (coverScratch.seeDmgMasksValid)
            {
                coverScratch.shootDmgByDefMask.assign(sCount, 0);
                coverScratch.defDmgByShootMask.assign(dCount, 0);
                for (std::size_t si = 0; si < sCount; ++si)
                {
                    const auto & s = shooters[si];
                    const bool sArmed = s.hasWeapons && s.hp > 0.0 && !(s.f1ShotsUsed > 0 && s.f1ShotsUsed >= s.maxAmmo);
                    if (!sArmed)
                        continue;
                    const std::uint64_t sBit = std::uint64_t{1} << si;
                    for (std::size_t di = 0; di < dCount; ++di)
                    {
                        if (self.maxWeaponBaseDamage(s.ki, defenders[di].ki, s.minR) > 0.0)
                            coverScratch.defDmgByShootMask[di] |= sBit;
                    }
                }
                for (std::size_t di = 0; di < dCount; ++di)
                {
                    const auto & d = defenders[di];
                    const bool dArmed = d.hasWeapons && d.hp > 0.0 && !(d.f1ShotsUsed > 0 && d.f1ShotsUsed >= d.maxAmmo);
                    if (!dArmed)
                        continue;
                    const std::uint64_t dBit = std::uint64_t{1} << di;
                    for (std::size_t si = 0; si < sCount; ++si)
                    {
                        if (self.maxWeaponBaseDamage(d.ki, shooters[si].ki, d.minR) > 0.0)
                            coverScratch.shootDmgByDefMask[si] |= dBit;
                    }
                }
            }
        }

        static MilliFunds foldSeeWithTail(std::span<const MilliFunds> gains, MilliFunds tail) noexcept
        {
            MilliFunds val = tail;
            for (std::size_t k = gains.size(); k > 0; --k)
                val = std::max<MilliFunds>(0, gains[k - 1] - val);
            return val;
        }

        struct SeeUsedUnits
        {
            explicit SeeUsedUnits(std::vector<std::uint64_t> & scratch, std::size_t count, bool useBits)
            {
                if (!useBits)
                {
                    scratch.resize((count + 63) / 64);
                    fallback = scratch;
                }
            }

            void reset(std::initializer_list<std::size_t> used)
            {
                bits = 0;
                std::fill(fallback.begin(), fallback.end(), 0);
                for (const std::size_t i : used)
                    set(i);
            }

            bool contains(std::size_t i) const noexcept
            {
                return fallback.empty() ? (bits & (std::uint64_t{1} << i)) != 0 : (fallback[i / 64] & (std::uint64_t{1} << (i % 64))) != 0;
            }

            void set(std::size_t i) noexcept
            {
                if (fallback.empty())
                    bits |= std::uint64_t{1} << i;
                else
                    fallback[i / 64] |= std::uint64_t{1} << (i % 64);
            }

            void unset(std::size_t i) noexcept
            {
                if (fallback.empty())
                    bits &= ~(std::uint64_t{1} << i);
                else
                    fallback[i / 64] &= ~(std::uint64_t{1} << (i % 64));
            }

            std::uint64_t bits{0};
            std::span<std::uint64_t> fallback;
        };

        struct IndirectSeeWitness
        {
            std::uint64_t available{0};
            std::uint64_t used{0};
        };

        static std::pair<bool, TilePoint> selectIndirectExposedSquare(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & u,
            std::size_t uIdx,
            TilePoint targetSq,
            int uMove,
            int uMaxMoves,
            int uEffGrid,
            const std::vector<std::int32_t> * uTurnField,
            std::span<const FwdUnitEntry> oppSide,
            const SeeUsedUnits & oppUsed,
            bool oppIsShooterSide,
            int nextTurn,
            int horizon,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            bool checkSafetyOnly = false,
            IndirectSeeWitness * witness = nullptr)
        {
            if (nextTurn >= horizon)
                return {true, u.pos};
            const int effMin = std::max(1, u.minR);
            const int effMax = std::max(effMin, u.maxR);
            auto & oppThreats = coverScratch.seeOppThreats;
            oppThreats.clear();
            bool wholeRingCovered = false;
            const auto & oppStepReach = oppIsShooterSide ? coverScratch.shootStepReach : coverScratch.defStepReach;
            const bool useDmgMask = coverScratch.seeDmgMasksValid && coverScratch.seeMetaGen == coverScratch.sideGen;
            const auto threatReach = [&](std::size_t oi) {
                const auto & opp = oppSide[oi];
                const int turns = std::max(1, nextTurn - opp.readyTurn + 1);
                const int moves = opp.canMoveAndFire ? turns : turns - 1;
                if (moves <= 0 || opp.move <= 0)
                    return opp.maxR;
                const int step = oi < oppStepReach.size() ? oppStepReach[oi] : -1;
                return step >= 0 ? step * moves + opp.maxR : -1;
            };
            std::uint64_t readyUsed = 0;
            const auto safeSquare = [&](TilePoint square) -> std::pair<bool, TilePoint> {
                if (witness != nullptr)
                {
                    *witness = {};
                    for (std::uint64_t scan = readyUsed; scan != 0; scan &= scan - 1)
                    {
                        const auto oi = static_cast<std::size_t>(std::countr_zero(scan));
                        const int reach = threatReach(oi);
                        if (reach < 0 || manhattanDistance(oppSide[oi].pos, square) <= reach)
                            witness->used |= std::uint64_t{1} << oi;
                    }
                }
                return {true, square};
            };
            if (useDmgMask)
            {
                const auto & dmgMasks = oppIsShooterSide ? coverScratch.defDmgByShootMask : coverScratch.shootDmgByDefMask;
                const std::uint64_t all = uIdx < dmgMasks.size() ? dmgMasks[uIdx] : 0;
                if (witness != nullptr)
                {
                    for (std::uint64_t scan = all & oppUsed.bits; scan != 0; scan &= scan - 1)
                    {
                        const auto oi = static_cast<std::size_t>(std::countr_zero(scan));
                        if (oppSide[oi].readyTurn <= nextTurn)
                            readyUsed |= std::uint64_t{1} << oi;
                    }
                    witness->used = readyUsed;
                }
                std::uint64_t mask = all & ~oppUsed.bits;
                while (mask != 0)
                {
                    const std::size_t oi = static_cast<std::size_t>(std::countr_zero(mask));
                    mask &= (mask - 1);
                    const auto & opp = oppSide[oi];
                    if (opp.readyTurn > nextTurn)
                        continue;
                    const int oMaxReach = threatReach(oi);
                    const auto bit = std::uint64_t{1} << oi;
                    if (witness != nullptr)
                        witness->available |= bit;
                    // Triangle inequality: if any single threat covers targetSq + effMax, no ring tile can be safe.
                    if (oMaxReach < 0 || manhattanDistance(opp.pos, targetSq) + effMax <= oMaxReach)
                    {
                        wholeRingCovered = true;
                        if (checkSafetyOnly)
                        {
                            if (witness != nullptr)
                                *witness = {bit, 0};
                            return {false, u.pos};
                        }
                    }
                    oppThreats.push_back({opp.pos, oMaxReach});
                }
            }
            else
            {
                for (std::size_t oi = 0; oi < oppSide.size(); ++oi)
                {
                    if (oppUsed.contains(oi))
                        continue;
                    const auto & opp = oppSide[oi];
                    if (!opp.hasWeapons || opp.hp <= 0.0 || opp.readyTurn > nextTurn)
                        continue;
                    if (opp.f1ShotsUsed > 0 && opp.f1ShotsUsed >= opp.maxAmmo)
                        continue;
                    if (self.maxWeaponBaseDamage(opp.ki, u.ki, opp.minR) <= 0.0)
                        continue;
                    const int oAvail = std::max(1, nextTurn - opp.readyTurn + 1);
                    const int oMaxMoves = opp.canMoveAndFire ? oAvail : (oAvail - 1);
                    int oMaxReach = opp.maxR;
                    if (oMaxMoves > 0 && opp.move > 0)
                    {
                        const int sr = oi < oppStepReach.size() ? oppStepReach[oi] : -1;
                        oMaxReach = sr >= 0 ? (sr * oMaxMoves + opp.maxR) : -1;
                    }
                    // Triangle inequality: if any single threat covers targetSq + effMax, no ring tile can be safe.
                    if (oMaxReach < 0 || manhattanDistance(opp.pos, targetSq) + effMax <= oMaxReach)
                    {
                        wholeRingCovered = true;
                        if (checkSafetyOnly)
                            return {false, u.pos};
                    }
                    oppThreats.push_back({opp.pos, oMaxReach});
                }
            }
            if (oppThreats.empty())
                return {true, u.pos};
            const int w = self.m_local.width;
            const int h = self.m_local.height;
            if (uEffGrid < 0 || static_cast<std::size_t>(uEffGrid) >= self.m_local.grids.size() || uTurnField == nullptr)
                return {false, u.pos};
            const auto & uGrid = self.m_local.grids[static_cast<std::size_t>(uEffGrid)];
            const std::int64_t rawLimit = static_cast<std::int64_t>(std::max(1, uMaxMoves)) *
                static_cast<std::int64_t>(std::max(1, uMove));
            const std::int32_t maxAllowedState = rawLimit >= static_cast<std::int64_t>(UNIFIED_UNREACHABLE_COST)
                ? (UNIFIED_UNREACHABLE_COST - 1)
                : static_cast<std::int32_t>(rawLimit);
            if (!wholeRingCovered)
            {
                // Fast O(|oppThreats|) check on u.pos before full ring scan: callers ignore the tile when anySafe is true.
                const int mdSelf = manhattanDistance(u.pos, targetSq);
                if (mdSelf >= effMin && mdSelf <= effMax && UnifiedTeamEvaluator::tileEnterable(uGrid, u.pos))
                {
                    bool anyInReach = false;
                    for (const auto & thr : oppThreats)
                    {
                        if (thr.maxReach < 0 || manhattanDistance(thr.pos, u.pos) <= thr.maxReach)
                        {
                            anyInReach = true;
                            break;
                        }
                    }
                    if (!anyInReach)
                        return safeSquare(u.pos);
                }
                // Probe the 4 outer cardinal ring tips before full 48-tile ring scan (exact when anySafe is true).
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector sv = entryStep(dir);
                    const TilePoint pr{targetSq.x + sv.dx * effMax, targetSq.y + sv.dy * effMax};
                    if (pr.x < 0 || pr.x >= w || pr.y < 0 || pr.y >= h)
                        continue;
                    const std::size_t pCell = static_cast<std::size_t>(pr.y) * static_cast<std::size_t>(w) +
                        static_cast<std::size_t>(pr.x);
                    if (pr != u.pos && (pCell >= uTurnField->size() || (*uTurnField)[pCell] > maxAllowedState))
                        continue;
                    if (!UnifiedTeamEvaluator::tileEnterable(uGrid, pr))
                        continue;
                    bool anyInReach = false;
                    for (const auto & thr : oppThreats)
                    {
                        if (thr.maxReach < 0 || manhattanDistance(thr.pos, pr) <= thr.maxReach)
                        {
                            anyInReach = true;
                            break;
                        }
                    }
                    if (!anyInReach)
                        return safeSquare(pr);
                }
            }
            const int y0 = std::max(0, targetSq.y - effMax);
            const int y1 = std::min(h - 1, targetSq.y + effMax);
            if (!wholeRingCovered && self.m_static && static_cast<std::size_t>(uEffGrid) < self.m_static->gridPlanes.size())
            {
                const auto & enterable = self.m_static->gridPlanes[uEffGrid].enterable;
                if (!enterable.words.empty())
                {
                    const auto interval = [](int origin, int lo, int hi) -> std::uint64_t {
                        const auto l = std::clamp(lo - origin, 0, 64);
                        const auto r = std::clamp(hi - origin + 1, 0, 64);
                        if (r <= l) return 0;
                        return (~std::uint64_t{0} << l) & (~std::uint64_t{0} >> (64 - r));
                    };
                    for (int y = y0; y <= y1; ++y)
                    {
                        const int dy = std::abs(y - targetSq.y);
                        const int radius = effMax - dy;
                        const int xmin = std::max(0, targetSq.x - radius);
                        const int xmax = std::min(w - 1, targetSq.x + radius);
                        for (int x = xmin; x <= xmax; x += 64)
                        {
                            auto safe = enterable.rowWord(x, y) & interval(x, xmin, xmax);
                            if (effMin > dy)
                                safe &= ~interval(x, targetSq.x - (effMin - dy - 1), targetSq.x + (effMin - dy - 1));
                            for (const auto & threat : oppThreats)
                            {
                                if (!safe) break;
                                const int span = threat.maxReach - std::abs(threat.pos.y - y);
                                if (threat.maxReach < 0) { safe = 0; break; }
                                if (span >= 0) safe &= ~interval(x, threat.pos.x - span, threat.pos.x + span);
                            }
                            while (safe)
                            {
                                const TilePoint sq{x + static_cast<int>(std::countr_zero(safe)), y};
                                const auto cell = static_cast<std::size_t>(y) * w + sq.x;
                                if (sq == u.pos || (cell < uTurnField->size() && (*uTurnField)[cell] <= maxAllowedState))
                                    return safeSquare(sq);
                                safe &= safe - 1;
                            }
                        }
                    }
                    if (checkSafetyOnly) return {false, u.pos};
                    wholeRingCovered = true;
                }
            }
            bool foundSq = false;
            TilePoint bestSq = u.pos;
            int bestMinOppDist = -1;
            int bestStars = -1;
            for (int sy = y0; sy <= y1; ++sy)
            {
                const int ady = std::abs(sy - targetSq.y);
                const int dxMax = effMax - ady;
                const int dxMin = std::max(0, effMin - ady);
                const int x0 = std::max(0, targetSq.x - dxMax);
                const int x1 = std::min(w - 1, targetSq.x + dxMax);
                const std::size_t rowOff = static_cast<std::size_t>(sy) * static_cast<std::size_t>(w);
                for (int sx = x0; sx <= x1; ++sx)
                {
                    if (std::abs(sx - targetSq.x) < dxMin)
                        continue;
                    const TilePoint sq{sx, sy};
                    const std::size_t cell = rowOff + static_cast<std::size_t>(sx);
                    if (sq != u.pos && (cell >= uTurnField->size() || (*uTurnField)[cell] > maxAllowedState))
                        continue;
                    if (!UnifiedTeamEvaluator::tileEnterable(uGrid, sq))
                        continue;
                    bool anyInReach = wholeRingCovered;
                    int minOppDist = std::numeric_limits<int>::max();
                    for (const auto & thr : oppThreats)
                    {
                        const int dOpp = manhattanDistance(thr.pos, sq);
                        if (dOpp < minOppDist)
                            minOppDist = dOpp;
                        if (!anyInReach && (thr.maxReach < 0 || dOpp <= thr.maxReach))
                            anyInReach = true;
                        if (anyInReach && (checkSafetyOnly || (foundSq && minOppDist < bestMinOppDist)))
                            break;
                    }
                    // Any reachable ring tile outside every remaining opponent's maxReach terminates next ply at 0.
                    if (!anyInReach)
                        return safeSquare(sq);
                    if (checkSafetyOnly || (foundSq && minOppDist < bestMinOppDist))
                        continue;
                    const int stars = fastDefenseAt(self, u.ki, sq).stars;
                    const bool better = !foundSq || minOppDist > bestMinOppDist ||
                        (minOppDist == bestMinOppDist && (stars > bestStars ||
                            (stars == bestStars && (sq.y < bestSq.y || (sq.y == bestSq.y && sq.x < bestSq.x)))));
                    if (better)
                    {
                        foundSq = true;
                        bestSq = sq;
                        bestMinOppDist = minOppDist;
                        bestStars = stars;
                    }
                }
            }
            return {false, foundSq ? bestSq : u.pos};
        }

        static MilliFunds coverRetaliationNetAtSquare(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & c,
            double cHp,
            const UnifiedTeamEvaluator::CoverEvalScratch::EligibleCoverDefender & ec,
            const FwdUnitEntry & att,
            double attPostHp,
            TilePoint checkSq,
            MilliFunds minRequiredNet,
            const CoverBlockerOcc & blockerOcc,
            UnifiedTeamEvaluator::CoverEvalScratch * coverScratch,
            double * cPostHpOut = nullptr,
            bool * cStationaryOut = nullptr)
        {
            if (cPostHpOut != nullptr)
                *cPostHpOut = cHp;
            if (cStationaryOut != nullptr)
                *cStationaryOut = false;
            if (cHp <= 0.0 || attPostHp <= 0.0)
                return 0;
            const int cMove = ec.move;
            const int cMaxMoves = ec.maxMoves;
            const int cMaxReach = ec.maxReach;
            const int cEffGrid = ec.effGrid;
            const auto * cTurnField = ec.turnField;
            const int md = manhattanDistance(c.pos, checkSq);
            const bool stationaryInRange = (md >= c.minR && md <= c.maxR) && (c.canMoveAndFire || !c.mustVacateProp);
            if (cStationaryOut != nullptr)
                *cStationaryOut = stationaryInRange;
            bool reaches = false;
            if (stationaryInRange)
            {
                reaches = true;
            }
            else if (cMove > 0 && cMaxMoves >= 1 && (cMaxReach < 0 || md <= cMaxReach))
            {
                const int effMin = std::max(1, c.minR);
                const int effMax = std::max(effMin, c.maxR);
                if (md >= effMin && md <= effMax)
                {
                    reaches = true;
                }
                else if (cMaxMoves == 1)
                {
                    const bool useThreatBitset = (effMin != 1 || effMax != 1) &&
                        self.m_static != nullptr && c.ki >= 0 &&
                        static_cast<std::size_t>(c.ki) < self.m_local.units.size() &&
                        self.m_static->unitThreat1TValid[static_cast<std::size_t>(c.ki)] != 0 &&
                        c.pos == self.m_local.units[static_cast<std::size_t>(c.ki)].tile &&
                        cMove == self.m_static->unitThreat1TMove[static_cast<std::size_t>(c.ki)];
                    if (cTurnField != nullptr && !useThreatBitset)
                    {
                        reaches = ringReachableCached(
                            *cTurnField, self.m_local.width, self.m_local.height, checkSq,
                            ec.idx, c.minR, c.maxR, cMove, 1, coverScratch);
                    }
                    else
                    {
                        reaches = self.unitThreatensInOneTurn(c.ki, c.pos, checkSq, cMove, c.minR, c.maxR);
                    }
                }
                else if (cTurnField != nullptr)
                {
                    reaches = ringReachableCached(
                        *cTurnField, self.m_local.width, self.m_local.height, checkSq,
                        ec.idx, c.minR, c.maxR, cMove, cMaxMoves, coverScratch);
                }
                else
                {
                    const int mt = self.unitAttackRingTurnSteppedTurns(c.ki, c.pos, checkSq, cMove, c.minR, c.maxR);
                    reaches = (mt < UNIFIED_UNREACHABLE_COST && mt <= cMaxMoves);
                }
            }
            if (!reaches)
                return 0;
            const bool usePrecompDist = !stationaryInRange || c.minR == c.maxR;
            const int cDist = usePrecompDist ? ec.moveDist : std::clamp(md, c.minR, c.maxR);
            const double wBase = usePrecompDist
                ? ec.moveBaseDmg
                : fastWeaponBaseDamage(self, c.ki, att.ki, c.minR, c.maxR, cDist, coverScratch);
            if (wBase <= 0.0)
                return 0;
            const TerrainDefenseRule checkDef = fastDefenseAt(self, att.ki, checkSq);
            const double rawW = terrainReducedDamage(checkDef, wBase, cHp, ceilHpSteps(attPostHp));
            const double wHit = engineShotDamage(rawW);
            if (wHit <= 0.0)
                return 0;
            const double sAfterW = engineHpAfterReply(attPostHp, wHit);
            const MilliFunds sLossW = combatCapitalLoss(att.cost, attPostHp, sAfterW) + lethalCargoLoss(att, sAfterW);
            // Skip bestMeleeFiringDefense when gross retaliation already falls short of minRequiredNet.
            if (sLossW < minRequiredNet)
                return 0;
            // Mobile 1-turn colliding cover defenders must respect shooter-side blocker occupancy on choke points.
            if (!stationaryInRange && !c.ignoresCollision && cMove > 0 && cMaxMoves == 1 &&
                blockerOcc.gen != 0 && blockerOcc.genGrid != nullptr && blockerOcc.kiGrid != nullptr)
            {
                if (!self.canMoverReachAttackOccupied(
                        c.ki, c.pos, checkSq, cMove, c.minR, c.maxR,
                        blockerOcc.gen, blockerOcc.ignoredTile, *blockerOcc.genGrid, *blockerOcc.kiGrid))
                {
                    return 0;
                }
            }
            MilliFunds wCtrLoss = 0;
            const bool attCanCtr = usePrecompDist ? ec.moveAttCanCtr : self.unitCanCounterAtDistance(att.ki, cDist);
            if (sAfterW > 0.0 && attCanCtr)
            {
                const double sCtrW = usePrecompDist
                    ? ec.moveAttCtrBase
                    : fastWeaponBaseDamage(self, att.ki, c.ki, att.minR, att.maxR, cDist, coverScratch);
                if (sCtrW > 0.0)
                {
                    TerrainDefenseRule cDef{};
                    if (stationaryInRange)
                    {
                        cDef = fastDefenseAt(self, c.ki, c.pos);
                    }
                    else if (cMove > 0 && cDist == 1)
                    {
                        const int w = self.m_local.width;
                        const int h = self.m_local.height;
                        if (coverScratch != nullptr && coverScratch->sideGen != 0 &&
                            ec.idx < coverScratch->sideDefCount && w > 0 && h > 0 &&
                            checkSq.x >= 0 && checkSq.x < w && checkSq.y >= 0 && checkSq.y < h)
                        {
                            const std::size_t sqCell = static_cast<std::size_t>(checkSq.y) * static_cast<std::size_t>(w) +
                                static_cast<std::size_t>(checkSq.x);
                            if (sqCell < coverScratch->sideCellCount)
                            {
                                const std::size_t slot = ec.idx * coverScratch->sideCellCount + sqCell;
                                if (coverScratch->meleeDefGen[slot] == coverScratch->sideGen)
                                    cDef = coverScratch->meleeRulePalette[coverScratch->meleeDefVal[slot]];
                                else
                                {
                                    cDef = meleeFiringDefenseWithField(self, c.ki, c.pos, checkSq, cMove, cEffGrid, cTurnField);
                                    auto & rules = coverScratch->meleeRulePalette;
                                    auto it = std::ranges::find_if(rules, [&](const TerrainDefenseRule & rule) {
                                        return rule == cDef && std::bit_cast<std::uint64_t>(rule.luck) == std::bit_cast<std::uint64_t>(cDef.luck);
                                    });
                                    const auto id = static_cast<std::size_t>(it - rules.begin());
                                    if (id <= std::numeric_limits<std::uint16_t>::max())
                                    {
                                        if (it == rules.end()) rules.push_back(cDef);
                                        coverScratch->meleeDefVal[slot] = static_cast<std::uint16_t>(id);
                                        coverScratch->meleeDefGen[slot] = coverScratch->sideGen;
                                    }
                                }
                            }
                            else
                            {
                                cDef = meleeFiringDefenseWithField(self, c.ki, c.pos, checkSq, cMove, cEffGrid, cTurnField);
                            }
                        }
                        else
                        {
                            cDef = meleeFiringDefenseWithField(self, c.ki, c.pos, checkSq, cMove, cEffGrid, cTurnField);
                        }
                    }
                    const double rawWC = sameActionCounterDamage(cDef, sCtrW, attPostHp, rawW, ceilHpSteps(cHp));
                    const double cAfterW = engineHpAfterReply(cHp, engineShotDamage(rawWC));
                    if (cPostHpOut != nullptr)
                        *cPostHpOut = cAfterW;
                    wCtrLoss = combatCapitalLoss(c.cost, cHp, cAfterW) + lethalCargoLoss(c, cAfterW);
                }
            }
            return std::max<MilliFunds>(0, sLossW - wCtrLoss);
        }

        using EligibleCoverDefender = UnifiedTeamEvaluator::CoverEvalScratch::EligibleCoverDefender;
        using SeePlyCandidate = UnifiedTeamEvaluator::CoverEvalScratch::SeePlyCandidate;
        using SeeBoundKind = UnifiedTeamEvaluator::CoverEvalScratch::SeeBoundKind;
        using SeeWitnessSlot = UnifiedTeamEvaluator::CoverEvalScratch::SeeWitnessSlot;
        using ThreatCacheSlot = UnifiedTeamEvaluator::CoverEvalScratch::ThreatCacheSlot;

        struct SeeWitnessMasks
        {
            std::uint64_t availShoot{0};
            std::uint64_t usedShoot{0};
            std::uint64_t availDef{0};
            std::uint64_t usedDef{0};

            void merge(const SeeWitnessMasks & o) noexcept
            {
                availShoot |= o.availShoot;
                usedShoot |= o.usedShoot;
                availDef |= o.availDef;
                usedDef |= o.usedDef;
            }

            void clampToEntry(std::uint64_t entryShoot, std::uint64_t entryDef) noexcept
            {
                availShoot &= ~entryShoot;
                usedShoot &= entryShoot;
                availDef &= ~entryDef;
                usedDef &= entryDef;
            }
        };

        static bool seeWitnessMatches(
            const SeeWitnessSlot & slot,
            std::uint64_t qUsedShoot,
            std::uint64_t qUsedDef) noexcept
        {
            return (qUsedShoot & slot.availShoot) == 0 &&
                (qUsedDef & slot.availDef) == 0 &&
                (qUsedShoot & slot.usedShoot) == slot.usedShoot &&
                (qUsedDef & slot.usedDef) == slot.usedDef;
        }

        static std::size_t seeMemoSetBase(std::uint64_t key) noexcept
        {
            constexpr std::size_t SET_MASK = UnifiedTeamEvaluator::CoverEvalScratch::SEE_MEMO_SETS - 1;
            const std::size_t setIdx = static_cast<std::size_t>((key * SPLITMIX_MUL1) >> SPLITMIX_SHIFT_3) & SET_MASK;
            return setIdx * UnifiedTeamEvaluator::CoverEvalScratch::SEE_MEMO_WAYS;
        }

        static std::size_t seePlyKMemoSetBase(std::uint64_t key, double hp) noexcept
        {
            constexpr std::size_t SET_MASK = UnifiedTeamEvaluator::CoverEvalScratch::SEE_PLYK_SETS - 1;
            const auto hpIndex = hp >= 0.0 && hp <= UNIT_HP_STEPS
                ? static_cast<std::uint64_t>(hp * HP_HUNDREDTHS_SCALE + 0.5)
                : UnifiedTeamEvaluator::ForwardCombatMemoState::doubleBits(hp);
            const auto hash = (key ^ (hpIndex * SPLITMIX_MUL2)) * SPLITMIX_MUL1;
            const std::size_t setIdx = static_cast<std::size_t>(hash >> SPLITMIX_SHIFT_3) & SET_MASK;
            return setIdx * UnifiedTeamEvaluator::CoverEvalScratch::SEE_MEMO_WAYS;
        }

        static void storeSeeWitnessSlot(
            UnifiedTeamEvaluator::CoverEvalScratch::WitnessTable & table,
            std::size_t base,
            std::uint32_t,
            std::uint64_t key,
            double hp,
            MilliFunds value,
            SeeBoundKind bound,
            const SeeWitnessMasks & w)
        {
            table.store(base, key, hp, value, bound, w.availShoot, w.usedShoot, w.availDef, w.usedDef);
        }

        static bool seeCandidateBetter(const SeePlyCandidate & a, const SeePlyCandidate & b) noexcept
        {
            // Law AR: positive guaranteed profit (safe indirect or immGain > discRisk) ranks by margin; exposed non-positive ranks by immGain so cheap chippers never block heavy responders.
            const bool aPos = a.margin > 0;
            const bool bPos = b.margin > 0;
            if (aPos != bPos)
                return aPos;
            if (aPos)
            {
                if (a.margin != b.margin)
                    return a.margin > b.margin;
                if (a.safe != b.safe)
                    return a.safe;
                if (a.immGain != b.immGain)
                    return a.immGain > b.immGain;
                if (a.risk != b.risk)
                    return a.risk < b.risk;
                return a.ki < b.ki;
            }
            if (a.immGain != b.immGain)
                return a.immGain > b.immGain;
            if (a.risk != b.risk)
                return a.risk < b.risk;
            return a.ki < b.ki;
        }

        static bool isTileSafeFromOppSide(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & u,
            std::size_t uIdx,
            TilePoint sq,
            std::span<const FwdUnitEntry> oppSide,
            const SeeUsedUnits & oppUsed,
            bool oppIsShooterSide,
            int nextTurn,
            int horizon,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            std::uint64_t * witnessAvailOut = nullptr,
            std::uint64_t * witnessUsedOut = nullptr)
        {
            if (nextTurn >= horizon)
                return true;
            const auto & oppStepReach = oppIsShooterSide ? coverScratch.shootStepReach : coverScratch.defStepReach;
            const bool useDmgMask = coverScratch.seeDmgMasksValid && coverScratch.seeMetaGen == coverScratch.sideGen;
            const int width = self.m_local.width;
            const int height = self.m_local.height;
            if (coverScratch.sideGen != 0 && sq.x >= 0 && sq.x < width && sq.y >= 0 && sq.y < height &&
                uIdx <= 255 && nextTurn >= 0 && nextTurn <= 255)
            {
                const auto cell = static_cast<std::size_t>(sq.y) * width + sq.x;
                if (cell <= 65535)
                {
                    if (coverScratch.threatCache.empty())
                        coverScratch.threatCache.resize(UnifiedTeamEvaluator::CoverEvalScratch::THREAT_CACHE_SLOTS);
                    const auto key = (std::uint64_t{oppIsShooterSide} << 32) | (static_cast<std::uint64_t>(uIdx) << 24) |
                        (static_cast<std::uint64_t>(nextTurn) << 16) | cell;
                    const auto index = ((key * SPLITMIX_MUL1) >> SPLITMIX_SHIFT_3) & (coverScratch.threatCache.size() - 1);
                    auto & entry = coverScratch.threatCache[index];
                    const bool wide = oppSide.size() > 64;
                    if (entry.gen != coverScratch.sideGen || entry.key != key)
                    {
                        entry.gen = coverScratch.sideGen;
                        entry.key = key;
                        entry.threatMask = 0;
                        if (wide)
                        {
                            if (coverScratch.wideThreatMasks.empty())
                                coverScratch.wideThreatMasks.resize(coverScratch.threatCache.size());
                            coverScratch.wideThreatMasks[index].assign((oppSide.size() + 63) / 64, 0);
                        }
                        const auto mark = [&](std::size_t oi) {
                            const auto & opp = oppSide[oi];
                            if (opp.readyTurn > nextTurn)
                                return;
                            const int available = std::max(1, nextTurn - opp.readyTurn + 1);
                            const int moves = available - !opp.canMoveAndFire;
                            int reach = opp.maxR;
                            if (moves > 0 && opp.move > 0)
                            {
                                const int step = oi < oppStepReach.size() ? oppStepReach[oi] : -1;
                                reach = step >= 0 ? step * moves + opp.maxR : -1;
                            }
                            if (reach < 0 || manhattanDistance(opp.pos, sq) <= reach)
                            {
                                auto & word = wide ? coverScratch.wideThreatMasks[index][oi / 64] : entry.threatMask;
                                word |= std::uint64_t{1} << (oi % 64);
                            }
                        };
                        if (useDmgMask)
                        {
                            const auto & masks = oppIsShooterSide ? coverScratch.defDmgByShootMask : coverScratch.shootDmgByDefMask;
                            auto candidates = uIdx < masks.size() ? masks[uIdx] : std::uint64_t{0};
                            while (candidates)
                            {
                                mark(std::countr_zero(candidates));
                                candidates &= candidates - 1;
                            }
                        }
                        else
                        {
                            for (std::size_t oi = 0; oi < oppSide.size(); ++oi)
                            {
                                const auto & opp = oppSide[oi];
                                if (opp.hasWeapons && opp.hp > 0.0 && !(opp.f1ShotsUsed > 0 && opp.f1ShotsUsed >= opp.maxAmmo) &&
                                    self.maxWeaponBaseDamage(opp.ki, u.ki, opp.minR) > 0.0)
                                    mark(oi);
                            }
                        }
                    }
                    if (wide)
                    {
                        const auto & words = coverScratch.wideThreatMasks[index];
                        for (std::size_t i = 0; i < words.size(); ++i)
                            if (words[i] & ~oppUsed.fallback[i])
                                return false;
                        return true;
                    }
                    const auto used = oppUsed.fallback.empty() ? oppUsed.bits : oppUsed.fallback.front();
                    const auto available = entry.threatMask & ~used;
                    if (available && witnessAvailOut != nullptr && useDmgMask)
                        *witnessAvailOut |= available & (0 - available);
                    if (!available && witnessUsedOut != nullptr && useDmgMask)
                        *witnessUsedOut |= entry.threatMask;
                    return available == 0;
                }
            }
            if (useDmgMask)
            {
                const auto & dmgMasks = oppIsShooterSide ? coverScratch.defDmgByShootMask : coverScratch.shootDmgByDefMask;
                std::uint64_t mask = uIdx < dmgMasks.size() ? dmgMasks[uIdx] : 0;
                std::uint64_t usedBits = 0;
                while (mask != 0)
                {
                    const std::size_t oi = static_cast<std::size_t>(std::countr_zero(mask));
                    mask &= (mask - 1);
                    const auto & opp = oppSide[oi];
                    if (opp.readyTurn > nextTurn)
                        continue;
                    const int oAvail = std::max(1, nextTurn - opp.readyTurn + 1);
                    const int oMaxMoves = opp.canMoveAndFire ? oAvail : (oAvail - 1);
                    int oMaxReach = opp.maxR;
                    if (oMaxMoves > 0 && opp.move > 0)
                    {
                        const int sr = oppStepReach[oi];
                        oMaxReach = sr >= 0 ? (sr * oMaxMoves + opp.maxR) : -1;
                    }
                    if (oMaxReach < 0 || manhattanDistance(opp.pos, sq) <= oMaxReach)
                    {
                        if (oppUsed.contains(oi))
                        {
                            usedBits |= (std::uint64_t{1} << oi);
                            continue;
                        }
                        if (witnessAvailOut != nullptr)
                            *witnessAvailOut |= (std::uint64_t{1} << oi);
                        return false;
                    }
                }
                if (witnessUsedOut != nullptr)
                    *witnessUsedOut |= usedBits;
                return true;
            }
            for (std::size_t oi = 0; oi < oppSide.size(); ++oi)
            {
                if (oppUsed.contains(oi))
                    continue;
                const auto & opp = oppSide[oi];
                if (!opp.hasWeapons || opp.hp <= 0.0 || opp.readyTurn > nextTurn)
                    continue;
                if (opp.f1ShotsUsed > 0 && opp.f1ShotsUsed >= opp.maxAmmo)
                    continue;
                if (self.maxWeaponBaseDamage(opp.ki, u.ki, opp.minR) <= 0.0)
                    continue;
                const int oAvail = std::max(1, nextTurn - opp.readyTurn + 1);
                const int oMaxMoves = opp.canMoveAndFire ? oAvail : (oAvail - 1);
                int oMaxReach = opp.maxR;
                if (oMaxMoves > 0 && opp.move > 0)
                {
                    const int sr = oi < oppStepReach.size() ? oppStepReach[oi] : -1;
                    oMaxReach = sr >= 0 ? (sr * oMaxMoves + opp.maxR) : -1;
                }
                if (oMaxReach < 0 || manhattanDistance(opp.pos, sq) <= oMaxReach)
                    return false;
            }
            return true;
        }

        static bool seePly2OrderBetter(const SeePlyCandidate & a, const SeePlyCandidate & b) noexcept
        {
            if (a.immGain != b.immGain)
                return a.immGain > b.immGain;
            if (a.isIndirect != b.isIndirect)
                return a.isIndirect;
            return a.ki < b.ki;
        }

        static bool evaluateSeeResponderCandidate(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & u,
            std::size_t ui,
            const FwdUnitEntry & prevVictim,
            double prevPostHp,
            MilliFunds maxVLoss,
            MilliFunds uCap0,
            TilePoint prevSq,
            const TerrainDefenseRule & vDef,
            int vHpSteps,
            bool isShooterTurn,
            int tK,
            int nextTurn,
            int horizon,
            MilliFunds remH,
            MilliFunds baseH, const TeamValueDetail::FastDivU64 & divider,
            std::span<const FwdUnitEntry> oppSide,
            const SeeUsedUnits & oppUsed,
            bool deferSafetyCheck,
            bool hasMarginFloor,
            MilliFunds marginFloor,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            SeePlyCandidate & out,
            bool hasExposedImmFloor = false,
            MilliFunds exposedImmFloor = 0,
            std::uint64_t * oppSafetyAvailOut = nullptr,
            std::uint64_t * oppSafetyUsedOut = nullptr,
            MilliFunds minImmGainExclusive = -1)
        {
            if (!u.hasWeapons || u.hp <= 0.0 || u.readyTurn > tK)
                return false;
            if (u.f1ShotsUsed > 0 && u.f1ShotsUsed >= u.maxAmmo)
                return false;
            const MilliFunds nextRemH = nextTurn < horizon ? static_cast<MilliFunds>(horizon - nextTurn) : 0;
            // Exact direct margin ceiling when marginFloor > 0: immGain - discRisk <= (vLoss*remH - uCap0*nextRemH + baseH - 1)/baseH.
            if (!deferSafetyCheck && u.maxR <= 1 && nextTurn < horizon)
            {
                if (hasMarginFloor && marginFloor > 0)
                {
                    const MilliFunds num = maxVLoss * remH - uCap0 * nextRemH;
                    if (num <= 0 || divider.signedQuotient(num + baseH - 1) < marginFloor)
                        return false;
                }
                else if (hasExposedImmFloor && exposedImmFloor > 0 && maxVLoss * remH <= uCap0 * nextRemH)
                {
                    // Safe-checked exposed direct prune: maxVLoss*remH <= uCap0*nextRemH proves margin <= 0 (never safe-positive).
                    if (divider.signedQuotient(maxVLoss * remH) < exposedImmFloor)
                        return false;
                }
            }
            const int md = manhattanDistance(u.pos, prevSq);
            const bool uStationary = (md >= u.minR && md <= u.maxR) && (u.canMoveAndFire || !u.mustVacateProp);
            const int availTurns = std::max(1, tK - u.readyTurn + 1);
            const int uMaxMoves = u.canMoveAndFire ? availTurns : (availTurns - 1);
            const int uMove = uMaxMoves > 0 ? std::max(0, u.move) : 0;
            if (!uStationary && (uMove <= 0 || uMaxMoves < 1))
                return false;
            const int moveDist = u.minR > 1 ? u.maxR : u.minR;
            const int uDist = uStationary ? std::clamp(md, u.minR, u.maxR) : moveDist;
            const double uBase = fastWeaponBaseDamage(self, u.ki, prevVictim.ki, u.minR, u.maxR, uDist, &coverScratch);
            if (uBase <= 0.0)
                return false;
            const double rawHit = terrainReducedDamage(vDef, uBase, u.hp, vHpSteps);
            const double hit = engineShotDamage(rawHit);
            if (hit <= 0.0)
                return false;
            const double vAfter = engineHpAfterReply(prevPostHp, hit);
            const MilliFunds vLoss = maxVLoss - unitLiveTotalCap(prevVictim, vAfter);
            if (minImmGainExclusive >= 0 && divider.signedQuotient(vLoss * remH) <= minImmGainExclusive)
                return false;
            if (!deferSafetyCheck)
            {
                if (hasMarginFloor && marginFloor > 0)
                {
                    if (divider.signedQuotient(vLoss * remH) < marginFloor)
                        return false;
                    if (u.maxR <= 1 && nextTurn < horizon)
                    {
                        const MilliFunds num = vLoss * remH - uCap0 * nextRemH;
                        if (num <= 0 || divider.signedQuotient(num + baseH - 1) < marginFloor)
                            return false;
                    }
                }
                else if (hasExposedImmFloor && exposedImmFloor > 0 && u.maxR <= 1 && nextTurn < horizon &&
                         vLoss * remH <= uCap0 * nextRemH)
                {
                    if (divider.signedQuotient(vLoss * remH) < exposedImmFloor)
                        return false;
                }
            }
            const int w = self.m_local.width;
            const int h = self.m_local.height;
            int uEffGrid = -1;
            const std::vector<std::int32_t> * uTurnField = nullptr;
            if (uMove > 0)
            {
                const auto uGeo = getSideUnitGeo(self, u, ui, isShooterTurn, &coverScratch);
                uEffGrid = uGeo.effGrid;
                uTurnField = uGeo.turnField;
                if (!uStationary)
                {
                    if (uEffGrid < 0)
                        return false;
                    if (uGeo.minStep >= 1 && md > (uMove / uGeo.minStep) * uMaxMoves + u.maxR)
                        return false;
                    bool reaches = false;
                    if (uTurnField != nullptr)
                    {
                        reaches = ringReachableSideCached(
                            *uTurnField, w, h, prevSq, ui, u.minR, u.maxR, uMove, uMaxMoves, isShooterTurn, &coverScratch);
                    }
                    else
                    {
                        const int mt = self.unitAttackRingTurnSteppedTurns(u.ki, u.pos, prevSq, uMove, u.minR, u.maxR);
                        reaches = (mt < UNIFIED_UNREACHABLE_COST && mt <= uMaxMoves);
                    }
                    if (!reaches)
                        return false;
                }
            }
            double uAfter = u.hp;
            MilliFunds uLiveAfter = uCap0;
            TilePoint meleeSq = INVALID_TILE;
            if (vAfter > 0.0 && self.unitCanCounterAtDistance(prevVictim.ki, uDist))
            {
                const double vCtrBase = fastWeaponBaseDamage(
                    self, prevVictim.ki, u.ki, prevVictim.minR, prevVictim.maxR, uDist, &coverScratch);
                if (vCtrBase > 0.0)
                {
                    TerrainDefenseRule uDef{};
                    if (uStationary)
                    {
                        uDef = fastDefenseAt(self, u.ki, u.pos);
                    }
                    else if (uDist == 1 && uMove > 0)
                    {
                        const auto [msq, mdef] = bestMeleeFiringSquareCached(
                            self, u, prevSq, uMove, uMaxMoves, uEffGrid, uTurnField, &coverScratch);
                        meleeSq = msq;
                        uDef = mdef;
                    }
                    const double rawCtr = sameActionCounterDamage(uDef, vCtrBase, prevPostHp, rawHit, ceilHpSteps(u.hp));
                    uAfter = engineHpAfterReply(u.hp, engineShotDamage(rawCtr));
                    uLiveAfter = unitLiveTotalCap(u, uAfter);
                }
            }
            const MilliFunds rawImmNet = vLoss - (uCap0 - uLiveAfter);
            if (rawImmNet <= 0)
                return false;
            const MilliFunds immGain = divider.signedQuotient(rawImmNet * remH);
            if (immGain <= 0)
                return false;
            // Margin cannot exceed immGain (risk >= 0), so skip indirect ring scan when immGain is strictly below positive best margin.
            if (!deferSafetyCheck && hasMarginFloor && marginFloor > 0 && immGain < marginFloor)
                return false;
            TilePoint nextSq = u.pos;
            bool isSafe = (uAfter <= 0.0 || nextTurn >= horizon);
            if (!deferSafetyCheck && !isSafe && u.maxR > 1)
            {
                if (uMove > 0 && uMaxMoves >= 1)
                {
                    // Defer full exposed-square selection until after the ply winner is chosen.
                    IndirectSeeWitness witness;
                    const bool needWitness = oppSafetyAvailOut != nullptr || oppSafetyUsedOut != nullptr;
                    isSafe = selectIndirectExposedSquare(
                        self, u, ui, prevSq, uMove, uMaxMoves, uEffGrid, uTurnField, oppSide, oppUsed,
                        !isShooterTurn, nextTurn, horizon, coverScratch, true, needWitness ? &witness : nullptr).first;
                    if (isSafe && oppSafetyUsedOut != nullptr)
                        *oppSafetyUsedOut |= witness.used;
                    else if (!isSafe && oppSafetyAvailOut != nullptr)
                        *oppSafetyAvailOut |= witness.available;
                }
                else
                {
                    isSafe = isTileSafeFromOppSide(
                        self, u, ui, u.pos, oppSide, oppUsed, !isShooterTurn, nextTurn, horizon, coverScratch,
                        oppSafetyAvailOut, oppSafetyUsedOut);
                }
            }
            // Law AR: scale exposed responder risk by (horizon - nextTurn)/baseH to match immGain horizon scaling.
            const MilliFunds uRisk = (deferSafetyCheck || isSafe)
                ? 0
                : (divider.signedQuotient(uLiveAfter * nextRemH));
            out = SeePlyCandidate{
                ui, u.ki, immGain - uRisk, immGain, uRisk, uAfter, nextSq, meleeSq,
                isSafe, u.maxR > 1, uStationary, uMove, uMaxMoves, uEffGrid, uTurnField};
            return true;
        }

        static std::pair<MilliFunds, SeeBoundKind> evaluateSeeTailFromPly(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::size_t ply,
            std::size_t prevVictimIdx,
            const FwdUnitEntry & prevVictim,
            double prevPostHp,
            TilePoint prevSq,
            int strikeTurn,
            int horizon,
            MilliFunds baseH, const TeamValueDetail::FastDivU64 & divider,
            SeeUsedUnits & usedShoot,
            SeeUsedUnits & usedDef,
            MilliFunds stopGe,
            MilliFunds stopLe,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            SeeWitnessMasks * witnessOut)
        {
            const int tK = strikeTurn + static_cast<int>(ply / 2);
            if (tK >= horizon)
            {
                if (witnessOut != nullptr)
                    *witnessOut = SeeWitnessMasks{};
                return {0, SeeBoundKind::Exact};
            }
            const bool canWitness = coverScratch.seeDmgMasksValid && coverScratch.seeMetaGen == coverScratch.sideGen;
            const auto curShootMask = usedShoot.bits;
            const auto curDefMask = usedDef.bits;
            const int w = self.m_local.width;
            const int h = self.m_local.height;
            constexpr std::size_t PK_KEY_MAX_U8 = 255;
            constexpr std::size_t PK_KEY_MAX_CELL = 65535;
            constexpr unsigned PK_KEY_TURN_SHIFT = 32;
            constexpr unsigned PK_KEY_PLY_SHIFT = 24;
            constexpr unsigned PK_KEY_UI_SHIFT = 16;
            bool canMemo = false;
            std::uint64_t pkKey = 0;
            std::size_t pkBase = 0;
            const std::uint32_t curSideGen = coverScratch.sideGen;
            if (canWitness && coverScratch.allowEvadeMemo && curSideGen != 0 &&
                w > 0 && h > 0 && prevSq.x >= 0 && prevSq.x < w && prevSq.y >= 0 && prevSq.y < h &&
                prevVictimIdx <= PK_KEY_MAX_U8 && ply <= PK_KEY_MAX_U8 &&
                strikeTurn >= 0 && static_cast<std::size_t>(strikeTurn) <= PK_KEY_MAX_U8)
            {
                const std::size_t sqCell = static_cast<std::size_t>(prevSq.y) * static_cast<std::size_t>(w) +
                    static_cast<std::size_t>(prevSq.x);
                if (sqCell <= PK_KEY_MAX_CELL)
                {

                    pkKey = (static_cast<std::uint64_t>(strikeTurn) << PK_KEY_TURN_SHIFT) |
                        (static_cast<std::uint64_t>(ply) << PK_KEY_PLY_SHIFT) |
                        (static_cast<std::uint64_t>(prevVictimIdx) << PK_KEY_UI_SHIFT) |
                        static_cast<std::uint64_t>(sqCell);
                    pkBase = seePlyKMemoSetBase(pkKey, prevPostHp);
                    canMemo = true;
                    auto hits = coverScratch.ply4Table.matches(pkBase, pkKey);
                    while (hits != 0)
                    {
                        const auto wi = std::countr_zero(hits);
                        hits &= hits - 1;
                        const auto slot = coverScratch.ply4Table[pkBase + wi];
                        if (slot.hp != prevPostHp)
                            continue;
                        if (!seeWitnessMatches(slot, curShootMask, curDefMask))
                            continue;
                        if (slot.bound == SeeBoundKind::Exact ||
                            (slot.bound == SeeBoundKind::LowerBound && stopGe > 0 && slot.value >= stopGe) ||
                            (slot.bound == SeeBoundKind::UpperBound && stopLe >= 0 && slot.value <= stopLe))
                        {
                            if (witnessOut != nullptr)
                                *witnessOut = {slot.availShoot, slot.usedShoot, slot.availDef, slot.usedDef};
                            return {slot.value, slot.bound};
                        }
                    }
                }
            }
            const int nextTurn = strikeTurn + static_cast<int>((ply + 1) / 2);
            const bool isShooterTurn = (ply % 2) == 0;
            const std::span<const FwdUnitEntry> activeSide = isShooterTurn ? shooters : defenders;
            const auto & activeOrder = isShooterTurn ? coverScratch.shootSeeOrder : coverScratch.defSeeOrder;
            const auto & activeCaps = isShooterTurn ? coverScratch.shootLiveCap : coverScratch.defLiveCap;
            auto & usedMask = isShooterTurn ? usedShoot : usedDef;
            const std::span<const FwdUnitEntry> oppSide = isShooterTurn ? defenders : shooters;
            const auto & oppUsed = isShooterTurn ? usedDef : usedShoot;
            const std::uint64_t curActiveMask = isShooterTurn ? curShootMask : curDefMask;
            const std::uint64_t curOppMask = isShooterTurn ? curDefMask : curShootMask;
            SeeWitnessMasks localW{};
            std::uint64_t & wAvailActive = isShooterTurn ? localW.availShoot : localW.availDef;
            std::uint64_t & wUsedActive = isShooterTurn ? localW.usedShoot : localW.usedDef;
            std::uint64_t & wAvailOpp = isShooterTurn ? localW.availDef : localW.availShoot;
            std::uint64_t & wUsedOpp = isShooterTurn ? localW.usedDef : localW.usedShoot;
            const MilliFunds remH = static_cast<MilliFunds>(horizon - tK);
            const MilliFunds prevVictimCap = unitLiveTotalCap(prevVictim, prevPostHp);
            if (stopLe >= 0)
            {
                const __int128 numerator = static_cast<__int128>(prevVictimCap) * remH;
                const __int128 cutoff = (static_cast<__int128>(stopLe) + 1) * baseH;
                if (numerator < cutoff)
                {
                    const MilliFunds maxGain = numerator <= std::numeric_limits<MilliFunds>::max()
                        ? static_cast<MilliFunds>(numerator) / baseH
                        : static_cast<MilliFunds>(numerator / baseH);
                    if (witnessOut != nullptr)
                        *witnessOut = {};
                    return {maxGain, SeeBoundKind::UpperBound};
                }
            }
            const TerrainDefenseRule vDef = fastDefenseAt(self, prevVictim.ki, prevSq);
            const int vHpSteps = ceilHpSteps(prevPostHp);
            bool foundBest = false;
            SeePlyCandidate best{};
            for (const std::size_t ui : activeOrder)
            {
                if (usedMask.contains(ui))
                    continue;
                SeePlyCandidate nextCand{};
                std::uint64_t sAvail = 0;
                std::uint64_t sUsed = 0;
                const MilliFunds bestImmFloor = foundBest ? best.immGain : 0;
                if (evaluateSeeResponderCandidate(
                        self, activeSide[ui], ui, prevVictim, prevPostHp, prevVictimCap, activeCaps[ui],
                        prevSq, vDef, vHpSteps, isShooterTurn, tK, nextTurn, horizon, remH, baseH, divider,
                        oppSide, oppUsed, false, foundBest && best.margin > 0, best.margin, coverScratch, nextCand,
                        foundBest && best.margin <= 0, bestImmFloor,
                        canWitness ? &sAvail : nullptr, canWitness ? &sUsed : nullptr))
                {
                    if (canWitness && activeSide[ui].maxR > 1)
                    {
                        wAvailOpp |= sAvail;
                        wUsedOpp |= (sUsed & curOppMask);
                    }
                    if (!foundBest || seeCandidateBetter(nextCand, best))
                    {
                        foundBest = true;
                        best = nextCand;
                    }
                }
            }
            if (canWitness)
            {
                if (foundBest)
                    wAvailActive |= (std::uint64_t{1} << best.ui);
                // Only currently used active units that could actually beat best belong in wUsedActive.
                const auto & dmgToVictim = isShooterTurn ? coverScratch.defDmgByShootMask : coverScratch.shootDmgByDefMask;
                const std::uint64_t victimDmgMask = prevVictimIdx < dmgToVictim.size() ? dmgToVictim[prevVictimIdx] : 0;
                std::uint64_t skipped = curActiveMask & victimDmgMask;
                while (skipped != 0)
                {
                    const std::size_t su = static_cast<std::size_t>(std::countr_zero(skipped));
                    skipped &= (skipped - 1);
                    SeePlyCandidate suCand{};
                    std::uint64_t suAvail = 0;
                    std::uint64_t suUsed = 0;
                    const MilliFunds bestImmFloor = foundBest ? best.immGain : 0;
                    if (evaluateSeeResponderCandidate(
                            self, activeSide[su], su, prevVictim, prevPostHp, prevVictimCap, activeCaps[su],
                            prevSq, vDef, vHpSteps, isShooterTurn, tK, nextTurn, horizon, remH, baseH, divider,
                            oppSide, oppUsed, false, foundBest && best.margin > 0, best.margin, coverScratch, suCand,
                            foundBest && best.margin <= 0, bestImmFloor,
                            &suAvail, &suUsed) &&
                        (!foundBest || seeCandidateBetter(suCand, best)))
                    {
                        wUsedActive |= (std::uint64_t{1} << su);
                    }
                    else if (activeSide[su].maxR > 1)
                    {
                        wAvailOpp |= suAvail;
                        wUsedOpp |= (suUsed & curOppMask);
                    }
                }
            }
            MilliFunds resVal = 0;
            SeeBoundKind resBound = SeeBoundKind::Exact;
            if (!foundBest)
            {
                resVal = 0;
                resBound = SeeBoundKind::Exact;
            }
            else if (best.safe)
            {
                resVal = best.immGain;
                resBound = SeeBoundKind::Exact;
            }
            else if (stopLe >= 0 && best.immGain <= stopLe)
            {
                resVal = best.immGain;
                resBound = SeeBoundKind::UpperBound;
            }
            else
            {
                const auto & bestU = activeSide[best.ui];
                const MilliFunds nextMaxGain = (nextTurn < horizon && best.uAfter > 0.0)
                    ? ((unitLiveTotalCap(bestU, best.uAfter) * static_cast<MilliFunds>(horizon - nextTurn)) / baseH)
                    : 0;
                const MilliFunds lbHere = best.immGain > nextMaxGain ? (best.immGain - nextMaxGain) : 0;
                if (stopGe > 0 && lbHere >= stopGe)
                {
                    resVal = lbHere;
                    resBound = SeeBoundKind::LowerBound;
                }
                else
                {
                    bool safeIndirect = false;
                    TilePoint nextSq = best.nextSq;
                    if (best.isIndirect && best.move > 0 && best.maxMoves >= 1)
                    {
                        IndirectSeeWitness witness;
                        const auto [anySafe, indSq] = selectIndirectExposedSquare(
                            self, bestU, best.ui, prevSq, best.move, best.maxMoves, best.effGrid, best.turnField,
                            oppSide, oppUsed, !isShooterTurn, nextTurn, horizon, coverScratch,
                            false, canWitness ? &witness : nullptr);
                        wUsedOpp |= witness.used;
                        if (!anySafe)
                            wAvailOpp |= witness.available;
                        safeIndirect = anySafe;
                        nextSq = indSq;
                    }
                    else if (!best.isIndirect && !best.stationary && best.move > 0 && best.maxMoves >= 1)
                    {
                        if (best.meleeSq != INVALID_TILE)
                        {
                            nextSq = best.meleeSq;
                        }
                        else
                        {
                            nextSq = bestMeleeFiringSquareCached(
                                self, bestU, prevSq,
                                best.move, best.maxMoves, best.effGrid, best.turnField, &coverScratch).first;
                        }
                    }
                    if (safeIndirect)
                    {
                        resVal = best.immGain;
                        resBound = SeeBoundKind::Exact;
                    }
                    else
                    {
                        usedMask.set(best.ui);
                        const MilliFunds childStopGe = (stopLe >= 0 && best.immGain > stopLe)
                            ? (best.immGain - stopLe) : best.immGain;
                        const MilliFunds childStopLe = (stopGe > 0 && best.immGain >= stopGe)
                            ? (best.immGain - stopGe) : -1;
                        SeeWitnessMasks childW{};
                        const auto [cVal, cBound] = evaluateSeeTailFromPly(
                            self, shooters, defenders, ply + 1, best.ui, bestU, best.uAfter, nextSq,
                            strikeTurn, horizon, baseH, divider, usedShoot, usedDef,
                            childStopGe, childStopLe, coverScratch, canWitness ? &childW : nullptr);
                        usedMask.unset(best.ui);
                        if (canWitness)
                            localW.merge(childW);
                        if (cBound == SeeBoundKind::Exact)
                        {
                            resVal = best.immGain > cVal ? (best.immGain - cVal) : 0;
                            resBound = SeeBoundKind::Exact;
                        }
                        else if (cBound == SeeBoundKind::LowerBound)
                        {
                            if (cVal >= best.immGain)
                            {
                                resVal = 0;
                                resBound = SeeBoundKind::Exact;
                            }
                            else
                            {
                                resVal = best.immGain - cVal;
                                resBound = SeeBoundKind::UpperBound;
                            }
                        }
                        else
                        {
                            resVal = best.immGain > cVal ? (best.immGain - cVal) : 0;
                            resBound = SeeBoundKind::LowerBound;
                        }
                    }
                }
            }
            if (canWitness)
            {
                localW.clampToEntry(curShootMask, curDefMask);
                if (canMemo)
                {
                    storeSeeWitnessSlot(
                        coverScratch.ply4Table, pkBase, curSideGen, pkKey, prevPostHp, resVal, resBound, localW);
                }
                if (witnessOut != nullptr)
                    *witnessOut = localW;
            }
            return {resVal, resBound};
        }

        static MilliFunds evaluateSeeLinearChainFromPly4(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::size_t si,
            std::size_t tgtIdx,
            std::size_t ecIdx,
            std::size_t candUi,
            const SeePlyCandidate & p3,
            const FwdUnitEntry & u3,
            TilePoint p3Sq,
            int strikeTurn,
            int horizon,
            MilliFunds baseH, const TeamValueDetail::FastDivU64 & divider,
            MilliFunds remNeeded,
            SeeUsedUnits & usedShoot,
            SeeUsedUnits & usedDef,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            SeeWitnessMasks * witnessOut)
        {
            usedShoot.reset({si, candUi});
            usedDef.reset({ecIdx, p3.ui});
            if (tgtIdx < defenders.size())
                usedDef.set(tgtIdx);
            constexpr std::size_t SEE_PLY4_START = 4;
            const MilliFunds stopLe = (p3.immGain >= remNeeded) ? (p3.immGain - remNeeded) : -1;
            const auto [ply4Loss, bound] = evaluateSeeTailFromPly(
                self, shooters, defenders, SEE_PLY4_START, p3.ui, u3, p3.uAfter, p3Sq,
                strikeTurn, horizon, baseH, divider, usedShoot, usedDef,
                p3.immGain, stopLe, coverScratch, witnessOut);
            (void)bound;
            return std::max<MilliFunds>(0, p3.immGain - ply4Loss);
        }

        static MilliFunds computeAlternatingSeeRetaliation(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::size_t si,
            std::size_t tgtIdx,
            const EligibleCoverDefender & ec,
            MilliFunds cNet,
            double cPostHp,
            bool cStationary,
            TilePoint fireSq,
            int strikeTurn,
            UnifiedTeamEvaluator::CoverEvalScratch * coverScratch,
            MilliFunds seeStopAt = -1,
            MilliFunds seeStopLe = -1)
        {
            if (cNet <= 0 || cPostHp <= 0.0 || shooters.size() < 2 || coverScratch == nullptr)
                return cNet;
            const int horizon = coverScratch->sideHorizon;
            const int t2 = strikeTurn + 1;
            if (horizon <= t2)
                return cNet;
            const MilliFunds stopTarget = (seeStopAt > 0 && seeStopAt < cNet) ? seeStopAt : cNet;
            const auto & c = defenders[ec.idx];
            const MilliFunds baseH = horizon - strikeTurn;
            const auto divider = TeamValueDetail::FastDivU64::prepared(baseH);
            const MilliFunds remH2 = horizon - t2;
            const MilliFunds cPostCap = unitLiveTotalCap(c, cPostHp);
            if (seeStopLe >= 0 && static_cast<__int128>(cPostCap) * remH2 <
                    (static_cast<__int128>(seeStopLe) + 1) * baseH)
                return cNet - seeStopLe;
            ensureSeeMeta(self, shooters, defenders, *coverScratch);
            const bool canWitness = coverScratch->seeDmgMasksValid && coverScratch->seeMetaGen == coverScratch->sideGen;
            SeeUsedUnits usedShoot(coverScratch->seeUsedShoot, shooters.size(), canWitness);
            SeeUsedUnits usedDef(coverScratch->seeUsedDef, defenders.size(), canWitness);
            usedShoot.reset({si});
            usedDef.reset({ec.idx});
            if (tgtIdx < defenders.size())
                usedDef.set(tgtIdx);
            const auto rootShootMask = usedShoot.bits;
            const auto rootDefMask = usedDef.bits;
            TilePoint startSq = c.pos;
            if (c.maxR > 1 && ec.move > 0 && ec.maxMoves >= 1)
            {
                const auto [anySafe, indSq] = selectIndirectExposedSquare(
                    self, c, ec.idx, fireSq, ec.move, ec.maxMoves, ec.effGrid, ec.turnField,
                    shooters, usedShoot, true, strikeTurn + 1, horizon, *coverScratch);
                if (anySafe)
                    return cNet;
                startSq = indSq;
            }
            else if (c.maxR <= 1 && !cStationary && ec.move > 0 && ec.maxMoves >= 1)
            {
                startSq = bestMeleeFiringSquareCached(
                    self, c, fireSq, ec.move, ec.maxMoves, ec.effGrid, ec.turnField, coverScratch).first;
            }
            const int w = self.m_local.width;
            const int h = self.m_local.height;
            constexpr std::size_t SEE_KEY_MAX_U8 = 255;
            constexpr std::size_t SEE_KEY_MAX_CELL = 65535;
            constexpr unsigned SEE_KEY_TURN_SHIFT = 24;
            constexpr unsigned SEE_KEY_EC_SHIFT = 16;
            std::uint64_t seeKey = 0;
            std::size_t seeBase = 0;
            bool canMemoSee = false;
            const std::uint32_t curSideGen = coverScratch->sideGen;
            if (canWitness && coverScratch->allowEvadeMemo && curSideGen != 0 &&
                w > 0 && h > 0 && startSq.x >= 0 && startSq.x < w && startSq.y >= 0 && startSq.y < h &&
                ec.idx <= SEE_KEY_MAX_U8 && strikeTurn >= 0 && static_cast<std::size_t>(strikeTurn) <= SEE_KEY_MAX_U8)
            {
                const std::size_t sqCell = static_cast<std::size_t>(startSq.y) * static_cast<std::size_t>(w) +
                    static_cast<std::size_t>(startSq.x);
                if (sqCell <= SEE_KEY_MAX_CELL)
                {

                    seeKey = (static_cast<std::uint64_t>(strikeTurn) << SEE_KEY_TURN_SHIFT) |
                        (static_cast<std::uint64_t>(ec.idx) << SEE_KEY_EC_SHIFT) |
                        static_cast<std::uint64_t>(sqCell);
                    seeBase = seeMemoSetBase(seeKey);
                    canMemoSee = true;
                    auto hits = coverScratch->seeTable.matches(seeBase, seeKey);
                    while (hits != 0)
                    {
                        const auto wi = std::countr_zero(hits);
                        hits &= hits - 1;
                        const auto slot = coverScratch->seeTable[seeBase + wi];
                        if (slot.hp != cPostHp)
                            continue;
                        if (!seeWitnessMatches(slot, rootShootMask, rootDefMask))
                            continue;
                        if (slot.bound == SeeBoundKind::Exact ||
                            (slot.bound == SeeBoundKind::LowerBound && slot.value >= stopTarget) ||
                            (slot.bound == SeeBoundKind::UpperBound && slot.value <= seeStopLe))
                        {
                            return std::max<MilliFunds>(0, cNet - slot.value);
                        }
                    }
                }
            }
            const TerrainDefenseRule cDef = fastDefenseAt(self, c.ki, startSq);
            const int cHpSteps = ceilHpSteps(cPostHp);
            auto & ply2Cands = coverScratch->seePly2Cands;
            ply2Cands.clear();
            for (std::size_t ui = 0; ui < shooters.size(); ++ui)
            {
                if (usedShoot.contains(ui))
                    continue;
                SeePlyCandidate cand{};
                if (evaluateSeeResponderCandidate(
                        self, shooters[ui], ui, c, cPostHp, cPostCap, coverScratch->shootLiveCap[ui],
                        startSq, cDef, cHpSteps, true, t2, t2, horizon, remH2, baseH, divider,
                        defenders, usedDef, true, false, 0, *coverScratch, cand,
                        false, 0, nullptr, nullptr, seeStopLe))
                {
                    ply2Cands.push_back(cand);
                }
            }
            // Pure max over Ply-2 responders is order-invariant; sorting by immGain desc enables immediate exact break.
            std::stable_sort(ply2Cands.begin(), ply2Cands.end(), seePly2OrderBetter);
            MilliFunds bestPly2Loss = 0;
            bool isExact = true;
            SeeWitnessMasks bestCandW{};
            SeeWitnessMasks allEvalW{};
            for (std::size_t ci = 0; ci < ply2Cands.size(); ++ci)
            {
                const SeePlyCandidate & cand = ply2Cands[ci];
                if (cand.immGain <= std::max(bestPly2Loss, seeStopLe))
                    break;
                const auto & candU = shooters[cand.ui];
                bool candSafe = cand.safe;
                TilePoint candNextSq = cand.nextSq;
                SeeWitnessMasks candW{};
                if (canWitness)
                    candW.availShoot |= (std::uint64_t{1} << cand.ui);
                const MilliFunds maxPly3 = (unitLiveTotalCap(candU, cand.uAfter) * remH2) / baseH;
                const MilliFunds minGuaranteedTrial = cand.immGain > maxPly3 ? (cand.immGain - maxPly3) : 0;
                if (!candSafe && minGuaranteedTrial >= stopTarget)
                {
                    // Guaranteed Ply-3 lower bound clears stopTarget without indirect ring scan or Plies 3..L.
                    if (minGuaranteedTrial > bestPly2Loss)
                    {
                        bestPly2Loss = minGuaranteedTrial;
                        bestCandW = candW;
                    }
                    isExact = false;
                    break;
                }
                if (!candSafe && cand.isIndirect)
                {
                    usedDef.reset({ec.idx});
                    if (tgtIdx < defenders.size())
                        usedDef.set(tgtIdx);
                    if (cand.move > 0 && cand.maxMoves >= 1)
                    {
                        IndirectSeeWitness witness;
                        const auto [anySafe, indSq] = selectIndirectExposedSquare(
                            self, candU, cand.ui, startSq, cand.move, cand.maxMoves, cand.effGrid, cand.turnField,
                            defenders, usedDef, false, t2, horizon, *coverScratch,
                            false, canWitness ? &witness : nullptr);
                        candSafe = anySafe;
                        candNextSq = indSq;
                        candW.usedDef |= witness.used;
                        if (!anySafe)
                            candW.availDef |= witness.available;
                    }
                    else
                    {
                        std::uint64_t sAvail = 0;
                        std::uint64_t sUsed = 0;
                        candSafe = isTileSafeFromOppSide(
                            self, candU, cand.ui, candU.pos, defenders, usedDef, false, t2, horizon, *coverScratch,
                            canWitness ? &sAvail : nullptr, canWitness ? &sUsed : nullptr);
                        if (canWitness)
                        {
                            candW.availDef |= sAvail;
                            candW.usedDef |= (sUsed & rootDefMask);
                        }
                    }
                }
                MilliFunds trialLoss = cand.immGain;
                if (!candSafe)
                {
                    if (!cand.isIndirect && !cand.stationary && cand.move > 0 && cand.maxMoves >= 1)
                    {
                        candNextSq = (cand.meleeSq != INVALID_TILE)
                            ? cand.meleeSq
                            : bestMeleeFiringSquareCached(
                                  self, candU, startSq,
                                  cand.move, cand.maxMoves, cand.effGrid, cand.turnField, coverScratch).first;
                    }
                    const MilliFunds u2CapH = maxPly3;
                    const MilliFunds waveStopAt = std::min(u2CapH, cand.immGain - std::max(bestPly2Loss, seeStopLe));
                    const std::uint64_t waveEntryShoot = canWitness ? (rootShootMask | (std::uint64_t{1} << cand.ui)) : 0;
                    const std::uint64_t waveEntryDef = rootDefMask;
                    bool hitPly3Memo = false;
                    bool canMemoP3 = false;
                    std::uint64_t p3Key = 0;
                    std::size_t p3Base = 0;
                    if (canWitness && coverScratch->allowEvadeMemo && curSideGen != 0 &&
                        w > 0 && h > 0 && candNextSq.x >= 0 && candNextSq.x < w && candNextSq.y >= 0 && candNextSq.y < h &&
                        cand.ui <= SEE_KEY_MAX_U8 && strikeTurn >= 0 && static_cast<std::size_t>(strikeTurn) <= SEE_KEY_MAX_U8)
                    {
                        const std::size_t sqCell = static_cast<std::size_t>(candNextSq.y) * static_cast<std::size_t>(w) +
                            static_cast<std::size_t>(candNextSq.x);
                        if (sqCell <= SEE_KEY_MAX_CELL)
                        {

                            p3Key = (static_cast<std::uint64_t>(strikeTurn) << SEE_KEY_TURN_SHIFT) |
                                (static_cast<std::uint64_t>(cand.ui) << SEE_KEY_EC_SHIFT) |
                                static_cast<std::uint64_t>(sqCell);
                            p3Base = seeMemoSetBase(p3Key);
                            canMemoP3 = true;
                            auto hits = coverScratch->ply3WaveTable.matches(p3Base, p3Key);
                            while (hits != 0)
                            {
                                const auto wi = std::countr_zero(hits);
                                hits &= hits - 1;
                                const auto slot = coverScratch->ply3WaveTable[p3Base + wi];
                                if (slot.hp != cand.uAfter)
                                    continue;
                                if (!seeWitnessMatches(slot, waveEntryShoot, waveEntryDef))
                                    continue;
                                if (slot.bound == SeeBoundKind::Exact)
                                {
                                    trialLoss = cand.immGain > slot.value ? (cand.immGain - slot.value) : 0;
                                    candW.merge({slot.availShoot, slot.usedShoot, slot.availDef, slot.usedDef});
                                    hitPly3Memo = true;
                                    break;
                                }
                                if (slot.bound == SeeBoundKind::LowerBound && slot.value >= waveStopAt)
                                {
                                    const MilliFunds capped = std::min(u2CapH, slot.value);
                                    trialLoss = cand.immGain > capped ? (cand.immGain - capped) : 0;
                                    candW.merge({slot.availShoot, slot.usedShoot, slot.availDef, slot.usedDef});
                                    hitPly3Memo = true;
                                    break;
                                }
                                if (slot.bound == SeeBoundKind::UpperBound &&
                                    cand.immGain > slot.value && (cand.immGain - slot.value) >= stopTarget)
                                {
                                    trialLoss = cand.immGain - slot.value;
                                    isExact = false;
                                    candW.merge({slot.availShoot, slot.usedShoot, slot.availDef, slot.usedDef});
                                    hitPly3Memo = true;
                                    break;
                                }
                            }
                        }
                    }
                    if (!hitPly3Memo)
                    {
                        // Law AS: polynomial Ply-3 multi-defender focus-fire wave mirroring Ply 1 (capped at u2CapH, non-locking).
                        usedShoot.reset({si, cand.ui});
                        usedDef.reset({ec.idx});
                        if (tgtIdx < defenders.size())
                            usedDef.set(tgtIdx);
                        const int t3Next = t2 + 1;
                        const TerrainDefenseRule u2Def = fastDefenseAt(self, candU.ki, candNextSq);
                        const int u2HpSteps = ceilHpSteps(cand.uAfter);
                        const MilliFunds u2PostCap = unitLiveTotalCap(candU, cand.uAfter);
                        auto & ply3Cands = coverScratch->seePly3Cands;
                        auto & ply3Exposed = coverScratch->seePly3Exposed;
                        ply3Cands.clear();
                        ply3Exposed.clear();
                        MilliFunds sumMaxP3 = 0;
                        for (std::size_t ui = 0; ui < defenders.size(); ++ui)
                        {
                            if (usedDef.contains(ui))
                                continue;
                            SeePlyCandidate p3Cand{};
                            if (evaluateSeeResponderCandidate(
                                    self, defenders[ui], ui, candU, cand.uAfter, u2PostCap, coverScratch->defLiveCap[ui],
                                    candNextSq, u2Def, u2HpSteps, false, t2, t3Next, horizon, remH2, baseH, divider,
                                    shooters, usedShoot, true, false, 0, *coverScratch, p3Cand))
                            {
                                checkedAdd(sumMaxP3, p3Cand.immGain);
                                ply3Cands.push_back(p3Cand);
                            }
                        }
                        SeeWitnessMasks waveW{};
                        SeeBoundKind waveBound = SeeBoundKind::Exact;
                        MilliFunds storedWaveVal = 0;
                        const std::uint64_t candDmgDef = (canWitness && cand.ui < coverScratch->shootDmgByDefMask.size())
                            ? coverScratch->shootDmgByDefMask[cand.ui] : 0;
                        const std::uint64_t skippedWaveDefs = waveEntryDef & candDmgDef;
                        if (ply3Cands.empty())
                        {
                            waveW.usedDef |= skippedWaveDefs;
                            waveBound = SeeBoundKind::Exact;
                            storedWaveVal = 0;
                        }
                        else
                        {
                            const MilliFunds minWaveTrial = cand.immGain > std::min(u2CapH, sumMaxP3)
                                ? (cand.immGain - std::min(u2CapH, sumMaxP3)) : 0;
                            if (minWaveTrial >= stopTarget)
                            {
                                trialLoss = minWaveTrial;
                                isExact = false;
                                waveW.usedDef |= skippedWaveDefs;
                                waveBound = SeeBoundKind::UpperBound;
                                storedWaveVal = std::min(u2CapH, sumMaxP3);
                            }
                            else
                            {
                                std::stable_sort(ply3Cands.begin(), ply3Cands.end(), seePly2OrderBetter);
                                MilliFunds waveGain = 0;
                                MilliFunds remMaxP3 = 0;
                                // Pass 3A: accumulate safe Ply-3 defenders first (zero Ply-4 calls).
                                for (std::size_t p3i = 0; p3i < ply3Cands.size(); ++p3i)
                                {
                                    const auto & p3 = ply3Cands[p3i];
                                    bool p3Safe = p3.safe;
                                    if (!p3Safe && p3.isIndirect)
                                    {
                                        const auto & u3 = defenders[p3.ui];
                                        if (p3.move > 0 && p3.maxMoves >= 1)
                                        {
                                            IndirectSeeWitness witness;
                                            p3Safe = selectIndirectExposedSquare(
                                                self, u3, p3.ui, candNextSq, p3.move, p3.maxMoves, p3.effGrid, p3.turnField,
                                                shooters, usedShoot, true, t3Next, horizon, *coverScratch,
                                                true, canWitness ? &witness : nullptr).first;
                                            if (p3Safe)
                                                waveW.usedShoot |= witness.used;
                                            else
                                                waveW.availShoot |= witness.available;
                                        }
                                        else
                                        {
                                            std::uint64_t sAvail = 0;
                                            std::uint64_t sUsed = 0;
                                            p3Safe = isTileSafeFromOppSide(
                                                self, u3, p3.ui, u3.pos, shooters, usedShoot, true, t3Next, horizon, *coverScratch,
                                                canWitness ? &sAvail : nullptr, canWitness ? &sUsed : nullptr);
                                            if (canWitness)
                                            {
                                                waveW.availShoot |= sAvail;
                                                waveW.usedShoot |= (sUsed & waveEntryShoot);
                                            }
                                        }
                                    }
                                    if (p3Safe)
                                    {
                                        if (canWitness)
                                            waveW.availDef |= (std::uint64_t{1} << p3.ui);
                                        checkedAdd(waveGain, p3.immGain);
                                        if (waveGain >= waveStopAt)
                                            break;
                                    }
                                    else
                                    {
                                        ply3Exposed.push_back({p3i});
                                        checkedAdd(remMaxP3, p3.immGain);
                                    }
                                }
                                MilliFunds remGuarP3 = 0;
                                if (waveGain < waveStopAt && remMaxP3 >= waveStopAt - waveGain)
                                {
                                    const MilliFunds remH3Next = horizon - t3Next;
                                    for (auto & exposed : ply3Exposed)
                                    {
                                        const auto & p3 = ply3Cands[exposed.candidateIndex];
                                        const MilliFunds postCap = unitLiveTotalCap(defenders[p3.ui], p3.uAfter);
                                        const __int128 numerator = static_cast<__int128>(postCap) * remH3Next;
                                        const MilliFunds maxReply = numerator <= std::numeric_limits<MilliFunds>::max()
                                            ? static_cast<MilliFunds>(numerator) / baseH
                                            : static_cast<MilliFunds>(numerator / baseH);
                                        exposed.minGain = std::max<MilliFunds>(0, p3.immGain - maxReply);
                                        checkedAdd(remGuarP3, exposed.minGain);
                                    }
                                    std::sort(ply3Exposed.begin(), ply3Exposed.end(), [](const auto & a, const auto & b) {
                                        if (a.minGain != b.minGain)
                                            return a.minGain > b.minGain;
                                        return a.candidateIndex < b.candidateIndex;
                                    });
                                }
                                bool usedWaveBound = false;
                                MilliFunds boundWaveMax = u2CapH;
                                // Pass 3B: evaluate exposed Ply-3 defenders via independent linear Ply 4..L chains.
                                if (waveGain < waveStopAt)
                                {
                                    for (std::size_t ei = 0; ei < ply3Exposed.size(); ++ei)
                                    {
                                        if (remGuarP3 >= waveStopAt - waveGain)
                                        {
                                            checkedAdd(waveGain, remGuarP3);
                                            if (canWitness)
                                            {
                                                for (std::size_t i = ei; i < ply3Exposed.size() && ply3Exposed[i].minGain > 0; ++i)
                                                    waveW.availDef |= std::uint64_t{1} << ply3Cands[ply3Exposed[i].candidateIndex].ui;
                                            }
                                            break;
                                        }
                                        const auto & exposed = ply3Exposed[ei];
                                        remGuarP3 -= exposed.minGain;
                                        const MilliFunds maxReachWave = std::min(u2CapH, waveGain + remMaxP3);
                                        const MilliFunds minTrialNow = cand.immGain > maxReachWave
                                            ? (cand.immGain - maxReachWave) : 0;
                                        if (minTrialNow >= stopTarget)
                                        {
                                            trialLoss = minTrialNow;
                                            isExact = false;
                                            usedWaveBound = true;
                                            boundWaveMax = maxReachWave;
                                            break;
                                        }
                                        const auto & p3 = ply3Cands[exposed.candidateIndex];
                                        const auto & u3 = defenders[p3.ui];
                                        TilePoint p3Sq = p3.nextSq;
                                        if (p3.isIndirect && p3.move > 0 && p3.maxMoves >= 1)
                                        {
                                            usedShoot.reset({si, cand.ui});
                                            IndirectSeeWitness witness;
                                            p3Sq = selectIndirectExposedSquare(
                                                self, u3, p3.ui, candNextSq, p3.move, p3.maxMoves, p3.effGrid, p3.turnField,
                                                shooters, usedShoot, true, t3Next, horizon, *coverScratch,
                                                false, canWitness ? &witness : nullptr).second;
                                            waveW.availShoot |= witness.available;
                                            waveW.usedShoot |= witness.used;
                                        }
                                        else if (!p3.isIndirect && !p3.stationary && p3.move > 0 && p3.maxMoves >= 1)
                                        {
                                            p3Sq = (p3.meleeSq != INVALID_TILE)
                                                ? p3.meleeSq
                                                : bestMeleeFiringSquareCached(
                                                      self, u3, candNextSq,
                                                      p3.move, p3.maxMoves, p3.effGrid, p3.turnField, coverScratch).first;
                                        }
                                        const MilliFunds remNeeded = waveStopAt - waveGain - remGuarP3;
                                        SeeWitnessMasks p4W{};
                                        const MilliFunds p3Net = evaluateSeeLinearChainFromPly4(
                                            self, shooters, defenders, si, tgtIdx, ec.idx, cand.ui, p3, u3, p3Sq,
                                            strikeTurn, horizon, baseH, divider, remNeeded, usedShoot, usedDef,
                                            *coverScratch, canWitness ? &p4W : nullptr);
                                        if (canWitness)
                                        {
                                            waveW.availShoot |= p4W.availShoot;
                                            waveW.usedShoot |= (p4W.usedShoot & waveEntryShoot);
                                            waveW.availDef |= p4W.availDef;
                                            waveW.usedDef |= (p4W.usedDef & waveEntryDef);
                                        }
                                        remMaxP3 = remMaxP3 >= p3.immGain ? (remMaxP3 - p3.immGain) : 0;
                                        if (p3Net > 0)
                                        {
                                            if (canWitness)
                                                waveW.availDef |= (std::uint64_t{1} << p3.ui);
                                            checkedAdd(waveGain, p3Net);
                                        }
                                        if (waveGain >= waveStopAt)
                                            break;
                                    }
                                }
                                if (usedWaveBound)
                                {
                                    waveBound = SeeBoundKind::UpperBound;
                                    storedWaveVal = boundWaveMax;
                                    waveW.usedDef |= skippedWaveDefs;
                                }
                                else
                                {
                                    const MilliFunds cappedWave = std::min(u2CapH, waveGain);
                                    trialLoss = cand.immGain > cappedWave ? (cand.immGain - cappedWave) : 0;
                                    if (waveGain >= u2CapH)
                                    {
                                        waveBound = SeeBoundKind::Exact;
                                        storedWaveVal = u2CapH;
                                    }
                                    else if (waveGain >= waveStopAt)
                                    {
                                        waveBound = SeeBoundKind::LowerBound;
                                        storedWaveVal = waveGain;
                                    }
                                    else
                                    {
                                        waveBound = SeeBoundKind::Exact;
                                        storedWaveVal = waveGain;
                                        waveW.usedDef |= skippedWaveDefs;
                                    }
                                }
                            }
                        }
                        if (canWitness)
                        {
                            waveW.clampToEntry(waveEntryShoot, waveEntryDef);
                            if (canMemoP3)
                            {
                                storeSeeWitnessSlot(
                                    coverScratch->ply3WaveTable, p3Base, curSideGen, p3Key, cand.uAfter,
                                    storedWaveVal, waveBound, waveW);
                            }
                            candW.merge(waveW);
                        }
                    }
                }
                if (canWitness)
                    allEvalW.merge(candW);
                if (trialLoss > bestPly2Loss)
                {
                    bestPly2Loss = trialLoss;
                    bestCandW = candW;
                }
                if (bestPly2Loss >= stopTarget)
                {
                    if (ci + 1 < ply2Cands.size() && ply2Cands[ci + 1].immGain > bestPly2Loss)
                        isExact = false;
                    break;
                }
            }
            const bool stoppedBelowCeiling = isExact && bestPly2Loss <= seeStopLe;
            const MilliFunds reportedLoss = stoppedBelowCeiling ? seeStopLe : bestPly2Loss;
            if (canMemoSee)
            {
                SeeWitnessMasks storeW = isExact ? allEvalW : bestCandW;
                if (isExact && ec.idx < coverScratch->defDmgByShootMask.size() &&
                    (coverScratch->defDmgByShootMask[ec.idx] & rootShootMask) != 0)
                {
                    SeePlyCandidate siCand{};
                    if (evaluateSeeResponderCandidate(
                            self, shooters[si], si, c, cPostHp, cPostCap, coverScratch->shootLiveCap[si],
                            startSq, cDef, cHpSteps, true, t2, t2, horizon, remH2, baseH, divider,
                            defenders, usedDef, true, false, 0, *coverScratch, siCand) &&
                        siCand.immGain > reportedLoss)
                    {
                        storeW.usedShoot |= rootShootMask;
                    }
                }
                storeW.clampToEntry(rootShootMask, rootDefMask);
                storeSeeWitnessSlot(
                    coverScratch->seeTable, seeBase, curSideGen, seeKey, cPostHp, reportedLoss,
                    stoppedBelowCeiling ? SeeBoundKind::UpperBound :
                        (isExact ? SeeBoundKind::Exact : SeeBoundKind::LowerBound), storeW);
            }
            return std::max<MilliFunds>(0, cNet - reportedLoss);
        }

        static void ensureShooterCoverBase(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> defenders,
            std::size_t attIdx,
            const FwdUnitEntry & att,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch)
        {
            if (attIdx >= coverScratch.coverBaseReady.size() || coverScratch.coverBaseReady[attIdx] != 0)
                return;
            coverScratch.coverBaseReady[attIdx] = 1;
            auto & list = coverScratch.coverBaseByShooter[attIdx];
            list.clear();
            for (std::size_t ci = 0; ci < defenders.size(); ++ci)
            {
                const auto & c = defenders[ci];
                if (!c.hasWeapons || c.hp <= 0.0)
                    continue;
                if (c.f1ShotsUsed > 0 && c.f1ShotsUsed >= c.maxAmmo)
                    continue;
                const double cBase = self.maxWeaponBaseDamage(c.ki, att.ki, c.minR);
                if (cBase <= 0.0)
                    continue;
                const auto cGeo = getSideUnitGeo(self, c, ci, false, &coverScratch);
                const int cRawMove = cGeo.move;
                const int cEffGrid = cGeo.effGrid;
                const int cMinStep = cGeo.minStep;
                const std::vector<std::int32_t> * cTurnField = cGeo.turnField;
                const int moveDist = c.minR > 1 ? c.maxR : c.minR;
                const double moveBaseDmg = (moveDist == c.minR)
                    ? cBase
                    : fastWeaponBaseDamage(self, c.ki, att.ki, c.minR, c.maxR, moveDist, &coverScratch);
                const bool moveAttCanCtr = self.unitCanCounterAtDistance(att.ki, moveDist);
                const double moveAttCtrBase = moveAttCanCtr
                    ? fastWeaponBaseDamage(self, att.ki, c.ki, att.minR, att.maxR, moveDist, &coverScratch)
                    : 0.0;
                list.push_back(UnifiedTeamEvaluator::CoverEvalScratch::ShooterCoverBase{
                    ci, cRawMove, cEffGrid, cMinStep, cBase, cTurnField,
                    moveDist, moveBaseDmg, moveAttCanCtr, moveAttCtrBase});
            }
        }

        static void collectEligibleCoverDefenders(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> defenders,
            std::size_t attIdx,
            std::size_t tgtIdx,
            std::span<const std::uint8_t> coverClaimed,
            const FwdUnitEntry & att,
            double attPostHp,
            int coverTurnBudget,
            TilePoint anchorPos,
            int anchorRadius,
            bool hasMinDefBound,
            const TerrainDefenseRule & minDefRule,
            MilliFunds & sumMaxGrossPostOut,
            MilliFunds & sumMaxGrossFullOut,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch)
        {
            auto & out = coverScratch.eligibleCovers;
            out.clear();
            sumMaxGrossPostOut = 0;
            sumMaxGrossFullOut = 0;
            ensureShooterCoverBase(self, defenders, attIdx, att, coverScratch);
            if (attIdx >= coverScratch.coverBaseByShooter.size())
                return;
            const int tgtKi = defenders[tgtIdx].ki;
            const int effBudget = std::max(1, coverTurnBudget);
            const int attPostSteps = ceilHpSteps(attPostHp);
            const int attFullSteps = ceilHpSteps(att.hp);
            for (const auto & base : coverScratch.coverBaseByShooter[attIdx])
            {
                const std::size_t ci = base.idx;
                if (ci == tgtIdx || (!coverClaimed.empty() && coverClaimed[ci] != 0))
                    continue;
                const auto & c = defenders[ci];
                if (c.ki == tgtKi || c.readyTurn > effBudget)
                    continue;
                // Causal cover budget scales with strike turn ft: directs get ft moves, indirects get ft - 1 setup moves.
                const int availTurns = std::max(1, effBudget - c.readyTurn + 1);
                const int cMaxMoves = c.canMoveAndFire ? availTurns : (availTurns - 1);
                const int cMove = cMaxMoves > 0 ? base.move : 0;
                int cMaxReach = -1;
                if (cMove > 0 && base.minStep >= 1)
                    cMaxReach = (cMove / base.minStep) * cMaxMoves + c.maxR;
                else if (cMove == 0)
                    cMaxReach = c.maxR;
                if (anchorRadius >= 0 && cMaxReach >= 0 && manhattanDistance(c.pos, anchorPos) > anchorRadius + cMaxReach)
                    continue;
                MilliFunds maxGrossPost = 0;
                MilliFunds maxGrossFull = 0;
                if (hasMinDefBound)
                {
                    const double hPost = engineShotDamage(terrainReducedDamage(minDefRule, base.baseDmg, c.hp, attPostSteps));
                    if (hPost > 0.0)
                    {
                        const double afterPost = engineHpAfterReply(attPostHp, hPost);
                        maxGrossPost = combatCapitalLoss(att.cost, attPostHp, afterPost) + lethalCargoLoss(att, afterPost);
                    }
                    const double hFull = engineShotDamage(terrainReducedDamage(minDefRule, base.baseDmg, c.hp, attFullSteps));
                    if (hFull > 0.0)
                    {
                        const double afterFull = engineHpAfterReply(att.hp, hFull);
                        maxGrossFull = combatCapitalLoss(att.cost, att.hp, afterFull) + lethalCargoLoss(att, afterFull);
                    }
                    checkedAdd(sumMaxGrossPostOut, maxGrossPost);
                    checkedAdd(sumMaxGrossFullOut, maxGrossFull);
                }
                const std::vector<std::int32_t> * cTurnField = cMove > 0 ? base.turnField : nullptr;
                out.push_back(EligibleCoverDefender{
                    ci, cMove, cMaxMoves, base.effGrid, cMaxReach, base.baseDmg,
                    maxGrossPost, maxGrossFull, cTurnField,
                    base.moveDist, base.moveBaseDmg, base.moveAttCanCtr, base.moveAttCtrBase});
            }
        }

        static MilliFunds evaluateCoverPenaltyAtSquare(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> shooters,
            std::size_t si,
            std::span<const FwdUnitEntry> defenders,
            std::size_t tgtIdx,
            int strikeTurn,
            std::span<const EligibleCoverDefender> eligibleCovers,
            double attPostHp,
            MilliFunds arcNet,
            TilePoint fireSq,
            MilliFunds skipIfRawLeq,
            const CoverBlockerOcc & blockerOcc,
            std::vector<std::pair<MilliFunds, std::size_t>> & threatsScratch,
            std::vector<UnifiedTeamEvaluator::CoverEvalScratch::CoverContributor> * contributorsOut,
            UnifiedTeamEvaluator::CoverEvalScratch * coverScratch = nullptr,
            bool hasMinDefBound = false,
            bool useFullGross = false,
            MilliFunds totalMaxGross = 0,
            bool allowSelfTileCover = false)
        {
            // At strikeTurn >= 2, Turn-0 defOccGen is gated off so cover defenders are not frozen on c.pos and still cover it.
            const bool effectiveAllowSelfTile = allowSelfTileCover || strikeTurn >= 2;
            const auto & att = shooters[si];
            const MilliFunds maxPen = std::min(arcNet, unitLiveTotalCap(att, attPostHp));
            if (maxPen <= 0)
            {
                if (contributorsOut != nullptr)
                    contributorsOut->clear();
                return 0;
            }
            if (contributorsOut == nullptr)
            {
                const bool useRemBound = hasMinDefBound && totalMaxGross < std::numeric_limits<MilliFunds>::max();
                MilliFunds remMaxGross = totalMaxGross;
                MilliFunds sumRaw = 0;
                MilliFunds sumGuar = 0;
                MilliFunds rawSum = 0;
                MilliFunds remGuar = 0;
                MilliFunds remRaw = 0;
                std::vector<UnifiedTeamEvaluator::CoverEvalScratch::PendingSeeCover> localPending;
                auto & pending = coverScratch != nullptr ? coverScratch->pendingSeeCovers : localPending;
                pending.clear();
                const bool seeCanMitigate = (coverScratch != nullptr && shooters.size() >= 2 &&
                    coverScratch->sideHorizon > strikeTurn + 1);
                const MilliFunds baseH = seeCanMitigate
                    ? static_cast<MilliFunds>(coverScratch->sideHorizon - strikeTurn) : 1;
                const MilliFunds nextH = seeCanMitigate
                    ? static_cast<MilliFunds>(coverScratch->sideHorizon - (strikeTurn + 1)) : 0;
                // Pass 1 (zero SEE calls): accumulate exact raw upper bound and guaranteed SEE lower bound across covers.
                for (std::size_t ei = 0; ei < eligibleCovers.size(); ++ei)
                {
                    const auto & ec = eligibleCovers[ei];
                    if (useRemBound)
                    {
                        const MilliFunds ecBound = useFullGross ? ec.maxGrossFull : ec.maxGrossPost;
                        remMaxGross = remMaxGross >= ecBound ? (remMaxGross - ecBound) : 0;
                    }
                    const auto & c = defenders[ec.idx];
                    if (c.pos != fireSq || effectiveAllowSelfTile)
                    {
                        double cPostHp = c.hp;
                        bool cStationary = false;
                        const MilliFunds cRawNet = coverRetaliationNetAtSquare(
                            self, c, c.hp, ec, att, attPostHp, fireSq, 1, blockerOcc, coverScratch,
                            &cPostHp, &cStationary);
                        if (cRawNet > 0)
                        {
                            MilliFunds minGuar = cRawNet;
                            if (seeCanMitigate && cPostHp > 0.0)
                            {
                                const MilliFunds maxPly2 = (unitLiveTotalCap(c, cPostHp) * nextH) / baseH;
                                minGuar = cRawNet > maxPly2 ? (cRawNet - maxPly2) : 0;
                            }
                            checkedAdd(sumRaw, cRawNet);
                            checkedAdd(sumGuar, minGuar);
                            if (sumGuar >= maxPen && sumGuar > skipIfRawLeq)
                                return maxPen;
                            if (cRawNet > minGuar)
                            {
                                pending.push_back({ei, cRawNet, minGuar, cPostHp, cStationary});
                                checkedAdd(remGuar, minGuar);
                                checkedAdd(remRaw, cRawNet);
                            }
                            else
                            {
                                checkedAdd(rawSum, cRawNet);
                            }
                        }
                    }
                    if (useRemBound)
                    {
                        MilliFunds maxPossible = sumRaw;
                        checkedAdd(maxPossible, remMaxGross);
                        if (maxPossible <= skipIfRawLeq)
                            return 0;
                    }
                }
                if (sumRaw <= skipIfRawLeq)
                    return 0;
                if (pending.empty())
                    return std::min(maxPen, rawSum);
                if (pending.size() > 1)
                {
                    std::stable_sort(pending.begin(), pending.end(), [](const auto & a, const auto & b) {
                        return a.cRawNet != b.cRawNet ? a.cRawNet > b.cRawNet : a.ei < b.ei;
                    });
                }
                // Pass 2: resolve SEE only for covers whose raw retaliation exceeds their guaranteed lower bound.
                for (const auto & p : pending)
                {
                    remGuar = remGuar >= p.minGuar ? (remGuar - p.minGuar) : 0;
                    remRaw = remRaw >= p.cRawNet ? (remRaw - p.cRawNet) : 0;
                    MilliFunds seeStopAt = p.cRawNet;
                    MilliFunds knownOther = rawSum;
                    checkedAdd(knownOther, remRaw);
                    if (skipIfRawLeq > knownOther)
                    {
                        const MilliFunds gap = skipIfRawLeq - knownOther;
                        if (gap < p.cRawNet)
                            seeStopAt = p.cRawNet - gap;
                    }
                    MilliFunds guaranteedOther = rawSum;
                    checkedAdd(guaranteedOther, remGuar);
                    const MilliFunds requiredPenalty = std::max(maxPen, skipIfRawLeq + 1) - guaranteedOther;
                    const MilliFunds seeStopLe = requiredPenalty > 0 && requiredPenalty <= p.cRawNet
                        ? p.cRawNet - requiredPenalty : -1;
                    const MilliFunds cNet = computeAlternatingSeeRetaliation(
                        self, shooters, defenders, si, tgtIdx, eligibleCovers[p.ei], p.cRawNet, p.cPostHp, p.cStationary,
                        fireSq, strikeTurn, coverScratch, seeStopAt, seeStopLe);
                    if (cNet > 0)
                        checkedAdd(rawSum, cNet);
                    MilliFunds minFinal = rawSum;
                    checkedAdd(minFinal, remGuar);
                    if (minFinal >= maxPen && minFinal > skipIfRawLeq)
                        return maxPen;
                    MilliFunds maxFinal = rawSum;
                    checkedAdd(maxFinal, remRaw);
                    if (maxFinal <= skipIfRawLeq)
                        return 0;
                }
                if (rawSum <= skipIfRawLeq)
                    return 0;
                return std::min(maxPen, rawSum);
            }
            contributorsOut->clear();
            threatsScratch.clear();
            MilliFunds rawSum = 0;
            for (std::size_t ei = 0; ei < eligibleCovers.size(); ++ei)
            {
                const auto & ec = eligibleCovers[ei];
                const auto & c = defenders[ec.idx];
                if (c.pos == fireSq && !effectiveAllowSelfTile)
                    continue;
                double cPostHp = c.hp;
                bool cStationary = false;
                const MilliFunds cRawNet = coverRetaliationNetAtSquare(
                    self, c, c.hp, ec, att, attPostHp, fireSq, 1, blockerOcc, coverScratch,
                    &cPostHp, &cStationary);
                const MilliFunds cNet = cRawNet > 0
                    ? computeAlternatingSeeRetaliation(
                          self, shooters, defenders, si, tgtIdx, ec, cRawNet, cPostHp, cStationary,
                          fireSq, strikeTurn, coverScratch)
                    : 0;
                if (cNet > 0)
                {
                    threatsScratch.emplace_back(cNet, ei);
                    checkedAdd(rawSum, cNet);
                }
            }
            if (threatsScratch.empty() || rawSum <= skipIfRawLeq)
                return 0;
            std::stable_sort(threatsScratch.begin(), threatsScratch.end(), [](const auto & a, const auto & b) {
                return a.first != b.first ? a.first > b.first : a.second < b.second;
            });
            // Record all true cover defenders for conserved Min-Cut without unconserved wingman cloning.
            MilliFunds uncoveredNet = 0;
            for (const auto & [rawNet, ei] : threatsScratch)
            {
                const auto & ec = eligibleCovers[ei];
                contributorsOut->push_back({ec.idx, rawNet});
                checkedAdd(uncoveredNet, rawNet);
            }
            return std::min(maxPen, uncoveredNet);
        }

        static MilliFunds computePullbackCoverPenalty(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> shooters,
            std::size_t attIdx,
            std::span<const FwdUnitEntry> defenders,
            std::size_t tgtIdx,
            PullbackEscCache & escCache,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            const CoverBlockerOcc & shooterOcc,
            std::span<const std::uint8_t> coverClaimed,
            bool attStationary,
            double attPostHp,
            std::int32_t & effFtInOut,
            MilliFunds arcNetLoss,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            std::vector<UnifiedTeamEvaluator::CoverEvalScratch::CoverContributor> * claimedCoversOut)
        {
            if (claimedCoversOut != nullptr)
                claimedCoversOut->clear();
            const auto & att = shooters[attIdx];
            const auto & tgt = defenders[tgtIdx];
            if (arcNetLoss <= 0 || attPostHp <= 0.0 || att.maxR > 1 || attStationary)
                return 0;
            if (tgt.grid < 0 || static_cast<std::size_t>(tgt.grid) >= self.m_local.grids.size() || tgt.move <= 0)
                return 0;
            const double qBase = self.maxWeaponBaseDamage(att.ki, tgt.ki, att.minR);
            if (qBase <= 0.0)
                return 0;
            // Turn-0 defender occupancy only blocks immediate F1 (ft == 1), never multi-turn pullback (ft >= 2).
            const std::uint32_t effDefOccGen = effFtInOut == 1 ? defOccGen : 0;
            const auto & escTiles = escCache.getOrCompute(self, tgtIdx, tgt, effDefOccGen, defOccGrid);
            if (escTiles.empty())
                return 0;
            const int tgtSteps = ceilHpSteps(tgt.hp);
            const int tgtMinStep = self.gridMinStepCost(tgt.grid);
            const int anchorRadius = tgtMinStep >= 1 ? (tgt.move / tgtMinStep + 1) : -1;
            const bool hasMinDefBound = self.m_static && self.m_static->flatDefenseMinBoundValid &&
                att.ki >= 0 && static_cast<std::size_t>(att.ki) < self.m_static->unitCount && self.m_static->cellCount > 0;
            TerrainDefenseRule minDefRule{};
            if (hasMinDefBound)
            {
                minDefRule = self.m_static->flatDefenseTable.at(static_cast<std::size_t>(att.ki), 0);
                minDefRule.stars = self.m_static->minDefenseStars;
            }
            MilliFunds sumMaxGrossPost = 0;
            MilliFunds sumMaxGrossFull = 0;
            collectEligibleCoverDefenders(
                self, defenders, attIdx, tgtIdx, coverClaimed, att, attPostHp, effFtInOut, tgt.pos, anchorRadius,
                hasMinDefBound, minDefRule, sumMaxGrossPost, sumMaxGrossFull, coverScratch);
            const auto & eligibleCovers = coverScratch.eligibleCovers;
            if (eligibleCovers.empty())
                return 0;
            if (hasMinDefBound && sumMaxGrossPost <= 0 && sumMaxGrossFull <= 0)
                return 0;
            const auto & grid = self.m_local.grids[static_cast<std::size_t>(tgt.grid)];
            const int attEffGrid = self.effectiveGridId(att.grid);
            const auto * attGrid = (attEffGrid >= 0 && static_cast<std::size_t>(attEffGrid) < self.m_local.grids.size())
                ? &self.m_local.grids[static_cast<std::size_t>(attEffGrid)] : &grid;
            const int mapWidth = self.m_local.width;
            const bool canMemoSq = self.m_fast != nullptr && self.m_fast->coverSqGen.size() == self.m_cellCount && mapWidth > 0;
            const std::uint32_t sqGen = canMemoSq ? nextCoverSqGen(*self.m_fast) : 0;
            std::uint32_t sqGenFull = 0;
            std::vector<std::pair<MilliFunds, std::size_t>> localThreats;
            auto & threatsScratch = self.m_fast ? self.m_fast->wingmanThreatsScratch : localThreats;
            CoverBlockerOcc attBlockerOcc = shooterOcc;
            attBlockerOcc.ignoredTile = att.pos;
            const MilliFunds fullCap = std::min(arcNetLoss, unitLiveTotalCap(att, att.hp));
            const MilliFunds postCap = std::min(arcNetLoss, unitLiveTotalCap(att, attPostHp));
            const auto squareBounds = [&](bool survives, std::size_t cell)
                -> UnifiedTeamEvaluator::FastCache::CoverSquareBounds * {
                if (!canMemoSq)
                    return nullptr;
                auto & fast = *self.m_fast;
                if (!survives && sqGenFull == 0)
                    sqGenFull = nextCoverSqFullGen(fast, self.m_cellCount);
                auto & generation = survives ? fast.coverSqGen[cell] : fast.coverSqGenFull[cell];
                auto & bounds = survives ? fast.coverSqBounds[cell] : fast.coverSqBoundsFull[cell];
                const auto expected = survives ? sqGen : sqGenFull;
                if (generation != expected)
                {
                    generation = expected;
                    bounds = {};
                }
                return &bounds;
            };
            const bool immobileCover = std::ranges::any_of(eligibleCovers, [&](const auto & cover) {
                return defenders[cover.idx].move <= 0;
            });
            if (immobileCover)
            {
                coverScratch.immobileCoverBB.clear(mapWidth, self.m_local.height);
                for (const auto & cover : eligibleCovers)
                {
                    const auto & unit = defenders[cover.idx];
                    if (unit.move <= 0 && unit.pos.x >= 0 && unit.pos.x < mapWidth && unit.pos.y >= 0 && unit.pos.y < self.m_local.height)
                        coverScratch.immobileCoverBB.set(unit.pos.x, unit.pos.y);
                }
            }
            auto & options = coverScratch.pullbackOptions;
            options.clear();
            for (std::size_t ordinal = 0; ordinal < escTiles.size(); ++ordinal)
            {
                const TilePoint q = escTiles[ordinal];
                const double rawHit = terrainReducedDamage(fastDefenseAt(self, tgt.ki, q), qBase, att.hp, tgtSteps);
                const double qHit = engineShotDamage(rawHit);
                const bool survives = qHit <= 0.0 || engineHpAfterReply(tgt.hp, qHit) > 0.0;
                const MilliFunds cap = survives ? postCap : fullCap;
                const MilliFunds gross = survives ? sumMaxGrossPost : sumMaxGrossFull;
                if (cap <= 0 || (hasMinDefBound && gross <= 0))
                    continue;
                UnifiedTeamEvaluator::CoverEvalScratch::PullbackOption option;
                option.ordinal = ordinal;
                option.cap = cap;
                option.upper = hasMinDefBound ? std::min(cap, gross) : cap;
                option.survives = survives;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector step = entryStep(dir);
                    const TilePoint fireSq{q.x + step.dx, q.y + step.dy};
                    if (!attGrid->onGrid(fireSq.x, fireSq.y) || !UnifiedTeamEvaluator::tileEnterable(*attGrid, fireSq))
                        continue;
                    const std::size_t cell = mapWidth > 0
                        ? static_cast<std::size_t>(fireSq.y) * static_cast<std::size_t>(mapWidth) + fireSq.x : 0;
                    if (fireSq != tgt.pos)
                    {
                        if (effDefOccGen != 0 && mapWidth > 0 && cell < defOccGrid.size() &&
                            defOccGrid[cell] == effDefOccGen)
                            continue;
                        if (immobileCover && coverScratch.immobileCoverBB.test(fireSq.x, fireSq.y))
                            continue;
                    }
                    auto * bounds = squareBounds(survives, cell);
                    MilliFunds upper = bounds != nullptr ? bounds->upper : std::numeric_limits<MilliFunds>::max();
                    if (upper == std::numeric_limits<MilliFunds>::max())
                    {
                        upper = option.cap;
                        if (hasMinDefBound)
                        {
                            MilliFunds sqGross = 0;
                            for (const auto & cover : eligibleCovers)
                            {
                                const auto & c = defenders[cover.idx];
                                if ((c.pos == fireSq && effFtInOut == 1) ||
                                    (cover.maxReach >= 0 && manhattanDistance(c.pos, fireSq) > cover.maxReach))
                                    continue;
                                checkedAdd(sqGross, survives ? cover.maxGrossPost : cover.maxGrossFull);
                                if (sqGross >= option.cap)
                                    break;
                            }
                            upper = std::min(upper, sqGross);
                        }
                        if (bounds != nullptr)
                            bounds->upper = upper;
                    }
                    option.upper = std::min(option.upper, upper);
                    if (option.upper <= 0)
                        break;
                    option.squares[option.count++] = {fireSq, cell, upper};
                }
                if (option.upper > 0 && option.count > 0)
                    options.push_back(option);
            }
            std::sort(options.begin(), options.end(), [](const auto & a, const auto & b) {
                if (a.upper != b.upper)
                    return a.upper > b.upper;
                return a.ordinal < b.ordinal;
            });
            MilliFunds bestPenalty = 0;
            std::size_t bestOrdinal = escTiles.size();
            TilePoint bestFireSq = INVALID_TILE;
            double bestPostHp = attPostHp;
            for (auto & option : options)
            {
                if (option.upper < bestPenalty)
                    break;
                const bool earlier = claimedCoversOut != nullptr && bestPenalty > 0 && option.ordinal < bestOrdinal;
                const MilliFunds cutoff = earlier ? bestPenalty - 1 : bestPenalty;
                if (option.upper <= cutoff)
                    continue;
                if (claimedCoversOut == nullptr)
                {
                    std::sort(option.squares.begin(), option.squares.begin() + option.count, [](const auto & a, const auto & b) {
                        if (a.upper != b.upper)
                            return a.upper < b.upper;
                        return a.cell < b.cell;
                    });
                }
                const double qPostHp = option.survives ? attPostHp : att.hp;
                MilliFunds minPenalty = option.cap;
                TilePoint qBestFireSq = INVALID_TILE;
                for (std::size_t i = 0; i < option.count; ++i)
                {
                    const auto & square = option.squares[i];
                    auto * bounds = squareBounds(option.survives, square.cell);
                    const MilliFunds upper = bounds != nullptr ? bounds->upper : square.upper;
                    if (upper <= cutoff)
                    {
                        minPenalty = upper;
                        break;
                    }
                    MilliFunds penalty = minPenalty;
                    if (bounds == nullptr || bounds->lower < minPenalty)
                    {
                        if (bounds != nullptr && bounds->lower == bounds->upper)
                        {
                            penalty = bounds->upper;
                        }
                        else
                        {
                            penalty = evaluateCoverPenaltyAtSquare(
                                self, shooters, attIdx, defenders, tgtIdx, effFtInOut, eligibleCovers,
                                qPostHp, minPenalty, square.tile, cutoff, attBlockerOcc, threatsScratch,
                                nullptr, &coverScratch, hasMinDefBound, !option.survives,
                                option.survives ? sumMaxGrossPost : sumMaxGrossFull);
                            if (bounds != nullptr)
                            {
                                if (penalty <= cutoff)
                                    bounds->upper = std::min(bounds->upper, cutoff);
                                else if (penalty == minPenalty && minPenalty < option.cap)
                                    bounds->lower = std::max(bounds->lower, penalty);
                                else
                                    *bounds = {penalty, penalty};
                            }
                        }
                    }
                    if (penalty <= cutoff)
                    {
                        minPenalty = penalty;
                        break;
                    }
                    if (qBestFireSq == INVALID_TILE || penalty < minPenalty)
                    {
                        minPenalty = penalty;
                        qBestFireSq = square.tile;
                    }
                }
                if (minPenalty > cutoff)
                {
                    bestPenalty = minPenalty;
                    bestOrdinal = option.ordinal;
                    bestFireSq = qBestFireSq;
                    bestPostHp = qPostHp;
                }
            }
            if (bestPenalty > 0 && claimedCoversOut != nullptr && bestFireSq != INVALID_TILE)
            {
                auto & sqContributors = coverScratch.sqContributors;
                evaluateCoverPenaltyAtSquare(
                    self, shooters, attIdx, defenders, tgtIdx, effFtInOut, eligibleCovers,
                    bestPostHp, arcNetLoss, bestFireSq, 0,
                    attBlockerOcc, threatsScratch, &sqContributors, &coverScratch);
                *claimedCoversOut = sqContributors;
            }
            return std::min(arcNetLoss, bestPenalty);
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

        static bool isEvadeEscapeTile(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & s,
            const FwdUnitEntry & d,
            std::size_t si,
            const MobilityCostGrid & dGrid,
            const std::vector<std::int32_t> & dField,
            const std::vector<std::int32_t> * sField,
            std::int32_t st0,
            TilePoint pHint,
            std::int32_t minDStateExclusive,
            std::int32_t maxDState,
            std::uint32_t oppOccGen,
            const std::vector<std::uint32_t> & oppOccGrid,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            UnifiedTeamEvaluator::CoverEvalScratch * coverScratch,
            const TeamValueDetail::FastDivU64 & moveDivider,
            int qx,
            int qy)
        {
            const int w = self.m_local.width;
            const int h = self.m_local.height;
            if (qx < 0 || qx >= w || qy < 0 || qy >= h)
                return false;
            const TilePoint q{qx, qy};
            if (q == d.pos || !UnifiedTeamEvaluator::tileEnterable(dGrid, q))
                return false;
            const std::size_t idx = static_cast<std::size_t>(qy) * static_cast<std::size_t>(w) +
                static_cast<std::size_t>(qx);
            const std::int32_t dState = dField[idx];
            if (dState <= minDStateExclusive || dState > maxDState)
                return false;
            if (!d.ignoresCollision && ((oppOccGen != 0 && oppOccGrid[idx] == oppOccGen) ||
                (defOccGen != 0 && defOccGrid[idx] == defOccGen)))
                return false;
            if (s.move <= 0)
            {
                const int md = manhattanDistance(s.pos, q);
                return md < s.minR || md > s.maxR;
            }
            const auto kTurns = moveDivider.quotient(static_cast<std::uint64_t>(dState) + d.move - 1);
            const std::int64_t thresh = static_cast<std::int64_t>(st0) +
                static_cast<std::int64_t>(kTurns) * static_cast<std::int64_t>(s.move);
            if (s.maxR > 1 && coverScratch != nullptr && coverScratch->sideGen != 0 &&
                si < coverScratch->sideShooterCount && idx < coverScratch->sideCellCount)
            {
                const int effMin = std::max(1, s.minR);
                const int effMax = std::max(effMin, s.maxR);
                if (pHint != INVALID_TILE)
                {
                    const int mdHint = manhattanDistance(pHint, q);
                    if (mdHint >= effMin && mdHint <= effMax)
                        return false;
                }
                const std::int32_t maxAllowed = thresh >= static_cast<std::int64_t>(UNIFIED_UNREACHABLE_COST)
                    ? (UNIFIED_UNREACHABLE_COST - 1)
                    : static_cast<std::int32_t>(thresh);
                return ringMinSideCached(*sField, w, h, q, si, s.minR, s.maxR, true, coverScratch) > maxAllowed;
            }
            return ringExceedsTurnState(*sField, w, h, q, s.minR, s.maxR, pHint, s.pos, thresh);
        }

        static bool canTargetEvadeFasterAttacker(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & s,
            const FwdUnitEntry & d,
            std::size_t si,
            std::size_t di,
            int ft,
            std::uint32_t oppOccGen,
            const std::vector<std::uint32_t> & oppOccGrid,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            UnifiedTeamEvaluator::CoverEvalScratch * coverScratch = nullptr)
        {
            // When both s and d already spent Turn 1 (movedInF1 + s.readyTurn >= 2), d acts on turn ft before s.
            const int dEscapeMoves = (d.movedInF1 && s.readyTurn >= 2) ? (ft - d.readyTurn + 1) : (ft - d.readyTurn);
            if (ft <= 1 || d.move <= 0 || dEscapeMoves <= 0 || d.grid < 0 ||
                static_cast<std::size_t>(d.grid) >= self.m_local.grids.size())
                return false;
            const auto dGeo = getSideUnitGeo(self, d, di, false, coverScratch);
            const auto sGeo = getSideUnitGeo(self, s, si, true, coverScratch);
            const int dEffGrid = dGeo.effGrid;
            const int sEffGrid = sGeo.effGrid;
            if (dEffGrid < 0 || static_cast<std::size_t>(dEffGrid) >= self.m_local.grids.size())
                return false;
            // Identical terrain grid with equal/faster pursuer: target can never widen the gap.
            if (s.move > 0 && sEffGrid == dEffGrid && s.move >= d.move)
                return false;
            const auto & dGrid = self.m_local.grids[static_cast<std::size_t>(dEffGrid)];
            const int dMinStep = std::max(1, dGeo.minStep);
            // All-unit-step pursuer (e.g. Air) with no blind spot can never be outrun when s.move * dMinStep >= d.move.
            if (s.move > 0 && s.minR <= 1 && !dGrid.hasZeroCost() &&
                static_cast<std::int64_t>(s.move) * static_cast<std::int64_t>(dMinStep) >=
                    static_cast<std::int64_t>(d.move) &&
                isGridAllUnitStep(self, sEffGrid, coverScratch))
            {
                return false;
            }
            // Turn-0 defender occupancy only applies to F1 (ft == 1), never multi-turn evasion (ft >= 2).
            const std::uint32_t effDefOccGen = ft == 1 ? defOccGen : 0;
            const bool canMemoEvade = oppOccGen == 0 && coverScratch != nullptr && coverScratch->sideGen != 0 &&
                coverScratch->allowEvadeMemo &&
                si < coverScratch->sideShooterCount && di < coverScratch->sideDefCount;
            UnifiedTeamEvaluator::CoverEvalScratch::EvadeSlot * memo = nullptr;
            std::int32_t minDStateExclusive = 0;
            if (canMemoEvade)
            {
                memo = &coverScratch->geometry.evadeMemo[si * coverScratch->sideDefCount + di];
                const UnifiedTeamEvaluator::CoverEvalScratch::EvadeGeometry geometry{
                    s.pos, d.pos, sGeo.turnField, dGeo.turnField, s.move, d.move, s.minR, s.maxR};
                if (memo->geometry != geometry)
                {
                    *memo = {geometry};
                }
                else
                {
                    if (dEscapeMoves <= memo->falseMax)
                        return false;
                    if (dEscapeMoves >= memo->trueMin)
                        return true;
                    const std::int64_t checkedLimit = static_cast<std::int64_t>(memo->falseMax) * d.move;
                    minDStateExclusive = checkedLimit >= static_cast<std::int64_t>(UNIFIED_UNREACHABLE_COST)
                        ? (UNIFIED_UNREACHABLE_COST - 1)
                        : static_cast<std::int32_t>(checkedLimit);
                }
            }
            const int w = self.m_local.width;
            const int h = self.m_local.height;
            const std::vector<std::int32_t> * dField = dGeo.turnField;
            if (dField == nullptr || dField->size() != self.m_cellCount)
                return false;
            const std::int64_t rawDLimit = static_cast<std::int64_t>(dEscapeMoves) * static_cast<std::int64_t>(d.move);
            const std::int32_t maxDState = rawDLimit >= static_cast<std::int64_t>(UNIFIED_UNREACHABLE_COST)
                ? (UNIFIED_UNREACHABLE_COST - 1)
                : static_cast<std::int32_t>(rawDLimit);
            const std::vector<std::int32_t> * sField = nullptr;
            std::int32_t st0 = 0;
            TilePoint pHint = INVALID_TILE;
            if (s.move > 0)
            {
                if (sEffGrid < 0 || static_cast<std::size_t>(sEffGrid) >= self.m_local.grids.size())
                    return false;
                sField = sGeo.turnField;
                if (sField == nullptr || sField->size() != self.m_cellCount)
                    return false;
                st0 = ringMinTurnStateInField(*sField, w, h, d.pos, s.minR, s.maxR, &pHint);
                if (st0 >= UNIFIED_UNREACHABLE_COST)
                {
                    if (memo != nullptr)
                        memo->trueMin = std::min(memo->trueMin, dEscapeMoves);
                    return true;
                }
            }
            const auto moveDivider = TeamValueDetail::FastDivU64::prepared(d.move);
            const int maxReachDist = (dEscapeMoves * d.move) / dMinStep;
            const int awayDx = d.pos.x >= s.pos.x ? 1 : -1;
            const int awayDy = d.pos.y >= s.pos.y ? 1 : -1;
            const int raySteps = std::min(maxReachDist, std::max(w, h));
            const int oneTurnSteps = std::min(d.move / dMinStep, std::max(w, h));
            // Probe cardinal away-rays first so open-field escapes terminate in O(1).
            static constexpr std::size_t AWAY_PROBE_COUNT = 4;
            const std::array<TilePoint, AWAY_PROBE_COUNT> probes{
                TilePoint{std::clamp(d.pos.x + awayDx * raySteps, 0, w - 1), d.pos.y},
                TilePoint{d.pos.x, std::clamp(d.pos.y + awayDy * raySteps, 0, h - 1)},
                TilePoint{std::clamp(d.pos.x + awayDx * oneTurnSteps, 0, w - 1), d.pos.y},
                TilePoint{d.pos.x, std::clamp(d.pos.y + awayDy * oneTurnSteps, 0, h - 1)}};
            for (const TilePoint pr : probes)
            {
                if (isEvadeEscapeTile(self, s, d, si, dGrid, *dField, sField, st0, pHint, minDStateExclusive, maxDState,
                                      oppOccGen, oppOccGrid, effDefOccGen, defOccGrid, coverScratch, moveDivider, pr.x, pr.y))
                {
                    if (memo != nullptr)
                        memo->trueMin = std::min(memo->trueMin, dEscapeMoves);
                    return true;
                }
            }
            const int x0 = std::max(0, d.pos.x - maxReachDist);
            const int x1 = std::min(w - 1, d.pos.x + maxReachDist);
            const int y0 = std::max(0, d.pos.y - maxReachDist);
            const int y1 = std::min(h - 1, d.pos.y + maxReachDist);
            for (int qy = y0; qy <= y1; ++qy)
            {
                const int remX = maxReachDist - std::abs(qy - d.pos.y);
                const int lx0 = std::max(x0, d.pos.x - remX);
                const int lx1 = std::min(x1, d.pos.x + remX);
                const auto * enterable = self.m_static && static_cast<std::size_t>(dEffGrid) < self.m_static->gridPlanes.size()
                    ? &self.m_static->gridPlanes[dEffGrid].enterable : nullptr;
                for (int origin = lx0; origin <= lx1; origin += 64)
                {
                    auto bits = enterable && !enterable->words.empty() ? enterable->rowWord(origin, qy) : ~std::uint64_t{0};
                    bits &= ~std::uint64_t{0} >> (64 - std::min(64, lx1 - origin + 1));
                    while (bits)
                    {
                        const int qx = origin + static_cast<int>(std::countr_zero(bits));
                        bits &= bits - 1;
                        if (isEvadeEscapeTile(self, s, d, si, dGrid, *dField, sField, st0, pHint, minDStateExclusive, maxDState,
                                          oppOccGen, oppOccGrid, effDefOccGen, defOccGrid, coverScratch, moveDivider, qx, qy))
                    {
                        if (memo != nullptr)
                            memo->trueMin = std::min(memo->trueMin, dEscapeMoves);
                        return true;
                    }
                    }
                }
            }
            if (memo != nullptr)
                memo->falseMax = std::max(memo->falseMax, dEscapeMoves);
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

        struct IndirectRingEval
        {
            MilliFunds pen{0};
            TilePoint bestSq{INVALID_TILE};
            bool anyValidSq{false};
        };

        static IndirectRingEval evaluateIndirectRingMinPenalty(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::size_t si,
            std::size_t tgtIdx,
            int strikeTurn,
            double sAfterSame,
            MilliFunds maxWingPen,
            const CoverBlockerOcc & attBlockerOcc,
            std::span<const TilePoint> ringSquares,
            std::span<const EligibleCoverDefender> eligibleCovers,
            bool hasMinDefBound,
            MilliFunds sumMaxGrossPost,
            std::vector<std::pair<MilliFunds, std::size_t>> & wingmanThreats,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            bool allowSelfTileCover = false)
        {
            if (ringSquares.empty())
                return {};
            // Fast zero-cover check: if any reachable ring tile lies outside every cover defender's maxReach, penalty is 0.
            for (const TilePoint sq : ringSquares)
            {
                bool anyInReach = false;
                for (const auto & ec : eligibleCovers)
                {
                    if (ec.maxReach < 0 || manhattanDistance(defenders[ec.idx].pos, sq) <= ec.maxReach)
                    {
                        anyInReach = true;
                        break;
                    }
                }
                if (!anyInReach)
                    return {0, sq, true};
            }
            IndirectRingEval res{maxWingPen, INVALID_TILE, false};
            for (const TilePoint sq : ringSquares)
            {
                const MilliFunds cap = res.anyValidSq ? res.pen : maxWingPen;
                const MilliFunds pen = evaluateCoverPenaltyAtSquare(
                    self, shooters, si, defenders, tgtIdx, strikeTurn, eligibleCovers,
                    sAfterSame, cap, sq, 0, attBlockerOcc, wingmanThreats, nullptr,
                    &coverScratch, hasMinDefBound, false, sumMaxGrossPost, allowSelfTileCover);
                if (!res.anyValidSq || pen < res.pen)
                {
                    res.anyValidSq = true;
                    res.pen = pen;
                    res.bestSq = sq;
                }
                if (res.pen == 0)
                    return res;
            }
            return res;
        }

        struct DirectAdjEntry
        {
            TilePoint sq{INVALID_TILE};
            int moveTurns{0};
            bool isDefOcc{false};
        };

        static std::size_t prescanDirectAdjSquares(
            const UnifiedTeamEvaluator & self,
            const FwdUnitEntry & s,
            const FwdUnitEntry & d,
            std::size_t si,
            int maxMoveTurnsLimit,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            std::array<DirectAdjEntry, ENTRY_DIRECTIONS.size()> & outEntries)
        {
            const auto sGeo = getSideUnitGeo(self, s, si, true, &coverScratch);
            const int sEffGrid = sGeo.effGrid;
            if (sEffGrid < 0 || static_cast<std::size_t>(sEffGrid) >= self.m_local.grids.size())
                return 0;
            const auto & sGrid = self.m_local.grids[static_cast<std::size_t>(sEffGrid)];
            const int sMinStep = sGeo.minStep;
            const std::vector<std::int32_t> * sTurnField = s.move > 0 ? sGeo.turnField : nullptr;
            const int mapWidth = self.m_local.width;
            std::size_t count = 0;
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector sv = entryStep(dir);
                const TilePoint sq{d.pos.x + sv.dx, d.pos.y + sv.dy};
                if (!sGrid.onGrid(sq.x, sq.y) || !UnifiedTeamEvaluator::tileEnterable(sGrid, sq))
                    continue;
                const std::size_t cell = mapWidth > 0
                    ? (static_cast<std::size_t>(sq.y) * static_cast<std::size_t>(mapWidth) +
                       static_cast<std::size_t>(sq.x))
                    : 0;
                int turns = 0;
                if (s.move > 0 && sq != s.pos)
                {
                    turns = 1;
                    if (sTurnField != nullptr)
                    {
                        if (cell >= sTurnField->size())
                            continue;
                        const std::int32_t st = (*sTurnField)[cell];
                        if (st >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        turns = TeamValueDetail::turnSteppedTurns(st, s.move);
                        if (turns > maxMoveTurnsLimit)
                            continue;
                    }
                    else
                    {
                        if (sMinStep >= 1 &&
                            static_cast<std::int64_t>(manhattanDistance(s.pos, sq)) * static_cast<std::int64_t>(sMinStep) >
                                static_cast<std::int64_t>(s.move) * static_cast<std::int64_t>(maxMoveTurnsLimit))
                        {
                            continue;
                        }
                        const int sDist = self.gridTileDistance(sEffGrid, s.pos, sq, false);
                        if (sDist >= UNIFIED_UNREACHABLE_COST)
                            continue;
                        if (sDist > s.move)
                        {
                            const int stCost = self.unitTurnSteppedState(s.ki, s.pos, sq, s.move, false);
                            if (stCost >= UNIFIED_UNREACHABLE_COST)
                                continue;
                            turns = TeamValueDetail::turnSteppedTurns(stCost, s.move);
                            if (turns > maxMoveTurnsLimit)
                                continue;
                        }
                    }
                }
                const bool occupied = defOccGen != 0 && mapWidth > 0 &&
                    cell < defOccGrid.size() && defOccGrid[cell] == defOccGen;
                outEntries[count++] = DirectAdjEntry{sq, turns, occupied};
            }
            return count;
        }

        static std::size_t selectDirectAdjForTurns(
            const std::array<DirectAdjEntry, ENTRY_DIRECTIONS.size()> & entries,
            std::size_t entryCount,
            int maxMoveTurns,
            std::array<TilePoint, ENTRY_DIRECTIONS.size()> & outSquares)
        {
            std::array<TilePoint, ENTRY_DIRECTIONS.size()> occSquares{};
            std::size_t openCount = 0;
            std::size_t occCount = 0;
            for (std::size_t i = 0; i < entryCount; ++i)
            {
                if (entries[i].moveTurns > maxMoveTurns)
                    continue;
                if (entries[i].isDefOcc)
                    occSquares[occCount++] = entries[i].sq;
                else
                    outSquares[openCount++] = entries[i].sq;
            }
            if (openCount > 0)
                return openCount;
            for (std::size_t i = 0; i < occCount; ++i)
                outSquares[i] = occSquares[i];
            return occCount;
        }

        static IndirectRingEval evaluateDirectAdjMinPenalty(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::size_t si,
            std::size_t di,
            int strikeTurn,
            double sAfterSame,
            MilliFunds maxWingPen,
            const CoverBlockerOcc & attBlockerOcc,
            const TilePoint * sqList,
            std::size_t sqCount,
            TilePoint fallbackSq,
            std::span<const EligibleCoverDefender> eligibleCovers,
            bool hasMinDefBound,
            MilliFunds sumMaxGrossPost,
            std::vector<std::pair<MilliFunds, std::size_t>> & wingmanThreats,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch)
        {
            if (sqCount == 0)
            {
                const MilliFunds pen = evaluateCoverPenaltyAtSquare(
                    self, shooters, si, defenders, di, strikeTurn, eligibleCovers,
                    sAfterSame, maxWingPen, fallbackSq, 0, attBlockerOcc, wingmanThreats, nullptr,
                    &coverScratch, hasMinDefBound, false, sumMaxGrossPost);
                return {pen, fallbackSq, true};
            }
            for (std::size_t k = 0; k < sqCount; ++k)
            {
                bool anyInReach = false;
                for (const auto & ec : eligibleCovers)
                {
                    if (ec.maxReach < 0 || manhattanDistance(defenders[ec.idx].pos, sqList[k]) <= ec.maxReach)
                    {
                        anyInReach = true;
                        break;
                    }
                }
                if (!anyInReach)
                    return {0, sqList[k], true};
            }
            IndirectRingEval res{maxWingPen, INVALID_TILE, false};
            for (std::size_t k = 0; k < sqCount; ++k)
            {
                const MilliFunds cap = res.anyValidSq ? res.pen : maxWingPen;
                const MilliFunds pen = evaluateCoverPenaltyAtSquare(
                    self, shooters, si, defenders, di, strikeTurn, eligibleCovers,
                    sAfterSame, cap, sqList[k], 0, attBlockerOcc, wingmanThreats, nullptr,
                    &coverScratch, hasMinDefBound, false, sumMaxGrossPost);
                if (!res.anyValidSq || pen < res.pen)
                {
                    res.anyValidSq = true;
                    res.pen = pen;
                    res.bestSq = sqList[k];
                }
                if (res.pen == 0)
                    return res;
            }
            return res;
        }

        static MilliFunds computeUncoveredWingmanPenalty(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::size_t si,
            std::size_t di,
            bool stationary,
            double sAfterSame,
            MilliFunds arcNet,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            const CoverBlockerOcc & shooterOcc,
            std::int32_t & effFt,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            std::vector<UnifiedTeamEvaluator::CoverEvalScratch::CoverContributor> * contributorsOut = nullptr,
            int maxFireTurn = 0)
        {
            if (contributorsOut != nullptr)
                contributorsOut->clear();
            if (defenders.size() < 2 || sAfterSame <= 0.0 || arcNet <= 0)
                return 0;
            const auto & s = shooters[si];
            const auto & d = defenders[di];
            const TilePoint anchorPos = stationary ? s.pos : d.pos;
            const int anchorRadius = stationary ? 0 : s.maxR;
            const bool hasMinDefBound = self.m_static && self.m_static->flatDefenseMinBoundValid &&
                s.ki >= 0 && static_cast<std::size_t>(s.ki) < self.m_static->unitCount && self.m_static->cellCount > 0;
            TerrainDefenseRule minDefRule{};
            if (hasMinDefBound)
            {
                minDefRule = self.m_static->flatDefenseTable.at(static_cast<std::size_t>(s.ki), 0);
                minDefRule.stars = self.m_static->minDefenseStars;
            }
            MilliFunds sumMaxGrossPost = 0;
            MilliFunds sumMaxGrossFull = 0;
            collectEligibleCoverDefenders(
                self, defenders, si, di, {}, s, sAfterSame, effFt, anchorPos, anchorRadius,
                hasMinDefBound, minDefRule, sumMaxGrossPost, sumMaxGrossFull, coverScratch);
            const auto & eligibleCovers = coverScratch.eligibleCovers;
            if (eligibleCovers.empty() || (hasMinDefBound && sumMaxGrossPost <= 0))
                return 0;
            std::vector<std::pair<MilliFunds, std::size_t>> localWingmanThreats;
            auto & wingmanThreats = self.m_fast ? self.m_fast->wingmanThreatsScratch : localWingmanThreats;
            CoverBlockerOcc attBlockerOcc = shooterOcc;
            attBlockerOcc.ignoredTile = stationary ? INVALID_TILE : s.pos;
            const int effReadyTurn = d.movedInF1 ? std::max(s.readyTurn, 2) : s.readyTurn;
            const std::int32_t startT = (stationary && effFt > effReadyTurn) ? effFt : (effFt + 1);
            const bool canDelayIndirect = (s.maxR > 1 && s.move > 0 && maxFireTurn > startT);
            const bool canDelayDirect = (s.minR == 1 && s.maxR == 1 && s.move > 0 && effFt >= 2 && maxFireTurn > effFt + 1);
            if (stationary && !canDelayIndirect && !canDelayDirect)
            {
                return evaluateCoverPenaltyAtSquare(
                    self, shooters, si, defenders, di, effFt, eligibleCovers,
                    sAfterSame, arcNet, s.pos, 0, attBlockerOcc, wingmanThreats, contributorsOut,
                    &coverScratch, hasMinDefBound, false, sumMaxGrossPost);
            }
            const int sEffGrid = self.effectiveGridId(s.grid);
            if (s.minR == 1 && s.maxR == 1)
            {
                const MilliFunds maxWingPen = std::min(arcNet, unitLiveTotalCap(s, sAfterSame));
                const int initMoveTurns = std::max<int>(1, effFt - effReadyTurn + 1);
                const int maxDirectMoveTurns = canDelayDirect
                    ? std::max<int>(initMoveTurns, (maxFireTurn - 1) - effReadyTurn + 1)
                    : initMoveTurns;
                std::array<DirectAdjEntry, ENTRY_DIRECTIONS.size()> adjEntries{};
                const std::uint32_t directDefOccGen = effFt == 1 ? defOccGen : 0;
                const std::size_t adjEntryCount = prescanDirectAdjSquares(
                    self, s, d, si, maxDirectMoveTurns, directDefOccGen, defOccGrid, coverScratch, adjEntries);
                IndirectRingEval initEval{};
                if (stationary)
                {
                    const MilliFunds statPen = evaluateCoverPenaltyAtSquare(
                        self, shooters, si, defenders, di, effFt, eligibleCovers,
                        sAfterSame, maxWingPen, s.pos, 0, attBlockerOcc, wingmanThreats, nullptr,
                        &coverScratch, hasMinDefBound, false, sumMaxGrossPost);
                    initEval = {statPen, s.pos, true};
                }
                else
                {
                    std::array<TilePoint, ENTRY_DIRECTIONS.size()> initSquares{};
                    const std::size_t initSqCount = selectDirectAdjForTurns(
                        adjEntries, adjEntryCount, initMoveTurns, initSquares);
                    initEval = evaluateDirectAdjMinPenalty(
                        self, shooters, defenders, si, di, effFt, sAfterSame, maxWingPen, attBlockerOcc,
                        initSquares.data(), initSqCount, d.pos, eligibleCovers, hasMinDefBound,
                        sumMaxGrossPost, wingmanThreats, coverScratch);
                }
                if (!initEval.anyValidSq || initEval.pen == 0)
                    return 0;
                std::int32_t bestT = effFt;
                bool bestMoved = !stationary;
                MilliFunds bestPen = initEval.pen;
                TilePoint bestSq = initEval.bestSq;
                std::int32_t coverBudgetT = effFt;
                bool coverBudgetMoved = !stationary;
                // Directs can synchronize their Pass-2 strike turn with slower counter-cover teammates instead of retreating.
                if (canDelayDirect)
                {
                    CoverBlockerOcc moveBlockerOcc = shooterOcc;
                    moveBlockerOcc.ignoredTile = s.pos;
                    MilliFunds bestDiscNet = ((arcNet - bestPen) * static_cast<MilliFunds>(maxFireTurn - bestT)) / maxFireTurn;
                    for (std::int32_t candT = effFt + 1; candT < maxFireTurn; ++candT)
                    {
                        const MilliFunds remT = static_cast<MilliFunds>(maxFireTurn - candT);
                        if ((arcNet * remT) / maxFireTurn <= bestDiscNet)
                            break;
                        if (canTargetEvadeFasterAttacker(self, s, d, si, di, candT, 0, defOccGrid, 0, defOccGrid, &coverScratch))
                            break;
                        std::array<TilePoint, ENTRY_DIRECTIONS.size()> candSquares{};
                        const int candMoveTurns = std::max<int>(1, candT - effReadyTurn + 1);
                        const std::size_t candSqCount = selectDirectAdjForTurns(
                            adjEntries, adjEntryCount, candMoveTurns, candSquares);
                        sumMaxGrossPost = 0;
                        sumMaxGrossFull = 0;
                        collectEligibleCoverDefenders(
                            self, defenders, si, di, {}, s, sAfterSame, candT, d.pos, s.maxR,
                            hasMinDefBound, minDefRule, sumMaxGrossPost, sumMaxGrossFull, coverScratch);
                        coverBudgetT = candT;
                        coverBudgetMoved = true;
                        IndirectRingEval candEval{};
                        if (coverScratch.eligibleCovers.empty() || (hasMinDefBound && sumMaxGrossPost <= 0))
                        {
                            candEval = {0, candSqCount > 0 ? candSquares[0] : d.pos, true};
                        }
                        else
                        {
                            const MilliFunds minReqNet = static_cast<MilliFunds>(
                                (static_cast<__int128>(bestDiscNet + 1) * static_cast<__int128>(maxFireTurn) +
                                 static_cast<__int128>(remT - 1)) /
                                static_cast<__int128>(remT));
                            const MilliFunds candPenCap = std::min(maxWingPen, arcNet - minReqNet + 1);
                            candEval = evaluateDirectAdjMinPenalty(
                                self, shooters, defenders, si, di, candT, sAfterSame, candPenCap, moveBlockerOcc,
                                candSquares.data(), candSqCount, d.pos, coverScratch.eligibleCovers, hasMinDefBound,
                                sumMaxGrossPost, wingmanThreats, coverScratch);
                        }
                        if (!candEval.anyValidSq)
                            continue;
                        const MilliFunds candDiscNet = ((arcNet - candEval.pen) * remT) / maxFireTurn;
                        if (candDiscNet > bestDiscNet)
                        {
                            bestDiscNet = candDiscNet;
                            bestT = candT;
                            bestMoved = true;
                            bestPen = candEval.pen;
                            bestSq = candEval.bestSq;
                        }
                        if (candEval.pen == 0)
                            break;
                    }
                }
                effFt = bestT;
                if (contributorsOut != nullptr && bestPen > 0)
                {
                    const bool bestIsStationary = !bestMoved;
                    if (coverBudgetT != bestT || coverBudgetMoved != bestMoved)
                    {
                        const TilePoint bestAnchor = bestIsStationary ? s.pos : d.pos;
                        const int bestRadius = bestIsStationary ? 0 : s.maxR;
                        sumMaxGrossPost = 0;
                        sumMaxGrossFull = 0;
                        collectEligibleCoverDefenders(
                            self, defenders, si, di, {}, s, sAfterSame, bestT, bestAnchor, bestRadius,
                            hasMinDefBound, minDefRule, sumMaxGrossPost, sumMaxGrossFull, coverScratch);
                    }
                    CoverBlockerOcc bestBlockerOcc = shooterOcc;
                    bestBlockerOcc.ignoredTile = bestIsStationary ? INVALID_TILE : s.pos;
                    evaluateCoverPenaltyAtSquare(
                        self, shooters, si, defenders, di, bestT, coverScratch.eligibleCovers,
                        sAfterSame, arcNet, bestSq, 0, bestBlockerOcc, wingmanThreats, contributorsOut, &coverScratch);
                }
                return bestPen;
            }
            // Indirects evaluate earliest-turn firing cover, then later-turn safe ring tiles if covered.
            const MilliFunds maxWingPen = std::min(arcNet, unitLiveTotalCap(s, sAfterSame));
            auto & ringSquares = coverScratch.ringSquares;
            auto & ringEntries = coverScratch.ringEntries;
            const int moveAndFireBonus = s.canMoveAndFire ? 1 : 0;
            const int maxDelayMoveTurns = canDelayIndirect
                ? std::max<int>(1, (maxFireTurn - 1) - effReadyTurn + moveAndFireBonus)
                : 1;
            bool ringPrescanned = false;
            int prescanLimit = 0;
            int maxRingTurnsSeen = 0;
            int lastSelectedTurns = 0;
            std::size_t prevRingCount = 0;
            bool prevUsedOcc = false;
            bool initUsedOcc = false;
            bool prevApplyDefOcc = (effFt == 1);
            IndirectRingEval initEval{};
            if (stationary)
            {
                const MilliFunds statPen = evaluateCoverPenaltyAtSquare(
                    self, shooters, si, defenders, di, effFt, eligibleCovers,
                    sAfterSame, maxWingPen, s.pos, 0, attBlockerOcc, wingmanThreats, nullptr,
                    &coverScratch, hasMinDefBound, false, sumMaxGrossPost);
                initEval = {statPen, s.pos, true};
            }
            else
            {
                const int maxMoveTurns = std::max<int>(1, effFt - effReadyTurn + (s.canMoveAndFire ? 1 : 0));
                const bool hasTurnField = s.move > 0 && sEffGrid >= 0 &&
                    static_cast<std::size_t>(sEffGrid) < self.m_local.grids.size() &&
                    self.forwardTurnSteppedField(sEffGrid, s.pos, s.move) != nullptr;
                // Pre-scan full delay horizon in one pass when O(1) turn field is available.
                prescanLimit = (canDelayIndirect && hasTurnField) ? std::max(maxMoveTurns, maxDelayMoveTurns) : maxMoveTurns;
                maxRingTurnsSeen = prescanIndirectRingSquares(
                    self, s, d, prescanLimit, prevApplyDefOcc ? defOccGen : 0, defOccGrid, ringEntries);
                ringPrescanned = true;
                initUsedOcc = selectIndirectRingForTurns(
                    ringEntries, maxMoveTurns, prevApplyDefOcc, ringSquares, coverScratch.ringOccFallback);
                lastSelectedTurns = maxMoveTurns;
                if (ringSquares.empty())
                {
                    ringSquares.push_back(d.pos);
                    initUsedOcc = true;
                }
                prevRingCount = ringSquares.size();
                prevUsedOcc = initUsedOcc;
                initEval = evaluateIndirectRingMinPenalty(
                    self, shooters, defenders, si, di, effFt, sAfterSame, maxWingPen, attBlockerOcc,
                    ringSquares, eligibleCovers, hasMinDefBound, sumMaxGrossPost,
                    wingmanThreats, coverScratch, initUsedOcc);
            }
            if (!initEval.anyValidSq || initEval.pen == 0)
                return 0;
            std::int32_t bestT = effFt;
            bool bestMoved = !stationary;
            bool bestUsedOcc = !stationary && initUsedOcc;
            MilliFunds bestPen = initEval.pen;
            TilePoint bestSq = initEval.bestSq;
            std::int32_t coverBudgetT = effFt;
            bool coverBudgetMoved = !stationary;
            if (canDelayIndirect)
            {
                CoverBlockerOcc moveBlockerOcc = shooterOcc;
                moveBlockerOcc.ignoredTile = s.pos;
                MilliFunds bestDiscNet = ((arcNet - bestPen) * static_cast<MilliFunds>(maxFireTurn - bestT)) / maxFireTurn;
                for (std::int32_t candT = startT; candT < maxFireTurn; ++candT)
                {
                    const MilliFunds remT = static_cast<MilliFunds>(maxFireTurn - candT);
                    if ((arcNet * remT) / maxFireTurn <= bestDiscNet)
                        break;
                    if (canTargetEvadeFasterAttacker(self, s, d, si, di, candT, 0, defOccGrid, 0, defOccGrid, &coverScratch))
                        break;
                    const int candMoveTurns = std::max<int>(1, candT - effReadyTurn + (s.canMoveAndFire ? 1 : 0));
                    if (!ringPrescanned || candMoveTurns > prescanLimit)
                    {
                        prescanLimit = std::max(candMoveTurns, maxDelayMoveTurns);
                        maxRingTurnsSeen = prescanIndirectRingSquares(
                            self, s, d, prescanLimit, 0, defOccGrid, ringEntries);
                        ringPrescanned = true;
                    }
                    else if (lastSelectedTurns >= maxRingTurnsSeen && candMoveTurns >= lastSelectedTurns && !prevApplyDefOcc)
                    {
                        break;
                    }
                    const bool candUsedOcc = selectIndirectRingForTurns(
                        ringEntries, candMoveTurns, false, ringSquares, coverScratch.ringOccFallback);
                    lastSelectedTurns = candMoveTurns;
                    prevApplyDefOcc = false;
                    if (ringSquares.empty() || (candUsedOcc && !prevUsedOcc) ||
                        (ringSquares.size() == prevRingCount && candUsedOcc == prevUsedOcc))
                    {
                        continue;
                    }
                    prevRingCount = ringSquares.size();
                    prevUsedOcc = candUsedOcc;
                    sumMaxGrossPost = 0;
                    sumMaxGrossFull = 0;
                    collectEligibleCoverDefenders(
                        self, defenders, si, di, {}, s, sAfterSame, candT, d.pos, s.maxR,
                        hasMinDefBound, minDefRule, sumMaxGrossPost, sumMaxGrossFull, coverScratch);
                    coverBudgetT = candT;
                    coverBudgetMoved = true;
                    IndirectRingEval candEval{};
                    if (coverScratch.eligibleCovers.empty() || (hasMinDefBound && sumMaxGrossPost <= 0))
                    {
                        candEval = {0, ringSquares[0], true};
                    }
                    else
                    {
                        // Exact B&B penalty ceiling: any square at or above candPenCap cannot strictly beat bestDiscNet.
                        const MilliFunds minReqNet = static_cast<MilliFunds>(
                            (static_cast<__int128>(bestDiscNet + 1) * static_cast<__int128>(maxFireTurn) +
                             static_cast<__int128>(remT - 1)) /
                            static_cast<__int128>(remT));
                        const MilliFunds candPenCap = std::min(maxWingPen, arcNet - minReqNet + 1);
                        candEval = evaluateIndirectRingMinPenalty(
                            self, shooters, defenders, si, di, candT, sAfterSame, candPenCap, moveBlockerOcc,
                            ringSquares, coverScratch.eligibleCovers, hasMinDefBound, sumMaxGrossPost,
                            wingmanThreats, coverScratch, candUsedOcc);
                    }
                    if (!candEval.anyValidSq)
                        continue;
                    const MilliFunds candDiscNet = ((arcNet - candEval.pen) * remT) / maxFireTurn;
                    if (candDiscNet > bestDiscNet)
                    {
                        bestDiscNet = candDiscNet;
                        bestT = candT;
                        bestMoved = true;
                        bestUsedOcc = candUsedOcc;
                        bestPen = candEval.pen;
                        bestSq = candEval.bestSq;
                    }
                    if (candEval.pen == 0)
                        break;
                }
            }
            effFt = bestT;
            if (contributorsOut != nullptr && bestPen > 0)
            {
                const bool bestIsStationary = !bestMoved;
                if (coverBudgetT != bestT || coverBudgetMoved != bestMoved)
                {
                    const TilePoint bestAnchor = bestIsStationary ? s.pos : d.pos;
                    const int bestRadius = bestIsStationary ? 0 : s.maxR;
                    sumMaxGrossPost = 0;
                    sumMaxGrossFull = 0;
                    collectEligibleCoverDefenders(
                        self, defenders, si, di, {}, s, sAfterSame, bestT, bestAnchor, bestRadius,
                        hasMinDefBound, minDefRule, sumMaxGrossPost, sumMaxGrossFull, coverScratch);
                }
                CoverBlockerOcc bestBlockerOcc = shooterOcc;
                bestBlockerOcc.ignoredTile = bestIsStationary ? INVALID_TILE : s.pos;
                evaluateCoverPenaltyAtSquare(
                    self, shooters, si, defenders, di, bestT, coverScratch.eligibleCovers,
                    sAfterSame, arcNet, bestSq, 0, bestBlockerOcc, wingmanThreats, contributorsOut,
                    &coverScratch, false, false, 0, bestUsedOcc);
            }
            return bestPen;
        }

        static bool arcHigherProfit(
            std::span<const TeamValueDetail::BipartiteFlowArc> arcs,
            std::size_t a,
            std::size_t b)
        {
            if (arcs[a].unitProfitFull != arcs[b].unitProfitFull)
                return arcs[a].unitProfitFull > arcs[b].unitProfitFull;
            return arcs[a].left < arcs[b].left;
        }

        static void insertArcSorted(
            std::span<const TeamValueDetail::BipartiteFlowArc> arcs,
            TeamValueDetail::ArcRows::Row list,
            std::size_t arcIdx)
        {
            auto it = list.begin();
            while (it != list.end() && arcHigherProfit(arcs, *it, arcIdx))
                ++it;
            list.insert(it, arcIdx);
        }

        static MilliFunds evalRightNodeProfit(
            std::span<const TeamValueDetail::BipartiteFlowArc> arcs,
            std::span<const std::size_t> sortedCurArcs,
            std::size_t excludeArc,
            std::size_t includeArc)
        {
            const bool hasIncl = includeArc < arcs.size();
            bool inclConsumed = !hasIncl;
            std::int64_t remCap = TeamValueDetail::BIPARTITE_FLOW_SCALE;
            MilliFunds sum = 0;
            for (const std::size_t ai : sortedCurArcs)
            {
                if (remCap <= 0)
                    break;
                if (ai == excludeArc)
                    continue;
                if (!inclConsumed && arcHigherProfit(arcs, includeArc, ai))
                {
                    const std::int64_t usedIncl = std::min(remCap, arcs[includeArc].cap);
                    if (usedIncl > 0)
                    {
                        checkedAdd(sum, (arcs[includeArc].unitProfitFull * usedIncl) / TeamValueDetail::BIPARTITE_FLOW_SCALE);
                        remCap -= usedIncl;
                    }
                    inclConsumed = true;
                    if (remCap <= 0)
                        break;
                }
                const std::int64_t used = std::min(remCap, arcs[ai].cap);
                if (used <= 0)
                    continue;
                checkedAdd(sum, (arcs[ai].unitProfitFull * used) / TeamValueDetail::BIPARTITE_FLOW_SCALE);
                remCap -= used;
            }
            if (!inclConsumed && remCap > 0)
            {
                const std::int64_t usedIncl = std::min(remCap, arcs[includeArc].cap);
                if (usedIncl > 0)
                    checkedAdd(sum, (arcs[includeArc].unitProfitFull * usedIncl) / TeamValueDetail::BIPARTITE_FLOW_SCALE);
            }
            return sum;
        }

        static void removeArcFromRight(TeamValueDetail::ArcRows::Row list, std::size_t arcIdx)
        {
            const auto it = std::ranges::find(list, arcIdx);
            if (it != list.end())
                list.erase(it);
        }

        static MilliFunds solveSingleShotAssignment(
            std::size_t leftCount,
            std::size_t rightCount,
            std::span<const TeamValueDetail::BipartiteFlowArc> arcs,
            TeamValueDetail::BipartiteFlowScratch & scratch)
        {
            scratch.leftProfit.assign(leftCount, 0);
            scratch.rightProfit.assign(rightCount, 0);
            scratch.leftUsedFlow.assign(leftCount, 0);
            scratch.rightUsedFlow.assign(rightCount, 0);
            scratch.leftPrimaryRight.assign(leftCount, -1);
            scratch.leftPrimaryFlow.assign(leftCount, 0);
            if (leftCount == 0 || rightCount == 0 || arcs.empty())
                return 0;

            constexpr std::size_t NO_ARC = std::numeric_limits<std::size_t>::max();
            constexpr std::size_t EXHAUSTED_LEFT = NO_ARC - 1;
            auto & leftAdj = scratch.ssaLeftAdj;
            auto & rightCandArcs = scratch.ssaRightCandArcs;
            auto & rightMaxMelee = scratch.ssaRightMaxMelee;
            auto & assignedArc = scratch.ssaAssignedArc;
            auto & rightArcs = scratch.ssaRightArcs;
            auto & rightMeleeUsed = scratch.ssaRightMeleeUsed;
            auto & rightVal = scratch.ssaRightVal;
            auto & rightVer = scratch.ssaRightVer;
            auto & leftBestR = scratch.ssaLeftBestR;
            auto & leftBestRVer = scratch.ssaLeftBestRVer;
            auto & leftBestGain = scratch.ssaLeftBestGain;
            auto & leftBestAi = scratch.ssaLeftBestAi;
            auto & leftBestNewRVal = scratch.ssaLeftBestNewRVal;

            leftAdj.prepare(leftCount, arcs, true);
            rightCandArcs.prepare(rightCount, arcs, false);
            rightArcs.prepare(rightCount, arcs, false);
            rightMaxMelee.assign(rightCount, std::numeric_limits<int>::max());
            for (std::size_t ai = 0; ai < arcs.size(); ++ai)
            {
                const auto & a = arcs[ai];
                if (a.left >= leftCount || a.right >= rightCount || a.cap <= 0 || a.unitProfitFull <= 0)
                    continue;
                if (a.consumesMeleeSlot)
                {
                    if (a.maxMeleeSlots >= 0)
                        rightMaxMelee[a.right] = std::min(rightMaxMelee[a.right], a.maxMeleeSlots);
                    if (a.maxMeleeSlots <= 0)
                        continue;
                }
                leftAdj[a.left].push_back(ai);
                rightCandArcs[a.right].push_back(ai);
            }
            assignedArc.assign(leftCount, NO_ARC);
            rightMeleeUsed.assign(rightCount, 0);
            rightVal.assign(rightCount, 0);
            rightVer.assign(rightCount, 1);
            leftBestR.assign(leftCount, NO_ARC);
            leftBestRVer.assign(leftCount, 0);
            leftBestGain.assign(leftCount, 0);
            leftBestAi.assign(leftCount, NO_ARC);
            leftBestNewRVal.assign(leftCount, 0);

            // Phase 1: exact submodular lazy-greedy single-shot assignment (1 shot per left node, 100% cap and melee slots).
            for (;;)
            {
                MilliFunds bestGain = 0;
                std::size_t bestL = NO_ARC;
                std::size_t bestAi = NO_ARC;
                MilliFunds bestNewRVal = 0;
                for (std::size_t l = 0; l < leftCount; ++l)
                {
                    if (assignedArc[l] != NO_ARC || leftBestR[l] == EXHAUSTED_LEFT)
                        continue;
                    if (leftBestR[l] == NO_ARC || rightVer[leftBestR[l]] != leftBestRVer[l])
                    {
                        MilliFunds lBestGain = 0;
                        std::size_t lBestAi = NO_ARC;
                        MilliFunds lBestNewRVal = 0;
                        std::size_t lBestR = EXHAUSTED_LEFT;
                        for (const std::size_t ai : leftAdj[l])
                        {
                            const std::size_t r = arcs[ai].right;
                            if (arcs[ai].consumesMeleeSlot && rightMeleeUsed[r] >= rightMaxMelee[r])
                                continue;
                            const MilliFunds nv = evalRightNodeProfit(arcs, rightArcs[r], NO_ARC, ai);
                            const MilliFunds gain = nv - rightVal[r];
                            if (gain > lBestGain)
                            {
                                lBestGain = gain;
                                lBestAi = ai;
                                lBestNewRVal = nv;
                                lBestR = r;
                            }
                        }
                        leftBestGain[l] = lBestGain;
                        leftBestAi[l] = lBestAi;
                        leftBestNewRVal[l] = lBestNewRVal;
                        leftBestR[l] = lBestR;
                        if (lBestR < rightCount)
                            leftBestRVer[l] = rightVer[lBestR];
                    }
                    if (leftBestGain[l] > bestGain)
                    {
                        bestGain = leftBestGain[l];
                        bestL = l;
                        bestAi = leftBestAi[l];
                        bestNewRVal = leftBestNewRVal[l];
                    }
                }
                if (bestGain <= 0 || bestL == NO_ARC)
                    break;
                assignedArc[bestL] = bestAi;
                const std::size_t r = arcs[bestAi].right;
                insertArcSorted(arcs, rightArcs[r], bestAi);
                if (arcs[bestAi].consumesMeleeSlot)
                    ++rightMeleeUsed[r];
                rightVal[r] = bestNewRVal;
                ++rightVer[r];
            }

            // Phase 2: exact deterministic 1-move, 2-hop swap, and direct 2-cycle swap polish respecting melee-slot capacities.
            for (;;)
            {
                bool improved = false;
                for (std::size_t l = 0; l < leftCount; ++l)
                {
                    const std::size_t oldAi = assignedArc[l];
                    const std::size_t oldR = oldAi != NO_ARC ? arcs[oldAi].right : NO_ARC;
                    const bool oldMelee = oldAi != NO_ARC && arcs[oldAi].consumesMeleeSlot;
                    const MilliFunds oldRWithout = oldAi != NO_ARC
                        ? evalRightNodeProfit(arcs, rightArcs[oldR], oldAi, NO_ARC)
                        : 0;
                    const MilliFunds lossOld = oldAi != NO_ARC ? (rightVal[oldR] - oldRWithout) : 0;
                    MilliFunds bestDelta = 0;
                    std::size_t bestAi = oldAi;
                    MilliFunds bestNewRVal = 0;
                    for (const std::size_t ai : leftAdj[l])
                    {
                        if (ai == oldAi)
                            continue;
                        const std::size_t r = arcs[ai].right;
                        const int meleeDelta = static_cast<int>(arcs[ai].consumesMeleeSlot) -
                            static_cast<int>(r == oldR && oldMelee);
                        if (meleeDelta > 0 && rightMeleeUsed[r] + meleeDelta > rightMaxMelee[r])
                            continue;
                        const std::size_t excl = (r == oldR) ? oldAi : NO_ARC;
                        const MilliFunds nv = evalRightNodeProfit(arcs, rightArcs[r], excl, ai);
                        const MilliFunds delta = (r == oldR)
                            ? (nv - rightVal[r])
                            : ((nv - rightVal[r]) - lossOld);
                        if (delta > bestDelta)
                        {
                            bestDelta = delta;
                            bestAi = ai;
                            bestNewRVal = nv;
                        }
                    }
                    if (bestDelta > 0 && bestAi != oldAi)
                    {
                        if (oldAi != NO_ARC)
                        {
                            removeArcFromRight(rightArcs[oldR], oldAi);
                            if (oldMelee)
                                --rightMeleeUsed[oldR];
                            if (arcs[bestAi].right != oldR)
                                rightVal[oldR] = oldRWithout;
                        }
                        assignedArc[l] = bestAi;
                        const std::size_t nr = arcs[bestAi].right;
                        insertArcSorted(arcs, rightArcs[nr], bestAi);
                        if (arcs[bestAi].consumesMeleeSlot)
                            ++rightMeleeUsed[nr];
                        rightVal[nr] = bestNewRVal;
                        improved = true;
                    }
                }
                if (improved)
                    continue;
                for (std::size_t r1 = 0; r1 < rightCount && !improved; ++r1)
                {
                    if (rightArcs[r1].empty())
                        continue;
                    for (std::size_t idx1 = 0; idx1 < rightArcs[r1].size() && !improved; ++idx1)
                    {
                        const std::size_t ai1Old = rightArcs[r1][idx1];
                        const std::size_t l1 = arcs[ai1Old].left;
                        const bool ai1OldMelee = arcs[ai1Old].consumesMeleeSlot;
                        // Cache l1's top 2 distinct alternate destinations outside r1 so r2Old collisions still have a fallback.
                        MilliFunds bestL1AltGain = 0;
                        std::size_t bestL1AltAi = NO_ARC;
                        MilliFunds bestL1AltRVal = 0;
                        MilliFunds secondL1AltGain = 0;
                        std::size_t secondL1AltAi = NO_ARC;
                        MilliFunds secondL1AltRVal = 0;
                        for (const std::size_t altAi : leftAdj[l1])
                        {
                            const std::size_t altR = arcs[altAi].right;
                            if (altR == r1)
                                continue;
                            if (arcs[altAi].consumesMeleeSlot && rightMeleeUsed[altR] >= rightMaxMelee[altR])
                                continue;
                            const MilliFunds nv = evalRightNodeProfit(arcs, rightArcs[altR], NO_ARC, altAi);
                            const MilliFunds g = nv - rightVal[altR];
                            if (g > bestL1AltGain)
                            {
                                if (bestL1AltAi != NO_ARC && arcs[bestL1AltAi].right != altR)
                                {
                                    secondL1AltGain = bestL1AltGain;
                                    secondL1AltAi = bestL1AltAi;
                                    secondL1AltRVal = bestL1AltRVal;
                                }
                                bestL1AltGain = g;
                                bestL1AltAi = altAi;
                                bestL1AltRVal = nv;
                            }
                            else if (g > secondL1AltGain && (bestL1AltAi == NO_ARC || arcs[bestL1AltAi].right != altR))
                            {
                                secondL1AltGain = g;
                                secondL1AltAi = altAi;
                                secondL1AltRVal = nv;
                            }
                        }
                        for (const std::size_t ai2New : rightCandArcs[r1])
                        {
                            const std::size_t l2 = arcs[ai2New].left;
                            if (l2 == l1)
                                continue;
                            const std::size_t ai2Old = assignedArc[l2];
                            if (ai2Old != NO_ARC && arcs[ai2Old].right == r1)
                                continue;
                            const int r1MeleeDelta = static_cast<int>(arcs[ai2New].consumesMeleeSlot) -
                                static_cast<int>(ai1OldMelee);
                            if (r1MeleeDelta > 0 && rightMeleeUsed[r1] + r1MeleeDelta > rightMaxMelee[r1])
                                continue;
                            const std::size_t r2Old = ai2Old != NO_ARC ? arcs[ai2Old].right : NO_ARC;
                            const MilliFunds r1Swapped = evalRightNodeProfit(arcs, rightArcs[r1], ai1Old, ai2New);
                            const MilliFunds r2Without = ai2Old != NO_ARC
                                ? evalRightNodeProfit(arcs, rightArcs[r2Old], ai2Old, NO_ARC)
                                : 0;
                            MilliFunds chosenAltGain = bestL1AltGain;
                            std::size_t chosenAltAi = bestL1AltAi;
                            MilliFunds chosenAltRVal = bestL1AltRVal;
                            if (chosenAltAi != NO_ARC && arcs[chosenAltAi].right == r2Old)
                            {
                                chosenAltGain = secondL1AltGain;
                                chosenAltAi = secondL1AltAi;
                                chosenAltRVal = secondL1AltRVal;
                            }
                            MilliFunds bestSwapDelta = (r1Swapped - rightVal[r1]) + chosenAltGain -
                                (ai2Old != NO_ARC ? (rightVal[r2Old] - r2Without) : 0);
                            bool useDirectCycle = false;
                            std::size_t cycleAi1ToR2 = NO_ARC;
                            MilliFunds cycleR2Val = 0;
                            if (ai2Old != NO_ARC)
                            {
                                const bool ai2OldMelee = arcs[ai2Old].consumesMeleeSlot;
                                for (const std::size_t ai1ToR2 : leftAdj[l1])
                                {
                                    if (arcs[ai1ToR2].right != r2Old)
                                        continue;
                                    const int r2MeleeDelta = static_cast<int>(arcs[ai1ToR2].consumesMeleeSlot) -
                                        static_cast<int>(ai2OldMelee);
                                    if (r2MeleeDelta > 0 && rightMeleeUsed[r2Old] + r2MeleeDelta > rightMaxMelee[r2Old])
                                        continue;
                                    const MilliFunds r2Swapped = evalRightNodeProfit(arcs, rightArcs[r2Old], ai2Old, ai1ToR2);
                                    const MilliFunds cycleDelta = (r1Swapped - rightVal[r1]) + (r2Swapped - rightVal[r2Old]);
                                    if (cycleDelta > bestSwapDelta)
                                    {
                                        bestSwapDelta = cycleDelta;
                                        useDirectCycle = true;
                                        cycleAi1ToR2 = ai1ToR2;
                                        cycleR2Val = r2Swapped;
                                    }
                                }
                            }
                            if (bestSwapDelta > 0)
                            {
                                removeArcFromRight(rightArcs[r1], ai1Old);
                                if (ai1OldMelee)
                                    --rightMeleeUsed[r1];
                                if (ai2Old != NO_ARC)
                                {
                                    removeArcFromRight(rightArcs[r2Old], ai2Old);
                                    if (arcs[ai2Old].consumesMeleeSlot)
                                        --rightMeleeUsed[r2Old];
                                    rightVal[r2Old] = r2Without;
                                }
                                assignedArc[l2] = ai2New;
                                insertArcSorted(arcs, rightArcs[r1], ai2New);
                                if (arcs[ai2New].consumesMeleeSlot)
                                    ++rightMeleeUsed[r1];
                                rightVal[r1] = r1Swapped;
                                if (useDirectCycle)
                                {
                                    assignedArc[l1] = cycleAi1ToR2;
                                    insertArcSorted(arcs, rightArcs[r2Old], cycleAi1ToR2);
                                    if (arcs[cycleAi1ToR2].consumesMeleeSlot)
                                        ++rightMeleeUsed[r2Old];
                                    rightVal[r2Old] = cycleR2Val;
                                }
                                else
                                {
                                    assignedArc[l1] = chosenAltAi;
                                    if (chosenAltAi != NO_ARC)
                                    {
                                        const std::size_t altR = arcs[chosenAltAi].right;
                                        insertArcSorted(arcs, rightArcs[altR], chosenAltAi);
                                        if (arcs[chosenAltAi].consumesMeleeSlot)
                                            ++rightMeleeUsed[altR];
                                        rightVal[altR] = chosenAltRVal;
                                    }
                                }
                                improved = true;
                                break;
                            }
                        }
                    }
                }
                if (!improved)
                    break;
            }

            MilliFunds totalProfit = 0;
            for (std::size_t r = 0; r < rightCount; ++r)
            {
                if (rightArcs[r].empty())
                    continue;
                std::int64_t remCap = TeamValueDetail::BIPARTITE_FLOW_SCALE;
                for (const std::size_t ai : rightArcs[r])
                {
                    if (remCap <= 0)
                        break;
                    const std::int64_t used = std::min(remCap, arcs[ai].cap);
                    if (used <= 0)
                        continue;
                    const MilliFunds contrib = (arcs[ai].unitProfitFull * used) / TeamValueDetail::BIPARTITE_FLOW_SCALE;
                    checkedAdd(totalProfit, contrib);
                    checkedAdd(scratch.leftProfit[arcs[ai].left], contrib);
                    checkedAdd(scratch.rightProfit[r], contrib);
                    scratch.leftUsedFlow[arcs[ai].left] += used;
                    scratch.rightUsedFlow[r] += used;
                    if (used > scratch.leftPrimaryFlow[arcs[ai].left])
                    {
                        scratch.leftPrimaryFlow[arcs[ai].left] = used;
                        scratch.leftPrimaryRight[arcs[ai].left] = static_cast<int>(r);
                    }
                    remCap -= used;
                }
            }
            return totalProfit;
        }

        static UnifiedTeamEvaluator::FastCache::ForwardCombatScratch & getFwdScratch(
            const UnifiedTeamEvaluator & self,
            UnifiedTeamEvaluator::FastCache::ForwardCombatScratch & local)
        {
            if (self.m_fast == nullptr)
                return local;
            if (!self.m_fast->fwdScratch)
                self.m_fast->fwdScratch = std::make_shared<UnifiedTeamEvaluator::FastCache::ForwardCombatScratch>();
            return *self.m_fast->fwdScratch;
        }

        static MilliFunds solveSideFlow(
            const UnifiedTeamEvaluator & self,
            std::size_t leftCount, std::size_t rightCount, std::vector<TeamValueDetail::BipartiteFlowArc> arcs,
            TeamValueDetail::BipartiteFlowScratch & scratch,
            UnifiedTeamEvaluator::FastCache::ForwardFlowMemo * memo,
            UnifiedTeamEvaluator::FastCache::ForwardCombatScratch & fwdScratch)
        {
            if (memo != nullptr && memo->total.has_value() && scratch.leftProfit.size() == leftCount &&
                scratch.rightProfit.size() == rightCount && memo->arcs == arcs)
            {
                return *memo->total;
            }
            if (memo != nullptr)
                memo->total.reset();
            if (arcs.empty())
            {
                scratch.leftProfit.assign(leftCount, 0);
                scratch.rightProfit.assign(rightCount, 0);
                scratch.rightUsedFlow.assign(rightCount, 0);
                scratch.leftPrimaryRight.assign(leftCount, -1);
                scratch.leftPrimaryFlow.assign(leftCount, 0);
                if (memo != nullptr)
                {
                    memo->arcs = std::move(arcs);
                    memo->total = 0;
                }
                return 0;
            }
            using FwdMemo = UnifiedTeamEvaluator::ForwardCombatMemoState;
            const FwdMemo * masterFwd =
                (self.m_isWorkerClone && self.m_masterOwner != nullptr && self.m_masterOwner->m_fast)
                    ? self.m_masterOwner->m_fast->forwardMemo.get()
                    : nullptr;
            FwdMemo * localFwd = self.m_fast ? self.m_fast->forwardMemo.get() : nullptr;

            // Partition bipartite flow into independent Union-Find components and memoize each component losslessly.
            auto & dsu = fwdScratch.flowDsu;
            dsu.reset(leftCount + rightCount);
            auto & leftActive = fwdScratch.flowLeftActive;
            auto & rightActive = fwdScratch.flowRightActive;
            leftActive.assign(leftCount, 0);
            rightActive.assign(rightCount, 0);
            for (const auto & a : arcs)
            {
                if (a.left < leftCount && a.right < rightCount)
                {
                    leftActive[a.left] = 1;
                    rightActive[a.right] = 1;
                    dsu.unite(a.left, leftCount + a.right);
                }
            }
            auto & rootToComp = fwdScratch.flowRootToComp;
            rootToComp.assign(leftCount + rightCount, -1);
            auto & comps = fwdScratch.flowComps;
            std::size_t compCount = 0;
            auto & localLeftIdx = fwdScratch.flowLocalLeftIdx;
            auto & localRightIdx = fwdScratch.flowLocalRightIdx;
            localLeftIdx.assign(leftCount, 0);
            localRightIdx.assign(rightCount, 0);
            for (std::size_t l = 0; l < leftCount; ++l)
            {
                if (leftActive[l] == 0)
                    continue;
                const std::size_t r = dsu.find(l);
                if (rootToComp[r] < 0)
                {
                    const std::size_t cid = compCount++;
                    if (comps.size() < compCount)
                        comps.emplace_back();
                    comps[cid].lefts.clear();
                    comps[cid].rights.clear();
                    comps[cid].compArcs.clear();
                    rootToComp[r] = static_cast<int>(cid);
                }
                auto & cb = comps[static_cast<std::size_t>(rootToComp[r])];
                localLeftIdx[l] = cb.lefts.size();
                cb.lefts.push_back(l);
            }
            for (std::size_t ri = 0; ri < rightCount; ++ri)
            {
                if (rightActive[ri] == 0)
                    continue;
                const std::size_t r = dsu.find(leftCount + ri);
                if (rootToComp[r] < 0)
                    continue;
                auto & cb = comps[static_cast<std::size_t>(rootToComp[r])];
                localRightIdx[ri] = cb.rights.size();
                cb.rights.push_back(ri);
            }
            for (const auto & a : arcs)
            {
                if (a.left >= leftCount || a.right >= rightCount)
                    continue;
                const int cid = rootToComp[dsu.find(a.left)];
                if (cid < 0)
                    continue;
                TeamValueDetail::BipartiteFlowArc rel = a;
                rel.left = localLeftIdx[a.left];
                rel.right = localRightIdx[a.right];
                comps[static_cast<std::size_t>(cid)].compArcs.push_back(rel);
            }
            scratch.leftProfit.assign(leftCount, 0);
            scratch.rightProfit.assign(rightCount, 0);
            scratch.rightUsedFlow.assign(rightCount, 0);
            scratch.leftPrimaryRight.assign(leftCount, -1);
            auto & subScratch = fwdScratch.subFlowScratch;
            auto & key = fwdScratch.flowCompKeyScratch;
            MilliFunds total = 0;
            for (std::size_t ci = 0; ci < compCount; ++ci)
            {
                auto & cb = comps[ci];
                if (cb.compArcs.empty())
                    continue;
                const std::size_t cL = cb.lefts.size();
                const std::size_t cR = cb.rights.size();
                key.leftCount = cL;
                key.rightCount = cR;
                std::size_t h = hashCombine(cL, cR);
                for (const auto & a : cb.compArcs)
                {
                    h = hashCombine(h, a.left);
                    h = hashCombine(h, a.right);
                    h = hashCombine(h, static_cast<std::size_t>(a.cap));
                    h = hashCombine(h, static_cast<std::size_t>(a.unitProfitFull));
                    h = hashCombine(h, a.consumesMeleeSlot ? 1U : 0U);
                    h = hashCombine(h, static_cast<std::size_t>(a.maxMeleeSlots));
                }
                key.hash = h;
                key.arcs.assign(cb.compArcs.begin(), cb.compArcs.end());
                const FwdMemo::FlowCompVal * hit = nullptr;
                if (masterFwd != nullptr)
                {
                    if (const auto it = masterFwd->flowCompCache.find(key); it != masterFwd->flowCompCache.end())
                        hit = &it->second;
                }
                if (hit == nullptr && localFwd != nullptr)
                {
                    if (const auto it = localFwd->flowCompCache.find(key); it != localFwd->flowCompCache.end())
                        hit = &it->second;
                }
                if (hit != nullptr)
                {
                    total += hit->totalProfit;
                    for (std::size_t ll = 0; ll < cL; ++ll)
                    {
                        const std::size_t gl = cb.lefts[ll];
                        scratch.leftProfit[gl] = hit->leftProfit[ll];
                        const int lr = hit->leftPrimaryRight[ll];
                        scratch.leftPrimaryRight[gl] =
                            (lr >= 0 && static_cast<std::size_t>(lr) < cR) ? static_cast<int>(cb.rights[static_cast<std::size_t>(lr)]) : -1;
                    }
                    for (std::size_t lr = 0; lr < cR; ++lr)
                    {
                        const std::size_t gr = cb.rights[lr];
                        scratch.rightProfit[gr] = hit->rightProfit[lr];
                        scratch.rightUsedFlow[gr] = hit->rightUsedFlow[lr];
                    }
                    continue;
                }
                const MilliFunds cProf = solveSingleShotAssignment(cL, cR, key.arcs, subScratch);
                total += cProf;
                for (std::size_t ll = 0; ll < cL; ++ll)
                {
                    const std::size_t gl = cb.lefts[ll];
                    scratch.leftProfit[gl] = subScratch.leftProfit[ll];
                    const int lr = subScratch.leftPrimaryRight[ll];
                    scratch.leftPrimaryRight[gl] =
                        (lr >= 0 && static_cast<std::size_t>(lr) < cR) ? static_cast<int>(cb.rights[static_cast<std::size_t>(lr)]) : -1;
                }
                for (std::size_t lr = 0; lr < cR; ++lr)
                {
                    const std::size_t gr = cb.rights[lr];
                    scratch.rightProfit[gr] = subScratch.rightProfit[lr];
                    scratch.rightUsedFlow[gr] = subScratch.rightUsedFlow[lr];
                }
                if (localFwd != nullptr)
                {
                    if (self.m_isWorkerClone && localFwd->flowCompCache.size() >= FLOW_COMP_CACHE_MAX_ENTRIES)
                        localFwd->flowCompCache.clear();
                    FwdMemo::FlowCompVal val{
                        cProf, subScratch.leftProfit, subScratch.rightProfit,
                        subScratch.rightUsedFlow, subScratch.leftPrimaryRight};
                    if (self.m_isWorkerClone)
                        localFwd->deltaFlowComp.emplace_back(key, val);
                    localFwd->flowCompCache.try_emplace(key, std::move(val));
                }
            }
            // Reconstruct leftPrimaryFlow identically on cache hit and miss from cached leftProfit/leftPrimaryRight.
            scratch.leftPrimaryFlow.assign(leftCount, 0);
            for (const auto & a : arcs)
            {
                if (a.left >= leftCount || a.unitProfitFull <= 0 || a.cap <= 0)
                    continue;
                if (scratch.leftPrimaryRight[a.left] != static_cast<int>(a.right) || scratch.leftProfit[a.left] <= 0)
                    continue;
                const std::int64_t approxUsed = std::clamp<std::int64_t>(
                    static_cast<std::int64_t>(
                        (static_cast<__int128>(scratch.leftProfit[a.left]) *
                         static_cast<__int128>(TeamValueDetail::BIPARTITE_FLOW_SCALE) +
                         static_cast<__int128>(a.unitProfitFull - 1)) /
                        static_cast<__int128>(a.unitProfitFull)),
                    std::int64_t{1}, a.cap);
                scratch.leftPrimaryFlow[a.left] = std::max(scratch.leftPrimaryFlow[a.left], approxUsed);
            }
            if (memo != nullptr)
            {
                memo->arcs = std::move(arcs);
                memo->total = total;
            }
            return total;
        }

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
            std::size_t si,
            std::size_t di,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            const std::vector<int> & defKiGrid,
            bool needMeleeMask,
            UnifiedTeamEvaluator::CoverEvalScratch * coverScratch = nullptr)
        {
            ArcReachTiming out;
            // Defenders arriving at d.pos at the end of F1 cannot be pre-approached during Turn 1.
            const int effReadyTurn = d.movedInF1 ? std::max(s.readyTurn, 2) : s.readyTurn;
            const int mc = self.attackRingPathCost(s.ki, s.pos, d.pos, s.minR, s.maxR);
            std::int32_t ft = horizon;
            if (mc < UNIFIED_UNREACHABLE_COST)
            {
                if (s.canMoveAndFire)
                {
                    if (mc == 0)
                        ft = effReadyTurn;
                    else if (s.move > 0)
                    {
                        const int mt = mc <= s.move ? 1
                            : self.unitAttackRingTurnSteppedTurns(s.ki, s.pos, d.pos, s.move, s.minR, s.maxR);
                        if (mt < UNIFIED_UNREACHABLE_COST)
                            ft = std::max(effReadyTurn, effReadyTurn - 1 + mt);
                    }
                }
                else if (mc == 0 && !s.mustVacateProp)
                {
                    ft = effReadyTurn;
                }
                else if (s.move > 0)
                {
                    const int mt = mc <= s.move ? 1
                        : self.unitAttackRingTurnSteppedTurns(s.ki, s.pos, d.pos, s.move, s.minR, s.maxR);
                    if (mt < UNIFIED_UNREACHABLE_COST)
                        ft = effReadyTurn + std::max(1, mt);
                }
            }
            const bool rawFtAtLeastTwo = (ft >= 2);
            bool usedFromTileT1 = false;
            if (ft < minAllowedTurn)
                ft = minAllowedTurn;
            if (ft >= horizon ||
                canTargetEvadeFasterAttacker(self, s, d, si, di, ft, 0, defOccGrid, ft == 1 ? defOccGen : 0, defOccGrid, coverScratch))
            {
                if (d.fleeingE0 && indirectCoversFromTileT1(self, s, d) &&
                    std::max<std::int32_t>(2, effReadyTurn + 1) < horizon)
                {
                    ft = std::max<std::int32_t>(2, effReadyTurn + 1);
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
                // Turn-0 blockers delay immediate F1 melee only, not eternal Pass-2 arrival.
                if (ft == 1 && !s.ignoresCollision)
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
            out.rawFtAtLeastTwo = rawFtAtLeastTwo;
            out.ft = ft;
            out.mc = mc;
            out.adjMask = adjMask;
            out.meleeSlots = meleeSlots;
            return out;
        }

        static ArcTradeOutcome computeArcBaseTrade(
            const UnifiedTeamEvaluator & self, const FwdUnitEntry & s, const FwdUnitEntry & d, std::size_t di,
            double sEffHp, double baseDmg, const ArcReachTiming & timing,
            const std::vector<std::uint32_t> & defOccGrid, PullbackEscCache * defEscCache)
        {
            ArcTradeOutcome out;
            out.ft = timing.ft;
            const double dBaseHp = d.hp;
            const TilePoint dEffTile = timing.usedFromTileT1 ? d.initTile : d.pos;
            out.baseDmg = baseDmg;
            // Mobile non-capturing defenders facing ft>=2 strikes have >=1 move to step onto nearby cover terrain.
            const bool mobilePass2Def = (defEscCache != nullptr && timing.ft >= 2 && !timing.usedFromTileT1 && d.move > 0 &&
                (d.ki < 0 || static_cast<std::size_t>(d.ki) >= self.m_knowledge.units().size() ||
                 self.m_knowledge.units()[static_cast<std::size_t>(d.ki)].capturePoints <= 0));
            out.dDef = mobilePass2Def
                ? defEscCache->getOrComputeBestDefense(self, di, d, 0, defOccGrid)
                : fastDefenseAt(self, d.ki, dEffTile);
            const int dRep = timing.usedFromTileT1 ? 0 : repairStepsAt(self, d.ki, d.pos);
            out.dDefHp = (dRep > 0 && dBaseHp < UNIFIED_HP_STEPS_DOUBLE)
                ? std::min(UNIFIED_HP_STEPS_DOUBLE, dBaseHp + static_cast<double>(dRep) * static_cast<double>(timing.ft))
                : dBaseHp;
            out.rawHit = terrainReducedDamage(out.dDef, baseDmg, sEffHp, ceilHpSteps(out.dDefHp));
            out.hit = engineShotDamage(out.rawHit);
            if (out.hit <= 0.0)
                return out;
            out.dAfter = engineHpAfterReply(out.dDefHp, out.hit);
            out.dLoss = combatCapitalLoss(d.cost, out.dDefHp, out.dAfter) + lethalCargoLoss(d, out.dAfter);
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
                    out.sCtr = combatCapitalLoss(s.cost, sEffHp, out.sAfterSame) + lethalCargoLoss(s, out.sAfterSame);
                }
            }
            out.baseNet = out.dLoss - out.sCtr;
            return out;
        }

        static ArcTradeOutcome finishArcTrade(
            const UnifiedTeamEvaluator & self, int horizon,
            std::span<const FwdUnitEntry> shooters, std::span<const FwdUnitEntry> defenders,
            std::size_t si, std::size_t di, const ArcReachTiming & timing,
            std::uint32_t defOccGen, const std::vector<std::uint32_t> & defOccGrid, const CoverBlockerOcc & shooterOcc,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            std::vector<UnifiedTeamEvaluator::CoverEvalScratch::CoverContributor> * wingmanContribsOut,
            bool retainFullyDeterred, ArcTradeOutcome out)
        {
            if (wingmanContribsOut != nullptr)
                wingmanContribsOut->clear();
            if (out.baseNet <= 0)
                return out;
            const auto & s = shooters[si];
            const auto & d = defenders[di];
            // Partition cover exhaustively: moving direct vs equal/faster target at ft>=2 uses pullback cover, all else static cover.
            const bool usesPullbackCover = (out.ft >= 2 && d.move >= s.move && !timing.stationary && s.maxR <= 1);
            if (!usesPullbackCover)
            {
                const int maxFireTurn = (timing.ft >= 2 && !timing.usedFromTileT1) ? horizon : 0;
                out.wingmanPenalty = computeUncoveredWingmanPenalty(
                    self, shooters, defenders, si, di, timing.stationary, out.sAfterSame, out.baseNet,
                    defOccGen, defOccGrid, shooterOcc, out.ft, coverScratch, wingmanContribsOut, maxFireTurn);
            }
            out.net = std::max<MilliFunds>(0, out.baseNet - out.wingmanPenalty);
            if (out.ft >= horizon)
                return out;
            if (out.net <= 0 && !retainFullyDeterred)
                return out;
            out.valid = true;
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
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            const CoverBlockerOcc & shooterOcc,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            std::vector<UnifiedTeamEvaluator::CoverEvalScratch::CoverContributor> * wingmanContribsOut = nullptr,
            bool retainFullyDeterred = false,
            PullbackEscCache * defEscCache = nullptr)
        {
            const auto base = computeArcBaseTrade(
                self, shooters[si], defenders[di], di, sEffHp, baseDmg, timing, defOccGrid, defEscCache);
            return finishArcTrade(self, horizon, shooters, defenders, si, di, timing, defOccGen, defOccGrid,
                                  shooterOcc, coverScratch, wingmanContribsOut, retainFullyDeterred, base);
        }

        static void populatePass2Candidates(
            int horizon,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::span<const PendingPass2FlowArc> arcsIn,
            std::vector<ForwardArcCandidate> & candidatesOut,
            std::vector<ForwardArcCandidate> & indirectArcsOut,
            std::vector<std::int32_t> & bestTurnOut,
            std::vector<double> & t1StrikeDmgOut,
            Pass2ArcCoverMode coverMode = Pass2ArcCoverMode::SoloCovered,
            std::span<const std::uint8_t> forceSoloArc = {},
            std::span<const int> restrictTargetByShooter = {},
            std::span<const std::uint8_t> excludeArc = {})
        {
            const std::size_t dCount = defenders.size();
            candidatesOut.clear();
            indirectArcsOut.clear();
            bestTurnOut.assign(dCount, horizon);
            t1StrikeDmgOut.assign(dCount, 0.0);
            for (std::size_t arcIdx = 0; arcIdx < arcsIn.size(); ++arcIdx)
            {
                const auto & pa = arcsIn[arcIdx];
                if (!excludeArc.empty() && arcIdx < excludeArc.size() && excludeArc[arcIdx] != 0)
                    continue;
                if (!restrictTargetByShooter.empty())
                {
                    if (pa.si >= restrictTargetByShooter.size() ||
                        restrictTargetByShooter[pa.si] != static_cast<int>(pa.di))
                        continue;
                }
                MilliFunds netAfter = pa.trade.net - pa.pbPen;
                if (coverMode == Pass2ArcCoverMode::Uncovered)
                {
                    netAfter = pa.trade.baseNet;
                }
                else if (coverMode == Pass2ArcCoverMode::SelectiveSolo)
                {
                    const bool applySolo = arcIdx < forceSoloArc.size() && forceSoloArc[arcIdx] != 0;
                    if (!applySolo)
                        netAfter = pa.trade.baseNet;
                }
                const std::int32_t ftAfter = pa.pullbackEligible ? pa.pbFt : pa.trade.ft;
                if (netAfter <= 0 || ftAfter >= horizon)
                    continue;
                const auto & s = shooters[pa.si];
                const auto & d = defenders[pa.di];
                const MilliFunds dLiveCap = unitLiveTotalCap(d, d.hp);
                if (dLiveCap <= 0)
                    continue;
                const MilliFunds physShareNet = std::max(netAfter, pa.trade.baseNet);
                const double share = std::min(1.0, static_cast<double>(physShareNet) / static_cast<double>(dLiveCap));
                const std::int64_t cap = std::clamp<std::int64_t>(
                    std::llround(share * static_cast<double>(TeamValueDetail::BIPARTITE_FLOW_SCALE)),
                    std::int64_t{1}, TeamValueDetail::BIPARTITE_FLOW_SCALE);
                const bool coverAdjusted = netAfter < physShareNet;
                bestTurnOut[pa.di] = std::min(bestTurnOut[pa.di], ftAfter);
                // Enforce simultaneous melee-slot caps on Turn-1 only; Pass-2 (ft >= 2) spans distinct future turns.
                const bool consumesMelee = (ftAfter == 1 && s.minR == 1 && pa.timing.mc > 0);
                ForwardArcCandidate arc{
                    pa.si, pa.di, ftAfter, horizon, cap, dLiveCap, netAfter,
                    consumesMelee, pa.timing.meleeSlots, pa.trade.hit, coverAdjusted};
                candidatesOut.push_back(arc);
                if (s.minR > 1)
                    indirectArcsOut.push_back(arc);
                if (ftAfter == 1)
                    t1StrikeDmgOut[pa.di] = std::max(t1StrikeDmgOut[pa.di], pa.trade.hit);
            }
            std::stable_sort(candidatesOut.begin(), candidatesOut.end(), [](const ForwardArcCandidate & a, const ForwardArcCandidate & b) {
                if (a.netGain != b.netGain)
                    return a.netGain > b.netGain;
                return std::tuple{a.firstTurn, a.shooterIdx, a.targetIdx} <
                    std::tuple{b.firstTurn, b.shooterIdx, b.targetIdx};
            });
        }

        static void buildPass2FlowArcs(
            const UnifiedTeamEvaluator & self,
            int horizon,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            std::span<const ForwardArcCandidate> candidates,
            std::span<const ForwardArcCandidate> indirectArcs,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            std::vector<TeamValueDetail::BipartiteFlowArc> & flowArcsOut,
            std::size_t & totalLeftOut,
            std::vector<std::size_t> & extraOwnerOut)
        {
            (void)self;
            (void)defenders;
            (void)defOccGen;
            (void)defOccGrid;
            (void)indirectArcs;
            (void)coverScratch;
            const std::size_t sCount = shooters.size();
            flowArcsOut.clear();
            flowArcsOut.reserve(candidates.size());
            // Keep symmetric 1 forward shot per shooter for directs and indirects (no corner-retreat extraCap farming).
            for (const auto & c : candidates)
            {
                const MilliFunds uncovProfit = (c.targetCap * (horizon - c.firstTurn)) / horizon;
                MilliFunds profit = uncovProfit;
                if (c.coverAdjusted && c.cap > 0)
                {
                    const MilliFunds fullShotDiscNet = (c.netGain * (horizon - c.firstTurn)) / horizon;
                    if (fullShotDiscNet <= 0)
                        profit = 0;
                    else
                    {
                        const MilliFunds scaled = static_cast<MilliFunds>(
                            (static_cast<__int128>(fullShotDiscNet) *
                             static_cast<__int128>(TeamValueDetail::BIPARTITE_FLOW_SCALE)) /
                            static_cast<__int128>(c.cap));
                        profit = std::min(uncovProfit, std::max<MilliFunds>(1, scaled));
                    }
                }
                if (profit > 0)
                    flowArcsOut.push_back({c.shooterIdx, c.targetIdx, c.cap, profit, c.consumesMeleeSlot, c.maxMeleeSlots});
            }
            totalLeftOut = sCount;
            extraOwnerOut.clear();
        }

        static void dinicReset(CoverDinicScratch & d, int nodeCount)
        {
            d.adjHead.assign(static_cast<std::size_t>(nodeCount), -1);
            d.edgeTo.clear();
            d.edgeNext.clear();
            d.edgeCap.clear();
        }

        static void dinicAddEdge(CoverDinicScratch & d, int u, int v, MilliFunds cap)
        {
            if (cap <= 0)
                return;
            const int fwd = static_cast<int>(d.edgeTo.size());
            d.edgeTo.push_back(v);
            d.edgeCap.push_back(cap);
            d.edgeNext.push_back(d.adjHead[static_cast<std::size_t>(u)]);
            d.adjHead[static_cast<std::size_t>(u)] = fwd;
            const int rev = static_cast<int>(d.edgeTo.size());
            d.edgeTo.push_back(u);
            d.edgeCap.push_back(0);
            d.edgeNext.push_back(d.adjHead[static_cast<std::size_t>(v)]);
            d.adjHead[static_cast<std::size_t>(v)] = rev;
        }

        static bool dinicBfs(CoverDinicScratch & d, int src, int snk)
        {
            d.level.assign(d.adjHead.size(), -1);
            d.bfsQueue.clear();
            d.level[static_cast<std::size_t>(src)] = 0;
            d.bfsQueue.push_back(src);
            for (std::size_t head = 0; head < d.bfsQueue.size(); ++head)
            {
                const int u = d.bfsQueue[head];
                const int nextLvl = d.level[static_cast<std::size_t>(u)] + 1;
                for (int e = d.adjHead[static_cast<std::size_t>(u)]; e >= 0; e = d.edgeNext[static_cast<std::size_t>(e)])
                {
                    if (d.edgeCap[static_cast<std::size_t>(e)] <= 0)
                        continue;
                    const int v = d.edgeTo[static_cast<std::size_t>(e)];
                    if (d.level[static_cast<std::size_t>(v)] >= 0)
                        continue;
                    d.level[static_cast<std::size_t>(v)] = nextLvl;
                    d.bfsQueue.push_back(v);
                }
            }
            return d.level[static_cast<std::size_t>(snk)] >= 0;
        }

        static MilliFunds dinicDfs(CoverDinicScratch & d, int u, int snk, MilliFunds pushed)
        {
            if (u == snk || pushed <= 0)
                return pushed;
            const int targetLvl = d.level[static_cast<std::size_t>(u)] + 1;
            for (int & e = d.iter[static_cast<std::size_t>(u)]; e >= 0; e = d.edgeNext[static_cast<std::size_t>(e)])
            {
                const MilliFunds cap = d.edgeCap[static_cast<std::size_t>(e)];
                if (cap <= 0)
                    continue;
                const int v = d.edgeTo[static_cast<std::size_t>(e)];
                if (d.level[static_cast<std::size_t>(v)] != targetLvl)
                    continue;
                const MilliFunds tr = dinicDfs(d, v, snk, std::min(pushed, cap));
                if (tr > 0)
                {
                    d.edgeCap[static_cast<std::size_t>(e)] -= tr;
                    d.edgeCap[static_cast<std::size_t>(e ^ 1)] += tr;
                    return tr;
                }
            }
            return 0;
        }

        static MilliFunds dinicMaxFlow(CoverDinicScratch & d, int src, int snk)
        {
            MilliFunds total = 0;
            while (dinicBfs(d, src, snk))
            {
                d.iter = d.adjHead;
                for (;;)
                {
                    const MilliFunds pushed = dinicDfs(d, src, snk, COVER_MINCUT_INF);
                    if (pushed <= 0)
                        break;
                    total += pushed;
                }
            }
            d.reachable.assign(d.adjHead.size(), 0);
            d.bfsQueue.clear();
            d.reachable[static_cast<std::size_t>(src)] = 1;
            d.bfsQueue.push_back(src);
            for (std::size_t head = 0; head < d.bfsQueue.size(); ++head)
            {
                const int u = d.bfsQueue[head];
                for (int e = d.adjHead[static_cast<std::size_t>(u)]; e >= 0; e = d.edgeNext[static_cast<std::size_t>(e)])
                {
                    if (d.edgeCap[static_cast<std::size_t>(e)] <= 0)
                        continue;
                    const int v = d.edgeTo[static_cast<std::size_t>(e)];
                    if (d.reachable[static_cast<std::size_t>(v)] != 0)
                        continue;
                    d.reachable[static_cast<std::size_t>(v)] = 1;
                    d.bfsQueue.push_back(v);
                }
            }
            return total;
        }

        static MilliFunds solveCoverComponentMinCut(
            int horizon,
            std::span<const FwdUnitEntry> shooters,
            std::span<const PendingPass2FlowArc> pendingArcs,
            const UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            std::span<const std::size_t> compShooters,
            std::span<const std::size_t> arcByShooter,
            std::span<const MilliFunds> shooterTotalP,
            std::int32_t syncTurn,
            UnifiedTeamEvaluator::FastCache::ForwardCombatScratch & fwdScratch,
            std::vector<MilliFunds> & scaledPOut,
            std::vector<std::int32_t> & effTurnsOut,
            std::vector<std::uint8_t> & activeLocalOut,
            MilliFunds minBeatNet = 0)
        {
            const std::size_t m = compShooters.size();
            scaledPOut.assign(m, 0);
            effTurnsOut.assign(m, horizon);
            activeLocalOut.assign(m, 0);
            auto & scaledCap = fwdScratch.coverCompScaledCap;
            scaledCap.assign(m, 0);
            auto & slotThreats = fwdScratch.coverSlotThreats;
            slotThreats.clear();

            MilliFunds sumP = 0;
            for (std::size_t li = 0; li < m; ++li)
            {
                const std::size_t si = compShooters[li];
                const auto & pa = pendingArcs[arcByShooter[si]];
                const std::int32_t natFt = pa.pullbackEligible ? pa.pbFt : pa.trade.ft;
                const std::int32_t effT = (syncTurn > natFt) ? syncTurn : natFt;
                effTurnsOut[li] = effT;
                if (effT >= horizon)
                    continue;
                MilliFunds pVal = shooterTotalP[si];
                if (effT > natFt)
                {
                    pVal = static_cast<MilliFunds>(
                        (static_cast<__int128>(pVal) * static_cast<__int128>(horizon - effT)) /
                        static_cast<__int128>(horizon - natFt));
                }
                if (pVal <= 0)
                    continue;
                scaledPOut[li] = pVal;
                checkedAdd(sumP, pVal);
                const MilliFunds rawCap = unitLiveTotalCap(shooters[si], pa.trade.sAfterSame);
                const MilliFunds sCap = (rawCap * static_cast<MilliFunds>(horizon - effT)) / horizon;
                scaledCap[li] = sCap;
                if (sCap <= 0)
                    continue;
                for (std::size_t k = 0; k < pa.contribCount; ++k)
                {
                    const auto & cc = coverScratch.allContributors[pa.contribStart + k];
                    const MilliFunds w = std::min(sCap, (cc.net * static_cast<MilliFunds>(horizon - effT)) / horizon);
                    if (w > 0)
                        slotThreats.push_back({cc.coverIdx, effT, w, shooters[si].ki, li});
                }
            }
            if (sumP <= minBeatNet)
                return 0;
            if (m == 1)
            {
                // Single shooter has distinct coverIdx contributors in one parallel layer, so max-flow is closed-form.
                MilliFunds sumW = 0;
                for (const auto & st : slotThreats)
                    checkedAdd(sumW, st.weight);
                const MilliFunds minCut = std::min(scaledPOut[0], std::min(scaledCap[0], sumW));
                const MilliFunds compNet = sumP > minCut ? (sumP - minCut) : 0;
                if (compNet > 0)
                    activeLocalOut[0] = 1;
                return compNet;
            }

            std::stable_sort(slotThreats.begin(), slotThreats.end(), [](const CoverSlotThreat & a, const CoverSlotThreat & b) {
                return std::tuple{a.coverIdx, a.turn, a.weight, a.shooterKi, a.localIdx} <
                    std::tuple{b.coverIdx, b.turn, b.weight, b.shooterKi, b.localIdx};
            });

            // Count distinct (coverIdx, turn, weight) chain nodes upfront so Dinic adjacency is sized once.
            int chainNodes = 0;
            for (std::size_t i = 0; i < slotThreats.size(); ++i)
            {
                if (i == 0 ||
                    slotThreats[i].coverIdx != slotThreats[i - 1].coverIdx ||
                    slotThreats[i].turn != slotThreats[i - 1].turn ||
                    slotThreats[i].weight != slotThreats[i - 1].weight)
                {
                    ++chainNodes;
                }
            }
            const int baseNodes = COVER_DINIC_BASE_NODES + static_cast<int>(m) * COVER_NODES_PER_SHOOTER;
            auto & dinic = fwdScratch.coverDinic;
            dinicReset(dinic, baseNodes + chainNodes);

            for (std::size_t li = 0; li < m; ++li)
            {
                if (scaledPOut[li] <= 0)
                    continue;
                const int shotNode = COVER_DINIC_BASE_NODES + static_cast<int>(li) * COVER_NODES_PER_SHOOTER;
                const int capNode = shotNode + 1;
                dinicAddEdge(dinic, COVER_DINIC_SRC, shotNode, scaledPOut[li]);
                if (scaledCap[li] > 0)
                    dinicAddEdge(dinic, shotNode, capNode, scaledCap[li]);
            }

            int nextNode = baseNodes;
            std::size_t idx = 0;
            while (idx < slotThreats.size())
            {
                const std::size_t ci = slotThreats[idx].coverIdx;
                const std::int32_t turn = slotThreats[idx].turn;
                MilliFunds prevW = 0;
                int prevNode = -1;
                while (idx < slotThreats.size() && slotThreats[idx].coverIdx == ci && slotThreats[idx].turn == turn)
                {
                    const MilliFunds curW = slotThreats[idx].weight;
                    const int curNode = nextNode++;
                    dinicAddEdge(dinic, curNode, COVER_DINIC_SNK, curW - prevW);
                    if (prevNode >= 0)
                        dinicAddEdge(dinic, curNode, prevNode, COVER_MINCUT_INF);
                    while (idx < slotThreats.size() && slotThreats[idx].coverIdx == ci &&
                           slotThreats[idx].turn == turn && slotThreats[idx].weight == curW)
                    {
                        const int capNode = COVER_DINIC_BASE_NODES +
                            static_cast<int>(slotThreats[idx].localIdx) * COVER_NODES_PER_SHOOTER + 1;
                        dinicAddEdge(dinic, capNode, curNode, COVER_MINCUT_INF);
                        ++idx;
                    }
                    prevW = curW;
                    prevNode = curNode;
                }
            }

            const MilliFunds minCut = dinicMaxFlow(dinic, COVER_DINIC_SRC, COVER_DINIC_SNK);
            const MilliFunds compNet = sumP > minCut ? (sumP - minCut) : 0;
            if (compNet > 0)
            {
                for (std::size_t li = 0; li < m; ++li)
                {
                    const int shotNode = COVER_DINIC_BASE_NODES + static_cast<int>(li) * COVER_NODES_PER_SHOOTER;
                    if (scaledPOut[li] > 0 && dinic.reachable[static_cast<std::size_t>(shotNode)] != 0)
                        activeLocalOut[li] = 1;
                }
            }
            return compNet;
        }

        static void materializeWaveOutcome(
            int horizon,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::span<const PendingPass2FlowArc> pendingArcs,
            const UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            std::span<const ForwardArcCandidate> candidates,
            std::span<const std::size_t> extraOwner,
            const TeamValueDetail::BipartiteFlowScratch & scratch,
            std::span<const std::int32_t> soloBestTurn,
            std::span<const double> soloT1Dmg,
            UnifiedTeamEvaluator::FastCache::ForwardCombatScratch & fwdScratch,
            Pass2WaveOutcome & out,
            std::vector<std::uint8_t> * droppedOut = nullptr,
            std::vector<std::uint8_t> * penalizedOut = nullptr,
            std::vector<int> * stratTargetOut = nullptr)
        {
            const std::size_t sCount = shooters.size();
            const std::size_t dCount = defenders.size();
            constexpr std::size_t NO_ARC_IDX = std::numeric_limits<std::size_t>::max();
            auto & arcByShooter = fwdScratch.coverArcByShooter;
            auto & shooterTotalP = fwdScratch.coverShooterTotalP;
            auto & shooterFinalNet = fwdScratch.coverShooterFinalNet;
            auto & shooterFinalTurn = fwdScratch.coverShooterFinalTurn;
            auto & shooterActive = fwdScratch.coverShooterActive;
            arcByShooter.assign(sCount, NO_ARC_IDX);
            shooterTotalP.assign(sCount, 0);
            shooterFinalNet.assign(sCount, 0);
            shooterFinalTurn.assign(sCount, horizon);
            shooterActive.assign(sCount, 0);
            if (droppedOut != nullptr)
                droppedOut->assign(sCount, 0);
            if (penalizedOut != nullptr)
                penalizedOut->assign(sCount, 0);
            if (stratTargetOut != nullptr)
                stratTargetOut->assign(sCount, NO_UNIT);

            for (std::size_t si = 0; si < sCount; ++si)
            {
                if (si < scratch.leftProfit.size())
                    shooterTotalP[si] = scratch.leftProfit[si];
                if (stratTargetOut != nullptr && si < scratch.leftPrimaryRight.size() && scratch.leftPrimaryRight[si] >= 0)
                    (*stratTargetOut)[si] = scratch.leftPrimaryRight[si];
            }
            for (std::size_t k = 0; k < extraOwner.size(); ++k)
            {
                const std::size_t ownerSi = extraOwner[k];
                if (ownerSi < sCount && sCount + k < scratch.leftProfit.size())
                    checkedAdd(shooterTotalP[ownerSi], scratch.leftProfit[sCount + k]);
            }
            for (std::size_t ai = 0; ai < pendingArcs.size(); ++ai)
            {
                const auto & pa = pendingArcs[ai];
                if (pa.si < scratch.leftPrimaryRight.size() &&
                    scratch.leftPrimaryRight[pa.si] == static_cast<int>(pa.di) &&
                    shooterTotalP[pa.si] > 0)
                {
                    arcByShooter[pa.si] = ai;
                }
            }

            auto & defToShooters = fwdScratch.coverDefToShooters;
            if (defToShooters.size() < dCount)
                defToShooters.resize(dCount);
            for (std::size_t di = 0; di < dCount; ++di)
                defToShooters[di].clear();

            MilliFunds totalNet = 0;
            for (std::size_t si = 0; si < sCount; ++si)
            {
                if (shooterTotalP[si] <= 0 || arcByShooter[si] == NO_ARC_IDX)
                    continue;
                const auto & pa = pendingArcs[arcByShooter[si]];
                const std::int32_t natFt = pa.pullbackEligible ? pa.pbFt : pa.trade.ft;
                if (pa.contribCount == 0)
                {
                    shooterActive[si] = 1;
                    shooterFinalNet[si] = shooterTotalP[si];
                    shooterFinalTurn[si] = natFt;
                    checkedAdd(totalNet, shooterTotalP[si]);
                }
                else
                {
                    for (std::size_t k = 0; k < pa.contribCount; ++k)
                    {
                        const std::size_t ci = coverScratch.allContributors[pa.contribStart + k].coverIdx;
                        if (ci < dCount)
                            defToShooters[ci].push_back(si);
                    }
                }
            }

            auto & visited = fwdScratch.coverCompVisited;
            visited.assign(sCount, 0);
            auto & compShooters = fwdScratch.coverCompShooters;
            auto & compTurns = fwdScratch.coverCompTurns;
            auto & uniqueTurns = fwdScratch.coverUniqueTurns;
            auto & compScaledP = fwdScratch.coverCompScaledP;
            auto & compActive = fwdScratch.coverCompActive;
            auto & compBestActive = fwdScratch.coverCompBestActive;

            for (std::size_t seedSi = 0; seedSi < sCount; ++seedSi)
            {
                if (visited[seedSi] != 0 || shooterTotalP[seedSi] <= 0 || arcByShooter[seedSi] == NO_ARC_IDX)
                    continue;
                if (pendingArcs[arcByShooter[seedSi]].contribCount == 0)
                    continue;
                compShooters.clear();
                visited[seedSi] = 1;
                compShooters.push_back(seedSi);
                for (std::size_t qh = 0; qh < compShooters.size(); ++qh)
                {
                    const std::size_t uSi = compShooters[qh];
                    const auto & pa = pendingArcs[arcByShooter[uSi]];
                    for (std::size_t k = 0; k < pa.contribCount; ++k)
                    {
                        const std::size_t ci = coverScratch.allContributors[pa.contribStart + k].coverIdx;
                        if (ci >= dCount)
                            continue;
                        for (const std::size_t nbrSi : defToShooters[ci])
                        {
                            if (visited[nbrSi] == 0)
                            {
                                visited[nbrSi] = 1;
                                compShooters.push_back(nbrSi);
                            }
                        }
                    }
                }
                std::sort(compShooters.begin(), compShooters.end());

                uniqueTurns.clear();
                for (const std::size_t si : compShooters)
                {
                    const auto & pa = pendingArcs[arcByShooter[si]];
                    const std::int32_t ft = pa.pullbackEligible ? pa.pbFt : pa.trade.ft;
                    if (std::ranges::find(uniqueTurns, ft) == uniqueTurns.end())
                        uniqueTurns.push_back(ft);
                }
                std::sort(uniqueTurns.begin(), uniqueTurns.end());

                MilliFunds bestNet = solveCoverComponentMinCut(
                    horizon, shooters, pendingArcs, coverScratch, compShooters, arcByShooter,
                    shooterTotalP, 0, fwdScratch, compScaledP, compTurns, compBestActive);
                std::int32_t bestSyncT = 0;

                if (uniqueTurns.size() >= 2)
                {
                    bool anyCoverSpansTurns = false;
                    for (const std::size_t si : compShooters)
                    {
                        const auto & pa = pendingArcs[arcByShooter[si]];
                        for (std::size_t k = 0; k < pa.contribCount && !anyCoverSpansTurns; ++k)
                        {
                            const std::size_t ci = coverScratch.allContributors[pa.contribStart + k].coverIdx;
                            if (ci >= dCount || defToShooters[ci].size() < 2)
                                continue;
                            const auto & firstPa = pendingArcs[arcByShooter[defToShooters[ci][0]]];
                            const std::int32_t firstFt = firstPa.pullbackEligible ? firstPa.pbFt : firstPa.trade.ft;
                            for (std::size_t j = 1; j < defToShooters[ci].size(); ++j)
                            {
                                const auto & otherPa = pendingArcs[arcByShooter[defToShooters[ci][j]]];
                                const std::int32_t otherFt = otherPa.pullbackEligible ? otherPa.pbFt : otherPa.trade.ft;
                                if (otherFt != firstFt)
                                {
                                    anyCoverSpansTurns = true;
                                    break;
                                }
                            }
                        }
                    }
                    if (anyCoverSpansTurns)
                    {
                        for (std::size_t ti = 1; ti < uniqueTurns.size(); ++ti)
                        {
                            const std::int32_t candSyncT = uniqueTurns[ti];
                            if (candSyncT >= horizon)
                                break;
                            MilliFunds sumPCand = 0;
                            for (const std::size_t si : compShooters)
                            {
                                const auto & pa = pendingArcs[arcByShooter[si]];
                                const std::int32_t natFt = pa.pullbackEligible ? pa.pbFt : pa.trade.ft;
                                const std::int32_t effT = (candSyncT > natFt) ? candSyncT : natFt;
                                if (effT >= horizon)
                                    continue;
                                MilliFunds pVal = shooterTotalP[si];
                                if (effT > natFt)
                                {
                                    pVal = static_cast<MilliFunds>(
                                        (static_cast<__int128>(pVal) * static_cast<__int128>(horizon - effT)) /
                                        static_cast<__int128>(horizon - natFt));
                                }
                                if (pVal > 0)
                                    checkedAdd(sumPCand, pVal);
                            }
                            // Scaled total profit is monotonically non-increasing in candSyncT.
                            if (sumPCand <= bestNet)
                                break;
                            const MilliFunds candNet = solveCoverComponentMinCut(
                                horizon, shooters, pendingArcs, coverScratch, compShooters, arcByShooter,
                                shooterTotalP, candSyncT, fwdScratch, compScaledP, compTurns, compActive, bestNet);
                            if (candNet > bestNet)
                            {
                                bestNet = candNet;
                                bestSyncT = candSyncT;
                                compBestActive = compActive;
                            }
                        }
                    }
                }

                checkedAdd(totalNet, bestNet);
                if (bestNet <= 0)
                {
                    if (droppedOut != nullptr)
                    {
                        for (const std::size_t si : compShooters)
                            (*droppedOut)[si] = 1;
                    }
                    continue;
                }

                // Recompute scaled profits at bestSyncT and conserve integer remainder across active shooters.
                MilliFunds sumActiveP = 0;
                compScaledP.assign(compShooters.size(), 0);
                compTurns.assign(compShooters.size(), horizon);
                for (std::size_t li = 0; li < compShooters.size(); ++li)
                {
                    const std::size_t si = compShooters[li];
                    const auto & pa = pendingArcs[arcByShooter[si]];
                    const std::int32_t natFt = pa.pullbackEligible ? pa.pbFt : pa.trade.ft;
                    const std::int32_t effT = (bestSyncT > natFt) ? bestSyncT : natFt;
                    compTurns[li] = effT;
                    if (compBestActive[li] == 0)
                    {
                        if (droppedOut != nullptr)
                            (*droppedOut)[si] = 1;
                        continue;
                    }
                    MilliFunds pVal = shooterTotalP[si];
                    if (effT > natFt)
                    {
                        pVal = static_cast<MilliFunds>(
                            (static_cast<__int128>(pVal) * static_cast<__int128>(horizon - effT)) /
                            static_cast<__int128>(horizon - natFt));
                    }
                    compScaledP[li] = pVal;
                    checkedAdd(sumActiveP, pVal);
                }
                if (sumActiveP <= 0)
                    continue;

                MilliFunds allocatedSum = 0;
                for (std::size_t li = 0; li < compShooters.size(); ++li)
                {
                    if (compBestActive[li] == 0)
                        continue;
                    const std::size_t si = compShooters[li];
                    const MilliFunds share = static_cast<MilliFunds>(
                        (static_cast<__int128>(compScaledP[li]) * static_cast<__int128>(bestNet)) /
                        static_cast<__int128>(sumActiveP));
                    shooterActive[si] = 1;
                    shooterFinalNet[si] = share;
                    shooterFinalTurn[si] = compTurns[li];
                    allocatedSum += share;
                }
                MilliFunds rem = bestNet - allocatedSum;
                for (std::size_t li = 0; li < compShooters.size() && rem > 0; ++li)
                {
                    if (compBestActive[li] == 0)
                        continue;
                    const std::size_t si = compShooters[li];
                    ++shooterFinalNet[si];
                    --rem;
                }
                if (penalizedOut != nullptr)
                {
                    int activeCount = 0;
                    for (const std::uint8_t a : compBestActive)
                        activeCount += (a != 0) ? 1 : 0;
                    const std::uint8_t penCode = (activeCount > 1) ? 2 : 1;
                    for (std::size_t li = 0; li < compShooters.size(); ++li)
                    {
                        const std::size_t si = compShooters[li];
                        if (compBestActive[li] != 0 && shooterFinalNet[si] < shooterTotalP[si])
                            (*penalizedOut)[si] = penCode;
                    }
                }
            }

            out.totalNet = totalNet;
            out.leftProfit.assign(sCount, 0);
            out.rightProfit.assign(dCount, 0);
            out.rightUsed.assign(dCount, 0);
            out.primaryTurn.assign(sCount, horizon);
            out.primaryTarget.assign(sCount, NO_UNIT);
            out.bestTurn.assign(soloBestTurn.begin(), soloBestTurn.end());
            out.t1StrikeDmg.assign(soloT1Dmg.begin(), soloT1Dmg.end());
            out.defCausalTurn.assign(dCount, horizon);
            out.defPostHp.resize(dCount);
            for (std::size_t di = 0; di < dCount; ++di)
                out.defPostHp[di] = defenders[di].hp;

            // Conserve sum(leftProfit) == sum(rightProfit) == totalNet across primary and extra indirect arcs.
            for (std::size_t si = 0; si < sCount; ++si)
            {
                if (shooterActive[si] == 0 || shooterFinalNet[si] <= 0)
                    continue;
                const int primDi = si < scratch.leftPrimaryRight.size() ? scratch.leftPrimaryRight[si] : -1;
                if (primDi < 0 || static_cast<std::size_t>(primDi) >= dCount)
                    continue;
                const MilliFunds finalNet = shooterFinalNet[si];
                const MilliFunds totalP = shooterTotalP[si];
                out.leftProfit[si] = finalNet;
                if (finalNet == totalP)
                {
                    const MilliFunds primP = si < scratch.leftProfit.size() ? scratch.leftProfit[si] : 0;
                    checkedAdd(out.rightProfit[static_cast<std::size_t>(primDi)], primP);
                    if (si < scratch.leftPrimaryFlow.size())
                    {
                        out.rightUsed[static_cast<std::size_t>(primDi)] = std::min(
                            TeamValueDetail::BIPARTITE_FLOW_SCALE,
                            out.rightUsed[static_cast<std::size_t>(primDi)] + scratch.leftPrimaryFlow[si]);
                    }
                }
                else
                {
                    const MilliFunds primP = si < scratch.leftProfit.size() ? scratch.leftProfit[si] : 0;
                    MilliFunds assignedToExtra = 0;
                    for (std::size_t k = 0; k < extraOwner.size(); ++k)
                    {
                        if (extraOwner[k] != si)
                            continue;
                        const std::size_t vLeft = sCount + k;
                        const int extraDi = vLeft < scratch.leftPrimaryRight.size() ? scratch.leftPrimaryRight[vLeft] : -1;
                        const MilliFunds extraP = vLeft < scratch.leftProfit.size() ? scratch.leftProfit[vLeft] : 0;
                        if (extraDi < 0 || static_cast<std::size_t>(extraDi) >= dCount || extraP <= 0)
                            continue;
                        const MilliFunds extraNet = static_cast<MilliFunds>(
                            (static_cast<__int128>(extraP) * static_cast<__int128>(finalNet)) /
                            static_cast<__int128>(totalP));
                        checkedAdd(out.rightProfit[static_cast<std::size_t>(extraDi)], extraNet);
                        assignedToExtra += extraNet;
                        if (vLeft < scratch.leftPrimaryFlow.size())
                        {
                            out.rightUsed[static_cast<std::size_t>(extraDi)] = std::min(
                                TeamValueDetail::BIPARTITE_FLOW_SCALE,
                                out.rightUsed[static_cast<std::size_t>(extraDi)] + scratch.leftPrimaryFlow[vLeft]);
                        }
                    }
                    const MilliFunds primNet = finalNet - assignedToExtra;
                    if (primP > 0 || primNet > 0)
                        checkedAdd(out.rightProfit[static_cast<std::size_t>(primDi)], primNet);
                    if (si < scratch.leftPrimaryFlow.size())
                    {
                        out.rightUsed[static_cast<std::size_t>(primDi)] = std::min(
                            TeamValueDetail::BIPARTITE_FLOW_SCALE,
                            out.rightUsed[static_cast<std::size_t>(primDi)] + scratch.leftPrimaryFlow[si]);
                    }
                }
            }
            for (std::size_t k = 0; k < extraOwner.size(); ++k)
            {
                const std::size_t ownerSi = extraOwner[k];
                if (ownerSi >= sCount || shooterActive[ownerSi] == 0 ||
                    shooterFinalNet[ownerSi] != shooterTotalP[ownerSi])
                    continue;
                const std::size_t vLeft = sCount + k;
                const int extraDi = vLeft < scratch.leftPrimaryRight.size() ? scratch.leftPrimaryRight[vLeft] : -1;
                const MilliFunds extraP = vLeft < scratch.leftProfit.size() ? scratch.leftProfit[vLeft] : 0;
                if (extraDi < 0 || static_cast<std::size_t>(extraDi) >= dCount || extraP <= 0)
                    continue;
                checkedAdd(out.rightProfit[static_cast<std::size_t>(extraDi)], extraP);
                if (vLeft < scratch.leftPrimaryFlow.size())
                {
                    out.rightUsed[static_cast<std::size_t>(extraDi)] = std::min(
                        TeamValueDetail::BIPARTITE_FLOW_SCALE,
                        out.rightUsed[static_cast<std::size_t>(extraDi)] + scratch.leftPrimaryFlow[vLeft]);
                }
            }

            auto & chosenShotHit = fwdScratch.chosenShotHit;
            chosenShotHit.assign(sCount, 0.0);
            for (std::size_t si = 0; si < sCount; ++si)
            {
                if (shooterActive[si] == 0 || shooterFinalNet[si] <= 0)
                    continue;
                if (si < scratch.leftPrimaryRight.size() && scratch.leftPrimaryRight[si] >= 0)
                {
                    const std::size_t di = static_cast<std::size_t>(scratch.leftPrimaryRight[si]);
                    const std::int32_t effT = shooterFinalTurn[si];
                    out.primaryTarget[si] = static_cast<int>(di);
                    out.primaryTurn[si] = effT;
                    out.bestTurn[di] = std::min(out.bestTurn[di], effT);
                    if (effT < out.defCausalTurn[di])
                        out.defCausalTurn[di] = effT;
                    for (const auto & c : candidates)
                    {
                        if (c.shooterIdx == si && c.targetIdx == di)
                        {
                            chosenShotHit[si] = c.shotHit;
                            if (effT == 1)
                                out.t1StrikeDmg[di] = std::max(out.t1StrikeDmg[di], c.shotHit);
                            break;
                        }
                    }
                }
            }
            for (std::size_t si = 0; si < sCount; ++si)
            {
                const int diSigned = out.primaryTarget[si];
                if (diSigned < 0 || chosenShotHit[si] <= 0.0)
                    continue;
                const std::size_t di = static_cast<std::size_t>(diSigned);
                if (out.primaryTurn[si] <= out.defCausalTurn[di])
                    out.defPostHp[di] = std::max(0.0, engineHpAfterReply(out.defPostHp[di], chosenShotHit[si]));
            }
        }

        static void repriceSingleArcPerLeftFlow(
            std::size_t leftCount,
            std::size_t rightCount,
            std::span<const TeamValueDetail::BipartiteFlowArc> arcs,
            TeamValueDetail::BipartiteFlowScratch & scratch,
            UnifiedTeamEvaluator::FastCache::ForwardFlowMemo * memo,
            std::span<const MilliFunds> densityPriorityByLeft = {})
        {
            // Mutating scratch directly invalidates memo->total so later solveSideFlow calls never serve stale scratch.
            if (memo != nullptr)
                memo->total.reset();
            scratch.leftProfit.assign(leftCount, 0);
            scratch.rightProfit.assign(rightCount, 0);
            scratch.rightUsedFlow.assign(rightCount, 0);
            scratch.leftPrimaryRight.assign(leftCount, -1);
            scratch.leftPrimaryFlow.assign(leftCount, 0);
            if (leftCount == 0 || rightCount == 0 || arcs.empty())
                return;

            constexpr std::size_t NO_ARC = std::numeric_limits<std::size_t>::max();
            auto & rightCandArcs = scratch.ssaRightCandArcs;
            auto & rightArcs = scratch.ssaRightArcs;
            auto & rightMaxMelee = scratch.ssaRightMaxMelee;
            auto & assignedArc = scratch.ssaAssignedArc;
            rightCandArcs.prepare(rightCount, arcs, false);
            rightArcs.prepare(rightCount, arcs, false);
            if (assignedArc.size() < leftCount)
                assignedArc.resize(leftCount, NO_ARC);
            rightMaxMelee.assign(rightCount, std::numeric_limits<int>::max());

            for (std::size_t ai = 0; ai < arcs.size(); ++ai)
            {
                const auto & a = arcs[ai];
                if (a.left >= leftCount || a.right >= rightCount || a.cap <= 0 || a.unitProfitFull <= 0)
                    continue;
                if (a.consumesMeleeSlot)
                {
                    if (a.maxMeleeSlots >= 0)
                        rightMaxMelee[a.right] = std::min(rightMaxMelee[a.right], a.maxMeleeSlots);
                    if (a.maxMeleeSlots <= 0)
                        continue;
                }
                rightCandArcs[a.right].push_back(ai);
            }

            const bool useDensityOrder = densityPriorityByLeft.size() >= leftCount;
            for (std::size_t r = 0; r < rightCount; ++r)
            {
                auto cand = rightCandArcs[r];
                if (cand.empty())
                    continue;
                if (cand.size() == 1)
                {
                    const auto & a = arcs[cand[0]];
                    const std::int64_t used = std::min(TeamValueDetail::BIPARTITE_FLOW_SCALE, a.cap);
                    const MilliFunds contrib = (a.unitProfitFull * used) / TeamValueDetail::BIPARTITE_FLOW_SCALE;
                    if (contrib > 0)
                    {
                        scratch.leftProfit[a.left] = contrib;
                        scratch.rightProfit[r] = contrib;
                        scratch.rightUsedFlow[r] = used;
                        scratch.leftPrimaryRight[a.left] = static_cast<int>(r);
                        scratch.leftPrimaryFlow[a.left] = used;
                    }
                    continue;
                }
                if (useDensityOrder)
                {
                    std::sort(cand.begin(), cand.end(), [&](std::size_t a, std::size_t b) {
                        const MilliFunds pa = densityPriorityByLeft[arcs[a].left];
                        const MilliFunds pb = densityPriorityByLeft[arcs[b].left];
                        if (pa != pb)
                            return pa > pb;
                        if (arcs[a].unitProfitFull != arcs[b].unitProfitFull)
                            return arcs[a].unitProfitFull > arcs[b].unitProfitFull;
                        return arcs[a].left < arcs[b].left;
                    });
                    std::int64_t remCap = TeamValueDetail::BIPARTITE_FLOW_SCALE;
                    int meleeUsed = 0;
                    for (const std::size_t ai : cand)
                    {
                        if (remCap <= 0)
                            break;
                        if (arcs[ai].consumesMeleeSlot && meleeUsed >= rightMaxMelee[r])
                            continue;
                        const std::int64_t used = std::min(remCap, arcs[ai].cap);
                        if (used <= 0)
                            continue;
                        const MilliFunds contrib = (arcs[ai].unitProfitFull * used) / TeamValueDetail::BIPARTITE_FLOW_SCALE;
                        if (contrib > 0)
                        {
                            checkedAdd(scratch.leftProfit[arcs[ai].left], contrib);
                            checkedAdd(scratch.rightProfit[r], contrib);
                            scratch.rightUsedFlow[r] += used;
                            scratch.leftPrimaryRight[arcs[ai].left] = static_cast<int>(r);
                            scratch.leftPrimaryFlow[arcs[ai].left] = used;
                            if (arcs[ai].consumesMeleeSlot)
                                ++meleeUsed;
                            remCap -= used;
                        }
                    }
                    continue;
                }
                for (const std::size_t ai : cand)
                    assignedArc[arcs[ai].left] = NO_ARC;
                auto curArcs = rightArcs[r];
                curArcs.clear();
                int meleeUsed = 0;
                MilliFunds curVal = 0;
                for (;;)
                {
                    MilliFunds bestGain = 0;
                    std::size_t bestAi = NO_ARC;
                    MilliFunds bestNewVal = 0;
                    for (const std::size_t ai : cand)
                    {
                        if (assignedArc[arcs[ai].left] != NO_ARC)
                            continue;
                        if (arcs[ai].consumesMeleeSlot && meleeUsed >= rightMaxMelee[r])
                            continue;
                        const MilliFunds nv = evalRightNodeProfit(arcs, curArcs, NO_ARC, ai);
                        const MilliFunds gain = nv - curVal;
                        if (gain > bestGain || (gain == bestGain && gain > 0 && arcs[ai].left < arcs[bestAi].left))
                        {
                            bestGain = gain;
                            bestAi = ai;
                            bestNewVal = nv;
                        }
                    }
                    if (bestGain <= 0 || bestAi == NO_ARC)
                        break;
                    assignedArc[arcs[bestAi].left] = bestAi;
                    insertArcSorted(arcs, curArcs, bestAi);
                    if (arcs[bestAi].consumesMeleeSlot)
                        ++meleeUsed;
                    curVal = bestNewVal;
                }
                // Match solveSingleShotAssignment Phase 2 when melee-slot capacity blocks Phase-1 greedy additions.
                if (meleeUsed >= rightMaxMelee[r] && cand.size() > curArcs.size())
                {
                    for (;;)
                    {
                        bool improved = false;
                        for (const std::size_t ai : cand)
                        {
                            if (assignedArc[arcs[ai].left] != NO_ARC)
                                continue;
                            if (arcs[ai].consumesMeleeSlot && meleeUsed >= rightMaxMelee[r])
                                continue;
                            const MilliFunds nv = evalRightNodeProfit(arcs, curArcs, NO_ARC, ai);
                            if (nv > curVal)
                            {
                                assignedArc[arcs[ai].left] = ai;
                                insertArcSorted(arcs, curArcs, ai);
                                if (arcs[ai].consumesMeleeSlot)
                                    ++meleeUsed;
                                curVal = nv;
                                improved = true;
                            }
                        }
                        if (improved)
                            continue;
                        for (std::size_t idx1 = 0; idx1 < curArcs.size() && !improved; ++idx1)
                        {
                            const std::size_t ai1Old = curArcs[idx1];
                            const bool ai1OldMelee = arcs[ai1Old].consumesMeleeSlot;
                            for (const std::size_t ai2New : cand)
                            {
                                if (assignedArc[arcs[ai2New].left] != NO_ARC)
                                    continue;
                                const int meleeDelta =
                                    static_cast<int>(arcs[ai2New].consumesMeleeSlot) - static_cast<int>(ai1OldMelee);
                                if (meleeDelta > 0 && meleeUsed + meleeDelta > rightMaxMelee[r])
                                    continue;
                                const MilliFunds swapped = evalRightNodeProfit(arcs, curArcs, ai1Old, ai2New);
                                if (swapped > curVal)
                                {
                                    removeArcFromRight(curArcs, ai1Old);
                                    if (ai1OldMelee)
                                        --meleeUsed;
                                    assignedArc[arcs[ai1Old].left] = NO_ARC;
                                    assignedArc[arcs[ai2New].left] = ai2New;
                                    insertArcSorted(arcs, curArcs, ai2New);
                                    if (arcs[ai2New].consumesMeleeSlot)
                                        ++meleeUsed;
                                    curVal = swapped;
                                    improved = true;
                                    break;
                                }
                            }
                        }
                        if (!improved)
                            break;
                    }
                }
                std::int64_t remCap = TeamValueDetail::BIPARTITE_FLOW_SCALE;
                for (const std::size_t ai : curArcs)
                {
                    if (remCap <= 0)
                        break;
                    const std::int64_t used = std::min(remCap, arcs[ai].cap);
                    if (used <= 0)
                        continue;
                    const MilliFunds contrib = (arcs[ai].unitProfitFull * used) / TeamValueDetail::BIPARTITE_FLOW_SCALE;
                    checkedAdd(scratch.leftProfit[arcs[ai].left], contrib);
                    checkedAdd(scratch.rightProfit[r], contrib);
                    scratch.rightUsedFlow[r] += used;
                    scratch.leftPrimaryRight[arcs[ai].left] = static_cast<int>(r);
                    scratch.leftPrimaryFlow[arcs[ai].left] = used;
                    remCap -= used;
                }
            }
        }

        static bool evaluatePass2Strategy(
            const UnifiedTeamEvaluator & self,
            UnifiedTeamEvaluator::FastCache::ForwardFlowMemo * memo,
            int horizon,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            std::span<const PendingPass2FlowArc> pendingArcs,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            TeamValueDetail::BipartiteFlowScratch & scratch,
            UnifiedTeamEvaluator::FastCache::ForwardCombatScratch & fwdScratch,
            Pass2ArcCoverMode coverMode,
            std::span<const std::uint8_t> forceSoloArc,
            std::span<const std::int32_t> soloBestTurn,
            std::span<const double> soloT1Dmg,
            Pass2WaveOutcome & out,
            std::vector<std::uint8_t> * droppedOut = nullptr,
            std::vector<std::uint8_t> * penalizedOut = nullptr,
            std::vector<int> * stratTargetOut = nullptr,
            std::vector<int> * restrictOut = nullptr,
            const std::vector<int> * skipIfSameRestrict = nullptr,
            std::span<const std::uint8_t> excludeArc = {})
        {
            const std::size_t sCount = shooters.size();
            const std::size_t dCount = defenders.size();
            auto & candidates = fwdScratch.candidates;
            auto & indirectArcs = fwdScratch.indirectArcs;
            auto & flowArcs = fwdScratch.flowArcs;
            auto & extraOwner = fwdScratch.extraOwner;
            auto & tmpBestTurn = fwdScratch.coverTmpBestTurn;
            auto & tmpT1Dmg = fwdScratch.coverTmpT1Dmg;
            populatePass2Candidates(
                horizon, shooters, defenders, pendingArcs, candidates, indirectArcs,
                tmpBestTurn, tmpT1Dmg, coverMode, forceSoloArc, {}, excludeArc);
            if (candidates.empty())
            {
                out.totalNet = 0;
                out.leftProfit.assign(sCount, 0);
                out.rightProfit.assign(dCount, 0);
                out.rightUsed.assign(dCount, 0);
                out.primaryTurn.assign(sCount, horizon);
                out.primaryTarget.assign(sCount, NO_UNIT);
                out.bestTurn.assign(soloBestTurn.begin(), soloBestTurn.end());
                out.t1StrikeDmg.assign(soloT1Dmg.begin(), soloT1Dmg.end());
                out.defCausalTurn.assign(dCount, horizon);
                out.defPostHp.resize(dCount);
                for (std::size_t di = 0; di < dCount; ++di)
                    out.defPostHp[di] = defenders[di].hp;
                if (droppedOut != nullptr)
                    droppedOut->assign(sCount, 0);
                if (penalizedOut != nullptr)
                    penalizedOut->assign(sCount, 0);
                if (stratTargetOut != nullptr)
                    stratTargetOut->assign(sCount, NO_UNIT);
                if (restrictOut != nullptr)
                    restrictOut->assign(sCount, NO_UNIT);
                return true;
            }
            std::size_t totalLeft = sCount;
            extraOwner.clear();
            buildPass2FlowArcs(
                self, horizon, shooters, defenders, defOccGen, defOccGrid,
                candidates, indirectArcs, coverScratch, flowArcs, totalLeft, extraOwner);
            std::vector<TeamValueDetail::BipartiteFlowArc> savedCoverArcs;
            if (coverMode != Pass2ArcCoverMode::Uncovered)
                savedCoverArcs = flowArcs;
            solveSideFlow(self, totalLeft, dCount, std::move(flowArcs), scratch, memo, fwdScratch);

            // Re-price non-Uncovered assignments preserving cover-density priority so penalized arcs never steal HP back.
            if (coverMode != Pass2ArcCoverMode::Uncovered)
            {
                auto & restrictTarget = fwdScratch.coverRestrictTarget;
                restrictTarget.assign(sCount, NO_UNIT);
                bool anyAssigned = false;
                for (std::size_t si = 0; si < sCount; ++si)
                {
                    if (si < scratch.leftProfit.size() && scratch.leftProfit[si] > 0 &&
                        si < scratch.leftPrimaryRight.size() && scratch.leftPrimaryRight[si] >= 0)
                    {
                        restrictTarget[si] = scratch.leftPrimaryRight[si];
                        anyAssigned = true;
                    }
                }
                if (restrictOut != nullptr)
                    *restrictOut = restrictTarget;
                if (skipIfSameRestrict != nullptr && *skipIfSameRestrict == restrictTarget)
                    return false;
                if (anyAssigned)
                {
                    std::vector<MilliFunds> densityPriorityByLeft(sCount, 0);
                    for (const auto & a : savedCoverArcs)
                    {
                        if (a.left < sCount && static_cast<int>(a.right) == restrictTarget[a.left])
                            densityPriorityByLeft[a.left] = std::max(densityPriorityByLeft[a.left], a.unitProfitFull);
                    }
                    populatePass2Candidates(
                        horizon, shooters, defenders, pendingArcs, candidates, indirectArcs,
                        tmpBestTurn, tmpT1Dmg, Pass2ArcCoverMode::Uncovered, {}, restrictTarget, excludeArc);
                    totalLeft = sCount;
                    extraOwner.clear();
                    buildPass2FlowArcs(
                        self, horizon, shooters, defenders, defOccGen, defOccGrid,
                        candidates, indirectArcs, coverScratch, flowArcs, totalLeft, extraOwner);
                    repriceSingleArcPerLeftFlow(totalLeft, dCount, flowArcs, scratch, memo, densityPriorityByLeft);
                }
            }

            materializeWaveOutcome(
                horizon, shooters, defenders, pendingArcs, coverScratch, candidates, extraOwner,
                scratch, soloBestTurn, soloT1Dmg, fwdScratch, out, droppedOut, penalizedOut, stratTargetOut);
            return true;
        }

        static bool markDroppedPass2Arcs(
            std::span<const PendingPass2FlowArc> pendingArcs,
            std::span<const std::uint8_t> dropped,
            std::span<const int> targets,
            std::vector<std::uint8_t> & excludedArc)
        {
            bool added = false;
            for (std::size_t ai = 0; ai < pendingArcs.size(); ++ai)
            {
                if (excludedArc[ai] != 0)
                    continue;
                const auto & pa = pendingArcs[ai];
                if (pa.si < dropped.size() && dropped[pa.si] != 0 &&
                    pa.si < targets.size() && targets[pa.si] == static_cast<int>(pa.di))
                {
                    excludedArc[ai] = 1;
                    added = true;
                }
            }
            return added;
        }

        static bool hasSaturatedPenalizedTarget(
            std::span<const FwdUnitEntry> shooters,
            std::span<const PendingPass2FlowArc> pendingArcs,
            std::span<const std::size_t> targetArcCount,
            std::span<const std::uint8_t> winnerExcluded,
            const Pass2WaveOutcome & winner,
            std::span<const std::uint8_t> winnerPenalized,
            std::span<const int> winnerTarget,
            std::vector<int> & winnerMeleeOnTarget)
        {
            const std::size_t dCount = targetArcCount.size();
            bool anyContestedPen = false;
            for (std::size_t ai = 0; ai < pendingArcs.size(); ++ai)
            {
                if (winnerExcluded[ai] != 0)
                    continue;
                const auto & pa = pendingArcs[ai];
                if (pa.si >= winnerPenalized.size() || winnerPenalized[pa.si] == 0)
                    continue;
                if (pa.si >= winnerTarget.size() || winnerTarget[pa.si] != static_cast<int>(pa.di))
                    continue;
                if (pa.di < dCount && targetArcCount[pa.di] >= 2)
                {
                    anyContestedPen = true;
                    break;
                }
            }
            if (!anyContestedPen)
                return false;
            bool anyT1Melee = false;
            for (const auto & pa : pendingArcs)
            {
                const std::int32_t paFt = pa.pullbackEligible ? pa.pbFt : pa.trade.ft;
                if (paFt == 1 && shooters[pa.si].minR == 1 && pa.timing.mc > 0)
                {
                    anyT1Melee = true;
                    break;
                }
            }
            if (anyT1Melee)
            {
                winnerMeleeOnTarget.assign(dCount, 0);
                for (const auto & pa : pendingArcs)
                {
                    const std::int32_t paFt = pa.pullbackEligible ? pa.pbFt : pa.trade.ft;
                    if (paFt != 1 || pa.di >= dCount || pa.si >= winner.primaryTarget.size())
                        continue;
                    if (winner.primaryTarget[pa.si] == static_cast<int>(pa.di) &&
                        pa.si < winner.leftProfit.size() && winner.leftProfit[pa.si] > 0 &&
                        shooters[pa.si].minR == 1 && pa.timing.mc > 0)
                    {
                        ++winnerMeleeOnTarget[pa.di];
                    }
                }
            }
            else
            {
                winnerMeleeOnTarget.clear();
            }
            for (std::size_t ai = 0; ai < pendingArcs.size(); ++ai)
            {
                if (winnerExcluded[ai] != 0)
                    continue;
                const auto & pa = pendingArcs[ai];
                if (pa.si >= winnerPenalized.size() || winnerPenalized[pa.si] == 0)
                    continue;
                if (pa.si >= winnerTarget.size() || winnerTarget[pa.si] != static_cast<int>(pa.di))
                    continue;
                if (pa.di >= dCount || targetArcCount[pa.di] < 2)
                    continue;
                const bool hpSat = pa.di < winner.rightUsed.size() &&
                    winner.rightUsed[pa.di] >= TeamValueDetail::BIPARTITE_FLOW_SCALE;
                const std::int32_t paFt = pa.pullbackEligible ? pa.pbFt : pa.trade.ft;
                const bool meleeSat = anyT1Melee && paFt == 1 && shooters[pa.si].minR == 1 && pa.timing.mc > 0 &&
                    winnerMeleeOnTarget[pa.di] >= pa.timing.meleeSlots;
                if (hpSat || meleeSat)
                    return true;
            }
            return false;
        }

        // Monotone closure: exclude any cover-penalized arc on a resource-saturated contested target that crowds out cleaner teammates.
        static void runPenalizedCrowdingClosure(
            const UnifiedTeamEvaluator & self,
            UnifiedTeamEvaluator::FastCache::ForwardFlowMemo * memo,
            int horizon,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid,
            std::span<const PendingPass2FlowArc> pendingArcs,
            std::span<const std::size_t> targetArcCount,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            TeamValueDetail::BipartiteFlowScratch & scratch,
            UnifiedTeamEvaluator::FastCache::ForwardCombatScratch & fwdScratch,
            std::span<const std::int32_t> soloBestTurn,
            std::span<const double> soloT1Dmg,
            Pass2WaveOutcome & reoptWinner,
            std::vector<std::uint8_t> & reoptPenalized,
            std::vector<int> & reoptTarget,
            std::vector<std::uint8_t> & winnerExcluded,
            const Pass2WaveOutcome *& winner,
            const std::vector<std::uint8_t> *& winnerPenalized,
            const std::vector<int> *& winnerTarget)
        {
            const std::size_t arcCount = pendingArcs.size();
            const std::size_t dCount = defenders.size();
            std::vector<int> winnerMeleeOnTarget;
            if (!hasSaturatedPenalizedTarget(
                    shooters, pendingArcs, targetArcCount, winnerExcluded,
                    *winner, *winnerPenalized, *winnerTarget, winnerMeleeOnTarget))
                return;
            std::vector<std::uint8_t> trialExcluded(arcCount, 0);
            std::vector<std::uint8_t> trialDropped;
            std::vector<std::uint8_t> trialPenalized;
            std::vector<int> trialTarget;
            Pass2WaveOutcome trialOut;
            for (std::size_t pass = 0; pass < arcCount; ++pass)
            {
                if (pass > 0 && !hasSaturatedPenalizedTarget(
                        shooters, pendingArcs, targetArcCount, winnerExcluded,
                        *winner, *winnerPenalized, *winnerTarget, winnerMeleeOnTarget))
                    break;
                bool foundImprovement = false;
                MilliFunds bestPassNet = winner->totalNet;
                Pass2WaveOutcome bestPassOut;
                std::vector<std::uint8_t> bestPassPenalized;
                std::vector<int> bestPassTarget;
                std::vector<std::uint8_t> bestPassExcluded;
                for (std::size_t ai = 0; ai < arcCount; ++ai)
                {
                    if (winnerExcluded[ai] != 0)
                        continue;
                    const auto & pa = pendingArcs[ai];
                    if (pa.si >= winnerPenalized->size() || (*winnerPenalized)[pa.si] == 0)
                        continue;
                    if (pa.si >= winnerTarget->size() || (*winnerTarget)[pa.si] != static_cast<int>(pa.di))
                        continue;
                    if (pa.di >= dCount || targetArcCount[pa.di] < 2)
                        continue;
                    const bool hpSat = pa.di < winner->rightUsed.size() &&
                        winner->rightUsed[pa.di] >= TeamValueDetail::BIPARTITE_FLOW_SCALE;
                    const std::int32_t paFt = pa.pullbackEligible ? pa.pbFt : pa.trade.ft;
                    const bool meleeSat = !winnerMeleeOnTarget.empty() && paFt == 1 &&
                        shooters[pa.si].minR == 1 && pa.timing.mc > 0 &&
                        winnerMeleeOnTarget[pa.di] >= pa.timing.meleeSlots;
                    if (!hpSat && !meleeSat)
                        continue;
                    trialExcluded = winnerExcluded;
                    trialExcluded[ai] = 1;
                    for (std::size_t cleanIter = 0; cleanIter < arcCount; ++cleanIter)
                    {
                        trialDropped.clear();
                        trialPenalized.clear();
                        trialTarget.clear();
                        evaluatePass2Strategy(
                            self, memo, horizon, shooters, defenders, defOccGen, defOccGrid, pendingArcs, coverScratch,
                            scratch, fwdScratch, Pass2ArcCoverMode::Uncovered, {}, soloBestTurn, soloT1Dmg, trialOut,
                            &trialDropped, &trialPenalized, &trialTarget, nullptr, nullptr, trialExcluded);
                        if (trialOut.totalNet > bestPassNet)
                        {
                            bestPassNet = trialOut.totalNet;
                            bestPassOut = trialOut;
                            bestPassPenalized = trialPenalized;
                            bestPassTarget = trialTarget;
                            bestPassExcluded = trialExcluded;
                            foundImprovement = true;
                        }
                        if (!markDroppedPass2Arcs(pendingArcs, trialDropped, trialTarget, trialExcluded))
                            break;
                    }
                }
                if (!foundImprovement)
                    break;
                reoptWinner = std::move(bestPassOut);
                reoptPenalized = std::move(bestPassPenalized);
                reoptTarget = std::move(bestPassTarget);
                winnerExcluded = std::move(bestPassExcluded);
                winner = &reoptWinner;
                winnerPenalized = &reoptPenalized;
                winnerTarget = &reoptTarget;
            }
        }

        static MilliFunds buildSideFlow(
            const UnifiedTeamEvaluator & self,
            UnifiedTeamEvaluator::FastCache::ForwardFlowMemo * memo, int horizon,
            int minAllowedTurn,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::uint32_t defOccGen, const std::vector<std::uint32_t> & defOccGrid,
            const std::vector<int> & defKiGrid,
            const CoverBlockerOcc & shooterOcc,
            std::vector<MilliFunds> & rightProfitOut,
            std::vector<std::int64_t> & rightUsedOut,
            std::vector<MilliFunds> & leftProfitOut,
            std::vector<std::int32_t> & bestTurnOut,
            std::vector<std::int32_t> & primaryTurnOut,
            std::vector<int> & primaryTargetOut,
            std::vector<double> & t1StrikeDmgOut,
            std::vector<std::int32_t> & defCausalStrikeTurnOut,
            std::vector<double> & defPostStrikeHpOut,
            UnifiedTeamEvaluator::FastCache::ForwardCombatScratch & fwdScratch,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            const F1ReusableTimings * reusableTimings = nullptr,
            std::span<const FwdUnitEntry> preF1Shooters = {},
            std::span<const FwdUnitEntry> preF1Defenders = {},
            bool defOccUnchanged = false)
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
            auto & candidates = fwdScratch.candidates;
            auto & indirectArcs = fwdScratch.indirectArcs;
            candidates.clear();
            indirectArcs.clear();
            candidates.reserve(sCount * dCount);

            auto & defVisible = fwdScratch.defVisible;
            defVisible.assign(dCount, 1);
            for (std::size_t di = 0; di < dCount; ++di)
            {
                const int dKi = defenders[di].ki;
                if (dKi >= 0 && static_cast<std::size_t>(dKi) < self.m_local.units.size() &&
                    self.m_local.units[static_cast<std::size_t>(dKi)].isStealthed)
                {
                    defVisible[di] = defenders[di].revealedAtF0End ? 1 : 0;
                }
            }
            coverScratch.resetForSide(sCount, dCount, self.m_cellCount, horizon);
            auto & arcContribs = fwdScratch.arcContribs;
            auto & pendingArcs = fwdScratch.pendingArcs;
            pendingArcs.clear();
            pendingArcs.reserve(sCount * dCount);
            const bool canReuseF1Timing = reusableTimings != nullptr && defOccUnchanged &&
                preF1Shooters.size() == sCount && preF1Defenders.size() == dCount;
            PullbackEscCache pullbackEscCache;
            pullbackEscCache.init(self, dCount, &fwdScratch);
            auto & coverTouchCount = fwdScratch.coverTouchCount;
            coverTouchCount.assign(dCount, 0);
            bool canShareCover = false;
            for (std::size_t si = 0; si < sCount && !canShareCover; ++si)
            {
                const auto & s = shooters[si];
                if (!s.hasWeapons || s.readyTurn >= horizon || s.hp <= 0.0 ||
                    (s.f1ShotsUsed > 0 && s.f1ShotsUsed >= s.maxAmmo))
                    continue;
                ensureShooterCoverBase(self, defenders, si, s, coverScratch);
                for (const auto & cover : coverScratch.coverBaseByShooter[si])
                {
                    if (defenders[cover.idx].readyTurn < horizon &&
                        coverTouchCount[cover.idx]++ != 0)
                    {
                        canShareCover = true;
                        break;
                    }
                }
            }
            auto * contributors = canShareCover ? &arcContribs : nullptr;
            arcContribs.clear();

            for (std::size_t si = 0; si < sCount; ++si)
            {
                const auto & s = shooters[si];
                if (!s.hasWeapons || s.readyTurn >= horizon || s.hp <= 0.0 ||
                    (s.f1ShotsUsed > 0 && s.f1ShotsUsed >= s.maxAmmo))
                    continue;
                const bool sUnchanged = canReuseF1Timing &&
                    s.pos == preF1Shooters[si].pos && s.readyTurn == preF1Shooters[si].readyTurn &&
                    s.mustVacateProp == preF1Shooters[si].mustVacateProp &&
                    s.move == preF1Shooters[si].move && s.minR == preF1Shooters[si].minR &&
                    s.maxR == preF1Shooters[si].maxR;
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
                    const ArcReachTiming * reusedTiming = nullptr;
                    if (sUnchanged && !d.movedInF1 && d.pos == preF1Defenders[di].pos &&
                        d.readyTurn == preF1Defenders[di].readyTurn && d.fleeingE0 == preF1Defenders[di].fleeingE0)
                    {
                        reusedTiming = reusableTimings->lookup(si, di);
                    }
                    const auto timing = reusedTiming != nullptr ? *reusedTiming : computeArcReachTiming(
                        self, horizon, minAllowedTurn, s, d, si, di, defOccGen, defOccGrid,
                        defKiGrid, false, &coverScratch);
                    if (!timing.reachable)
                        continue;
                    ArcTradeOutcome trade = computeArcBaseTrade(
                        self, s, d, di, s.hp, baseDmg, timing, defOccGrid, &pullbackEscCache);
                    if (self.m_workerNeedsMainThread)
                        return 0;
                    if (trade.baseNet <= 0)
                        continue;
                    ensureShooterCoverBase(self, defenders, si, s, coverScratch);
                    const bool coverPossible = std::ranges::any_of(coverScratch.coverBaseByShooter[si], [&](const auto & cover) {
                        return cover.idx != di && defenders[cover.idx].readyTurn < horizon;
                    });
                    if (coverPossible)
                    {
                        trade = finishArcTrade(self, horizon, shooters, defenders, si, di, timing, defOccGen,
                            defOccGrid, shooterOcc, coverScratch, contributors, true, trade);
                    }
                    else
                    {
                        arcContribs.clear();
                        trade.net = trade.baseNet;
                        trade.valid = trade.ft < horizon;
                    }
                    if (!trade.valid)
                        continue;
                    const bool pbElig = (trade.ft >= 2 && d.move >= s.move && !timing.stationary && s.maxR <= 1);
                    std::size_t contribStart = 0;
                    std::size_t contribCount = 0;
                    if (!pbElig && !arcContribs.empty())
                    {
                        contribStart = coverScratch.allContributors.size();
                        contribCount = arcContribs.size();
                        coverScratch.allContributors.insert(
                            coverScratch.allContributors.end(), arcContribs.begin(), arcContribs.end());
                    }
                    pendingArcs.push_back(
                        PendingPass2FlowArc{si, di, timing, trade, pbElig, 0, trade.ft, contribStart, contribCount, coverPossible});
                }
            }
            // Evaluate pullback cover with zero premature claims so deterred or unpicked arcs never drain cover defenders.
            for (auto & pa : pendingArcs)
            {
                if (!pa.pullbackEligible)
                    continue;
                pa.pbFt = pa.trade.ft;
                if (!pa.coverPossible)
                    continue;
                pa.pbPen = computePullbackCoverPenalty(
                    self, shooters, pa.si, defenders, pa.di, pullbackEscCache, defOccGen, defOccGrid,
                    shooterOcc, {}, pa.timing.stationary, pa.trade.sAfterSame, pa.pbFt, pa.trade.baseNet,
                    coverScratch, contributors);
                if (!arcContribs.empty())
                {
                    pa.contribStart = coverScratch.allContributors.size();
                    pa.contribCount = arcContribs.size();
                    coverScratch.allContributors.insert(
                        coverScratch.allContributors.end(), arcContribs.begin(), arcContribs.end());
                }
            }

            // Detect shared cover defenders across distinct shooters to keep solo-cover fast path zero-overhead.
            auto & coverLastShooter = fwdScratch.coverLastShooter;
            coverTouchCount.assign(dCount, 0);
            coverLastShooter.assign(dCount, sCount);
            bool anySharedCover = false;
            for (const auto & pa : pendingArcs)
            {
                for (std::size_t k = 0; k < pa.contribCount; ++k)
                {
                    const std::size_t ci = coverScratch.allContributors[pa.contribStart + k].coverIdx;
                    if (ci < dCount && coverLastShooter[ci] != pa.si)
                    {
                        coverLastShooter[ci] = pa.si;
                        if (coverTouchCount[ci] < COVER_TOUCH_SHARED_THRESHOLD)
                        {
                            ++coverTouchCount[ci];
                            if (coverTouchCount[ci] >= COVER_TOUCH_SHARED_THRESHOLD)
                                anySharedCover = true;
                        }
                    }
                }
            }

            TeamValueDetail::BipartiteFlowScratch localScratch;
            auto & scratch = memo != nullptr ? memo->scratch : localScratch;

            if (!anySharedCover)
            {
                populatePass2Candidates(
                    horizon, shooters, defenders, pendingArcs, candidates, indirectArcs, bestTurnOut, t1StrikeDmgOut);
                if (candidates.empty())
                {
                    rightProfitOut.assign(dCount, 0);
                    rightUsedOut.assign(dCount, 0);
                    leftProfitOut.assign(sCount, 0);
                    return 0;
                }
                auto & flowArcs = fwdScratch.flowArcs;
                flowArcs.clear();
                std::size_t totalLeft = sCount;
                auto & extraOwner = fwdScratch.extraOwner;
                extraOwner.clear();
                buildPass2FlowArcs(
                    self, horizon, shooters, defenders, defOccGen, defOccGrid,
                    candidates, indirectArcs, coverScratch, flowArcs, totalLeft, extraOwner);
                const MilliFunds flowTotal = solveSideFlow(
                    self, totalLeft, dCount, std::move(flowArcs), scratch, memo, fwdScratch);
                rightProfitOut = scratch.rightProfit;
                rightUsedOut = scratch.rightUsedFlow;
                leftProfitOut.assign(
                    scratch.leftProfit.begin(), scratch.leftProfit.begin() + static_cast<std::ptrdiff_t>(sCount));
                for (std::size_t k = 0; k < extraOwner.size(); ++k)
                {
                    const std::size_t ownerSi = extraOwner[k];
                    if (ownerSi < sCount && sCount + k < scratch.leftProfit.size())
                        checkedAdd(leftProfitOut[ownerSi], scratch.leftProfit[sCount + k]);
                }
                auto & chosenShotHit = fwdScratch.chosenShotHit;
                chosenShotHit.assign(sCount, 0.0);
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

            // Record baseline solo-surviving timing/T1 damage so dropped attackers never fabricate threats.
            auto & soloBestTurn = fwdScratch.coverSoloBestTurn;
            auto & soloT1Dmg = fwdScratch.coverSoloT1Dmg;
            soloBestTurn.assign(dCount, horizon);
            soloT1Dmg.assign(dCount, 0.0);
            for (const auto & pa : pendingArcs)
            {
                const MilliFunds soloNet = pa.trade.net - pa.pbPen;
                const std::int32_t soloFt = pa.pullbackEligible ? pa.pbFt : pa.trade.ft;
                if (soloNet > 0 && soloFt < horizon)
                {
                    soloBestTurn[pa.di] = std::min(soloBestTurn[pa.di], soloFt);
                    if (soloFt == 1)
                        soloT1Dmg[pa.di] = std::max(soloT1Dmg[pa.di], pa.trade.hit);
                }
            }

            auto & wave1 = fwdScratch.coverWave1;
            auto & wave2 = fwdScratch.coverWave2;
            auto & wave3 = fwdScratch.coverWave3;
            auto & droppedMask = fwdScratch.coverDroppedMask;
            auto & penalizedMask = fwdScratch.coverPenalizedMask;
            auto & strat2Target = fwdScratch.coverStrat2Target;

            std::vector<int> wave1RestrictTarget;
            std::vector<int> wave1Target;
            std::vector<int> wave3Target;
            std::vector<std::uint8_t> wave1Dropped;
            std::vector<std::uint8_t> wave1Penalized;
            std::vector<std::uint8_t> wave3Dropped;
            std::vector<std::uint8_t> wave3Penalized;
            evaluatePass2Strategy(
                self, memo, horizon, shooters, defenders, defOccGen, defOccGrid, pendingArcs, coverScratch,
                scratch, fwdScratch, Pass2ArcCoverMode::SoloCovered, {}, soloBestTurn, soloT1Dmg, wave1,
                &wave1Dropped, &wave1Penalized, &wave1Target, &wave1RestrictTarget);
            evaluatePass2Strategy(
                self, memo, horizon, shooters, defenders, defOccGen, defOccGrid, pendingArcs, coverScratch,
                scratch, fwdScratch, Pass2ArcCoverMode::Uncovered, {}, soloBestTurn, soloT1Dmg, wave2,
                &droppedMask, &penalizedMask, &strat2Target);

            std::vector<std::size_t> targetArcCount(dCount, 0);
            for (const auto & pa : pendingArcs)
            {
                if (pa.di < dCount)
                    ++targetArcCount[pa.di];
            }

            bool runStrat3 = false;
            auto & forceSoloArc = fwdScratch.coverForceSoloArc;
            forceSoloArc.assign(pendingArcs.size(), 0);
            for (std::size_t si = 0; si < sCount; ++si)
            {
                if (droppedMask[si] != 0)
                {
                    runStrat3 = true;
                    break;
                }
            }
            if (!runStrat3)
            {
                for (std::size_t si = 0; si < sCount && !runStrat3; ++si)
                {
                    if (penalizedMask[si] == 0 || strat2Target[si] < 0)
                        continue;
                    MilliFunds curArcSoloPen = 0;
                    MilliFunds curArcSoloNet = 0;
                    for (const auto & pa : pendingArcs)
                    {
                        if (pa.si == si && static_cast<int>(pa.di) == strat2Target[si])
                        {
                            curArcSoloPen = pa.pullbackEligible ? pa.pbPen : pa.trade.wingmanPenalty;
                            curArcSoloNet = pa.trade.net - pa.pbPen;
                            break;
                        }
                    }
                    // Never force solo pricing on a shared-cover arc that only survives via cover sharing.
                    if (penalizedMask[si] == 2 && curArcSoloNet <= 0)
                        continue;
                    // Penalized shooter on a shared target may crowd out cheaper uncovered teammates.
                    const std::size_t tgtDi = static_cast<std::size_t>(strat2Target[si]);
                    if (tgtDi < dCount && targetArcCount[tgtDi] >= 2)
                    {
                        runStrat3 = true;
                        break;
                    }
                    for (const auto & pa : pendingArcs)
                    {
                        if (pa.si == si && static_cast<int>(pa.di) != strat2Target[si])
                        {
                            const MilliFunds altPen = pa.pullbackEligible ? pa.pbPen : pa.trade.wingmanPenalty;
                            if (altPen < curArcSoloPen)
                            {
                                runStrat3 = true;
                                break;
                            }
                        }
                    }
                }
            }

            bool hasWave3 = false;
            if (runStrat3)
            {
                std::size_t forcedCount = 0;
                for (std::size_t ai = 0; ai < pendingArcs.size(); ++ai)
                {
                    const auto & pa = pendingArcs[ai];
                    const bool penalizedSelfTarget = (penalizedMask[pa.si] != 0 &&
                        static_cast<int>(pa.di) == strat2Target[pa.si] &&
                        (penalizedMask[pa.si] == 1 || (pa.trade.net - pa.pbPen) > 0));
                    if (droppedMask[pa.si] != 0 || penalizedSelfTarget)
                    {
                        forceSoloArc[ai] = 1;
                        ++forcedCount;
                    }
                }
                // All-0 matches wave2 (Uncovered) and all-1 matches wave1 (SoloCovered), so skip duplicate wave3.
                if (forcedCount > 0 && forcedCount < pendingArcs.size())
                {
                    hasWave3 = evaluatePass2Strategy(
                        self, memo, horizon, shooters, defenders, defOccGen, defOccGrid, pendingArcs, coverScratch,
                        scratch, fwdScratch, Pass2ArcCoverMode::SelectiveSolo, forceSoloArc, soloBestTurn, soloT1Dmg, wave3,
                        &wave3Dropped, &wave3Penalized, &wave3Target, nullptr, &wave1RestrictTarget);
                }
            }

            const Pass2WaveOutcome * winner = &wave1;
            const std::vector<std::uint8_t> * winnerDropped = &wave1Dropped;
            const std::vector<std::uint8_t> * winnerPenalized = &wave1Penalized;
            const std::vector<int> * winnerTarget = &wave1Target;
            if (wave2.totalNet > winner->totalNet)
            {
                winner = &wave2;
                winnerDropped = &droppedMask;
                winnerPenalized = &penalizedMask;
                winnerTarget = &strat2Target;
            }
            if (hasWave3 && wave3.totalNet > winner->totalNet)
            {
                winner = &wave3;
                winnerDropped = &wave3Dropped;
                winnerPenalized = &wave3Penalized;
                winnerTarget = &wave3Target;
            }

            // Exclude only cover-dropped (si, di) arcs so dropped shooters keep safe fallback targets.
            std::vector<std::uint8_t> excludedArc(pendingArcs.size(), 0);
            std::vector<std::uint8_t> winnerExcluded(pendingArcs.size(), 0);
            Pass2WaveOutcome reoptWinner;
            std::vector<std::uint8_t> reoptPenalized;
            std::vector<int> reoptTarget;
            if (markDroppedPass2Arcs(pendingArcs, *winnerDropped, *winnerTarget, excludedArc))
            {
                std::vector<std::uint8_t> trialDropped;
                std::vector<std::uint8_t> trialPenalized;
                std::vector<int> trialTarget;
                Pass2WaveOutcome reoptTrial;
                for (std::size_t iter = 0; iter < pendingArcs.size(); ++iter)
                {
                    trialDropped.clear();
                    trialPenalized.clear();
                    trialTarget.clear();
                    evaluatePass2Strategy(
                        self, memo, horizon, shooters, defenders, defOccGen, defOccGrid, pendingArcs, coverScratch,
                        scratch, fwdScratch, Pass2ArcCoverMode::Uncovered, {}, soloBestTurn, soloT1Dmg, reoptTrial,
                        &trialDropped, &trialPenalized, &trialTarget, nullptr, nullptr, excludedArc);
                    if (reoptTrial.totalNet > winner->totalNet)
                    {
                        reoptWinner = std::move(reoptTrial);
                        reoptPenalized = trialPenalized;
                        reoptTarget = trialTarget;
                        winnerExcluded = excludedArc;
                        winner = &reoptWinner;
                        winnerPenalized = &reoptPenalized;
                        winnerTarget = &reoptTarget;
                    }
                    if (!markDroppedPass2Arcs(pendingArcs, trialDropped, trialTarget, excludedArc))
                        break;
                }
            }
            runPenalizedCrowdingClosure(
                self, memo, horizon, shooters, defenders, defOccGen, defOccGrid, pendingArcs, targetArcCount,
                coverScratch, scratch, fwdScratch, soloBestTurn, soloT1Dmg,
                reoptWinner, reoptPenalized, reoptTarget, winnerExcluded, winner, winnerPenalized, winnerTarget);

            rightProfitOut = winner->rightProfit;
            rightUsedOut = winner->rightUsed;
            leftProfitOut = winner->leftProfit;
            bestTurnOut = winner->bestTurn;
            primaryTurnOut = winner->primaryTurn;
            primaryTargetOut = winner->primaryTarget;
            t1StrikeDmgOut = winner->t1StrikeDmg;
            defCausalStrikeTurnOut = winner->defCausalTurn;
            defPostStrikeHpOut = winner->defPostHp;
            return winner->totalNet;
        }

        struct Pass2Outputs
        {
            std::vector<MilliFunds> & rightProfit;
            std::vector<std::int64_t> & rightUsed;
            std::vector<MilliFunds> & leftProfit;
            std::vector<std::int32_t> & bestTurn;
            std::vector<std::int32_t> & primaryTurn;
            std::vector<int> & primaryTarget;
            std::vector<double> & t1Damage;
            std::vector<std::int32_t> & causalTurn;
            std::vector<double> & postHp;
        };

        static MilliFunds solvePass2Side(
            const UnifiedTeamEvaluator & self, UnifiedTeamEvaluator::FastCache::ForwardFlowMemo * flowMemo,
            int horizon, std::span<const FwdUnitEntry> shooters, std::span<const FwdUnitEntry> defenders,
            std::uint32_t defOccGen, const std::vector<std::uint32_t> & defOccGrid,
            const std::vector<int> & defKiGrid, const CoverBlockerOcc & shooterOcc, Pass2Outputs out,
            UnifiedTeamEvaluator::FastCache::ForwardCombatScratch & fwdScratch, bool enemySide,
            const F1ReusableTimings * timings, std::span<const FwdUnitEntry> preF1Shooters,
            std::span<const FwdUnitEntry> preF1Defenders, bool defOccUnchanged)
        {
            constexpr int firstPass2Turn = 2;
            if (fwdScratch.pass2ScratchEnemySide != enemySide)
            {
                // Stable geometry survives side changes while the larger SEE tables share one scratch.
                std::swap(fwdScratch.pass2CoverScratch.geometry, fwdScratch.inactivePass2Geometry);
                fwdScratch.pass2ScratchEnemySide = enemySide;
            }
            return buildSideFlow(
                self, flowMemo, horizon, firstPass2Turn, shooters, defenders, defOccGen, defOccGrid, defKiGrid,
                shooterOcc, out.rightProfit, out.rightUsed, out.leftProfit, out.bestTurn, out.primaryTurn,
                out.primaryTarget, out.t1Damage, out.causalTurn, out.postHp, fwdScratch,
                fwdScratch.pass2CoverScratch, timings, preF1Shooters, preF1Defenders, defOccUnchanged);
        }

        using E0EscapeKey = std::tuple<int, int, MilliFunds, int, int>;

        static MilliFunds e0FleeProfitableNetAt(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> ours,
            std::size_t si,
            std::span<const FwdUnitEntry> opps,
            std::size_t di,
            TilePoint q,
            int mc,
            const TerrainDefenseRule & qDef,
            std::uint32_t occOppGen,
            const std::vector<std::uint32_t> & occOppGenGrid,
            const CoverBlockerOcc & shooterOcc,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch)
        {
            const auto & u = ours[si];
            const auto & target = opps[di];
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
            const MilliFunds eLoss = combatCapitalLoss(target.cost, target.hp, eAfter) + lethalCargoLoss(target, eAfter);
            if (eLoss <= 0)
                return 0;
            const int fireDist = stationaryU
                ? std::clamp(manhattanDistance(u.pos, q), u.minR, u.maxR)
                : u.maxR;
            double uAfterSame = uFireHp;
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
                    uAfterSame = engineHpAfterReply(uFireHp, engineShotDamage(rawC));
                    uCtr = combatCapitalLoss(u.cost, uFireHp, uAfterSame) + lethalCargoLoss(u, uAfterSame);
                }
            }
            const MilliFunds baseNet = std::max<MilliFunds>(0, eLoss - uCtr);
            if (baseNet <= 0)
                return 0;
            std::int32_t effFt = 1;
            const MilliFunds coverPen = computeUncoveredWingmanPenalty(
                self, ours, opps, si, di, stationaryU, uAfterSame, baseNet,
                occOppGen, occOppGenGrid, shooterOcc, effFt, coverScratch, nullptr);
            return std::max<MilliFunds>(0, baseNet - coverPen);
        }

        static MilliFunds e0FleeOffensiveF1GainAt(
            const UnifiedTeamEvaluator & self,
            int horizon,
            const FwdUnitEntry & le,
            const std::vector<const FwdUnitEntry *> & damagingOurs,
            const std::vector<const FwdUnitEntry *> & offensiveOurs,
            TilePoint q,
            std::uint32_t occOurGen,
            const std::vector<std::uint32_t> & occOurGenGrid,
            std::uint32_t occOppGen,
            const std::vector<std::uint32_t> & occOppGenGrid)
        {
            if (horizon <= 1 || !le.hasWeapons || le.readyTurn > 1 || le.hp <= 0.0 || offensiveOurs.empty())
                return 0;
            const int leEffGrid = self.effectiveGridId(le.grid);
            const int leMinStep = leEffGrid >= 0 ? self.gridMinStepCost(leEffGrid) : 0;
            const bool isMelee = le.canMoveAndFire && le.minR == 1 && le.maxR == 1;
            const int w = self.m_local.width;
            const int h = self.m_local.height;
            const MilliFunds leLiveCap = unitLiveTotalCap(le, le.hp);

            const auto coverPenaltyAtSquare = [&](TilePoint sq, int targetKi, double targetAfterHp, double leAfterHp,
                                                  MilliFunds capPen) -> MilliFunds {
                if (leAfterHp <= 0.0 || capPen <= 0)
                    return 0;
                const TerrainDefenseRule sqDef = fastDefenseAt(self, le.ki, sq);
                const MilliFunds leRemCap = unitLiveTotalCap(le, leAfterHp);
                MilliFunds bestSingle = 0;
                MilliFunds sumPen = 0;
                for (const FwdUnitEntry * cp : damagingOurs)
                {
                    const auto & c = *cp;
                    if (c.readyTurn > 1 || c.hp <= 0.0)
                        continue;
                    const double cHp = (c.ki == targetKi) ? targetAfterHp : c.hp;
                    if (cHp <= 0.0)
                        continue;
                    const int md = manhattanDistance(c.pos, sq);
                    int fireDist = 1;
                    if (!c.canMoveAndFire)
                    {
                        if (c.mustVacateProp || md < c.minR || md > c.maxR)
                            continue;
                        fireDist = md;
                    }
                    else
                    {
                        const int cEffGrid = self.effectiveGridId(c.grid);
                        const int cMinStep = cEffGrid >= 0 ? self.gridMinStepCost(cEffGrid) : 0;
                        if (cMinStep >= 1 && md > c.move / cMinStep + c.maxR)
                            continue;
                        const int cmc = self.attackRingPathCost(c.ki, c.pos, sq, c.minR, c.maxR);
                        if (cmc > c.move)
                            continue;
                        fireDist = c.minR == 1 ? 1 : std::clamp(md, c.minR, c.maxR);
                    }
                    const double cBase = self.maxWeaponBaseDamage(c.ki, le.ki, fireDist);
                    if (cBase <= 0.0)
                        continue;
                    const double rawC = terrainReducedDamage(sqDef, cBase, cHp, ceilHpSteps(leAfterHp));
                    const double hitC = engineShotDamage(rawC);
                    if (hitC <= 0.0)
                        continue;
                    const double lePost = engineHpAfterReply(leAfterHp, hitC);
                    const MilliFunds leLoss = combatCapitalLoss(le.cost, leAfterHp, lePost) +
                        (lePost <= 0.0 ? le.loadedCargoCost : 0);
                    MilliFunds cLoss = 0;
                    if (lePost > 0.0 && fireDist == 1 && le.minR <= 1 && self.unitCanCounterAtDistance(le.ki, 1))
                    {
                        const double retBase = self.maxWeaponBaseDamage(le.ki, c.ki, 1);
                        if (retBase > 0.0)
                        {
                            const TerrainDefenseRule cDef = fastDefenseAt(self, c.ki, c.pos);
                            const double rawRet = sameActionCounterDamage(cDef, retBase, leAfterHp, rawC, ceilHpSteps(cHp));
                            const double cPost = engineHpAfterReply(cHp, engineShotDamage(rawRet));
                            cLoss = combatCapitalLoss(c.cost, cHp, cPost) + (cPost <= 0.0 ? c.loadedCargoCost : 0);
                        }
                    }
                    const MilliFunds netRet = std::max<MilliFunds>(0, leLoss - cLoss);
                    if (netRet <= 0)
                        continue;
                    bestSingle = std::max(bestSingle, netRet);
                    checkedAdd(sumPen, netRet);
                    if (sumPen >= capPen || sumPen >= leRemCap)
                        return std::min(leRemCap, sumPen);
                }
                return std::min(leRemCap, std::max(bestSingle, sumPen));
            };

            MilliFunds bestGain = 0;
            for (const FwdUnitEntry * up : offensiveOurs)
            {
                const auto & u = *up;
                if (u.hp <= 0.0 || u.cost <= 0)
                    continue;
                const int md = manhattanDistance(q, u.pos);
                int fireDist = 1;
                if (!le.canMoveAndFire)
                {
                    if (le.mustVacateProp || md < le.minR || md > le.maxR)
                        continue;
                    fireDist = md;
                }
                else
                {
                    if (leMinStep >= 1 && md > le.move / leMinStep + le.maxR)
                        continue;
                    const int mc = self.attackRingPathCost(le.ki, q, u.pos, le.minR, le.maxR);
                    if (mc > le.move)
                        continue;
                    fireDist = le.minR == 1 ? 1 : std::clamp(md, le.minR, le.maxR);
                }
                const double baseDmg = self.maxWeaponBaseDamage(le.ki, u.ki, fireDist);
                if (baseDmg <= 0.0)
                    continue;
                const TerrainDefenseRule uDef = fastDefenseAt(self, u.ki, u.pos);
                const double rawDmg = terrainReducedDamage(uDef, baseDmg, le.hp, ceilHpSteps(u.hp));
                const double hit = engineShotDamage(rawDmg);
                if (hit <= 0.0)
                    continue;
                const double uAfter = engineHpAfterReply(u.hp, hit);
                const MilliFunds uLoss = combatCapitalLoss(u.cost, u.hp, uAfter) + (uAfter <= 0.0 ? u.loadedCargoCost : 0);
                const bool uCtrs = uAfter > 0.0 && u.hasWeapons &&
                    (fireDist == 1
                        ? (u.minR <= 1 && self.unitCanCounterAtDistance(u.ki, 1))
                        : (self.unitCanCounterOnRangeAttacks(u.ki) && self.unitCanCounterAtDistance(u.ki, fireDist)));
                const double ctrBase = uCtrs ? self.maxWeaponBaseDamage(u.ki, le.ki, fireDist) : 0.0;
                const auto evalAtSquare = [&](TilePoint sq, bool knownSafeAtQ) -> MilliFunds {
                    double leAfter = le.hp;
                    MilliFunds leLoss = 0;
                    if (ctrBase > 0.0)
                    {
                        const TerrainDefenseRule sqDef = fastDefenseAt(self, le.ki, sq);
                        const double rawCtr = sameActionCounterDamage(sqDef, ctrBase, u.hp, rawDmg, ceilHpSteps(le.hp));
                        leAfter = engineHpAfterReply(le.hp, engineShotDamage(rawCtr));
                        leLoss = combatCapitalLoss(le.cost, le.hp, leAfter) + (leAfter <= 0.0 ? le.loadedCargoCost : 0);
                    }
                    const MilliFunds baseNet = uLoss - leLoss;
                    if (baseNet <= 0)
                        return 0;
                    const MilliFunds pen = knownSafeAtQ ? 0
                        : coverPenaltyAtSquare(sq, u.ki, uAfter, leAfter, baseNet);
                    return std::max<MilliFunds>(0, baseNet - pen);
                };

                MilliFunds bestNet = 0;
                if (isMelee)
                {
                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    {
                        const StepVector sv = entryStep(dir);
                        const TilePoint sq{u.pos.x + sv.dx, u.pos.y + sv.dy};
                        if (sq.x < 0 || sq.x >= w || sq.y < 0 || sq.y >= h)
                            continue;
                        if (sq != q)
                        {
                            const std::size_t cell = static_cast<std::size_t>(sq.y) * static_cast<std::size_t>(w) +
                                static_cast<std::size_t>(sq.x);
                            if ((occOurGen != 0 && cell < occOurGenGrid.size() && occOurGenGrid[cell] == occOurGen) ||
                                (occOppGen != 0 && cell < occOppGenGrid.size() && occOppGenGrid[cell] == occOppGen))
                            {
                                continue;
                            }
                            if (self.gridTileDistance(le.grid, q, sq, false) > le.move)
                                continue;
                        }
                        bestNet = std::max(bestNet, evalAtSquare(sq, sq == q));
                        if (bestNet >= uLoss)
                            break;
                    }
                }
                else
                {
                    const bool inRangeAtQ = md >= le.minR && md <= le.maxR;
                    bestNet = evalAtSquare(q, inRangeAtQ);
                }
                if (bestNet > 0)
                {
                    const MilliFunds discounted = (bestNet * static_cast<MilliFunds>(horizon - 1)) / horizon;
                    bestGain = std::max(bestGain, std::min(leLiveCap > 0 ? discounted : bestNet, discounted));
                }
            }
            return bestGain;
        }

        static E0EscapeKey e0FleeScoreTile(
            const UnifiedTeamEvaluator & self,
            int horizon,
            std::span<const FwdUnitEntry> ours,
            std::vector<FwdUnitEntry> & opps,
            std::size_t di,
            const std::vector<const FwdUnitEntry *> & damagingOurs,
            const std::vector<const FwdUnitEntry *> & offensiveOurs,
            TilePoint q,
            std::uint32_t occOurGen,
            const std::vector<std::uint32_t> & occOurGenGrid,
            std::uint32_t occOppGen,
            std::vector<std::uint32_t> & occOppGenGrid,
            const CoverBlockerOcc & shooterOcc,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            const E0EscapeKey & floorKey,
            bool & pruned)
        {
            pruned = false;
            auto & le = opps[di];
            const TilePoint savedPos = le.pos;
            std::size_t savedCell = 0;
            std::uint32_t savedOcc = 0;
            const bool movedQ = (q != savedPos);
            if (movedQ)
            {
                if (savedPos.x >= 0 && savedPos.x < self.m_local.width && savedPos.y >= 0 && savedPos.y < self.m_local.height)
                {
                    savedCell = static_cast<std::size_t>(savedPos.y) * static_cast<std::size_t>(self.m_local.width) +
                        static_cast<std::size_t>(savedPos.x);
                    if (savedCell < occOppGenGrid.size())
                    {
                        savedOcc = occOppGenGrid[savedCell];
                        occOppGenGrid[savedCell] = 0;
                    }
                }
                le.pos = q;
            }
            struct RestoreQGuard
            {
                bool active{false};
                FwdUnitEntry & entry;
                TilePoint pos;
                std::vector<std::uint32_t> & grid;
                std::size_t cell{0};
                std::uint32_t occ{0};
                UnifiedTeamEvaluator::CoverEvalScratch & scratch;
                bool prevAllowEvadeMemo{true};
                ~RestoreQGuard()
                {
                    scratch.allowEvadeMemo = prevAllowEvadeMemo;
                    if (!active)
                        return;
                    entry.pos = pos;
                    if (cell < grid.size())
                        grid[cell] = occ;
                }
            } restoreGuard{movedQ, le, savedPos, occOppGenGrid, savedCell, savedOcc, coverScratch, coverScratch.allowEvadeMemo};
            if (movedQ)
                coverScratch.allowEvadeMemo = false;
            const TerrainDefenseRule qDef = fastDefenseAt(self, le.ki, q);
            // When an F1-safe tile is already known, reject F1-unsafe tiles first before any multi-turn path lookup.
            if (horizon > 1 && std::get<0>(floorKey) > 0)
            {
                for (const FwdUnitEntry * up : damagingOurs)
                {
                    const auto & u = *up;
                    const std::size_t si = static_cast<std::size_t>(up - ours.data());
                    if (u.readyTurn > 1)
                        continue;
                    const int md = manhattanDistance(u.pos, q);
                    if (!u.canMoveAndFire)
                    {
                        if (u.mustVacateProp || md < u.minR || md > u.maxR)
                            continue;
                        if (e0FleeProfitableNetAt(self, ours, si, opps, di, q, 0, qDef, occOppGen, occOppGenGrid, shooterOcc, coverScratch) > 0)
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
                    if (mc <= u.move &&
                        e0FleeProfitableNetAt(self, ours, si, opps, di, q, mc, qDef, occOppGen, occOppGenGrid, shooterOcc, coverScratch) > 0)
                    {
                        pruned = true;
                        return {0, 1, 0, mc, 0};
                    }
                }
            }
            const MilliFunds leCap = unitLiveTotalCap(le, le.hp);
            int minTurn = horizon;
            int minCost = UNIFIED_UNREACHABLE_COST;
            MilliFunds sumF1Net = 0;
            for (const FwdUnitEntry * up : damagingOurs)
            {
                const auto & u = *up;
                const std::size_t si = static_cast<std::size_t>(up - ours.data());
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
                    const MilliFunds f1Net = e0FleeProfitableNetAt(
                        self, ours, si, opps, di, q, mc, qDef, occOppGen, occOppGenGrid, shooterOcc, coverScratch);
                    if (f1Net <= 0)
                        continue;
                    MilliFunds nextSum = sumF1Net;
                    checkedAdd(nextSum, f1Net);
                    sumF1Net = std::min(leCap, nextSum);
                }
                minCost = std::min(minCost, mc);
                minTurn = std::min(minTurn, ft);
                const int safeFlag = sumF1Net == 0 ? 1 : 0;
                const int effTurn = safeFlag != 0 ? minTurn : 1;
                if (safeFlag == 0)
                {
                    if (std::tuple{safeFlag, effTurn, -sumF1Net} <
                        std::tuple{std::get<0>(floorKey), std::get<1>(floorKey), std::get<2>(floorKey)})
                    {
                        pruned = true;
                        return {safeFlag, effTurn, -sumF1Net, minCost, 0};
                    }
                }
                else if (std::tuple{safeFlag, effTurn} < std::tuple{std::get<0>(floorKey), std::get<1>(floorKey)})
                {
                    pruned = true;
                    return {safeFlag, effTurn, 0, minCost, 0};
                }
            }
            const int safeFlag = sumF1Net == 0 ? 1 : 0;
            const int effTurn = safeFlag != 0 ? minTurn : 1;
            MilliFunds oppF1Gain = 0;
            if (safeFlag != 0 && !offensiveOurs.empty() &&
                std::tuple{safeFlag, effTurn} >= std::tuple{std::get<0>(floorKey), std::get<1>(floorKey)})
            {
                oppF1Gain = e0FleeOffensiveF1GainAt(
                    self, horizon, le, damagingOurs, offensiveOurs, q,
                    occOurGen, occOurGenGrid, occOppGen, occOppGenGrid);
            }
            return {safeFlag, effTurn, oppF1Gain - sumF1Net, minCost, qDef.stars};
        }

        static bool tryAssignMeleeTrapSlot(
            std::uint8_t candMask,
            std::array<std::uint8_t, ENTRY_DIRECTIONS.size()> & slotOwnerMask,
            std::uint8_t visitedSlots)
        {
            for (std::size_t bit = 0; bit < ENTRY_DIRECTIONS.size(); ++bit)
            {
                const std::uint8_t flag = static_cast<std::uint8_t>(1u << bit);
                if ((candMask & flag) == 0 || (visitedSlots & flag) != 0)
                    continue;
                visitedSlots |= flag;
                if (slotOwnerMask[bit] == 0 || tryAssignMeleeTrapSlot(slotOwnerMask[bit], slotOwnerMask, visitedSlots))
                {
                    slotOwnerMask[bit] = candMask;
                    return true;
                }
            }
            return false;
        }

        static bool hasMultiAttackerF1TrapAt(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> ours,
            std::span<const std::pair<const FwdUnitEntry *, int>> f1Reachers,
            std::span<const FwdUnitEntry> opps,
            std::size_t di,
            const TerrainDefenseRule & initEDef,
            std::uint32_t occOppGen,
            const std::vector<std::uint32_t> & occOppGenGrid,
            const std::vector<int> & occOppKiGrid,
            const CoverBlockerOcc & shooterOcc,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch)
        {
            const auto & le = opps[di];
            if (f1Reachers.size() < 2)
                return false;
            struct F1HitCandidate
            {
                const FwdUnitEntry * u{nullptr};
                int mc{0};
                double baseDmg{0.0};
                double uFireHp{0.0};
                bool consumesMeleeSlot{false};
                std::uint8_t adjMask{0};
            };
            std::vector<F1HitCandidate> cands;
            cands.reserve(f1Reachers.size());
            for (const auto & [up, mc] : f1Reachers)
            {
                const auto & u = *up;
                const double bDmg = self.maxWeaponBaseDamage(u.ki, le.ki, u.minR);
                if (bDmg <= 0.0)
                    continue;
                const bool consumesMelee = (u.minR == 1 && u.maxR == 1);
                std::uint8_t adjMask = 0;
                if (consumesMelee)
                {
                    if (u.canMoveAndFire && u.move > 0)
                    {
                        adjMask = computeReachableMeleeMask(self, u, le, occOppGen, occOppGenGrid, occOppKiGrid);
                    }
                    else
                    {
                        for (std::size_t dirIdx = 0; dirIdx < ENTRY_DIRECTIONS.size(); ++dirIdx)
                        {
                            const StepVector sv = entryStep(ENTRY_DIRECTIONS[dirIdx]);
                            if (u.pos.x == le.pos.x + sv.dx && u.pos.y == le.pos.y + sv.dy)
                            {
                                adjMask = static_cast<std::uint8_t>(1u << dirIdx);
                                break;
                            }
                        }
                    }
                    if (adjMask == 0)
                        continue;
                }
                const bool stationaryU = (mc == 0 && !u.mustVacateProp);
                const int uRepSteps = stationaryU ? repairStepsAt(self, u.ki, u.pos) : 0;
                double uFireHp = u.hp;
                if (uRepSteps > 0 && u.hp < UNIFIED_HP_STEPS_DOUBLE)
                    uFireHp = std::min(UNIFIED_HP_STEPS_DOUBLE, u.hp + static_cast<double>(uRepSteps));
                cands.push_back(F1HitCandidate{up, mc, bDmg, uFireHp, consumesMelee, adjMask});
            }
            if (cands.size() < 2)
                return false;
            std::stable_sort(cands.begin(), cands.end(), [](const F1HitCandidate & a, const F1HitCandidate & b) {
                if (a.baseDmg != b.baseDmg)
                    return a.baseDmg > b.baseDmg;
                return a.u->ki < b.u->ki;
            });
            std::array<std::uint8_t, ENTRY_DIRECTIONS.size()> slotOwnerMask{};
            double remHp = le.hp;
            MilliFunds totalELoss = 0;
            MilliFunds totalUCtr = 0;
            MilliFunds sumAttackerPostCap = 0;
            std::vector<MilliFunds> maxDefCoverRetal(opps.size(), 0);
            std::vector<UnifiedTeamEvaluator::CoverEvalScratch::CoverContributor> trapContribs;
            for (const auto & c : cands)
            {
                if (remHp <= 0.0)
                    break;
                if (c.consumesMeleeSlot && !tryAssignMeleeTrapSlot(c.adjMask, slotOwnerMask, 0))
                    continue;
                const auto & u = *c.u;
                const std::size_t si = static_cast<std::size_t>(c.u - ours.data());
                const double rawH = terrainReducedDamage(initEDef, c.baseDmg, c.uFireHp, ceilHpSteps(remHp));
                const double h = engineShotDamage(rawH);
                if (h <= 0.0)
                    continue;
                const double eAfter = engineHpAfterReply(remHp, h);
                const MilliFunds eLoss = combatCapitalLoss(le.cost, remHp, eAfter) + lethalCargoLoss(le, eAfter);
                const bool stationaryU = (c.mc == 0 && !u.mustVacateProp);
                const int fireDist = stationaryU
                    ? std::clamp(manhattanDistance(u.pos, le.pos), u.minR, u.maxR)
                    : u.maxR;
                double uAfterSame = c.uFireHp;
                MilliFunds uCtr = 0;
                if (eAfter > 0.0 && self.unitCanCounterAtDistance(le.ki, fireDist))
                {
                    const double retD = self.maxWeaponBaseDamage(le.ki, u.ki, fireDist);
                    if (retD > 0.0)
                    {
                        TerrainDefenseRule fDef{};
                        if (fireDist == 1 && u.canMoveAndFire)
                            fDef = self.bestMeleeFiringDefense(u.ki, u.pos, le.pos, u.move, std::max(1, u.move));
                        if (stationaryU && self.m_local.defense)
                        {
                            const TerrainDefenseRule uPosDef = fastDefenseAt(self, u.ki, u.pos);
                            if (uPosDef.stars > fDef.stars)
                                fDef = uPosDef;
                        }
                        const double rawC = sameActionCounterDamage(fDef, retD, remHp, rawH, ceilHpSteps(c.uFireHp));
                        uAfterSame = engineHpAfterReply(c.uFireHp, engineShotDamage(rawC));
                        uCtr = combatCapitalLoss(u.cost, c.uFireHp, uAfterSame) + lethalCargoLoss(u, uAfterSame);
                    }
                }
                const MilliFunds attPostCap = unitLiveTotalCap(u, uAfterSame);
                if (attPostCap > 0)
                {
                    std::int32_t effFt = 1;
                    computeUncoveredWingmanPenalty(
                        self, ours, opps, si, di, stationaryU, uAfterSame, attPostCap,
                        occOppGen, occOppGenGrid, shooterOcc, effFt, coverScratch, &trapContribs);
                    for (const auto & cc : trapContribs)
                    {
                        if (cc.coverIdx < maxDefCoverRetal.size())
                            maxDefCoverRetal[cc.coverIdx] = std::max(maxDefCoverRetal[cc.coverIdx], std::min(attPostCap, cc.net));
                    }
                    checkedAdd(sumAttackerPostCap, attPostCap);
                }
                checkedAdd(totalELoss, eLoss);
                checkedAdd(totalUCtr, uCtr);
                remHp = eAfter;
            }
            MilliFunds conservedCover = 0;
            for (const MilliFunds r : maxDefCoverRetal)
                checkedAdd(conservedCover, r);
            conservedCover = std::min(conservedCover, sumAttackerPostCap);
            return totalELoss > totalUCtr + conservedCover;
        }

        static void applyEnemyE0Flee(
            const UnifiedTeamEvaluator & self,
            int horizon,
            std::span<const FwdUnitEntry> ours,
            std::vector<FwdUnitEntry> & opps,
            std::uint32_t occOurGen, const std::vector<std::uint32_t> & occOurGenGrid,
            const std::vector<int> & occOurKiGrid,
            std::uint32_t occOppGen, std::vector<std::uint32_t> & occOppGenGrid,
            std::vector<int> & occOppKiGrid,
            UnifiedTeamEvaluator::FastCache::ForwardCombatScratch & fwdScratch,
            std::vector<TilePoint> * fledOrigPosOut = nullptr)
        {
            if (fledOrigPosOut != nullptr)
                fledOrigPosOut->assign(opps.size(), INVALID_TILE);
            const CoverBlockerOcc shooterOcc{occOurGen, &occOurGenGrid, &occOurKiGrid, INVALID_TILE};
            using FwdMemo = UnifiedTeamEvaluator::ForwardCombatMemoState;
            const FwdMemo * masterFwd =
                (self.m_isWorkerClone && self.m_masterOwner != nullptr && self.m_masterOwner->m_fast)
                    ? self.m_masterOwner->m_fast->forwardMemo.get()
                    : nullptr;
            FwdMemo * localFwd = self.m_fast ? self.m_fast->forwardMemo.get() : nullptr;
            auto & escapeTiles = fwdScratch.fleeEscapeTiles;
            auto & damagingOurs = fwdScratch.fleeDamagingOurs;
            auto & f1Reachers = fwdScratch.fleeF1Reachers;
            UnifiedTeamEvaluator::CoverEvalScratch localCoverScratch;
            auto & coverScratch = getCoverScratch(self, localCoverScratch);
            coverScratch.resetForSide(ours.size(), opps.size(), self.m_cellCount, horizon);
            for (std::size_t di = 0; di < opps.size(); ++di)
            {
                auto & le = opps[di];
                if (le.firedInE0 || le.usedInF1Ret || le.move <= 0 || le.grid < 0)
                    continue;
                if (static_cast<std::size_t>(le.grid) >= self.m_local.grids.size())
                    continue;
                if (le.ki >= 0 && static_cast<std::size_t>(le.ki) < self.m_knowledge.units().size() &&
                    self.m_knowledge.units()[static_cast<std::size_t>(le.ki)].capturePoints > 0)
                    continue;
                const auto & leGrid = self.m_local.grids[static_cast<std::size_t>(le.grid)];
                bool canMemoFlee = (masterFwd != nullptr || localFwd != nullptr) && !leGrid.hasZeroCost();
                FwdMemo::E0FleeKey fleeKey;
                if (canMemoFlee)
                {
                    fleeKey.horizon = horizon;
                    fleeKey.enemy = FwdMemo::makeUnitKey(le);
                    fleeKey.enemyExtraFlags = static_cast<std::uint8_t>(
                        static_cast<unsigned>(le.firedInE0) | (static_cast<unsigned>(le.usedInF1Ret) << 1U));
                    std::size_t fh = hashCombine(static_cast<std::size_t>(horizon), static_cast<std::size_t>(fleeKey.enemyExtraFlags));
                    fh = FwdMemo::hashUnitKey(fh, fleeKey.enemy);
                    int maxDamagingOurMove = 0;
                    int maxDamagingOurRange = 1;
                    const int leOffReach = (le.hasWeapons && le.readyTurn <= 1)
                        ? ((le.canMoveAndFire ? (2 * le.move) : le.move) + le.maxR)
                        : -1;
                    for (const auto & u : ours)
                    {
                        const bool damagesLe = u.hasWeapons &&
                            (self.maxWeaponBaseDamage(u.ki, le.ki, u.minR) > 0.0 ||
                             manhattanDistance(u.pos, le.pos) <= u.move + u.maxR);
                        const bool targetOfLe = leOffReach >= 0 && u.hp > 0.0 && u.cost > 0 &&
                            manhattanDistance(u.pos, le.pos) <= leOffReach &&
                            self.maxWeaponBaseDamage(le.ki, u.ki, le.minR) > 0.0;
                        if (damagesLe)
                        {
                            if (u.grid >= 0 && static_cast<std::size_t>(u.grid) < self.m_local.grids.size() &&
                                self.m_local.grids[static_cast<std::size_t>(u.grid)].hasZeroCost())
                            {
                                canMemoFlee = false;
                                break;
                            }
                            maxDamagingOurMove = std::max(maxDamagingOurMove, u.move);
                            maxDamagingOurRange = std::max(maxDamagingOurRange, u.maxR);
                            fleeKey.damagingOurs.push_back(FwdMemo::makeUnitKey(u));
                            fh = FwdMemo::hashUnitKey(fh, fleeKey.damagingOurs.back());
                        }
                        if (targetOfLe)
                        {
                            fleeKey.offensiveOurs.push_back(FwdMemo::makeUnitKey(u));
                            fh = FwdMemo::hashUnitKey(fh, fleeKey.offensiveOurs.back());
                        }
                    }
                    // Hash cover-capable teammates in canonical ki order so cold==warm holds with cover-gated flee.
                    int maxCoverOppReach = 0;
                    if (canMemoFlee)
                    {
                        for (const auto & o : opps)
                        {
                            if (o.ki == le.ki || !o.hasWeapons || o.hp <= 0.0)
                                continue;
                            if (o.grid >= 0 && static_cast<std::size_t>(o.grid) < self.m_local.grids.size() &&
                                self.m_local.grids[static_cast<std::size_t>(o.grid)].hasZeroCost())
                            {
                                canMemoFlee = false;
                                break;
                            }
                            maxCoverOppReach = std::max(maxCoverOppReach, o.move + o.maxR);
                            fleeKey.coverOpps.push_back(FwdMemo::makeUnitKey(o));
                            fh = FwdMemo::hashUnitKey(fh, fleeKey.coverOpps.back());
                        }
                    }
                    if (canMemoFlee)
                    {
                        const int ourBoxR = std::max(
                            le.move + maxDamagingOurRange + maxCoverOppReach + 1,
                            leOffReach >= 0 ? (leOffReach + 1) : 0);
                        const int oppBoxR = std::max(
                            std::max(le.move, maxDamagingOurMove) + maxDamagingOurRange + 1,
                            leOffReach >= 0 ? (leOffReach + 1) : 0);
                        const auto packOcc = [](TilePoint p, std::uint64_t sideBit) noexcept {
                            constexpr unsigned COORD_SHIFT = 16U;
                            constexpr std::uint64_t COORD_MASK = 0xFFFFULL;
                            return (sideBit << (COORD_SHIFT * 2U)) |
                                ((static_cast<std::uint64_t>(static_cast<std::uint32_t>(p.y)) & COORD_MASK) << COORD_SHIFT) |
                                (static_cast<std::uint64_t>(static_cast<std::uint32_t>(p.x)) & COORD_MASK);
                        };
                        for (const auto & u : ours)
                        {
                            if (manhattanDistance(u.pos, le.pos) <= ourBoxR)
                                fleeKey.occBox.push_back(packOcc(u.pos, 0ULL));
                        }
                        for (const auto & o : opps)
                        {
                            if (o.ki != le.ki && manhattanDistance(o.pos, le.pos) <= oppBoxR)
                                fleeKey.occBox.push_back(packOcc(o.pos, 1ULL));
                        }
                        std::sort(fleeKey.occBox.begin(), fleeKey.occBox.end());
                        for (const std::uint64_t v : fleeKey.occBox)
                            fh = hashCombine(fh, static_cast<std::size_t>(v));
                        fleeKey.hash = fh;
                        const FwdMemo::E0FleeVal * hit = nullptr;
                        if (masterFwd != nullptr)
                        {
                            if (const auto it = masterFwd->e0FleeCache.find(fleeKey); it != masterFwd->e0FleeCache.end())
                                hit = &it->second;
                        }
                        if (hit == nullptr && localFwd != nullptr)
                        {
                            if (const auto it = localFwd->e0FleeCache.find(fleeKey); it != localFwd->e0FleeCache.end())
                                hit = &it->second;
                        }
                        if (hit != nullptr)
                        {
                            if (hit->bestQ != le.pos)
                            {
                                if (fledOrigPosOut != nullptr)
                                    (*fledOrigPosOut)[di] = le.pos;
                                if (le.pos.x >= 0 && le.pos.x < self.m_local.width && le.pos.y >= 0 && le.pos.y < self.m_local.height)
                                {
                                    const std::size_t oldIdx = static_cast<std::size_t>(le.pos.y) * static_cast<std::size_t>(self.m_local.width) +
                                        static_cast<std::size_t>(le.pos.x);
                                    if (occOppKiGrid[oldIdx] == le.ki)
                                        occOppGenGrid[oldIdx] = 0;
                                }
                                le.pos = hit->bestQ;
                                le.fleeingE0 = hit->fleeingE0;
                                if (hit->bestQ.x >= 0 && hit->bestQ.x < self.m_local.width && hit->bestQ.y >= 0 && hit->bestQ.y < self.m_local.height)
                                {
                                    const std::size_t newIdx = static_cast<std::size_t>(hit->bestQ.y) * static_cast<std::size_t>(self.m_local.width) +
                                        static_cast<std::size_t>(hit->bestQ.x);
                                    occOppGenGrid[newIdx] = occOppGen;
                                    occOppKiGrid[newIdx] = le.ki;
                                }
                                coverScratch.resetForSide(ours.size(), opps.size(), self.m_cellCount, horizon);
                            }
                            continue;
                        }
                    }
                }
                const TerrainDefenseRule initEDef = fastDefenseAt(self, le.ki, le.pos);
                const FwdUnitEntry * threateningU = nullptr;
                f1Reachers.clear();
                for (std::size_t si = 0; si < ours.size(); ++si)
                {
                    const auto & u = ours[si];
                    if (!u.hasWeapons || u.readyTurn > 1 || (!u.canMoveAndFire && u.mustVacateProp))
                        continue;
                    const int mc = self.attackRingPathCost(u.ki, u.pos, le.pos, u.minR, u.maxR);
                    const bool hitsF1 = u.canMoveAndFire
                        ? (mc == 0 || (u.move > 0 && mc <= u.move))
                        : (mc == 0 && manhattanDistance(u.pos, le.pos) >= u.minR && manhattanDistance(u.pos, le.pos) <= u.maxR);
                    if (!hitsF1)
                        continue;
                    if (e0FleeProfitableNetAt(self, ours, si, opps, di, le.pos, mc, initEDef, occOppGen, occOppGenGrid, shooterOcc, coverScratch) > 0)
                    {
                        threateningU = &u;
                        break;
                    }
                    f1Reachers.emplace_back(&u, mc);
                }
                if (threateningU == nullptr &&
                    hasMultiAttackerF1TrapAt(self, ours, f1Reachers, opps, di, initEDef, occOppGen, occOppGenGrid, occOppKiGrid, shooterOcc, coverScratch))
                {
                    threateningU = f1Reachers.front().first;
                }
                TilePoint bestQ = le.pos;
                bool bestFleeing = false;
                if (threateningU != nullptr)
                {
                    collectDialReachableUnoccupied(
                        self, leGrid,
                        le.pos, le.move, le.ignoresCollision,
                        occOurGen, occOurGenGrid, occOppGen, occOppGenGrid,
                        self.gridMaxFiniteCost(le.grid), escapeTiles);
                    if (!escapeTiles.empty())
                    {
                        damagingOurs.clear();
                        damagingOurs.push_back(threateningU);
                        for (const auto & u : ours)
                        {
                            if (&u != threateningU && u.hasWeapons && self.maxWeaponBaseDamage(u.ki, le.ki, u.minR) > 0.0)
                                damagingOurs.push_back(&u);
                        }
                        std::vector<const FwdUnitEntry *> offensiveOurs;
                        if (horizon > 1 && le.hasWeapons && le.readyTurn <= 1 && le.hp > 0.0)
                        {
                            const int offReach = (le.canMoveAndFire ? (2 * le.move) : le.move) + le.maxR;
                            for (const auto & u : ours)
                            {
                                if (u.hp > 0.0 && u.cost > 0 &&
                                    manhattanDistance(u.pos, le.pos) <= offReach &&
                                    self.maxWeaponBaseDamage(le.ki, u.ki, le.minR) > 0.0)
                                {
                                    offensiveOurs.push_back(&u);
                                }
                            }
                        }
                        bool dummyPruned = false;
                        const E0EscapeKey minKey{0, 0, std::numeric_limits<MilliFunds>::min(), std::numeric_limits<int>::min(), 0};
                        E0EscapeKey bestSc = e0FleeScoreTile(
                            self, horizon, ours, opps, di, damagingOurs, offensiveOurs, le.pos,
                            occOurGen, occOurGenGrid, occOppGen, occOppGenGrid, shooterOcc, coverScratch, minKey, dummyPruned);
                        for (const TilePoint q : escapeTiles)
                        {
                            bool pruned = false;
                            const E0EscapeKey sc = e0FleeScoreTile(
                                self, horizon, ours, opps, di, damagingOurs, offensiveOurs, q,
                                occOurGen, occOurGenGrid, occOppGen, occOppGenGrid, shooterOcc, coverScratch, bestSc, pruned);
                            if (!pruned && sc > bestSc)
                            {
                                bestSc = sc;
                                bestQ = q;
                            }
                        }
                        bestFleeing = (bestQ != le.pos) && (std::get<0>(bestSc) != 0);
                        // Clear temporary q coverBase entries unconditionally so cold==warm holds even when bestQ == le.pos.
                        coverScratch.resetForSide(ours.size(), opps.size(), self.m_cellCount, horizon);
                    }
                }
                if (canMemoFlee && localFwd != nullptr)
                {
                    if (self.m_isWorkerClone && localFwd->e0FleeCache.size() >= E0_FLEE_CACHE_MAX_ENTRIES)
                        localFwd->e0FleeCache.clear();
                    const FwdMemo::E0FleeVal fVal{bestQ, bestFleeing};
                    if (self.m_isWorkerClone)
                        localFwd->deltaE0Flee.emplace_back(fleeKey, fVal);
                    localFwd->e0FleeCache.try_emplace(std::move(fleeKey), fVal);
                }
                if (bestQ != le.pos)
                {
                    if (fledOrigPosOut != nullptr)
                        (*fledOrigPosOut)[di] = le.pos;
                    if (le.pos.x >= 0 && le.pos.x < self.m_local.width && le.pos.y >= 0 && le.pos.y < self.m_local.height)
                    {
                        const std::size_t oldIdx = static_cast<std::size_t>(le.pos.y) * static_cast<std::size_t>(self.m_local.width) +
                            static_cast<std::size_t>(le.pos.x);
                        if (occOppKiGrid[oldIdx] == le.ki)
                            occOppGenGrid[oldIdx] = 0;
                    }
                    le.pos = bestQ;
                    le.fleeingE0 = bestFleeing;
                    if (bestQ.x >= 0 && bestQ.x < self.m_local.width && bestQ.y >= 0 && bestQ.y < self.m_local.height)
                    {
                        const std::size_t newIdx = static_cast<std::size_t>(bestQ.y) * static_cast<std::size_t>(self.m_local.width) +
                            static_cast<std::size_t>(bestQ.x);
                        occOppGenGrid[newIdx] = occOppGen;
                        occOppKiGrid[newIdx] = le.ki;
                    }
                    coverScratch.resetForSide(ours.size(), opps.size(), self.m_cellCount, horizon);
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
            const UnifiedTeamEvaluator & self, int effGrid, TilePoint adj, int move, int sKi, int dKi,
            std::span<const FwdUnitEntry> shooters, std::span<const FwdUnitEntry> defenders)
        {
            int otherUnitDist = std::numeric_limits<int>::max();
            const auto scanSide = [&](std::span<const FwdUnitEntry> side) {
                for (const auto & u : side)
                {
                    if (u.ki == sKi || u.ki == dKi || u.hp <= 0.0 || u.pos == INVALID_TILE)
                        continue;
                    const int ud = adj == u.pos ? 0 : self.gridTurnSteppedTurns(effGrid, adj, u.pos, move, true);
                    if (ud < UNIFIED_UNREACHABLE_COST)
                        otherUnitDist = std::min(otherUnitDist, ud);
                }
            };
            scanSide(shooters);
            scanSide(defenders);
            return otherUnitDist;
        }

        static TilePoint pickF1MeleeSquare(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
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
                const int dCost = adj == s.pos ? 0 : self.gridTileDistance(effGrid, s.pos, adj, false);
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
                    bestOtherUnitDist = computeF1MeleeOtherUnitDist(
                        self, effGrid, bestSq, s.move, s.ki, d.ki, shooters, defenders);
                    hasBestOtherUnitDist = true;
                }
                const int otherUnitDist = computeF1MeleeOtherUnitDist(
                    self, effGrid, adj, s.move, s.ki, d.ki, shooters, defenders);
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
            const MilliFunds dLoss = combatCapitalLoss(d.cost, curDefHp, dAfter) + lethalCargoLoss(d, dAfter);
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
                    sCtr = combatCapitalLoss(s.cost, s.hp, sAfterSame) + lethalCargoLoss(s, sAfterSame);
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
            const MilliFunds dLiveCap = unitLiveTotalCap(defender, defender.hp);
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
                const auto & arc = *arcs[bnb.order[idx]];
                const double rawMax = std::max(
                    terrainReducedDamage(arc.dDef, arc.baseDmg, shooters[arc.shooterIdx].hp, 1),
                    terrainReducedDamage(arc.dDef, arc.baseDmg, shooters[arc.shooterIdx].hp, UNIT_HP_STEPS));
                const double hitMax = engineShotDamage(rawMax);
                const MilliFunds capLoss = combatCapitalLoss(
                    defender.cost, UNIFIED_HP_STEPS_DOUBLE, engineHpAfterReply(UNIFIED_HP_STEPS_DOUBLE, hitMax)) +
                    std::max<MilliFunds>(0, defender.loadedCargoCost);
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
                d.cost, UNIFIED_HP_STEPS_DOUBLE, engineHpAfterReply(UNIFIED_HP_STEPS_DOUBLE, hitMax)) +
                std::max<MilliFunds>(0, d.loadedCargoCost);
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
            const CoverBlockerOcc & shooterOcc,
            UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            UnifiedTeamEvaluator::FastCache::ForwardCombatScratch & fwdScratch,
            std::vector<F1ArcCandidate> & f1ArcsOut,
            std::vector<F1ArcCandidate> & f1UncovArcsOut,
            bool & hasSharedF1CoverOut,
            std::vector<MilliFunds> & laterFloorByShooterOut,
            std::vector<std::int32_t> & bestTurnOut,
            F1ReusableTimings * reusableTimingsOut = nullptr,
            std::span<const std::uint8_t> excludedShooters = {})
        {
            hasSharedF1CoverOut = false;
            const std::size_t sCount = shooters.size();
            const std::size_t dCount = defenders.size();
            if (reusableTimingsOut != nullptr)
                reusableTimingsOut->reset(sCount, dCount);
            auto & defVisible = fwdScratch.f1DefVisible;
            defVisible.assign(dCount, 1);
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
                if (!s.hasWeapons || s.usedInF1Ret || s.readyTurn > 1 || s.hp <= 0.0 ||
                    (!excludedShooters.empty() && excludedShooters[si] != 0))
                {
                    continue;
                }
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

            coverScratch.resetForSide(sCount, dCount, self.m_cellCount, horizon);
            auto & laterDirectProfits = fwdScratch.f1LaterDirectProfits;
            laterDirectProfits.clear();
            auto & targetHasF1Attacker = fwdScratch.f1TargetHasAttacker;
            targetHasF1Attacker.assign(dCount, 0);
            auto & f1ArcContribs = fwdScratch.f1ArcContribs;
            f1ArcContribs.clear();
            auto & f1CoverTouchCount = fwdScratch.f1CoverTouchCount;
            f1CoverTouchCount.assign(dCount, 0);
            auto & f1CoverLastShooter = fwdScratch.f1CoverLastShooter;
            f1CoverLastShooter.assign(dCount, sCount);
            auto & deferredFloorTimings = fwdScratch.f1DeferredFloorTimings;
            deferredFloorTimings.clear();
            auto & pendingFloorArcs = fwdScratch.f1PendingFloorArcs;
            pendingFloorArcs.clear();

            for (std::size_t si = 0; si < sCount; ++si)
            {
                const auto & s = shooters[si];
                if (!s.hasWeapons || s.usedInF1Ret || s.readyTurn >= horizon || s.hp <= 0.0 ||
                    (!excludedShooters.empty() && excludedShooters[si] != 0))
                {
                    continue;
                }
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
                        self, horizon, 0, s, d, si, di, defOccGen, defOccGrid, defKiGrid, true, &coverScratch);
                    if (!timing.reachable)
                        continue;
                    if (timing.rawFtAtLeastTwo && timing.ft >= 2 && reusableTimingsOut != nullptr)
                        reusableTimingsOut->store(si, di, timing);
                    if (timing.ft > 1 && s.f1ShotsUsed + 1 < s.maxAmmo)
                        continue;
                    if (timing.ft >= 2)
                    {
                        deferredFloorTimings.push_back(DeferredFloorTiming{si, di, baseDmg, timing});
                        continue;
                    }
                    const ArcTradeOutcome trade = computeArcTrade(
                        self, horizon, shooters, defenders, si, di, s.hp, baseDmg, timing,
                        defOccGen, defOccGrid, shooterOcc, coverScratch, &f1ArcContribs, true);
                    if (!trade.valid || (trade.ft > 1 && s.f1ShotsUsed + 1 < s.maxAmmo))
                        continue;
                    if (trade.ft >= 2)
                    {
                        if (trade.net > 0)
                            pendingFloorArcs.push_back(PendingF1FloorArc{si, di, timing, trade});
                        continue;
                    }
                    const MilliFunds dLiveCap = unitLiveTotalCap(d, dBaseHp);
                    const MilliFunds uncovEffNet = std::min(trade.baseNet, dLiveCap);
                    const MilliFunds uncovProfit = (uncovEffNet * (horizon - trade.ft)) / horizon;
                    if (uncovProfit <= 0)
                        continue;
                    std::size_t contribStart = 0;
                    std::size_t contribCount = 0;
                    if (!f1ArcContribs.empty())
                    {
                        contribStart = coverScratch.allContributors.size();
                        contribCount = f1ArcContribs.size();
                        coverScratch.allContributors.insert(
                            coverScratch.allContributors.end(), f1ArcContribs.begin(), f1ArcContribs.end());
                        for (const auto & cc : f1ArcContribs)
                        {
                            if (cc.coverIdx < dCount && f1CoverLastShooter[cc.coverIdx] != si)
                            {
                                f1CoverLastShooter[cc.coverIdx] = si;
                                if (++f1CoverTouchCount[cc.coverIdx] >= 2)
                                    hasSharedF1CoverOut = true;
                            }
                        }
                    }
                    f1UncovArcsOut.push_back(F1ArcCandidate{
                        si, di, timing.mc, timing.stationary, (s.minR == 1 && timing.mc > 0), timing.adjMask,
                        trade.fireDist, baseDmg, trade.dDef, trade.dDefHp, trade.sDef, 0,
                        uncovEffNet, uncovProfit, trade.hit, trade.sAfterSame, contribStart, contribCount});
                    const MilliFunds effNet = std::min(trade.net, dLiveCap);
                    const MilliFunds profit = (effNet * (horizon - trade.ft)) / horizon;
                    if (profit <= 0)
                        continue;
                    targetHasF1Attacker[di] = 1;
                    bestTurnOut[di] = std::min(bestTurnOut[di], 1);
                    f1ArcsOut.push_back(F1ArcCandidate{
                        si, di, timing.mc, timing.stationary, (s.minR == 1 && timing.mc > 0), timing.adjMask,
                        trade.fireDist, baseDmg, trade.dDef, trade.dDefHp, trade.sDef, trade.wingmanPenalty,
                        effNet, profit, trade.hit, trade.sAfterSame, contribStart, contribCount});
                }
            }
            // Skip Turn-2+ trade and pullback-cover floor calculation when zero Turn-1 F1 arcs exist.
            if (f1ArcsOut.empty() && (!hasSharedF1CoverOut || f1UncovArcsOut.empty()))
            {
                laterFloorByShooterOut.assign(sCount, 0);
                return;
            }
            auto & shooterHasF1Arc = fwdScratch.f1ShooterHasArc;
            shooterHasF1Arc.assign(sCount, 0);
            for (const auto & a : f1ArcsOut)
                shooterHasF1Arc[a.shooterIdx] = 1;
            if (hasSharedF1CoverOut)
            {
                for (const auto & a : f1UncovArcsOut)
                    shooterHasF1Arc[a.shooterIdx] = 1;
            }
            PullbackEscCache f1PullbackEscCache;
            f1PullbackEscCache.init(self, dCount, &fwdScratch);
            for (const auto & dt : deferredFloorTimings)
            {
                const auto & s = shooters[dt.si];
                const ArcTradeOutcome trade = computeArcTrade(
                    self, horizon, shooters, defenders, dt.si, dt.di, s.hp, dt.baseDmg, dt.timing,
                    defOccGen, defOccGrid, shooterOcc, coverScratch, nullptr, false, &f1PullbackEscCache);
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
            for (std::size_t idx = 0; idx < neededEnd; ++idx)
            {
                const auto & pa = pendingFloorArcs[idx];
                const auto & s = shooters[pa.si];
                const auto & d = defenders[pa.di];
                ArcTradeOutcome trade = pa.trade;
                if (d.move >= s.move && !pa.timing.stationary && s.maxR <= 1)
                {
                    const MilliFunds pbPen = computePullbackCoverPenalty(
                        self, shooters, pa.si, defenders, pa.di, f1PullbackEscCache,
                        defOccGen, defOccGrid, shooterOcc, {}, pa.timing.stationary,
                        trade.sAfterSame, trade.ft, trade.net, coverScratch, nullptr);
                    if (pbPen > 0)
                    {
                        trade.net -= pbPen;
                        if (trade.net <= 0 || trade.ft >= horizon)
                            continue;
                    }
                }
                const MilliFunds dLiveCap = unitLiveTotalCap(d, d.hp);
                const MilliFunds effNet = std::min(trade.net, dLiveCap);
                const MilliFunds profit = (effNet * (horizon - trade.ft)) / horizon;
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
                    self, shooters, defenders, s, defenders[di], arc.adjMask, defOccGen, defOccGrid, claimedSquares);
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
            result.shooterShotHit[si] = st.hit;
            result.shooterPaidCoverUndisc[si] = arc.wingmanPenalty;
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
                const MilliFunds dLiveCap = unitLiveTotalCap(defenders[di], defenders[di].hp);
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

        static F1SideSolveResult solveSideF1Core(
            const UnifiedTeamEvaluator & self,
            int horizon,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::span<const F1ArcCandidate> f1Arcs,
            std::span<const MilliFunds> laterFloorByShooter,
            std::uint32_t defOccGen,
            const std::vector<std::uint32_t> & defOccGrid)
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
            result.shooterShotHit.assign(sCount, 0.0);
            result.shooterPaidCoverUndisc.assign(sCount, 0);
            result.hitsOnDefender.resize(dCount);
            for (std::size_t si = 0; si < sCount; ++si)
                result.shooterPostHp[si] = shooters[si].hp;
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

        static void resolveF1WaveCoverMinCut(
            int horizon,
            std::span<const FwdUnitEntry> shooters,
            std::span<const FwdUnitEntry> defenders,
            std::span<const F1ArcCandidate> uncovArcs,
            const UnifiedTeamEvaluator::CoverEvalScratch & coverScratch,
            UnifiedTeamEvaluator::FastCache::ForwardCombatScratch & fwdScratch,
            F1SideSolveResult & res)
        {
            const std::size_t sCount = shooters.size();
            const std::size_t dCount = defenders.size();
            constexpr std::size_t NO_ARC_IDX = std::numeric_limits<std::size_t>::max();
            std::vector<std::size_t> chosenArcIdx(sCount, NO_ARC_IDX);
            for (std::size_t ai = 0; ai < uncovArcs.size(); ++ai)
            {
                const auto & a = uncovArcs[ai];
                if (res.shooterUsed[a.shooterIdx] != 0 && res.leftProfit[a.shooterIdx] > 0 &&
                    res.primaryTarget[a.shooterIdx] == static_cast<int>(a.targetIdx))
                {
                    chosenArcIdx[a.shooterIdx] = ai;
                }
            }
            std::vector<std::vector<std::size_t>> defToShooters(dCount);
            for (std::size_t si = 0; si < sCount; ++si)
            {
                const std::size_t ai = chosenArcIdx[si];
                if (ai == NO_ARC_IDX)
                    continue;
                const auto & a = uncovArcs[ai];
                for (std::size_t k = 0; k < a.contribCount; ++k)
                {
                    const std::size_t ci = coverScratch.allContributors[a.contribStart + k].coverIdx;
                    if (ci < dCount)
                        defToShooters[ci].push_back(si);
                }
            }
            std::vector<std::uint8_t> visited(sCount, 0);
            std::vector<std::uint8_t> activeMask(sCount, 0);
            std::vector<MilliFunds> finalNet(sCount, 0);
            for (std::size_t si = 0; si < sCount; ++si)
            {
                if (chosenArcIdx[si] != NO_ARC_IDX && uncovArcs[chosenArcIdx[si]].contribCount == 0)
                {
                    activeMask[si] = 1;
                    finalNet[si] = res.leftProfit[si];
                }
            }
            const int remH = std::max(1, horizon - 1);
            auto & compShooters = fwdScratch.coverCompShooters;
            auto & slotThreats = fwdScratch.coverSlotThreats;
            auto & scaledCap = fwdScratch.coverCompScaledCap;
            auto & dinic = fwdScratch.coverDinic;
            for (std::size_t seedSi = 0; seedSi < sCount; ++seedSi)
            {
                if (visited[seedSi] != 0 || chosenArcIdx[seedSi] == NO_ARC_IDX ||
                    uncovArcs[chosenArcIdx[seedSi]].contribCount == 0)
                    continue;
                compShooters.clear();
                visited[seedSi] = 1;
                compShooters.push_back(seedSi);
                for (std::size_t qh = 0; qh < compShooters.size(); ++qh)
                {
                    const auto & a = uncovArcs[chosenArcIdx[compShooters[qh]]];
                    for (std::size_t k = 0; k < a.contribCount; ++k)
                    {
                        const std::size_t ci = coverScratch.allContributors[a.contribStart + k].coverIdx;
                        if (ci >= dCount)
                            continue;
                        for (const std::size_t nbr : defToShooters[ci])
                        {
                            if (visited[nbr] == 0)
                            {
                                visited[nbr] = 1;
                                compShooters.push_back(nbr);
                            }
                        }
                    }
                }
                std::sort(compShooters.begin(), compShooters.end());
                const std::size_t m = compShooters.size();
                scaledCap.assign(m, 0);
                slotThreats.clear();
                MilliFunds sumP = 0;
                for (std::size_t li = 0; li < m; ++li)
                {
                    const std::size_t si = compShooters[li];
                    const MilliFunds pVal = res.leftProfit[si];
                    checkedAdd(sumP, pVal);
                    const MilliFunds rawCap = unitLiveTotalCap(shooters[si], res.shooterPostHp[si]);
                    const MilliFunds sCap = (rawCap * static_cast<MilliFunds>(remH)) / horizon;
                    scaledCap[li] = sCap;
                    if (sCap <= 0)
                        continue;
                    const auto & a = uncovArcs[chosenArcIdx[si]];
                    for (std::size_t k = 0; k < a.contribCount; ++k)
                    {
                        const auto & cc = coverScratch.allContributors[a.contribStart + k];
                        const MilliFunds w = std::min(sCap, (cc.net * static_cast<MilliFunds>(remH)) / horizon);
                        if (w > 0)
                            slotThreats.push_back({cc.coverIdx, 1, w, shooters[si].ki, li});
                    }
                }
                if (sumP <= 0)
                    continue;
                std::stable_sort(slotThreats.begin(), slotThreats.end(), [](const CoverSlotThreat & a, const CoverSlotThreat & b) {
                    return std::tuple{a.coverIdx, a.weight, a.shooterKi, a.localIdx} <
                        std::tuple{b.coverIdx, b.weight, b.shooterKi, b.localIdx};
                });
                int chainNodes = 0;
                for (std::size_t i = 0; i < slotThreats.size(); ++i)
                {
                    if (i == 0 || slotThreats[i].coverIdx != slotThreats[i - 1].coverIdx ||
                        slotThreats[i].weight != slotThreats[i - 1].weight)
                        ++chainNodes;
                }
                const int baseNodes = COVER_DINIC_BASE_NODES + static_cast<int>(m) * COVER_NODES_PER_SHOOTER;
                dinicReset(dinic, baseNodes + chainNodes);
                for (std::size_t li = 0; li < m; ++li)
                {
                    const std::size_t si = compShooters[li];
                    const int shotNode = COVER_DINIC_BASE_NODES + static_cast<int>(li) * COVER_NODES_PER_SHOOTER;
                    const int capNode = shotNode + 1;
                    dinicAddEdge(dinic, COVER_DINIC_SRC, shotNode, res.leftProfit[si]);
                    if (scaledCap[li] > 0)
                        dinicAddEdge(dinic, shotNode, capNode, scaledCap[li]);
                }
                int nextNode = baseNodes;
                std::size_t idx = 0;
                while (idx < slotThreats.size())
                {
                    const std::size_t ci = slotThreats[idx].coverIdx;
                    MilliFunds prevW = 0;
                    int prevNode = -1;
                    while (idx < slotThreats.size() && slotThreats[idx].coverIdx == ci)
                    {
                        const MilliFunds curW = slotThreats[idx].weight;
                        const int curNode = nextNode++;
                        dinicAddEdge(dinic, curNode, COVER_DINIC_SNK, curW - prevW);
                        if (prevNode >= 0)
                            dinicAddEdge(dinic, curNode, prevNode, COVER_MINCUT_INF);
                        while (idx < slotThreats.size() && slotThreats[idx].coverIdx == ci &&
                               slotThreats[idx].weight == curW)
                        {
                            const int capNode = COVER_DINIC_BASE_NODES +
                                static_cast<int>(slotThreats[idx].localIdx) * COVER_NODES_PER_SHOOTER + 1;
                            dinicAddEdge(dinic, capNode, curNode, COVER_MINCUT_INF);
                            ++idx;
                        }
                        prevW = curW;
                        prevNode = curNode;
                    }
                }
                const MilliFunds minCut = dinicMaxFlow(dinic, COVER_DINIC_SRC, COVER_DINIC_SNK);
                const MilliFunds compNet = sumP > minCut ? (sumP - minCut) : 0;
                if (compNet <= 0)
                    continue;
                MilliFunds sumActiveP = 0;
                for (std::size_t li = 0; li < m; ++li)
                {
                    const int shotNode = COVER_DINIC_BASE_NODES + static_cast<int>(li) * COVER_NODES_PER_SHOOTER;
                    if (dinic.reachable[static_cast<std::size_t>(shotNode)] != 0)
                    {
                        activeMask[compShooters[li]] = 1;
                        checkedAdd(sumActiveP, res.leftProfit[compShooters[li]]);
                    }
                }
                if (sumActiveP <= 0)
                    continue;
                MilliFunds allocated = 0;
                for (std::size_t li = 0; li < m; ++li)
                {
                    const std::size_t si = compShooters[li];
                    if (activeMask[si] == 0)
                        continue;
                    const MilliFunds share = static_cast<MilliFunds>(
                        (static_cast<__int128>(res.leftProfit[si]) * static_cast<__int128>(compNet)) /
                        static_cast<__int128>(sumActiveP));
                    finalNet[si] = share;
                    allocated += share;
                }
                MilliFunds rem = compNet - allocated;
                for (std::size_t li = 0; li < m && rem > 0; ++li)
                {
                    const std::size_t si = compShooters[li];
                    if (activeMask[si] == 0)
                        continue;
                    ++finalNet[si];
                    --rem;
                }
            }
            res.totalProfit = 0;
            res.rightProfit.assign(dCount, 0);
            for (auto & hits : res.hitsOnDefender)
                hits.clear();
            for (std::size_t si = 0; si < sCount; ++si)
            {
                if (activeMask[si] == 0 || finalNet[si] <= 0)
                {
                    res.leftProfit[si] = 0;
                    res.shooterUsed[si] = 0;
                    res.shooterNextPos[si] = INVALID_TILE;
                    res.shooterPostHp[si] = shooters[si].hp;
                    res.shooterDiedCounter[si] = 0;
                    res.primaryTarget[si] = NO_UNIT;
                    res.shooterShotHit[si] = 0.0;
                    res.shooterPaidCoverUndisc[si] = 0;
                    continue;
                }
                const MilliFunds paidDisc = std::max<MilliFunds>(0, res.leftProfit[si] - finalNet[si]);
                res.shooterPaidCoverUndisc[si] = static_cast<MilliFunds>(
                    (static_cast<__int128>(paidDisc) * static_cast<__int128>(horizon)) / static_cast<__int128>(remH));
                res.leftProfit[si] = finalNet[si];
                checkedAdd(res.totalProfit, finalNet[si]);
                const int di = res.primaryTarget[si];
                if (di >= 0 && static_cast<std::size_t>(di) < dCount)
                {
                    checkedAdd(res.rightProfit[static_cast<std::size_t>(di)], finalNet[si]);
                    if (res.shooterShotHit[si] > 0.0)
                        res.hitsOnDefender[static_cast<std::size_t>(di)].push_back(res.shooterShotHit[si]);
                }
            }
        }

        static void applyF1CoverHpDeduction(
            std::span<const FwdUnitEntry> shooters,
            F1SideSolveResult & res)
        {
            for (std::size_t si = 0; si < shooters.size(); ++si)
            {
                if (res.shooterUsed[si] == 0 || res.shooterPaidCoverUndisc[si] <= 0 || shooters[si].cost <= 0)
                    continue;
                // Deduct paid F1 cover retaliation so cover-shredded attackers never reincarnate at full HP in Pass-2.
                const double coverHpLoss =
                    (static_cast<double>(res.shooterPaidCoverUndisc[si]) * UNIFIED_HP_STEPS_DOUBLE) /
                    static_cast<double>(shooters[si].cost);
                res.shooterPostHp[si] = std::max(0.0, res.shooterPostHp[si] - coverHpLoss);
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
            const CoverBlockerOcc & shooterOcc,
            std::vector<std::int32_t> & bestTurnOut,
            UnifiedTeamEvaluator::FastCache::ForwardCombatScratch & fwdScratch,
            F1ReusableTimings * reusableTimingsOut = nullptr,
            std::span<const std::uint8_t> excludedShooters = {})
        {
            const std::size_t sCount = shooters.size();
            const std::size_t dCount = defenders.size();
            bestTurnOut.assign(dCount, horizon);
            if (sCount == 0 || dCount == 0 || horizon <= 1)
            {
                if (reusableTimingsOut != nullptr)
                    reusableTimingsOut->reset(0, 0);
                return solveSideF1Core(self, horizon, shooters, defenders, {}, {}, defOccGen, defOccGrid);
            }

            UnifiedTeamEvaluator::CoverEvalScratch localCoverScratch;
            auto & coverScratch = getCoverScratch(self, localCoverScratch);
            auto & f1Arcs = fwdScratch.f1ArcsScratch;
            auto & f1UncovArcs = fwdScratch.f1UncovArcsScratch;
            auto & laterFloorByShooter = fwdScratch.f1LaterFloorScratch;
            f1Arcs.clear();
            f1UncovArcs.clear();
            laterFloorByShooter.clear();
            bool hasSharedF1Cover = false;
            buildF1ArcsAndFloors(
                self, horizon, shooters, defenders, defOccGen, defOccGrid, defKiGrid, shooterOcc,
                coverScratch, fwdScratch, f1Arcs, f1UncovArcs, hasSharedF1Cover,
                laterFloorByShooter, bestTurnOut, reusableTimingsOut, excludedShooters);

            F1SideSolveResult solSolo = solveSideF1Core(
                self, horizon, shooters, defenders, f1Arcs, laterFloorByShooter, defOccGen, defOccGrid);
            if (hasSharedF1Cover && !f1UncovArcs.empty())
            {
                F1SideSolveResult solWave = solveSideF1Core(
                    self, horizon, shooters, defenders, f1UncovArcs, laterFloorByShooter, defOccGen, defOccGrid);
                if (solWave.totalProfit > solSolo.totalProfit)
                {
                    resolveF1WaveCoverMinCut(horizon, shooters, defenders, f1UncovArcs, coverScratch, fwdScratch, solWave);
                    if (solWave.totalProfit > solSolo.totalProfit)
                    {
                        for (std::size_t si = 0; si < sCount; ++si)
                        {
                            if (solWave.shooterUsed[si] != 0 && solWave.primaryTarget[si] >= 0 &&
                                static_cast<std::size_t>(solWave.primaryTarget[si]) < dCount)
                            {
                                bestTurnOut[static_cast<std::size_t>(solWave.primaryTarget[si])] = 1;
                            }
                        }
                        applyF1CoverHpDeduction(shooters, solWave);
                        return solWave;
                    }
                }
            }
            applyF1CoverHpDeduction(shooters, solSolo);
            return solSolo;
        }

        static void applyF1SideOutcomeToEntries(
            const UnifiedTeamEvaluator & self,
            const F1SideSolveResult & ownF1,
            const F1SideSolveResult & oppF1,
            std::vector<FwdUnitEntry> & sideEntries,
            std::uint32_t occGen,
            std::vector<std::uint32_t> & occGenGrid,
            std::vector<int> & occKiGrid,
            bool applyOppHits = true)
        {
            for (std::size_t i = 0; i < sideEntries.size(); ++i)
            {
                auto & u = sideEntries[i];
                double hp = ownF1.shooterPostHp[i];
                if (applyOppHits)
                {
                    for (const double hit : oppF1.hitsOnDefender[i])
                        hp = std::max(0.0, engineHpAfterReply(hp, hit));
                }
                u.hp = hp;
                const TilePoint oldPos = u.pos;
                if (ownF1.shooterUsed[i] != 0)
                {
                    if (ownF1.shooterNextPos[i] != INVALID_TILE)
                        u.pos = ownF1.shooterNextPos[i];
                    if (u.pos != oldPos)
                        u.movedInF1 = true;
                    if (u.minR <= 1)
                        u.usedInF1Ret = true;
                    u.readyTurn = std::max(u.readyTurn, 2);
                    u.f1ShotsUsed += 1;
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

        static void stampOccGrid(
            const UnifiedTeamEvaluator & self,
            std::span<const FwdUnitEntry> entries,
            std::uint32_t occGen,
            std::vector<std::uint32_t> & occGenGrid,
            std::vector<int> & occKiGrid)
        {
            for (const auto & u : entries)
            {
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

        static void buildCausalPostOurF1(
            const UnifiedTeamEvaluator & self,
            bool forEnemy,
            const std::vector<FwdUnitEntry> & ours,
            const std::vector<FwdUnitEntry> & opps,
            const F1SideSolveResult & ourF1,
            std::vector<FwdUnitEntry> & oursBuf,
            std::vector<FwdUnitEntry> & oppsBuf,
            std::uint32_t & occOurForOppF1Gen,
            std::uint32_t & occOppForOppF1Gen,
            std::vector<std::uint32_t> & occOurGenGrid,
            std::vector<int> & occOurKiGrid,
            std::vector<std::uint32_t> & occOppGenGrid,
            std::vector<int> & occOppKiGrid,
            bool forceRestamp)
        {
            oppsBuf = opps;
            bool oppDiedInOurF1 = false;
            for (std::size_t oi = 0; oi < oppsBuf.size(); ++oi)
            {
                double hp = oppsBuf[oi].hp;
                for (const double hit : ourF1.hitsOnDefender[oi])
                    hp = std::max(0.0, engineHpAfterReply(hp, hit));
                if (oppsBuf[oi].hp > 0.0 && hp <= 0.0)
                    oppDiedInOurF1 = true;
                oppsBuf[oi].hp = hp;
            }
            oursBuf = ours;
            bool ourDiedInOurF1 = false;
            for (std::size_t fi = 0; fi < oursBuf.size(); ++fi)
            {
                // Keep pre-F1 positions because ourF1 already priced E1 cover on fireSq; update HP only.
                if (oursBuf[fi].hp > 0.0 && ourF1.shooterPostHp[fi] <= 0.0)
                    ourDiedInOurF1 = true;
                oursBuf[fi].hp = ourF1.shooterPostHp[fi];
            }
            if (forceRestamp || ourDiedInOurF1)
            {
                occOurForOppF1Gen = forEnemy ? self.nextOccEnemyGen() : self.nextOccFriendlyGen();
                stampOccGrid(self, oursBuf, occOurForOppF1Gen, occOurGenGrid, occOurKiGrid);
            }
            if (forceRestamp || oppDiedInOurF1)
            {
                occOppForOppF1Gen = forEnemy ? self.nextOccFriendlyGen() : self.nextOccEnemyGen();
                stampOccGrid(self, oppsBuf, occOppForOppF1Gen, occOppGenGrid, occOppKiGrid);
            }
        }

        static MilliFunds evalPostF1Pass2(
            const UnifiedTeamEvaluator & self,
            bool forEnemy,
            bool causalF1,
            int horizon,
            const std::vector<FwdUnitEntry> & ours,
            const std::vector<FwdUnitEntry> & opps,
            const std::vector<FwdUnitEntry> & oppF1Shooters,
            const std::vector<FwdUnitEntry> & oppF1Defenders,
            std::span<const TilePoint> e0FledOrigPos,
            const F1SideSolveResult & ourF1,
            const F1SideSolveResult & oppF1,
            std::vector<std::uint32_t> & occOurGenGrid,
            std::vector<int> & occOurKiGrid,
            std::vector<std::uint32_t> & occOppGenGrid,
            std::vector<int> & occOppKiGrid,
            UnifiedTeamEvaluator::FastCache::ForwardCombatScratch & fwdScratch,
            const F1ReusableTimings * ourTimings,
            const F1ReusableTimings * oppTimings,
            MilliFunds & dOurs2Out,
            MilliFunds & dOpps2Out)
        {
            auto & oursPostF1 = fwdScratch.oursPostF1;
            auto & oppsPostF1 = fwdScratch.oppsPostF1;
            oursPostF1 = ours;
            oppsPostF1 = oppF1Shooters;
            // Scope E0 flee strictly to Turn-1 F1 -> E1 so advancing into F1 reach never teleports Pass-2 positions or cover.
            for (std::size_t oi = 0; oi < oppsPostF1.size() && oi < e0FledOrigPos.size(); ++oi)
            {
                const TilePoint origPos = e0FledOrigPos[oi];
                if (origPos == INVALID_TILE || oppF1.shooterUsed[oi] != 0)
                    continue;
                bool blockedByOppF1 = false;
                for (std::size_t oj = 0; oj < oppsPostF1.size(); ++oj)
                {
                    if (oj == oi || oppF1.shooterUsed[oj] == 0 || oppF1.shooterPostHp[oj] <= 0.0)
                        continue;
                    const TilePoint dest =
                        oppF1.shooterNextPos[oj] != INVALID_TILE ? oppF1.shooterNextPos[oj] : oppsPostF1[oj].pos;
                    if (dest == origPos)
                    {
                        blockedByOppF1 = true;
                        break;
                    }
                }
                if (!blockedByOppF1)
                    oppsPostF1[oi].pos = origPos;
            }
            const std::uint32_t occOurF1Gen = forEnemy ? self.nextOccEnemyGen() : self.nextOccFriendlyGen();
            const std::uint32_t occOppF1Gen = forEnemy ? self.nextOccFriendlyGen() : self.nextOccEnemyGen();
            applyF1SideOutcomeToEntries(
                self, ourF1, oppF1, oursPostF1, occOurF1Gen, occOurGenGrid, occOurKiGrid, true);
            // Under causalF1, oppF1 already ran on post-ourF1 HP so skip re-applying ourF1.hitsOnDefender.
            applyF1SideOutcomeToEntries(
                self, oppF1, ourF1, oppsPostF1, occOppF1Gen, occOppGenGrid, occOppKiGrid, !causalF1);

            bool oursOccUnchangedSinceOppF1 = oppTimings != nullptr && oursPostF1.size() == oppF1Defenders.size();
            for (std::size_t i = 0; oursOccUnchangedSinceOppF1 && i < oppF1Defenders.size(); ++i)
            {
                if (oursPostF1[i].pos != oppF1Defenders[i].pos ||
                    (oursPostF1[i].hp > 0.0) != (oppF1Defenders[i].hp > 0.0))
                {
                    oursOccUnchangedSinceOppF1 = false;
                }
            }
            bool oppsOccUnchanged = ourTimings != nullptr && oppsPostF1.size() == opps.size();
            for (std::size_t i = 0; oppsOccUnchanged && i < opps.size(); ++i)
            {
                if (oppsPostF1[i].pos != opps[i].pos || (oppsPostF1[i].hp > 0.0) != (opps[i].hp > 0.0))
                    oppsOccUnchanged = false;
            }

            const CoverBlockerOcc ourF1BlockerOcc{occOurF1Gen, &occOurGenGrid, &occOurKiGrid, INVALID_TILE};
            const CoverBlockerOcc oppF1BlockerOcc{occOppF1Gen, &occOppGenGrid, &occOppKiGrid, INVALID_TILE};
            // Always pass openingFlow/replyFlow so trials reuse BipartiteFlowScratch and exact memo->arcs hits.
            dOurs2Out = solvePass2Side(
                self, self.m_fast ? &self.m_fast->openingFlow : nullptr,
                horizon, oursPostF1, oppsPostF1, occOppF1Gen, occOppGenGrid, occOppKiGrid, ourF1BlockerOcc,
                {fwdScratch.ourRightProfit, fwdScratch.ourRightUsed, fwdScratch.ourLeftProfit,
                 fwdScratch.bestOurTurnOnOpp, fwdScratch.ourPrimaryTurn, fwdScratch.ourPrimaryTarget,
                 fwdScratch.t1HitOnOpp, fwdScratch.oppCausalTurn, fwdScratch.oppCausalPostHp},
                fwdScratch, forEnemy, ourTimings, ours, opps, oppsOccUnchanged);

            dOpps2Out = solvePass2Side(
                self, self.m_fast ? &self.m_fast->replyFlow : nullptr,
                horizon, oppsPostF1, oursPostF1, occOurF1Gen, occOurGenGrid, occOurKiGrid, oppF1BlockerOcc,
                {fwdScratch.oppRightProfit, fwdScratch.oppRightUsed, fwdScratch.oppLeftProfit,
                 fwdScratch.bestOppTurnOnOur, fwdScratch.oppPrimaryTurn, fwdScratch.oppPrimaryTarget,
                 fwdScratch.t1HitOnOur, fwdScratch.ourCausalTurn, fwdScratch.ourCausalPostHp},
                fwdScratch, !forEnemy, oppTimings, oppF1Shooters, oppF1Defenders, oursOccUnchangedSinceOppF1);

            return (ourF1.totalProfit + dOurs2Out) - (oppF1.totalProfit + dOpps2Out);
        }

        static void captureF1Pass2Snapshot(
            F1Pass2Snapshot & dst,
            const F1SideSolveResult * ourF1,
            const F1SideSolveResult & oppF1,
            MilliFunds dOurs2,
            MilliFunds dOpps2,
            MilliFunds netVal,
            const UnifiedTeamEvaluator::FastCache::ForwardCombatScratch & fwdScratch)
        {
            if (ourF1 != nullptr)
                dst.ourF1 = *ourF1;
            dst.oppF1 = oppF1;
            dst.dOurs2 = dOurs2;
            dst.dOpps2 = dOpps2;
            dst.netVal = netVal;
            dst.oursPostF1 = fwdScratch.oursPostF1;
            dst.oppsPostF1 = fwdScratch.oppsPostF1;
            dst.bestOurF1TurnOnOpp = fwdScratch.bestOurF1TurnOnOpp;
            dst.bestOppF1TurnOnOur = fwdScratch.bestOppF1TurnOnOur;
            dst.ourRightProfit = fwdScratch.ourRightProfit;
            dst.ourLeftProfit = fwdScratch.ourLeftProfit;
            dst.bestOurTurnOnOpp = fwdScratch.bestOurTurnOnOpp;
            dst.ourPrimaryTurn = fwdScratch.ourPrimaryTurn;
            dst.ourPrimaryTarget = fwdScratch.ourPrimaryTarget;
            dst.oppCausalTurn = fwdScratch.oppCausalTurn;
            dst.oppCausalPostHp = fwdScratch.oppCausalPostHp;
            dst.oppRightProfit = fwdScratch.oppRightProfit;
            dst.oppLeftProfit = fwdScratch.oppLeftProfit;
            dst.bestOppTurnOnOur = fwdScratch.bestOppTurnOnOur;
            dst.oppPrimaryTurn = fwdScratch.oppPrimaryTurn;
            dst.oppPrimaryTarget = fwdScratch.oppPrimaryTarget;
            dst.ourCausalTurn = fwdScratch.ourCausalTurn;
            dst.ourCausalPostHp = fwdScratch.ourCausalPostHp;
        }

        static void restoreF1Pass2Snapshot(
            const F1Pass2Snapshot & snap,
            F1SideSolveResult * ourF1,
            F1SideSolveResult & oppF1,
            MilliFunds & dOurs2,
            MilliFunds & dOpps2,
            MilliFunds & netVal,
            UnifiedTeamEvaluator::FastCache::ForwardCombatScratch & fwdScratch)
        {
            if (ourF1 != nullptr)
                *ourF1 = snap.ourF1;
            oppF1 = snap.oppF1;
            dOurs2 = snap.dOurs2;
            dOpps2 = snap.dOpps2;
            netVal = snap.netVal;
            fwdScratch.oursPostF1 = snap.oursPostF1;
            fwdScratch.oppsPostF1 = snap.oppsPostF1;
            fwdScratch.bestOurF1TurnOnOpp = snap.bestOurF1TurnOnOpp;
            fwdScratch.bestOppF1TurnOnOur = snap.bestOppF1TurnOnOur;
            fwdScratch.ourRightProfit = snap.ourRightProfit;
            fwdScratch.ourLeftProfit = snap.ourLeftProfit;
            fwdScratch.bestOurTurnOnOpp = snap.bestOurTurnOnOpp;
            fwdScratch.ourPrimaryTurn = snap.ourPrimaryTurn;
            fwdScratch.ourPrimaryTarget = snap.ourPrimaryTarget;
            fwdScratch.oppCausalTurn = snap.oppCausalTurn;
            fwdScratch.oppCausalPostHp = snap.oppCausalPostHp;
            fwdScratch.oppRightProfit = snap.oppRightProfit;
            fwdScratch.oppLeftProfit = snap.oppLeftProfit;
            fwdScratch.bestOppTurnOnOur = snap.bestOppTurnOnOur;
            fwdScratch.oppPrimaryTurn = snap.oppPrimaryTurn;
            fwdScratch.oppPrimaryTarget = snap.oppPrimaryTarget;
            fwdScratch.ourCausalTurn = snap.ourCausalTurn;
            fwdScratch.ourCausalPostHp = snap.ourCausalPostHp;
        }

        static bool hasPunishedF1Shooter(
            const F1SideSolveResult & sideF1,
            std::span<const MilliFunds> oppPass2RightProfit)
        {
            if (sideF1.totalProfit <= 0)
                return false;
            for (std::size_t si = 0; si < sideF1.shooterUsed.size(); ++si)
            {
                if (sideF1.shooterUsed[si] == 0)
                    continue;
                const MilliFunds pass2Loss = si < oppPass2RightProfit.size() ? oppPass2RightProfit[si] : 0;
                if (pass2Loss > sideF1.leftProfit[si])
                    return true;
            }
            return false;
        }

        static bool collectPunishedF1Shooters(
            const F1SideSolveResult & sideF1,
            std::span<const MilliFunds> oppPass2RightProfit,
            std::vector<std::uint8_t> & excludedMask)
        {
            bool added = false;
            if (sideF1.totalProfit <= 0)
                return false;
            for (std::size_t si = 0; si < sideF1.shooterUsed.size() && si < excludedMask.size(); ++si)
            {
                if (sideF1.shooterUsed[si] == 0 || excludedMask[si] != 0)
                    continue;
                const MilliFunds pass2Loss = si < oppPass2RightProfit.size() ? oppPass2RightProfit[si] : 0;
                if (pass2Loss > sideF1.leftProfit[si])
                {
                    excludedMask[si] = 1;
                    added = true;
                }
            }
            return added;
        }

        static bool runOppF1BaitExclusion(
            const UnifiedTeamEvaluator & self,
            bool forEnemy,
            bool causalF1,
            int horizon,
            const std::vector<FwdUnitEntry> & ours,
            const std::vector<FwdUnitEntry> & opps,
            const std::vector<FwdUnitEntry> & oppF1Shooters,
            const std::vector<FwdUnitEntry> & oppF1Defenders,
            std::span<const TilePoint> e0FledOrigPos,
            const F1SideSolveResult & ourF1,
            F1SideSolveResult & oppF1,
            MilliFunds & dOurs2,
            MilliFunds & dOpps2,
            MilliFunds & netVal,
            std::vector<std::uint32_t> & occOurGenGrid,
            std::vector<int> & occOurKiGrid,
            std::vector<std::uint32_t> & occOppGenGrid,
            std::vector<int> & occOppKiGrid,
            UnifiedTeamEvaluator::FastCache::ForwardCombatScratch & fwdScratch,
            const F1ReusableTimings * ourTimings,
            const F1ReusableTimings * oppTimings)
        {
            if (!hasPunishedF1Shooter(oppF1, fwdScratch.ourRightProfit))
                return false;
            auto & excludedMask = fwdScratch.baitOppExcludedMask;
            excludedMask.assign(oppF1Shooters.size(), 0);
            if (!collectPunishedF1Shooters(oppF1, fwdScratch.ourRightProfit, excludedMask))
                return false;
            auto & bestSnap = fwdScratch.baitOppSnap;
            captureF1Pass2Snapshot(bestSnap, nullptr, oppF1, dOurs2, dOpps2, netVal, fwdScratch);
            const MilliFunds initNet = netVal;
            for (;;)
            {
                const std::uint32_t occOurTrialGen = forEnemy ? self.nextOccEnemyGen() : self.nextOccFriendlyGen();
                const std::uint32_t occOppTrialGen = forEnemy ? self.nextOccFriendlyGen() : self.nextOccEnemyGen();
                stampOccGrid(self, oppF1Defenders, occOurTrialGen, occOurGenGrid, occOurKiGrid);
                stampOccGrid(self, oppF1Shooters, occOppTrialGen, occOppGenGrid, occOppKiGrid);
                const CoverBlockerOcc oppTrialBlocker{occOppTrialGen, &occOppGenGrid, &occOppKiGrid, INVALID_TILE};
                F1SideSolveResult oppTrial = solveSideF1(
                    self, horizon, oppF1Shooters, oppF1Defenders, occOurTrialGen, occOurGenGrid, occOurKiGrid,
                    oppTrialBlocker, fwdScratch.bestOppF1TurnOnOur, fwdScratch, nullptr, excludedMask);
                MilliFunds trialOurs2 = 0;
                MilliFunds trialOpps2 = 0;
                const MilliFunds trialNet = evalPostF1Pass2(
                    self, forEnemy, causalF1, horizon, ours, opps, oppF1Shooters, oppF1Defenders, e0FledOrigPos,
                    ourF1, oppTrial, occOurGenGrid, occOurKiGrid, occOppGenGrid, occOppKiGrid,
                    fwdScratch, ourTimings, oppTimings, trialOurs2, trialOpps2);
                if (trialNet < bestSnap.netVal)
                    captureF1Pass2Snapshot(bestSnap, nullptr, oppTrial, trialOurs2, trialOpps2, trialNet, fwdScratch);
                if (!collectPunishedF1Shooters(oppTrial, fwdScratch.ourRightProfit, excludedMask))
                    break;
            }
            restoreF1Pass2Snapshot(bestSnap, nullptr, oppF1, dOurs2, dOpps2, netVal, fwdScratch);
            return netVal < initNet;
        }

        static bool runOurF1BaitExclusion(
            const UnifiedTeamEvaluator & self,
            bool forEnemy,
            bool causalF1,
            int horizon,
            const std::vector<FwdUnitEntry> & ours,
            const std::vector<FwdUnitEntry> & opps,
            const std::vector<FwdUnitEntry> & origOppF1Shooters,
            const std::vector<FwdUnitEntry> & origOppF1Defenders,
            const F1SideSolveResult & origRawOppF1,
            std::span<const std::int32_t> origRawBestOppF1Turn,
            std::span<const TilePoint> e0FledOrigPos,
            F1SideSolveResult & ourF1,
            F1SideSolveResult & oppF1,
            MilliFunds & dOurs2,
            MilliFunds & dOpps2,
            MilliFunds & netVal,
            std::vector<std::uint32_t> & occOurGenGrid,
            std::vector<int> & occOurKiGrid,
            std::vector<std::uint32_t> & occOppGenGrid,
            std::vector<int> & occOppKiGrid,
            UnifiedTeamEvaluator::FastCache::ForwardCombatScratch & fwdScratch)
        {
            if (!hasPunishedF1Shooter(ourF1, fwdScratch.oppRightProfit))
                return false;
            auto & excludedMask = fwdScratch.baitOurExcludedMask;
            excludedMask.assign(ours.size(), 0);
            if (!collectPunishedF1Shooters(ourF1, fwdScratch.oppRightProfit, excludedMask))
                return false;
            auto & bestSnap = fwdScratch.baitOurSnap;
            captureF1Pass2Snapshot(bestSnap, &ourF1, oppF1, dOurs2, dOpps2, netVal, fwdScratch);
            const F1SideSolveResult fixedOppF1 = oppF1;
            const MilliFunds initNet = netVal;
            auto & oursTrialBuf = fwdScratch.baitOursTrialBuf;
            auto & oppsTrialBuf = fwdScratch.baitOppsTrialBuf;
            for (;;)
            {
                const std::uint32_t occOurTrialGen = forEnemy ? self.nextOccEnemyGen() : self.nextOccFriendlyGen();
                const std::uint32_t occOppTrialGen = forEnemy ? self.nextOccFriendlyGen() : self.nextOccEnemyGen();
                stampOccGrid(self, ours, occOurTrialGen, occOurGenGrid, occOurKiGrid);
                stampOccGrid(self, opps, occOppTrialGen, occOppGenGrid, occOppKiGrid);
                const CoverBlockerOcc ourTrialBlocker{occOurTrialGen, &occOurGenGrid, &occOurKiGrid, INVALID_TILE};
                F1SideSolveResult ourTrial = solveSideF1(
                    self, horizon, ours, opps, occOppTrialGen, occOppGenGrid, occOppKiGrid,
                    ourTrialBlocker, fwdScratch.bestOurF1TurnOnOpp, fwdScratch, nullptr, excludedMask);
                F1SideSolveResult oppTrial = fixedOppF1;
                const std::vector<FwdUnitEntry> * oppTrialShooters = &opps;
                const std::vector<FwdUnitEntry> * oppTrialDefenders = &ours;
                const F1ReusableTimings * oppTrialTimings = &fwdScratch.oppF1Timings;
                if (causalF1)
                {
                    std::uint32_t occOurForOppGen = occOurTrialGen;
                    std::uint32_t occOppForOppGen = occOppTrialGen;
                    buildCausalPostOurF1(
                        self, forEnemy, ours, opps, ourTrial, oursTrialBuf, oppsTrialBuf,
                        occOurForOppGen, occOppForOppGen, occOurGenGrid, occOurKiGrid, occOppGenGrid, occOppKiGrid, true);
                    oppTrialShooters = &oppsTrialBuf;
                    oppTrialDefenders = &oursTrialBuf;
                    // Reuse raw initial oppF1 directly when post-ourF1 causal inputs match unchanged HP/positions.
                    if (oursTrialBuf == origOppF1Defenders && oppsTrialBuf == origOppF1Shooters)
                    {
                        oppTrial = origRawOppF1;
                        fwdScratch.bestOppF1TurnOnOur.assign(origRawBestOppF1Turn.begin(), origRawBestOppF1Turn.end());
                        oppTrialTimings = &fwdScratch.oppF1Timings;
                    }
                    else
                    {
                        const CoverBlockerOcc oppTrialBlocker{occOppForOppGen, &occOppGenGrid, &occOppKiGrid, INVALID_TILE};
                        oppTrial = solveSideF1(
                            self, horizon, *oppTrialShooters, *oppTrialDefenders, occOurForOppGen, occOurGenGrid, occOurKiGrid,
                            oppTrialBlocker, fwdScratch.bestOppF1TurnOnOur, fwdScratch, &fwdScratch.baitTrialOppTimings);
                        oppTrialTimings = &fwdScratch.baitTrialOppTimings;
                    }
                }
                MilliFunds trialOurs2 = 0;
                MilliFunds trialOpps2 = 0;
                MilliFunds trialNet = evalPostF1Pass2(
                    self, forEnemy, causalF1, horizon, ours, opps, *oppTrialShooters, *oppTrialDefenders, e0FledOrigPos,
                    ourTrial, oppTrial, occOurGenGrid, occOurKiGrid, occOppGenGrid, occOppKiGrid,
                    fwdScratch, &fwdScratch.ourF1Timings, oppTrialTimings, trialOurs2, trialOpps2);
                if (causalF1)
                {
                    runOppF1BaitExclusion(
                        self, forEnemy, true, horizon, ours, opps, *oppTrialShooters, *oppTrialDefenders, e0FledOrigPos,
                        ourTrial, oppTrial, trialOurs2, trialOpps2, trialNet,
                        occOurGenGrid, occOurKiGrid, occOppGenGrid, occOppKiGrid, fwdScratch,
                        &fwdScratch.ourF1Timings, oppTrialTimings);
                }
                if (trialNet > bestSnap.netVal)
                    captureF1Pass2Snapshot(bestSnap, &ourTrial, oppTrial, trialOurs2, trialOpps2, trialNet, fwdScratch);
                if (!collectPunishedF1Shooters(ourTrial, fwdScratch.oppRightProfit, excludedMask))
                    break;
            }
            restoreF1Pass2Snapshot(bestSnap, &ourF1, oppF1, dOurs2, dOpps2, netVal, fwdScratch);
            return netVal > initNet;
        }
    };

    MilliFunds UnifiedTeamEvaluator::computeSideForwardCombat(
        const ReplyPassEvaluation & eval,
        const PostReplyBoardState & state,
        const F1RetaliationResult * f1Res,
        std::span<const int> vacateKills,
        bool applyStockCommitments,
        bool forEnemy,
        F1ForwardOutcome * f1Out,
        ForwardEconomyGate * gate) const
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

        // Symmetrically credit ammo refills from SupportAll/SupportSingle and same-side autoRation units.
        bool anyDepletedAmmo = false;
        for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
        {
            if (state.aliveAfterReply[ki] == 0)
                continue;
            const auto & p = m_local.units[ki];
            if ((p.maxAmmoByWeapon[0] > 0 && p.ammoByWeapon[0] >= 0 && p.ammoByWeapon[0] < p.maxAmmoByWeapon[0]) ||
                (p.maxAmmoByWeapon[1] > 0 && p.ammoByWeapon[1] >= 0 && p.ammoByWeapon[1] < p.maxAmmoByWeapon[1]))
            {
                anyDepletedAmmo = true;
                break;
            }
        }
        std::vector<std::uint8_t> ammoRefilledMask;
        bool anyAmmoRefilled = false;
        if (anyDepletedAmmo)
        {
            ammoRefilledMask.assign(m_unitCount, 0);
            auto refillAdjacent = [&](std::size_t supKi, TilePoint supPos, bool enemySide) {
                if (supPos == INVALID_TILE)
                    return;
                for (std::size_t rKi = 0; rKi < m_local.units.size(); ++rKi)
                {
                    if (rKi == supKi || state.aliveAfterReply[rKi] == 0)
                        continue;
                    const auto & rp = m_local.units[rKi];
                    if (rp.enemy != enemySide || (!rp.enemy && state.isLoadBundled[rKi] != 0))
                        continue;
                    const TilePoint rPos = state.posAfterReply[rKi];
                    if (rPos != INVALID_TILE && manhattanDistance(supPos, rPos) == 1)
                    {
                        ammoRefilledMask[rKi] = 1;
                        anyAmmoRefilled = true;
                    }
                }
            };
            for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
            {
                if (state.aliveAfterReply[ki] == 0)
                    continue;
                const auto & p = m_local.units[ki];
                if (!p.enemy && state.isLoadBundled[ki] != 0)
                    continue;
                if (p.autoRation)
                    refillAdjacent(ki, state.posAfterReply[ki], p.enemy);
            }
            for (const auto & actor : eval.actors)
            {
                const auto & member = m_problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
                const int ki = member.knowledgeUnitIndex;
                if (ki < 0 || static_cast<std::size_t>(ki) >= m_unitCount ||
                    state.aliveAfterReply[static_cast<std::size_t>(ki)] == 0 ||
                    state.isLoadBundled[static_cast<std::size_t>(ki)] != 0)
                    continue;
                const auto & cand = member.candidates[static_cast<std::size_t>(actor.candidateIndex)];
                for (const auto & comp : cand.source.bundle.components)
                {
                    if (comp.kind != ComponentKind::Service || !comp.service.refillsAmmo)
                        continue;
                    if (comp.service.serviceKind == ServiceActionKind::SupportAll)
                    {
                        refillAdjacent(static_cast<std::size_t>(ki), cand.destination, false);
                    }
                    else if (comp.service.serviceKind == ServiceActionKind::SupportSingle)
                    {
                        const int pKi = comp.service.partnerKnowledgeIndex;
                        if (pKi >= 0 && static_cast<std::size_t>(pKi) < m_unitCount &&
                            state.aliveAfterReply[static_cast<std::size_t>(pKi)] != 0 &&
                            state.isLoadBundled[static_cast<std::size_t>(pKi)] == 0 &&
                            !m_local.units[static_cast<std::size_t>(pKi)].enemy)
                        {
                            ammoRefilledMask[static_cast<std::size_t>(pKi)] = 1;
                            anyAmmoRefilled = true;
                        }
                        else if (pKi == NO_UNIT && comp.service.supportTargetTile != INVALID_TILE)
                        {
                            for (std::size_t rKi = 0; rKi < m_local.units.size(); ++rKi)
                            {
                                if (rKi == static_cast<std::size_t>(ki) || state.aliveAfterReply[rKi] == 0 ||
                                    state.isLoadBundled[rKi] != 0 || m_local.units[rKi].enemy)
                                    continue;
                                if (state.posAfterReply[rKi] == comp.service.supportTargetTile)
                                {
                                    ammoRefilledMask[rKi] = 1;
                                    anyAmmoRefilled = true;
                                }
                            }
                        }
                    }
                }
            }
        }
        struct ScopedAmmoRefillGuard
        {
            FastCache * fast{nullptr};
            bool prevHas{false};
            std::vector<std::uint8_t> prevMask;
            ScopedAmmoRefillGuard(FastCache * fc, bool active, const std::vector<std::uint8_t> & mask)
                : fast(fc)
            {
                if (fast != nullptr && active)
                {
                    prevHas = fast->hasRefilledAmmo;
                    prevMask.swap(fast->ammoRefilledMask);
                    fast->hasRefilledAmmo = true;
                    fast->ammoRefilledMask = mask;
                }
                else
                {
                    fast = nullptr;
                }
            }
            ~ScopedAmmoRefillGuard()
            {
                if (fast != nullptr)
                {
                    fast->hasRefilledAmmo = prevHas;
                    fast->ammoRefilledMask.swap(prevMask);
                }
            }
        };
        const ScopedAmmoRefillGuard ammoRefillGuard(m_fast.get(), anyAmmoRefilled, ammoRefilledMask);

        std::vector<FwdUnitEntry> ours;
        std::vector<FwdUnitEntry> opps;
        ours.reserve(m_unitCount);
        opps.reserve(m_unitCount);

        for (std::size_t ki = 0; ki < m_local.units.size(); ++ki)
        {
            const auto & p = m_local.units[ki];
            ForwardCombatHelper::appendUnitEntry(
                *this, eval, state, f1Res, f1UsedMask, f1MovedPos, enemyDetMask,
                anyAmmoRefilled ? std::span<const std::uint8_t>(ammoRefilledMask) : std::span<const std::uint8_t>{},
                applyStockCommitments, ki, p.enemy == forEnemy, ours, opps);
        }

        const ForwardCombatMemoState * masterFwd =
            (m_isWorkerClone && m_masterOwner != nullptr && m_masterOwner->m_fast)
                ? m_masterOwner->m_fast->forwardMemo.get()
                : nullptr;
        ForwardCombatMemoState * localFwd = m_fast ? m_fast->forwardMemo.get() : nullptr;
        ForwardCombatMemoState::WholeKey wholeKey;
        TileSweepForwardCapture * sweepCapture = !forEnemy ? s_tileSweepCapture.load(std::memory_order_acquire) : nullptr;
        const bool canMemoWhole = (masterFwd != nullptr || localFwd != nullptr) && sweepCapture == nullptr;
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

        FastCache::ForwardCombatScratch localFwdScratch;
        auto & fwdScratch = ForwardCombatHelper::getFwdScratch(*this, localFwdScratch);
        std::vector<TilePoint> e0FledOrigPos;
        if (!eval.actors.empty())
        {
            ForwardCombatHelper::applyEnemyE0Flee(
                *this, horizon, ours, opps, occOurGen, occOurGenGrid, occOurKiGrid,
                occOppGen, occOppGenGrid, occOppKiGrid, fwdScratch, &e0FledOrigPos);
        }

        // Integral F1 (ft == 1): causal F1 -> E1 after live F0/E0; simultaneous on empty-eval symmetry probes.
        const bool causalF1 = !eval.actors.empty();
        auto & bestOurF1TurnOnOpp = fwdScratch.bestOurF1TurnOnOpp;
        auto & bestOppF1TurnOnOur = fwdScratch.bestOppF1TurnOnOur;
        const ForwardCombatHelper::CoverBlockerOcc ourBlockerOcc{occOurGen, &occOurGenGrid, &occOurKiGrid, INVALID_TILE};
        auto ourF1 = ForwardCombatHelper::solveSideF1(
            *this, horizon, ours, opps, occOppGen, occOppGenGrid, occOppKiGrid, ourBlockerOcc,
            bestOurF1TurnOnOpp, fwdScratch, &fwdScratch.ourF1Timings);

        std::vector<FwdUnitEntry> oppsForOppF1Buf;
        std::vector<FwdUnitEntry> oursForOppF1Buf;
        const std::vector<FwdUnitEntry> * oppF1Shooters = &opps;
        const std::vector<FwdUnitEntry> * oppF1Defenders = &ours;
        std::uint32_t occOurForOppF1Gen = occOurGen;
        std::uint32_t occOppForOppF1Gen = occOppGen;
        if (causalF1)
        {
            ForwardCombatHelper::buildCausalPostOurF1(
                *this, forEnemy, ours, opps, ourF1, oursForOppF1Buf, oppsForOppF1Buf,
                occOurForOppF1Gen, occOppForOppF1Gen, occOurGenGrid, occOurKiGrid, occOppGenGrid, occOppKiGrid, false);
            oppF1Shooters = &oppsForOppF1Buf;
            oppF1Defenders = &oursForOppF1Buf;
        }
        const ForwardCombatHelper::CoverBlockerOcc oppBlockerOcc{
            occOppForOppF1Gen, &occOppGenGrid, &occOppKiGrid, INVALID_TILE};
        auto oppF1 = ForwardCombatHelper::solveSideF1(
            *this, horizon, *oppF1Shooters, *oppF1Defenders, occOurForOppF1Gen, occOurGenGrid, occOurKiGrid,
            oppBlockerOcc, bestOppF1TurnOnOur, fwdScratch, &fwdScratch.oppF1Timings);

        if (gate != nullptr && ourF1.totalProfit == 0 && oppF1.totalProfit == 0 &&
            std::ranges::none_of(ourF1.shooterUsed, [](auto used) { return used != 0; }) &&
            std::ranges::none_of(oppF1.shooterUsed, [](auto used) { return used != 0; }))
        {
            // With no F1 shooters, bait exclusion cannot revive bodies or move either line.
            constexpr int firstPass2Turn = 2;
            MilliFunds targetUpper = 0;
            if (horizon > firstPass2Turn)
            {
                for (const auto & target : *oppF1Shooters)
                {
                    if (target.hp <= 0.0 || (target.cost <= 0 && target.loadedCargoCost <= 0))
                        continue;
                    const bool damageable = std::ranges::any_of(ours, [&](const auto & shooter) {
                        return shooter.hasWeapons && shooter.hp > 0.0 && shooter.readyTurn < horizon &&
                            !(shooter.f1ShotsUsed > 0 && shooter.f1ShotsUsed >= shooter.maxAmmo) &&
                            maxWeaponBaseDamage(shooter.ki, target.ki, shooter.minR) > 0.0;
                    });
                    if (!damageable)
                        continue;
                    // Bound HP by dawn-repair ceiling so Pass-2 healing never exceeds the Gate 1b upper bound.
                    const int dRep = ForwardCombatHelper::repairStepsAt(*this, target.ki, target.pos);
                    const double maxHp = (dRep > 0 && target.hp < UNIFIED_HP_STEPS_DOUBLE)
                        ? std::min(UNIFIED_HP_STEPS_DOUBLE, target.hp + static_cast<double>(dRep) * static_cast<double>(horizon - 1))
                        : target.hp;
                    const MilliFunds cap = ForwardCombatHelper::unitLiveTotalCap(target, maxHp);
                    const MilliFunds value = static_cast<MilliFunds>(
                        (static_cast<__int128>(cap) * (horizon - firstPass2Turn)) / horizon);
                    if (!checkedAdd(targetUpper, value))
                    {
                        targetUpper = std::numeric_limits<MilliFunds>::max();
                        break;
                    }
                }
            }
            gate->upperBound = targetUpper;
            gate->remainingWork = m_work;
            if (gate->losingBelow && targetUpper < *gate->losingBelow)
            {
                gate->pruned = true;
                return targetUpper;
            }
        }

        // Pass-2 (ft >= 2) stays simultaneous without speculative multi-turn preemption cliffs; Turn-1 F1 already updates PostF1 HP.
        MilliFunds dOurs2 = 0;
        MilliFunds dOpps2 = 0;
        MilliFunds netVal = ForwardCombatHelper::evalPostF1Pass2(
            *this, forEnemy, causalF1, horizon, ours, opps, *oppF1Shooters, *oppF1Defenders, e0FledOrigPos,
            ourF1, oppF1, occOurGenGrid, occOurKiGrid, occOppGenGrid, occOppKiGrid,
            fwdScratch, &fwdScratch.ourF1Timings, &fwdScratch.oppF1Timings, dOurs2, dOpps2);

        // Per-shooter F1 bait exclusion: reject Turn-1 F1 strikes that walk into a net-worse Pass-2 punishment.
        if (causalF1)
        {
            const bool oppHasPun = ForwardCombatHelper::hasPunishedF1Shooter(oppF1, fwdScratch.ourRightProfit);
            const bool ourHasPun = ForwardCombatHelper::hasPunishedF1Shooter(ourF1, fwdScratch.oppRightProfit);
            if (oppHasPun || ourHasPun)
            {
                // Preserve pre-exclusion raw oppF1 so runOurF1BaitExclusion can skip unchanged causal oppF1 re-solves.
                const bool needRawOpp = ourHasPun || oppHasPun;
                if (needRawOpp)
                {
                    fwdScratch.baitOrigRawOppF1 = oppF1;
                    fwdScratch.baitOrigRawBestOppF1Turn = bestOppF1TurnOnOur;
                }
                if (oppHasPun)
                {
                    ForwardCombatHelper::runOppF1BaitExclusion(
                        *this, forEnemy, true, horizon, ours, opps, *oppF1Shooters, *oppF1Defenders, e0FledOrigPos,
                        ourF1, oppF1, dOurs2, dOpps2, netVal,
                        occOurGenGrid, occOurKiGrid, occOppGenGrid, occOppKiGrid, fwdScratch,
                        &fwdScratch.ourF1Timings, &fwdScratch.oppF1Timings);
                }
                ForwardCombatHelper::runOurF1BaitExclusion(
                    *this, forEnemy, true, horizon, ours, opps, *oppF1Shooters, *oppF1Defenders,
                    fwdScratch.baitOrigRawOppF1, fwdScratch.baitOrigRawBestOppF1Turn, e0FledOrigPos,
                    ourF1, oppF1, dOurs2, dOpps2, netVal,
                    occOurGenGrid, occOurKiGrid, occOppGenGrid, occOppKiGrid, fwdScratch);
            }
        }
        else
        {
            const bool oppHasPun = ForwardCombatHelper::hasPunishedF1Shooter(oppF1, fwdScratch.ourRightProfit);
            const bool ourHasPun = ForwardCombatHelper::hasPunishedF1Shooter(ourF1, fwdScratch.oppRightProfit);
            if (oppHasPun && !ourHasPun)
            {
                ForwardCombatHelper::runOppF1BaitExclusion(
                    *this, forEnemy, false, horizon, ours, opps, *oppF1Shooters, *oppF1Defenders, e0FledOrigPos,
                    ourF1, oppF1, dOurs2, dOpps2, netVal,
                    occOurGenGrid, occOurKiGrid, occOppGenGrid, occOppKiGrid, fwdScratch,
                    &fwdScratch.ourF1Timings, &fwdScratch.oppF1Timings);
            }
            else if (ourHasPun && !oppHasPun)
            {
                ForwardCombatHelper::runOurF1BaitExclusion(
                    *this, forEnemy, false, horizon, ours, opps, *oppF1Shooters, *oppF1Defenders,
                    oppF1, bestOppF1TurnOnOur, e0FledOrigPos,
                    ourF1, oppF1, dOurs2, dOpps2, netVal,
                    occOurGenGrid, occOurKiGrid, occOppGenGrid, occOppKiGrid, fwdScratch);
            }
            else if (oppHasPun && ourHasPun)
            {
                auto & initSnap = fwdScratch.baitSimInitSnap;
                ForwardCombatHelper::captureF1Pass2Snapshot(
                    initSnap, &ourF1, oppF1, dOurs2, dOpps2, netVal, fwdScratch);
                const bool oppChanged = ForwardCombatHelper::runOppF1BaitExclusion(
                    *this, forEnemy, false, horizon, ours, opps, *oppF1Shooters, *oppF1Defenders, e0FledOrigPos,
                    ourF1, oppF1, dOurs2, dOpps2, netVal,
                    occOurGenGrid, occOurKiGrid, occOppGenGrid, occOppKiGrid, fwdScratch,
                    &fwdScratch.ourF1Timings, &fwdScratch.oppF1Timings);
                auto & oppSnap = fwdScratch.baitSimOppSnap;
                if (oppChanged)
                {
                    ForwardCombatHelper::captureF1Pass2Snapshot(
                        oppSnap, &ourF1, oppF1, dOurs2, dOpps2, netVal, fwdScratch);
                }
                ForwardCombatHelper::restoreF1Pass2Snapshot(
                    initSnap, &ourF1, oppF1, dOurs2, dOpps2, netVal, fwdScratch);
                const bool ourChanged = ForwardCombatHelper::runOurF1BaitExclusion(
                    *this, forEnemy, false, horizon, ours, opps, *oppF1Shooters, *oppF1Defenders,
                    oppF1, bestOppF1TurnOnOur, e0FledOrigPos,
                    ourF1, oppF1, dOurs2, dOpps2, netVal,
                    occOurGenGrid, occOurKiGrid, occOppGenGrid, occOppKiGrid, fwdScratch);
                if (oppChanged && ourChanged)
                {
                    oppF1 = oppSnap.oppF1;
                    fwdScratch.bestOppF1TurnOnOur = oppSnap.bestOppF1TurnOnOur;
                    netVal = ForwardCombatHelper::evalPostF1Pass2(
                        *this, forEnemy, false, horizon, ours, opps, *oppF1Shooters, *oppF1Defenders, e0FledOrigPos,
                        ourF1, oppF1, occOurGenGrid, occOurKiGrid, occOppGenGrid, occOppKiGrid,
                        fwdScratch, &fwdScratch.ourF1Timings, &fwdScratch.oppF1Timings, dOurs2, dOpps2);
                }
                else if (oppChanged && !ourChanged)
                {
                    ForwardCombatHelper::restoreF1Pass2Snapshot(
                        oppSnap, &ourF1, oppF1, dOurs2, dOpps2, netVal, fwdScratch);
                }
            }
        }

        const auto & oursPostF1 = fwdScratch.oursPostF1;
        const auto & oppsPostF1 = fwdScratch.oppsPostF1;
        const auto & ourRightProfit = fwdScratch.ourRightProfit;
        const auto & ourLeftProfit = fwdScratch.ourLeftProfit;
        const auto & bestOurTurnOnOpp = fwdScratch.bestOurTurnOnOpp;
        const auto & ourPrimaryTurn = fwdScratch.ourPrimaryTurn;
        const auto & ourPrimaryTarget = fwdScratch.ourPrimaryTarget;
        const auto & oppCausalTurn = fwdScratch.oppCausalTurn;
        const auto & oppCausalPostHp = fwdScratch.oppCausalPostHp;
        const auto & oppRightProfit = fwdScratch.oppRightProfit;
        const auto & oppLeftProfit = fwdScratch.oppLeftProfit;
        const auto & bestOppTurnOnOur = fwdScratch.bestOppTurnOnOur;
        const auto & oppPrimaryTurn = fwdScratch.oppPrimaryTurn;
        const auto & oppPrimaryTarget = fwdScratch.oppPrimaryTarget;
        const auto & ourCausalTurn = fwdScratch.ourCausalTurn;
        const auto & ourCausalPostHp = fwdScratch.ourCausalPostHp;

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

        const std::vector<std::int32_t> & finalOppCausalTurn = oppCausalTurn;
        const std::vector<double> & finalOppCausalPostHp = oppCausalPostHp;
        const std::vector<std::int32_t> & finalOurCausalTurn = ourCausalTurn;
        const std::vector<double> & finalOurCausalPostHp = ourCausalPostHp;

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
        if (sweepCapture != nullptr)
        {
            sweepCapture->ourF1 = ourF1.totalProfit;
            sweepCapture->oppF1 = oppF1.totalProfit;
            sweepCapture->dOurs2 = dOurs2;
            sweepCapture->dOpps2 = dOpps2;
            sweepCapture->net = netVal;
            sweepCapture->ourArcs.clear();
            sweepCapture->oppArcs.clear();
            for (std::size_t fi = 0; fi < ours.size(); ++fi)
            {
                if (ourF1.leftProfit[fi] > 0)
                    sweepCapture->ourArcs.push_back({ours[fi].ki, NO_UNIT, 1, ourF1.leftProfit[fi]});
                if (ourLeftProfit[fi] > 0)
                {
                    const int tgtKi = (ourPrimaryTarget[fi] >= 0 &&
                                       static_cast<std::size_t>(ourPrimaryTarget[fi]) < opps.size())
                        ? opps[static_cast<std::size_t>(ourPrimaryTarget[fi])].ki
                        : NO_UNIT;
                    sweepCapture->ourArcs.push_back({ours[fi].ki, tgtKi, ourPrimaryTurn[fi], ourLeftProfit[fi]});
                }
            }
            for (std::size_t ei = 0; ei < opps.size(); ++ei)
            {
                if (oppF1.leftProfit[ei] > 0)
                    sweepCapture->oppArcs.push_back({opps[ei].ki, NO_UNIT, 1, oppF1.leftProfit[ei]});
                if (oppLeftProfit[ei] > 0)
                {
                    const int tgtKi = (oppPrimaryTarget[ei] >= 0 &&
                                       static_cast<std::size_t>(oppPrimaryTarget[ei]) < ours.size())
                        ? ours[static_cast<std::size_t>(oppPrimaryTarget[ei])].ki
                        : NO_UNIT;
                    sweepCapture->oppArcs.push_back({opps[ei].ki, tgtKi, oppPrimaryTurn[ei], oppLeftProfit[ei]});
                }
            }
        }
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
            ++m_primaryEpoch;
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
        // Isolate seed quotes so their work and cache visibility are independent of scheduling.
        auto quoteSeed = [&](int, int itemIdx) {
            const auto & req = uniqueReqs[static_cast<std::size_t>(itemIdx)];
            UnifiedProductionModel worker = m_productionModel->cloneForParallelWorker(true);
            std::int64_t localWork = startWork;
            bool exhausted = false;
            const MilliFunds val = req.key.forEnemy
                ? worker.enemyMarginalOpenSitesValue(req.openSites, req.key.spendable, &localWork, &exhausted)
                : worker.marginalOpenSitesValue(req.openSites, req.key.spendable, {}, &localWork, &exhausted);
            results[static_cast<std::size_t>(itemIdx)] = {
                val, std::max<std::int64_t>(0, startWork - localWork), exhausted};
        };
        if (uniqueReqs.size() == 1)
            quoteSeed(0, 0);
        else
            UnifiedThreadPool::instance().parallelFor(static_cast<int>(uniqueReqs.size()), effThreads, quoteSeed);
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
