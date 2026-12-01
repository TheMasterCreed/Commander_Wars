#include "ai/coordinator/unifiedproduction.h"
#include "ai/coordinator/bundlebuilder.h"
#include "ai/coordinator/unifiedthreadpool.h"
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>

namespace Coordinator
{
    namespace
    {
        constexpr std::size_t PROD_HASH_MIX = 0x9e3779b97f4a7c15ULL;
        constexpr std::size_t PROD_HASH_LEFT_SHIFT = 6;
        constexpr std::size_t PROD_TOMORROW_CACHE_INITIAL_BUCKETS = 1024;
        constexpr std::size_t PROD_PATH_CACHE_INITIAL_BUCKETS = 256;
        constexpr std::size_t PROD_SCORE_CACHE_INITIAL_BUCKETS = 2048;
        constexpr std::size_t PROD_TRANSPORT_CACHE_INITIAL_BUCKETS = 512;
        constexpr std::size_t PROD_CARRYOVER_CACHE_INITIAL_BUCKETS = 512;
        constexpr std::size_t PROD_PRICED_ASSIGNMENT_INITIAL_BUCKETS = 256;
        constexpr std::size_t PROD_SCREEN_CACHE_INITIAL_BUCKETS = 1024;
        constexpr std::size_t PROD_EXACT_PLAN_CACHE_BUCKETS = 32;
        constexpr std::size_t PROD_TILE_ENEMY_CACHE_BUCKETS = 256;
        constexpr std::size_t PROD_HARD_COUNTER_SQ_CACHE_BUCKETS = 256;
        constexpr std::size_t PROD_ARENA_INITIAL_RESERVE = 16384;
        constexpr std::size_t PROD_GREEDY_MEMO_BUCKETS = 64;
        constexpr std::size_t PROD_MAX_EXACT_SUBMASKS = std::size_t{1} << UNIFIED_PROD_EXACT_SITE_LIMIT;
        constexpr std::size_t PROD_WAVE_BUCKETS = 3;
        constexpr std::size_t PROD_BASE_T1_CACHE_BUCKETS = 256;
        constexpr std::size_t PROD_COMBAT_CACHE_INIT_SLOTS = 2048;
        constexpr std::size_t PROD_COMBAT_CACHE_MAX_SLOTS = 1048576;
        constexpr std::size_t PROD_COMBAT_ARENA_MAX_ELEMS = 16'777'216;
        constexpr std::size_t PROD_PARALLEL_PRECOMPUTE_MIN_PAIRS = 8;
        constexpr std::size_t PROD_PARALLEL_EXACT_MIN_SITES = 3;
        constexpr int PROD_PARALLEL_EXACT_MIN_BRANCHES = 3;
        constexpr std::size_t PROD_PARALLEL_BIG_MIN_JOBS = 4;
        constexpr std::size_t PROD_COMBAT_CLAIMED_ARENA_MAX_ELEMS = 4'194'304;
        constexpr std::size_t PROD_HASH_TAG_SHIFT = 32;
        constexpr std::int32_t LAND_FERRY_GUARD_TURNS = 2;
        constexpr std::int32_t LOADED_TRANSPORT_DISCHARGE_TURNS = 2;
        constexpr std::int32_t COVER_HARD_COUNTER_RADIUS_TURNS = 1;
        constexpr std::size_t MAX_BIG_ALT_TMPLS_PER_SITE = 8;
        constexpr std::size_t MAX_TWO_SITE_REINVEST_TRIALS = 128;
        constexpr std::size_t BIG_REINVEST_BOUND_MIN_SITES = 6;
        constexpr std::size_t MAX_BIG_PACK_OPTIONS_PER_SITE = 2;

        template <typename MaskT>
        inline std::size_t bitMaskHash(const MaskT & m) noexcept
        {
            return DynamicBitMask::hashMask(m.lo, m.hi);
        }

        template <typename MaskA, typename MaskB>
        inline bool bitMaskEqual(const MaskA & a, const MaskB & b) noexcept
        {
            return DynamicBitMask::equalMasks(a.lo, a.hi, b.lo, b.hi);
        }

        inline void prodHashCombine(std::size_t & seed, std::size_t v) noexcept
        {
            seed ^= v + PROD_HASH_MIX + (seed << PROD_HASH_LEFT_SHIFT) + (seed >> 2);
        }

        template <typename T>
        inline bool spanEqual(std::span<const T> a, std::span<const T> b) noexcept
        {
            return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
        }

        struct ArenaSpan
        {
            std::uint32_t offset{0};
            std::uint32_t len{0};
        };

        template <typename T>
        inline ArenaSpan appendToArena(std::vector<T> & arena, std::span<const T> src)
        {
            const std::uint32_t off = static_cast<std::uint32_t>(arena.size());
            arena.insert(arena.end(), src.begin(), src.end());
            return ArenaSpan{off, static_cast<std::uint32_t>(src.size())};
        }

        template <typename T>
        inline std::span<const T> resolveArenaSpan(const std::vector<T> & arena, ArenaSpan s) noexcept
        {
            return std::span<const T>(arena.data() + s.offset, s.len);
        }

        // Stealth-capable templates approach hidden; only enemies with canAttackStealthedUnit deal approach/ambush risk.
        inline bool enemyCanStrikeTemplate(const ProductionUnitTemplate & tmpl,
                                           std::size_t ei,
                                           const ProductionEnemyUnit & enemy) noexcept
        {
            if (!tmpl.isStealthCapable)
                return true;
            if (ei < tmpl.enemyCanAttackStealthedMe.size())
                return tmpl.enemyCanAttackStealthedMe[ei] != 0;
            return enemy.canMoveAndFire;
        }

        struct CapperCacheKey
        {
            int siteIdx{0};
            int tmplIdx{0};
            std::int32_t spawnTurn{0};
            bool hasCombatPresence{false};
            bool hasDirectArmor{true};
            std::uint8_t waitingTransportMode{0};
            DynamicBitMask usedLiveCapperTrSlotMask;
            DynamicBitMask guardedIslandUncoveredMask;
            ArenaSpan claimsSpan;
        };
        struct CapperCacheKeyView
        {
            int siteIdx{0};
            int tmplIdx{0};
            std::int32_t spawnTurn{0};
            bool hasCombatPresence{false};
            bool hasDirectArmor{true};
            std::uint8_t waitingTransportMode{0};
            DynamicBitMaskView usedLiveCapperTrSlotMask;
            DynamicBitMaskView guardedIslandUncoveredMask;
            std::span<const std::int32_t> claims;
        };
        struct CapperCacheKeyHash
        {
            using is_transparent = void;
            const std::vector<std::int32_t> * claimsArena{nullptr};

            std::span<const std::int32_t> claimsOf(const CapperCacheKey & k) const noexcept
            {
                return resolveArenaSpan(*claimsArena, k.claimsSpan);
            }
            std::span<const std::int32_t> claimsOf(const CapperCacheKeyView & k) const noexcept
            {
                return k.claims;
            }
            template <typename KeyT>
            std::size_t operator()(const KeyT & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.siteIdx) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.tmplIdx));
                prodHashCombine(h, static_cast<std::size_t>(k.spawnTurn));
                prodHashCombine(h, static_cast<std::size_t>(k.hasCombatPresence));
                prodHashCombine(h, static_cast<std::size_t>(k.hasDirectArmor));
                prodHashCombine(h, static_cast<std::size_t>(k.waitingTransportMode));
                prodHashCombine(h, bitMaskHash(k.usedLiveCapperTrSlotMask));
                prodHashCombine(h, bitMaskHash(k.guardedIslandUncoveredMask));
                for (const std::int32_t c : claimsOf(k))
                    prodHashCombine(h, static_cast<std::size_t>(c));
                return h;
            }
        };
        struct CapperCacheKeyEq
        {
            using is_transparent = void;
            const std::vector<std::int32_t> * claimsArena{nullptr};

            std::span<const std::int32_t> claimsOf(const CapperCacheKey & k) const noexcept
            {
                return resolveArenaSpan(*claimsArena, k.claimsSpan);
            }
            std::span<const std::int32_t> claimsOf(const CapperCacheKeyView & k) const noexcept
            {
                return k.claims;
            }
            template <typename A, typename B>
            bool operator()(const A & a, const B & b) const noexcept
            {
                return a.siteIdx == b.siteIdx && a.tmplIdx == b.tmplIdx && a.spawnTurn == b.spawnTurn &&
                    a.hasCombatPresence == b.hasCombatPresence && a.hasDirectArmor == b.hasDirectArmor &&
                    a.waitingTransportMode == b.waitingTransportMode &&
                    bitMaskEqual(a.usedLiveCapperTrSlotMask, b.usedLiveCapperTrSlotMask) &&
                    bitMaskEqual(a.guardedIslandUncoveredMask, b.guardedIslandUncoveredMask) &&
                    spanEqual<std::int32_t>(claimsOf(a), claimsOf(b));
            }
        };
        struct CapperCacheVal
        {
            MilliFunds gain{0};
            int usedLiveCapperTrSlot{-1};
            bool usedBoughtCapperTransport{false};
            std::vector<std::pair<std::size_t, std::int32_t>> claimDeltas;
        };

        struct ScreenCacheKey
        {
            int siteIdx{0};
            int tmplIdx{0};
            std::int32_t spawnTurn{0};
            MilliFunds perCombatUnitCap{0};
            std::int32_t neededScreens{0};
            std::int32_t friendlyScreenBodies{0};
            ArenaSpan covSpan;
        };
        struct ScreenCacheKeyView
        {
            int siteIdx{0};
            int tmplIdx{0};
            std::int32_t spawnTurn{0};
            MilliFunds perCombatUnitCap{0};
            std::int32_t neededScreens{0};
            std::int32_t friendlyScreenBodies{0};
            std::span<const std::uint64_t> covBits;
        };
        struct ScreenCacheKeyHash
        {
            using is_transparent = void;
            const std::vector<std::uint64_t> * covArena{nullptr};

            std::span<const std::uint64_t> covOf(const ScreenCacheKey & k) const noexcept
            {
                return resolveArenaSpan(*covArena, k.covSpan);
            }
            std::span<const std::uint64_t> covOf(const ScreenCacheKeyView & k) const noexcept
            {
                return k.covBits;
            }
            template <typename KeyT>
            std::size_t operator()(const KeyT & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.siteIdx) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.tmplIdx));
                prodHashCombine(h, static_cast<std::size_t>(k.spawnTurn));
                prodHashCombine(h, static_cast<std::size_t>(k.perCombatUnitCap));
                prodHashCombine(h, static_cast<std::size_t>(k.neededScreens));
                prodHashCombine(h, static_cast<std::size_t>(k.friendlyScreenBodies));
                for (const std::uint64_t b : covOf(k))
                    prodHashCombine(h, static_cast<std::size_t>(b));
                return h;
            }
        };
        struct ScreenCacheKeyEq
        {
            using is_transparent = void;
            const std::vector<std::uint64_t> * covArena{nullptr};

            std::span<const std::uint64_t> covOf(const ScreenCacheKey & k) const noexcept
            {
                return resolveArenaSpan(*covArena, k.covSpan);
            }
            std::span<const std::uint64_t> covOf(const ScreenCacheKeyView & k) const noexcept
            {
                return k.covBits;
            }
            template <typename A, typename B>
            bool operator()(const A & a, const B & b) const noexcept
            {
                return a.siteIdx == b.siteIdx && a.tmplIdx == b.tmplIdx &&
                    a.spawnTurn == b.spawnTurn && a.perCombatUnitCap == b.perCombatUnitCap &&
                    a.neededScreens == b.neededScreens && a.friendlyScreenBodies == b.friendlyScreenBodies &&
                    spanEqual<std::uint64_t>(covOf(a), covOf(b));
            }
        };

        struct TransportCacheKey
        {
            int siteIdx{0};
            int tmplIdx{0};
            std::int32_t spawnTurn{0};
            std::int32_t availCappers{0};
            std::int32_t combatTransportSlots{0};
            std::vector<std::int32_t> claims;
            std::vector<std::uint64_t> guardCovBits;
            friend bool operator==(const TransportCacheKey &, const TransportCacheKey &) = default;
        };
        struct TransportCacheKeyView
        {
            int siteIdx{0};
            int tmplIdx{0};
            std::int32_t spawnTurn{0};
            std::int32_t availCappers{0};
            std::int32_t combatTransportSlots{0};
            std::span<const std::int32_t> claims;
            std::span<const std::uint64_t> guardCovBits;
        };
        struct TransportCacheKeyHash
        {
            using is_transparent = void;
            template <typename KeyT>
            std::size_t operator()(const KeyT & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.siteIdx) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.tmplIdx));
                prodHashCombine(h, static_cast<std::size_t>(k.spawnTurn));
                prodHashCombine(h, static_cast<std::size_t>(k.availCappers));
                prodHashCombine(h, static_cast<std::size_t>(k.combatTransportSlots));
                for (const std::int32_t c : k.claims)
                    prodHashCombine(h, static_cast<std::size_t>(c));
                for (const std::uint64_t b : k.guardCovBits)
                    prodHashCombine(h, static_cast<std::size_t>(b));
                return h;
            }
        };
        struct TransportCacheKeyEq
        {
            using is_transparent = void;
            template <typename A, typename B>
            bool operator()(const A & a, const B & b) const noexcept
            {
                return a.siteIdx == b.siteIdx && a.tmplIdx == b.tmplIdx &&
                    a.spawnTurn == b.spawnTurn && a.availCappers == b.availCappers &&
                    a.combatTransportSlots == b.combatTransportSlots &&
                    spanEqual<std::int32_t>(a.claims, b.claims) &&
                    spanEqual<std::uint64_t>(a.guardCovBits, b.guardCovBits);
            }
        };

        struct CombatCacheKey
        {
            int siteIdx{0};
            int tmplIdx{0};
            std::int32_t spawnTurn{0};
            bool indirectScreened{false};
            DynamicBitMask combatBoardMask;
            std::int32_t effSacrificialBodies{0};
            std::int32_t effDirectVehicles{0};
            std::int32_t effIndirectCap{0};
            std::int32_t effIndirectCount{0};
            std::int32_t effAntiAirRank{0};
            std::int32_t effAntiSubRank{0};
            std::int32_t effGroundAntiFlakRank{0};
            std::int32_t effStealthAntiSubRank{0};
            MilliFunds effFrontBoughtCap{0};
            ArenaSpan covSpan;
            ArenaSpan stopSpan;
        };
        struct CombatCacheKeyView
        {
            int siteIdx{0};
            int tmplIdx{0};
            std::int32_t spawnTurn{0};
            bool indirectScreened{false};
            DynamicBitMaskView combatBoardMask;
            std::int32_t effSacrificialBodies{0};
            std::int32_t effDirectVehicles{0};
            std::int32_t effIndirectCap{0};
            std::int32_t effIndirectCount{0};
            std::int32_t effAntiAirRank{0};
            std::int32_t effAntiSubRank{0};
            std::int32_t effGroundAntiFlakRank{0};
            std::int32_t effStealthAntiSubRank{0};
            MilliFunds effFrontBoughtCap{0};
            std::span<const std::uint64_t> coverageBits;
            std::span<const std::int32_t> threatStopTurns;
        };
        struct CombatCacheKeyHash
        {
            using is_transparent = void;
            const std::vector<std::uint64_t> * covArena{nullptr};
            const std::vector<std::int32_t> * stopArena{nullptr};

            std::span<const std::uint64_t> covOf(const CombatCacheKey & k) const noexcept
            {
                return resolveArenaSpan(*covArena, k.covSpan);
            }
            std::span<const std::uint64_t> covOf(const CombatCacheKeyView & k) const noexcept
            {
                return k.coverageBits;
            }
            std::span<const std::int32_t> stopOf(const CombatCacheKey & k) const noexcept
            {
                return resolveArenaSpan(*stopArena, k.stopSpan);
            }
            std::span<const std::int32_t> stopOf(const CombatCacheKeyView & k) const noexcept
            {
                return k.threatStopTurns;
            }
            template <typename KeyT>
            std::size_t operator()(const KeyT & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.siteIdx) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.tmplIdx));
                prodHashCombine(h, static_cast<std::size_t>(k.spawnTurn));
                prodHashCombine(h, static_cast<std::size_t>(k.indirectScreened));
                prodHashCombine(h, bitMaskHash(k.combatBoardMask));
                prodHashCombine(h, static_cast<std::size_t>(k.effSacrificialBodies));
                prodHashCombine(h, static_cast<std::size_t>(k.effDirectVehicles));
                prodHashCombine(h, static_cast<std::size_t>(k.effIndirectCap));
                prodHashCombine(h, static_cast<std::size_t>(k.effIndirectCount));
                prodHashCombine(h, static_cast<std::size_t>(k.effAntiAirRank));
                prodHashCombine(h, static_cast<std::size_t>(k.effAntiSubRank));
                prodHashCombine(h, static_cast<std::size_t>(k.effGroundAntiFlakRank));
                prodHashCombine(h, static_cast<std::size_t>(k.effStealthAntiSubRank));
                prodHashCombine(h, static_cast<std::size_t>(k.effFrontBoughtCap));
                for (const std::uint64_t b : covOf(k))
                    prodHashCombine(h, static_cast<std::size_t>(b));
                for (const std::int32_t t : stopOf(k))
                    prodHashCombine(h, static_cast<std::size_t>(t));
                return h;
            }
        };
        struct CombatCacheKeyEq
        {
            using is_transparent = void;
            const std::vector<std::uint64_t> * covArena{nullptr};
            const std::vector<std::int32_t> * stopArena{nullptr};

            std::span<const std::uint64_t> covOf(const CombatCacheKey & k) const noexcept
            {
                return resolveArenaSpan(*covArena, k.covSpan);
            }
            std::span<const std::uint64_t> covOf(const CombatCacheKeyView & k) const noexcept
            {
                return k.coverageBits;
            }
            std::span<const std::int32_t> stopOf(const CombatCacheKey & k) const noexcept
            {
                return resolveArenaSpan(*stopArena, k.stopSpan);
            }
            std::span<const std::int32_t> stopOf(const CombatCacheKeyView & k) const noexcept
            {
                return k.threatStopTurns;
            }
            template <typename A, typename B>
            bool operator()(const A & a, const B & b) const noexcept
            {
                return a.siteIdx == b.siteIdx && a.tmplIdx == b.tmplIdx && a.spawnTurn == b.spawnTurn &&
                    a.indirectScreened == b.indirectScreened &&
                    bitMaskEqual(a.combatBoardMask, b.combatBoardMask) &&
                    a.effSacrificialBodies == b.effSacrificialBodies &&
                    a.effDirectVehicles == b.effDirectVehicles &&
                    a.effIndirectCap == b.effIndirectCap &&
                    a.effIndirectCount == b.effIndirectCount &&
                    a.effAntiAirRank == b.effAntiAirRank &&
                    a.effAntiSubRank == b.effAntiSubRank &&
                    a.effGroundAntiFlakRank == b.effGroundAntiFlakRank &&
                    a.effStealthAntiSubRank == b.effStealthAntiSubRank &&
                    a.effFrontBoughtCap == b.effFrontBoughtCap &&
                    spanEqual<std::uint64_t>(covOf(a), covOf(b)) &&
                    spanEqual<std::int32_t>(stopOf(a), stopOf(b));
            }
        };

        struct ProdTileKey
        {
            int gridId{0};
            int x{0};
            int y{0};
            friend bool operator==(const ProdTileKey &, const ProdTileKey &) = default;
        };
        struct ProdTileKeyHash
        {
            std::size_t operator()(const ProdTileKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.gridId) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.x));
                prodHashCombine(h, static_cast<std::size_t>(k.y));
                return h;
            }
        };

        struct Target2MoveKey
        {
            int gridId{0};
            std::int32_t minR{1};
            std::int32_t maxR{1};
            std::int32_t mp{1};
            int x{0};
            int y{0};
            friend bool operator==(const Target2MoveKey &, const Target2MoveKey &) = default;
        };
        struct Target2MoveKeyHash
        {
            std::size_t operator()(const Target2MoveKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.gridId) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.minR));
                prodHashCombine(h, static_cast<std::size_t>(k.maxR));
                prodHashCombine(h, static_cast<std::size_t>(k.mp));
                prodHashCombine(h, static_cast<std::size_t>(k.x));
                prodHashCombine(h, static_cast<std::size_t>(k.y));
                return h;
            }
        };

        struct HardCounterSqKey
        {
            int tmplIdx{0};
            int x{0};
            int y{0};
            bool screened{false};
            friend bool operator==(const HardCounterSqKey &, const HardCounterSqKey &) = default;
        };
        struct HardCounterSqKeyHash
        {
            std::size_t operator()(const HardCounterSqKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.tmplIdx) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.x));
                prodHashCombine(h, static_cast<std::size_t>(k.y));
                prodHashCombine(h, static_cast<std::size_t>(k.screened));
                return h;
            }
        };

        struct ExactSubsetPlanKey
        {
            MilliFunds funds{0};
            std::uint8_t count{0};
            std::array<int, UNIFIED_PROD_EXACT_SITE_LIMIT> sites{};
            friend bool operator==(const ExactSubsetPlanKey &, const ExactSubsetPlanKey &) = default;
        };
        struct ExactSubsetPlanKeyHash
        {
            std::size_t operator()(const ExactSubsetPlanKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.funds) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.count));
                for (std::uint8_t i = 0; i < k.count; ++i)
                    prodHashCombine(h, static_cast<std::size_t>(k.sites[i]));
                return h;
            }
        };
        struct ExactSubsetPlanVal
        {
            bool hasExh{false};
            bool hasPareto{false};
            ProductionPlan exhPlan;
            ProductionPlan paretoPlan;
        };

        struct BaseT1Key
        {
            std::size_t stKey{0};
            std::int32_t spawnTurn{0};
            std::int32_t effDirectVehicles{0};
            friend bool operator==(const BaseT1Key &, const BaseT1Key &) = default;
        };
        struct BaseT1KeyHash
        {
            std::size_t operator()(const BaseT1Key & k) const noexcept
            {
                std::size_t h = k.stKey * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.spawnTurn));
                prodHashCombine(h, static_cast<std::size_t>(k.effDirectVehicles));
                return h;
            }
        };

        inline bool canDefenderCounter(
            std::int32_t fireDist, std::int32_t defMinR, std::int32_t defMaxR,
            bool defCanCounterRanged) noexcept
        {
            return (fireDist <= 1 && defMinR <= 1) ||
                   (defCanCounterRanged && fireDist >= defMinR && fireDist <= defMaxR);
        }

        inline double inlineEnemyFirstStrikeNetThreatAtHp(
            const ProductionUnitTemplate & unit, const ProductionEnemyUnit & enemy,
            double ourCurHp, double remHp, double enemyStrikeDmg, double ourCounterDmg,
            std::int32_t fireDist, bool useAw4 = false,
            double defensePerStarPct = UNIFIED_PROD_DEFENSE_PER_STAR_PCT,
            bool hpDefenseReduction = true) noexcept
        {
            if (enemyStrikeDmg <= 0.0 || remHp <= 0.0 || ourCurHp <= 0.0)
                return 0.0;
            const double ourDefFactor = UnifiedProductionModel::combatDefenseFactor(
                unit.defenseBonusPct, 0, ourCurHp, true, useAw4, defensePerStarPct, hpDefenseReduction);
            const double scaledStrike = enemyStrikeDmg * (remHp / UNIFIED_PROD_FULL_HP) * ourDefFactor;
            const double dealtHp = std::min(ourCurHp, scaledStrike / UNIFIED_PROD_HP_PERCENT_PER_STEP);
            const double ourAfterHp = std::max(0.0, ourCurHp - dealtHp);
            const double ourLoss = (static_cast<double>(unit.cost) * dealtHp) / UNIFIED_PROD_FULL_HP;
            double enemyCounterLoss = 0.0;
            if (canDefenderCounter(fireDist, unit.minRange, unit.maxRange, unit.canCounterOnRangeAttacks) &&
                ourAfterHp > 0.0 && ourCounterDmg > 0.0)
            {
                const double enemyDefFactor = UnifiedProductionModel::combatDefenseFactor(
                    enemy.defenseBonusPct, 0, remHp, true, useAw4, defensePerStarPct, hpDefenseReduction);
                const double scaledCounter = ourCounterDmg * (ourAfterHp / UNIFIED_PROD_FULL_HP) * enemyDefFactor;
                const double counterHp = std::min(remHp, scaledCounter / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                enemyCounterLoss = (static_cast<double>(enemy.replacementCost) * counterHp) / UNIFIED_PROD_FULL_HP;
            }
            return std::max(0.0, ourLoss - enemyCounterLoss);
        }

        inline double inlineEnemyFirstStrikeNetThreat(
            const ProductionUnitTemplate & unit, const ProductionEnemyUnit & enemy,
            double remHp, double enemyStrikeDmg, double ourCounterDmg, std::int32_t fireDist,
            bool useAw4 = false, double defensePerStarPct = UNIFIED_PROD_DEFENSE_PER_STAR_PCT,
            bool hpDefenseReduction = true) noexcept
        {
            return inlineEnemyFirstStrikeNetThreatAtHp(
                unit, enemy, UNIFIED_PROD_FULL_HP, remHp, enemyStrikeDmg, ourCounterDmg, fireDist,
                useAw4, defensePerStarPct, hpDefenseReduction);
        }

        inline double enemyRepairSteps(const ProductionEnemyUnit & enemy) noexcept
        {
            if (enemy.repairStepsOnTile >= 0.0)
                return enemy.repairStepsOnTile;
            return enemy.repairsOnTile ? static_cast<double>(UNIFIED_PROD_REPAIR_STEPS) : 0.0;
        }

        // Exact owner-specific capture income swing (C1): new owner gain + old enemy owner loss.
        inline MilliFunds propertyIncomeSwingPerTurn(const ProductionCapturableProperty & prop) noexcept
        {
            const MilliFunds gain = std::max<MilliFunds>(0, prop.income);
            if (prop.owner != OwnerSign::Enemy)
                return gain;
            const MilliFunds enemyLoss = prop.enemyLostIncome >= 0 ? prop.enemyLostIncome : gain;
            return gain + enemyLoss;
        }

        struct TurnSteppedKey
        {
            int gridId{0};
            std::int32_t x{0};
            std::int32_t y{0};
            std::int32_t mp{0};
            friend bool operator==(const TurnSteppedKey &, const TurnSteppedKey &) = default;
        };

        struct TurnSteppedKeyHash
        {
            std::size_t operator()(const TurnSteppedKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.gridId) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.x));
                prodHashCombine(h, static_cast<std::size_t>(k.y));
                prodHashCombine(h, static_cast<std::size_t>(k.mp));
                return h;
            }
        };

        constexpr std::size_t PROD_BIG_PLAN_CACHE_MAX_SITES = 16;

        struct BigOpenPlanKey
        {
            MilliFunds funds{0};
            std::uint8_t count{0};
            std::array<int, PROD_BIG_PLAN_CACHE_MAX_SITES> sites{};
            friend bool operator==(const BigOpenPlanKey &, const BigOpenPlanKey &) = default;
        };

        struct BigOpenPlanKeyHash
        {
            std::size_t operator()(const BigOpenPlanKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.funds) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.count));
                for (std::size_t i = 0; i < k.count; ++i)
                    prodHashCombine(h, static_cast<std::size_t>(k.sites[i]));
                return h;
            }
        };

        struct AssignmentVecHash
        {
            std::size_t operator()(const std::vector<int> & v) const noexcept
            {
                std::size_t h = v.size() * PROD_HASH_MIX;
                for (const int x : v)
                    prodHashCombine(h, static_cast<std::size_t>(x));
                return h;
            }
        };
    } // namespace

    struct UnifiedProductionModel::FastCache
    {
        struct TomorrowArenaKey
        {
            std::int32_t startWave{1};
            std::int32_t siteCount{0};
            int firstSite{-1};
            MilliFunds tomorrowFunds{0};
            MilliFunds directCapital{0};
            std::int32_t directVehicles{0};
            std::int32_t combatCount{0};
            std::int32_t screenBodies{0};
            std::int32_t screenVehicles{0};
            std::int32_t indirectCount{0};
            std::int32_t capperCount{0};
            MilliFunds antiAirCapital{0};
            NavalState naval;
            bool projectedClaims{true};
            std::int32_t combatTransportSlots{0};
            std::int32_t boughtCombatTransportSlots{0};
            DynamicBitMask boughtCombatTrSiteMask;
            DynamicBitMask rescuedFuelMask;
            DynamicBitMask usedLiveCapperTrSlotMask;
            ArenaSpan qcovSpan;
            ArenaSpan claimsSpan;
            ArenaSpan stopSpan;
        };

        struct TomorrowCacheKeyView
        {
            std::int32_t startWave{1};
            std::int32_t siteCount{0};
            int firstSite{-1};
            MilliFunds tomorrowFunds{0};
            MilliFunds directCapital{0};
            std::int32_t directVehicles{0};
            std::int32_t combatCount{0};
            std::int32_t screenBodies{0};
            std::int32_t screenVehicles{0};
            std::int32_t indirectCount{0};
            std::int32_t capperCount{0};
            MilliFunds antiAirCapital{0};
            NavalState naval;
            bool projectedClaims{true};
            std::int32_t combatTransportSlots{0};
            std::int32_t boughtCombatTransportSlots{0};
            DynamicBitMaskView boughtCombatTrSiteMask;
            DynamicBitMaskView rescuedFuelMask;
            DynamicBitMaskView usedLiveCapperTrSlotMask;
            std::span<const std::int32_t> quantizedCoverage;
            std::span<const std::int32_t> claims;
            std::span<const std::int32_t> threatStopTurns;
        };

        struct TomorrowCacheKeyHash
        {
            using is_transparent = void;
            const std::vector<std::int32_t> * qcovArena{nullptr};
            const std::vector<std::int32_t> * claimsArena{nullptr};
            const std::vector<std::int32_t> * stopArena{nullptr};

            std::span<const std::int32_t> qcovOf(const TomorrowArenaKey & k) const noexcept { return resolveArenaSpan(*qcovArena, k.qcovSpan); }
            std::span<const std::int32_t> qcovOf(const TomorrowCacheKeyView & k) const noexcept { return k.quantizedCoverage; }
            std::span<const std::int32_t> claimsOf(const TomorrowArenaKey & k) const noexcept { return resolveArenaSpan(*claimsArena, k.claimsSpan); }
            std::span<const std::int32_t> claimsOf(const TomorrowCacheKeyView & k) const noexcept { return k.claims; }
            std::span<const std::int32_t> stopOf(const TomorrowArenaKey & k) const noexcept { return resolveArenaSpan(*stopArena, k.stopSpan); }
            std::span<const std::int32_t> stopOf(const TomorrowCacheKeyView & k) const noexcept { return k.threatStopTurns; }

            template <typename KeyT>
            std::size_t operator()(const KeyT & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.startWave) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.siteCount));
                prodHashCombine(h, static_cast<std::size_t>(k.firstSite));
                prodHashCombine(h, static_cast<std::size_t>(k.tomorrowFunds));
                prodHashCombine(h, static_cast<std::size_t>(k.directCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.directVehicles));
                prodHashCombine(h, static_cast<std::size_t>(k.combatCount));
                prodHashCombine(h, static_cast<std::size_t>(k.screenBodies));
                prodHashCombine(h, static_cast<std::size_t>(k.screenVehicles));
                prodHashCombine(h, static_cast<std::size_t>(k.indirectCount));
                prodHashCombine(h, static_cast<std::size_t>(k.capperCount));
                prodHashCombine(h, static_cast<std::size_t>(k.antiAirCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.directCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.directCount));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.indirectCount));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.antiSubCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.stealthCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.projectedClaims));
                prodHashCombine(h, static_cast<std::size_t>(k.combatTransportSlots));
                prodHashCombine(h, static_cast<std::size_t>(k.boughtCombatTransportSlots));
                prodHashCombine(h, bitMaskHash(k.boughtCombatTrSiteMask));
                prodHashCombine(h, bitMaskHash(k.rescuedFuelMask));
                prodHashCombine(h, bitMaskHash(k.usedLiveCapperTrSlotMask));
                for (const std::int32_t v : qcovOf(k))
                    prodHashCombine(h, static_cast<std::size_t>(v));
                for (const std::int32_t c : claimsOf(k))
                    prodHashCombine(h, static_cast<std::size_t>(c));
                for (const std::int32_t t : stopOf(k))
                    prodHashCombine(h, static_cast<std::size_t>(t));
                return h;
            }
        };

        struct TomorrowCacheKeyEq
        {
            using is_transparent = void;
            const std::vector<std::int32_t> * qcovArena{nullptr};
            const std::vector<std::int32_t> * claimsArena{nullptr};
            const std::vector<std::int32_t> * stopArena{nullptr};

            std::span<const std::int32_t> qcovOf(const TomorrowArenaKey & k) const noexcept { return resolveArenaSpan(*qcovArena, k.qcovSpan); }
            std::span<const std::int32_t> qcovOf(const TomorrowCacheKeyView & k) const noexcept { return k.quantizedCoverage; }
            std::span<const std::int32_t> claimsOf(const TomorrowArenaKey & k) const noexcept { return resolveArenaSpan(*claimsArena, k.claimsSpan); }
            std::span<const std::int32_t> claimsOf(const TomorrowCacheKeyView & k) const noexcept { return k.claims; }
            std::span<const std::int32_t> stopOf(const TomorrowArenaKey & k) const noexcept { return resolveArenaSpan(*stopArena, k.stopSpan); }
            std::span<const std::int32_t> stopOf(const TomorrowCacheKeyView & k) const noexcept { return k.threatStopTurns; }

            template <typename A, typename B>
            bool operator()(const A & a, const B & b) const noexcept
            {
                return a.startWave == b.startWave && a.siteCount == b.siteCount &&
                    a.firstSite == b.firstSite && a.tomorrowFunds == b.tomorrowFunds &&
                    a.directCapital == b.directCapital && a.directVehicles == b.directVehicles &&
                    a.combatCount == b.combatCount && a.screenBodies == b.screenBodies &&
                    a.screenVehicles == b.screenVehicles && a.indirectCount == b.indirectCount &&
                    a.capperCount == b.capperCount && a.antiAirCapital == b.antiAirCapital &&
                    a.naval == b.naval && a.projectedClaims == b.projectedClaims &&
                    a.combatTransportSlots == b.combatTransportSlots &&
                    a.boughtCombatTransportSlots == b.boughtCombatTransportSlots &&
                    bitMaskEqual(a.boughtCombatTrSiteMask, b.boughtCombatTrSiteMask) &&
                    bitMaskEqual(a.rescuedFuelMask, b.rescuedFuelMask) &&
                    bitMaskEqual(a.usedLiveCapperTrSlotMask, b.usedLiveCapperTrSlotMask) &&
                    spanEqual<std::int32_t>(qcovOf(a), qcovOf(b)) &&
                    spanEqual<std::int32_t>(claimsOf(a), claimsOf(b)) &&
                    spanEqual<std::int32_t>(stopOf(a), stopOf(b));
            }
        };

        struct CarryoverLpKey
        {
            std::int32_t nextWave{2};
            std::int32_t siteCount{0};
            int firstSite{-1};
            MilliFunds directCapital{0};
            std::int32_t directVehicles{0};
            std::int32_t combatCount{0};
            std::int32_t screenBodies{0};
            std::int32_t screenVehicles{0};
            std::int32_t indirectCount{0};
            std::int32_t capperCount{0};
            MilliFunds antiAirCapital{0};
            NavalState naval;
            bool projectedClaims{true};
            std::int32_t combatTransportSlots{0};
            std::int32_t boughtCombatTransportSlots{0};
            DynamicBitMask boughtCombatTrSiteMask;
            DynamicBitMask rescuedFuelMask;
            DynamicBitMask usedLiveCapperTrSlotMask;
            ArenaSpan covSpan;
            ArenaSpan claimsSpan;
            ArenaSpan stopSpan;
        };

        struct CarryoverLpKeyView
        {
            std::int32_t nextWave{2};
            std::int32_t siteCount{0};
            int firstSite{-1};
            MilliFunds directCapital{0};
            std::int32_t directVehicles{0};
            std::int32_t combatCount{0};
            std::int32_t screenBodies{0};
            std::int32_t screenVehicles{0};
            std::int32_t indirectCount{0};
            std::int32_t capperCount{0};
            MilliFunds antiAirCapital{0};
            NavalState naval;
            bool projectedClaims{true};
            std::int32_t combatTransportSlots{0};
            std::int32_t boughtCombatTransportSlots{0};
            DynamicBitMaskView boughtCombatTrSiteMask;
            DynamicBitMaskView rescuedFuelMask;
            DynamicBitMaskView usedLiveCapperTrSlotMask;
            std::span<const std::uint64_t> coverageBits;
            std::span<const std::int32_t> claims;
            std::span<const std::int32_t> threatStopTurns;
        };

        struct CarryoverLpKeyHash
        {
            using is_transparent = void;
            const std::vector<std::uint64_t> * covArena{nullptr};
            const std::vector<std::int32_t> * claimsArena{nullptr};
            const std::vector<std::int32_t> * stopArena{nullptr};

            std::span<const std::uint64_t> covOf(const CarryoverLpKey & k) const noexcept { return resolveArenaSpan(*covArena, k.covSpan); }
            std::span<const std::uint64_t> covOf(const CarryoverLpKeyView & k) const noexcept { return k.coverageBits; }
            std::span<const std::int32_t> claimsOf(const CarryoverLpKey & k) const noexcept { return resolveArenaSpan(*claimsArena, k.claimsSpan); }
            std::span<const std::int32_t> claimsOf(const CarryoverLpKeyView & k) const noexcept { return k.claims; }
            std::span<const std::int32_t> stopOf(const CarryoverLpKey & k) const noexcept { return resolveArenaSpan(*stopArena, k.stopSpan); }
            std::span<const std::int32_t> stopOf(const CarryoverLpKeyView & k) const noexcept { return k.threatStopTurns; }

            template <typename KeyT>
            std::size_t operator()(const KeyT & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.nextWave) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.siteCount));
                prodHashCombine(h, static_cast<std::size_t>(k.firstSite));
                prodHashCombine(h, static_cast<std::size_t>(k.directCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.directVehicles));
                prodHashCombine(h, static_cast<std::size_t>(k.combatCount));
                prodHashCombine(h, static_cast<std::size_t>(k.screenBodies));
                prodHashCombine(h, static_cast<std::size_t>(k.screenVehicles));
                prodHashCombine(h, static_cast<std::size_t>(k.indirectCount));
                prodHashCombine(h, static_cast<std::size_t>(k.capperCount));
                prodHashCombine(h, static_cast<std::size_t>(k.antiAirCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.directCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.directCount));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.indirectCount));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.antiSubCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.stealthCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.projectedClaims));
                prodHashCombine(h, static_cast<std::size_t>(k.combatTransportSlots));
                prodHashCombine(h, static_cast<std::size_t>(k.boughtCombatTransportSlots));
                prodHashCombine(h, bitMaskHash(k.boughtCombatTrSiteMask));
                prodHashCombine(h, bitMaskHash(k.rescuedFuelMask));
                prodHashCombine(h, bitMaskHash(k.usedLiveCapperTrSlotMask));
                for (const std::uint64_t b : covOf(k))
                    prodHashCombine(h, static_cast<std::size_t>(b));
                for (const std::int32_t c : claimsOf(k))
                    prodHashCombine(h, static_cast<std::size_t>(c));
                for (const std::int32_t t : stopOf(k))
                    prodHashCombine(h, static_cast<std::size_t>(t));
                return h;
            }
        };

        struct CarryoverLpKeyEq
        {
            using is_transparent = void;
            const std::vector<std::uint64_t> * covArena{nullptr};
            const std::vector<std::int32_t> * claimsArena{nullptr};
            const std::vector<std::int32_t> * stopArena{nullptr};

            std::span<const std::uint64_t> covOf(const CarryoverLpKey & k) const noexcept { return resolveArenaSpan(*covArena, k.covSpan); }
            std::span<const std::uint64_t> covOf(const CarryoverLpKeyView & k) const noexcept { return k.coverageBits; }
            std::span<const std::int32_t> claimsOf(const CarryoverLpKey & k) const noexcept { return resolveArenaSpan(*claimsArena, k.claimsSpan); }
            std::span<const std::int32_t> claimsOf(const CarryoverLpKeyView & k) const noexcept { return k.claims; }
            std::span<const std::int32_t> stopOf(const CarryoverLpKey & k) const noexcept { return resolveArenaSpan(*stopArena, k.stopSpan); }
            std::span<const std::int32_t> stopOf(const CarryoverLpKeyView & k) const noexcept { return k.threatStopTurns; }

            template <typename A, typename B>
            bool operator()(const A & a, const B & b) const noexcept
            {
                return a.nextWave == b.nextWave && a.siteCount == b.siteCount &&
                    a.firstSite == b.firstSite &&
                    a.directCapital == b.directCapital && a.directVehicles == b.directVehicles &&
                    a.combatCount == b.combatCount && a.screenBodies == b.screenBodies &&
                    a.screenVehicles == b.screenVehicles && a.indirectCount == b.indirectCount &&
                    a.capperCount == b.capperCount && a.antiAirCapital == b.antiAirCapital &&
                    a.naval == b.naval && a.projectedClaims == b.projectedClaims &&
                    a.combatTransportSlots == b.combatTransportSlots &&
                    a.boughtCombatTransportSlots == b.boughtCombatTransportSlots &&
                    bitMaskEqual(a.boughtCombatTrSiteMask, b.boughtCombatTrSiteMask) &&
                    bitMaskEqual(a.rescuedFuelMask, b.rescuedFuelMask) &&
                    bitMaskEqual(a.usedLiveCapperTrSlotMask, b.usedLiveCapperTrSlotMask) &&
                    spanEqual<std::uint64_t>(covOf(a), covOf(b)) &&
                    spanEqual<std::int32_t>(claimsOf(a), claimsOf(b)) &&
                    spanEqual<std::int32_t>(stopOf(a), stopOf(b));
            }
        };

        struct CarryoverLpSegment
        {
            MilliFunds spentLo{0};
            MilliFunds spentHi{0};
            MilliFunds dU{0};
            MilliFunds dC{1};
        };

        struct CarryoverLpCurve
        {
            std::vector<CarryoverLpSegment> segments;
            MilliFunds solvedUpTo{0};
            bool exhausted{false};
            std::vector<int> curTmpl;
            std::vector<MilliFunds> curCost;
            std::vector<MilliFunds> curUtil;
            int activeSiteCount{0};
            MilliFunds spent{0};
        };

        struct FactoryCounterEntry
        {
            std::int32_t sReachTurns{0};
            MilliFunds airAaThreshold{-1};
            MilliFunds subAntiSubThreshold{-1};
            bool skippedWhenScreened{false};
            double rawExcess{0.0};
            std::int32_t counterArriveTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
            double strikeHitHp{0.0};
            int enemySiteIdx{-1};
            int counterTmplIdx{-1};
            MilliFunds groundDeterThreshold{-1};
            bool isGroundCounterVsAir{false};
            MilliFunds stealthVulnThreshold{-1};
            MilliFunds existingNonStealthPreyCap{0};
            bool isAntiStealthCounterVsStealth{false};
        };

        struct IndirectZoneEntry
        {
            double fullHorizonStake{0.0};
            MilliFunds neutralIncome{0};
            std::int32_t bestTurnsScreened{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::int32_t bestTurnsUnscreened{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::vector<std::size_t> occupyingEnemies;
        };

        struct ScreenThreatStep
        {
            MilliFunds cost{0};
            MilliFunds threat{0};
        };

        struct TransportFerryLeg
        {
            std::int32_t propIdx{-1};
            std::int32_t arriveTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::int32_t roundTripTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
            int capperGridId{-1};
            std::int32_t capperMove{1};
            std::int32_t capperRate{static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP)};
        };

        struct CombatFerryEnemyLeg
        {
            std::size_t enemyIdx{0};
            std::int32_t arriveTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::int32_t roundTripTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
            TilePoint unloadTile{INVALID_TILE};
            TilePoint bestFireSq{INVALID_TILE};
        };

        struct TransportCombatFerryLeg
        {
            int passengerTmplIdx{-1};
            int livePassengerIdx{-1};
            int factorySiteIdx{-1};
            MilliFunds passengerCost{0};
            double passengerHp{UNIFIED_PROD_FULL_HP};
            MilliFunds evacSavedCapital{0};
            std::int32_t evacArriveTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::int32_t evacMeetTurn{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::int32_t evacDoomTurn{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::vector<CombatFerryEnemyLeg> reachableEnemies;
        };

        struct TransportSiteData
        {
            std::int32_t compatibleLiveCappers{0};
            std::int32_t liveCompatibleTransportCount{0};
            std::int32_t liveCompatibleTransportSlots{0};
            std::int32_t liveCombatTransportCount{0};
            std::int32_t liveCombatTransportSlots{0};
            MilliFunds repCapperCost{0};
            bool hasOwnCapperFactory{false};
            std::vector<TilePoint> embarkTiles;
            std::vector<TransportFerryLeg> capperLegs;
            std::vector<TransportCombatFerryLeg> liveCombatLegs;
            std::vector<TransportCombatFerryLeg> factoryCombatLegs;
            std::vector<std::size_t> combatCovEnemies;
            DynamicBitMask combatCovMask;
            MilliFunds combatFerryGain{0};
            std::int32_t minCombatArriveTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::vector<std::pair<MilliFunds, std::int32_t>> combatUnlockEntries;
            MilliFunds maxInterceptLoss{0};
        };

        struct WaitingTransportBoardingLeg
        {
            std::int32_t propIdx{-1};
            std::int32_t arriveTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
            int capperGridId{-1};
            std::int32_t capperMove{1};
            std::uint16_t slotStart{0};
            std::uint16_t slotCount{0};
        };

        struct WaitingTransportCombatLeg
        {
            std::size_t enemyIdx{0};
            std::int32_t boardMoveTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
            TilePoint unloadTile{INVALID_TILE};
            TilePoint bestFireSq{INVALID_TILE};
            double baseDmg{0.0};
            double retDmg{0.0};
            double eStrike{0.0};
            double counterDmg{0.0};
            bool openFieldMobile{false};
            bool fasterFleeingEnemy{false};
            bool speculativeUnbuiltAir{false};
            bool indirectNeedsSetup{false};
            bool firstTargetIndirectRetaliates{false};
            bool destHasFriendlyScreen{false};
            int sourceSiteIdx{-1};
        };

        struct TransportCacheVal
        {
            MilliFunds gain{0};
            std::vector<std::pair<std::size_t, std::int32_t>> claimDeltas;
            SmallClaimedCoverage claimedCoverage;
        };

        struct CounterEnemyEntry
        {
            std::size_t ei{0};
            std::int32_t eReachTurns{1};
            std::int32_t enemyTurnsToUs{UNIFIED_PROD_UNREACHABLE_TURNS};
            double enemyStrike{0.0};
            double ourCounter{0.0};
            double preNetTrade{0.0};
            bool hasEnemyPos{false};
            bool skippedWhenScreened{false};
            bool needsEngageCheck{false};
        };

        struct HardCounterEnemyEntry
        {
            int ej{0};
            double rawHit{0.0};
            bool netTradePositive{false};
            bool skippedWhenScreened{false};
            bool canMoveAndFire{false};
        };

        struct AmbushEnemyEntry
        {
            int ej{0};
            double strike{0.0};
        };

        struct Target1AmbushEntry
        {
            int ej{0};
            std::int32_t attackTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
            double strike{0.0};
            bool unscreenedOnly{false};
        };

        struct TargetableEnemyEntry
        {
            int ei{0};
            std::int32_t firstMoveTurns{0};
            std::int32_t minSetupTurn{0};
            std::int32_t earliestEngage{1};
            TilePoint firstBestSq{INVALID_TILE};
            double baseDmg{0.0};
            double retDmg{0.0};
            double eStrike{0.0};
            double counterDmg{0.0};
            std::uint32_t ambushOff{0};
            std::uint32_t ambushLen{0};
            bool fasterFleeingFlank{false};
            bool openFieldMobile{false};
            bool fasterFleeingEnemy{false};
            bool speculativeUnbuiltAir{false};
            bool firstTargetIndirectRetaliates{false};
        };

        struct SiteTmplCombatMeta
        {
            std::vector<TargetableEnemyEntry> targetableEnemies;
            std::vector<Target1AmbushEntry> firstTargetAmbushPool;
            std::vector<CounterEnemyEntry> counterEnemies;
            std::vector<std::size_t> covRelevantEnemies;
            std::vector<std::size_t> stopRelevantEnemies;
            DynamicBitMask covRelevantMask;
            std::int32_t maxFrontSlots{1};
            bool hasAirAaFactoryCounter{false};
            bool hasSubAntiSubFactoryCounter{false};
            bool hasGroundAntiFlakFactoryCounter{false};
            bool hasAntiStealthFactoryCounter{false};
        };

        struct E0Spawn0Result
        {
            double remHp{UNIFIED_PROD_FULL_HP};
            MilliFunds ourSpawnLoss{0};
            MilliFunds enemyCounterLoss{0};
            MilliFunds absorbedAltThreat{0};
            DynamicBitMask absorbedKillerMask;
            bool anyPadEvent{false};
            bool anyCapperReaches{false};
            bool unspentCapperFree{false};
            bool anyE1CapperReaches{false};
        };

        struct DynSiteTmplCombat
        {
            std::array<std::array<std::vector<std::size_t>, 2>, PROD_WAVE_BUCKETS> activeCovEnemies;
            std::array<std::array<DynamicBitMask, 2>, PROD_WAVE_BUCKETS> activeCovMask{};
            std::array<DynamicBitMask, PROD_WAVE_BUCKETS> activeCovMaskUnion{};
            std::array<std::vector<std::uint16_t>, PROD_WAVE_BUCKETS> waveTargetIndices;
            std::array<std::vector<std::uint16_t>, PROD_WAVE_BUCKETS> waveTargetEnemyIds;
            std::array<std::vector<std::uint16_t>, PROD_WAVE_BUCKETS> waveStopEnemyIds;
            std::vector<std::uint16_t> inHorizonCounterIndices;
            std::vector<double> baseCounterThreat;
            bool ready{false};
        };

        struct BaseT1Entry
        {
            int ei{0};
            std::uint16_t origIdx{0};
            double rate{0.0};
            double gain{0.0};
            double afterHp{0.0};
            double claimedFrac{0.0};
            std::int32_t endTurn{0};
            std::int32_t fireTurn{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::int32_t ammoSpent{0};
            TilePoint engageSq{INVALID_TILE};
            bool openFieldMobile{false};
        };

        struct FlatCombatEntry
        {
            CombatCacheKey key;
            MilliFunds gain{0};
            std::int32_t firstFireTurn{UNIFIED_PROD_UNREACHABLE_TURNS};
            bool usedCombatTransport{false};
            bool usedBoughtCombatTransport{false};
            ArenaSpan claimedSpan;
        };

        struct GreedyMemoArenaKey
        {
            DynamicBitMask usedMask;
            MilliFunds remainingFunds{0};
            MilliFunds directCapital{0};
            std::int32_t directVehicles{0};
            std::int32_t combatFlag{0};
            std::int32_t screenBodies{0};
            std::int32_t screenVehicles{0};
            std::int32_t indirectCount{0};
            std::int32_t capperCount{0};
            MilliFunds antiAirCapital{0};
            NavalState naval;
            std::int32_t combatTransportSlots{0};
            std::int32_t boughtCombatTransportSlots{0};
            std::int32_t boughtCapperTransportSlots{0};
            DynamicBitMask boughtCombatTrSiteMask;
            DynamicBitMask rescuedFuelMask;
            DynamicBitMask usedLiveCapperTrSlotMask;
            ArenaSpan covSpan;
            ArenaSpan claimsSpan;
            ArenaSpan stopSpan;
        };
        struct GreedyMemoKeyView
        {
            DynamicBitMaskView usedMask;
            MilliFunds remainingFunds{0};
            MilliFunds directCapital{0};
            std::int32_t directVehicles{0};
            std::int32_t combatFlag{0};
            std::int32_t screenBodies{0};
            std::int32_t screenVehicles{0};
            std::int32_t indirectCount{0};
            std::int32_t capperCount{0};
            MilliFunds antiAirCapital{0};
            NavalState naval;
            std::int32_t combatTransportSlots{0};
            std::int32_t boughtCombatTransportSlots{0};
            std::int32_t boughtCapperTransportSlots{0};
            DynamicBitMaskView boughtCombatTrSiteMask;
            DynamicBitMaskView rescuedFuelMask;
            DynamicBitMaskView usedLiveCapperTrSlotMask;
            std::span<const std::uint64_t> covBits;
            std::span<const std::int32_t> claims;
            std::span<const std::int32_t> stopTurns;
        };
        struct GreedyMemoKeyHash
        {
            using is_transparent = void;
            const std::vector<std::uint64_t> * covArena{nullptr};
            const std::vector<std::int32_t> * claimsArena{nullptr};
            const std::vector<std::int32_t> * stopArena{nullptr};

            std::span<const std::uint64_t> covOf(const GreedyMemoArenaKey & k) const noexcept { return resolveArenaSpan(*covArena, k.covSpan); }
            std::span<const std::uint64_t> covOf(const GreedyMemoKeyView & k) const noexcept { return k.covBits; }
            std::span<const std::int32_t> claimsOf(const GreedyMemoArenaKey & k) const noexcept { return resolveArenaSpan(*claimsArena, k.claimsSpan); }
            std::span<const std::int32_t> claimsOf(const GreedyMemoKeyView & k) const noexcept { return k.claims; }
            std::span<const std::int32_t> stopOf(const GreedyMemoArenaKey & k) const noexcept { return resolveArenaSpan(*stopArena, k.stopSpan); }
            std::span<const std::int32_t> stopOf(const GreedyMemoKeyView & k) const noexcept { return k.stopTurns; }

            template <typename KeyT>
            std::size_t operator()(const KeyT & k) const noexcept
            {
                std::size_t h = bitMaskHash(k.usedMask) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.remainingFunds));
                prodHashCombine(h, static_cast<std::size_t>(k.directCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.directVehicles));
                prodHashCombine(h, static_cast<std::size_t>(k.combatFlag));
                prodHashCombine(h, static_cast<std::size_t>(k.screenBodies));
                prodHashCombine(h, static_cast<std::size_t>(k.screenVehicles));
                prodHashCombine(h, static_cast<std::size_t>(k.indirectCount));
                prodHashCombine(h, static_cast<std::size_t>(k.capperCount));
                prodHashCombine(h, static_cast<std::size_t>(k.antiAirCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.directCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.directCount));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.indirectCount));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.antiSubCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.stealthCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.combatTransportSlots));
                prodHashCombine(h, static_cast<std::size_t>(k.boughtCombatTransportSlots));
                prodHashCombine(h, static_cast<std::size_t>(k.boughtCapperTransportSlots));
                prodHashCombine(h, bitMaskHash(k.boughtCombatTrSiteMask));
                prodHashCombine(h, bitMaskHash(k.rescuedFuelMask));
                prodHashCombine(h, bitMaskHash(k.usedLiveCapperTrSlotMask));
                for (const std::uint64_t b : covOf(k)) prodHashCombine(h, static_cast<std::size_t>(b));
                for (const std::int32_t c : claimsOf(k)) prodHashCombine(h, static_cast<std::size_t>(c));
                for (const std::int32_t t : stopOf(k)) prodHashCombine(h, static_cast<std::size_t>(t));
                return h;
            }
        };
        struct GreedyMemoKeyEq
        {
            using is_transparent = void;
            const std::vector<std::uint64_t> * covArena{nullptr};
            const std::vector<std::int32_t> * claimsArena{nullptr};
            const std::vector<std::int32_t> * stopArena{nullptr};

            std::span<const std::uint64_t> covOf(const GreedyMemoArenaKey & k) const noexcept { return resolveArenaSpan(*covArena, k.covSpan); }
            std::span<const std::uint64_t> covOf(const GreedyMemoKeyView & k) const noexcept { return k.covBits; }
            std::span<const std::int32_t> claimsOf(const GreedyMemoArenaKey & k) const noexcept { return resolveArenaSpan(*claimsArena, k.claimsSpan); }
            std::span<const std::int32_t> claimsOf(const GreedyMemoKeyView & k) const noexcept { return k.claims; }
            std::span<const std::int32_t> stopOf(const GreedyMemoArenaKey & k) const noexcept { return resolveArenaSpan(*stopArena, k.stopSpan); }
            std::span<const std::int32_t> stopOf(const GreedyMemoKeyView & k) const noexcept { return k.stopTurns; }

            template <typename A, typename B>
            bool operator()(const A & a, const B & b) const noexcept
            {
                return bitMaskEqual(a.usedMask, b.usedMask) && a.remainingFunds == b.remainingFunds &&
                    a.directCapital == b.directCapital && a.directVehicles == b.directVehicles &&
                    a.combatFlag == b.combatFlag && a.screenBodies == b.screenBodies &&
                    a.screenVehicles == b.screenVehicles && a.indirectCount == b.indirectCount &&
                    a.capperCount == b.capperCount && a.antiAirCapital == b.antiAirCapital &&
                    a.naval == b.naval && a.combatTransportSlots == b.combatTransportSlots &&
                    a.boughtCombatTransportSlots == b.boughtCombatTransportSlots &&
                    a.boughtCapperTransportSlots == b.boughtCapperTransportSlots &&
                    bitMaskEqual(a.boughtCombatTrSiteMask, b.boughtCombatTrSiteMask) &&
                    bitMaskEqual(a.rescuedFuelMask, b.rescuedFuelMask) &&
                    bitMaskEqual(a.usedLiveCapperTrSlotMask, b.usedLiveCapperTrSlotMask) &&
                    spanEqual<std::uint64_t>(covOf(a), covOf(b)) &&
                    spanEqual<std::int32_t>(claimsOf(a), claimsOf(b)) &&
                    spanEqual<std::int32_t>(stopOf(a), stopOf(b));
            }
        };
        struct GreedyMemoVal
        {
            MilliFunds deltaUtility{0};
            MilliFunds carryTail{0};
            GreedyTurnOutcome finalOutcome;
        };

        // Shared across cloneForNextWave in O(1) (immutable geometry, combat metadata, and lazy static caches).
        struct StaticCache
        {
            std::vector<std::vector<std::vector<std::int32_t>>> siteForwardByGrid;
            std::vector<std::vector<std::vector<std::int32_t>>> siteToPropByGrid;
            std::vector<std::vector<std::vector<std::int32_t>>> propToPropByGrid;
            std::vector<std::vector<std::int32_t>> enemyAttackTurnsGrid;
            std::vector<std::uint8_t> siteTmplPrecomputed;
            std::vector<std::uint8_t> siteTmplHasReachableCapProp;
            std::vector<std::int32_t> siteToEnemyMoveTurns;
            std::vector<TilePoint> siteToEnemyBestSq;
            std::vector<double> coverHardHitUnscreened;
            std::vector<double> coverHardHitScreened;
            std::vector<SiteTmplCombatMeta> siteTmplCombatMeta;
            std::vector<std::vector<AmbushEnemyEntry>> tmplAmbushAlways;
            std::vector<std::vector<AmbushEnemyEntry>> tmplAmbushUnscreened;
            std::vector<std::vector<HardCounterEnemyEntry>> tmplHardCounters;
            std::vector<std::vector<FactoryCounterEntry>> factoryCounters;
            std::vector<E0Spawn0Result> siteTmplE0Spawn0;
            std::vector<std::uint8_t> siteTmplE0Spawn0Ready;
            std::vector<DynamicBitMask> siteE0StrikerMask;
            std::vector<DynamicBitMask> siteE1CapperMask;
            std::vector<std::size_t> ownCovRelevantEnemies;
            std::vector<std::size_t> ownStopRelevantEnemies;
            MilliFunds minOwnBuildableCost{std::numeric_limits<MilliFunds>::max()};
            MilliFunds maxOwnMinDirectVehicleCost{0};
            MilliFunds maxOwnAirAaThreshold{0};
            MilliFunds maxOwnSubAntiSubThreshold{0};
            std::unordered_map<ProdTileKey, std::vector<std::int32_t>, ProdTileKeyHash> tileForwardCost;
            std::unordered_map<TurnSteppedKey, std::vector<std::int32_t>, TurnSteppedKeyHash> turnSteppedTurns;
            std::unordered_map<Target2MoveKey, std::vector<std::pair<std::int32_t, TilePoint>>, Target2MoveKeyHash> target2MoveCache;
            std::unordered_map<HardCounterSqKey, std::vector<std::pair<int, double>>, HardCounterSqKeyHash> hardCounterAtSqCache;
            std::vector<std::vector<std::vector<std::pair<TilePoint, std::int32_t>>>> propDropsByTrTmpl;
            std::vector<int> bestCapTiByTrTmpl;
        };

        std::shared_ptr<StaticCache> sc{std::make_shared<StaticCache>()};
        std::size_t siteCount{0};
        std::size_t tmplCount{0};
        std::size_t enemyCount{0};
        std::int32_t ownSiteCount{0};
        bool hasLiveAirEnemy{false};
        bool hasLiveSubEnemy{false};
        bool hasOwnNavalSite{false};
        bool hasAnyStealthTemplate{false};
        bool anyTransportTemplate{false};
        bool anyCombatTransportTemplate{false};
        bool anyOwnCapperFactory{false};
        bool transportTablesReady{false};
        std::int32_t bestOwnCapperRate{static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP)};
        std::vector<std::uint8_t> tmplCarriesCombat;
        std::vector<std::vector<std::size_t>> propGuardEnemies;
        std::vector<std::uint8_t> propHasLiveFriendlyCombatOnLand;
        std::vector<std::uint8_t> propHasEnemyProdOnLand;
        std::vector<std::uint8_t> propIsGuardedFerry;
        std::vector<std::uint8_t> propGuardedLandFerry;
        std::vector<std::size_t> guardedFerryEnemyList;
        DynamicBitMask guardedFerryEnemyMask;
        std::vector<std::vector<std::size_t>> propHqGuardEnemies;
        std::vector<std::size_t> hqGuardEnemyList;
        DynamicBitMask hqGuardEnemyMask;
        std::vector<std::int32_t> minCapperFerryArrive;
        MilliFunds maxOwnBuildableCost{0};
        MilliFunds liveDirectEnemyCap{0};
        MilliFunds minGroundScreenCost{0};
        MilliFunds minGroundIndirectCost{0};
        MilliFunds liveNavalDirectEnemyCap{0};
        MilliFunds minNavalScreenCost{0};
        std::int32_t groundDirectEnemyCount{0};
        MilliFunds groundSimulEnemyDirectCap{0};
        std::int32_t navalDirectEnemyCount{0};
        MilliFunds navalSimulEnemyDirectCap{0};
        std::vector<std::uint8_t> enemyDefendsProp;
        std::vector<std::uint8_t> enemyContestsNeutralProp;
        std::vector<int> activeCapperProps;
        std::vector<MilliFunds> siteMinDirectVehicleCost;
        std::vector<MilliFunds> siteMinBuildableCost;
        std::vector<MilliFunds> siteMaxBuildableCost;
        std::vector<std::uint8_t> siteHasE0PadEvent;
        std::vector<std::vector<std::size_t>> siteE0Strikers;
        std::vector<std::vector<std::size_t>> siteE0Cappers;
        std::vector<std::vector<std::size_t>> siteE1Cappers;
        std::unordered_map<BigOpenPlanKey, ProductionPlan, BigOpenPlanKeyHash> bigOpenSitePlanCache;
        std::vector<MilliFunds> siteOneTurnHoldValue;
        std::vector<int> siteFrontComp;
        std::vector<std::uint8_t> siteHasOvermatchFront;
        std::vector<std::int32_t> siteOverrunTurn;
        std::vector<MilliFunds> siteLocalFriendlyCap;
        std::vector<MilliFunds> siteCompWave0MassCap;
        std::vector<MilliFunds> siteOtherFrontMassCap;
        std::vector<std::vector<std::size_t>> siteOverrunEnemies;
        std::vector<MilliFunds> enemyLocalFriendlyCap;
        std::vector<MilliFunds> enemyReachableFriendlyCap;
        std::vector<MilliFunds> enemyLocalEnemyCap;
        std::uint8_t frontHasOvermatchMask{0};
        std::vector<std::uint8_t> siteBuildsOnlyAir;
        std::vector<std::int32_t> siteMinArrival;
        std::vector<std::int32_t> siteMinCaptureArrival;
        std::vector<std::uint8_t> tmplAntiAirCapable;
        std::vector<std::uint8_t> tmplAntiSubCapable;
        std::vector<MilliFunds> sortedDirectEnemyCaps;
        std::vector<MilliFunds> sortedNavalDirectEnemyCaps;
        std::vector<std::int32_t> groundEnemyStrikersByTmpl;
        std::vector<std::size_t> liveGroundMobileEnemies;
        DynamicBitMask liveGroundMobileMask;
        std::vector<std::int32_t> liveGroundAheadByTmpl;
        std::vector<std::vector<ScreenThreatStep>> screenThreatBySiteEnemy;
        std::vector<std::vector<IndirectZoneEntry>> indirectZoneTargets;
        std::vector<TransportSiteData> transportBySiteTmpl;
        std::vector<std::int32_t> liveTransportClaimTurns;
        std::vector<std::int32_t> liveCapperWalkFloor;
        std::vector<std::int32_t> ownSiteCapperWalkFloorBase;
        std::vector<std::vector<WaitingTransportBoardingLeg>> waitingTransportBySiteCapTmpl;
        std::vector<std::vector<WaitingTransportBoardingLeg>> boughtTransportBySiteCapTmpl;
        std::vector<std::vector<WaitingTransportCombatLeg>> waitingTransportCombatBySiteTmpl;
        std::vector<std::vector<WaitingTransportCombatLeg>> boughtTransportCombatBySiteTmpl;
        std::int32_t totalWaitingLiveTransportSlots{0};
        std::int32_t totalWaitingLiveCombatTransportSlots{0};
        std::int32_t totalLiveIdleCombatTransportCount{0};
        std::vector<std::uint64_t> scratchTransportCovBits;
        std::vector<int> tileToProp;
        std::vector<int> tileToNonOwnSite;
        std::vector<MilliFunds> siteCaptureSurplusByIdx;
        std::int32_t propStreamHorizon{0};
        std::vector<MilliFunds> propStreamByTurn;
        std::int32_t propFerryStreamHorizon{0};
        std::vector<MilliFunds> propFerryStreamByTurn;
        std::vector<std::uint64_t> scratchCoverageBits;
        std::vector<std::int32_t> scratchStopTurns;
        std::vector<std::int32_t> scratchQuantizedCov;
        std::vector<std::int32_t> scratchCapClaims;
        std::vector<std::int32_t> scratchWaveClaims;
        std::vector<std::uint8_t> scratchEngaged;
        std::vector<std::size_t> scratchE0Strikers;
        std::vector<GreedyTurnOutcome> scratchCarryPrefix;
        GreedyTurnOutcome scratchCarryReplay;
        std::vector<double> baseEnemyCoverage;
        std::vector<std::uint64_t> baseEnemyCoverageBits;
        std::vector<DynSiteTmplCombat> dynSiteTmplCombat;
        std::array<std::vector<std::size_t>, PROD_WAVE_BUCKETS> ownCovRelevantEnemiesByWave;
        std::array<std::vector<std::size_t>, PROD_WAVE_BUCKETS> ownStopRelevantEnemiesByWave;
        std::unordered_map<BaseT1Key, std::vector<BaseT1Entry>, BaseT1KeyHash> baseT1Cache;
        std::vector<std::uint64_t> combatCovArena;
        std::vector<std::int32_t> combatStopArena;
        std::vector<ClaimedEnemyCoverage> combatClaimedArena;
        std::vector<std::uint32_t> combatHashes;
        std::vector<FlatCombatEntry> combatEntries;
        std::size_t combatEntryCount{0};
        bool skipClaimedCopy{false};
        std::vector<std::uint64_t> greedyMemoCovArena;
        std::vector<std::int32_t> greedyMemoClaimsArena;
        std::vector<std::int32_t> greedyMemoStopArena;
        std::vector<std::int32_t> capperClaimsArena;
        std::vector<std::int32_t> tomorrowQcovArena;
        std::vector<std::int32_t> tomorrowClaimsArena;
        std::vector<std::int32_t> tomorrowStopArena;
        std::vector<std::uint64_t> carryCovArena;
        std::vector<std::int32_t> carryClaimsArena;
        std::vector<std::int32_t> carryStopArena;
        std::vector<std::uint64_t> screenCovArena;
        std::vector<std::uint64_t> scratchScreenCovBits;
        std::unordered_map<TomorrowArenaKey, MilliFunds, TomorrowCacheKeyHash, TomorrowCacheKeyEq> tomorrowCache;
        std::unordered_map<CarryoverLpKey, CarryoverLpCurve, CarryoverLpKeyHash, CarryoverLpKeyEq> carryoverLpCache;
        std::unordered_map<CapperCacheKey, CapperCacheVal, CapperCacheKeyHash, CapperCacheKeyEq> capperCache;
        std::unordered_map<TransportCacheKey, TransportCacheVal, TransportCacheKeyHash, TransportCacheKeyEq> transportCache;
        std::unordered_map<ScreenCacheKey, MilliFunds, ScreenCacheKeyHash, ScreenCacheKeyEq> screenCache;
        std::unordered_map<ExactSubsetPlanKey, ExactSubsetPlanVal, ExactSubsetPlanKeyHash> exactSubsetPlanCache;
        bool isParallelWorker{false};
        std::unordered_map<ProdTileKey, std::vector<std::int32_t>, ProdTileKeyHash> workerTileForwardCost;
        std::unordered_map<TurnSteppedKey, std::vector<std::int32_t>, TurnSteppedKeyHash> workerTurnSteppedTurns;
        std::unordered_map<Target2MoveKey, std::vector<std::pair<std::int32_t, TilePoint>>, Target2MoveKeyHash> workerTarget2MoveCache;
        std::unordered_map<HardCounterSqKey, std::vector<std::pair<int, double>>, HardCounterSqKeyHash> workerHardCounterAtSqCache;
        std::unordered_map<std::size_t, E0Spawn0Result> workerSiteTmplE0Spawn0;
        std::unordered_map<std::size_t, double> workerCoverHardHitUnscreened;
        std::unordered_map<std::size_t, double> workerCoverHardHitScreened;

        static std::uint32_t makeCombatHashTag(std::size_t h) noexcept
        {
            return static_cast<std::uint32_t>(h ^ (h >> PROD_HASH_TAG_SHIFT)) | std::uint32_t{1};
        }

        void resetCombatCache()
        {
            std::fill(combatHashes.begin(), combatHashes.end(), 0);
            combatEntryCount = 0;
            combatCovArena.clear();
            combatStopArena.clear();
            combatClaimedArena.clear();
        }

        void rehashCombatCache(std::size_t newSlots)
        {
            std::vector<std::uint32_t> newHashes(newSlots, 0);
            std::vector<FlatCombatEntry> newEntries(newSlots);
            const std::size_t newMask = newSlots - 1;
            const CombatCacheKeyHash hasher{&combatCovArena, &combatStopArena};
            for (std::size_t i = 0; i < combatHashes.size(); ++i)
            {
                if (combatHashes[i] == 0)
                    continue;
                const std::size_t h = hasher(combatEntries[i].key);
                std::size_t dst = h & newMask;
                while (newHashes[dst] != 0)
                    dst = (dst + 1) & newMask;
                newHashes[dst] = combatHashes[i];
                newEntries[dst] = combatEntries[i];
            }
            combatHashes = std::move(newHashes);
            combatEntries = std::move(newEntries);
        }

        bool findCombatCache(const CombatCacheKeyView & view, std::size_t & outFullHash,
                             CombatEvalResult & outResult, bool needClaimed) const
        {
            const CombatCacheKeyHash hasher{&combatCovArena, &combatStopArena};
            const std::size_t h = hasher(view);
            outFullHash = h;
            if (combatHashes.empty())
                return false;
            const std::uint32_t tag = makeCombatHashTag(h);
            const std::size_t mask = combatHashes.size() - 1;
            const CombatCacheKeyEq eq{&combatCovArena, &combatStopArena};
            std::size_t idx = h & mask;
            for (;;)
            {
                const std::uint32_t slotTag = combatHashes[idx];
                if (slotTag == 0)
                    return false;
                if (slotTag == tag && eq(combatEntries[idx].key, view))
                {
                    const auto & e = combatEntries[idx];
                    outResult.gain = e.gain;
                    outResult.firstFireTurn = e.firstFireTurn;
                    outResult.usedCombatTransport = e.usedCombatTransport;
                    outResult.usedBoughtCombatTransport = e.usedBoughtCombatTransport;
                    if (needClaimed)
                    {
                        outResult.claimedCoverage.clear();
                        const auto sp = resolveArenaSpan(combatClaimedArena, e.claimedSpan);
                        for (const auto & item : sp)
                            outResult.claimedCoverage.push_back(item);
                    }
                    return true;
                }
                idx = (idx + 1) & mask;
            }
        }

        void insertCombatCache(std::size_t fullHash, const CombatCacheKeyView & view,
                               MilliFunds gain, std::int32_t firstFireTurn,
                               std::span<const ClaimedEnemyCoverage> claimed,
                               bool usedCombatTransport = false,
                               bool usedBoughtCombatTransport = false)
        {
            if (combatHashes.empty())
            {
                combatHashes.assign(PROD_COMBAT_CACHE_INIT_SLOTS, 0);
                combatEntries.resize(PROD_COMBAT_CACHE_INIT_SLOTS);
            }
            else if (combatCovArena.size() + view.coverageBits.size() > PROD_COMBAT_ARENA_MAX_ELEMS ||
                     combatStopArena.size() + view.threatStopTurns.size() > PROD_COMBAT_ARENA_MAX_ELEMS ||
                     combatClaimedArena.size() + claimed.size() > PROD_COMBAT_CLAIMED_ARENA_MAX_ELEMS)
            {
                resetCombatCache();
            }
            else if (combatEntryCount * 2 >= combatHashes.size())
            {
                if (combatHashes.size() < PROD_COMBAT_CACHE_MAX_SLOTS)
                    rehashCombatCache(combatHashes.size() * 2);
                else
                    resetCombatCache();
            }
            const std::uint32_t tag = makeCombatHashTag(fullHash);
            const std::size_t mask = combatHashes.size() - 1;
            const CombatCacheKeyEq eq{&combatCovArena, &combatStopArena};
            std::size_t idx = fullHash & mask;
            for (;;)
            {
                const std::uint32_t slotTag = combatHashes[idx];
                if (slotTag == 0)
                {
                    CombatCacheKey key;
                    key.siteIdx = view.siteIdx;
                    key.tmplIdx = view.tmplIdx;
                    key.spawnTurn = view.spawnTurn;
                    key.indirectScreened = view.indirectScreened;
                    key.combatBoardMask = DynamicBitMask::fromView(view.combatBoardMask);
                    key.effSacrificialBodies = view.effSacrificialBodies;
                    key.effDirectVehicles = view.effDirectVehicles;
                    key.effIndirectCap = view.effIndirectCap;
                    key.effIndirectCount = view.effIndirectCount;
                    key.effAntiAirRank = view.effAntiAirRank;
                    key.effAntiSubRank = view.effAntiSubRank;
                    key.effGroundAntiFlakRank = view.effGroundAntiFlakRank;
                    key.effStealthAntiSubRank = view.effStealthAntiSubRank;
                    key.effFrontBoughtCap = view.effFrontBoughtCap;
                    key.covSpan = appendToArena(combatCovArena, view.coverageBits);
                    key.stopSpan = appendToArena(combatStopArena, view.threatStopTurns);
                    combatHashes[idx] = tag;
                    combatEntries[idx].key = key;
                    combatEntries[idx].gain = gain;
                    combatEntries[idx].firstFireTurn = firstFireTurn;
                    combatEntries[idx].usedCombatTransport = usedCombatTransport;
                    combatEntries[idx].usedBoughtCombatTransport = usedBoughtCombatTransport;
                    combatEntries[idx].claimedSpan = appendToArena(combatClaimedArena, claimed);
                    ++combatEntryCount;
                    return;
                }
                if (slotTag == tag && eq(combatEntries[idx].key, view))
                    return;
                idx = (idx + 1) & mask;
            }
        }

        static constexpr double PROD_PROF_NS_TO_MS = 1'000'000.0;
        struct ProdProfileStats
        {
            const char * profilePath{nullptr};
            bool enabled{false};
            std::int32_t tmrwDepth{0};
            std::int64_t planCalls{0};
            std::int64_t planNs{0};
            std::int64_t exactCalls{0};
            std::int64_t exactExhCalls{0};
            std::int64_t exactLeaves{0};
            std::int64_t submaskHits{0};
            std::int64_t exactNs{0};
            std::int64_t bigCalls{0};
            std::int64_t bigEvals{0};
            std::int64_t bigNs{0};
            std::int64_t tmrwHit{0};
            std::int64_t tmrwMiss{0};
            std::int64_t tmrwNs{0};
            std::int64_t carryHit{0};
            std::int64_t carryMiss{0};
            std::int64_t carryNs{0};
            std::int64_t cbtHit{0};
            std::int64_t cbtMiss{0};
            std::int64_t cbtNs{0};
            std::int64_t capHit{0};
            std::int64_t capMiss{0};
            std::int64_t capNs{0};
            std::int64_t trHit{0};
            std::int64_t trMiss{0};
            std::int64_t trNs{0};
            std::int64_t scrHit{0};
            std::int64_t scrMiss{0};
            std::int64_t scrNs{0};
            std::int64_t e0Ns{0};
            std::int64_t greedyCalls{0};
            std::int64_t greedyMemoHit{0};
            std::int64_t incHit{0};
            std::int64_t incMiss{0};
            std::int64_t greedyNs{0};
            std::int64_t applyNs{0};
            std::int64_t preNs{0};
            std::int64_t preStNs{0};
            std::int64_t preDynNs{0};
        };
        struct ScopedTimer
        {
            std::int64_t * target{nullptr};
            std::chrono::steady_clock::time_point t0{};
            ScopedTimer(bool on, std::int64_t * dst) noexcept
            {
                if (on && dst != nullptr)
                {
                    target = dst;
                    t0 = std::chrono::steady_clock::now();
                }
            }
            ~ScopedTimer() noexcept
            {
                if (target != nullptr)
                {
                    *target += std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - t0)
                                   .count();
                }
            }
        };
        ProdProfileStats prof;

        FastCache()
            : baseT1Cache(PROD_BASE_T1_CACHE_BUCKETS),
              tomorrowCache(PROD_TOMORROW_CACHE_INITIAL_BUCKETS,
                            TomorrowCacheKeyHash{&tomorrowQcovArena, &tomorrowClaimsArena, &tomorrowStopArena},
                            TomorrowCacheKeyEq{&tomorrowQcovArena, &tomorrowClaimsArena, &tomorrowStopArena}),
              carryoverLpCache(PROD_CARRYOVER_CACHE_INITIAL_BUCKETS,
                               CarryoverLpKeyHash{&carryCovArena, &carryClaimsArena, &carryStopArena},
                               CarryoverLpKeyEq{&carryCovArena, &carryClaimsArena, &carryStopArena}),
              capperCache(PROD_SCORE_CACHE_INITIAL_BUCKETS,
                          CapperCacheKeyHash{&capperClaimsArena},
                          CapperCacheKeyEq{&capperClaimsArena}),
              transportCache(PROD_TRANSPORT_CACHE_INITIAL_BUCKETS),
              screenCache(PROD_SCREEN_CACHE_INITIAL_BUCKETS,
                          ScreenCacheKeyHash{&screenCovArena},
                          ScreenCacheKeyEq{&screenCovArena}),
              exactSubsetPlanCache(PROD_EXACT_PLAN_CACHE_BUCKETS)
        {
            prof.profilePath = std::getenv("COW_UNIFIED_PROFILE");
            prof.enabled = prof.profilePath != nullptr && prof.profilePath[0] != '\0';
            combatCovArena.reserve(PROD_ARENA_INITIAL_RESERVE);
            combatStopArena.reserve(PROD_ARENA_INITIAL_RESERVE);
            capperClaimsArena.reserve(PROD_ARENA_INITIAL_RESERVE);
            tomorrowQcovArena.reserve(PROD_ARENA_INITIAL_RESERVE);
            tomorrowClaimsArena.reserve(PROD_ARENA_INITIAL_RESERVE);
            tomorrowStopArena.reserve(PROD_ARENA_INITIAL_RESERVE);
            carryCovArena.reserve(PROD_ARENA_INITIAL_RESERVE);
            carryClaimsArena.reserve(PROD_ARENA_INITIAL_RESERVE);
            carryStopArena.reserve(PROD_ARENA_INITIAL_RESERVE);
            screenCovArena.reserve(PROD_ARENA_INITIAL_RESERVE);
        }

        ~FastCache()
        {
            if (!prof.enabled || (prof.planCalls == 0 && prof.preNs == 0))
                return;
            if (std::FILE * f = std::fopen(prof.profilePath, "a"))
            {
                const auto toMs = [](std::int64_t ns) { return static_cast<double>(ns) / PROD_PROF_NS_TO_MS; };
                std::fprintf(
                    f,
                    "pb_plan_ms=%.1f pb_exact_ms=%.1f exact_calls=%lld exact_exh=%lld exact_leaves=%lld submask_hits=%lld "
                    "pb_big_ms=%.1f big_calls=%lld big_evals=%lld "
                    "pb_tmrw_ms=%.1f tmrw_hit=%lld tmrw_miss=%lld "
                    "pb_carry_ms=%.1f carry_hit=%lld carry_miss=%lld "
                    "pb_cbt_ms=%.1f cbt_hit=%lld cbt_miss=%lld "
                    "pb_cap_ms=%.1f cap_hit=%lld cap_miss=%lld "
                    "pb_tr_ms=%.1f tr_hit=%lld tr_miss=%lld "
                    "pb_scr_ms=%.1f scr_hit=%lld scr_miss=%lld "
                    "pb_e0_ms=%.1f pb_greedy_ms=%.1f greedy_calls=%lld greedy_memo_hit=%lld inc_hit=%lld inc_miss=%lld "
                    "pb_apply_ms=%.1f pb_pre_ms=%.1f pb_pre_st_ms=%.1f pb_pre_dyn_ms=%.1f\n",
                    toMs(prof.planNs), toMs(prof.exactNs),
                    static_cast<long long>(prof.exactCalls), static_cast<long long>(prof.exactExhCalls),
                    static_cast<long long>(prof.exactLeaves), static_cast<long long>(prof.submaskHits),
                    toMs(prof.bigNs), static_cast<long long>(prof.bigCalls), static_cast<long long>(prof.bigEvals),
                    toMs(prof.tmrwNs), static_cast<long long>(prof.tmrwHit), static_cast<long long>(prof.tmrwMiss),
                    toMs(prof.carryNs), static_cast<long long>(prof.carryHit), static_cast<long long>(prof.carryMiss),
                    toMs(prof.cbtNs), static_cast<long long>(prof.cbtHit), static_cast<long long>(prof.cbtMiss),
                    toMs(prof.capNs), static_cast<long long>(prof.capHit), static_cast<long long>(prof.capMiss),
                    toMs(prof.trNs), static_cast<long long>(prof.trHit), static_cast<long long>(prof.trMiss),
                    toMs(prof.scrNs), static_cast<long long>(prof.scrHit), static_cast<long long>(prof.scrMiss),
                    toMs(prof.e0Ns), toMs(prof.greedyNs),
                    static_cast<long long>(prof.greedyCalls), static_cast<long long>(prof.greedyMemoHit),
                    static_cast<long long>(prof.incHit), static_cast<long long>(prof.incMiss),
                    toMs(prof.applyNs), toMs(prof.preNs), toMs(prof.preStNs), toMs(prof.preDynNs));
                std::fclose(f);
            }
        }

        void clearDynamicCaches()
        {
            capperCache.clear();
            transportCache.clear();
            resetCombatCache();
            baseT1Cache.clear();
            screenCache.clear();
            tomorrowCache.clear();
            carryoverLpCache.clear();
            exactSubsetPlanCache.clear();
            capperClaimsArena.clear();
            tomorrowQcovArena.clear();
            tomorrowClaimsArena.clear();
            tomorrowStopArena.clear();
            carryCovArena.clear();
            carryClaimsArena.clear();
            carryStopArena.clear();
            screenCovArena.clear();
        }

        static std::vector<CandidateScore> selectParetoFrontier(
            std::span<const CandidateScore> scored, const std::vector<ProductionUnitTemplate> & templates)
        {
            std::vector<CandidateScore> capperScored;
            std::vector<CandidateScore> directScored;
            std::vector<CandidateScore> indirectScored;
            std::vector<CandidateScore> transportScored;
            for (const auto & sc : scored)
            {
                const auto & tm = templates[static_cast<std::size_t>(sc.templateIndex)];
                if (tm.canCapture) capperScored.push_back(sc);
                else if ((tm.isTransporter && sc.role == ProductionRole::Transport) ||
                         sc.role == ProductionRole::Resupply)
                    transportScored.push_back(sc);
                else if (tm.canMoveAndFire) directScored.push_back(sc);
                else indirectScored.push_back(sc);
            }
            const auto paretoOf = [](std::vector<CandidateScore> & list) {
                std::ranges::sort(list, [](const CandidateScore & a, const CandidateScore & b) {
                    return std::tuple{a.cost, -a.utility, a.templateIndex} <
                        std::tuple{b.cost, -b.utility, b.templateIndex};
                });
                std::vector<CandidateScore> out;
                MilliFunds bestU = 0;
                for (const auto & sc : list)
                {
                    if (sc.utility > bestU)
                    {
                        out.push_back(sc);
                        bestU = sc.utility;
                    }
                }
                return out;
            };
            std::vector<CandidateScore> capPareto = paretoOf(capperScored);
            std::vector<CandidateScore> dirPareto = paretoOf(directScored);
            std::vector<CandidateScore> indPareto = paretoOf(indirectScored);
            std::vector<CandidateScore> trPareto = paretoOf(transportScored);
            std::vector<CandidateScore> combined;
            combined.reserve(capPareto.size() + dirPareto.size() + indPareto.size() + trPareto.size());
            for (const auto & sc : dirPareto) combined.push_back(sc);
            for (const auto & sc : indPareto) combined.push_back(sc);
            for (const auto & sc : capPareto) combined.push_back(sc);
            for (const auto & sc : trPareto) combined.push_back(sc);
            if (combined.size() > UNIFIED_PROD_PARETO_PER_SITE)
            {
                std::vector<CandidateScore> capped;
                capped.reserve(UNIFIED_PROD_PARETO_PER_SITE);
                std::vector<std::uint8_t> used(combined.size(), 0);
                const auto keepTemplate = [&](int tmplIdx) {
                    if (capped.size() >= UNIFIED_PROD_PARETO_PER_SITE)
                        return;
                    for (std::size_t i = 0; i < combined.size(); ++i)
                    {
                        if (!used[i] && combined[i].templateIndex == tmplIdx)
                        {
                            capped.push_back(combined[i]);
                            used[i] = 1;
                            return;
                        }
                    }
                };
                const auto bestEfficiencyOf = [](const std::vector<CandidateScore> & list) -> int {
                    int bestTi = -1;
                    MilliFunds bestU = 0;
                    MilliFunds bestC = 1;
                    for (const auto & sc : list)
                    {
                        const MilliFunds c = std::max<MilliFunds>(1, sc.cost);
                        const __int128 lhs = static_cast<__int128>(sc.utility) * bestC;
                        const __int128 rhs = static_cast<__int128>(bestU) * c;
                        if (bestTi < 0 || lhs > rhs || (lhs == rhs && c < bestC))
                        {
                            bestTi = sc.templateIndex;
                            bestU = sc.utility;
                            bestC = c;
                        }
                    }
                    return bestTi;
                };
                // Retain cheapest and top cappers plus best-efficiency direct/indirect anchors so expensive units never evict cheap builds.
                if (!capPareto.empty())
                {
                    keepTemplate(capPareto.front().templateIndex);
                    keepTemplate(capPareto.back().templateIndex);
                }
                if (!dirPareto.empty())
                    keepTemplate(bestEfficiencyOf(dirPareto));
                if (!indPareto.empty())
                    keepTemplate(bestEfficiencyOf(indPareto));
                std::vector<std::size_t> rest;
                for (std::size_t i = 0; i < combined.size(); ++i)
                    if (!used[i]) rest.push_back(i);
                std::ranges::sort(rest, [&](std::size_t a, std::size_t b) {
                    if (combined[a].utility != combined[b].utility)
                        return combined[a].utility > combined[b].utility;
                    return combined[a].cost < combined[b].cost;
                });
                for (const std::size_t idx : rest)
                {
                    if (capped.size() >= UNIFIED_PROD_PARETO_PER_SITE) break;
                    capped.push_back(combined[idx]);
                }
                combined = std::move(capped);
            }
            return combined;
        }
    };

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

    UnifiedProductionModel UnifiedProductionModel::cloneForNextWave(ProductionModelInput next) const
    {
        std::unique_lock<std::shared_mutex> cacheLock;
        if (m_marginalCacheMutex)
            cacheLock = std::unique_lock<std::shared_mutex>(*m_marginalCacheMutex);
        if (!valid() || !m_fast || next.horizonTurns > m_input.horizonTurns)
            return UnifiedProductionModel(std::move(next));
        UnifiedProductionModel out;
        out.m_input = std::move(next);
        if (!out.valid())
            return out;
        out.m_combatMoveTurns = m_combatMoveTurns;
        out.m_enemyForwardCost = m_enemyForwardCost;
        out.m_totalFrontDirectSlots = m_totalFrontDirectSlots;
        out.m_liveGroundEnemyCount = m_liveGroundEnemyCount;
        out.m_liveNavalEnemyCount = m_liveNavalEnemyCount;
        out.m_ferryHorizon = out.m_input.horizonTurns;

        auto fast = std::make_shared<FastCache>();
        fast->sc = m_fast->sc;
        fast->siteCount = m_fast->siteCount;
        fast->tmplCount = m_fast->tmplCount;
        fast->enemyCount = m_fast->enemyCount;
        fast->ownSiteCount = m_fast->ownSiteCount;
        fast->hasLiveAirEnemy = m_fast->hasLiveAirEnemy;
        fast->hasLiveSubEnemy = m_fast->hasLiveSubEnemy;
        fast->hasOwnNavalSite = m_fast->hasOwnNavalSite;
        fast->hasAnyStealthTemplate = m_fast->hasAnyStealthTemplate;
        fast->anyTransportTemplate = m_fast->anyTransportTemplate;
        fast->anyCombatTransportTemplate = m_fast->anyCombatTransportTemplate;
        fast->anyOwnCapperFactory = m_fast->anyOwnCapperFactory;
        fast->bestOwnCapperRate = m_fast->bestOwnCapperRate;
        fast->tmplCarriesCombat = m_fast->tmplCarriesCombat;
        fast->transportTablesReady = false;
        fast->maxOwnBuildableCost = m_fast->maxOwnBuildableCost;
        fast->liveDirectEnemyCap = m_fast->liveDirectEnemyCap;
        fast->minGroundScreenCost = m_fast->minGroundScreenCost;
        fast->minGroundIndirectCost = m_fast->minGroundIndirectCost;
        fast->liveNavalDirectEnemyCap = m_fast->liveNavalDirectEnemyCap;
        fast->minNavalScreenCost = m_fast->minNavalScreenCost;
        fast->groundDirectEnemyCount = m_fast->groundDirectEnemyCount;
        fast->groundSimulEnemyDirectCap = m_fast->groundSimulEnemyDirectCap;
        fast->navalDirectEnemyCount = m_fast->navalDirectEnemyCount;
        fast->navalSimulEnemyDirectCap = m_fast->navalSimulEnemyDirectCap;
        fast->enemyDefendsProp = m_fast->enemyDefendsProp;
        fast->enemyContestsNeutralProp = m_fast->enemyContestsNeutralProp;
        fast->activeCapperProps = m_fast->activeCapperProps;
        fast->siteMinDirectVehicleCost = m_fast->siteMinDirectVehicleCost;
        fast->siteMinBuildableCost = m_fast->siteMinBuildableCost;
        fast->siteMaxBuildableCost = m_fast->siteMaxBuildableCost;
        fast->siteHasE0PadEvent = m_fast->siteHasE0PadEvent;
        fast->siteE0Strikers = m_fast->siteE0Strikers;
        fast->siteE0Cappers = m_fast->siteE0Cappers;
        fast->siteE1Cappers = m_fast->siteE1Cappers;
        fast->siteBuildsOnlyAir = m_fast->siteBuildsOnlyAir;
        fast->siteMinArrival = m_fast->siteMinArrival;
        fast->tmplAntiAirCapable = m_fast->tmplAntiAirCapable;
        fast->tmplAntiSubCapable = m_fast->tmplAntiSubCapable;
        fast->sortedDirectEnemyCaps = m_fast->sortedDirectEnemyCaps;
        fast->sortedNavalDirectEnemyCaps = m_fast->sortedNavalDirectEnemyCaps;
        fast->groundEnemyStrikersByTmpl = m_fast->groundEnemyStrikersByTmpl;
        fast->liveGroundMobileEnemies = m_fast->liveGroundMobileEnemies;
        fast->liveGroundMobileMask = m_fast->liveGroundMobileMask;
        fast->liveGroundAheadByTmpl = m_fast->liveGroundAheadByTmpl;
        fast->indirectZoneTargets = m_fast->indirectZoneTargets;
        fast->transportBySiteTmpl = m_fast->transportBySiteTmpl;
        fast->liveCapperWalkFloor = m_fast->liveCapperWalkFloor;
        fast->ownSiteCapperWalkFloorBase = m_fast->ownSiteCapperWalkFloorBase;
        fast->tileToProp = m_fast->tileToProp;
        fast->tileToNonOwnSite = m_fast->tileToNonOwnSite;
        out.m_fast = std::move(fast);
        out.m_marginalCacheMutex = m_marginalCacheMutex;
        out.recomputeDynamicTables();
        return out;
    }

    UnifiedProductionModel UnifiedProductionModel::cloneForParallelWorker() const
    {
        UnifiedProductionModel out;
        out.m_input = m_input;
        if (!out.valid() || !m_fast)
            return out;
        out.m_combatMoveTurns = m_combatMoveTurns;
        out.m_enemyForwardCost = m_enemyForwardCost;
        out.m_enemyPerTurnThreat = m_enemyPerTurnThreat;
        out.m_enemyThreatFromTurn = m_enemyThreatFromTurn;
        out.m_totalFrontDirectSlots = m_totalFrontDirectSlots;
        out.m_liveGroundEnemyCount = m_liveGroundEnemyCount;
        out.m_liveNavalEnemyCount = m_liveNavalEnemyCount;
        out.m_ferryHorizon = m_ferryHorizon;

        auto fast = std::make_shared<FastCache>();
        fast->isParallelWorker = true;
        fast->prof.enabled = false;
        fast->sc = m_fast->sc;
        fast->siteCount = m_fast->siteCount;
        fast->tmplCount = m_fast->tmplCount;
        fast->enemyCount = m_fast->enemyCount;
        fast->ownSiteCount = m_fast->ownSiteCount;
        fast->hasLiveAirEnemy = m_fast->hasLiveAirEnemy;
        fast->hasLiveSubEnemy = m_fast->hasLiveSubEnemy;
        fast->hasOwnNavalSite = m_fast->hasOwnNavalSite;
        fast->hasAnyStealthTemplate = m_fast->hasAnyStealthTemplate;
        fast->anyTransportTemplate = m_fast->anyTransportTemplate;
        fast->anyCombatTransportTemplate = m_fast->anyCombatTransportTemplate;
        fast->anyOwnCapperFactory = m_fast->anyOwnCapperFactory;
        fast->transportTablesReady = m_fast->transportTablesReady;
        fast->bestOwnCapperRate = m_fast->bestOwnCapperRate;
        fast->tmplCarriesCombat = m_fast->tmplCarriesCombat;
        fast->propGuardEnemies = m_fast->propGuardEnemies;
        fast->propHasLiveFriendlyCombatOnLand = m_fast->propHasLiveFriendlyCombatOnLand;
        fast->propHasEnemyProdOnLand = m_fast->propHasEnemyProdOnLand;
        fast->propIsGuardedFerry = m_fast->propIsGuardedFerry;
        fast->propGuardedLandFerry = m_fast->propGuardedLandFerry;
        fast->guardedFerryEnemyList = m_fast->guardedFerryEnemyList;
        fast->guardedFerryEnemyMask = m_fast->guardedFerryEnemyMask;
        fast->propHqGuardEnemies = m_fast->propHqGuardEnemies;
        fast->hqGuardEnemyList = m_fast->hqGuardEnemyList;
        fast->hqGuardEnemyMask = m_fast->hqGuardEnemyMask;
        fast->minCapperFerryArrive = m_fast->minCapperFerryArrive;
        fast->maxOwnBuildableCost = m_fast->maxOwnBuildableCost;
        fast->liveDirectEnemyCap = m_fast->liveDirectEnemyCap;
        fast->minGroundScreenCost = m_fast->minGroundScreenCost;
        fast->minGroundIndirectCost = m_fast->minGroundIndirectCost;
        fast->liveNavalDirectEnemyCap = m_fast->liveNavalDirectEnemyCap;
        fast->minNavalScreenCost = m_fast->minNavalScreenCost;
        fast->groundDirectEnemyCount = m_fast->groundDirectEnemyCount;
        fast->groundSimulEnemyDirectCap = m_fast->groundSimulEnemyDirectCap;
        fast->navalDirectEnemyCount = m_fast->navalDirectEnemyCount;
        fast->navalSimulEnemyDirectCap = m_fast->navalSimulEnemyDirectCap;
        fast->enemyDefendsProp = m_fast->enemyDefendsProp;
        fast->enemyContestsNeutralProp = m_fast->enemyContestsNeutralProp;
        fast->activeCapperProps = m_fast->activeCapperProps;
        fast->siteMinDirectVehicleCost = m_fast->siteMinDirectVehicleCost;
        fast->siteMinBuildableCost = m_fast->siteMinBuildableCost;
        fast->siteMaxBuildableCost = m_fast->siteMaxBuildableCost;
        fast->siteHasE0PadEvent = m_fast->siteHasE0PadEvent;
        fast->siteE0Strikers = m_fast->siteE0Strikers;
        fast->siteE0Cappers = m_fast->siteE0Cappers;
        fast->siteE1Cappers = m_fast->siteE1Cappers;
        fast->siteOneTurnHoldValue = m_fast->siteOneTurnHoldValue;
        fast->siteFrontComp = m_fast->siteFrontComp;
        fast->siteHasOvermatchFront = m_fast->siteHasOvermatchFront;
        fast->siteOverrunTurn = m_fast->siteOverrunTurn;
        fast->siteLocalFriendlyCap = m_fast->siteLocalFriendlyCap;
        fast->siteCompWave0MassCap = m_fast->siteCompWave0MassCap;
        fast->siteOtherFrontMassCap = m_fast->siteOtherFrontMassCap;
        fast->siteOverrunEnemies = m_fast->siteOverrunEnemies;
        fast->enemyLocalFriendlyCap = m_fast->enemyLocalFriendlyCap;
        fast->enemyReachableFriendlyCap = m_fast->enemyReachableFriendlyCap;
        fast->enemyLocalEnemyCap = m_fast->enemyLocalEnemyCap;
        fast->frontHasOvermatchMask = m_fast->frontHasOvermatchMask;
        fast->siteBuildsOnlyAir = m_fast->siteBuildsOnlyAir;
        fast->siteMinArrival = m_fast->siteMinArrival;
        fast->siteMinCaptureArrival = m_fast->siteMinCaptureArrival;
        fast->tmplAntiAirCapable = m_fast->tmplAntiAirCapable;
        fast->tmplAntiSubCapable = m_fast->tmplAntiSubCapable;
        fast->sortedDirectEnemyCaps = m_fast->sortedDirectEnemyCaps;
        fast->sortedNavalDirectEnemyCaps = m_fast->sortedNavalDirectEnemyCaps;
        fast->groundEnemyStrikersByTmpl = m_fast->groundEnemyStrikersByTmpl;
        fast->liveGroundMobileEnemies = m_fast->liveGroundMobileEnemies;
        fast->liveGroundMobileMask = m_fast->liveGroundMobileMask;
        fast->liveGroundAheadByTmpl = m_fast->liveGroundAheadByTmpl;
        fast->screenThreatBySiteEnemy = m_fast->screenThreatBySiteEnemy;
        fast->indirectZoneTargets = m_fast->indirectZoneTargets;
        fast->transportBySiteTmpl = m_fast->transportBySiteTmpl;
        fast->liveTransportClaimTurns = m_fast->liveTransportClaimTurns;
        fast->liveCapperWalkFloor = m_fast->liveCapperWalkFloor;
        fast->ownSiteCapperWalkFloorBase = m_fast->ownSiteCapperWalkFloorBase;
        fast->waitingTransportBySiteCapTmpl = m_fast->waitingTransportBySiteCapTmpl;
        fast->boughtTransportBySiteCapTmpl = m_fast->boughtTransportBySiteCapTmpl;
        fast->waitingTransportCombatBySiteTmpl = m_fast->waitingTransportCombatBySiteTmpl;
        fast->boughtTransportCombatBySiteTmpl = m_fast->boughtTransportCombatBySiteTmpl;
        fast->totalWaitingLiveTransportSlots = m_fast->totalWaitingLiveTransportSlots;
        fast->totalWaitingLiveCombatTransportSlots = m_fast->totalWaitingLiveCombatTransportSlots;
        fast->totalLiveIdleCombatTransportCount = m_fast->totalLiveIdleCombatTransportCount;
        fast->tileToProp = m_fast->tileToProp;
        fast->tileToNonOwnSite = m_fast->tileToNonOwnSite;
        fast->siteCaptureSurplusByIdx = m_fast->siteCaptureSurplusByIdx;
        fast->propStreamHorizon = m_fast->propStreamHorizon;
        fast->propStreamByTurn = m_fast->propStreamByTurn;
        fast->propFerryStreamHorizon = m_fast->propFerryStreamHorizon;
        fast->propFerryStreamByTurn = m_fast->propFerryStreamByTurn;
        fast->baseEnemyCoverage = m_fast->baseEnemyCoverage;
        fast->baseEnemyCoverageBits = m_fast->baseEnemyCoverageBits;
        fast->dynSiteTmplCombat = m_fast->dynSiteTmplCombat;
        fast->ownCovRelevantEnemiesByWave = m_fast->ownCovRelevantEnemiesByWave;
        fast->ownStopRelevantEnemiesByWave = m_fast->ownStopRelevantEnemiesByWave;
        out.m_fast = std::move(fast);
        out.m_marginalCacheMutex = nullptr;
        return out;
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

    MilliFunds UnifiedProductionModel::ownStrategicCaptureLoss(TilePoint ownTile, std::int32_t horizon) const
    {
        const auto it = m_input.ownStrategicLoss.find({ownTile.x, ownTile.y});
        if (it == m_input.ownStrategicLoss.end() || it->second <= 0 || horizon <= 1)
            return 0;
        return (it->second * std::max<std::int32_t>(1, horizon - 1)) / std::max<std::int32_t>(1, horizon);
    }

    MilliFunds UnifiedProductionModel::enemyCaptureInterruptStrategicValue(TilePoint tile, std::int32_t delayTurns,
                                               std::int32_t horizon) const
    {
        if (!valid() || delayTurns <= 0 || horizon <= 0)
            return 0;
        const std::int32_t clampedDelay = std::min(delayTurns, horizon);
        if (const auto it = m_input.ownStrategicLoss.find({tile.x, tile.y});
            it != m_input.ownStrategicLoss.end() && it->second > 0)
        {
            return (it->second * clampedDelay) / horizon;
        }
        const MilliFunds fullBonus = combatBonusCaptureValue(tile, 0, horizon) +
            siteCaptureProductionSurplus(tile, 0, horizon);
        if (fullBonus <= 0)
            return 0;
        return (fullBonus * clampedDelay) / horizon;
    }

    ProductionPlan UnifiedProductionModel::planBuilds(std::span<const TilePoint> openFriendlySites,
                          MilliFunds spendableFunds,
                          std::span<const std::int32_t> claimedTurnOverride) const
    {
        ProductionPlan result;
        result.remainingFunds = std::max<MilliFunds>(0, spendableFunds);
        if (!valid() || m_input.templates.empty())
            return result;

        std::vector<int> openSiteIndices;
        openSiteIndices.reserve(openFriendlySites.size());
        for (const TilePoint t : openFriendlySites)
        {
            const int idx = findSiteIndex(t, OwnerSign::Ours);
            if (idx >= 0 && std::ranges::find(openSiteIndices, idx) == openSiteIndices.end())
                openSiteIndices.push_back(idx);
        }

        const bool canCacheExact = m_fast && claimedTurnOverride.empty();
        bool exhaustive = false;
        if (!openSiteIndices.empty() && spendableFunds > 0)
        {
            // Sort open sites by fastest combat/capture arrival, breaking ties in favor of ground sites over air-only sites.
            // When combat-ferry transports exist, visit their sites first so newly opened slots are visible to land factories.
            if (m_fast && m_fast->anyCombatTransportTemplate)
            {
                const auto siteBuildsCombatTransport = [&](int si) -> bool {
                    for (const int ti : m_input.sites[static_cast<std::size_t>(si)].buildableTemplateIndices)
                    {
                        if (ti >= 0 && static_cast<std::size_t>(ti) < m_fast->tmplCarriesCombat.size() &&
                            m_fast->tmplCarriesCombat[static_cast<std::size_t>(ti)] != 0)
                        {
                            return true;
                        }
                    }
                    return false;
                };
                std::ranges::sort(openSiteIndices, [&](int a, int b) {
                    return std::tuple{!siteBuildsCombatTransport(a), siteMinArrival(a), siteBuildsOnlyAir(a), a} <
                        std::tuple{!siteBuildsCombatTransport(b), siteMinArrival(b), siteBuildsOnlyAir(b), b};
                });
            }
            else
            {
                std::ranges::sort(openSiteIndices, [&](int a, int b) {
                    return std::tuple{siteMinArrival(a), siteBuildsOnlyAir(a), a} <
                        std::tuple{siteMinArrival(b), siteBuildsOnlyAir(b), b};
                });
            }
            exhaustive = openSiteIndices.size() <= UNIFIED_PROD_EXHAUSTIVE_SITE_LIMIT &&
                affordableSearchFits(openSiteIndices, spendableFunds);
            // Shared read-lock fast path eliminates multi-thread contention on repeated open-site cache hits.
            if (canCacheExact && m_marginalCacheMutex)
            {
                if (openSiteIndices.size() <= UNIFIED_PROD_EXACT_SITE_LIMIT)
                {
                    ExactSubsetPlanKey key;
                    key.funds = spendableFunds;
                    key.count = static_cast<std::uint8_t>(openSiteIndices.size());
                    for (std::size_t i = 0; i < openSiteIndices.size(); ++i)
                        key.sites[i] = openSiteIndices[i];
                    std::shared_lock<std::shared_mutex> readLock(*m_marginalCacheMutex);
                    if (const auto it = m_fast->exactSubsetPlanCache.find(key); it != m_fast->exactSubsetPlanCache.end())
                    {
                        if (exhaustive ? it->second.hasExh : it->second.hasPareto)
                            return exhaustive ? it->second.exhPlan : it->second.paretoPlan;
                    }
                }
                else if (openSiteIndices.size() <= PROD_BIG_PLAN_CACHE_MAX_SITES)
                {
                    BigOpenPlanKey bKey;
                    bKey.funds = spendableFunds;
                    bKey.count = static_cast<std::uint8_t>(openSiteIndices.size());
                    for (std::size_t i = 0; i < openSiteIndices.size(); ++i)
                        bKey.sites[i] = openSiteIndices[i];
                    std::shared_lock<std::shared_mutex> readLock(*m_marginalCacheMutex);
                    if (const auto it = m_fast->bigOpenSitePlanCache.find(bKey); it != m_fast->bigOpenSitePlanCache.end())
                        return it->second;
                }
            }
        }

        std::unique_lock<std::shared_mutex> cacheLock;
        if (m_marginalCacheMutex)
            cacheLock = std::unique_lock<std::shared_mutex>(*m_marginalCacheMutex);
        const bool profOn = m_fast && m_fast->prof.enabled;
        if (profOn)
            ++m_fast->prof.planCalls;
        FastCache::ScopedTimer planTimer(profOn, m_fast ? &m_fast->prof.planNs : nullptr);

        std::vector<int> allOwnSiteIndices;
        for (int i = 0; i < static_cast<int>(m_input.sites.size()); ++i)
        {
            if (m_input.sites[static_cast<std::size_t>(i)].owner == OwnerSign::Ours)
                allOwnSiteIndices.push_back(i);
        }

        if (!openSiteIndices.empty() && spendableFunds > 0 && canCacheExact)
        {
            if (openSiteIndices.size() <= UNIFIED_PROD_EXACT_SITE_LIMIT)
            {
                ExactSubsetPlanKey key;
                key.funds = spendableFunds;
                key.count = static_cast<std::uint8_t>(openSiteIndices.size());
                for (std::size_t i = 0; i < openSiteIndices.size(); ++i)
                    key.sites[i] = openSiteIndices[i];
                if (const auto it = m_fast->exactSubsetPlanCache.find(key); it != m_fast->exactSubsetPlanCache.end())
                {
                    if (exhaustive ? it->second.hasExh : it->second.hasPareto)
                    {
                        if (profOn)
                            ++m_fast->prof.submaskHits;
                        return exhaustive ? it->second.exhPlan : it->second.paretoPlan;
                    }
                }
            }
            else if (openSiteIndices.size() <= PROD_BIG_PLAN_CACHE_MAX_SITES)
            {
                BigOpenPlanKey bKey;
                bKey.funds = spendableFunds;
                bKey.count = static_cast<std::uint8_t>(openSiteIndices.size());
                for (std::size_t i = 0; i < openSiteIndices.size(); ++i)
                    bKey.sites[i] = openSiteIndices[i];
                if (const auto it = m_fast->bigOpenSitePlanCache.find(bKey); it != m_fast->bigOpenSitePlanCache.end())
                {
                    if (profOn)
                        ++m_fast->prof.submaskHits;
                    return it->second;
                }
            }
        }

        const std::vector<std::int32_t> baseClaimed = buildClaimedTurns(claimedTurnOverride);
        const std::vector<double> baseCoverage = buildInitialCoverage();

        MilliFunds saveOnlyTomorrow = evaluateTomorrowBest(
            allOwnSiteIndices,
            std::max<MilliFunds>(0, spendableFunds + scheduledIncomeForWave(1, baseClaimed) - m_input.nextTurnRepairBill),
            baseCoverage, baseClaimed, m_input.friendlyDirectCapital, effectiveDirectVehicles(),
            m_input.friendlyCombatUnitCount, initialScreens(), m_input.friendlyIndirectCount,
            m_input.friendlyCapperCount, -1, 1, {}, std::nullopt, claimedTurnOverride.empty(),
            m_fast ? m_fast->totalWaitingLiveCombatTransportSlots : 0);
        result.saveOnlyValue = saveOnlyTomorrow;
        result.tomorrowUtility = saveOnlyTomorrow;
        result.totalValue = saveOnlyTomorrow;
        result.choseSave = true;

        if (openSiteIndices.empty() || spendableFunds <= 0)
            return result;

        if (exhaustive || openSiteIndices.size() <= UNIFIED_PROD_EXACT_SITE_LIMIT)
        {
            searchExactToday(openSiteIndices, allOwnSiteIndices, spendableFunds, baseCoverage, baseClaimed,
                             result, exhaustive, canCacheExact);
        }
        else
        {
            searchGreedyWithBigAlternatives(
                openSiteIndices, allOwnSiteIndices, spendableFunds, baseCoverage, baseClaimed, result,
                claimedTurnOverride.empty());
        }

        result.choseSave = result.orders.empty() && result.saveOnlyValue > 0;
        if (canCacheExact && openSiteIndices.size() > UNIFIED_PROD_EXACT_SITE_LIMIT &&
            openSiteIndices.size() <= PROD_BIG_PLAN_CACHE_MAX_SITES)
        {
            BigOpenPlanKey bKey;
            bKey.funds = spendableFunds;
            bKey.count = static_cast<std::uint8_t>(openSiteIndices.size());
            for (std::size_t i = 0; i < openSiteIndices.size(); ++i)
                bKey.sites[i] = openSiteIndices[i];
            m_fast->bigOpenSitePlanCache.emplace(bKey, result);
        }
        return result;
    }

    void UnifiedProductionModel::carryPurchasesForward(ProductionModelInput & next, const ProductionPlan & plan) const
    {
        std::unique_lock<std::shared_mutex> cacheLock;
        if (m_marginalCacheMutex)
            cacheLock = std::unique_lock<std::shared_mutex>(*m_marginalCacheMutex);
        auto state = initialProductionState(plan.remainingFunds + plan.spentFunds, buildInitialCoverage(), buildClaimedTurns({}));
        const bool hadLiveCombatUnits = !next.friendlyCombatUnits.empty();
        for (const auto & order : plan.orders)
        {
            const int site = findSiteIndex(order.tile, OwnerSign::Ours);
            const auto sc = quotePurchase(site, order.templateIndex, 0, state, true);
            advancePurchase(state, sc, site);
            const auto & boughtTmpl = m_input.templates[order.templateIndex];
            if (boughtTmpl.hasWeapons)
            {
                next.totalFriendlyCombatCapital += sc.survivingCapital;
                if (hadLiveCombatUnits && sc.survivingCapital > 0 && !boughtTmpl.bypassesGroundDefense &&
                    (boughtTmpl.unitType & GameEnums::UnitType_Naval) == 0)
                {
                    next.friendlyCombatUnits.push_back(ProductionFriendlyCombatUnit{
                        .tile = order.tile,
                        .gridId = boughtTmpl.gridId,
                        .movementPoints = boughtTmpl.movementPoints,
                        .minRange = std::max<std::int32_t>(1, boughtTmpl.minRange),
                        .maxRange = std::max<std::int32_t>(1, boughtTmpl.maxRange),
                        .canMoveAndFire = boughtTmpl.canMoveAndFire,
                        .canCapture = boughtTmpl.canCapture,
                        .bypassesGroundDefense = false,
                        .unitType = boughtTmpl.unitType,
                        .liveCapital = sc.survivingCapital,
                        .replacementCost = boughtTmpl.cost,
                    });
                }
            }
        }
        next.friendlyDirectCapital = state.directCapital;
        next.friendlyDirectVehicleCount = state.directVehicles;
        next.friendlyCombatUnitCount = state.combatCount;
        next.friendlyScreenBodies = state.screens.additionalBodies;
        next.friendlyVehicleScreens = state.screens.assignedVehicles;
        next.friendlyIndirectCount = state.indirectCount;
        next.friendlyCapperCount = state.capperCount;
        next.friendlyAntiAirCapital = state.antiAirCapital;
        next.friendlyNavalDirectCapital = state.naval.directCapital;
        next.friendlyNavalDirectCount = state.naval.directCount;
        next.friendlyNavalIndirectCount = state.naval.indirectCount;
        next.friendlyAntiSubCapital = state.naval.antiSubCapital;
        next.friendlyStealthCapital = state.naval.stealthCapital;
        for (std::size_t i = 0; i < state.coverage.size(); ++i)
            next.enemies[i].initialFriendlyCoverage = state.coverage[i];
        for (std::size_t i = 0; i < state.claims.size(); ++i)
            next.properties[i].claimedTurn = state.claims[i];
        if (!next.fuelEndangeredUnits.empty())
        {
            std::vector<ProductionFuelEndangeredUnit> remaining;
            remaining.reserve(next.fuelEndangeredUnits.size());
            for (std::size_t ui = 0; ui < next.fuelEndangeredUnits.size(); ++ui)
            {
                if (state.rescuedFuelMask.test(ui))
                    continue;
                auto u = next.fuelEndangeredUnits[ui];
                if (u.crashDay > 1)
                {
                    --u.crashDay;
                    remaining.push_back(u);
                }
            }
            next.fuelEndangeredUnits = std::move(remaining);
        }
    }

    MilliFunds UnifiedProductionModel::marginalOpenSitesValue(std::span<const TilePoint> openFriendlySites,
                                  MilliFunds spendableFunds,
                                  std::span<const std::int32_t> claimedTurnOverride) const
    {
        if (openFriendlySites.empty() || spendableFunds <= 0 || !valid())
            return 0;
        const ProductionPlan plan = planBuilds(openFriendlySites, spendableFunds, claimedTurnOverride);
        return std::max<MilliFunds>(0, plan.totalValue - plan.saveOnlyValue);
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
        const auto sc = scoreSiteTemplate(
            siteIdx, templateIndex, 0, cov, claims, m_input.friendlyDirectCapital,
            effectiveDirectVehicles(), m_input.friendlyCombatUnitCount, initialScreens(),
            m_input.friendlyIndirectCount, m_input.friendlyCapperCount, nullptr, -1, {}, nullptr,
            m_fast ? m_fast->totalWaitingLiveCombatTransportSlots : 0);
        return unitCost + sc.utility;
    }

    MilliFunds UnifiedProductionModel::siteCaptureProductionSurplus(TilePoint siteTile, std::int32_t captureTurn,
                                        std::int32_t horizon) const
    {
        if (!valid() || captureTurn < 0 || captureTurn >= horizon - 1)
            return 0;
        int siteIdx = -1;
        if (m_fast && !m_fast->tileToNonOwnSite.empty() &&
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
                if (m_input.sites[static_cast<std::size_t>(i)].tile == siteTile &&
                    m_input.sites[static_cast<std::size_t>(i)].owner != OwnerSign::Ours)
                {
                    siteIdx = i;
                    break;
                }
            }
        }
        if (siteIdx < 0 || !m_fast || static_cast<std::size_t>(siteIdx) >= m_fast->siteCaptureSurplusByIdx.size())
            return 0;
        const MilliFunds surplus = m_fast->siteCaptureSurplusByIdx[static_cast<std::size_t>(siteIdx)];
        if (surplus <= 0)
            return 0;
        const std::int32_t activeProductionTurns = std::max<std::int32_t>(0, horizon - captureTurn - 1);
        return static_cast<MilliFunds>(
            (static_cast<__int128>(surplus) * activeProductionTurns) / std::max<std::int32_t>(1, horizon));
    }

    MilliFunds UnifiedProductionModel::combatBonusCaptureValue(TilePoint tile, std::int32_t ownTurn, std::int32_t horizon) const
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
        MilliFunds hqGain = 0;
        if (prop.hqEliminationValue > 0)
            hqGain = (prop.hqEliminationValue * remTurns) / std::max<std::int32_t>(1, horizon);
        const std::int32_t bonusPct =
            std::max<std::int32_t>(0, prop.offensiveBonus) +
            std::max<std::int32_t>(0, prop.defensiveBonus) +
            std::max<std::int32_t>(0, prop.powerChargeBonus) / 2;
        if (bonusPct <= 0)
            return hqGain;
        const MilliFunds futureArmyScale = m_input.nextTurnIncome * std::max<std::int32_t>(1, horizon / 2);
        const MilliFunds ourArmy = m_input.totalFriendlyCombatCapital + futureArmyScale;
        const MilliFunds ourGain = static_cast<MilliFunds>(std::llround(
            (static_cast<double>(ourArmy) * (static_cast<double>(bonusPct) / UNIFIED_PROD_PERCENT_SCALE)) *
            (static_cast<double>(remTurns) / static_cast<double>(std::max<std::int32_t>(1, horizon)))));
        MilliFunds enemySwing = 0;
        if (prop.owner == OwnerSign::Enemy)
        {
            const MilliFunds enemyArmy = m_input.totalEnemyCombatCapital + futureArmyScale;
            enemySwing = static_cast<MilliFunds>(std::llround(
                (static_cast<double>(enemyArmy) * (static_cast<double>(bonusPct) / UNIFIED_PROD_PERCENT_SCALE)) *
                (static_cast<double>(remTurns) / static_cast<double>(std::max<std::int32_t>(1, horizon)))));
        }
        return hqGain + ourGain + enemySwing;
    }

    std::vector<std::pair<TilePoint, OwnerSign>> UnifiedProductionModel::strategicCaptureTiles() const
    {
        std::vector<std::pair<TilePoint, OwnerSign>> out;
        for (const auto & prop : m_input.properties)
        {
            const bool hasCombatBonus = prop.hqEliminationValue > 0 ||
                prop.offensiveBonus > 0 || prop.defensiveBonus > 0 || prop.powerChargeBonus > 0;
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

    MilliFunds UnifiedProductionModel::templateCostFor(int siteIdx, int tmplIdx, std::int32_t spawnTurn) const
    {
        if (tmplIdx < 0 || static_cast<std::size_t>(tmplIdx) >= m_input.templates.size())
            return 0;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        if (siteIdx >= 0 && static_cast<std::size_t>(siteIdx) < m_input.sites.size())
        {
            const auto & site = m_input.sites[static_cast<std::size_t>(siteIdx)];
            const auto & costVec = (spawnTurn > 0 && !site.buildableTemplateFutureCosts.empty())
                ? site.buildableTemplateFutureCosts
                : site.buildableTemplateCosts;
            if (costVec.size() == site.buildableTemplateIndices.size())
            {
                for (std::size_t bi = 0; bi < site.buildableTemplateIndices.size(); ++bi)
                {
                    if (site.buildableTemplateIndices[bi] == tmplIdx && costVec[bi] > 0)
                        return costVec[bi];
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

    bool UnifiedProductionModel::tileEnterable(const MobilityCostGrid & grid, TilePoint t)
    {
        return grid.tileEnterable(t.x, t.y);
    }

    // Exact turn-stepped Dijkstra matching pathfindingsystem.cpp:183 (unused MP cannot carry across turn boundaries).
    std::vector<std::int32_t> buildTurnSteppedTurns(const MobilityCostGrid & grid, TilePoint origin, std::int32_t mp)
    {
        const int w = grid.width();
        const int h = grid.height();
        const std::size_t n = static_cast<std::size_t>(std::max(0, w)) * static_cast<std::size_t>(std::max(0, h));
        std::vector<std::int32_t> turnsOut(n, UNIFIED_PROD_UNREACHABLE_TURNS);
        if (n == 0 || mp <= 0 || !grid.onGrid(origin.x, origin.y))
            return turnsOut;
        if (grid.maxEdgeCost() <= 1)
        {
            const std::vector<std::int32_t> dist = computeForwardDistances(grid, origin);
            for (std::size_t i = 0; i < n && i < dist.size(); ++i)
            {
                if (dist[i] < std::numeric_limits<std::int32_t>::max())
                    turnsOut[i] = dist[i] == 0 ? 0 : (dist[i] + mp - 1) / mp;
            }
            return turnsOut;
        }
        constexpr std::int32_t INF_STATE = std::numeric_limits<std::int32_t>::max();
        std::vector<std::int32_t> bestState(n, INF_STATE);
        using QNode = std::pair<std::int32_t, std::int32_t>;
        constexpr auto qCmp = [](const QNode & a, const QNode & b) { return a.first > b.first; };
        std::vector<QNode> heap;
        heap.reserve(n / 2 + 1);
        const std::int32_t startIdx = origin.y * w + origin.x;
        bestState[static_cast<std::size_t>(startIdx)] = 0;
        heap.emplace_back(0, startIdx);
        while (!heap.empty())
        {
            std::pop_heap(heap.begin(), heap.end(), qCmp);
            const auto [curState, curIdx] = heap.back();
            heap.pop_back();
            if (curState > bestState[static_cast<std::size_t>(curIdx)])
                continue;
            const int cx = curIdx % w;
            const int cy = curIdx / w;
            const std::int32_t curTurns = curState == 0 ? 0 : (curState - 1) / mp;
            const std::int32_t curUsed = curState == 0 ? 0 : (curState - curTurns * mp);
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const int nx = cx + step.dx;
                const int ny = cy + step.dy;
                if (nx < 0 || ny < 0 || nx >= w || ny >= h)
                    continue;
                const std::size_t nextIdx = static_cast<std::size_t>(ny * w + nx);
                const std::int32_t edgeCost = grid.uncheckedCost(nextIdx, dir);
                if (edgeCost == IMPASSABLE_COST || edgeCost > mp)
                    continue;
                const std::int32_t nextState = (curUsed + edgeCost <= mp)
                    ? (curTurns * mp + curUsed + edgeCost)
                    : ((curTurns + 1) * mp + edgeCost);
                if (nextState < bestState[nextIdx])
                {
                    bestState[nextIdx] = nextState;
                    heap.emplace_back(nextState, static_cast<std::int32_t>(nextIdx));
                    std::push_heap(heap.begin(), heap.end(), qCmp);
                }
            }
        }
        for (std::size_t i = 0; i < n; ++i)
        {
            if (bestState[i] != INF_STATE)
                turnsOut[i] = bestState[i] == 0 ? 0 : (bestState[i] + mp - 1) / mp;
        }
        return turnsOut;
    }

    // Reversing a path's edge sequence preserves the minimum number of <= mp turn bins identically.
    std::vector<std::int32_t> buildReverseTurnSteppedTurns(const MobilityCostGrid & grid,
                                                           std::span<const TilePoint> targets,
                                                           std::int32_t minRange, std::int32_t maxRange,
                                                           std::int32_t mp)
    {
        const int w = grid.width();
        const int h = grid.height();
        const std::size_t n = static_cast<std::size_t>(std::max(0, w)) * static_cast<std::size_t>(std::max(0, h));
        std::vector<std::int32_t> turnsOut(n, UNIFIED_PROD_UNREACHABLE_TURNS);
        if (n == 0 || mp <= 0 || targets.empty())
            return turnsOut;
        if (grid.maxEdgeCost() <= 1)
        {
            const std::vector<std::int32_t> dist = computeReverseDistances(grid, targets, minRange, maxRange);
            for (std::size_t i = 0; i < n && i < dist.size(); ++i)
            {
                if (dist[i] < std::numeric_limits<std::int32_t>::max())
                    turnsOut[i] = dist[i] == 0 ? 0 : (dist[i] + mp - 1) / mp;
            }
            return turnsOut;
        }
        constexpr std::int32_t INF_STATE = std::numeric_limits<std::int32_t>::max();
        std::vector<std::int32_t> bestState(n, INF_STATE);
        using QNode = std::pair<std::int32_t, std::int32_t>;
        constexpr auto qCmp = [](const QNode & a, const QNode & b) { return a.first > b.first; };
        std::vector<QNode> heap;
        heap.reserve(n / 2 + 1);
        const auto seedCell = [&](int x, int y) {
            const std::int32_t idx = y * w + x;
            if (bestState[static_cast<std::size_t>(idx)] > 0)
            {
                bestState[static_cast<std::size_t>(idx)] = 0;
                heap.emplace_back(0, idx);
                std::push_heap(heap.begin(), heap.end(), qCmp);
            }
        };
        for (const TilePoint t : targets)
        {
            if (!grid.onGrid(t.x, t.y))
                continue;
            if (minRange == 0)
                seedCell(t.x, t.y);
            if (maxRange >= 1)
            {
                const int x0 = std::max(0, t.x - maxRange);
                const int x1 = std::min(w - 1, t.x + maxRange);
                const int y0 = std::max(0, t.y - maxRange);
                const int y1 = std::min(h - 1, t.y + maxRange);
                for (int y = y0; y <= y1; ++y)
                {
                    for (int x = x0; x <= x1; ++x)
                    {
                        const int d = std::abs(x - t.x) + std::abs(y - t.y);
                        if (d < minRange || d > maxRange || !grid.tileEnterable(x, y))
                            continue;
                        seedCell(x, y);
                    }
                }
            }
        }
        while (!heap.empty())
        {
            std::pop_heap(heap.begin(), heap.end(), qCmp);
            const auto [curState, curIdx] = heap.back();
            heap.pop_back();
            if (curState > bestState[static_cast<std::size_t>(curIdx)])
                continue;
            const int cx = curIdx % w;
            const int cy = curIdx / w;
            const std::int32_t curTurns = curState == 0 ? 0 : (curState - 1) / mp;
            const std::int32_t curUsed = curState == 0 ? 0 : (curState - curTurns * mp);
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
            {
                const StepVector step = entryStep(dir);
                const int px = cx - step.dx;
                const int py = cy - step.dy;
                if (px < 0 || py < 0 || px >= w || py >= h)
                    continue;
                const std::int32_t edgeCost = grid.uncheckedCost(static_cast<std::size_t>(curIdx), dir);
                if (edgeCost == IMPASSABLE_COST || edgeCost > mp)
                    continue;
                const std::size_t prevIdx = static_cast<std::size_t>(py * w + px);
                const std::int32_t nextState = (curUsed + edgeCost <= mp)
                    ? (curTurns * mp + curUsed + edgeCost)
                    : ((curTurns + 1) * mp + edgeCost);
                if (nextState < bestState[prevIdx])
                {
                    bestState[prevIdx] = nextState;
                    heap.emplace_back(nextState, static_cast<std::int32_t>(prevIdx));
                    std::push_heap(heap.begin(), heap.end(), qCmp);
                }
            }
        }
        for (std::size_t i = 0; i < n; ++i)
        {
            if (bestState[i] != INF_STATE)
                turnsOut[i] = bestState[i] == 0 ? 0 : (bestState[i] + mp - 1) / mp;
        }
        return turnsOut;
    }

    std::vector<std::int32_t> UnifiedProductionModel::buildReverseDistances(int gridId, std::span<const TilePoint> targets,
                                                std::int32_t minRange, std::int32_t maxRange) const
    {
        if (gridId < 0 || gridId >= static_cast<int>(m_input.grids.size()) || targets.empty())
        {
            const std::size_t cells =
                static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
            return std::vector<std::int32_t>(cells, std::numeric_limits<std::int32_t>::max());
        }
        return computeReverseDistances(m_input.grids[static_cast<std::size_t>(gridId)], targets, minRange, maxRange);
    }

    std::vector<std::int32_t> UnifiedProductionModel::buildReverseTurnSteppedTurns(
        int gridId, std::span<const TilePoint> targets, std::int32_t minRange, std::int32_t maxRange,
        std::int32_t movementPoints) const
    {
        if (gridId < 0 || gridId >= static_cast<int>(m_input.grids.size()) || targets.empty() || movementPoints <= 0)
        {
            const std::size_t cells =
                static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
            return std::vector<std::int32_t>(cells, UNIFIED_PROD_UNREACHABLE_TURNS);
        }
        return Coordinator::buildReverseTurnSteppedTurns(
            m_input.grids[static_cast<std::size_t>(gridId)], targets, minRange, maxRange, movementPoints);
    }

    std::vector<std::int32_t> UnifiedProductionModel::buildForwardDistances(int gridId, TilePoint origin) const
    {
        if (gridId < 0 || gridId >= static_cast<int>(m_input.grids.size()))
        {
            const std::size_t cells =
                static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
            return std::vector<std::int32_t>(cells, std::numeric_limits<std::int32_t>::max());
        }
        return computeForwardDistances(m_input.grids[static_cast<std::size_t>(gridId)], origin);
    }

    const std::vector<std::int32_t> * UnifiedProductionModel::getTileForward(int gridId, TilePoint origin) const
    {
        if (!m_fast || gridId < 0 || gridId >= static_cast<int>(m_input.grids.size()) || origin == INVALID_TILE)
            return nullptr;
        const ProdTileKey key{gridId, origin.x, origin.y};
        auto & tfc = m_fast->sc->tileForwardCost;
        if (const auto it = tfc.find(key); it != tfc.end())
            return &it->second;
        if (m_fast->isParallelWorker)
        {
            auto & wMap = m_fast->workerTileForwardCost;
            auto wit = wMap.find(key);
            if (wit == wMap.end())
                wit = wMap.emplace(key, buildForwardDistances(gridId, origin)).first;
            return &wit->second;
        }
        auto it = tfc.emplace(key, buildForwardDistances(gridId, origin)).first;
        return &it->second;
    }

    const std::vector<std::int32_t> * UnifiedProductionModel::getSiteForward(int gridId, int siteIdx) const
    {
        if (!m_fast || gridId < 0 || gridId >= static_cast<int>(m_input.grids.size()) ||
            siteIdx < 0 || siteIdx >= static_cast<int>(m_input.sites.size()))
            return nullptr;
        if (m_fast->isParallelWorker)
        {
            const auto & gridTable = m_fast->sc->siteForwardByGrid[static_cast<std::size_t>(gridId)];
            if (static_cast<std::size_t>(siteIdx) < gridTable.size() &&
                !gridTable[static_cast<std::size_t>(siteIdx)].empty())
            {
                return &gridTable[static_cast<std::size_t>(siteIdx)];
            }
            return getTileForward(gridId, m_input.sites[static_cast<std::size_t>(siteIdx)].tile);
        }
        auto & gridTable = m_fast->sc->siteForwardByGrid[static_cast<std::size_t>(gridId)];
        if (gridTable.empty())
            gridTable.resize(m_input.sites.size());
        auto & vec = gridTable[static_cast<std::size_t>(siteIdx)];
        if (vec.empty())
        {
            const std::vector<std::int32_t> * cached = getTileForward(gridId, m_input.sites[static_cast<std::size_t>(siteIdx)].tile);
            if (cached != nullptr)
                vec = *cached;
        }
        return vec.empty() ? nullptr : &vec;
    }

    const std::vector<std::int32_t> * UnifiedProductionModel::getTurnSteppedTurns(
        int gridId, TilePoint origin, std::int32_t movementPoints) const
    {
        if (!m_fast || movementPoints <= 0 || gridId < 0 || gridId >= static_cast<int>(m_input.grids.size()))
            return nullptr;
        const auto & grid = m_input.grids[static_cast<std::size_t>(gridId)];
        if (!grid.onGrid(origin.x, origin.y))
            return nullptr;
        const TurnSteppedKey tsKey{gridId, origin.x, origin.y, movementPoints};
        auto & tsMap = m_fast->sc->turnSteppedTurns;
        if (const auto it = tsMap.find(tsKey); it != tsMap.end())
            return &it->second;
        if (m_fast->isParallelWorker)
        {
            auto & wMap = m_fast->workerTurnSteppedTurns;
            auto wit = wMap.find(tsKey);
            if (wit == wMap.end())
                wit = wMap.emplace(tsKey, buildTurnSteppedTurns(grid, origin, movementPoints)).first;
            return &wit->second;
        }
        auto it = tsMap.emplace(tsKey, buildTurnSteppedTurns(grid, origin, movementPoints)).first;
        return &it->second;
    }

    std::int32_t UnifiedProductionModel::exactMoveTurns(
        int gridId, TilePoint origin, std::size_t destCell, std::int32_t movementPoints,
        const std::vector<std::int32_t> * linearFwd) const
    {
        if (movementPoints <= 0 || gridId < 0 || gridId >= static_cast<int>(m_input.grids.size()) ||
            origin == INVALID_TILE)
        {
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        }
        const auto & grid = m_input.grids[static_cast<std::size_t>(gridId)];
        if (grid.maxEdgeCost() > 1)
        {
            const auto * ts = getTurnSteppedTurns(gridId, origin, movementPoints);
            return (ts != nullptr && destCell < ts->size()) ? (*ts)[destCell] : UNIFIED_PROD_UNREACHABLE_TURNS;
        }
        const auto * fwd = linearFwd != nullptr ? linearFwd : getTileForward(gridId, origin);
        if (fwd == nullptr || destCell >= fwd->size() || (*fwd)[destCell] >= std::numeric_limits<std::int32_t>::max())
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const std::int32_t c = (*fwd)[destCell];
        return c == 0 ? 0 : (c + movementPoints - 1) / movementPoints;
    }

    std::int32_t UnifiedProductionModel::exactMoveTurnsToRing(
        int gridId, TilePoint origin, TilePoint target, std::int32_t minRange, std::int32_t maxRange,
        std::int32_t movementPoints, const ProductionUnitTemplate * optSpatialTmpl,
        const std::vector<std::int32_t> * linearFwd) const
    {
        if (movementPoints <= 0 || gridId < 0 || gridId >= static_cast<int>(m_input.grids.size()) ||
            origin == INVALID_TILE || target == INVALID_TILE)
        {
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        }
        const bool hasSpatial = optSpatialTmpl != nullptr && !optSpatialTmpl->tileMaxRange.empty();
        const std::int32_t minR = std::max<std::int32_t>(0, minRange);
        const std::int32_t maxR = std::max(minR, maxRange);
        const std::int32_t scanMaxR = hasSpatial ? std::max(maxR, optSpatialTmpl->maxPossibleRange) : maxR;
        const int x0 = std::max(0, target.x - scanMaxR);
        const int x1 = std::min(m_input.width - 1, target.x + scanMaxR);
        const int y0 = std::max(0, target.y - scanMaxR);
        const int y1 = std::min(m_input.height - 1, target.y + scanMaxR);
        const auto & grid = m_input.grids[static_cast<std::size_t>(gridId)];
        if (grid.maxEdgeCost() > 1)
        {
            const auto * ts = getTurnSteppedTurns(gridId, origin, movementPoints);
            if (ts == nullptr || ts->empty())
                return UNIFIED_PROD_UNREACHABLE_TURNS;
            std::int32_t bestT = UNIFIED_PROD_UNREACHABLE_TURNS;
            for (int y = y0; y <= y1; ++y)
            {
                for (int x = x0; x <= x1; ++x)
                {
                    const int d = manhattanDistance({x, y}, target);
                    const auto [sqMinR, sqMaxR] = hasSpatial
                        ? templateRangeAt(*optSpatialTmpl, {x, y}) : std::pair{minR, maxR};
                    if (d < sqMinR || d > sqMaxR)
                        continue;
                    const std::size_t idx =
                        static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) +
                        static_cast<std::size_t>(x);
                    if (idx < ts->size() && (*ts)[idx] < bestT)
                        bestT = (*ts)[idx];
                }
            }
            return bestT;
        }
        const auto * fwd = linearFwd != nullptr ? linearFwd : getTileForward(gridId, origin);
        if (fwd == nullptr || fwd->empty())
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        std::int32_t bestC = std::numeric_limits<std::int32_t>::max();
        for (int y = y0; y <= y1; ++y)
        {
            for (int x = x0; x <= x1; ++x)
            {
                const int d = manhattanDistance({x, y}, target);
                const auto [sqMinR, sqMaxR] = hasSpatial
                    ? templateRangeAt(*optSpatialTmpl, {x, y}) : std::pair{minR, maxR};
                if (d < sqMinR || d > sqMaxR)
                    continue;
                const std::size_t idx =
                    static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) +
                    static_cast<std::size_t>(x);
                if (idx < fwd->size() && (*fwd)[idx] < bestC)
                    bestC = (*fwd)[idx];
            }
        }
        if (bestC == std::numeric_limits<std::int32_t>::max())
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        return bestC == 0 ? 0 : (bestC + movementPoints - 1) / movementPoints;
    }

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
        if (stKey < sc.siteTmplPrecomputed.size())
            sc.siteTmplPrecomputed[stKey] = 1;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        const std::size_t gridCount = m_input.grids.size();
        const int effGrid = (tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(gridCount))
            ? tmpl.gridId : (!m_input.grids.empty() ? 0 : -1);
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
                        if (idx < effFwd->size() && (*effFwd)[idx] < bestC)
                        {
                            bestC = (*effFwd)[idx];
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
            const TilePoint siteTile = m_input.sites[static_cast<std::size_t>(siteIdx)].tile;
            const bool hasLiveAirEnemy = m_fast->hasLiveAirEnemy;
            std::vector<std::uint8_t> covMark(enemyCount, 0);
            for (std::size_t ei = 0; ei < enemyCount; ++ei)
            {
                const auto & enemy = m_input.enemies[ei];
                if (enemy.hp <= 0.0 || enemy.replacementCost <= 0)
                    continue;
                const double baseDmg = ei < tmpl.baseDamageVsEnemy.size() ? tmpl.baseDamageVsEnemy[ei] : -1.0;
                const double retDmg = ei < tmpl.returnDamageFromEnemy.size() ? tmpl.returnDamageFromEnemy[ei] : 0.0;
                const double enemyStrike = (ei < tmpl.enemyFirstStrikeVsMe.size() && enemyCanStrikeTemplate(tmpl, ei, enemy))
                    ? tmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                const double ourCounter = ei < tmpl.counterDamageWhenStruck.size() ? tmpl.counterDamageWhenStruck[ei] : 0.0;
                const std::int32_t mt = sc.siteToEnemyMoveTurns[flatBase + ei];
                if (enemy.tile != INVALID_TILE && baseDmg > 0.0 && mt < UNIFIED_PROD_UNREACHABLE_TURNS)
                {
                    const TilePoint firstSq = sc.siteToEnemyBestSq[flatBase + ei];
                    const std::int32_t minSetup = (!tmpl.canMoveAndFire && mt > 0) ? 1 : 0;
                    const bool fasterFlank = enemy.canMoveAndFire && enemy.movementPoints > tmpl.movementPoints &&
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
                    const bool fasterFleeing = enemy.movementPoints > tmpl.movementPoints && retDmg <= 0.0;
                    const bool specAir = enemy.isProjected && enemy.bypassesGroundScreen && !hasLiveAirEnemy;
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
                    meta.targetableEnemies.push_back(FastCache::TargetableEnemyEntry{
                        static_cast<int>(ei), mt, minSetup, enemy.spawnDelayTurns + 1, firstSq,
                        baseDmg, retDmg, enemyStrike, ourCounter, ambOff, ambLen, fasterFlank, openFieldMobile,
                        fasterFleeing, specAir, indRet});
                    meta.stopRelevantEnemies.push_back(ei);
                    meta.maxFrontSlots = std::max(meta.maxFrontSlots, enemy.directAttackSlots);
                    covMark[ei] = 1;
                }
                if (enemyStrike > 0.0)
                {
                    const bool hasEnemyPos = enemy.tile != INVALID_TILE;
                    const std::int32_t eReachTurns = hasEnemyPos ? mt : 1;
                    if (!hasEnemyPos || eReachTurns < UNIFIED_PROD_UNREACHABLE_TURNS)
                    {
                        const std::int32_t enemyTurnsToUs = hasEnemyPos
                            ? enemyAttackTurnsToTile(ei, siteTile)
                            : UNIFIED_PROD_UNREACHABLE_TURNS;
                        const double preNetTrade = modelFirstStrikeNetTrade(tmpl, enemy, baseDmg, retDmg, tmpl.minRange);
                        const bool needsEngageCheck = hasEnemyPos && tmpl.canMoveAndFire && enemy.canMoveAndFire &&
                            enemyTurnsToUs > eReachTurns;
                        meta.counterEnemies.push_back(FastCache::CounterEnemyEntry{
                            ei, eReachTurns, enemyTurnsToUs, enemyStrike, ourCounter, preNetTrade,
                            hasEnemyPos, !enemy.bypassesGroundScreen && enemy.maxRange <= 1, needsEngageCheck});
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
        {
            const std::vector<std::int32_t> * fwdPtr = exactFwd;
            auto & entries = sc.factoryCounters[stKey];
            entries.clear();
            bool hasAa = false;
            bool hasSub = false;
            bool hasGroundAntiFlak = false;
            bool hasAntiStealth = false;
            MilliFunds enemyStealthVulnCap = 0;
            if (tmpl.isStealthCapable)
            {
                for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                {
                    const auto & e = m_input.enemies[ei];
                    if (e.hp <= 0.0 || e.isProjected || e.replacementCost <= 0)
                        continue;
                    if (ei < tmpl.baseDamageVsEnemy.size() && tmpl.baseDamageVsEnemy[ei] > 0.0 &&
                        !enemyCanStrikeTemplate(tmpl, ei, e))
                    {
                        enemyStealthVulnCap += static_cast<MilliFunds>(std::llround(
                            (static_cast<double>(e.replacementCost) * e.hp) / UNIFIED_PROD_FULL_HP));
                    }
                }
            }
            for (int eSiteIdx = 0; eSiteIdx < static_cast<int>(m_fast->siteCount); ++eSiteIdx)
            {
                const auto & eSite = m_input.sites[static_cast<std::size_t>(eSiteIdx)];
                if (eSite.owner != OwnerSign::Enemy)
                    continue;
                std::int32_t sReachTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                if (fwdPtr != nullptr && eSite.tile.x >= 0 && eSite.tile.x < m_input.width &&
                    eSite.tile.y >= 0 && eSite.tile.y < m_input.height)
                {
                    const std::size_t cell =
                        static_cast<std::size_t>(eSite.tile.y) * static_cast<std::size_t>(m_input.width) +
                        static_cast<std::size_t>(eSite.tile.x);
                    if (cell < fwdPtr->size() && (*fwdPtr)[cell] != std::numeric_limits<std::int32_t>::max())
                        sReachTurns = ((*fwdPtr)[cell] + std::max<std::int32_t>(1, tmpl.movementPoints) - 1) /
                            std::max<std::int32_t>(1, tmpl.movementPoints);
                }
                if (sReachTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    continue;
                const MilliFunds baseSiteBudget =
                    eSite.ownerAvailableFunds > 0 ? eSite.ownerAvailableFunds : m_input.nextTurnIncome;
                const MilliFunds netPerTurn = eSite.ownerNetPerTurnIncome > 0 ? eSite.ownerNetPerTurnIncome : 0;
                const MilliFunds siteBudget = baseSiteBudget +
                    static_cast<MilliFunds>(std::max<std::int32_t>(0, sReachTurns - 1)) * netPerTurn;
                const MilliFunds counterOwnerIncome =
                    eSite.ownerIncome > 0 ? eSite.ownerIncome : m_input.nextTurnIncome;
                const std::int32_t ourCorridorTurns = siteToSiteAttackTurns(siteIdx, eSiteIdx, tmpl);
                for (const int cti : eSite.buildableTemplateIndices)
                {
                    if (cti < 0 || cti >= static_cast<int>(m_fast->tmplCount)) continue;
                    const auto & ct = m_input.templates[static_cast<std::size_t>(cti)];
                    const bool withinEqualCost = ct.cost <= tmpl.cost;
                    const bool affordableHardCounter = ct.bypassesGroundDefense == tmpl.bypassesGroundDefense &&
                        ct.cost <= tmpl.cost * 2 &&
                        counterOwnerIncome > 0 && ct.cost <= counterOwnerIncome;
                    const bool affordableIndirectCounter = !ct.canMoveAndFire && ct.maxRange >= 2 && withinEqualCost;
                    if (!ct.hasWeapons || (!ct.canMoveAndFire && !affordableIndirectCounter) ||
                        ct.canCapture || ct.cost <= 0 || (!withinEqualCost && !affordableHardCounter))
                        continue;
                    const bool isAirVsGround = !tmpl.bypassesGroundDefense && ct.bypassesGroundDefense;
                    if (isAirVsGround && m_input.enemyAirCapital <= 0)
                        continue;
                    const bool isStealthCounter = ct.isStealthCapable;
                    if (isStealthCounter && m_input.enemySubCapital <= 0)
                        continue;
                    if (siteBudget > 0 && ct.cost > siteBudget)
                        continue;
                    const std::int32_t ctCorridorTurns = siteToSiteAttackTurns(eSiteIdx, siteIdx, ct);
                    if (ctCorridorTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    if (static_cast<std::size_t>(tmplIdx) >= ct.baseDamageVsTemplate.size() ||
                        static_cast<std::size_t>(cti) >= tmpl.baseDamageVsTemplate.size())
                        continue;
                    const bool ctCanHitStealthed = !tmpl.isStealthCapable ||
                        (static_cast<std::size_t>(tmplIdx) < ct.canAttackStealthedTemplate.size()
                             ? (ct.canAttackStealthedTemplate[static_cast<std::size_t>(tmplIdx)] != 0)
                             : ct.canMoveAndFire);
                    if (!ctCanHitStealthed) continue;
                    const double ctStrike = ct.baseDamageVsTemplate[static_cast<std::size_t>(tmplIdx)];
                    if (ctStrike <= 0.0) continue;
                    const double myDmg = tmpl.baseDamageVsTemplate[static_cast<std::size_t>(cti)];
                    const double ctRet =
                        canDefenderCounter(tmpl.minRange, ct.minRange, ct.maxRange, ct.canCounterOnRangeAttacks)
                        ? std::max(0.0, ctStrike) : 0.0;
                    const double myCounter =
                        (tmpl.hasWeapons &&
                         canDefenderCounter(ct.minRange, tmpl.minRange, tmpl.maxRange, tmpl.canCounterOnRangeAttacks))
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
                    const double myTrade = modelFirstStrikeNetTrade(tmpl, ctEnemy, myDmg, ctRet, tmpl.minRange);
                    if (!withinEqualCost && myTrade > 0.0) continue;
                    if (tmpl.canMoveAndFire && ctCorridorTurns > ourCorridorTurns && myTrade > 0.0) continue;
                    const double ctThreat = modelEnemyFirstStrikeNetThreat(tmpl, ctEnemy, ctStrike, myCounter, ct.minRange);
                    const double rawExcess = std::max(0.0, ctThreat - std::max(0.0, myTrade));
                    const double ctHitHp = ctThreat > 0.0
                        ? std::min(UNIFIED_PROD_FULL_HP, ctStrike / UNIFIED_PROD_HP_PERCENT_PER_STEP)
                        : 0.0;
                    if (rawExcess <= 0.0 && ctHitHp <= 0.0) continue;
                    const MilliFunds aaThresh = isAirVsGround ? (m_input.enemyAirCapital + ct.cost / 2) : -1;
                    const MilliFunds subThresh = isStealthCounter ? (m_input.enemySubCapital + ct.cost / 2) : -1;
                    const bool isGroundCounterVsAir =
                        tmpl.bypassesGroundDefense && !ct.bypassesGroundDefense &&
                        (ct.unitType & GameEnums::UnitType_Naval) == 0;
                    const MilliFunds groundDeterThresh =
                        isGroundCounterVsAir ? (m_input.enemyDirectCapital + ct.cost / 2) : -1;
                    const bool isAntiStealthVsStealth =
                        tmpl.isStealthCapable && !ct.isStealthCapable && ctCanHitStealthed;
                    MilliFunds existingNonStealthPreyCap = 0;
                    if (isAntiStealthVsStealth)
                    {
                        for (const auto & fu : m_input.friendlyCombatUnits)
                        {
                            if (fu.liveCapital <= 0 || fu.templateIndex < 0 ||
                                static_cast<std::size_t>(fu.templateIndex) >= m_fast->tmplCount)
                            {
                                continue;
                            }
                            const auto & preyTmpl = m_input.templates[static_cast<std::size_t>(fu.templateIndex)];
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
                                 canDefenderCounter(ct.minRange, preyTmpl.minRange, preyTmpl.maxRange,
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
                            if (modelFirstStrikeNetTrade(ct, preyEnemy, ctVsPrey, preyRet, ct.minRange) > 0.0)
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
                        !ct.bypassesGroundDefense && !ct.isStealthCapable && ct.maxRange <= 1,
                        rawExcess,
                        1 + ctCorridorTurns + (ct.canMoveAndFire ? 0 : 1),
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
                sc.siteTmplCombatMeta[stKey].hasAirAaFactoryCounter = hasAa;
                sc.siteTmplCombatMeta[stKey].hasSubAntiSubFactoryCounter = hasSub;
                sc.siteTmplCombatMeta[stKey].hasGroundAntiFlakFactoryCounter = hasGroundAntiFlak;
                sc.siteTmplCombatMeta[stKey].hasAntiStealthFactoryCounter = hasAntiStealth;
            }
        }
    }

    void UnifiedProductionModel::ensureDynSiteTmplCombat(int siteIdx, int tmplIdx) const
    {
        if (!m_fast || siteIdx < 0 || tmplIdx < 0 ||
            static_cast<std::size_t>(siteIdx) >= m_fast->siteCount ||
            static_cast<std::size_t>(tmplIdx) >= m_fast->tmplCount)
        {
            return;
        }
        const std::size_t stKey =
            static_cast<std::size_t>(siteIdx) * m_fast->tmplCount + static_cast<std::size_t>(tmplIdx);
        if (stKey >= m_fast->dynSiteTmplCombat.size())
            return;
        auto & dyn = m_fast->dynSiteTmplCombat[stKey];
        if (dyn.ready)
            return;
        dyn.ready = true;
        auto & sc = *m_fast->sc;
        if (stKey < sc.siteTmplPrecomputed.size() && sc.siteTmplPrecomputed[stKey] == 0)
            ensureSiteTmplPrecomputed(siteIdx, tmplIdx);
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        if (!tmpl.hasWeapons || tmpl.movementPoints <= 0)
            return;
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
            const double baseCov = ce.ei < m_fast->baseEnemyCoverage.size() ? m_fast->baseEnemyCoverage[ce.ei] : 0.0;
            const double remaining = enemyRemainingShare(enemy, baseCov);
            double counterThreat = 0.0;
            if (remaining > 0.0)
            {
                const double threat = inlineEnemyFirstStrikeNetThreat(
                    tmpl, enemy, enemy.hp * remaining, ce.enemyStrike, ce.ourCounter, enemy.minRange,
                    m_input.useAdvanceWars4DamageFormula, m_input.terrainDefensePerStarPct,
                    m_input.hpDefenseReduction);
                if ((ce.hasEnemyPos && ce.enemyTurnsToUs < ce.eReachTurns) || !enemy.canMoveAndFire)
                    counterThreat = threat;
                else
                    counterThreat = std::max(0.0, threat - std::max(0.0, ce.preNetTrade));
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
                    if (!hc.netTradePositive && hc.ej >= 0 && static_cast<std::size_t>(hc.ej) < enemyCount)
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
    }

    void UnifiedProductionModel::precompute(std::vector<PrecomputedForwardGrid> precomputedForward)
    {
        if (!valid())
            return;
        const std::size_t siteCount = m_input.sites.size();
        const std::size_t tmplCount = m_input.templates.size();
        const std::size_t propCount = m_input.properties.size();
        const std::size_t gridCount = m_input.grids.size();
        const std::size_t cellCount =
            static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
        m_combatMoveTurns.assign(siteCount, std::vector<std::int32_t>(tmplCount, UNIFIED_PROD_UNREACHABLE_TURNS));

        auto fast = std::make_shared<FastCache>();
        FastCache::ScopedTimer preTimer(fast->prof.enabled, &fast->prof.preNs);
        auto & sc = *fast->sc;
        fast->siteCount = siteCount;
        fast->tmplCount = tmplCount;
        fast->enemyCount = m_input.enemies.size();
        sc.tileForwardCost.reserve(PROD_PATH_CACHE_INITIAL_BUCKETS + precomputedForward.size());
        sc.target2MoveCache.reserve(PROD_TILE_ENEMY_CACHE_BUCKETS);
        sc.hardCounterAtSqCache.reserve(PROD_HARD_COUNTER_SQ_CACHE_BUCKETS);
        for (auto & entry : precomputedForward)
        {
            if (entry.gridId >= 0 && static_cast<std::size_t>(entry.gridId) < gridCount &&
                entry.origin != INVALID_TILE && entry.dist.size() == cellCount)
            {
                sc.tileForwardCost.emplace(ProdTileKey{entry.gridId, entry.origin.x, entry.origin.y},
                                           std::move(entry.dist));
            }
        }
        m_fast = fast;

        fast->tileToProp.assign(cellCount, -1);
        for (int pi = 0; pi < static_cast<int>(propCount); ++pi)
        {
            const TilePoint pt = m_input.properties[static_cast<std::size_t>(pi)].tile;
            if (pt.x >= 0 && pt.x < m_input.width && pt.y >= 0 && pt.y < m_input.height)
            {
                const std::size_t cell =
                    static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(m_input.width) +
                    static_cast<std::size_t>(pt.x);
                if (fast->tileToProp[cell] < 0)
                    fast->tileToProp[cell] = pi;
            }
        }
        fast->tileToNonOwnSite.assign(cellCount, -1);
        for (int si = 0; si < static_cast<int>(siteCount); ++si)
        {
            const auto & s = m_input.sites[static_cast<std::size_t>(si)];
            if (s.owner == OwnerSign::Ours)
            {
                ++fast->ownSiteCount;
                for (const int ti : s.buildableTemplateIndices)
                {
                    if (ti >= 0 && ti < static_cast<int>(tmplCount))
                        fast->maxOwnBuildableCost = std::max(
                            fast->maxOwnBuildableCost, m_input.templates[static_cast<std::size_t>(ti)].cost);
                }
            }
            else if (s.tile.x >= 0 && s.tile.x < m_input.width && s.tile.y >= 0 && s.tile.y < m_input.height)
            {
                const std::size_t cell =
                    static_cast<std::size_t>(s.tile.y) * static_cast<std::size_t>(m_input.width) +
                    static_cast<std::size_t>(s.tile.x);
                if (fast->tileToNonOwnSite[cell] < 0)
                    fast->tileToNonOwnSite[cell] = si;
            }
        }

        std::int32_t computedSlots = 0;
        m_liveGroundEnemyCount = 0;
        m_liveNavalEnemyCount = 0;
        for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
        {
            const auto & enemy = m_input.enemies[ei];
            if (enemy.hp <= 0.0 || enemy.bypassesGroundScreen)
                continue;
            const bool isNaval = (enemy.unitType & GameEnums::UnitType_Naval) != 0;
            if (!enemy.isProjected && !isNaval)
                computedSlots += std::max<std::int32_t>(1, enemy.directAttackSlots);
            if (enemy.replacementCost > 0)
            {
                if (isNaval)
                    ++m_liveNavalEnemyCount;
                else
                    ++m_liveGroundEnemyCount;
            }
            if (enemy.canMoveAndFire && enemy.spawnDelayTurns <= 0)
            {
                fast->liveGroundMobileEnemies.push_back(ei);
                fast->liveGroundMobileMask.set(ei);
            }
        }
        m_totalFrontDirectSlots = m_input.totalFrontDirectSlots > 0 ? m_input.totalFrontDirectSlots : computedSlots;

        // 1. Precompute forward Dijkstra only for (grid, site) pairs buildable at each site (or capper grids).
        sc.siteForwardByGrid.resize(gridCount);
        std::vector<std::uint8_t> siteNeedsGrid(gridCount * siteCount, 0);
        for (std::size_t si = 0; si < siteCount; ++si)
        {
            for (const int ti : m_input.sites[si].buildableTemplateIndices)
            {
                if (ti < 0 || ti >= static_cast<int>(tmplCount)) continue;
                const int g = m_input.templates[static_cast<std::size_t>(ti)].gridId;
                if (g >= 0 && static_cast<std::size_t>(g) < gridCount)
                    siteNeedsGrid[static_cast<std::size_t>(g) * siteCount + si] = 1;
            }
        }
        for (std::size_t g = 0; g < gridCount; ++g)
        {
            bool anyForG = false;
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                if (siteNeedsGrid[g * siteCount + si] != 0)
                {
                    anyForG = true;
                    break;
                }
            }
            if (!anyForG) continue;
            auto & gridFwd = sc.siteForwardByGrid[g];
            gridFwd.resize(siteCount);
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                if (siteNeedsGrid[g * siteCount + si] == 0) continue;
                pumpUiEventsIfDue();
                const auto * fwd = getTileForward(static_cast<int>(g), m_input.sites[si].tile);
                if (fwd != nullptr)
                    gridFwd[si] = *fwd;
            }
        }

        m_enemyForwardCost.clear();
        m_enemyForwardCost.resize(m_input.enemies.size());
        for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
        {
            const auto & enemy = m_input.enemies[ei];
            if (enemy.hp <= 0.0 || enemy.tile == INVALID_TILE || enemy.movementPoints <= 0)
                continue;
            const int eGrid = (enemy.gridId >= 0 && enemy.gridId < static_cast<int>(gridCount))
                ? enemy.gridId : (!m_input.grids.empty() ? 0 : -1);
            if (eGrid >= 0)
            {
                pumpUiEventsIfDue();
                const auto * fwd = getTileForward(eGrid, enemy.tile);
                if (fwd != nullptr)
                    m_enemyForwardCost[ei] = *fwd;
            }
        }

        std::map<std::tuple<int, std::int32_t, std::int32_t, std::int32_t, std::vector<int>>, std::vector<std::int32_t>>
            enemyTurnsCache;
        for (std::size_t ti = 0; ti < tmplCount; ++ti)
        {
            pumpUiEventsIfDue();
            const auto & tmpl = m_input.templates[ti];
            if (!tmpl.hasWeapons || tmpl.movementPoints <= 0)
                continue;
            std::vector<TilePoint> targetTiles;
            std::vector<int> targetIds;
            for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
            {
                if (ei < tmpl.baseDamageVsEnemy.size() && tmpl.baseDamageVsEnemy[ei] > 0.0 &&
                    m_input.enemies[ei].tile != INVALID_TILE)
                {
                    targetTiles.push_back(m_input.enemies[ei].tile);
                    targetIds.push_back(static_cast<int>(ei));
                }
            }
            if (targetTiles.empty())
                continue;
            const std::vector<std::int32_t> * turnsGrid = nullptr;
            if (tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(gridCount))
            {
                const auto key = std::tuple{tmpl.gridId, tmpl.minRange, tmpl.maxRange, tmpl.movementPoints, targetIds};
                auto [it, inserted] = enemyTurnsCache.emplace(key, std::vector<std::int32_t>{});
                if (inserted)
                    it->second = buildReverseTurnSteppedTurns(
                        tmpl.gridId, targetTiles, tmpl.minRange, tmpl.maxRange, tmpl.movementPoints);
                turnsGrid = &it->second;
            }
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                const TilePoint st = m_input.sites[si].tile;
                if (turnsGrid != nullptr && st.x >= 0 && st.x < m_input.width && st.y >= 0 && st.y < m_input.height)
                {
                    const std::size_t cell =
                        static_cast<std::size_t>(st.y) * static_cast<std::size_t>(m_input.width) +
                        static_cast<std::size_t>(st.x);
                    if (cell < turnsGrid->size() && (*turnsGrid)[cell] < UNIFIED_PROD_UNREACHABLE_TURNS)
                        m_combatMoveTurns[si][ti] = (*turnsGrid)[cell];
                }
            }
        }

        // 2. Precompute capper distances from sites and between unowned properties per capper grid.
        std::vector<int> capperGrids;
        for (const auto & tmpl : m_input.templates)
        {
            if (tmpl.canCapture && tmpl.captureRate > 0 && tmpl.movementPoints > 0 &&
                tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(gridCount) &&
                std::ranges::find(capperGrids, tmpl.gridId) == capperGrids.end())
            {
                capperGrids.push_back(tmpl.gridId);
            }
        }
        sc.siteToPropByGrid.resize(gridCount);
        sc.propToPropByGrid.resize(gridCount);
        for (const int g : capperGrids)
        {
            auto & siteToProp = sc.siteToPropByGrid[static_cast<std::size_t>(g)];
            siteToProp.assign(siteCount, std::vector<std::int32_t>(propCount, std::numeric_limits<std::int32_t>::max()));
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                const auto * fwdPtr = getSiteForward(g, static_cast<int>(si));
                if (fwdPtr == nullptr) continue;
                const auto & fwd = *fwdPtr;
                for (std::size_t pi = 0; pi < propCount; ++pi)
                {
                    const TilePoint pt = m_input.properties[pi].tile;
                    if (pt.x >= 0 && pt.x < m_input.width && pt.y >= 0 && pt.y < m_input.height)
                    {
                        const std::size_t cell =
                            static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(m_input.width) +
                            static_cast<std::size_t>(pt.x);
                        siteToProp[si][pi] = fwd[cell];
                    }
                }
            }
            auto & propToProp = sc.propToPropByGrid[static_cast<std::size_t>(g)];
            propToProp.assign(propCount, std::vector<std::int32_t>(propCount, std::numeric_limits<std::int32_t>::max()));
            for (std::size_t pA = 0; pA < propCount; ++pA)
            {
                const auto * fwdPtr = getTileForward(g, m_input.properties[pA].tile);
                if (fwdPtr == nullptr) continue;
                const auto & fwd = *fwdPtr;
                for (std::size_t pB = 0; pB < propCount; ++pB)
                {
                    const TilePoint pt = m_input.properties[pB].tile;
                    if (pt.x >= 0 && pt.x < m_input.width && pt.y >= 0 && pt.y < m_input.height)
                    {
                        const std::size_t cell =
                            static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(m_input.width) +
                            static_cast<std::size_t>(pt.x);
                        propToProp[pA][pB] = fwd[cell];
                    }
                }
            }
        }

        fast->siteBuildsOnlyAir.assign(siteCount, 0);
        fast->siteMinArrival.assign(siteCount, UNIFIED_PROD_UNREACHABLE_TURNS);
        for (std::size_t si = 0; si < siteCount; ++si)
        {
            bool any = false;
            bool allAir = true;
            std::int32_t bestArr = UNIFIED_PROD_UNREACHABLE_TURNS;
            for (const int ti : m_input.sites[si].buildableTemplateIndices)
            {
                if (ti < 0 || ti >= static_cast<int>(tmplCount)) continue;
                any = true;
                if (!m_input.templates[static_cast<std::size_t>(ti)].bypassesGroundDefense)
                    allAir = false;
                bestArr = std::min(bestArr, m_combatMoveTurns[si][static_cast<std::size_t>(ti)]);
            }
            fast->siteBuildsOnlyAir[si] = (any && allAir) ? 1 : 0;
            fast->siteMinArrival[si] = bestArr;
        }

        sc.enemyAttackTurnsGrid.resize(m_input.enemies.size());
        std::vector<std::int32_t> ringBestCost;
        for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
        {
            const auto & e = m_input.enemies[ei];
            if (e.tile == INVALID_TILE || cellCount == 0)
                continue;
            auto & outGrid = sc.enemyAttackTurnsGrid[ei];
            outGrid.assign(cellCount, UNIFIED_PROD_UNREACHABLE_TURNS);
            const std::int32_t minR = std::max<std::int32_t>(1, e.minRange);
            const std::int32_t maxR = std::max<std::int32_t>(minR, e.maxRange);
            if (e.canMoveAndFire && e.movementPoints > 0 &&
                ei < m_enemyForwardCost.size() && !m_enemyForwardCost[ei].empty())
            {
                const int eGridId = (e.gridId >= 0 && e.gridId < static_cast<int>(gridCount))
                    ? e.gridId : (!m_input.grids.empty() ? 0 : -1);
                const bool useStepped = eGridId >= 0 && m_input.grids[static_cast<std::size_t>(eGridId)].maxEdgeCost() > 1;
                const std::vector<std::int32_t> * steppedPtr =
                    useStepped ? getTurnSteppedTurns(eGridId, e.tile, e.movementPoints) : nullptr;
                const bool hasStepped = steppedPtr != nullptr && steppedPtr->size() >= cellCount;
                const auto & srcGrid = hasStepped ? *steppedPtr : m_enemyForwardCost[ei];
                const std::int32_t unreachVal = hasStepped
                    ? UNIFIED_PROD_UNREACHABLE_TURNS : std::numeric_limits<std::int32_t>::max();
                ringBestCost.assign(cellCount, unreachVal);
                if (minR == 1 && maxR == 1)
                {
                    const int w = m_input.width;
                    const int h = m_input.height;
                    for (int sy = 0; sy < h; ++sy)
                    {
                        const std::size_t rowOff = static_cast<std::size_t>(sy) * static_cast<std::size_t>(w);
                        for (int sx = 0; sx < w; ++sx)
                        {
                            const std::int32_t c = srcGrid[rowOff + static_cast<std::size_t>(sx)];
                            if (c >= unreachVal)
                                continue;
                            if (sx > 0 && c < ringBestCost[rowOff + static_cast<std::size_t>(sx - 1)])
                                ringBestCost[rowOff + static_cast<std::size_t>(sx - 1)] = c;
                            if (sx + 1 < w && c < ringBestCost[rowOff + static_cast<std::size_t>(sx + 1)])
                                ringBestCost[rowOff + static_cast<std::size_t>(sx + 1)] = c;
                            if (sy > 0 && c < ringBestCost[rowOff - static_cast<std::size_t>(w) + static_cast<std::size_t>(sx)])
                                ringBestCost[rowOff - static_cast<std::size_t>(w) + static_cast<std::size_t>(sx)] = c;
                            if (sy + 1 < h && c < ringBestCost[rowOff + static_cast<std::size_t>(w) + static_cast<std::size_t>(sx)])
                                ringBestCost[rowOff + static_cast<std::size_t>(w) + static_cast<std::size_t>(sx)] = c;
                        }
                    }
                }
                else
                {
                    for (int sy = 0; sy < m_input.height; ++sy)
                    {
                        for (int sx = 0; sx < m_input.width; ++sx)
                        {
                            const std::size_t sIdx =
                                static_cast<std::size_t>(sy) * static_cast<std::size_t>(m_input.width) +
                                static_cast<std::size_t>(sx);
                            const std::int32_t c = srcGrid[sIdx];
                            if (c >= unreachVal)
                                continue;
                            const int ty0 = std::max(0, sy - maxR);
                            const int ty1 = std::min(m_input.height - 1, sy + maxR);
                            for (int ty = ty0; ty <= ty1; ++ty)
                            {
                                const int dy = std::abs(ty - sy);
                                const int remX = maxR - dy;
                                const int tx0 = std::max(0, sx - remX);
                                const int tx1 = std::min(m_input.width - 1, sx + remX);
                                for (int tx = tx0; tx <= tx1; ++tx)
                                {
                                    const int d = std::abs(tx - sx) + dy;
                                    if (d < minR)
                                        continue;
                                    const std::size_t tIdx =
                                        static_cast<std::size_t>(ty) * static_cast<std::size_t>(m_input.width) +
                                        static_cast<std::size_t>(tx);
                                    if (c < ringBestCost[tIdx])
                                        ringBestCost[tIdx] = c;
                                }
                            }
                        }
                    }
                }
                for (std::size_t cIdx = 0; cIdx < cellCount; ++cIdx)
                {
                    if (ringBestCost[cIdx] < unreachVal)
                    {
                        outGrid[cIdx] = hasStepped
                            ? (e.spawnDelayTurns + ringBestCost[cIdx])
                            : (e.spawnDelayTurns + (ringBestCost[cIdx] == 0 ? 0 : (ringBestCost[cIdx] + e.movementPoints - 1) / e.movementPoints));
                    }
                }
            }
            const int ty0 = std::max(0, e.tile.y - maxR);
            const int ty1 = std::min(m_input.height - 1, e.tile.y + maxR);
            for (int ty = ty0; ty <= ty1; ++ty)
            {
                const int dy = std::abs(ty - e.tile.y);
                const int remX = maxR - dy;
                const int tx0 = std::max(0, e.tile.x - remX);
                const int tx1 = std::min(m_input.width - 1, e.tile.x + remX);
                for (int tx = tx0; tx <= tx1; ++tx)
                {
                    if (std::abs(tx - e.tile.x) + dy < minR)
                        continue;
                    const std::size_t tIdx =
                        static_cast<std::size_t>(ty) * static_cast<std::size_t>(m_input.width) +
                        static_cast<std::size_t>(tx);
                    outGrid[tIdx] = e.spawnDelayTurns;
                }
            }
        }

        for (const auto & enemy : m_input.enemies)
        {
            if (enemy.hp > 0.0 && !enemy.isProjected && enemy.bypassesGroundScreen && enemy.replacementCost > 0)
                fast->hasLiveAirEnemy = true;
        }
        sc.siteTmplPrecomputed.assign(siteCount * tmplCount, 0);
        sc.siteToEnemyMoveTurns.assign(siteCount * tmplCount * m_input.enemies.size(), UNIFIED_PROD_UNREACHABLE_TURNS);
        sc.siteToEnemyBestSq.assign(siteCount * tmplCount * m_input.enemies.size(), INVALID_TILE);
        sc.coverHardHitUnscreened.assign(siteCount * tmplCount * m_input.enemies.size(), -1.0);
        sc.coverHardHitScreened.assign(siteCount * tmplCount * m_input.enemies.size(), -1.0);
        sc.tmplAmbushAlways.assign(tmplCount, {});
        sc.tmplAmbushUnscreened.assign(tmplCount, {});
        sc.tmplHardCounters.assign(tmplCount, {});
        for (std::size_t ti = 0; ti < tmplCount; ++ti)
        {
            const auto & tmpl = m_input.templates[ti];
            if (!tmpl.hasWeapons || tmpl.movementPoints <= 0)
                continue;
            for (std::size_t ej = 0; ej < m_input.enemies.size(); ++ej)
            {
                const auto & rep = m_input.enemies[ej];
                const double strike = (ej < tmpl.enemyFirstStrikeVsMe.size() && enemyCanStrikeTemplate(tmpl, ej, rep))
                    ? tmpl.enemyFirstStrikeVsMe[ej] : 0.0;
                if (rep.hp <= 0.0 || strike <= 0.0)
                    continue;
                const bool skippedWhenScreened = !rep.bypassesGroundScreen && rep.maxRange <= 1;
                if (!tmpl.canMoveAndFire && rep.canMoveAndFire)
                {
                    if (skippedWhenScreened)
                        sc.tmplAmbushUnscreened[ti].push_back({static_cast<int>(ej), strike});
                    else
                        sc.tmplAmbushAlways[ti].push_back({static_cast<int>(ej), strike});
                }
                if (rep.replacementCost > 0 && rep.tile != INVALID_TILE)
                {
                    const double myD = ej < tmpl.baseDamageVsEnemy.size() ? tmpl.baseDamageVsEnemy[ej] : -1.0;
                    const double retD = ej < tmpl.returnDamageFromEnemy.size() ? tmpl.returnDamageFromEnemy[ej] : 0.0;
                    const double rawHit =
                        (strike * (rep.hp / UNIFIED_PROD_FULL_HP)) / UNIFIED_PROD_HP_PERCENT_PER_STEP;
                    const bool netPos = modelFirstStrikeNetTrade(tmpl, rep, myD, retD, tmpl.minRange) > 0.0;
                    sc.tmplHardCounters[ti].push_back(FastCache::HardCounterEnemyEntry{
                        static_cast<int>(ej), rawHit, netPos, skippedWhenScreened, rep.canMoveAndFire});
                }
            }
        }
        fast->activeCapperProps.clear();
        fast->activeCapperProps.reserve(propCount);
        for (std::size_t p = 0; p < propCount; ++p)
        {
            if (!m_input.properties[p].blocked)
                fast->activeCapperProps.push_back(static_cast<int>(p));
        }
        sc.siteTmplHasReachableCapProp.assign(siteCount * tmplCount, 0);
        sc.siteTmplCombatMeta.resize(siteCount * tmplCount);
        sc.factoryCounters.resize(siteCount * tmplCount);
        {
            FastCache::ScopedTimer stTimer(fast->prof.enabled, &fast->prof.preStNs);
            std::vector<std::pair<int, int>> siteTmplPairs;
            std::vector<std::uint8_t> pairSeen(siteCount * tmplCount, 0);
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                for (const int ti : m_input.sites[si].buildableTemplateIndices)
                {
                    if (ti < 0 || ti >= static_cast<int>(tmplCount))
                        continue;
                    const std::size_t stKey = si * tmplCount + static_cast<std::size_t>(ti);
                    if (pairSeen[stKey] == 0)
                    {
                        pairSeen[stKey] = 1;
                        siteTmplPairs.emplace_back(static_cast<int>(si), ti);
                    }
                }
            }
            const int preThreads = resolvedUnifiedThreadCount();
            if (siteTmplPairs.size() >= PROD_PARALLEL_PRECOMPUTE_MIN_PAIRS &&
                preThreads > 1 && !detail::threadLocalInUnifiedPool())
            {
                // Pre-populate shared forward/turn-stepped/enemy lookup maps on main thread so ensureSiteTmplPrecomputed is lock-free.
                std::vector<TurnSteppedKey> pendingTsKeys;
                for (const auto & [si, ti] : siteTmplPairs)
                {
                    const auto & tmpl = m_input.templates[static_cast<std::size_t>(ti)];
                    const int effGrid = (tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(gridCount))
                        ? tmpl.gridId : (!m_input.grids.empty() ? 0 : -1);
                    if (effGrid >= 0)
                        (void)getSiteForward(effGrid, si);
                    if (tmpl.movementPoints > 0 && tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(gridCount) &&
                        m_input.grids[static_cast<std::size_t>(tmpl.gridId)].maxEdgeCost() > 1)
                    {
                        const TilePoint sTile = m_input.sites[static_cast<std::size_t>(si)].tile;
                        if (m_input.grids[static_cast<std::size_t>(tmpl.gridId)].onGrid(sTile.x, sTile.y))
                        {
                            const TurnSteppedKey tsKey{tmpl.gridId, sTile.x, sTile.y, tmpl.movementPoints};
                            if (!sc.turnSteppedTurns.contains(tsKey) &&
                                std::ranges::find(pendingTsKeys, tsKey) == pendingTsKeys.end())
                            {
                                pendingTsKeys.push_back(tsKey);
                            }
                        }
                    }
                }
                if (!pendingTsKeys.empty())
                {
                    std::vector<std::vector<std::int32_t>> builtTs(pendingTsKeys.size());
                    UnifiedThreadPool::instance().parallelFor(
                        static_cast<int>(pendingTsKeys.size()), preThreads,
                        [&](int, int idx) {
                            const auto & k = pendingTsKeys[static_cast<std::size_t>(idx)];
                            builtTs[static_cast<std::size_t>(idx)] = buildTurnSteppedTurns(
                                m_input.grids[static_cast<std::size_t>(k.gridId)], TilePoint{k.x, k.y}, k.mp);
                        });
                    for (std::size_t i = 0; i < pendingTsKeys.size(); ++i)
                        sc.turnSteppedTurns.emplace(pendingTsKeys[i], std::move(builtTs[i]));
                }
                UnifiedThreadPool::instance().parallelFor(
                    static_cast<int>(siteTmplPairs.size()), preThreads,
                    [&](int, int idx) {
                        const auto [si, ti] = siteTmplPairs[static_cast<std::size_t>(idx)];
                        ensureSiteTmplPrecomputed(si, ti);
                    });
            }
            else
            {
                for (const auto & [si, ti] : siteTmplPairs)
                    ensureSiteTmplPrecomputed(si, ti);
            }
        }

        fast->enemyDefendsProp.assign(propCount, 0);
        fast->enemyContestsNeutralProp.assign(propCount, 0);
        for (std::size_t p = 0; p < propCount; ++p)
        {
            const auto & prop = m_input.properties[p];
            if (prop.owner == OwnerSign::Enemy)
            {
                for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                {
                    const auto & e = m_input.enemies[ei];
                    if (e.hp <= 0.0 || e.isProjected || e.tile == INVALID_TILE)
                        continue;
                    if (e.tile == prop.tile ||
                        (!e.canCapture && e.replacementCost > 0 && enemyAttackTurnsToTile(ei, prop.tile) <= 1))
                    {
                        fast->enemyDefendsProp[p] = 1;
                        break;
                    }
                }
            }
            else if (prop.owner == OwnerSign::Neutral)
            {
                for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                {
                    const auto & e = m_input.enemies[ei];
                    if (e.hp <= 0.0 || e.isProjected || e.tile == INVALID_TILE)
                        continue;
                    if (e.tile == prop.tile || enemyAttackTurnsToTile(ei, prop.tile) <= 1)
                    {
                        fast->enemyContestsNeutralProp[p] = 1;
                        break;
                    }
                }
            }
        }

        fast->siteMinDirectVehicleCost.assign(siteCount, 0);
        fast->siteMinBuildableCost.assign(siteCount, std::numeric_limits<MilliFunds>::max());
        fast->siteMaxBuildableCost.assign(siteCount, 0);
        fast->siteHasE0PadEvent.assign(siteCount, 0);
        fast->siteE0Strikers.assign(siteCount, {});
        fast->siteE0Cappers.assign(siteCount, {});
        fast->siteE1Cappers.assign(siteCount, {});
        sc.siteE0StrikerMask.assign(siteCount, {});
        sc.siteE1CapperMask.assign(siteCount, {});
        sc.minOwnBuildableCost = std::numeric_limits<MilliFunds>::max();
        sc.maxOwnMinDirectVehicleCost = 0;
        sc.maxOwnAirAaThreshold = 0;
        sc.maxOwnSubAntiSubThreshold = 0;
        fast->hasOwnNavalSite = false;
        fast->hasAnyStealthTemplate = false;
        for (const auto & t : m_input.templates)
        {
            if (t.isStealthCapable)
            {
                fast->hasAnyStealthTemplate = true;
                break;
            }
        }
        std::vector<std::uint8_t> ownCovMark(m_input.enemies.size(), 0);
        std::vector<std::uint8_t> ownStopMark(m_input.enemies.size(), 0);
        for (std::size_t si = 0; si < siteCount; ++si)
        {
            const auto & site = m_input.sites[si];
            MilliFunds minC = 0;
            MilliFunds minAny = std::numeric_limits<MilliFunds>::max();
            MilliFunds maxAny = 0;
            for (const int ti : site.buildableTemplateIndices)
            {
                if (ti < 0 || ti >= static_cast<int>(tmplCount)) continue;
                const auto & t = m_input.templates[static_cast<std::size_t>(ti)];
                const MilliFunds cost0 = templateCostFor(static_cast<int>(si), ti, 0);
                const MilliFunds costFut = templateCostFor(static_cast<int>(si), ti, 1);
                const MilliFunds minWaveCost = (cost0 > 0 && costFut > 0) ? std::min(cost0, costFut)
                                                                          : std::max(cost0, costFut);
                const MilliFunds maxWaveCost = std::max(cost0, costFut);
                if (minWaveCost > 0)
                {
                    if (minWaveCost < minAny) minAny = minWaveCost;
                    if (maxWaveCost > maxAny) maxAny = maxWaveCost;
                }
                if (site.owner == OwnerSign::Ours)
                {
                    if (minWaveCost > 0 && minWaveCost < sc.minOwnBuildableCost)
                        sc.minOwnBuildableCost = minWaveCost;
                    if ((t.unitType & GameEnums::UnitType_Naval) != 0)
                        fast->hasOwnNavalSite = true;
                    const std::size_t stKey = si * tmplCount + static_cast<std::size_t>(ti);
                    if (stKey < sc.siteTmplCombatMeta.size())
                    {
                        for (const std::size_t ei : sc.siteTmplCombatMeta[stKey].covRelevantEnemies)
                            ownCovMark[ei] = 1;
                        for (const std::size_t ei : sc.siteTmplCombatMeta[stKey].stopRelevantEnemies)
                            ownStopMark[ei] = 1;
                    }
                    if (stKey < sc.factoryCounters.size())
                    {
                        for (const auto & fc : sc.factoryCounters[stKey])
                        {
                            if (fc.airAaThreshold > sc.maxOwnAirAaThreshold)
                                sc.maxOwnAirAaThreshold = fc.airAaThreshold;
                            if (fc.subAntiSubThreshold > sc.maxOwnSubAntiSubThreshold)
                                sc.maxOwnSubAntiSubThreshold = fc.subAntiSubThreshold;
                        }
                    }
                }
                if (t.hasWeapons && t.canMoveAndFire && !t.canCapture && !t.bypassesGroundDefense &&
                    t.cost > 0 && (minC == 0 || t.cost < minC))
                    minC = t.cost;
            }
            fast->siteMinDirectVehicleCost[si] = minC;
            fast->siteMinBuildableCost[si] = minAny;
            fast->siteMaxBuildableCost[si] = maxAny;
            if (site.owner == OwnerSign::Ours)
            {
                if (minC > sc.maxOwnMinDirectVehicleCost)
                    sc.maxOwnMinDirectVehicleCost = minC;
                for (std::size_t ei = 0; ei < site.enemyCanStrikeInE0.size() && ei < m_input.enemies.size(); ++ei)
                {
                    if (site.enemyCanStrikeInE0[ei] != 0 && m_input.enemies[ei].hp > 0.0)
                    {
                        fast->siteE0Strikers[si].push_back(ei);
                        ownCovMark[ei] = 1;
                        sc.siteE0StrikerMask[si].set(ei);
                    }
                }
                for (std::size_t ei = 0; ei < site.enemyCapperCanStepInE0.size() && ei < m_input.enemies.size(); ++ei)
                {
                    if (site.enemyCapperCanStepInE0[ei] != 0)
                        fast->siteE0Cappers[si].push_back(ei);
                }
                for (std::size_t ei = 0; ei < site.enemyCapperCanStepInE1.size() && ei < m_input.enemies.size(); ++ei)
                {
                    if (site.enemyCapperCanStepInE1[ei] != 0)
                    {
                        fast->siteE1Cappers[si].push_back(ei);
                        ownCovMark[ei] = 1;
                        sc.siteE1CapperMask[si].set(ei);
                    }
                }
                if (!fast->siteE0Strikers[si].empty() || !fast->siteE0Cappers[si].empty() || !fast->siteE1Cappers[si].empty())
                    fast->siteHasE0PadEvent[si] = 1;
            }
        }
        sc.ownCovRelevantEnemies.clear();
        sc.ownStopRelevantEnemies.clear();
        for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
        {
            if (ownCovMark[ei] != 0)
                sc.ownCovRelevantEnemies.push_back(ei);
            if (ownStopMark[ei] != 0)
                sc.ownStopRelevantEnemies.push_back(ei);
        }
        sc.siteTmplE0Spawn0.assign(siteCount * tmplCount, {});
        sc.siteTmplE0Spawn0Ready.assign(siteCount * tmplCount, 0);

        bool anyLiveStealthEnemy = false;
        for (const auto & enemy : m_input.enemies)
        {
            if (enemy.hp > 0.0 && enemy.isStealthCapable && enemy.replacementCost > 0)
            {
                anyLiveStealthEnemy = true;
                break;
            }
        }
        fast->tmplAntiAirCapable.assign(tmplCount, 0);
        fast->tmplAntiSubCapable.assign(tmplCount, 0);
        for (std::size_t ti = 0; ti < tmplCount; ++ti)
        {
            const auto & tmpl = m_input.templates[ti];
            if (!tmpl.hasWeapons || tmpl.cost <= 0) continue;
            bool aa = false;
            for (std::size_t j = 0; j < tmplCount && j < tmpl.baseDamageVsTemplate.size() && !aa; ++j)
                if (m_input.templates[j].bypassesGroundDefense && tmpl.baseDamageVsTemplate[j] > 0.0) aa = true;
            for (std::size_t ei = 0; ei < m_input.enemies.size() && ei < tmpl.baseDamageVsEnemy.size() && !aa; ++ei)
                if (m_input.enemies[ei].bypassesGroundScreen && tmpl.baseDamageVsEnemy[ei] > 0.0) aa = true;
            fast->tmplAntiAirCapable[ti] = aa ? 1 : 0;

            bool antiStealth = false;
            if (anyLiveStealthEnemy)
            {
                for (std::size_t ei = 0; ei < m_input.enemies.size() && ei < tmpl.baseDamageVsEnemy.size() && !antiStealth; ++ei)
                {
                    if (!m_input.enemies[ei].isStealthCapable || m_input.enemies[ei].hp <= 0.0 ||
                        tmpl.baseDamageVsEnemy[ei] <= 0.0)
                    {
                        continue;
                    }
                    const bool canHitStealth = ei < tmpl.canAttackStealthedEnemy.size()
                        ? (tmpl.canAttackStealthedEnemy[ei] != 0) : tmpl.canMoveAndFire;
                    if (canHitStealth)
                        antiStealth = true;
                }
            }
            else
            {
                for (std::size_t j = 0; j < tmplCount && j < tmpl.baseDamageVsTemplate.size() && !antiStealth; ++j)
                {
                    if (!m_input.templates[j].isStealthCapable || tmpl.baseDamageVsTemplate[j] <= 0.0)
                        continue;
                    const bool canHitStealth = j < tmpl.canAttackStealthedTemplate.size()
                        ? (tmpl.canAttackStealthedTemplate[j] != 0) : tmpl.canMoveAndFire;
                    if (canHitStealth)
                        antiStealth = true;
                }
            }
            fast->tmplAntiSubCapable[ti] = antiStealth ? 1 : 0;
        }

        for (const auto & enemy : m_input.enemies)
        {
            if (enemy.hp > 0.0 && !enemy.isProjected && enemy.bypassesGroundScreen && enemy.replacementCost > 0)
                fast->hasLiveAirEnemy = true;
            if (enemy.hp > 0.0 && !enemy.isProjected && enemy.isStealthCapable && enemy.replacementCost > 0)
                fast->hasLiveSubEnemy = true;
            if (enemy.hp > 0.0 && enemy.canMoveAndFire && !enemy.bypassesGroundScreen &&
                !enemy.canCapture && !enemy.isProjected)
            {
                const MilliFunds cap = static_cast<MilliFunds>(std::llround(
                    static_cast<double>(enemy.replacementCost) * (enemy.hp / UNIFIED_PROD_FULL_HP)));
                if ((enemy.unitType & GameEnums::UnitType_Naval) != 0)
                    fast->sortedNavalDirectEnemyCaps.push_back(cap);
                else
                    fast->sortedDirectEnemyCaps.push_back(cap);
            }
        }
        std::ranges::sort(fast->sortedDirectEnemyCaps, std::greater<>{});
        std::ranges::sort(fast->sortedNavalDirectEnemyCaps, std::greater<>{});
        fast->minGroundScreenCost = 0;
        fast->minGroundIndirectCost = 0;
        fast->minNavalScreenCost = 0;
        for (const auto & tmpl : m_input.templates)
        {
            if (tmpl.cost <= 0 || tmpl.bypassesGroundDefense)
                continue;
            if ((tmpl.unitType & GameEnums::UnitType_Naval) != 0)
            {
                if (tmpl.canMoveAndFire && (fast->minNavalScreenCost == 0 || tmpl.cost < fast->minNavalScreenCost))
                    fast->minNavalScreenCost = tmpl.cost;
            }
            else
            {
                if (fast->minGroundScreenCost == 0 || tmpl.cost < fast->minGroundScreenCost)
                    fast->minGroundScreenCost = tmpl.cost;
                if (!tmpl.canMoveAndFire && tmpl.maxRange > 1 && tmpl.hasWeapons &&
                    (fast->minGroundIndirectCost == 0 || tmpl.cost < fast->minGroundIndirectCost))
                {
                    fast->minGroundIndirectCost = tmpl.cost;
                }
            }
        }
        fast->liveDirectEnemyCap = m_input.enemyDirectCapital;
        if (fast->liveDirectEnemyCap <= 0)
        {
            for (const MilliFunds cap : fast->sortedDirectEnemyCaps)
                fast->liveDirectEnemyCap += cap;
        }
        fast->liveNavalDirectEnemyCap = m_input.enemyNavalDirectCapital;
        if (fast->liveNavalDirectEnemyCap <= 0)
        {
            for (const MilliFunds cap : fast->sortedNavalDirectEnemyCaps)
                fast->liveNavalDirectEnemyCap += cap;
        }
        if (!fast->sortedDirectEnemyCaps.empty())
        {
            fast->groundDirectEnemyCount = static_cast<std::int32_t>(fast->sortedDirectEnemyCaps.size());
            const std::int32_t capCount = m_totalFrontDirectSlots > 0
                ? std::min(m_totalFrontDirectSlots, fast->groundDirectEnemyCount)
                : fast->groundDirectEnemyCount;
            for (std::int32_t k = 0; k < capCount; ++k)
                fast->groundSimulEnemyDirectCap += fast->sortedDirectEnemyCaps[static_cast<std::size_t>(k)];
        }
        else if (fast->liveDirectEnemyCap > 0)
        {
            fast->groundDirectEnemyCount = std::max<std::int32_t>(1, m_input.enemyDirectCount);
            fast->groundSimulEnemyDirectCap = fast->liveDirectEnemyCap;
        }
        if (!fast->sortedNavalDirectEnemyCaps.empty())
        {
            fast->navalDirectEnemyCount = static_cast<std::int32_t>(fast->sortedNavalDirectEnemyCaps.size());
            for (const MilliFunds cap : fast->sortedNavalDirectEnemyCaps)
                fast->navalSimulEnemyDirectCap += cap;
        }
        else if (fast->liveNavalDirectEnemyCap > 0)
        {
            fast->navalDirectEnemyCount = std::max<std::int32_t>(1, m_input.enemyNavalDirectCount);
            fast->navalSimulEnemyDirectCap = fast->liveNavalDirectEnemyCap;
        }
        fast->groundEnemyStrikersByTmpl.assign(tmplCount, 0);
        for (std::size_t ti = 0; ti < tmplCount; ++ti)
        {
            const auto & tmpl = m_input.templates[ti];
            std::int32_t strikers = 0;
            for (const auto & enemy : m_input.enemies)
            {
                if (enemy.hp > 0.0 && enemy.canMoveAndFire && !enemy.bypassesGroundScreen &&
                    !(enemy.canCapture && enemy.replacementCost <= tmpl.cost) && enemy.spawnDelayTurns <= 0)
                {
                    ++strikers;
                }
            }
            fast->groundEnemyStrikersByTmpl[ti] = strikers;
        }

        // Precompute static indirect zone-denial targets and ring costs per buildable (siteIdx, tmplIdx).
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);
        fast->indirectZoneTargets.resize(siteCount * tmplCount);
        if (!m_input.properties.empty() || !m_input.ownStrategicLoss.empty())
        {
            const std::int32_t capTurns = std::max<std::int32_t>(
                1, (m_input.capturePointsToCapture + static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP) - 1) /
                       static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP));
            struct RawZoneTarget
            {
                TilePoint tile{INVALID_TILE};
                MilliFunds neutralIncome{0};
                double neutralStake{0.0};
                MilliFunds ownLoss{0};
                std::vector<std::size_t> occupyingEnemies;
            };
            std::vector<RawZoneTarget> contestedTargets;
            const auto addIfContested = [&](TilePoint targetTile, MilliFunds neutralIncome, double neutralStake,
                                            MilliFunds ownLoss, std::int32_t maxCapDist) {
                if (targetTile == INVALID_TILE) return;
                bool contested = false;
                std::vector<std::size_t> occ;
                for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                {
                    const auto & e = m_input.enemies[ei];
                    if (e.hp <= 0.0 || e.tile == INVALID_TILE) continue;
                    if (e.tile == targetTile)
                        occ.push_back(ei);
                    if (e.canCapture && enemyAttackTurnsToTile(ei, targetTile) <= maxCapDist)
                        contested = true;
                }
                if (contested)
                    contestedTargets.push_back({targetTile, neutralIncome, neutralStake, ownLoss, std::move(occ)});
            };
            for (const auto & prop : m_input.properties)
            {
                if (prop.income <= 0 || prop.owner != OwnerSign::Neutral) continue;
                const double stake =
                    static_cast<double>(prop.income * static_cast<MilliFunds>(H)) / static_cast<double>(capTurns);
                addIfContested(prop.tile, prop.income, stake, 0, 2);
            }
            for (const auto & [coords, ownLoss] : m_input.ownStrategicLoss)
            {
                if (ownLoss <= 0) continue;
                addIfContested({coords.first, coords.second}, 0, 0.0, ownLoss, 1);
            }
            if (!contestedTargets.empty())
            {
                std::vector<std::size_t> groundDirectEnemies;
                for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                {
                    const auto & e = m_input.enemies[ei];
                    if (e.hp > 0.0 && e.canMoveAndFire && !e.bypassesGroundScreen && e.maxRange <= 1 && !e.canCapture)
                        groundDirectEnemies.push_back(ei);
                }
                const auto tileSafeUnscreened = [&](TilePoint sq, TilePoint targetTile) -> bool {
                    if (groundDirectEnemies.empty()) return false;
                    for (const std::size_t ei : groundDirectEnemies)
                    {
                        const std::int32_t toTarget = enemyAttackTurnsToTile(ei, targetTile);
                        const std::int32_t toSq = enemyAttackTurnsToTile(ei, sq);
                        if (toSq <= 1) return false;
                        if (toTarget < UNIFIED_PROD_UNREACHABLE_TURNS && toSq < toTarget + 2) return false;
                    }
                    return true;
                };
                for (std::size_t si = 0; si < siteCount; ++si)
                {
                    for (const int tiInt : m_input.sites[si].buildableTemplateIndices)
                    {
                        if (tiInt < 0 || tiInt >= static_cast<int>(tmplCount)) continue;
                        const std::size_t ti = static_cast<std::size_t>(tiInt);
                        const auto & tmpl = m_input.templates[ti];
                        if (!tmpl.hasWeapons || tmpl.canMoveAndFire || tmpl.maxRange <= 1 || tmpl.movementPoints <= 0)
                            continue;
                        const bool useStepped = tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(gridCount) &&
                            m_input.grids[static_cast<std::size_t>(tmpl.gridId)].maxEdgeCost() > 1;
                        const auto * tsPtr = useStepped
                            ? getTurnSteppedTurns(tmpl.gridId, m_input.sites[si].tile, tmpl.movementPoints) : nullptr;
                        const auto * fwdPtr = tsPtr == nullptr ? getSiteForward(tmpl.gridId, static_cast<int>(si)) : nullptr;
                        if (tsPtr == nullptr && fwdPtr == nullptr) continue;
                        const std::int32_t minR = std::max<std::int32_t>(1, tmpl.minRange);
                        const std::int32_t maxR = std::max<std::int32_t>(minR, tmpl.maxRange);
                        auto & zoneList = fast->indirectZoneTargets[si * tmplCount + ti];
                        for (const auto & rt : contestedTargets)
                        {
                            const double stake = rt.ownLoss > 0
                                ? static_cast<double>(std::min(rt.ownLoss, tmpl.cost)) / static_cast<double>(capTurns)
                                : rt.neutralStake;
                            if (stake <= 0.0) continue;
                            const int x0 = std::max(0, rt.tile.x - maxR);
                            const int x1 = std::min(m_input.width - 1, rt.tile.x + maxR);
                            const int y0 = std::max(0, rt.tile.y - maxR);
                            const int y1 = std::min(m_input.height - 1, rt.tile.y + maxR);
                            std::int32_t bestScreened = UNIFIED_PROD_UNREACHABLE_TURNS;
                            std::int32_t bestUnscreened = UNIFIED_PROD_UNREACHABLE_TURNS;
                            for (int y = y0; y <= y1; ++y)
                            {
                                for (int x = x0; x <= x1; ++x)
                                {
                                    const int d = manhattanDistance({x, y}, rt.tile);
                                    if (d < minR || d > maxR) continue;
                                    const std::size_t cell =
                                        static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) +
                                        static_cast<std::size_t>(x);
                                    std::int32_t mt = UNIFIED_PROD_UNREACHABLE_TURNS;
                                    if (tsPtr != nullptr)
                                    {
                                        if (cell < tsPtr->size()) mt = (*tsPtr)[cell];
                                    }
                                    else if (cell < fwdPtr->size() && (*fwdPtr)[cell] < std::numeric_limits<std::int32_t>::max())
                                    {
                                        const std::int32_t fc = (*fwdPtr)[cell];
                                        mt = fc == 0 ? 0 : (fc + tmpl.movementPoints - 1) / tmpl.movementPoints;
                                    }
                                    if (mt >= UNIFIED_PROD_UNREACHABLE_TURNS) continue;
                                    if (mt < bestScreened) bestScreened = mt;
                                    if (mt < bestUnscreened && tileSafeUnscreened({x, y}, rt.tile))
                                        bestUnscreened = mt;
                                }
                            }
                            const MilliFunds neutralInc = rt.ownLoss > 0 ? 0 : rt.neutralIncome;
                            if (bestScreened < UNIFIED_PROD_UNREACHABLE_TURNS ||
                                bestUnscreened < UNIFIED_PROD_UNREACHABLE_TURNS)
                            {
                                zoneList.push_back({stake, neutralInc, bestScreened, bestUnscreened, rt.occupyingEnemies});
                            }
                        }
                    }
                }
            }
        }

        // Precompute static own-site capper walk-floor base (offset by spawnTurn inside evaluateTransportGain).
        fast->ownSiteCapperWalkFloorBase.assign(propCount, UNIFIED_PROD_UNREACHABLE_TURNS);
        fast->anyOwnCapperFactory = false;
        fast->bestOwnCapperRate = static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP);
        for (const auto & lp : m_input.friendlyPassengers)
        {
            if (lp.canCapture && lp.captureRate > fast->bestOwnCapperRate)
                fast->bestOwnCapperRate = lp.captureRate;
        }
        for (std::size_t si = 0; si < siteCount; ++si)
        {
            const auto & ownS = m_input.sites[si];
            if (ownS.owner != OwnerSign::Ours) continue;
            for (const int cti : ownS.buildableTemplateIndices)
            {
                if (cti < 0 || cti >= static_cast<int>(tmplCount)) continue;
                const auto & cTmpl = m_input.templates[static_cast<std::size_t>(cti)];
                if (!cTmpl.canCapture || cTmpl.captureRate <= 0 || cTmpl.movementPoints <= 0) continue;
                fast->anyOwnCapperFactory = true;
                fast->bestOwnCapperRate = std::max(fast->bestOwnCapperRate, cTmpl.captureRate);
                const std::int32_t capTurns = std::max<std::int32_t>(
                    1, (m_input.capturePointsToCapture + cTmpl.captureRate - 1) / cTmpl.captureRate);
                const std::int32_t maxWalkTurns = std::max(m_input.horizonTurns, MAX_MAP_REACH_HORIZON);
                for (std::size_t pi = 0; pi < propCount; ++pi)
                {
                    const std::int32_t wt = travelTurnsSiteToProp(static_cast<int>(si), static_cast<int>(pi), cTmpl);
                    if (wt < maxWalkTurns)
                        fast->ownSiteCapperWalkFloorBase[pi] = std::min(
                            fast->ownSiteCapperWalkFloorBase[pi], 1 + std::max<std::int32_t>(0, wt - 1) + capTurns);
                }
            }
        }

        // 3. Precompute static multi-modal ferry geometry for transport templates (kept gated until after site surplus).
        m_ferryHorizon = m_input.horizonTurns;
        fast->transportBySiteTmpl.resize(siteCount * tmplCount);
        fast->liveTransportClaimTurns.assign(propCount, UNIFIED_PROD_UNREACHABLE_TURNS);
        fast->anyTransportTemplate = std::ranges::any_of(m_input.templates, [](const ProductionUnitTemplate & t) {
            return t.isTransporter && t.loadingPlace > 0 && t.movementPoints > 0 && t.gridId >= 0;
        });
        fast->tmplCarriesCombat.assign(tmplCount, 0);
        fast->anyCombatTransportTemplate = false;
        if (fast->anyTransportTemplate)
        {
            for (std::size_t ti = 0; ti < tmplCount; ++ti)
            {
                const auto & trTmpl = m_input.templates[ti];
                if (!trTmpl.isTransporter || trTmpl.loadingPlace <= 0 || trTmpl.movementPoints <= 0 ||
                    trTmpl.gridId < 0 || trTmpl.gridId >= static_cast<int>(gridCount))
                    continue;
                for (std::size_t cti = 0; cti < tmplCount; ++cti)
                {
                    const auto & ct = m_input.templates[cti];
                    if (!ct.hasWeapons || ct.canCapture || ct.cost <= 0 || ct.gridId < 0 || ct.movementPoints <= 0)
                        continue;
                    const bool compat = (!trTmpl.hasExplicitTransportList && trTmpl.transportableTemplateIndices.empty())
                        ? (!ct.bypassesGroundDefense && (ct.unitType & GameEnums::UnitType_Naval) == 0)
                        : (std::ranges::find(trTmpl.transportableTemplateIndices, static_cast<int>(cti)) !=
                           trTmpl.transportableTemplateIndices.end());
                    if (compat)
                    {
                        fast->tmplCarriesCombat[ti] = 1;
                        fast->anyCombatTransportTemplate = true;
                        break;
                    }
                }
            }
        }
        if (fast->anyTransportTemplate && m_input.width > 0 && m_input.height > 0)
        {
            const std::size_t cells = cellCount;
            const auto cellIdxOf = [&](TilePoint t) -> std::size_t {
                return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                       static_cast<std::size_t>(t.x);
            };
            std::map<std::pair<int, std::int32_t>, std::vector<std::vector<std::int32_t>>> propRevTurnsByGridMp;
            const auto ensurePropRevTurns = [&](int gId, std::int32_t mp) {
                const std::int32_t effMp = std::max<std::int32_t>(1, mp);
                const std::pair<int, std::int32_t> key{gId, effMp};
                if (gId < 0 || gId >= static_cast<int>(gridCount) || propRevTurnsByGridMp.contains(key))
                    return;
                auto & vec = propRevTurnsByGridMp[key];
                vec.resize(propCount);
                for (std::size_t pi = 0; pi < propCount; ++pi)
                {
                    const std::array<TilePoint, 1> pt{m_input.properties[pi].tile};
                    vec[pi] = buildReverseTurnSteppedTurns(gId, pt, 0, 0, effMp);
                }
            };
            std::map<int, std::vector<std::int32_t>> enemyRevByGrid;
            std::vector<TilePoint> liveEnemyTiles;
            MilliFunds maxLiveEnemyCap = 0;
            for (const auto & e : m_input.enemies)
            {
                if (e.hp > 0.0 && !e.isProjected && e.tile != INVALID_TILE && e.replacementCost > 0)
                {
                    liveEnemyTiles.push_back(e.tile);
                    const MilliFunds cap = static_cast<MilliFunds>(std::llround(
                        static_cast<double>(e.replacementCost) * (e.hp / UNIFIED_PROD_FULL_HP)));
                    maxLiveEnemyCap = std::max(maxLiveEnemyCap, cap);
                }
            }
            const auto ensureEnemyRev = [&](int gId) {
                if (gId < 0 || gId >= static_cast<int>(gridCount) ||
                    enemyRevByGrid.contains(gId) || liveEnemyTiles.empty())
                    return;
                enemyRevByGrid[gId] = buildReverseDistances(gId, liveEnemyTiles, 1, 1);
            };

            std::map<int, std::vector<TilePoint>> capperFactoryTiles;
            for (const auto & s : m_input.sites)
            {
                if (s.owner != OwnerSign::Ours) continue;
                for (const int ti : s.buildableTemplateIndices)
                {
                    if (ti >= 0 && ti < static_cast<int>(tmplCount) && m_input.templates[static_cast<std::size_t>(ti)].canCapture)
                        capperFactoryTiles[ti].push_back(s.tile);
                }
            }
            fast->liveCapperWalkFloor.assign(propCount, UNIFIED_PROD_UNREACHABLE_TURNS);
            std::vector<const std::vector<std::int32_t> *> livePassengerFwd(m_input.friendlyPassengers.size(), nullptr);
            for (std::size_t li = 0; li < m_input.friendlyPassengers.size(); ++li)
            {
                const auto & lp = m_input.friendlyPassengers[li];
                if (lp.gridId >= 0 && lp.gridId < static_cast<int>(gridCount) && lp.tile != INVALID_TILE)
                {
                    livePassengerFwd[li] = getTileForward(lp.gridId, lp.tile);
                    if (lp.canCapture && lp.movementPoints > 0 && livePassengerFwd[li] != nullptr)
                    {
                        const auto & lf = *livePassengerFwd[li];
                        const std::int32_t rate = std::max<std::int32_t>(
                            1, lp.captureRate > 0 ? lp.captureRate : static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP));
                        const std::int32_t capTurns = std::max<std::int32_t>(
                            1, (m_input.capturePointsToCapture + rate - 1) / rate);
                        for (std::size_t pi = 0; pi < propCount; ++pi)
                        {
                            const std::size_t pIdx = cellIdxOf(m_input.properties[pi].tile);
                            const std::int32_t mt = exactMoveTurns(lp.gridId, lp.tile, pIdx, lp.movementPoints, &lf);
                            if (mt < UNIFIED_PROD_UNREACHABLE_TURNS)
                            {
                                const std::int32_t wt = std::max<std::int32_t>(0, mt - 1);
                                fast->liveCapperWalkFloor[pi] = std::min(fast->liveCapperWalkFloor[pi], wt + capTurns);
                            }
                        }
                    }
                }
            }

            fast->sc->propDropsByTrTmpl.assign(tmplCount, {});
            fast->sc->bestCapTiByTrTmpl.assign(tmplCount, -1);
            for (std::size_t ti = 0; ti < tmplCount; ++ti)
            {
                const auto & trTmpl = m_input.templates[ti];
                if (!trTmpl.isTransporter || trTmpl.loadingPlace <= 0 || trTmpl.movementPoints <= 0 ||
                    trTmpl.gridId < 0 || trTmpl.gridId >= static_cast<int>(gridCount))
                    continue;
                const auto & trGrid = m_input.grids[static_cast<std::size_t>(trTmpl.gridId)];
                const auto canLoadCell = [&](TilePoint t) -> bool {
                    if (!tileEnterable(trGrid, t)) return false;
                    const std::size_t idx = cellIdxOf(t);
                    return trTmpl.canLoadAtCell.empty() || (idx < trTmpl.canLoadAtCell.size() && trTmpl.canLoadAtCell[idx] != 0);
                };
                const auto canUnloadCell = [&](TilePoint t) -> bool {
                    if (!tileEnterable(trGrid, t)) return false;
                    const std::size_t idx = cellIdxOf(t);
                    return trTmpl.canUnloadAtCell.empty() || (idx < trTmpl.canUnloadAtCell.size() && trTmpl.canUnloadAtCell[idx] != 0);
                };

                int bestCapTi = -1;
                for (const int cti : trTmpl.transportableTemplateIndices)
                {
                    if (cti < 0 || cti >= static_cast<int>(tmplCount)) continue;
                    const auto & ct = m_input.templates[static_cast<std::size_t>(cti)];
                    if (!ct.canCapture || ct.gridId < 0 || ct.movementPoints <= 0) continue;
                    if (bestCapTi < 0 || ct.cost < m_input.templates[static_cast<std::size_t>(bestCapTi)].cost)
                        bestCapTi = cti;
                }
                if (bestCapTi < 0 && !trTmpl.hasExplicitTransportList && trTmpl.transportableTemplateIndices.empty())
                {
                    for (std::size_t cti = 0; cti < tmplCount; ++cti)
                    {
                        const auto & ct = m_input.templates[cti];
                        if (ct.canCapture && ct.gridId >= 0 && ct.movementPoints > 0)
                        {
                            bestCapTi = static_cast<int>(cti);
                            break;
                        }
                    }
                }
                const auto canCarryTemplate = [&](int candTi) -> bool {
                    if (!trTmpl.hasExplicitTransportList && trTmpl.transportableTemplateIndices.empty())
                        return candTi >= 0 && candTi < static_cast<int>(tmplCount) &&
                               !m_input.templates[static_cast<std::size_t>(candTi)].bypassesGroundDefense &&
                               (m_input.templates[static_cast<std::size_t>(candTi)].unitType & GameEnums::UnitType_Naval) == 0;
                    return std::ranges::find(trTmpl.transportableTemplateIndices, candTi) !=
                           trTmpl.transportableTemplateIndices.end();
                };

                // Collect closest drop tiles per property in O(W * H * P) preserving exact (y, x) insertion order.
                std::vector<std::vector<std::pair<TilePoint, std::int32_t>>> propDrops(propCount);
                if (bestCapTi >= 0)
                {
                    const auto & capTmpl = m_input.templates[static_cast<std::size_t>(bestCapTi)];
                    const std::int32_t capMove = std::max<std::int32_t>(1, capTmpl.movementPoints);
                    ensurePropRevTurns(capTmpl.gridId, capMove);
                    const auto & capGrid = m_input.grids[static_cast<std::size_t>(capTmpl.gridId)];
                    const auto & revTable = propRevTurnsByGridMp[{capTmpl.gridId, capMove}];
                    for (int y = 0; y < m_input.height; ++y)
                    {
                        for (int x = 0; x < m_input.width; ++x)
                        {
                            const TilePoint d{x, y};
                            if (!canUnloadCell(d) || !tileEnterable(capGrid, d))
                                continue;
                            std::array<std::size_t, ENTRY_DIRECTION_COUNT> validU{};
                            int validCount = 0;
                            for (const EntryDirection dir : ENTRY_DIRECTIONS)
                            {
                                const StepVector st = entryStep(dir);
                                const TilePoint u{x + st.dx, y + st.dy};
                                if (u.x >= 0 && u.x < m_input.width && u.y >= 0 && u.y < m_input.height &&
                                    tileEnterable(capGrid, u))
                                {
                                    validU[static_cast<std::size_t>(validCount++)] = cellIdxOf(u);
                                }
                            }
                            if (validCount == 0)
                                continue;
                            for (std::size_t pi = 0; pi < propCount; ++pi)
                            {
                                const auto & rev = revTable[pi];
                                std::int32_t minWalkTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                                for (int k = 0; k < validCount; ++k)
                                {
                                    const std::size_t uIdx = validU[static_cast<std::size_t>(k)];
                                    if (uIdx < rev.size() && rev[uIdx] < minWalkTurns)
                                        minWalkTurns = rev[uIdx];
                                }
                                if (minWalkTurns < UNIFIED_PROD_UNREACHABLE_TURNS)
                                {
                                    const std::int32_t walkTurns = std::max<std::int32_t>(0, minWalkTurns - 1);
                                    propDrops[pi].emplace_back(d, walkTurns);
                                }
                            }
                        }
                    }
                    const std::int32_t trMove = std::max<std::int32_t>(1, trTmpl.movementPoints);
                    std::map<std::size_t, std::vector<std::int32_t>> trRevTurnsByDropCell;
                    for (auto & list : propDrops)
                    {
                        if (list.size() <= 1)
                            continue;
                        std::ranges::sort(list, [](const auto & a, const auto & b) {
                            return std::tuple{a.second, a.first.x, a.first.y} <
                                   std::tuple{b.second, b.first.x, b.first.y};
                        });
                        std::vector<std::uint8_t> dom(list.size(), 0);
                        std::vector<std::pair<TilePoint, std::int32_t>> kept;
                        kept.reserve(list.size());
                        for (std::size_t i = 0; i < list.size(); ++i)
                        {
                            if (dom[i] != 0)
                                continue;
                            kept.push_back(list[i]);
                            bool anyHigher = false;
                            for (std::size_t j = i + 1; j < list.size(); ++j)
                            {
                                if (dom[j] == 0 && list[j].second > list[i].second)
                                {
                                    anyHigher = true;
                                    break;
                                }
                            }
                            if (!anyHigher)
                                continue;
                            const std::size_t iCell = cellIdxOf(list[i].first);
                            auto revIt = trRevTurnsByDropCell.find(iCell);
                            if (revIt == trRevTurnsByDropCell.end())
                            {
                                const std::array<TilePoint, 1> pt{list[i].first};
                                revIt = trRevTurnsByDropCell.emplace(
                                    iCell, buildReverseTurnSteppedTurns(trTmpl.gridId, pt, 0, 0, trMove)).first;
                            }
                            const auto & d1Rev = revIt->second;
                            if (d1Rev.size() < cells)
                                continue;
                            for (std::size_t j = i + 1; j < list.size(); ++j)
                            {
                                if (dom[j] != 0 || list[j].second <= list[i].second)
                                    continue;
                                const std::int32_t sailDelta = d1Rev[cellIdxOf(list[j].first)];
                                if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                if (list[i].second + sailDelta <= list[j].second)
                                    dom[j] = 1;
                            }
                        }
                        list = std::move(kept);
                    }
                    fast->sc->bestCapTiByTrTmpl[ti] = bestCapTi;
                    fast->sc->propDropsByTrTmpl[ti] = propDrops;
                }

                std::vector<std::size_t> compatLiveCapperIdx;
                std::vector<std::size_t> strandedCombatIdx;
                for (std::size_t li = 0; li < m_input.friendlyPassengers.size(); ++li)
                {
                    const auto & lp = m_input.friendlyPassengers[li];
                    if (lp.templateIndex >= 0 && !canCarryTemplate(lp.templateIndex))
                        continue;
                    if (lp.canCapture)
                    {
                        compatLiveCapperIdx.push_back(li);
                    }
                    else if (lp.templateIndex < 0 && lp.hasWeapons && lp.liveCapital > 0 && lp.gridId >= 0 && !liveEnemyTiles.empty())
                    {
                        ensureEnemyRev(lp.gridId);
                        const auto & eRev = enemyRevByGrid[lp.gridId];
                        const std::size_t pIdx = cellIdxOf(lp.tile);
                        if (pIdx < eRev.size() && eRev[pIdx] >= std::numeric_limits<std::int32_t>::max())
                            strandedCombatIdx.push_back(li);
                    }
                }

                for (std::size_t si = 0; si < siteCount; ++si)
                {
                    const auto & site = m_input.sites[si];
                    if (std::ranges::find(site.buildableTemplateIndices, static_cast<int>(ti)) ==
                        site.buildableTemplateIndices.end())
                        continue;
                    auto & tsd = fast->transportBySiteTmpl[si * tmplCount + ti];
                    tsd.compatibleLiveCappers = static_cast<std::int32_t>(compatLiveCapperIdx.size());
                    tsd.repCapperCost = bestCapTi >= 0 ? m_input.templates[static_cast<std::size_t>(bestCapTi)].cost : 0;
                    tsd.hasOwnCapperFactory = bestCapTi >= 0 && capperFactoryTiles.contains(bestCapTi) &&
                                              !capperFactoryTiles[bestCapTi].empty();
                    for (const auto & liveTr : m_input.friendlyTransports)
                    {
                        if (liveTr.loadingPlace <= 0 || liveTr.templateIndex < 0 ||
                            liveTr.templateIndex >= static_cast<int>(tmplCount))
                            continue;
                        const std::int32_t freeSlots = std::max<std::int32_t>(0, liveTr.loadingPlace - liveTr.loadedCount);
                        if (freeSlots <= 0)
                            continue;
                        const auto & lTmpl = m_input.templates[static_cast<std::size_t>(liveTr.templateIndex)];
                        const bool sameCapRole = (liveTr.templateIndex == static_cast<int>(ti)) ||
                            (bestCapTi >= 0 && ((!lTmpl.hasExplicitTransportList && lTmpl.transportableTemplateIndices.empty()) ||
                                std::ranges::find(lTmpl.transportableTemplateIndices, bestCapTi) !=
                                    lTmpl.transportableTemplateIndices.end()));
                        if (sameCapRole)
                        {
                            ++tsd.liveCompatibleTransportCount;
                            tsd.liveCompatibleTransportSlots += freeSlots;
                        }
                    }
                    // Precompute static site spawn-pad intercept loss for this transport template.
                    MilliFunds maxInterceptLoss = 0;
                    for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                    {
                        const auto & enemy = m_input.enemies[ei];
                        if (enemy.hp <= 0.0 || enemy.isProjected || enemy.replacementCost <= 0)
                            continue;
                        const double strike = (ei < trTmpl.enemyFirstStrikeVsMe.size() && enemyCanStrikeTemplate(trTmpl, ei, enemy))
                            ? trTmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                        if (strike <= 0.0) continue;
                        if (enemyAttackTurnsToTile(ei, site.tile) > 2) continue;
                        const double hitHp = std::min(
                            UNIFIED_PROD_FULL_HP,
                            (strike * (enemy.hp / UNIFIED_PROD_FULL_HP)) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        const MilliFunds loss = static_cast<MilliFunds>(std::llround(
                            (static_cast<double>(trTmpl.cost) * hitHp) / UNIFIED_PROD_FULL_HP));
                        maxInterceptLoss = std::max(maxInterceptLoss, loss);
                    }
                    tsd.maxInterceptLoss = maxInterceptLoss;

                    const auto * trFromSitePtr = getSiteForward(trTmpl.gridId, static_cast<int>(si));
                    if (trFromSitePtr == nullptr || trFromSitePtr->size() < cells)
                        continue;
                    const auto & trFromSite = *trFromSitePtr;

                    if (bestCapTi >= 0 && (tsd.compatibleLiveCappers > 0 || tsd.hasOwnCapperFactory))
                    {
                        const auto & capTmpl = m_input.templates[static_cast<std::size_t>(bestCapTi)];
                        const auto & capGrid = m_input.grids[static_cast<std::size_t>(capTmpl.gridId)];
                        struct EmbarkChoice
                        {
                            TilePoint tile{INVALID_TILE};
                            std::int32_t meetTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
                        };
                        std::vector<EmbarkChoice> embarks;
                        std::vector<std::pair<TilePoint, const std::vector<std::int32_t> *>> capFactoryFwds;
                        if (tsd.hasOwnCapperFactory)
                        {
                            for (std::size_t fsi = 0; fsi < siteCount; ++fsi)
                            {
                                if (m_input.sites[fsi].owner != OwnerSign::Ours) continue;
                                if (std::ranges::find(m_input.sites[fsi].buildableTemplateIndices, bestCapTi) ==
                                    m_input.sites[fsi].buildableTemplateIndices.end())
                                    continue;
                                if (const auto * fPtr = getSiteForward(capTmpl.gridId, static_cast<int>(fsi)))
                                    capFactoryFwds.emplace_back(m_input.sites[fsi].tile, fPtr);
                            }
                        }
                        const TilePoint trSiteTile = m_input.sites[si].tile;
                        for (int y = 0; y < m_input.height; ++y)
                        {
                            for (int x = 0; x < m_input.width; ++x)
                            {
                                const TilePoint e{x, y};
                                if (!canLoadCell(e) || !tileEnterable(capGrid, e))
                                    continue;
                                const std::size_t eIdx = cellIdxOf(e);
                                const std::int32_t trT = exactMoveTurns(
                                    trTmpl.gridId, trSiteTile, eIdx, trTmpl.movementPoints, &trFromSite);
                                if (trT >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                const std::int32_t trReadyToSail = (trT == 0) ? 1 : (trT + 1);
                                std::int32_t bestCapT = UNIFIED_PROD_UNREACHABLE_TURNS;
                                for (const std::size_t li : compatLiveCapperIdx)
                                {
                                    const auto * lf = livePassengerFwd[li];
                                    if (lf != nullptr && eIdx < lf->size() && (*lf)[eIdx] < std::numeric_limits<std::int32_t>::max())
                                    {
                                        const auto & lp = m_input.friendlyPassengers[li];
                                        const std::int32_t mv = std::max<std::int32_t>(1, lp.movementPoints);
                                        const std::int32_t wt = exactMoveTurns(lp.gridId, lp.tile, eIdx, mv, lf);
                                        if (wt < UNIFIED_PROD_UNREACHABLE_TURNS)
                                            bestCapT = std::min(bestCapT, std::max<std::int32_t>(1, wt));
                                    }
                                }
                                if (bestCapT >= UNIFIED_PROD_UNREACHABLE_TURNS && !capFactoryFwds.empty())
                                {
                                    for (const auto & [fTile, cf] : capFactoryFwds)
                                    {
                                        if (eIdx < cf->size() && (*cf)[eIdx] < std::numeric_limits<std::int32_t>::max())
                                        {
                                            const std::int32_t wt = exactMoveTurns(
                                                capTmpl.gridId, fTile, eIdx, capTmpl.movementPoints, cf);
                                            if (wt < UNIFIED_PROD_UNREACHABLE_TURNS)
                                                bestCapT = std::min(bestCapT, std::max<std::int32_t>(1, wt));
                                        }
                                    }
                                }
                                if (bestCapT < UNIFIED_PROD_UNREACHABLE_TURNS)
                                    embarks.push_back({e, std::max(trReadyToSail, bestCapT)});
                            }
                        }
                        std::ranges::sort(embarks, [](const EmbarkChoice & a, const EmbarkChoice & b) {
                            return std::tuple{a.meetTurns, a.tile.x, a.tile.y} <
                                   std::tuple{b.meetTurns, b.tile.x, b.tile.y};
                        });
                        tsd.embarkTiles.reserve(embarks.size());
                        for (const auto & em : embarks)
                            tsd.embarkTiles.push_back(em.tile);

                        const std::int32_t trMove = std::max<std::int32_t>(1, trTmpl.movementPoints);
                        std::vector<EmbarkChoice> keptEmbarks;
                        std::vector<const std::vector<std::int32_t> *> embarkFwd;
                        keptEmbarks.reserve(embarks.size());
                        embarkFwd.reserve(embarks.size());
                        std::vector<std::uint8_t> domEm(embarks.size(), 0);
                        for (std::size_t i = 0; i < embarks.size(); ++i)
                        {
                            if (domEm[i] != 0)
                                continue;
                            const auto * ef = getTileForward(trTmpl.gridId, embarks[i].tile);
                            keptEmbarks.push_back(embarks[i]);
                            embarkFwd.push_back(ef);
                            if (ef == nullptr || ef->size() < cells)
                                continue;
                            for (std::size_t j = i + 1; j < embarks.size(); ++j)
                            {
                                if (domEm[j] != 0 || embarks[j].meetTurns <= embarks[i].meetTurns)
                                    continue;
                                const std::int32_t sailDelta = exactMoveTurns(
                                    trTmpl.gridId, embarks[i].tile, cellIdxOf(embarks[j].tile), trMove, ef);
                                if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                if (embarks[i].meetTurns + sailDelta <= embarks[j].meetTurns)
                                    domEm[j] = 1;
                            }
                        }
                        embarks = std::move(keptEmbarks);

                        for (std::size_t pi = 0; pi < propCount; ++pi)
                        {
                            if (propDrops[pi].empty()) continue;
                            std::int32_t bestArrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                            std::int32_t bestRoundTrip = UNIFIED_PROD_UNREACHABLE_TURNS;
                            for (std::size_t ei = 0; ei < embarks.size(); ++ei)
                            {
                                const auto * ef = embarkFwd[ei];
                                if (ef == nullptr) continue;
                                for (const auto & [dTile, walkTurns] : propDrops[pi])
                                {
                                    const std::size_t dIdx = cellIdxOf(dTile);
                                    const std::int32_t rawSail = exactMoveTurns(
                                        trTmpl.gridId, embarks[ei].tile, dIdx, trTmpl.movementPoints, ef);
                                    if (rawSail >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                        continue;
                                    const std::int32_t sailTurns = std::max<std::int32_t>(1, rawSail);
                                    // Unmoved transport loads, drives sailTurns, and unloads on the same turn; capper acts next turn.
                                    const std::int32_t arrive = embarks[ei].meetTurns + sailTurns + walkTurns;
                                    if (arrive < bestArrive)
                                    {
                                        bestArrive = arrive;
                                        bestRoundTrip = sailTurns * 2;
                                    }
                                }
                            }
                            if (bestArrive < UNIFIED_PROD_UNREACHABLE_TURNS)
                            {
                                tsd.capperLegs.push_back({
                                    static_cast<std::int32_t>(pi),
                                    bestArrive,
                                    bestRoundTrip,
                                    capTmpl.gridId,
                                    std::max<std::int32_t>(1, capTmpl.movementPoints),
                                    std::max<std::int32_t>(1, capTmpl.captureRate > 0 ? capTmpl.captureRate : static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP)),
                                });
                            }
                        }
                    }

                    if (!strandedCombatIdx.empty() && maxLiveEnemyCap > 0)
                    {
                        MilliFunds totalCombatUnlock = 0;
                        std::int32_t minCArrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                        std::int32_t slotsUsed = 0;
                        for (const std::size_t li : strandedCombatIdx)
                        {
                            if (slotsUsed >= trTmpl.loadingPlace)
                                break;
                            const auto & lp = m_input.friendlyPassengers[li];
                            const auto & pGrid = m_input.grids[static_cast<std::size_t>(lp.gridId)];
                            const auto & eRev = enemyRevByGrid[lp.gridId];
                            const auto * pFwdPtr = livePassengerFwd[li];
                            if (pFwdPtr == nullptr) continue;
                            const auto & pFwd = *pFwdPtr;
                            std::int32_t bestEmbarkT = UNIFIED_PROD_UNREACHABLE_TURNS;
                            TilePoint bestEmbark = INVALID_TILE;
                            for (int y = 0; y < m_input.height; ++y)
                            {
                                for (int x = 0; x < m_input.width; ++x)
                                {
                                    const TilePoint e{x, y};
                                    if (!canLoadCell(e) || !tileEnterable(pGrid, e)) continue;
                                    const std::size_t eIdx = cellIdxOf(e);
                                    const std::int32_t tTr = exactMoveTurns(
                                        trTmpl.gridId, m_input.sites[si].tile, eIdx, trTmpl.movementPoints, &trFromSite);
                                    const std::int32_t tP = exactMoveTurns(
                                        lp.gridId, lp.tile, eIdx, std::max<std::int32_t>(1, lp.movementPoints), &pFwd);
                                    if (tTr >= UNIFIED_PROD_UNREACHABLE_TURNS || tP >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                        continue;
                                    const std::int32_t mt = std::max(tTr, tP);
                                    if (mt < bestEmbarkT)
                                    {
                                        bestEmbarkT = mt;
                                        bestEmbark = e;
                                    }
                                }
                            }
                            if (bestEmbark == INVALID_TILE) continue;
                            const auto * eFwdPtr = getTileForward(trTmpl.gridId, bestEmbark);
                            if (eFwdPtr == nullptr) continue;
                            const auto & eFwd = *eFwdPtr;
                            std::int32_t bestArrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                            for (int y = 0; y < m_input.height; ++y)
                            {
                                for (int x = 0; x < m_input.width; ++x)
                                {
                                    const TilePoint d{x, y};
                                    if (!canUnloadCell(d) || !tileEnterable(pGrid, d)) continue;
                                    const std::size_t dIdx = cellIdxOf(d);
                                    const std::int32_t rawSailT = exactMoveTurns(
                                        trTmpl.gridId, bestEmbark, dIdx, trTmpl.movementPoints, &eFwd);
                                    if (rawSailT >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                        continue;
                                    const std::int32_t sailT = std::max<std::int32_t>(1, rawSailT);
                                    for (const EntryDirection dir : ENTRY_DIRECTIONS)
                                    {
                                        const StepVector st = entryStep(dir);
                                        const TilePoint u{x + st.dx, y + st.dy};
                                        if (u.x < 0 || u.x >= m_input.width || u.y < 0 || u.y >= m_input.height ||
                                            !tileEnterable(pGrid, u))
                                            continue;
                                        const std::size_t uIdx = cellIdxOf(u);
                                        if (uIdx >= eRev.size() || eRev[uIdx] >= std::numeric_limits<std::int32_t>::max())
                                            continue;
                                        const std::int32_t walkT = (eRev[uIdx] + std::max<std::int32_t>(1, lp.movementPoints) - 1) /
                                                                   std::max<std::int32_t>(1, lp.movementPoints);
                                        bestArrive = std::min(bestArrive, 1 + bestEmbarkT + sailT + walkT);
                                    }
                                }
                            }
                            if (bestArrive < m_input.horizonTurns)
                            {
                                const MilliFunds stake = std::min(lp.liveCapital, maxLiveEnemyCap);
                                totalCombatUnlock += (stake * static_cast<MilliFunds>(m_input.horizonTurns - bestArrive)) /
                                                     std::max<std::int32_t>(1, m_input.horizonTurns);
                                minCArrive = std::min(minCArrive, bestArrive);
                                tsd.combatUnlockEntries.emplace_back(stake, bestArrive);
                                ++slotsUsed;
                            }
                        }
                        tsd.combatFerryGain = totalCombatUnlock;
                        tsd.minCombatArriveTurns = minCArrive;
                    }
                }
            }
        }

        {
            FastCache::ScopedTimer dynTimer(fast->prof.enabled, &fast->prof.preDynNs);
            recomputeDynamicTables();
        }
    }

    void UnifiedProductionModel::recomputeDynamicTables()
    {
        if (!valid() || !m_fast)
            return;
        auto & fast = *m_fast;
        const std::size_t siteCount = fast.siteCount;
        const std::size_t tmplCount = fast.tmplCount;
        const std::size_t propCount = m_input.properties.size();
        const std::size_t enemyCount = m_input.enemies.size();
        const std::int32_t H = std::max<std::int32_t>(1, m_input.horizonTurns);

        // 1. Enemy 1-turn threat and undiscounted remaining threat stream from each firing turn.
        m_enemyPerTurnThreat.assign(enemyCount, 0);
        m_enemyThreatFromTurn.assign(
            enemyCount,
            std::vector<MilliFunds>(static_cast<std::size_t>(std::max<std::int32_t>(2, H + 1)), 0));
        std::vector<int> ownBuildable;
        MilliFunds minOwnCost = 0;
        for (const auto & site : m_input.sites)
        {
            if (site.owner != OwnerSign::Ours) continue;
            for (const int ti : site.buildableTemplateIndices)
            {
                if (ti < 0 || ti >= static_cast<int>(tmplCount)) continue;
                const MilliFunds tc = m_input.templates[static_cast<std::size_t>(ti)].cost;
                if (tc > 0 && (minOwnCost == 0 || tc < minOwnCost))
                    minOwnCost = tc;
                if (std::ranges::find(ownBuildable, ti) == ownBuildable.end())
                    ownBuildable.push_back(ti);
            }
        }
        const MilliFunds maxTargetCost = std::max(minOwnCost, m_input.totalFriendlyCombatCapital);
        MilliFunds minPropIncome = 0;
        for (const auto & prop : m_input.properties)
        {
            if (prop.income > 0 && (minPropIncome == 0 || prop.income < minPropIncome))
                minPropIncome = prop.income;
        }
        const bool hasDirectBuildable = std::ranges::any_of(ownBuildable, [&](int ti) {
            return m_input.templates[static_cast<std::size_t>(ti)].canMoveAndFire;
        });
        for (std::size_t ei = 0; ei < enemyCount; ++ei)
        {
            const auto & enemy = m_input.enemies[ei];
            MilliFunds best = std::max<MilliFunds>(0, enemy.perTurnThreat);
            if (best > 0)
            {
                for (std::int32_t ft = 1; ft < H; ++ft)
                {
                    m_enemyThreatFromTurn[ei][static_cast<std::size_t>(ft)] =
                        std::min(enemy.replacementCost, best * (H - ft));
                }
            }
            else if (enemy.hp > 0.0)
            {
                ProductionEnemyUnit fullEnemy = enemy;
                fullEnemy.hp = UNIFIED_PROD_FULL_HP;
                MilliFunds threatSum = 0;
                std::int32_t threatCount = 0;
                std::vector<double> stepThreatAvg(static_cast<std::size_t>(H), 0.0);
                for (const int ti : ownBuildable)
                {
                    const auto & tmpl = m_input.templates[static_cast<std::size_t>(ti)];
                    if (tmpl.cost <= 0 || tmpl.cost > maxTargetCost) continue;
                    if (!tmpl.canMoveAndFire && hasDirectBuildable && m_input.friendlyIndirectCount <= 0) continue;
                    const double eStrike = (ei < tmpl.enemyFirstStrikeVsMe.size() && enemyCanStrikeTemplate(tmpl, ei, enemy))
                        ? tmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                    const double ourCounter = ei < tmpl.counterDamageWhenStruck.size() ? tmpl.counterDamageWhenStruck[ei] : 0.0;
                    const MilliFunds threat = static_cast<MilliFunds>(std::llround(
                        modelEnemyFirstStrikeNetThreat(tmpl, fullEnemy, eStrike, ourCounter)));
                    if (threat <= 0) continue;
                    threatSum += threat;
                    ++threatCount;
                    double simEHp = UNIFIED_PROD_FULL_HP;
                    for (std::int32_t t = 1; t < H && simEHp > 0.0; ++t)
                    {
                        const double ourDef = modelUnitDefenseFactor(tmpl, 0, UNIFIED_PROD_FULL_HP);
                        const double scaledS = eStrike * (simEHp / UNIFIED_PROD_FULL_HP) * ourDef;
                        const double dHp = std::min(UNIFIED_PROD_FULL_HP, scaledS / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        const double uAfter = std::max(0.0, UNIFIED_PROD_FULL_HP - dHp);
                        const double uLoss = (static_cast<double>(tmpl.cost) * dHp) / UNIFIED_PROD_FULL_HP;
                        const double enemyDef = combatDefenseFactor(
                            0, fullEnemy.defenseBonusPct, simEHp,
                            m_input.useAdvanceWars4DamageFormula, m_input.terrainDefensePerStarPct,
                            m_input.hpDefenseReduction);
                        const double cHp = (canDefenderCounter(enemy.minRange, tmpl.minRange, tmpl.maxRange,
                                                               tmpl.canCounterOnRangeAttacks) &&
                                            uAfter > 0.0 && ourCounter > 0.0)
                            ? std::min(simEHp, (ourCounter * (uAfter / UNIFIED_PROD_FULL_HP) * enemyDef) / UNIFIED_PROD_HP_PERCENT_PER_STEP)
                            : 0.0;
                        const double eLoss = (static_cast<double>(enemy.replacementCost) * cHp) / UNIFIED_PROD_FULL_HP;
                        const double netStep = uLoss - eLoss;
                        if (netStep <= 0.0) break;
                        stepThreatAvg[static_cast<std::size_t>(t)] += netStep;
                        simEHp = std::max(0.0, simEHp - cHp);
                    }
                }
                if (threatCount > 0)
                {
                    best = threatSum / threatCount;
                    double suffix = 0.0;
                    for (std::int32_t t = H - 1; t >= 1; --t)
                    {
                        suffix += stepThreatAvg[static_cast<std::size_t>(t)] / static_cast<double>(threatCount);
                        m_enemyThreatFromTurn[ei][static_cast<std::size_t>(t)] = std::min(
                            enemy.replacementCost, static_cast<MilliFunds>(std::llround(suffix)));
                    }
                }
            }
            if (enemy.hp > 0.0 && enemy.canCapture && enemy.captureRate > 0 && minPropIncome > 0)
            {
                const std::int32_t capTurns = std::max<std::int32_t>(
                    1, (m_input.capturePointsToCapture + enemy.captureRate - 1) / enemy.captureRate);
                const MilliFunds capPerTurn = minPropIncome / capTurns;
                best = std::max(best, capPerTurn);
                for (std::int32_t ft = 1; ft < H; ++ft)
                {
                    m_enemyThreatFromTurn[ei][static_cast<std::size_t>(ft)] = std::max(
                        m_enemyThreatFromTurn[ei][static_cast<std::size_t>(ft)],
                        std::min(enemy.replacementCost, capPerTurn * (H - ft)));
                }
            }
            m_enemyPerTurnThreat[ei] = best;
        }
        // Conserve threatened own-property / HQ capture stakes onto the closest uncovered, live-undefended enemy capper.
        if (!m_input.ownProperties.empty() && enemyCount > 0)
        {
            std::vector<ProductionFriendlyCombatUnit> ownDefenders;
            if (!m_input.friendlyCombatUnits.empty())
            {
                ownDefenders = m_input.friendlyCombatUnits;
            }
            else
            {
                for (const auto & lp : m_input.friendlyPassengers)
                {
                    if (!lp.hasWeapons || lp.liveCapital <= 0 || lp.tile == INVALID_TILE)
                        continue;
                    std::int32_t fMinR = 1;
                    std::int32_t fMaxR = 1;
                    bool fMoveFire = true;
                    if (lp.templateIndex >= 0 && lp.templateIndex < static_cast<int>(tmplCount))
                    {
                        const auto & pt = m_input.templates[static_cast<std::size_t>(lp.templateIndex)];
                        fMinR = std::max<std::int32_t>(1, pt.minRange);
                        fMaxR = std::max(fMinR, pt.maxRange);
                        fMoveFire = pt.canMoveAndFire;
                    }
                    ownDefenders.push_back(ProductionFriendlyCombatUnit{
                        .tile = lp.tile, .gridId = lp.gridId, .movementPoints = lp.movementPoints,
                        .minRange = fMinR, .maxRange = fMaxR, .canMoveAndFire = fMoveFire,
                        .canCapture = lp.canCapture, .liveCapital = lp.liveCapital,
                    });
                }
            }
            const auto defenderStrikesTileIn = [&](const ProductionFriendlyCombatUnit & fu, TilePoint target) -> std::int32_t {
                if (fu.tile == INVALID_TILE || target == INVALID_TILE)
                    return UNIFIED_PROD_UNREACHABLE_TURNS;
                const std::int32_t effMin = std::max<std::int32_t>(1, fu.minRange);
                const std::int32_t effMax = std::max(effMin, fu.maxRange);
                const int md = manhattanDistance(fu.tile, target);
                if (md == 0 || (md >= effMin && md <= effMax))
                    return 1;
                if (fu.movementPoints <= 0 || fu.gridId < 0 || fu.gridId >= static_cast<int>(m_input.grids.size()) ||
                    m_input.width <= 0 || m_input.height <= 0)
                {
                    return UNIFIED_PROD_UNREACHABLE_TURNS;
                }
                const auto * lf = getTileForward(fu.gridId, fu.tile);
                const std::int32_t ringMin = effMin == 1 ? 0 : effMin;
                const std::int32_t rawMt = exactMoveTurnsToRing(
                    fu.gridId, fu.tile, target, ringMin, effMax, fu.movementPoints, nullptr, lf);
                if (rawMt >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    return UNIFIED_PROD_UNREACHABLE_TURNS;
                const std::int32_t mt = std::max<std::int32_t>(1, rawMt);
                return fu.canMoveAndFire ? mt : (mt + 1);
            };
            std::vector<std::uint8_t> defenderUsed(ownDefenders.size(), 0);
            std::vector<std::size_t> opOrder(m_input.ownProperties.size());
            for (std::size_t oi = 0; oi < opOrder.size(); ++oi)
                opOrder[oi] = oi;
            std::ranges::stable_sort(opOrder, [&](std::size_t a, std::size_t b) {
                return m_input.ownProperties[a].captureLoss > m_input.ownProperties[b].captureLoss;
            });
            for (const std::size_t oi : opOrder)
            {
                const auto & op = m_input.ownProperties[oi];
                if (op.tile == INVALID_TILE || op.captureLoss <= 0)
                    continue;
                int bestEi = -1;
                std::int32_t bestDistTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                std::int32_t bestInterruptTurn = H;
                double bestHp = -1.0;
                for (std::size_t ei = 0; ei < enemyCount; ++ei)
                {
                    const auto & e = m_input.enemies[ei];
                    if (!e.canCapture || e.captureRate <= 0 || e.hp <= 0.0 || e.isProjected ||
                        e.tile == INVALID_TILE || e.initialFriendlyCoverage >= 1.0)
                    {
                        continue;
                    }
                    std::int32_t distTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                    if (e.tile == op.tile)
                    {
                        distTurns = 0;
                    }
                    else if (e.gridId >= 0 && e.gridId < static_cast<int>(m_input.grids.size()) && e.movementPoints > 0)
                    {
                        const auto * eFwd = getTileForward(e.gridId, e.tile);
                        if (eFwd != nullptr && op.tile.x >= 0 && op.tile.x < m_input.width &&
                            op.tile.y >= 0 && op.tile.y < m_input.height)
                        {
                            const std::size_t cell =
                                static_cast<std::size_t>(op.tile.y) * static_cast<std::size_t>(m_input.width) +
                                static_cast<std::size_t>(op.tile.x);
                            distTurns = exactMoveTurns(e.gridId, e.tile, cell, e.movementPoints, eFwd);
                        }
                    }
                    if (distTurns > 2)
                        continue;
                    const std::int32_t capTurns = std::max<std::int32_t>(
                        1, (m_input.capturePointsToCapture + e.captureRate - 1) / e.captureRate);
                    // Capture started on E0 (distTurns <= 1) completes on E(capTurns - 1), so F0 builds must interrupt by capTurns - 1.
                    const std::int32_t lastInterruptTurn =
                        e.spawnDelayTurns + std::max<std::int32_t>(1, distTurns) + capTurns - 2;
                    if (lastInterruptTurn < 1 || lastInterruptTurn >= H)
                        continue;
                    if (distTurns < bestDistTurns ||
                        (distTurns == bestDistTurns && (lastInterruptTurn < bestInterruptTurn ||
                         (lastInterruptTurn == bestInterruptTurn && e.hp > bestHp))))
                    {
                        bestEi = static_cast<int>(ei);
                        bestDistTurns = distTurns;
                        bestInterruptTurn = lastInterruptTurn;
                        bestHp = e.hp;
                    }
                }
                if (bestEi < 0)
                    continue;
                const std::size_t bIdx = static_cast<std::size_t>(bestEi);
                const auto & capEnemy = m_input.enemies[bIdx];
                bool liveDefenderInTime = false;
                if (op.tile.x >= 0 && op.tile.x < m_input.width && op.tile.y >= 0 && op.tile.y < m_input.height)
                {
                    for (std::size_t di = 0; di < ownDefenders.size(); ++di)
                    {
                        if (defenderUsed[di] != 0)
                            continue;
                        const auto & fu = ownDefenders[di];
                        if (fu.liveCapital <= 0 || fu.tile == INVALID_TILE)
                            continue;
                        const MilliFunds capEnemyLiveCap = static_cast<MilliFunds>(std::llround(
                            (static_cast<double>(capEnemy.replacementCost) * capEnemy.hp) / UNIFIED_PROD_FULL_HP));
                        if (fu.canCapture && fu.liveCapital < capEnemyLiveCap)
                            continue;
                        if (defenderStrikesTileIn(fu, op.tile) <= bestInterruptTurn ||
                            defenderStrikesTileIn(fu, capEnemy.tile) <= bestInterruptTurn)
                        {
                            defenderUsed[di] = 1;
                            liveDefenderInTime = true;
                            break;
                        }
                    }
                }
                if (liveDefenderInTime)
                    continue;
                const MilliFunds stake = (op.captureLoss * static_cast<MilliFunds>(H - bestInterruptTurn)) / H;
                if (stake <= 0)
                    continue;
                for (std::int32_t ft = 1; ft <= bestInterruptTurn && ft < H; ++ft)
                {
                    m_enemyThreatFromTurn[bIdx][static_cast<std::size_t>(ft)] = std::max(
                        m_enemyThreatFromTurn[bIdx][static_cast<std::size_t>(ft)], stake);
                }
            }
        }

        // 2. Hoist per-(template, enemy) screen threat once before building per-(site, enemy) envelopes.
        std::vector<MilliFunds> tmplEnemyScreenThreat(tmplCount * enemyCount, -1);
        for (const std::size_t ei : fast.liveGroundMobileEnemies)
        {
            const auto & enemy = m_input.enemies[ei];
            ProductionEnemyUnit fullEnemy = enemy;
            fullEnemy.hp = UNIFIED_PROD_FULL_HP;
            for (std::size_t pti = 0; pti < tmplCount; ++pti)
            {
                const auto & pTmpl = m_input.templates[pti];
                if (pTmpl.canCapture || !pTmpl.hasWeapons) continue;
                if (!pTmpl.canMoveAndFire && m_input.friendlyIndirectCount <= 0) continue;
                const double eStrikeP = (ei < pTmpl.enemyFirstStrikeVsMe.size() && enemyCanStrikeTemplate(pTmpl, ei, enemy))
                    ? pTmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                const double cDmgP = ei < pTmpl.counterDamageWhenStruck.size() ? pTmpl.counterDamageWhenStruck[ei] : 0.0;
                const double exchangeLoss = modelEnemyFirstStrikeNetThreat(pTmpl, fullEnemy, eStrikeP, cDmgP);
                const double pDealtHp = eStrikeP > 0.0
                    ? std::min(UNIFIED_PROD_FULL_HP,
                               (eStrikeP * modelUnitDefenseFactor(pTmpl, 0, UNIFIED_PROD_FULL_HP)) /
                                   UNIFIED_PROD_HP_PERCENT_PER_STEP)
                    : 0.0;
                const double pAtk = ei < pTmpl.baseDamageVsEnemy.size() ? pTmpl.baseDamageVsEnemy[ei] : 0.0;
                const double pRet = ei < pTmpl.returnDamageFromEnemy.size() ? pTmpl.returnDamageFromEnemy[ei] : 0.0;
                const double lostFirstStrikeSwing = pDealtHp > 0.0
                    ? (pDealtHp / UNIFIED_PROD_FULL_HP) * modelFirstStrikeNetTrade(pTmpl, fullEnemy, pAtk, pRet) : 0.0;
                tmplEnemyScreenThreat[pti * enemyCount + ei] =
                    static_cast<MilliFunds>(std::llround(exchangeLoss + lostFirstStrikeSwing));
            }
        }
        fast.screenThreatBySiteEnemy.assign(siteCount * enemyCount, {});
        std::vector<FastCache::ScreenThreatStep> rawSteps;
        for (std::size_t si = 0; si < siteCount; ++si)
        {
            const auto & buildables = m_input.sites[si].buildableTemplateIndices;
            for (const std::size_t ei : fast.liveGroundMobileEnemies)
            {
                rawSteps.clear();
                rawSteps.push_back({0, m_enemyPerTurnThreat[ei]});
                for (const int pti : buildables)
                {
                    if (pti < 0 || pti >= static_cast<int>(tmplCount)) continue;
                    const MilliFunds t = tmplEnemyScreenThreat[static_cast<std::size_t>(pti) * enemyCount + ei];
                    if (t >= 0)
                        rawSteps.push_back({m_input.templates[static_cast<std::size_t>(pti)].cost, t});
                }
                std::ranges::sort(rawSteps, [](const auto & a, const auto & b) {
                    return a.cost != b.cost ? a.cost < b.cost : a.threat > b.threat;
                });
                auto & pared = fast.screenThreatBySiteEnemy[si * enemyCount + ei];
                MilliFunds runMax = -1;
                for (const auto & step : rawSteps)
                {
                    if (step.threat > runMax)
                    {
                        pared.push_back(step);
                        runMax = step.threat;
                    }
                }
            }
        }

        // Count live friendly ground combat units at or above each template's cost for priority choke queueing.
        fast.liveGroundAheadByTmpl.assign(tmplCount, -1);
        if (!m_input.friendlyCombatUnits.empty())
        {
            std::vector<MilliFunds> groundUnitCosts;
            groundUnitCosts.reserve(m_input.friendlyCombatUnits.size());
            for (const auto & fu : m_input.friendlyCombatUnits)
            {
                if (fu.liveCapital <= 0 || fu.bypassesGroundDefense || (fu.unitType & GameEnums::UnitType_Naval) != 0)
                    continue;
                const MilliFunds c = fu.replacementCost > 0 ? fu.replacementCost : fu.liveCapital;
                if (c > 0)
                    groundUnitCosts.push_back(c);
            }
            for (std::size_t ti = 0; ti < tmplCount; ++ti)
            {
                const MilliFunds tc = m_input.templates[ti].cost;
                std::int32_t ahead = 0;
                for (const MilliFunds uc : groundUnitCosts)
                {
                    if (uc >= tc)
                        ++ahead;
                }
                fast.liveGroundAheadByTmpl[ti] = ahead;
            }
        }

        // 2b. Per-model horizon/base-coverage dynamic combat tables (rebuilt in cloneForNextWave).
        fast.baseEnemyCoverage.resize(enemyCount);
        fast.baseEnemyCoverageBits.resize(enemyCount);
        for (std::size_t ei = 0; ei < enemyCount; ++ei)
        {
            const double c = m_input.enemies[ei].initialFriendlyCoverage > 0.0
                ? m_input.enemies[ei].initialFriendlyCoverage : 0.0;
            fast.baseEnemyCoverage[ei] = c;
            fast.baseEnemyCoverageBits[ei] = std::bit_cast<std::uint64_t>(c);
        }
        fast.dynSiteTmplCombat.assign(siteCount * tmplCount, {});
        for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
        {
            fast.ownCovRelevantEnemiesByWave[wb].clear();
            fast.ownStopRelevantEnemiesByWave[wb].clear();
        }
        {
            std::array<std::vector<std::uint8_t>, PROD_WAVE_BUCKETS> covMarkByWave;
            std::array<std::vector<std::uint8_t>, PROD_WAVE_BUCKETS> stopMarkByWave;
            for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
            {
                covMarkByWave[wb].assign(enemyCount, 0);
                stopMarkByWave[wb].assign(enemyCount, 0);
            }
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                const auto & site = m_input.sites[si];
                if (site.owner != OwnerSign::Ours)
                    continue;
                for (const int ti : site.buildableTemplateIndices)
                {
                    if (ti < 0 || ti >= static_cast<int>(tmplCount))
                        continue;
                    ensureDynSiteTmplCombat(static_cast<int>(si), ti);
                    const std::size_t stKey = si * tmplCount + static_cast<std::size_t>(ti);
                    const auto & dyn = fast.dynSiteTmplCombat[stKey];
                    for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
                    {
                        for (const std::size_t ei : dyn.activeCovEnemies[wb][0])
                            covMarkByWave[wb][ei] = 1;
                        for (const std::size_t ei : dyn.activeCovEnemies[wb][1])
                            covMarkByWave[wb][ei] = 1;
                        for (const std::uint16_t ei : dyn.waveStopEnemyIds[wb])
                            stopMarkByWave[wb][static_cast<std::size_t>(ei)] = 1;
                    }
                }
                for (const std::size_t ei : fast.siteE0Strikers[si])
                {
                    for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
                        covMarkByWave[wb][ei] = 1;
                }
                if constexpr (PROD_WAVE_BUCKETS > 1)
                {
                    for (const std::size_t ei : fast.siteE1Cappers[si])
                        covMarkByWave[1][ei] = 1;
                }
            }
            for (const std::size_t ei : fast.liveGroundMobileEnemies)
            {
                for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
                    covMarkByWave[wb][ei] = 1;
            }
            for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
            {
                for (std::size_t ei = 0; ei < enemyCount; ++ei)
                {
                    if (covMarkByWave[wb][ei] != 0)
                        fast.ownCovRelevantEnemiesByWave[wb].push_back(ei);
                    if (stopMarkByWave[wb][ei] != 0)
                        fast.ownStopRelevantEnemiesByWave[wb].push_back(ei);
                }
            }
        }

        // 3. Precompute recurring non-transport per-turn marginal production surplus before enabling transport tables.
        fast.transportTablesReady = false;
        m_ferryHorizon = m_input.horizonTurns;
        fast.liveTransportClaimTurns.assign(propCount, UNIFIED_PROD_UNREACHABLE_TURNS);
        fast.siteCaptureSurplusByIdx.assign(siteCount, 0);
        fast.propStreamHorizon = 0;
        fast.propStreamByTurn.clear();
        fast.propFerryStreamHorizon = 0;
        fast.propFerryStreamByTurn.clear();
        fast.clearDynamicCaches();
        fast.siteOneTurnHoldValue.assign(siteCount, 0);
        fast.siteFrontComp.assign(siteCount, 0);
        fast.siteHasOvermatchFront.assign(siteCount, 0);
        fast.siteOverrunTurn.assign(siteCount, UNIFIED_PROD_UNREACHABLE_TURNS);
        fast.siteLocalFriendlyCap.assign(siteCount, 0);
        fast.siteCompWave0MassCap.assign(siteCount, 0);
        fast.siteOtherFrontMassCap.assign(siteCount, 0);
        fast.siteOverrunEnemies.assign(siteCount, {});
        fast.enemyLocalFriendlyCap.assign(enemyCount, 0);
        fast.enemyReachableFriendlyCap.assign(enemyCount, 0);
        fast.enemyLocalEnemyCap.assign(enemyCount, 0);
        fast.propGuardedLandFerry.assign(propCount, 0);
        fast.frontHasOvermatchMask = 0;

        // 2b. Precompute front components, local force balance, and multi-turn site overrun turns over 1..H.
        {
            std::vector<ProductionFriendlyCombatUnit> spatialFriendlies;
            if (!m_input.friendlyCombatUnits.empty())
            {
                spatialFriendlies = m_input.friendlyCombatUnits;
            }
            else
            {
                for (const auto & lp : m_input.friendlyPassengers)
                {
                    if (!lp.hasWeapons || lp.liveCapital <= 0 || lp.tile == INVALID_TILE)
                        continue;
                    std::int32_t fMinR = 1;
                    std::int32_t fMaxR = 1;
                    bool fMoveFire = true;
                    if (lp.templateIndex >= 0 && lp.templateIndex < static_cast<int>(tmplCount))
                    {
                        const auto & pt = m_input.templates[static_cast<std::size_t>(lp.templateIndex)];
                        fMinR = std::max<std::int32_t>(1, pt.minRange);
                        fMaxR = std::max(fMinR, pt.maxRange);
                        fMoveFire = pt.canMoveAndFire;
                    }
                    spatialFriendlies.push_back(ProductionFriendlyCombatUnit{
                        .tile = lp.tile,
                        .gridId = lp.gridId,
                        .movementPoints = lp.movementPoints,
                        .minRange = fMinR,
                        .maxRange = fMaxR,
                        .canMoveAndFire = fMoveFire,
                        .canCapture = lp.canCapture,
                        .liveCapital = lp.liveCapital,
                    });
                }
            }
            const bool hasSpatialFriendlies = !spatialFriendlies.empty();
            const std::size_t gridCnt = m_input.grids.size();
            const std::size_t mapCells = (m_input.width > 0 && m_input.height > 0)
                ? static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height)
                : 0;
            const auto cellOf = [&](TilePoint t) -> std::size_t {
                return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                       static_cast<std::size_t>(t.x);
            };
            const auto friendlyUnitTurnsToTile = [&](const ProductionFriendlyCombatUnit & fu, TilePoint target) -> std::int32_t {
                if (fu.tile == INVALID_TILE || target == INVALID_TILE || mapCells == 0)
                    return UNIFIED_PROD_UNREACHABLE_TURNS;
                const std::int32_t effMin = std::max<std::int32_t>(1, fu.minRange);
                const std::int32_t effMax = std::max(effMin, fu.maxRange);
                const int md = manhattanDistance(fu.tile, target);
                if (md == 0 || (md >= effMin && md <= effMax))
                    return 1;
                if (fu.movementPoints <= 0 || fu.gridId < 0 || fu.gridId >= static_cast<int>(gridCnt))
                    return UNIFIED_PROD_UNREACHABLE_TURNS;
                const auto * fwd = getTileForward(fu.gridId, fu.tile);
                const std::int32_t ringMin = effMin == 1 ? 0 : effMin;
                const std::int32_t rawMt = exactMoveTurnsToRing(
                    fu.gridId, fu.tile, target, ringMin, effMax, fu.movementPoints, nullptr, fwd);
                if (rawMt >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    return UNIFIED_PROD_UNREACHABLE_TURNS;
                const std::int32_t mt = std::max<std::int32_t>(1, rawMt);
                return fu.canMoveAndFire ? mt : (mt + 1);
            };
            const auto friendlyCapAt = [&](TilePoint target, std::int32_t maxTurns) -> MilliFunds {
                if (!hasSpatialFriendlies)
                    return std::max(m_input.totalFriendlyCombatCapital, m_input.friendlyDirectCapital);
                MilliFunds cap = 0;
                for (const auto & fu : spatialFriendlies)
                {
                    if (fu.liveCapital <= 0)
                        continue;
                    if (friendlyUnitTurnsToTile(fu, target) <= maxTurns)
                        cap += fu.liveCapital;
                }
                return cap;
            };

            // Group own sites into compact front components (sites mutually reinforceable within 2 ground turns).
            std::vector<int> ownIdxList;
            for (std::size_t si = 0; si < siteCount; ++si)
                if (m_input.sites[si].owner == OwnerSign::Ours)
                    ownIdxList.push_back(static_cast<int>(si));
            std::vector<int> parent(siteCount, 0);
            for (std::size_t si = 0; si < siteCount; ++si)
                parent[si] = static_cast<int>(si);
            const auto findRoot = [&](int x) {
                while (parent[static_cast<std::size_t>(x)] != x)
                {
                    parent[static_cast<std::size_t>(x)] = parent[static_cast<std::size_t>(parent[static_cast<std::size_t>(x)])];
                    x = parent[static_cast<std::size_t>(x)];
                }
                return x;
            };
            if (mapCells > 0 && ownIdxList.size() > 1)
            {
                for (const int si : ownIdxList)
                {
                    int gGrid = -1;
                    std::int32_t gMove = 0;
                    for (const int ti : m_input.sites[static_cast<std::size_t>(si)].buildableTemplateIndices)
                    {
                        if (ti < 0 || ti >= static_cast<int>(tmplCount))
                            continue;
                        const auto & t = m_input.templates[static_cast<std::size_t>(ti)];
                        if (!t.bypassesGroundDefense && (t.unitType & GameEnums::UnitType_Naval) == 0 &&
                            t.gridId >= 0 && t.gridId < static_cast<int>(gridCnt) && t.movementPoints > gMove)
                        {
                            gGrid = t.gridId;
                            gMove = t.movementPoints;
                        }
                    }
                    if (gGrid < 0 || gMove <= 0)
                        continue;
                    const auto * sf = getSiteForward(gGrid, si);
                    if (sf == nullptr || sf->size() < mapCells)
                        continue;
                    const std::int32_t maxDist = gMove * 2;
                    for (const int sj : ownIdxList)
                    {
                        if (sj == si)
                            continue;
                        const TilePoint jt = m_input.sites[static_cast<std::size_t>(sj)].tile;
                        if (jt.x < 0 || jt.x >= m_input.width || jt.y < 0 || jt.y >= m_input.height)
                            continue;
                        if ((*sf)[cellOf(jt)] <= maxDist)
                            parent[static_cast<std::size_t>(findRoot(sj))] = findRoot(si);
                    }
                }
            }
            std::vector<int> rootToComp(siteCount, -1);
            int nextComp = 0;
            for (const int si : ownIdxList)
            {
                const int r = findRoot(si);
                if (rootToComp[static_cast<std::size_t>(r)] < 0)
                    rootToComp[static_cast<std::size_t>(r)] = nextComp++ % static_cast<int>(UNIFIED_PROD_MAX_FRONT_COMPONENTS);
                fast.siteFrontComp[static_cast<std::size_t>(si)] = rootToComp[static_cast<std::size_t>(r)];
            }
            // Simultaneous Wave-0 massing capacity across own factories on the same front component.
            std::vector<MilliFunds> siteMaxArmedCost(siteCount, 0);
            std::vector<MilliFunds> rootSumMaxArmedCost(siteCount, 0);
            for (const int si : ownIdxList)
            {
                MilliFunds maxArmed = 0;
                for (const int ti : m_input.sites[static_cast<std::size_t>(si)].buildableTemplateIndices)
                {
                    if (ti >= 0 && ti < static_cast<int>(tmplCount) &&
                        m_input.templates[static_cast<std::size_t>(ti)].hasWeapons)
                    {
                        maxArmed = std::max(maxArmed, m_input.templates[static_cast<std::size_t>(ti)].cost);
                    }
                }
                siteMaxArmedCost[static_cast<std::size_t>(si)] = maxArmed;
                rootSumMaxArmedCost[static_cast<std::size_t>(findRoot(si))] += maxArmed;
            }
            for (const int si : ownIdxList)
            {
                const std::size_t uSi = static_cast<std::size_t>(si);
                const MilliFunds compSum = rootSumMaxArmedCost[static_cast<std::size_t>(findRoot(si))];
                fast.siteCompWave0MassCap[uSi] = std::min<MilliFunds>(std::max<MilliFunds>(0, m_input.currentFunds), compSum);
                fast.siteOtherFrontMassCap[uSi] = std::max<MilliFunds>(0, compSum - siteMaxArmedCost[uSi]);
            }

            // Local friendly vs enemy combat capital around each live armed enemy (2-turn tactical neighborhood).
            std::vector<std::uint8_t> armedLiveEnemy(enemyCount, 0);
            std::vector<MilliFunds> liveEnemyCapVec(enemyCount, 0);
            for (std::size_t ei = 0; ei < enemyCount; ++ei)
            {
                const auto & e = m_input.enemies[ei];
                if (e.hp <= 0.0 || e.isProjected || e.replacementCost <= 0 || e.tile == INVALID_TILE)
                    continue;
                bool armed = (ei < m_enemyPerTurnThreat.size() && m_enemyPerTurnThreat[ei] > 0) || e.perTurnThreat > 0;
                for (std::size_t ti = 0; ti < tmplCount && !armed; ++ti)
                {
                    if (ei < m_input.templates[ti].enemyFirstStrikeVsMe.size() &&
                        m_input.templates[ti].enemyFirstStrikeVsMe[ei] > 0.0)
                    {
                        armed = true;
                    }
                }
                if (!armed)
                    continue;
                armedLiveEnemy[ei] = 1;
                liveEnemyCapVec[ei] = static_cast<MilliFunds>(std::llround(
                    (static_cast<double>(e.replacementCost) * e.hp) / UNIFIED_PROD_FULL_HP));
            }
            const std::int32_t screenReachTurns = std::max<std::int32_t>(2, H - 1);
            for (std::size_t ei = 0; ei < enemyCount; ++ei)
            {
                if (armedLiveEnemy[ei] == 0)
                    continue;
                const TilePoint eTile = m_input.enemies[ei].tile;
                fast.enemyLocalFriendlyCap[ei] = friendlyCapAt(eTile, 2);
                fast.enemyReachableFriendlyCap[ei] = friendlyCapAt(eTile, screenReachTurns);
                MilliFunds eLoc = 0;
                for (std::size_t ej = 0; ej < enemyCount; ++ej)
                {
                    if (armedLiveEnemy[ej] == 0)
                        continue;
                    if (ej == ei || enemyAttackTurnsToTile(ej, eTile) <= 2)
                        eLoc += liveEnemyCapVec[ej];
                }
                fast.enemyLocalEnemyCap[ei] = eLoc;
            }
            // Block continuous-land ferry drops onto properties guarded by enemy units or active enemy production sites.
            if (fast.anyTransportTemplate && mapCells > 0 && propCount > 0)
            {
                struct EnemySiteGuardReach
                {
                    TilePoint tile{INVALID_TILE};
                    MilliFunds spawnCap{0};
                    std::vector<std::pair<const std::vector<std::int32_t> *, std::int32_t>> gridMaxDist;
                };
                std::vector<EnemySiteGuardReach> enemyGuardSites;
                for (std::size_t esi = 0; esi < siteCount; ++esi)
                {
                    const auto & es = m_input.sites[esi];
                    if (es.owner != OwnerSign::Enemy || es.tile == INVALID_TILE)
                        continue;
                    const MilliFunds esBudget = std::max(es.ownerAvailableFunds, es.ownerIncome);
                    if (esBudget <= 0)
                        continue;
                    EnemySiteGuardReach rec;
                    rec.tile = es.tile;
                    for (const int bti : es.buildableTemplateIndices)
                    {
                        if (bti < 0 || bti >= static_cast<int>(tmplCount))
                            continue;
                        const auto & bt = m_input.templates[static_cast<std::size_t>(bti)];
                        if (!bt.hasWeapons || bt.cost <= 0 || bt.cost > esBudget)
                            continue;
                        rec.spawnCap = std::max(rec.spawnCap, bt.cost);
                        if (bt.gridId < 0 || bt.gridId >= static_cast<int>(gridCnt) || bt.movementPoints <= 0)
                            continue;
                        const auto * sf = getSiteForward(bt.gridId, static_cast<int>(esi));
                        if (sf == nullptr || sf->size() < mapCells)
                            continue;
                        const std::int32_t maxDist = bt.movementPoints * LAND_FERRY_GUARD_TURNS;
                        bool merged = false;
                        for (auto & [ptr, md] : rec.gridMaxDist)
                        {
                            if (ptr == sf)
                            {
                                md = std::max(md, maxDist);
                                merged = true;
                                break;
                            }
                        }
                        if (!merged)
                            rec.gridMaxDist.emplace_back(sf, maxDist);
                    }
                    if (rec.spawnCap > 0)
                        enemyGuardSites.push_back(std::move(rec));
                }
                for (std::size_t pi = 0; pi < propCount; ++pi)
                {
                    const auto & prop = m_input.properties[pi];
                    if (prop.blocked || prop.tile == INVALID_TILE ||
                        pi >= fast.ownSiteCapperWalkFloorBase.size() ||
                        fast.ownSiteCapperWalkFloorBase[pi] >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    {
                        continue;
                    }
                    const TilePoint pTile = prop.tile;
                    if (pTile.x < 0 || pTile.x >= m_input.width || pTile.y < 0 || pTile.y >= m_input.height)
                        continue;
                    MilliFunds enemyGuardCap = 0;
                    for (std::size_t ei = 0; ei < enemyCount; ++ei)
                    {
                        if (armedLiveEnemy[ei] == 0)
                            continue;
                        if (m_input.enemies[ei].tile == pTile ||
                            enemyAttackTurnsToTile(ei, pTile) <= LAND_FERRY_GUARD_TURNS)
                        {
                            enemyGuardCap += liveEnemyCapVec[ei];
                        }
                    }
                    const std::size_t pCell = cellOf(pTile);
                    for (const auto & egs : enemyGuardSites)
                    {
                        bool reaches = (egs.tile == pTile);
                        if (!reaches)
                        {
                            for (const auto & [sf, maxDist] : egs.gridMaxDist)
                            {
                                if ((*sf)[pCell] <= maxDist)
                                {
                                    reaches = true;
                                    break;
                                }
                                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                                {
                                    const StepVector st = entryStep(dir);
                                    const int ax = pTile.x + st.dx;
                                    const int ay = pTile.y + st.dy;
                                    if (ax >= 0 && ax < m_input.width && ay >= 0 && ay < m_input.height &&
                                        (*sf)[cellOf({ax, ay})] <= maxDist)
                                    {
                                        reaches = true;
                                        break;
                                    }
                                }
                                if (reaches)
                                    break;
                            }
                        }
                        if (reaches)
                            enemyGuardCap += egs.spawnCap;
                    }
                    if (enemyGuardCap > 0 && friendlyCapAt(pTile, LAND_FERRY_GUARD_TURNS) < enemyGuardCap)
                        fast.propGuardedLandFerry[pi] = 1;
                }
            }

            // Own-site multi-turn overrun turn and local overmatch flags.
            const MilliFunds incomeHoldPerSite = fast.ownSiteCount > 0 ? m_input.nextTurnIncome / fast.ownSiteCount : 0;
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                const auto & site = m_input.sites[si];
                if (site.owner != OwnerSign::Ours)
                    continue;
                fast.siteLocalFriendlyCap[si] = friendlyCapAt(site.tile, std::max<std::int32_t>(1, H - 1));
                std::int32_t ovTurn = site.overrunTurn;
                if (mapCells > 0 && site.tile != INVALID_TILE)
                {
                    for (std::int32_t t = 1; t < H; ++t)
                    {
                        MilliFunds eCapT = 0;
                        bool anyOccupy = false;
                        for (std::size_t ei = 0; ei < enemyCount; ++ei)
                        {
                            const auto & e = m_input.enemies[ei];
                            if (e.hp <= 0.0 || e.isProjected || e.tile == INVALID_TILE)
                                continue;
                            const bool isArmed = armedLiveEnemy[ei] != 0;
                            if (isArmed && (e.tile == site.tile || enemyAttackTurnsToTile(ei, site.tile) <= t))
                                eCapT += liveEnemyCapVec[ei];
                            if (!anyOccupy && (e.canCapture || (isArmed && !e.bypassesGroundScreen &&
                                                                (e.unitType & GameEnums::UnitType_Naval) == 0)))
                            {
                                if (e.tile == site.tile)
                                {
                                    anyOccupy = true;
                                }
                                else if (e.gridId >= 0 && e.gridId < static_cast<int>(gridCnt) && e.movementPoints > 0)
                                {
                                    const auto * ef = getTileForward(e.gridId, e.tile);
                                    const std::int32_t mt = exactMoveTurns(e.gridId, e.tile, cellOf(site.tile), e.movementPoints, ef);
                                    if (mt <= t)
                                        anyOccupy = true;
                                }
                            }
                        }
                        const MilliFunds activeWave0Mass = (t >= 2) ? fast.siteCompWave0MassCap[si] : 0;
                        if (anyOccupy && eCapT > friendlyCapAt(site.tile, t) + activeWave0Mass)
                        {
                            ovTurn = std::min(ovTurn, t);
                            for (std::size_t ei = 0; ei < enemyCount; ++ei)
                            {
                                if (armedLiveEnemy[ei] != 0 &&
                                    (m_input.enemies[ei].tile == site.tile || enemyAttackTurnsToTile(ei, site.tile) <= t))
                                {
                                    fast.siteOverrunEnemies[si].push_back(ei);
                                }
                            }
                            break;
                        }
                    }
                }
                fast.siteOverrunTurn[si] = ovTurn;
                bool siteOvermatched = (ovTurn < H);
                for (std::size_t ei = 0; ei < enemyCount && !siteOvermatched; ++ei)
                {
                    if (armedLiveEnemy[ei] == 0 || fast.enemyLocalEnemyCap[ei] <= fast.enemyLocalFriendlyCap[ei])
                        continue;
                    for (const int ti : site.buildableTemplateIndices)
                    {
                        if (ti < 0 || ti >= static_cast<int>(tmplCount))
                            continue;
                        const std::size_t flat = (si * tmplCount + static_cast<std::size_t>(ti)) * enemyCount + ei;
                        if (flat < fast.sc->siteToEnemyMoveTurns.size() &&
                            fast.sc->siteToEnemyMoveTurns[flat] < H)
                        {
                            siteOvermatched = true;
                            break;
                        }
                    }
                }
                if (siteOvermatched)
                {
                    fast.siteHasOvermatchFront[si] = 1;
                    fast.frontHasOvermatchMask |= static_cast<std::uint8_t>(std::uint8_t{1} << fast.siteFrontComp[si]);
                }

                const MilliFunds strategicHold = m_input.horizonTurns > 1
                    ? ownStrategicCaptureLoss(site.tile, m_input.horizonTurns) /
                          std::max<std::int32_t>(1, m_input.horizonTurns - 1)
                    : 0;
                MilliFunds holdVal = std::max(incomeHoldPerSite, strategicHold);
                if (site.overrunHoldValue > 0)
                {
                    holdVal = site.overrunHoldValue;
                }
                else if (ovTurn <= 1 && hasSpatialFriendlies && fast.siteLocalFriendlyCap[si] == 0)
                {
                    bool hqAdjacent = false;
                    for (const auto & op : m_input.ownProperties)
                    {
                        if (op.isHq && op.tile != INVALID_TILE && manhattanDistance(op.tile, site.tile) <= 2)
                        {
                            hqAdjacent = true;
                            break;
                        }
                    }
                    if (!hqAdjacent)
                        holdVal = std::min(holdVal, std::max<MilliFunds>(0, site.ownerIncome));
                }
                fast.siteOneTurnHoldValue[si] = holdVal;
            }
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                if (fast.siteOverrunTurn[si] >= H || fast.siteOverrunEnemies[si].empty())
                    continue;
                for (std::size_t wb = 1; wb < PROD_WAVE_BUCKETS; ++wb)
                {
                    bool added = false;
                    for (const std::size_t ei : fast.siteOverrunEnemies[si])
                    {
                        if (std::ranges::find(fast.ownCovRelevantEnemiesByWave[wb], ei) ==
                            fast.ownCovRelevantEnemiesByWave[wb].end())
                        {
                            fast.ownCovRelevantEnemiesByWave[wb].push_back(ei);
                            added = true;
                        }
                    }
                    if (added)
                        std::ranges::sort(fast.ownCovRelevantEnemiesByWave[wb]);
                }
            }
        }

        std::vector<int> ownSites;
        for (int i = 0; i < static_cast<int>(siteCount); ++i)
        {
            if (m_input.sites[static_cast<std::size_t>(i)].owner == OwnerSign::Ours)
                ownSites.push_back(i);
        }
        const MilliFunds steadyBudget = std::max(
            m_input.currentFunds, std::max<MilliFunds>(0, m_input.nextTurnIncome - m_input.nextTurnRepairBill));
        if (steadyBudget > 0)
        {
            const auto baseClaimed = buildClaimedTurns({});
            const auto baseCoverage = buildInitialCoverage();
            const auto baseBodies = initialScreens();
            const std::int32_t baseDirectVehicles = effectiveDirectVehicles();
            const MilliFunds baseline = evaluateSingleTurnGreedy(
                ownSites, steadyBudget, 0, baseCoverage, baseClaimed, m_input.friendlyDirectCapital,
                baseDirectVehicles, m_input.friendlyCombatUnitCount, baseBodies, m_input.friendlyIndirectCount,
                m_input.friendlyCapperCount).utility;
            std::vector<MilliFunds> computedSurplus(siteCount, 0);
            for (int si = 0; si < static_cast<int>(siteCount); ++si)
            {
                pumpUiEventsIfDue();
                if (m_input.sites[static_cast<std::size_t>(si)].owner == OwnerSign::Ours)
                    continue;
                std::vector<int> augmented = ownSites;
                augmented.push_back(si);
                const MilliFunds withSite = evaluateSingleTurnGreedy(
                    augmented, steadyBudget, 0, baseCoverage, baseClaimed, m_input.friendlyDirectCapital,
                    baseDirectVehicles, m_input.friendlyCombatUnitCount, baseBodies, m_input.friendlyIndirectCount,
                    m_input.friendlyCapperCount).utility;
                if (withSite > baseline)
                    computedSurplus[static_cast<std::size_t>(si)] = withSite - baseline;
            }
            fast.siteCaptureSurplusByIdx = std::move(computedSurplus);
        }

        // 4. Enable transport tables and compute ferry horizon + live transport claims for current claimedTurn.
        const std::int32_t zoneCapTurns = std::max<std::int32_t>(
            1, (m_input.capturePointsToCapture + static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP) - 1) /
                   static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP));
        for (auto & zList : fast.indirectZoneTargets)
        {
            for (auto & zt : zList)
            {
                if (zt.neutralIncome > 0)
                {
                    zt.fullHorizonStake =
                        static_cast<double>(zt.neutralIncome * static_cast<MilliFunds>(H)) /
                        static_cast<double>(zoneCapTurns);
                }
            }
        }
        fast.transportTablesReady = true;
        fast.waitingTransportBySiteCapTmpl.assign(siteCount * tmplCount, {});
        fast.boughtTransportBySiteCapTmpl.assign(siteCount * tmplCount, {});
        fast.waitingTransportCombatBySiteTmpl.assign(siteCount * tmplCount, {});
        fast.boughtTransportCombatBySiteTmpl.assign(siteCount * tmplCount, {});
        fast.totalWaitingLiveTransportSlots = 0;
        fast.totalWaitingLiveCombatTransportSlots = 0;
        fast.totalLiveIdleCombatTransportCount = 0;
        fast.propGuardEnemies.assign(propCount, {});
        fast.propHasLiveFriendlyCombatOnLand.assign(propCount, 0);
        fast.propHasEnemyProdOnLand.assign(propCount, 0);
        fast.propIsGuardedFerry.assign(propCount, 0);
        fast.guardedFerryEnemyList.clear();
        fast.guardedFerryEnemyMask.clear();
        fast.propHqGuardEnemies.assign(propCount, {});
        fast.hqGuardEnemyList.clear();
        fast.hqGuardEnemyMask.clear();
        fast.minCapperFerryArrive.assign(propCount, UNIFIED_PROD_UNREACHABLE_TURNS);
        // Identify enemy production sites and armed defenders guarding any HQ-elimination property (land or island).
        if (m_input.width > 0 && m_input.height > 0 && propCount > 0)
        {
            const std::size_t gCnt = m_input.grids.size();
            const std::size_t mapCells =
                static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
            const auto propCellOf = [&](TilePoint t) -> std::size_t {
                return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                       static_cast<std::size_t>(t.x);
            };
            bool anyHqProp = false;
            for (const auto & prop : m_input.properties)
            {
                if (!prop.blocked && prop.hqEliminationValue > 0)
                {
                    anyHqProp = true;
                    break;
                }
            }
            if (anyHqProp)
            {
                for (std::size_t si = 0; si < siteCount; ++si)
                {
                    const auto & es = m_input.sites[si];
                    if (es.owner != OwnerSign::Enemy || es.tile == INVALID_TILE)
                        continue;
                    int landGrid = -1;
                    for (const int bti : es.buildableTemplateIndices)
                    {
                        if (bti < 0 || bti >= static_cast<int>(tmplCount))
                            continue;
                        const auto & bt = m_input.templates[static_cast<std::size_t>(bti)];
                        if (!bt.bypassesGroundDefense && (bt.unitType & GameEnums::UnitType_Naval) == 0 &&
                            bt.gridId >= 0 && bt.gridId < static_cast<int>(gCnt))
                        {
                            landGrid = bt.gridId;
                            if (bt.canCapture)
                                break;
                        }
                    }
                    if (landGrid < 0)
                        continue;
                    const auto * sf = getSiteForward(landGrid, static_cast<int>(si));
                    if (sf == nullptr || sf->size() < mapCells)
                        continue;
                    for (std::size_t pi = 0; pi < propCount; ++pi)
                    {
                        const auto & prop = m_input.properties[pi];
                        if (prop.blocked || prop.hqEliminationValue <= 0 || prop.tile == INVALID_TILE)
                            continue;
                        const std::size_t pCell = propCellOf(prop.tile);
                        if (pCell < sf->size() && (*sf)[pCell] < std::numeric_limits<std::int32_t>::max())
                            fast.propHasEnemyProdOnLand[pi] = 1;
                    }
                }
                bool anyUnprodHq = false;
                for (std::size_t pi = 0; pi < propCount; ++pi)
                {
                    const auto & prop = m_input.properties[pi];
                    if (!prop.blocked && prop.hqEliminationValue > 0 && prop.tile != INVALID_TILE &&
                        fast.propHasEnemyProdOnLand[pi] == 0)
                    {
                        anyUnprodHq = true;
                        break;
                    }
                }
                if (anyUnprodHq)
                {
                    std::vector<std::uint8_t> hqGuardMark(enemyCount, 0);
                    for (std::size_t ei = 0; ei < enemyCount; ++ei)
                    {
                        const auto & e = m_input.enemies[ei];
                        if (e.hp <= 0.0 || e.isProjected || e.tile == INVALID_TILE || e.replacementCost <= 0)
                            continue;
                        bool armed = (ei < m_enemyPerTurnThreat.size() && m_enemyPerTurnThreat[ei] > 0) || e.perTurnThreat > 0;
                        for (std::size_t ti = 0; ti < tmplCount && !armed; ++ti)
                        {
                            if (ei < m_input.templates[ti].enemyFirstStrikeVsMe.size() &&
                                m_input.templates[ti].enemyFirstStrikeVsMe[ei] > 0.0)
                            {
                                armed = true;
                            }
                        }
                        if (!armed)
                            continue;
                        const bool isLandEnemy = !e.bypassesGroundScreen && (e.unitType & GameEnums::UnitType_Naval) == 0 &&
                            e.gridId >= 0 && e.gridId < static_cast<int>(gCnt);
                        const std::vector<std::int32_t> * eFwd = isLandEnemy ? getTileForward(e.gridId, e.tile) : nullptr;
                        for (std::size_t pi = 0; pi < propCount; ++pi)
                        {
                            const auto & prop = m_input.properties[pi];
                            if (prop.blocked || prop.hqEliminationValue <= 0 || prop.tile == INVALID_TILE ||
                                fast.propHasEnemyProdOnLand[pi] != 0)
                            {
                                continue;
                            }
                            bool guardsHq = (e.tile == prop.tile) || (enemyAttackTurnsToTile(ei, prop.tile) <= 2);
                            if (!guardsHq && eFwd != nullptr && eFwd->size() >= mapCells)
                            {
                                const std::size_t pCell = propCellOf(prop.tile);
                                if (pCell < eFwd->size() && (*eFwd)[pCell] < std::numeric_limits<std::int32_t>::max())
                                    guardsHq = true;
                            }
                            if (guardsHq)
                            {
                                fast.propHqGuardEnemies[pi].push_back(ei);
                                hqGuardMark[ei] = 1;
                            }
                        }
                    }
                    for (std::size_t ei = 0; ei < enemyCount; ++ei)
                    {
                        if (hqGuardMark[ei] == 0)
                            continue;
                        fast.hqGuardEnemyList.push_back(ei);
                        fast.hqGuardEnemyMask.set(ei);
                    }
                    if (!fast.hqGuardEnemyList.empty())
                    {
                        for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
                        {
                            bool added = false;
                            for (const std::size_t ei : fast.hqGuardEnemyList)
                            {
                                if (std::ranges::find(fast.ownCovRelevantEnemiesByWave[wb], ei) ==
                                    fast.ownCovRelevantEnemiesByWave[wb].end())
                                {
                                    fast.ownCovRelevantEnemiesByWave[wb].push_back(ei);
                                    added = true;
                                }
                            }
                            if (added)
                                std::ranges::sort(fast.ownCovRelevantEnemiesByWave[wb]);
                        }
                    }
                }
            }
        }
        for (auto & tsd : fast.transportBySiteTmpl)
        {
            tsd.liveCombatTransportCount = 0;
            tsd.liveCombatTransportSlots = 0;
            tsd.liveCombatLegs.clear();
            tsd.factoryCombatLegs.clear();
            tsd.combatCovEnemies.clear();
            tsd.combatCovMask.clear();
        }
        if (fast.anyTransportTemplate && m_input.width > 0 && m_input.height > 0)
        {
            const std::size_t gridCount = m_input.grids.size();
            const std::size_t cells =
                static_cast<std::size_t>(m_input.width) * static_cast<std::size_t>(m_input.height);
            const auto cellIdxOf = [&](TilePoint t) -> std::size_t {
                return static_cast<std::size_t>(t.y) * static_cast<std::size_t>(m_input.width) +
                       static_cast<std::size_t>(t.x);
            };
            const auto canCarryTemplate = [&](const ProductionUnitTemplate & trTmpl, int candTi) -> bool {
                if (!trTmpl.hasExplicitTransportList && trTmpl.transportableTemplateIndices.empty())
                {
                    return candTi >= 0 && candTi < static_cast<int>(tmplCount) &&
                           !m_input.templates[static_cast<std::size_t>(candTi)].bypassesGroundDefense &&
                           (m_input.templates[static_cast<std::size_t>(candTi)].unitType & GameEnums::UnitType_Naval) == 0;
                }
                return std::ranges::find(trTmpl.transportableTemplateIndices, candTi) !=
                       trTmpl.transportableTemplateIndices.end();
            };

            // 4a. Guarded outer-island properties (only when ferry-only properties exist; zero work on pure land maps).
            bool anyFerryProp = false;
            for (std::size_t pi = 0; pi < propCount; ++pi)
            {
                if (!m_input.properties[pi].blocked &&
                    pi < fast.ownSiteCapperWalkFloorBase.size() &&
                    fast.ownSiteCapperWalkFloorBase[pi] >= UNIFIED_PROD_UNREACHABLE_TURNS)
                {
                    anyFerryProp = true;
                    break;
                }
            }
            if (anyFerryProp && enemyCount > 0)
            {
                std::vector<std::uint8_t> enemyHasWeapon(enemyCount, 0);
                for (std::size_t ei = 0; ei < enemyCount; ++ei)
                {
                    const auto & e = m_input.enemies[ei];
                    if (e.hp <= 0.0 || e.isProjected || e.tile == INVALID_TILE || e.replacementCost <= 0)
                        continue;
                    bool armed = (ei < m_enemyPerTurnThreat.size() && m_enemyPerTurnThreat[ei] > 0) || e.perTurnThreat > 0;
                    if (!armed)
                    {
                        for (std::size_t ti = 0; ti < tmplCount && !armed; ++ti)
                        {
                            if (ei < m_input.templates[ti].enemyFirstStrikeVsMe.size() &&
                                m_input.templates[ti].enemyFirstStrikeVsMe[ei] > 0.0)
                            {
                                armed = true;
                            }
                        }
                    }
                    enemyHasWeapon[ei] = armed ? 1 : 0;
                }
                const auto markLandFriendlyCombat = [&](TilePoint tile, int gridId, std::int32_t mv) {
                    if (gridId < 0 || gridId >= static_cast<int>(gridCount) || tile == INVALID_TILE || mv <= 0)
                        return;
                    const auto * lf = getTileForward(gridId, tile);
                    if (lf == nullptr || lf->size() < cells)
                        return;
                    const std::int64_t lfHorizonCap =
                        static_cast<std::int64_t>(std::max<std::int32_t>(1, H - 1)) *
                        static_cast<std::int64_t>(std::max<std::int32_t>(1, mv));
                    for (std::size_t pi = 0; pi < propCount; ++pi)
                    {
                        if (m_input.properties[pi].blocked ||
                            fast.ownSiteCapperWalkFloorBase[pi] < UNIFIED_PROD_UNREACHABLE_TURNS)
                        {
                            continue;
                        }
                        const std::size_t pCell = cellIdxOf(m_input.properties[pi].tile);
                        if (pCell < lf->size() && static_cast<std::int64_t>((*lf)[pCell]) <= lfHorizonCap)
                            fast.propHasLiveFriendlyCombatOnLand[pi] = 1;
                    }
                };
                if (!m_input.friendlyCombatUnits.empty())
                {
                    for (const auto & fu : m_input.friendlyCombatUnits)
                    {
                        if (fu.canCapture || fu.liveCapital <= 0 || fu.bypassesGroundDefense ||
                            (fu.unitType & GameEnums::UnitType_Naval) != 0)
                        {
                            continue;
                        }
                        markLandFriendlyCombat(fu.tile, fu.gridId, fu.movementPoints);
                    }
                }
                else
                {
                    for (const auto & lp : m_input.friendlyPassengers)
                    {
                        if (!lp.hasWeapons || lp.canCapture || lp.liveCapital <= 0)
                            continue;
                        markLandFriendlyCombat(lp.tile, lp.gridId, lp.movementPoints);
                    }
                }
                std::vector<std::uint8_t> guardMark(enemyCount, 0);
                for (std::size_t pi = 0; pi < propCount; ++pi)
                {
                    if (m_input.properties[pi].blocked ||
                        fast.ownSiteCapperWalkFloorBase[pi] < UNIFIED_PROD_UNREACHABLE_TURNS ||
                        fast.propHasLiveFriendlyCombatOnLand[pi] != 0)
                    {
                        continue;
                    }
                    const TilePoint pTile = m_input.properties[pi].tile;
                    for (std::size_t ei = 0; ei < enemyCount; ++ei)
                    {
                        if (enemyHasWeapon[ei] == 0)
                            continue;
                        if (m_input.enemies[ei].tile == pTile || enemyAttackTurnsToTile(ei, pTile) <= 1)
                        {
                            fast.propGuardEnemies[pi].push_back(ei);
                            guardMark[ei] = 1;
                        }
                    }
                    if (!fast.propGuardEnemies[pi].empty())
                        fast.propIsGuardedFerry[pi] = 1;
                }
                for (std::size_t ei = 0; ei < enemyCount; ++ei)
                {
                    if (guardMark[ei] == 0)
                        continue;
                    fast.guardedFerryEnemyList.push_back(ei);
                    fast.guardedFerryEnemyMask.set(ei);
                }
            }
            for (std::size_t si = 0; si < siteCount; ++si)
            {
                if (m_input.sites[si].owner != OwnerSign::Ours)
                    continue;
                for (const int tiInt : m_input.sites[si].buildableTemplateIndices)
                {
                    if (tiInt < 0 || tiInt >= static_cast<int>(tmplCount))
                        continue;
                    const auto & tsd = fast.transportBySiteTmpl[si * tmplCount + static_cast<std::size_t>(tiInt)];
                    for (const auto & leg : tsd.capperLegs)
                    {
                        const std::size_t pi = static_cast<std::size_t>(leg.propIdx);
                        if (pi < propCount && leg.arriveTurns < fast.minCapperFerryArrive[pi])
                            fast.minCapperFerryArrive[pi] = leg.arriveTurns;
                    }
                }
            }

            // 4b. Legacy anonymous stranded-combat fallback refresh + Section 13 combat-ferry and boarding tables.
            for (auto & tsd : fast.transportBySiteTmpl)
            {
                if (!tsd.combatUnlockEntries.empty())
                {
                    MilliFunds totalCombatUnlock = 0;
                    std::int32_t minCArrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                    for (const auto & [stake, bestArrive] : tsd.combatUnlockEntries)
                    {
                        if (bestArrive < m_input.horizonTurns)
                        {
                            totalCombatUnlock += (stake * static_cast<MilliFunds>(m_input.horizonTurns - bestArrive)) / H;
                            minCArrive = std::min(minCArrive, bestArrive);
                        }
                    }
                    tsd.combatFerryGain = totalCombatUnlock;
                    tsd.minCombatArriveTurns = minCArrive;
                }
            }
            static constexpr std::int32_t FERRY_PROD_CAP_TURNS = 2;
            static constexpr std::int32_t FERRY_PROD_SLACK = 2;
            std::int32_t minIslandFerryEta = UNIFIED_PROD_UNREACHABLE_TURNS;
            for (const auto & tsd : fast.transportBySiteTmpl)
            {
                for (const auto & leg : tsd.capperLegs)
                {
                    const std::size_t pi = static_cast<std::size_t>(leg.propIdx);
                    if (pi < propCount && m_input.properties[pi].claimedTurn >= m_input.horizonTurns &&
                        leg.arriveTurns < minIslandFerryEta)
                    {
                        minIslandFerryEta = leg.arriveTurns;
                    }
                }
            }
            if (minIslandFerryEta < UNIFIED_PROD_UNREACHABLE_TURNS)
            {
                const std::int32_t needed = minIslandFerryEta + FERRY_PROD_CAP_TURNS + FERRY_PROD_SLACK;
                m_ferryHorizon = std::clamp(std::max(m_input.horizonTurns, needed), m_input.horizonTurns, MAX_MAP_REACH_HORIZON);
            }

            if (fast.anyCombatTransportTemplate && enemyCount > 0)
            {
                std::vector<std::size_t> liveCombatEnemies;
                liveCombatEnemies.reserve(enemyCount);
                for (std::size_t ei = 0; ei < enemyCount; ++ei)
                {
                    const auto & e = m_input.enemies[ei];
                    if (e.hp > 0.0 && !e.isProjected && e.tile != INVALID_TILE && e.replacementCost > 0)
                        liveCombatEnemies.push_back(ei);
                }
                if (!liveCombatEnemies.empty())
                {
                    using EnemyRevKey = std::tuple<int, std::int32_t, std::int32_t, std::int32_t>;
                    std::map<EnemyRevKey, std::vector<std::vector<std::int32_t>>> combatEnemyRevCache;
                    const auto getCombatEnemyRev = [&](int gId, std::int32_t minR, std::int32_t maxR, std::int32_t mp)
                        -> const std::vector<std::vector<std::int32_t>> * {
                        if (gId < 0 || gId >= static_cast<int>(gridCount) || mp <= 0)
                            return nullptr;
                        const EnemyRevKey key{gId, minR, maxR, mp};
                        auto it = combatEnemyRevCache.find(key);
                        if (it == combatEnemyRevCache.end())
                        {
                            std::vector<std::vector<std::int32_t>> table(enemyCount);
                            for (const std::size_t ei : liveCombatEnemies)
                            {
                                const std::array<TilePoint, 1> pt{m_input.enemies[ei].tile};
                                table[ei] = buildReverseTurnSteppedTurns(gId, pt, minR, maxR, mp);
                            }
                            it = combatEnemyRevCache.emplace(key, std::move(table)).first;
                        }
                        return &it->second;
                    };
                    struct CombatDropOption
                    {
                        TilePoint dropTile{INVALID_TILE};
                        TilePoint unloadTile{INVALID_TILE};
                        std::int32_t walkTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
                    };
                    using DropCacheKey = std::tuple<std::size_t, int, std::int32_t, std::int32_t, std::int32_t, bool>;
                    std::map<DropCacheKey, std::vector<std::vector<CombatDropOption>>> dropsByTrAndCombat;
                    const auto getCombatDrops = [&](std::size_t trTi, int cGridId, std::int32_t minR, std::int32_t maxR,
                                                    std::int32_t cMove, bool cCanMoveAndFire)
                        -> const std::vector<std::vector<CombatDropOption>> * {
                        if (cGridId < 0 || cGridId >= static_cast<int>(gridCount))
                            return nullptr;
                        const std::int32_t effCMove = std::max<std::int32_t>(1, cMove);
                        const DropCacheKey dKey{trTi, cGridId, minR, maxR, effCMove, cCanMoveAndFire};
                        auto it = dropsByTrAndCombat.find(dKey);
                        if (it != dropsByTrAndCombat.end())
                            return &it->second;
                        const auto * revTablePtr = getCombatEnemyRev(cGridId, minR, maxR, effCMove);
                        if (revTablePtr == nullptr)
                            return nullptr;
                        const auto & revTable = *revTablePtr;
                        const auto & trTmpl = m_input.templates[trTi];
                        const auto & trGrid = m_input.grids[static_cast<std::size_t>(trTmpl.gridId)];
                        const auto & cGrid = m_input.grids[static_cast<std::size_t>(cGridId)];
                        const std::int32_t trMove = std::max<std::int32_t>(1, trTmpl.movementPoints);
                        std::vector<std::vector<CombatDropOption>> drops(enemyCount);
                        for (int y = 0; y < m_input.height; ++y)
                        {
                            for (int x = 0; x < m_input.width; ++x)
                            {
                                const TilePoint d{x, y};
                                if (!tileEnterable(trGrid, d) || !tileEnterable(cGrid, d))
                                    continue;
                                const std::size_t dIdx = cellIdxOf(d);
                                if (!trTmpl.canUnloadAtCell.empty() &&
                                    (dIdx >= trTmpl.canUnloadAtCell.size() || trTmpl.canUnloadAtCell[dIdx] == 0))
                                {
                                    continue;
                                }
                                std::array<TilePoint, ENTRY_DIRECTION_COUNT> validUTiles{};
                                std::array<std::size_t, ENTRY_DIRECTION_COUNT> validUIdx{};
                                int validCount = 0;
                                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                                {
                                    const StepVector st = entryStep(dir);
                                    const TilePoint u{x + st.dx, y + st.dy};
                                    if (u.x >= 0 && u.x < m_input.width && u.y >= 0 && u.y < m_input.height &&
                                        tileEnterable(cGrid, u))
                                    {
                                        validUTiles[static_cast<std::size_t>(validCount)] = u;
                                        validUIdx[static_cast<std::size_t>(validCount)] = cellIdxOf(u);
                                        ++validCount;
                                    }
                                }
                                if (validCount == 0)
                                    continue;
                                for (const std::size_t ei : liveCombatEnemies)
                                {
                                    const auto & rev = revTable[ei];
                                    std::int32_t bestT = UNIFIED_PROD_UNREACHABLE_TURNS;
                                    TilePoint bestU = INVALID_TILE;
                                    for (int k = 0; k < validCount; ++k)
                                    {
                                        const std::size_t uIdx = validUIdx[static_cast<std::size_t>(k)];
                                        if (uIdx < rev.size() && rev[uIdx] < bestT)
                                        {
                                            bestT = rev[uIdx];
                                            bestU = validUTiles[static_cast<std::size_t>(k)];
                                        }
                                    }
                                    if (bestT < UNIFIED_PROD_UNREACHABLE_TURNS)
                                        drops[ei].push_back({d, bestU, bestT});
                                }
                            }
                        }
                        const auto walkTurnsWave1 = [&](std::int32_t mt) noexcept -> std::int32_t {
                            if (cCanMoveAndFire)
                                return std::max<std::int32_t>(0, mt - 1);
                            return mt == 0 ? 0 : (mt + 1);
                        };
                        const auto walkTurnsBoard = [&](std::int32_t mt) noexcept -> std::int32_t {
                            if (cCanMoveAndFire)
                                return std::max<std::int32_t>(0, mt - 1);
                            return mt;
                        };
                        std::map<std::size_t, std::vector<std::int32_t>> trRevByDropCell;
                        for (const std::size_t ei : liveCombatEnemies)
                        {
                            auto & list = drops[ei];
                            if (list.size() <= 1)
                                continue;
                            std::ranges::sort(list, [](const CombatDropOption & a, const CombatDropOption & b) {
                                return std::tuple{a.walkTurns, a.dropTile.x, a.dropTile.y} <
                                       std::tuple{b.walkTurns, b.dropTile.x, b.dropTile.y};
                            });
                            std::vector<std::uint8_t> dom(list.size(), 0);
                            std::vector<CombatDropOption> kept;
                            kept.reserve(list.size());
                            for (std::size_t i = 0; i < list.size(); ++i)
                            {
                                if (dom[i] != 0)
                                    continue;
                                kept.push_back(list[i]);
                                const std::int32_t wt1I = walkTurnsWave1(list[i].walkTurns);
                                const std::int32_t wtBI = walkTurnsBoard(list[i].walkTurns);
                                bool anyHigher = false;
                                for (std::size_t j = i + 1; j < list.size(); ++j)
                                {
                                    if (dom[j] == 0 && walkTurnsWave1(list[j].walkTurns) > wt1I &&
                                        walkTurnsBoard(list[j].walkTurns) > wtBI)
                                    {
                                        anyHigher = true;
                                        break;
                                    }
                                }
                                if (!anyHigher)
                                    continue;
                                const std::size_t iCell = cellIdxOf(list[i].dropTile);
                                auto revIt = trRevByDropCell.find(iCell);
                                if (revIt == trRevByDropCell.end())
                                {
                                    const std::array<TilePoint, 1> pt{list[i].dropTile};
                                    revIt = trRevByDropCell.emplace(
                                        iCell, buildReverseTurnSteppedTurns(trTmpl.gridId, pt, 0, 0, trMove)).first;
                                }
                                const auto & d1Rev = revIt->second;
                                if (d1Rev.size() < cells)
                                    continue;
                                for (std::size_t j = i + 1; j < list.size(); ++j)
                                {
                                    if (dom[j] != 0)
                                        continue;
                                    const std::int32_t wt1J = walkTurnsWave1(list[j].walkTurns);
                                    const std::int32_t wtBJ = walkTurnsBoard(list[j].walkTurns);
                                    if (wt1J <= wt1I || wtBJ <= wtBI)
                                        continue;
                                    const std::int32_t sailDelta = d1Rev[cellIdxOf(list[j].dropTile)];
                                    if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                        continue;
                                    if (wt1I + sailDelta <= wt1J && wtBI + sailDelta <= wtBJ)
                                        dom[j] = 1;
                                }
                            }
                            list = std::move(kept);
                        }
                        it = dropsByTrAndCombat.emplace(dKey, std::move(drops)).first;
                        return &it->second;
                    };
                    const auto upsertWaitingCombatLeg = [&](std::vector<std::vector<FastCache::WaitingTransportCombatLeg>> & dstTable,
                                                            std::size_t stKey, int cti, std::size_t ei,
                                                            std::int32_t boardMoveTurns, TilePoint unloadTile,
                                                            TilePoint bestFireSq, bool indirectNeedsSetup,
                                                            int sourceSiteIdx) {
                        const auto & cTmpl = m_input.templates[static_cast<std::size_t>(cti)];
                        const auto & enemy = m_input.enemies[ei];
                        const auto computeDestScreen = [&](TilePoint uTile) -> bool {
                            if (cTmpl.canMoveAndFire || uTile == INVALID_TILE)
                                return false;
                            const std::size_t uCell = cellIdxOf(uTile);
                            const auto screenReaches = [&](TilePoint tile, int gridId, std::int32_t mv) -> bool {
                                if (gridId < 0 || gridId >= static_cast<int>(gridCount) || tile == INVALID_TILE || mv <= 0)
                                    return false;
                                const auto * lf = getTileForward(gridId, tile);
                                const std::int64_t lfCap =
                                    static_cast<std::int64_t>(std::max<std::int32_t>(1, H - 1)) *
                                    static_cast<std::int64_t>(std::max<std::int32_t>(1, mv));
                                return lf != nullptr && uCell < lf->size() && static_cast<std::int64_t>((*lf)[uCell]) <= lfCap;
                            };
                            if (!m_input.friendlyCombatUnits.empty())
                            {
                                for (const auto & fu : m_input.friendlyCombatUnits)
                                {
                                    if (fu.canCapture || fu.liveCapital <= 0 || fu.bypassesGroundDefense ||
                                        (fu.unitType & GameEnums::UnitType_Naval) != 0)
                                    {
                                        continue;
                                    }
                                    if (screenReaches(fu.tile, fu.gridId, fu.movementPoints))
                                        return true;
                                }
                            }
                            else
                            {
                                for (const auto & lp : m_input.friendlyPassengers)
                                {
                                    if (!lp.hasWeapons || lp.canCapture || lp.liveCapital <= 0)
                                        continue;
                                    if (screenReaches(lp.tile, lp.gridId, lp.movementPoints))
                                        return true;
                                }
                            }
                            return false;
                        };
                        auto & list = dstTable[stKey];
                        for (auto & existing : list)
                        {
                            if (existing.enemyIdx == ei && existing.sourceSiteIdx == sourceSiteIdx)
                            {
                                if (boardMoveTurns < existing.boardMoveTurns ||
                                    (boardMoveTurns == existing.boardMoveTurns && !indirectNeedsSetup && existing.indirectNeedsSetup))
                                {
                                    existing.boardMoveTurns = boardMoveTurns;
                                    existing.unloadTile = unloadTile;
                                    existing.bestFireSq = bestFireSq;
                                    existing.indirectNeedsSetup = indirectNeedsSetup;
                                    existing.firstTargetIndirectRetaliates = !cTmpl.canMoveAndFire && enemy.canMoveAndFire &&
                                        bestFireSq != INVALID_TILE &&
                                        (enemyAttackTurnsToTile(ei, bestFireSq) - enemy.spawnDelayTurns) <= 1;
                                    existing.destHasFriendlyScreen = computeDestScreen(unloadTile);
                                }
                                return;
                            }
                        }
                        const double baseDmg = ei < cTmpl.baseDamageVsEnemy.size() ? cTmpl.baseDamageVsEnemy[ei] : -1.0;
                        if (baseDmg <= 0.0)
                            return;
                        const double retDmg = ei < cTmpl.returnDamageFromEnemy.size() ? cTmpl.returnDamageFromEnemy[ei] : 0.0;
                        const double eStrike = (ei < cTmpl.enemyFirstStrikeVsMe.size() && enemyCanStrikeTemplate(cTmpl, ei, enemy))
                            ? cTmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                        const double counterDmg = ei < cTmpl.counterDamageWhenStruck.size() ? cTmpl.counterDamageWhenStruck[ei] : 0.0;
                        const bool openFieldMobile = !cTmpl.canMoveAndFire && enemy.movementPoints > 0 &&
                            enemy.directAttackSlots > 1;
                        const bool fasterFleeingEnemy = enemy.movementPoints > cTmpl.movementPoints && retDmg <= 0.0;
                        const bool speculativeUnbuiltAir = enemy.bypassesGroundScreen && enemy.isProjected && !fast.hasLiveAirEnemy;
                        const bool firstTargetIndirectRetaliates = !cTmpl.canMoveAndFire && enemy.canMoveAndFire &&
                            bestFireSq != INVALID_TILE &&
                            (enemyAttackTurnsToTile(ei, bestFireSq) - enemy.spawnDelayTurns) <= 1;
                        const bool destHasFriendlyScreen = computeDestScreen(unloadTile);
                        list.push_back(FastCache::WaitingTransportCombatLeg{
                            ei, boardMoveTurns, unloadTile, bestFireSq, baseDmg, retDmg, eStrike, counterDmg,
                            openFieldMobile, fasterFleeingEnemy, speculativeUnbuiltAir, indirectNeedsSetup,
                            firstTargetIndirectRetaliates, destHasFriendlyScreen, sourceSiteIdx});
                    };

                    std::int32_t totalLiveCombatTransportCount = 0;
                    std::int32_t totalLiveCombatTransportSlots = 0;
                    for (const auto & liveTr : m_input.friendlyTransports)
                    {
                        if (liveTr.templateIndex < 0 || liveTr.templateIndex >= static_cast<int>(tmplCount) ||
                            fast.tmplCarriesCombat[static_cast<std::size_t>(liveTr.templateIndex)] == 0)
                        {
                            continue;
                        }
                        const std::int32_t freeSlots = std::max<std::int32_t>(0, liveTr.loadingPlace - liveTr.loadedCount);
                        if (freeSlots > 0)
                        {
                            ++totalLiveCombatTransportCount;
                            totalLiveCombatTransportSlots += freeSlots;
                        }
                    }

                    std::vector<std::uint8_t> livePassengerHasFerry(m_input.friendlyPassengers.size(), 0);
                    // Detect live passengers stranded on a locally overrun island and compute earliest doom turn.
                    std::vector<std::uint8_t> livePassengerOnOverrunIsland(m_input.friendlyPassengers.size(), 0);
                    std::vector<std::int32_t> livePassengerDoomTurn(
                        m_input.friendlyPassengers.size(), UNIFIED_PROD_UNREACHABLE_TURNS);
                    const auto friendlySupportTurnsToTile = [&](const ProductionFriendlyCombatUnit & fu,
                                                                TilePoint target) -> std::int32_t {
                        if (fu.tile == INVALID_TILE || target == INVALID_TILE)
                            return UNIFIED_PROD_UNREACHABLE_TURNS;
                        const std::int32_t effMin = std::max<std::int32_t>(1, fu.minRange);
                        const std::int32_t effMax = std::max(effMin, fu.maxRange);
                        const int md = manhattanDistance(fu.tile, target);
                        if (md == 0 || (md >= effMin && md <= effMax))
                            return 1;
                        if (fu.movementPoints <= 0 || fu.gridId < 0 || fu.gridId >= static_cast<int>(gridCount))
                            return UNIFIED_PROD_UNREACHABLE_TURNS;
                        const auto * ff = getTileForward(fu.gridId, fu.tile);
                        const std::int32_t ringMin = effMin == 1 ? 0 : effMin;
                        const std::int32_t rawMt = exactMoveTurnsToRing(
                            fu.gridId, fu.tile, target, ringMin, effMax, fu.movementPoints, nullptr, ff);
                        if (rawMt >= UNIFIED_PROD_UNREACHABLE_TURNS)
                            return UNIFIED_PROD_UNREACHABLE_TURNS;
                        const std::int32_t mt = std::max<std::int32_t>(1, rawMt);
                        return fu.canMoveAndFire ? mt : (mt + 1);
                    };
                    for (std::size_t li = 0; li < m_input.friendlyPassengers.size(); ++li)
                    {
                        const auto & lp = m_input.friendlyPassengers[li];
                        if ((!lp.hasWeapons && !lp.canCapture) || lp.liveCapital <= 0 ||
                            lp.gridId < 0 || lp.gridId >= static_cast<int>(gridCount) || lp.tile == INVALID_TILE)
                        {
                            continue;
                        }
                        const auto * pFwdPtr = getTileForward(lp.gridId, lp.tile);
                        if (pFwdPtr == nullptr || pFwdPtr->size() < cells)
                            continue;
                        const std::int64_t lpHorizonCostCap =
                            static_cast<std::int64_t>(std::max<std::int32_t>(1, H - 1)) *
                            static_cast<std::int64_t>(std::max<std::int32_t>(1, lp.movementPoints));
                        MilliFunds islandFriendlyCap = 0;
                        if (!m_input.friendlyCombatUnits.empty())
                        {
                            for (const auto & fu : m_input.friendlyCombatUnits)
                            {
                                if (fu.canCapture || fu.liveCapital <= 0 || fu.tile == INVALID_TILE)
                                    continue;
                                const std::size_t fc = cellIdxOf(fu.tile);
                                if ((fc < pFwdPtr->size() && static_cast<std::int64_t>((*pFwdPtr)[fc]) <= lpHorizonCostCap) ||
                                    friendlySupportTurnsToTile(fu, lp.tile) <= 2)
                                {
                                    islandFriendlyCap += fu.liveCapital;
                                }
                            }
                        }
                        else
                        {
                            for (const auto & fp : m_input.friendlyPassengers)
                            {
                                if (!fp.hasWeapons || fp.canCapture || fp.liveCapital <= 0 || fp.tile == INVALID_TILE)
                                    continue;
                                const std::size_t fc = cellIdxOf(fp.tile);
                                if (fc < pFwdPtr->size() && static_cast<std::int64_t>((*pFwdPtr)[fc]) <= lpHorizonCostCap)
                                    islandFriendlyCap += fp.liveCapital;
                            }
                        }
                        struct IslandEnemyAttacker
                        {
                            std::int32_t arriveT{UNIFIED_PROD_UNREACHABLE_TURNS};
                            MilliFunds liveCap{0};
                            double hitHpPerTurn{0.0};
                            bool isDirect{true};
                        };
                        std::vector<IslandEnemyAttacker> islandAttackers;
                        MilliFunds islandEnemyCap = 0;
                        const bool hasLpTmpl = lp.templateIndex >= 0 && lp.templateIndex < static_cast<int>(tmplCount);
                        const double lpHp = hasLpTmpl && m_input.templates[static_cast<std::size_t>(lp.templateIndex)].cost > 0
                            ? std::clamp(
                                  UNIFIED_PROD_FULL_HP * static_cast<double>(lp.liveCapital) /
                                      static_cast<double>(m_input.templates[static_cast<std::size_t>(lp.templateIndex)].cost),
                                  1.0, UNIFIED_PROD_FULL_HP)
                            : UNIFIED_PROD_FULL_HP;
                        for (std::size_t ei = 0; ei < enemyCount; ++ei)
                        {
                            const auto & e = m_input.enemies[ei];
                            if (e.hp <= 0.0 || e.isProjected || e.replacementCost <= 0 || e.tile == INVALID_TILE)
                                continue;
                            const std::size_t ec = cellIdxOf(e.tile);
                            const std::int32_t tStrike = std::max<std::int32_t>(1, enemyAttackTurnsToTile(ei, lp.tile));
                            if ((ec < pFwdPtr->size() && static_cast<std::int64_t>((*pFwdPtr)[ec]) <= lpHorizonCostCap) ||
                                tStrike <= 2)
                            {
                                const MilliFunds eCap = static_cast<MilliFunds>(std::llround(
                                    (static_cast<double>(e.replacementCost) * e.hp) / UNIFIED_PROD_FULL_HP));
                                islandEnemyCap += eCap;
                                if (tStrike < H)
                                {
                                    double rawStrike = UNIFIED_PROD_PERCENT_SCALE;
                                    if (hasLpTmpl)
                                    {
                                        const auto & lpTmpl = m_input.templates[static_cast<std::size_t>(lp.templateIndex)];
                                        rawStrike = (ei < lpTmpl.enemyFirstStrikeVsMe.size() &&
                                                     enemyCanStrikeTemplate(lpTmpl, ei, e))
                                            ? lpTmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                                    }
                                    const double hitHp = std::min(
                                        UNIFIED_PROD_FULL_HP,
                                        (rawStrike * (e.hp / UNIFIED_PROD_FULL_HP)) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                                    if (hitHp > 0.0)
                                        islandAttackers.push_back({tStrike, eCap, hitHp, e.minRange <= 1});
                                }
                            }
                        }
                        if (islandEnemyCap > islandFriendlyCap)
                        {
                            livePassengerOnOverrunIsland[li] = 1;
                            std::ranges::sort(islandAttackers, [](const IslandEnemyAttacker & a, const IslandEnemyAttacker & b) {
                                return a.hitHpPerTurn > b.hitHpPerTurn;
                            });
                            for (std::int32_t t = 1; t < H; ++t)
                            {
                                MilliFunds eCapByT = 0;
                                for (const auto & ia : islandAttackers)
                                {
                                    if (ia.arriveT <= t)
                                        eCapByT += ia.liveCap;
                                }
                                if (eCapByT <= islandFriendlyCap)
                                    continue;
                                const MilliFunds surplusCap = eCapByT - islandFriendlyCap;
                                MilliFunds spentSurplus = 0;
                                double cumHitHp = 0.0;
                                std::int32_t directUsed = 0;
                                const std::int32_t directSlotBudget = UNIFIED_PROD_OPEN_ADJACENT_SLOTS * t;
                                for (const auto & ia : islandAttackers)
                                {
                                    if (ia.arriveT > t || spentSurplus >= surplusCap)
                                        continue;
                                    const std::int32_t activeTurns = t - ia.arriveT + 1;
                                    if (ia.isDirect)
                                    {
                                        if (directUsed >= directSlotBudget)
                                            continue;
                                        directUsed += activeTurns;
                                    }
                                    cumHitHp += ia.hitHpPerTurn * static_cast<double>(activeTurns);
                                    spentSurplus += ia.liveCap;
                                    if (cumHitHp >= lpHp)
                                        break;
                                }
                                if (cumHitHp >= lpHp)
                                {
                                    livePassengerDoomTurn[li] = t;
                                    break;
                                }
                            }
                        }
                    }
                    for (std::size_t ti = 0; ti < tmplCount; ++ti)
                    {
                        if (fast.tmplCarriesCombat[ti] == 0)
                            continue;
                        const auto & trTmpl = m_input.templates[ti];
                        const auto & trGrid = m_input.grids[static_cast<std::size_t>(trTmpl.gridId)];
                        const auto canLoadCell = [&](TilePoint t) -> bool {
                            if (!tileEnterable(trGrid, t))
                                return false;
                            const std::size_t idx = cellIdxOf(t);
                            return trTmpl.canLoadAtCell.empty() ||
                                   (idx < trTmpl.canLoadAtCell.size() && trTmpl.canLoadAtCell[idx] != 0);
                        };
                        for (std::size_t si = 0; si < siteCount; ++si)
                        {
                            const auto & site = m_input.sites[si];
                            if (site.owner != OwnerSign::Ours)
                                continue;
                            if (std::ranges::find(site.buildableTemplateIndices, static_cast<int>(ti)) ==
                                site.buildableTemplateIndices.end())
                            {
                                continue;
                            }
                            const auto * trFromSitePtr = getSiteForward(trTmpl.gridId, static_cast<int>(si));
                            if (trFromSitePtr == nullptr || trFromSitePtr->size() < cells)
                                continue;
                            const auto & trFromSite = *trFromSitePtr;
                            auto & tsd = fast.transportBySiteTmpl[si * tmplCount + ti];
                            tsd.liveCombatTransportCount = totalLiveCombatTransportCount;
                            tsd.liveCombatTransportSlots = totalLiveCombatTransportSlots;

                            // 1) Live compatible combat passengers (plus overrun-island evacuation legs for combat/cappers).
                            for (std::size_t li = 0; li < m_input.friendlyPassengers.size(); ++li)
                            {
                                const auto & lp = m_input.friendlyPassengers[li];
                                const bool isOverrunEvac = livePassengerOnOverrunIsland[li] != 0;
                                if ((!isOverrunEvac && (lp.canCapture || !lp.hasWeapons)) || lp.liveCapital <= 0 ||
                                    lp.templateIndex < 0 || lp.templateIndex >= static_cast<int>(tmplCount) ||
                                    lp.gridId < 0 || lp.gridId >= static_cast<int>(gridCount) ||
                                    lp.movementPoints <= 0 || lp.tile == INVALID_TILE ||
                                    !canCarryTemplate(trTmpl, lp.templateIndex))
                                {
                                    continue;
                                }
                                const auto & pTmpl = m_input.templates[static_cast<std::size_t>(lp.templateIndex)];
                                if ((!isOverrunEvac && !pTmpl.hasWeapons) || pTmpl.cost <= 0)
                                    continue;
                                const auto * pFwdPtr = getTileForward(lp.gridId, lp.tile);
                                if (pFwdPtr == nullptr || pFwdPtr->size() < cells)
                                    continue;
                                const auto & pFwd = *pFwdPtr;
                                const auto & pGrid = m_input.grids[static_cast<std::size_t>(lp.gridId)];
                                struct LiveEmbark
                                {
                                    TilePoint tile{INVALID_TILE};
                                    std::int32_t meetT{UNIFIED_PROD_UNREACHABLE_TURNS};
                                };
                                std::vector<LiveEmbark> embarks;
                                for (int y = 0; y < m_input.height; ++y)
                                {
                                    for (int x = 0; x < m_input.width; ++x)
                                    {
                                        const TilePoint e{x, y};
                                        if (!canLoadCell(e) || !tileEnterable(pGrid, e))
                                            continue;
                                        const std::size_t eIdx = cellIdxOf(e);
                                        const std::int32_t tTr = exactMoveTurns(
                                            trTmpl.gridId, m_input.sites[si].tile, eIdx, trTmpl.movementPoints, &trFromSite);
                                        const std::int32_t tP = exactMoveTurns(
                                            lp.gridId, lp.tile, eIdx, lp.movementPoints, &pFwd);
                                        if (tTr >= UNIFIED_PROD_UNREACHABLE_TURNS || tP >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                        {
                                            continue;
                                        }
                                        embarks.push_back({e, std::max(tTr, tP)});
                                    }
                                }
                                if (embarks.empty())
                                    continue;
                                std::ranges::sort(embarks, [](const LiveEmbark & a, const LiveEmbark & b) {
                                    return std::tuple{a.meetT, a.tile.x, a.tile.y} <
                                           std::tuple{b.meetT, b.tile.x, b.tile.y};
                                });
                                const std::int32_t trMove = std::max<std::int32_t>(1, trTmpl.movementPoints);
                                std::vector<LiveEmbark> keptEmbarks;
                                std::vector<const std::vector<std::int32_t> *> embarkFwds;
                                keptEmbarks.reserve(embarks.size());
                                embarkFwds.reserve(embarks.size());
                                std::vector<std::uint8_t> domEm(embarks.size(), 0);
                                for (std::size_t i = 0; i < embarks.size(); ++i)
                                {
                                    if (domEm[i] != 0)
                                        continue;
                                    const auto * ef = getTileForward(trTmpl.gridId, embarks[i].tile);
                                    keptEmbarks.push_back(embarks[i]);
                                    embarkFwds.push_back(ef);
                                    if (ef == nullptr || ef->size() < cells)
                                        continue;
                                    for (std::size_t j = i + 1; j < embarks.size(); ++j)
                                    {
                                        if (domEm[j] != 0 || embarks[j].meetT <= embarks[i].meetT)
                                            continue;
                                        const std::int32_t sailDelta = exactMoveTurns(
                                            trTmpl.gridId, embarks[i].tile, cellIdxOf(embarks[j].tile), trMove, ef);
                                        if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                            continue;
                                        if (embarks[i].meetT + sailDelta <= embarks[j].meetT)
                                            domEm[j] = 1;
                                    }
                                }
                                embarks = std::move(keptEmbarks);
                                const std::int32_t minR = std::max<std::int32_t>(1, pTmpl.minRange);
                                const std::int32_t maxR = std::max<std::int32_t>(minR, pTmpl.maxRange);
                                const auto * dropsPtr = getCombatDrops(
                                    ti, lp.gridId, minR, maxR, lp.movementPoints, pTmpl.canMoveAndFire);
                                if (dropsPtr == nullptr)
                                    continue;
                                const auto & drops = *dropsPtr;
                                FastCache::TransportCombatFerryLeg cLeg;
                                cLeg.passengerTmplIdx = lp.templateIndex;
                                cLeg.livePassengerIdx = static_cast<int>(li);
                                cLeg.factorySiteIdx = -1;
                                cLeg.passengerCost = lp.liveCapital;
                                cLeg.passengerHp = std::clamp(
                                    UNIFIED_PROD_FULL_HP * static_cast<double>(lp.liveCapital) /
                                        static_cast<double>(std::max<MilliFunds>(1, pTmpl.cost)),
                                    1.0, UNIFIED_PROD_FULL_HP);
                                for (const std::size_t ei : liveCombatEnemies)
                                {
                                    if (ei >= pTmpl.baseDamageVsEnemy.size() || pTmpl.baseDamageVsEnemy[ei] <= 0.0 ||
                                        drops[ei].empty())
                                    {
                                        continue;
                                    }
                                    const std::int32_t walkToEnemy = tileToEnemyMoveAndSquare(lp.tile, pTmpl, ei, pFwdPtr).first;
                                    std::int32_t bestArrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                                    std::int32_t bestRt = UNIFIED_PROD_UNREACHABLE_TURNS;
                                    TilePoint bestUnload = INVALID_TILE;
                                    for (std::size_t emi = 0; emi < embarks.size(); ++emi)
                                    {
                                        const auto * ef = embarkFwds[emi];
                                        if (ef == nullptr)
                                            continue;
                                        for (const auto & dop : drops[ei])
                                        {
                                            const std::size_t dIdx = cellIdxOf(dop.dropTile);
                                            const std::int32_t rawSail = exactMoveTurns(
                                                trTmpl.gridId, embarks[emi].tile, dIdx, trTmpl.movementPoints, ef);
                                            if (rawSail >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                                continue;
                                            const std::int32_t sailT = std::max<std::int32_t>(1, rawSail);
                                            const std::int32_t walkT = pTmpl.canMoveAndFire
                                                ? std::max<std::int32_t>(0, dop.walkTurns - 1)
                                                : (dop.walkTurns == 0 ? 0 : (dop.walkTurns + 1));
                                            const std::int32_t arriveT = 1 + embarks[emi].meetT + sailT + 1 + walkT;
                                            if (arriveT < bestArrive)
                                            {
                                                bestArrive = arriveT;
                                                bestRt = sailT * 2;
                                                bestUnload = dop.unloadTile;
                                            }
                                        }
                                    }
                                    if (bestArrive < walkToEnemy && bestArrive < m_ferryHorizon)
                                    {
                                        const TilePoint bestSq = tileToEnemyMoveAndSquare(bestUnload, pTmpl, ei).second;
                                        cLeg.reachableEnemies.push_back({ei, bestArrive, bestRt, bestUnload, bestSq});
                                    }
                                }
                                if (isOverrunEvac)
                                {
                                    // Find fastest safe off-island unload (onto a winnable/safe landmass away from the overrun island).
                                    std::int32_t bestEvacArrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                                    std::int32_t bestEvacMeet = std::max<std::int32_t>(1, embarks.front().meetT);
                                    for (const auto & eLeg : cLeg.reachableEnemies)
                                    {
                                        if (eLeg.enemyIdx < fast.enemyLocalEnemyCap.size() &&
                                            fast.enemyLocalEnemyCap[eLeg.enemyIdx] <=
                                                fast.enemyLocalFriendlyCap[eLeg.enemyIdx] + lp.liveCapital)
                                        {
                                            bestEvacArrive = std::min(bestEvacArrive, eLeg.arriveTurns);
                                        }
                                    }
                                    if (bestEvacArrive >= m_ferryHorizon)
                                    {
                                        for (std::size_t emi = 0; emi < embarks.size(); ++emi)
                                        {
                                            const auto * ef = embarkFwds[emi];
                                            if (ef == nullptr || ef->size() < cells)
                                                continue;
                                            const std::int32_t emMeet = std::max<std::int32_t>(1, embarks[emi].meetT);
                                            for (std::size_t osi = 0; osi < siteCount; ++osi)
                                            {
                                                if (m_input.sites[osi].owner != OwnerSign::Ours ||
                                                    fast.siteOverrunTurn[osi] < H)
                                                {
                                                    continue;
                                                }
                                                const TilePoint stTile = m_input.sites[osi].tile;
                                                const std::size_t sCell = cellIdxOf(stTile);
                                                const std::int64_t sHorizonCap =
                                                    static_cast<std::int64_t>(std::max<std::int32_t>(1, H - 1)) *
                                                    static_cast<std::int64_t>(std::max<std::int32_t>(1, lp.movementPoints));
                                                if (sCell < pFwd.size() && static_cast<std::int64_t>(pFwd[sCell]) <= sHorizonCap)
                                                    continue;
                                                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                                                {
                                                    const StepVector sv = entryStep(dir);
                                                    const int dx = stTile.x + sv.dx;
                                                    const int dy = stTile.y + sv.dy;
                                                    if (dx < 0 || dx >= m_input.width || dy < 0 || dy >= m_input.height)
                                                        continue;
                                                    const std::size_t dIdx = cellIdxOf({dx, dy});
                                                    const bool unloadOk = trTmpl.canUnloadAtCell.empty() ||
                                                        (dIdx < trTmpl.canUnloadAtCell.size() && trTmpl.canUnloadAtCell[dIdx] != 0);
                                                    if (!unloadOk)
                                                        continue;
                                                    const std::int32_t rawSail = exactMoveTurns(
                                                        trTmpl.gridId, embarks[emi].tile, dIdx, trTmpl.movementPoints, ef);
                                                    if (rawSail >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                                        continue;
                                                    const std::int32_t sailT = std::max<std::int32_t>(1, rawSail);
                                                    const std::int32_t candArrive = 1 + embarks[emi].meetT + sailT + 1;
                                                    if (candArrive < bestEvacArrive)
                                                    {
                                                        bestEvacArrive = candArrive;
                                                        bestEvacMeet = emMeet;
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    if (bestEvacArrive < m_ferryHorizon)
                                    {
                                        cLeg.evacSavedCapital = lp.liveCapital;
                                        cLeg.evacArriveTurns = bestEvacArrive;
                                        cLeg.evacMeetTurn = bestEvacMeet;
                                        cLeg.evacDoomTurn = livePassengerDoomTurn[li];
                                    }
                                }
                                if (!cLeg.reachableEnemies.empty() || cLeg.evacSavedCapital > 0)
                                {
                                    livePassengerHasFerry[li] = 1;
                                    tsd.liveCombatLegs.push_back(std::move(cLeg));
                                }
                            }

                            // 2) Own-factory compatible buildable combat templates (factoryCombatLegs + Wave-0 boarding legs).
                            for (std::size_t fsi = 0; fsi < siteCount; ++fsi)
                            {
                                const auto & fSite = m_input.sites[fsi];
                                if (fSite.owner != OwnerSign::Ours)
                                    continue;
                                struct FacEmbark
                                {
                                    TilePoint tile{INVALID_TILE};
                                    std::int32_t meetWave1{0};
                                    std::int32_t meetSameWave{0};
                                    const std::vector<std::int32_t> * fwd{nullptr};
                                };
                                std::map<std::pair<int, std::int32_t>, std::vector<FacEmbark>> embarksByGridMove;
                                for (const int cti : fSite.buildableTemplateIndices)
                                {
                                    if (cti < 0 || cti >= static_cast<int>(tmplCount))
                                        continue;
                                    const auto & cTmpl = m_input.templates[static_cast<std::size_t>(cti)];
                                    if (!cTmpl.hasWeapons || cTmpl.canCapture || cTmpl.cost <= 0 ||
                                        cTmpl.gridId < 0 || cTmpl.gridId >= static_cast<int>(gridCount) ||
                                        cTmpl.movementPoints <= 0 || !canCarryTemplate(trTmpl, cti))
                                    {
                                        continue;
                                    }
                                    const std::pair<int, std::int32_t> gmKey{cTmpl.gridId, cTmpl.movementPoints};
                                    auto emIt = embarksByGridMove.find(gmKey);
                                    if (emIt == embarksByGridMove.end())
                                    {
                                        std::vector<FacEmbark> rawList;
                                        const auto * fFwdPtr = getSiteForward(cTmpl.gridId, static_cast<int>(fsi));
                                        if (fFwdPtr != nullptr && fFwdPtr->size() >= cells)
                                        {
                                            const auto & fFwd = *fFwdPtr;
                                            const auto & cGrid = m_input.grids[static_cast<std::size_t>(cTmpl.gridId)];
                                            const std::int32_t trMove = std::max<std::int32_t>(1, trTmpl.movementPoints);
                                            for (int y = 0; y < m_input.height; ++y)
                                            {
                                                for (int x = 0; x < m_input.width; ++x)
                                                {
                                                    const TilePoint e{x, y};
                                                    if (!canLoadCell(e) || !tileEnterable(cGrid, e))
                                                        continue;
                                                    const std::size_t eIdx = cellIdxOf(e);
                                                    const std::int32_t tTr = exactMoveTurns(
                                                        trTmpl.gridId, m_input.sites[si].tile, eIdx, trMove, &trFromSite);
                                                    const std::int32_t tF = exactMoveTurns(
                                                        cTmpl.gridId, fSite.tile, eIdx, cTmpl.movementPoints, &fFwd);
                                                    if (tTr >= UNIFIED_PROD_UNREACHABLE_TURNS || tF >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                                    {
                                                        continue;
                                                    }
                                                    rawList.push_back({e, std::max(tTr, 1 + tF), std::max(tTr, tF), nullptr});
                                                }
                                            }
                                            std::ranges::sort(rawList, [](const FacEmbark & a, const FacEmbark & b) {
                                                return std::tuple{a.meetSameWave, a.meetWave1, a.tile.x, a.tile.y} <
                                                       std::tuple{b.meetSameWave, b.meetWave1, b.tile.x, b.tile.y};
                                            });
                                            std::vector<FacEmbark> kept;
                                            kept.reserve(rawList.size());
                                            std::vector<std::uint8_t> domEm(rawList.size(), 0);
                                            for (std::size_t i = 0; i < rawList.size(); ++i)
                                            {
                                                if (domEm[i] != 0)
                                                    continue;
                                                const auto * ef = getTileForward(trTmpl.gridId, rawList[i].tile);
                                                rawList[i].fwd = ef;
                                                kept.push_back(rawList[i]);
                                                if (ef == nullptr || ef->size() < cells)
                                                    continue;
                                                for (std::size_t j = i + 1; j < rawList.size(); ++j)
                                                {
                                                    if (domEm[j] != 0)
                                                        continue;
                                                    if (rawList[j].meetSameWave <= rawList[i].meetSameWave ||
                                                        rawList[j].meetWave1 <= rawList[i].meetWave1)
                                                    {
                                                        continue;
                                                    }
                                                    const std::int32_t sailDelta = exactMoveTurns(
                                                        trTmpl.gridId, rawList[i].tile, cellIdxOf(rawList[j].tile), trMove, ef);
                                                    if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                                        continue;
                                                    if (rawList[i].meetSameWave + sailDelta <= rawList[j].meetSameWave &&
                                                        rawList[i].meetWave1 + sailDelta <= rawList[j].meetWave1)
                                                    {
                                                        domEm[j] = 1;
                                                    }
                                                }
                                            }
                                            rawList = std::move(kept);
                                        }
                                        emIt = embarksByGridMove.emplace(gmKey, std::move(rawList)).first;
                                    }
                                    const auto & embarks = emIt->second;
                                    if (embarks.empty())
                                        continue;
                                    const std::int32_t minR = std::max<std::int32_t>(1, cTmpl.minRange);
                                    const std::int32_t maxR = std::max<std::int32_t>(minR, cTmpl.maxRange);
                                    const auto * dropsPtr = getCombatDrops(
                                        ti, cTmpl.gridId, minR, maxR, cTmpl.movementPoints, cTmpl.canMoveAndFire);
                                    if (dropsPtr == nullptr)
                                        continue;
                                    const auto & drops = *dropsPtr;
                                    const std::size_t fStKey = fsi * tmplCount + static_cast<std::size_t>(cti);
                                    if (fStKey < fast.sc->siteTmplPrecomputed.size() && fast.sc->siteTmplPrecomputed[fStKey] == 0)
                                        ensureSiteTmplPrecomputed(static_cast<int>(fsi), cti);
                                    const std::size_t fFlatBase = fStKey * enemyCount;

                                    FastCache::TransportCombatFerryLeg fLeg;
                                    fLeg.passengerTmplIdx = cti;
                                    fLeg.livePassengerIdx = -1;
                                    fLeg.factorySiteIdx = static_cast<int>(fsi);
                                    fLeg.passengerCost = cTmpl.cost;
                                    fLeg.passengerHp = UNIFIED_PROD_FULL_HP;

                                    for (const std::size_t ei : liveCombatEnemies)
                                    {
                                        if (ei >= cTmpl.baseDamageVsEnemy.size() || cTmpl.baseDamageVsEnemy[ei] <= 0.0 ||
                                            drops[ei].empty())
                                        {
                                            continue;
                                        }
                                        const std::int32_t landMoveT = (fFlatBase + ei < fast.sc->siteToEnemyMoveTurns.size())
                                            ? fast.sc->siteToEnemyMoveTurns[fFlatBase + ei]
                                            : UNIFIED_PROD_UNREACHABLE_TURNS;
                                        std::int32_t bestWave1Arrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                                        std::int32_t bestWave1Rt = UNIFIED_PROD_UNREACHABLE_TURNS;
                                        TilePoint bestWave1Unload = INVALID_TILE;
                                        std::int32_t bestBoardMove = UNIFIED_PROD_UNREACHABLE_TURNS;
                                        TilePoint bestBoardUnload = INVALID_TILE;
                                        bool bestBoardNeedsSetup = false;
                                        for (const auto & em : embarks)
                                        {
                                            const auto * ef = em.fwd;
                                            if (ef == nullptr)
                                                continue;
                                            const std::int32_t meetWave1 = em.meetWave1;
                                            const std::int32_t meetSameWave = em.meetSameWave;
                                            for (const auto & dop : drops[ei])
                                            {
                                                const std::size_t dIdx = cellIdxOf(dop.dropTile);
                                                const std::int32_t rawSail = exactMoveTurns(
                                                    trTmpl.gridId, em.tile, dIdx, trTmpl.movementPoints, ef);
                                                if (rawSail >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                                    continue;
                                                const std::int32_t sailT = std::max<std::int32_t>(1, rawSail);
                                                const std::int32_t walkDirect =
                                                    std::max<std::int32_t>(0, dop.walkTurns - 1);
                                                const std::int32_t walkIndMove = dop.walkTurns;
                                                const bool indSetup = !cTmpl.canMoveAndFire && dop.walkTurns > 0;
                                                const std::int32_t walkT = cTmpl.canMoveAndFire ? walkDirect : (walkIndMove + (indSetup ? 1 : 0));
                                                const std::int32_t wave1Arrive = 1 + meetWave1 + sailT + 1 + walkT;
                                                if (wave1Arrive < bestWave1Arrive)
                                                {
                                                    bestWave1Arrive = wave1Arrive;
                                                    bestWave1Rt = sailT * 2;
                                                    bestWave1Unload = dop.unloadTile;
                                                }
                                                const std::int32_t boardMove = meetSameWave + sailT + 1 + (cTmpl.canMoveAndFire ? walkDirect : walkIndMove);
                                                if (boardMove < bestBoardMove)
                                                {
                                                    bestBoardMove = boardMove;
                                                    bestBoardUnload = dop.unloadTile;
                                                    bestBoardNeedsSetup = indSetup;
                                                }
                                            }
                                        }
                                        if (bestWave1Arrive < m_ferryHorizon &&
                                            (landMoveT >= UNIFIED_PROD_UNREACHABLE_TURNS || bestWave1Arrive < 1 + landMoveT))
                                        {
                                            const TilePoint bestSq = tileToEnemyMoveAndSquare(bestWave1Unload, cTmpl, ei).second;
                                            fLeg.reachableEnemies.push_back({ei, bestWave1Arrive, bestWave1Rt, bestWave1Unload, bestSq});
                                        }
                                        if (bestBoardMove < landMoveT && 1 + bestBoardMove < m_input.horizonTurns)
                                        {
                                            const TilePoint bestSq = tileToEnemyMoveAndSquare(bestBoardUnload, cTmpl, ei).second;
                                            upsertWaitingCombatLeg(
                                                fast.boughtTransportCombatBySiteTmpl, fStKey, cti, ei, bestBoardMove,
                                                bestBoardUnload, bestSq, bestBoardNeedsSetup, static_cast<int>(si));
                                        }
                                    }
                                    if (!fLeg.reachableEnemies.empty())
                                        tsd.factoryCombatLegs.push_back(std::move(fLeg));
                                }
                            }
                        }
                    }

                    // 3) Live combat-capable transports with open slots: localize slot drain to embarkable passengers.
                    bool anyUnguardedFerryProp = false;
                    for (std::size_t pi = 0; pi < propCount; ++pi)
                    {
                        if (!m_input.properties[pi].blocked &&
                            pi < fast.ownSiteCapperWalkFloorBase.size() &&
                            fast.ownSiteCapperWalkFloorBase[pi] >= UNIFIED_PROD_UNREACHABLE_TURNS &&
                            fast.propIsGuardedFerry[pi] == 0)
                        {
                            anyUnguardedFerryProp = true;
                            break;
                        }
                    }
                    struct CapperOnlyTrInfo
                    {
                        std::size_t tmplIdx{0};
                        const std::vector<std::int32_t> * fwd{nullptr};
                        std::int32_t maxReachCost{0};
                        std::int32_t freeSlots{0};
                    };
                    std::vector<CapperOnlyTrInfo> capperOnlyTransports;
                    for (const auto & liveTr : m_input.friendlyTransports)
                    {
                        if (liveTr.templateIndex < 0 || liveTr.templateIndex >= static_cast<int>(tmplCount) ||
                            liveTr.loadingPlace <= 0 || liveTr.tile == INVALID_TILE ||
                            fast.tmplCarriesCombat[static_cast<std::size_t>(liveTr.templateIndex)] != 0)
                        {
                            continue;
                        }
                        const std::int32_t fSlots = std::max<std::int32_t>(0, liveTr.loadingPlace - liveTr.loadedCount);
                        if (fSlots <= 0)
                            continue;
                        const auto & cTrTmpl = m_input.templates[static_cast<std::size_t>(liveTr.templateIndex)];
                        const auto * cTrFwd = getTileForward(cTrTmpl.gridId, liveTr.tile);
                        if (cTrFwd == nullptr || cTrFwd->size() < cells)
                            continue;
                        capperOnlyTransports.push_back({
                            static_cast<std::size_t>(liveTr.templateIndex), cTrFwd,
                            std::max<std::int32_t>(1, cTrTmpl.movementPoints) * 2, fSlots});
                    }
                    const auto claimReachableCapperOnlyTransport = [&](std::size_t li) -> bool {
                        const auto & lp = m_input.friendlyPassengers[li];
                        if (lp.gridId < 0 || lp.gridId >= static_cast<int>(gridCount) || lp.tile == INVALID_TILE)
                            return false;
                        const auto * pFwd = getTileForward(lp.gridId, lp.tile);
                        if (pFwd == nullptr || pFwd->size() < cells)
                            return false;
                        const std::int32_t pMaxCost = std::max<std::int32_t>(1, lp.movementPoints) * 2;
                        for (auto & ctr : capperOnlyTransports)
                        {
                            if (ctr.freeSlots <= 0)
                                continue;
                            const auto & cTrTmpl = m_input.templates[ctr.tmplIdx];
                            if (!canCarryTemplate(cTrTmpl, lp.templateIndex))
                                continue;
                            const auto & cTrGrid = m_input.grids[static_cast<std::size_t>(cTrTmpl.gridId)];
                            bool canMeet = false;
                            for (int y = 0; y < m_input.height && !canMeet; ++y)
                            {
                                for (int x = 0; x < m_input.width; ++x)
                                {
                                    const TilePoint e{x, y};
                                    if (!tileEnterable(cTrGrid, e))
                                        continue;
                                    const std::size_t eIdx = cellIdxOf(e);
                                    if ((*ctr.fwd)[eIdx] <= ctr.maxReachCost && (*pFwd)[eIdx] <= pMaxCost &&
                                        (cTrTmpl.canLoadAtCell.empty() ||
                                         (eIdx < cTrTmpl.canLoadAtCell.size() && cTrTmpl.canLoadAtCell[eIdx] != 0)))
                                    {
                                        canMeet = true;
                                        break;
                                    }
                                }
                            }
                            if (canMeet)
                            {
                                --ctr.freeSlots;
                                return true;
                            }
                        }
                        return false;
                    };
                    std::vector<std::uint8_t> passengerAssignedToLiveTr(m_input.friendlyPassengers.size(), 0);
                    for (const auto & liveTr : m_input.friendlyTransports)
                    {
                        if (liveTr.templateIndex < 0 || liveTr.templateIndex >= static_cast<int>(tmplCount) ||
                            liveTr.loadingPlace <= 0 || liveTr.tile == INVALID_TILE ||
                            fast.tmplCarriesCombat[static_cast<std::size_t>(liveTr.templateIndex)] == 0)
                        {
                            continue;
                        }
                        if (liveTr.loadedCount == 0)
                            ++fast.totalLiveIdleCombatTransportCount;
                        const std::int32_t freeSlots = std::max<std::int32_t>(0, liveTr.loadingPlace - liveTr.loadedCount);
                        if (freeSlots <= 0)
                            continue;
                        const std::size_t trTi = static_cast<std::size_t>(liveTr.templateIndex);
                        const auto & lTmpl = m_input.templates[trTi];
                        const auto * trFromLivePtr = getTileForward(lTmpl.gridId, liveTr.tile);
                        if (trFromLivePtr == nullptr || trFromLivePtr->size() < cells)
                            continue;
                        const auto & trFromLive = *trFromLivePtr;
                        const auto & trGrid = m_input.grids[static_cast<std::size_t>(lTmpl.gridId)];
                        const auto canLoadCell = [&](TilePoint t) -> bool {
                            if (!tileEnterable(trGrid, t))
                                return false;
                            const std::size_t idx = cellIdxOf(t);
                            return lTmpl.canLoadAtCell.empty() ||
                                   (idx < lTmpl.canLoadAtCell.size() && lTmpl.canLoadAtCell[idx] != 0);
                        };
                        const std::int32_t trMaxReachCost = std::max<std::int32_t>(1, lTmpl.movementPoints) * 2;
                        const auto passengerCanMeetTransport = [&](std::size_t li) -> bool {
                            const auto & lp = m_input.friendlyPassengers[li];
                            if (lp.gridId < 0 || lp.gridId >= static_cast<int>(gridCount) || lp.tile == INVALID_TILE ||
                                !canCarryTemplate(lTmpl, lp.templateIndex))
                            {
                                return false;
                            }
                            const auto * pFwd = getTileForward(lp.gridId, lp.tile);
                            if (pFwd == nullptr || pFwd->size() < cells)
                                return false;
                            const std::int32_t pMaxCost = std::max<std::int32_t>(1, lp.movementPoints) * 2;
                            for (int y = 0; y < m_input.height; ++y)
                            {
                                for (int x = 0; x < m_input.width; ++x)
                                {
                                    const TilePoint e{x, y};
                                    const std::size_t eIdx = cellIdxOf(e);
                                    if (trFromLive[eIdx] <= trMaxReachCost && (*pFwd)[eIdx] <= pMaxCost && canLoadCell(e))
                                        return true;
                                }
                            }
                            return false;
                        };
                        std::int32_t cFill = 0;
                        for (std::size_t li = 0; li < m_input.friendlyPassengers.size() && cFill < freeSlots; ++li)
                        {
                            if (passengerAssignedToLiveTr[li] == 0 && livePassengerHasFerry[li] != 0 &&
                                passengerCanMeetTransport(li))
                            {
                                passengerAssignedToLiveTr[li] = 1;
                                ++cFill;
                            }
                        }
                        std::int32_t capFill = 0;
                        if (anyUnguardedFerryProp && cFill < freeSlots)
                        {
                            for (std::size_t li = 0; li < m_input.friendlyPassengers.size() && cFill + capFill < freeSlots; ++li)
                            {
                                if (passengerAssignedToLiveTr[li] == 0 && m_input.friendlyPassengers[li].canCapture &&
                                    passengerCanMeetTransport(li))
                                {
                                    if (claimReachableCapperOnlyTransport(li))
                                    {
                                        passengerAssignedToLiveTr[li] = 1;
                                        continue;
                                    }
                                    passengerAssignedToLiveTr[li] = 1;
                                    ++capFill;
                                }
                            }
                        }
                        const std::int32_t openCombatSlots = std::max<std::int32_t>(0, freeSlots - cFill - capFill);
                        if (openCombatSlots <= 0)
                            continue;
                        // A transport already carrying cargo must discharge it before returning to embark a new factory build.
                        const std::int32_t loadedDischargeTurns =
                            liveTr.loadedCount > 0 ? LOADED_TRANSPORT_DISCHARGE_TURNS : 0;
                        fast.totalWaitingLiveCombatTransportSlots += openCombatSlots;
                        for (std::size_t fsi = 0; fsi < siteCount; ++fsi)
                        {
                            const auto & fSite = m_input.sites[fsi];
                            if (fSite.owner != OwnerSign::Ours)
                                continue;
                            for (const int cti : fSite.buildableTemplateIndices)
                            {
                                if (cti < 0 || cti >= static_cast<int>(tmplCount))
                                    continue;
                                const auto & cTmpl = m_input.templates[static_cast<std::size_t>(cti)];
                                if (!cTmpl.hasWeapons || cTmpl.canCapture || cTmpl.cost <= 0 ||
                                    cTmpl.gridId < 0 || cTmpl.gridId >= static_cast<int>(gridCount) ||
                                    cTmpl.movementPoints <= 0 || !canCarryTemplate(lTmpl, cti))
                                {
                                    continue;
                                }
                                const auto * fFwdPtr = getSiteForward(cTmpl.gridId, static_cast<int>(fsi));
                                if (fFwdPtr == nullptr || fFwdPtr->size() < cells)
                                    continue;
                                const auto & fFwd = *fFwdPtr;
                                const auto & cGrid = m_input.grids[static_cast<std::size_t>(cTmpl.gridId)];
                                struct LiveTrEmbark
                                {
                                    TilePoint tile{INVALID_TILE};
                                    std::int32_t meetT{UNIFIED_PROD_UNREACHABLE_TURNS};
                                };
                                std::vector<LiveTrEmbark> embarks;
                                for (int y = 0; y < m_input.height; ++y)
                                {
                                    for (int x = 0; x < m_input.width; ++x)
                                    {
                                        const TilePoint e{x, y};
                                        if (!canLoadCell(e) || !tileEnterable(cGrid, e))
                                            continue;
                                        const std::size_t eIdx = cellIdxOf(e);
                                        const std::int32_t rawTr = exactMoveTurns(
                                            lTmpl.gridId, liveTr.tile, eIdx, lTmpl.movementPoints, &trFromLive);
                                        const std::int32_t tF = exactMoveTurns(
                                            cTmpl.gridId, fSite.tile, eIdx, cTmpl.movementPoints, &fFwd);
                                        if (rawTr >= UNIFIED_PROD_UNREACHABLE_TURNS || tF >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                        {
                                            continue;
                                        }
                                        const std::int32_t tTr = loadedDischargeTurns + rawTr;
                                        embarks.push_back({e, std::max(tTr, tF)});
                                    }
                                }
                                if (embarks.empty())
                                    continue;
                                std::ranges::sort(embarks, [](const LiveTrEmbark & a, const LiveTrEmbark & b) {
                                    return std::tuple{a.meetT, a.tile.x, a.tile.y} <
                                           std::tuple{b.meetT, b.tile.x, b.tile.y};
                                });
                                const std::int32_t liveTrMove = std::max<std::int32_t>(1, lTmpl.movementPoints);
                                std::vector<LiveTrEmbark> keptEmbarks;
                                std::vector<const std::vector<std::int32_t> *> liveEmbarkFwds;
                                keptEmbarks.reserve(embarks.size());
                                liveEmbarkFwds.reserve(embarks.size());
                                std::vector<std::uint8_t> domEm(embarks.size(), 0);
                                for (std::size_t i = 0; i < embarks.size(); ++i)
                                {
                                    if (domEm[i] != 0)
                                        continue;
                                    const auto * ef = getTileForward(lTmpl.gridId, embarks[i].tile);
                                    keptEmbarks.push_back(embarks[i]);
                                    liveEmbarkFwds.push_back(ef);
                                    if (ef == nullptr || ef->size() < cells)
                                        continue;
                                    for (std::size_t j = i + 1; j < embarks.size(); ++j)
                                    {
                                        if (domEm[j] != 0 || embarks[j].meetT <= embarks[i].meetT)
                                            continue;
                                        const std::int32_t sailDelta = exactMoveTurns(
                                            lTmpl.gridId, embarks[i].tile, cellIdxOf(embarks[j].tile), liveTrMove, ef);
                                        if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                            continue;
                                        if (embarks[i].meetT + sailDelta <= embarks[j].meetT)
                                            domEm[j] = 1;
                                    }
                                }
                                embarks = std::move(keptEmbarks);
                                // Already-built stranded combat units on the same island queue ahead of a newly spawned build.
                                std::int32_t islandStrandedAhead = 0;
                                for (std::size_t li = 0; li < m_input.friendlyPassengers.size(); ++li)
                                {
                                    if (passengerAssignedToLiveTr[li] != 0 || livePassengerHasFerry[li] == 0)
                                        continue;
                                    const auto & lp = m_input.friendlyPassengers[li];
                                    if (lp.canCapture || !lp.hasWeapons || lp.gridId < 0 ||
                                        lp.gridId >= static_cast<int>(gridCount) || lp.tile == INVALID_TILE ||
                                        !canCarryTemplate(lTmpl, lp.templateIndex))
                                    {
                                        continue;
                                    }
                                    const auto * lpFwd = getTileForward(lp.gridId, lp.tile);
                                    if (lpFwd == nullptr || lpFwd->size() < cells)
                                        continue;
                                    for (const auto & em : embarks)
                                    {
                                        if ((*lpFwd)[cellIdxOf(em.tile)] < std::numeric_limits<std::int32_t>::max())
                                        {
                                            ++islandStrandedAhead;
                                            break;
                                        }
                                    }
                                }
                                const std::int32_t extraRoundTrips =
                                    openCombatSlots > 0 ? (islandStrandedAhead / openCombatSlots) : 0;
                                const std::int32_t minR = std::max<std::int32_t>(1, cTmpl.minRange);
                                const std::int32_t maxR = std::max<std::int32_t>(minR, cTmpl.maxRange);
                                const auto * dropsPtr = getCombatDrops(
                                    trTi, cTmpl.gridId, minR, maxR, cTmpl.movementPoints, cTmpl.canMoveAndFire);
                                if (dropsPtr == nullptr)
                                    continue;
                                const auto & drops = *dropsPtr;
                                const std::size_t fStKey = fsi * tmplCount + static_cast<std::size_t>(cti);
                                if (fStKey < fast.sc->siteTmplPrecomputed.size() && fast.sc->siteTmplPrecomputed[fStKey] == 0)
                                    ensureSiteTmplPrecomputed(static_cast<int>(fsi), cti);
                                const std::size_t fFlatBase = fStKey * enemyCount;
                                for (const std::size_t ei : liveCombatEnemies)
                                {
                                    if (ei >= cTmpl.baseDamageVsEnemy.size() || cTmpl.baseDamageVsEnemy[ei] <= 0.0 ||
                                        drops[ei].empty())
                                    {
                                        continue;
                                    }
                                    const std::int32_t landMoveT = (fFlatBase + ei < fast.sc->siteToEnemyMoveTurns.size())
                                        ? fast.sc->siteToEnemyMoveTurns[fFlatBase + ei]
                                        : UNIFIED_PROD_UNREACHABLE_TURNS;
                                    std::int32_t bestBoardMove = UNIFIED_PROD_UNREACHABLE_TURNS;
                                    TilePoint bestBoardUnload = INVALID_TILE;
                                    bool bestBoardNeedsSetup = false;
                                    for (std::size_t emi = 0; emi < embarks.size(); ++emi)
                                    {
                                        const auto & em = embarks[emi];
                                        const auto * ef = liveEmbarkFwds[emi];
                                        if (ef == nullptr)
                                            continue;
                                        for (const auto & dop : drops[ei])
                                        {
                                            const std::size_t dIdx = cellIdxOf(dop.dropTile);
                                            const std::int32_t rawSail = exactMoveTurns(
                                                lTmpl.gridId, em.tile, dIdx, lTmpl.movementPoints, ef);
                                            if (rawSail >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                                continue;
                                            const std::int32_t sailT = std::max<std::int32_t>(1, rawSail);
                                            const std::int32_t queueDelay = extraRoundTrips * (sailT * 2);
                                            const std::int32_t walkDirect =
                                                std::max<std::int32_t>(0, dop.walkTurns - 1);
                                            const std::int32_t walkIndMove = dop.walkTurns;
                                            const bool indSetup = !cTmpl.canMoveAndFire && dop.walkTurns > 0;
                                            const std::int32_t boardMove =
                                                em.meetT + queueDelay + sailT + 1 + (cTmpl.canMoveAndFire ? walkDirect : walkIndMove);
                                            if (boardMove < bestBoardMove)
                                            {
                                                bestBoardMove = boardMove;
                                                bestBoardUnload = dop.unloadTile;
                                                bestBoardNeedsSetup = indSetup;
                                            }
                                        }
                                    }
                                    if (bestBoardMove < landMoveT && 1 + bestBoardMove < m_input.horizonTurns)
                                    {
                                        const TilePoint bestSq = tileToEnemyMoveAndSquare(bestBoardUnload, cTmpl, ei).second;
                                        upsertWaitingCombatLeg(
                                            fast.waitingTransportCombatBySiteTmpl, fStKey, cti, ei, bestBoardMove,
                                            bestBoardUnload, bestSq, bestBoardNeedsSetup, -1);
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // 4c. Populate per-(site, transport) combat/guard coverage projection lists and fold into wave-relevant enemy sets.
            if (!fast.guardedFerryEnemyList.empty() || fast.anyCombatTransportTemplate)
            {
                std::vector<std::uint8_t> extraCovMark(enemyCount, 0);
                std::vector<std::uint8_t> extraStopMark(enemyCount, 0);
                for (const std::size_t ei : fast.guardedFerryEnemyList)
                    extraCovMark[ei] = 1;
                for (std::size_t si = 0; si < siteCount; ++si)
                {
                    if (m_input.sites[si].owner != OwnerSign::Ours)
                        continue;
                    for (const int tiInt : m_input.sites[si].buildableTemplateIndices)
                    {
                        if (tiInt < 0 || tiInt >= static_cast<int>(tmplCount))
                            continue;
                        const std::size_t stKey = si * tmplCount + static_cast<std::size_t>(tiInt);
                        auto & tsd = fast.transportBySiteTmpl[stKey];
                        const bool hasAnyTransportUse = !tsd.capperLegs.empty() || !tsd.liveCombatLegs.empty() ||
                            !tsd.factoryCombatLegs.empty();
                        if (hasAnyTransportUse && (!fast.guardedFerryEnemyList.empty() || !fast.hqGuardEnemyList.empty() ||
                                                   !tsd.liveCombatLegs.empty() || !tsd.factoryCombatLegs.empty()))
                        {
                            std::vector<std::uint8_t> trMark(enemyCount, 0);
                            if (!tsd.capperLegs.empty())
                            {
                                for (const std::size_t ei : fast.guardedFerryEnemyList)
                                    trMark[ei] = 1;
                                if (!fast.hqGuardEnemyList.empty())
                                {
                                    for (const auto & cLeg : tsd.capperLegs)
                                    {
                                        const std::size_t pi = static_cast<std::size_t>(cLeg.propIdx);
                                        if (pi < fast.propHqGuardEnemies.size())
                                        {
                                            for (const std::size_t ei : fast.propHqGuardEnemies[pi])
                                                trMark[ei] = 1;
                                        }
                                    }
                                }
                            }
                            for (const auto & cl : tsd.liveCombatLegs)
                                for (const auto & el : cl.reachableEnemies)
                                    trMark[el.enemyIdx] = 1;
                            for (const auto & fl : tsd.factoryCombatLegs)
                                for (const auto & el : fl.reachableEnemies)
                                    trMark[el.enemyIdx] = 1;
                            for (std::size_t ei = 0; ei < enemyCount; ++ei)
                            {
                                if (trMark[ei] == 0)
                                    continue;
                                tsd.combatCovEnemies.push_back(ei);
                                extraCovMark[ei] = 1;
                                tsd.combatCovMask.set(ei);
                            }
                        }
                        if (stKey < fast.waitingTransportCombatBySiteTmpl.size())
                        {
                            for (const auto & bl : fast.waitingTransportCombatBySiteTmpl[stKey])
                            {
                                extraCovMark[bl.enemyIdx] = 1;
                                extraStopMark[bl.enemyIdx] = 1;
                            }
                        }
                        if (stKey < fast.boughtTransportCombatBySiteTmpl.size())
                        {
                            for (const auto & bl : fast.boughtTransportCombatBySiteTmpl[stKey])
                            {
                                extraCovMark[bl.enemyIdx] = 1;
                                extraStopMark[bl.enemyIdx] = 1;
                            }
                        }
                    }
                }
                for (std::size_t wb = 0; wb < PROD_WAVE_BUCKETS; ++wb)
                {
                    bool addedCov = false;
                    bool addedStop = false;
                    for (std::size_t ei = 0; ei < enemyCount; ++ei)
                    {
                        if (extraCovMark[ei] != 0 &&
                            std::ranges::find(fast.ownCovRelevantEnemiesByWave[wb], ei) ==
                                fast.ownCovRelevantEnemiesByWave[wb].end())
                        {
                            fast.ownCovRelevantEnemiesByWave[wb].push_back(ei);
                            addedCov = true;
                        }
                        if (extraStopMark[ei] != 0 &&
                            std::ranges::find(fast.ownStopRelevantEnemiesByWave[wb], ei) ==
                                fast.ownStopRelevantEnemiesByWave[wb].end())
                        {
                            fast.ownStopRelevantEnemiesByWave[wb].push_back(ei);
                            addedStop = true;
                        }
                    }
                    if (addedCov)
                        std::ranges::sort(fast.ownCovRelevantEnemiesByWave[wb]);
                    if (addedStop)
                        std::ranges::sort(fast.ownStopRelevantEnemiesByWave[wb]);
                }
            }

            // Pre-tabulate ferry property streams before simulating live transport claims so existing transports conserve the highest-gain targets first.
            const std::int32_t ferryH = std::max(H, m_ferryHorizon);
            fast.propFerryStreamHorizon = ferryH;
            fast.propFerryStreamByTurn.assign(propCount * static_cast<std::size_t>(ferryH), 0);
            for (std::size_t pi = 0; pi < propCount; ++pi)
            {
                const auto & prop = m_input.properties[pi];
                if (prop.blocked) continue;
                const MilliFunds swingPerTurn = propertyIncomeSwingPerTurn(prop);
                for (std::int32_t t = 0; t < ferryH; ++t)
                {
                    MilliFunds total = scalePaybackToRelevanceHorizon(
                        swingPerTurn * static_cast<MilliFunds>(ferryH - t), ferryH);
                    if (prop.hqEliminationValue > 0 || prop.offensiveBonus > 0 || prop.defensiveBonus > 0 ||
                        prop.powerChargeBonus > 0)
                    {
                        total += combatBonusCaptureValue(prop.tile, t, ferryH);
                    }
                    total += siteCaptureProductionSurplus(prop.tile, t, ferryH);
                    fast.propFerryStreamByTurn[pi * static_cast<std::size_t>(ferryH) + static_cast<std::size_t>(t)] = total;
                }
            }
            bool hasPrecomputedLiveClaims = false;
            for (const auto & prop : m_input.properties)
            {
                if (!prop.blocked && prop.claimedTurn < m_input.horizonTurns)
                {
                    hasPrecomputedLiveClaims = true;
                    break;
                }
            }
            std::vector<std::int32_t> liveWalkFloor(propCount, ferryH);
            for (std::size_t pi = 0; pi < propCount; ++pi)
            {
                std::int32_t wf = m_input.properties[pi].claimedTurn;
                if (wf >= m_input.horizonTurns)
                    wf = ferryH;
                if (!hasPrecomputedLiveClaims && pi < fast.liveCapperWalkFloor.size())
                    wf = std::min(wf, fast.liveCapperWalkFloor[pi]);
                else if (wf >= m_input.horizonTurns && pi < fast.liveCapperWalkFloor.size() &&
                         fast.liveCapperWalkFloor[pi] < ferryH)
                {
                    wf = std::min(wf, std::max(m_input.horizonTurns, fast.liveCapperWalkFloor[pi]));
                }
                if (pi < fast.ownSiteCapperWalkFloorBase.size() &&
                    fast.ownSiteCapperWalkFloorBase[pi] < UNIFIED_PROD_UNREACHABLE_TURNS)
                {
                    wf = std::min(wf, fast.ownSiteCapperWalkFloorBase[pi]);
                }
                liveWalkFloor[pi] = wf;
            }
            const auto liveFerryPropVal = [&](std::size_t pi, std::int32_t ownTurn) -> MilliFunds {
                if (pi >= propCount || ownTurn >= ferryH || m_input.properties[pi].blocked)
                    return 0;
                const std::size_t idx = pi * static_cast<std::size_t>(ferryH) + static_cast<std::size_t>(std::max<std::int32_t>(0, ownTurn));
                MilliFunds val = idx < fast.propFerryStreamByTurn.size() ? fast.propFerryStreamByTurn[idx] : 0;
                const auto & prop = m_input.properties[pi];
                if (prop.hqEliminationValue > 0 && isPropHqBlocked(pi, fast.baseEnemyCoverage))
                    val -= (prop.hqEliminationValue * static_cast<MilliFunds>(ferryH - ownTurn)) / ferryH;
                return std::max<MilliFunds>(0, val);
            };

            // Exact multi-domain live transport delivery + conserved waiting/relay boarding slots for newly built cappers.
            std::vector<std::uint8_t> liveCapperAssigned(m_input.friendlyPassengers.size(), 0);
            for (std::size_t li = 0; li < m_input.friendlyPassengers.size(); ++li)
            {
                if (!m_input.friendlyPassengers[li].canCapture || m_input.friendlyPassengers[li].claimedOnFoot)
                    liveCapperAssigned[li] = 1;
            }
            std::int32_t remainingLegacyCappers =
                m_input.friendlyPassengers.empty() ? std::max<std::int32_t>(0, m_input.friendlyCapperCount) : 0;

            using CapDropKey = std::tuple<std::size_t, int, std::int32_t>;
            std::map<CapDropKey, std::vector<std::vector<std::pair<TilePoint, std::int32_t>>>> dynCapDrops;
            std::map<std::pair<int, std::int32_t>, std::vector<std::vector<std::int32_t>>> dynPropRevTurnsByGridMp;
            const auto getCapperDropsFor = [&](std::size_t trTi, int capGridId, std::int32_t capMove)
                -> const std::vector<std::vector<std::pair<TilePoint, std::int32_t>>> * {
                if (trTi >= tmplCount || capGridId < 0 || capGridId >= static_cast<int>(gridCount) || capMove <= 0)
                    return nullptr;
                if (trTi < fast.sc->bestCapTiByTrTmpl.size() && fast.sc->bestCapTiByTrTmpl[trTi] >= 0 &&
                    trTi < fast.sc->propDropsByTrTmpl.size() && !fast.sc->propDropsByTrTmpl[trTi].empty())
                {
                    const auto & repCap = m_input.templates[static_cast<std::size_t>(fast.sc->bestCapTiByTrTmpl[trTi])];
                    if (repCap.gridId == capGridId && repCap.movementPoints == capMove)
                        return &fast.sc->propDropsByTrTmpl[trTi];
                }
                const CapDropKey key{trTi, capGridId, capMove};
                if (const auto it = dynCapDrops.find(key); it != dynCapDrops.end())
                    return &it->second;
                const std::pair<int, std::int32_t> revKey{capGridId, capMove};
                auto revIt = dynPropRevTurnsByGridMp.find(revKey);
                if (revIt == dynPropRevTurnsByGridMp.end())
                {
                    std::vector<std::vector<std::int32_t>> table(propCount);
                    for (std::size_t pi = 0; pi < propCount; ++pi)
                    {
                        const std::array<TilePoint, 1> pt{m_input.properties[pi].tile};
                        table[pi] = buildReverseTurnSteppedTurns(capGridId, pt, 0, 0, capMove);
                    }
                    revIt = dynPropRevTurnsByGridMp.emplace(revKey, std::move(table)).first;
                }
                const auto & revTable = revIt->second;
                const auto & lTmpl = m_input.templates[trTi];
                const auto & trGrid = m_input.grids[static_cast<std::size_t>(lTmpl.gridId)];
                const auto & cGrid = m_input.grids[static_cast<std::size_t>(capGridId)];
                const std::int32_t trMove = std::max<std::int32_t>(1, lTmpl.movementPoints);
                std::vector<std::vector<std::pair<TilePoint, std::int32_t>>> drops(propCount);
                for (int y = 0; y < m_input.height; ++y)
                {
                    for (int x = 0; x < m_input.width; ++x)
                    {
                        const TilePoint d{x, y};
                        if (!tileEnterable(trGrid, d) || !tileEnterable(cGrid, d))
                            continue;
                        const std::size_t dIdx = cellIdxOf(d);
                        if (!lTmpl.canUnloadAtCell.empty() &&
                            (dIdx >= lTmpl.canUnloadAtCell.size() || lTmpl.canUnloadAtCell[dIdx] == 0))
                        {
                            continue;
                        }
                        std::array<std::size_t, ENTRY_DIRECTION_COUNT> validU{};
                        int validCount = 0;
                        for (const EntryDirection dir : ENTRY_DIRECTIONS)
                        {
                            const StepVector sv = entryStep(dir);
                            const TilePoint u{x + sv.dx, y + sv.dy};
                            if (u.x >= 0 && u.x < m_input.width && u.y >= 0 && u.y < m_input.height &&
                                tileEnterable(cGrid, u))
                            {
                                validU[static_cast<std::size_t>(validCount++)] = cellIdxOf(u);
                            }
                        }
                        if (validCount == 0)
                            continue;
                        for (std::size_t pi = 0; pi < propCount; ++pi)
                        {
                            const auto & rev = revTable[pi];
                            std::int32_t minWalkTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                            for (int k = 0; k < validCount; ++k)
                            {
                                const std::size_t uIdx = validU[static_cast<std::size_t>(k)];
                                if (uIdx < rev.size() && rev[uIdx] < minWalkTurns)
                                    minWalkTurns = rev[uIdx];
                            }
                            if (minWalkTurns < UNIFIED_PROD_UNREACHABLE_TURNS)
                            {
                                const std::int32_t wt = std::max<std::int32_t>(0, minWalkTurns - 1);
                                drops[pi].emplace_back(d, wt);
                            }
                        }
                    }
                }
                std::map<std::size_t, std::vector<std::int32_t>> trRevByDrop;
                for (auto & list : drops)
                {
                    if (list.size() <= 1)
                        continue;
                    std::ranges::sort(list, [](const auto & a, const auto & b) {
                        return std::tuple{a.second, a.first.x, a.first.y} <
                               std::tuple{b.second, b.first.x, b.first.y};
                    });
                    std::vector<std::uint8_t> dom(list.size(), 0);
                    std::vector<std::pair<TilePoint, std::int32_t>> kept;
                    kept.reserve(list.size());
                    for (std::size_t i = 0; i < list.size(); ++i)
                    {
                        if (dom[i] != 0)
                            continue;
                        kept.push_back(list[i]);
                        bool anyHigher = false;
                        for (std::size_t j = i + 1; j < list.size(); ++j)
                        {
                            if (dom[j] == 0 && list[j].second > list[i].second)
                            {
                                anyHigher = true;
                                break;
                            }
                        }
                        if (!anyHigher)
                            continue;
                        const std::size_t iCell = cellIdxOf(list[i].first);
                        auto rIt = trRevByDrop.find(iCell);
                        if (rIt == trRevByDrop.end())
                        {
                            const std::array<TilePoint, 1> pt{list[i].first};
                            rIt = trRevByDrop.emplace(
                                iCell, buildReverseTurnSteppedTurns(lTmpl.gridId, pt, 0, 0, trMove)).first;
                        }
                        const auto & d1Rev = rIt->second;
                        if (d1Rev.size() < cells)
                            continue;
                        for (std::size_t j = i + 1; j < list.size(); ++j)
                        {
                            if (dom[j] != 0 || list[j].second <= list[i].second)
                                continue;
                            const std::int32_t sailDelta = d1Rev[cellIdxOf(list[j].first)];
                            if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                continue;
                            if (list[i].second + sailDelta <= list[j].second)
                                dom[j] = 1;
                        }
                    }
                    list = std::move(kept);
                }
                return &dynCapDrops.emplace(key, std::move(drops)).first->second;
            };

            const auto chainLiveFerryCapper = [&](int startProp, std::int32_t startOwn, int capGrid,
                                                  std::int32_t capMove, std::int32_t capRate) {
                if (startProp < 0 || capGrid < 0 ||
                    static_cast<std::size_t>(capGrid) >= fast.sc->propToPropByGrid.size() ||
                    fast.sc->propToPropByGrid[static_cast<std::size_t>(capGrid)].empty())
                {
                    return;
                }
                const auto & p2p = fast.sc->propToPropByGrid[static_cast<std::size_t>(capGrid)];
                const std::int32_t capTurns = std::max<std::int32_t>(
                    1, (m_input.capturePointsToCapture + capRate - 1) / std::max<std::int32_t>(1, capRate));
                std::int32_t curT = startOwn;
                int curP = startProp;
                while (curT < ferryH)
                {
                    int nextP = -1;
                    MilliFunds nextMarginal = 0;
                    std::int32_t nextOwn = UNIFIED_PROD_UNREACHABLE_TURNS;
                    for (std::size_t pi = 0; pi < propCount; ++pi)
                    {
                        const auto & pr = m_input.properties[pi];
                        if (pr.blocked || isPropGuardedUncovered(pi, fast.baseEnemyCoverage))
                            continue;
                        const std::int32_t c = p2p[static_cast<std::size_t>(curP)][pi];
                        if (c >= std::numeric_limits<std::int32_t>::max())
                            continue;
                        const std::int32_t mt = exactMoveTurns(
                            capGrid, m_input.properties[static_cast<std::size_t>(curP)].tile,
                            cellIdxOf(pr.tile), std::max<std::int32_t>(1, capMove));
                        if (mt >= UNIFIED_PROD_UNREACHABLE_TURNS)
                            continue;
                        const std::int32_t wt = std::max<std::int32_t>(0, mt - 1);
                        const std::int32_t arrT = curT + wt;
                        if (pr.owner == OwnerSign::Neutral && pr.enemyCapperTurn < UNIFIED_PROD_UNREACHABLE_TURNS &&
                            pr.enemyCapperTurn + 1 < arrT)
                        {
                            continue;
                        }
                        const std::int32_t ownT = arrT + capTurns;
                        const std::int32_t baseClaim = std::min(fast.liveTransportClaimTurns[pi], liveWalkFloor[pi]);
                        if (ownT >= ferryH || ownT >= baseClaim)
                            continue;
                        const MilliFunds m = std::max<MilliFunds>(
                            0, liveFerryPropVal(pi, ownT) - liveFerryPropVal(pi, baseClaim));
                        if (m > nextMarginal || (m == nextMarginal && m > 0 && ownT < nextOwn))
                        {
                            nextMarginal = m;
                            nextOwn = ownT;
                            nextP = static_cast<int>(pi);
                        }
                    }
                    if (nextP < 0 || nextMarginal <= 0)
                        break;
                    fast.liveTransportClaimTurns[static_cast<std::size_t>(nextP)] = nextOwn;
                    curT = nextOwn;
                    curP = nextP;
                }
            };

            struct WaitingLiveTransportSlotSource
            {
                std::size_t trTmplIdx{0};
                TilePoint startTile{INVALID_TILE};
                std::int32_t startDelay{0};
                std::uint16_t slotStart{0};
                std::uint16_t slotCount{0};
            };
            std::vector<WaitingLiveTransportSlotSource> waitingLiveSources;

            // Process loaded transports first so their immediate cargo claims precede empty/relay allocation.
            std::vector<std::size_t> trOrder(m_input.friendlyTransports.size());
            for (std::size_t idx = 0; idx < trOrder.size(); ++idx)
                trOrder[idx] = idx;
            std::ranges::stable_sort(trOrder, [&](std::size_t a, std::size_t b) {
                const bool aLoaded = m_input.friendlyTransports[a].loadedCount > 0;
                const bool bLoaded = m_input.friendlyTransports[b].loadedCount > 0;
                return aLoaded > bLoaded;
            });

            for (const std::size_t trIdx : trOrder)
            {
                const auto & liveTr = m_input.friendlyTransports[trIdx];
                if (liveTr.templateIndex < 0 || liveTr.templateIndex >= static_cast<int>(tmplCount) ||
                    liveTr.loadingPlace <= 0)
                {
                    continue;
                }
                const std::size_t trTi = static_cast<std::size_t>(liveTr.templateIndex);
                const auto & lTmpl = m_input.templates[trTi];
                if (!lTmpl.isTransporter || lTmpl.movementPoints <= 0 ||
                    lTmpl.gridId < 0 || lTmpl.gridId >= static_cast<int>(gridCount))
                {
                    continue;
                }
                const auto & trGrid = m_input.grids[static_cast<std::size_t>(lTmpl.gridId)];
                const std::int32_t trMove = std::max<std::int32_t>(1, lTmpl.movementPoints);
                const auto canLoadCellLive = [&](TilePoint t) -> bool {
                    if (!tileEnterable(trGrid, t))
                        return false;
                    const std::size_t idx = cellIdxOf(t);
                    return lTmpl.canLoadAtCell.empty() ||
                           (idx < lTmpl.canLoadAtCell.size() && lTmpl.canLoadAtCell[idx] != 0);
                };
                const std::vector<std::int32_t> * trFromLivePtr = nullptr;
                TilePoint effTrTile = liveTr.tile;
                if (effTrTile != INVALID_TILE && effTrTile.x >= 0 && effTrTile.x < m_input.width &&
                    effTrTile.y >= 0 && effTrTile.y < m_input.height)
                {
                    trFromLivePtr = getTileForward(lTmpl.gridId, effTrTile);
                }
                if (trFromLivePtr == nullptr || trFromLivePtr->size() < cells)
                {
                    for (std::size_t si = 0; si < siteCount; ++si)
                    {
                        if (m_input.sites[si].owner != OwnerSign::Ours)
                            continue;
                        if (const auto * sf = getSiteForward(lTmpl.gridId, static_cast<int>(si));
                            sf != nullptr && sf->size() >= cells)
                        {
                            trFromLivePtr = sf;
                            effTrTile = m_input.sites[si].tile;
                            break;
                        }
                    }
                }
                if (trFromLivePtr == nullptr || trFromLivePtr->size() < cells)
                    continue;
                const auto & trFromLive = *trFromLivePtr;

                const std::int32_t repCapTi =
                    trTi < fast.sc->bestCapTiByTrTmpl.size() ? fast.sc->bestCapTiByTrTmpl[trTi] : -1;
                const std::int32_t loadedCappers = (liveTr.loadedCapperCount >= 0)
                    ? std::min<std::int32_t>(std::max<std::int32_t>(0, liveTr.loadedCount), liveTr.loadedCapperCount)
                    : std::max<std::int32_t>(0, liveTr.loadedCount);
                const std::int32_t freeSlots = std::max<std::int32_t>(0, liveTr.loadingPlace - liveTr.loadedCount);

                struct MatchedPassenger
                {
                    int capGridId{-1};
                    std::int32_t capMove{1};
                    std::int32_t capRate{static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP)};
                    std::vector<std::tuple<TilePoint, const std::vector<std::int32_t> *, std::int32_t>> departFwds;
                };
                std::vector<MatchedPassenger> matchedOnMap;
                if (freeSlots > 0 && !m_input.friendlyPassengers.empty())
                {
                    struct PassCand
                    {
                        std::size_t li{0};
                        std::int32_t bestSailBase{UNIFIED_PROD_UNREACHABLE_TURNS};
                        std::vector<std::pair<TilePoint, std::int32_t>> embarks;
                    };
                    std::vector<PassCand> cands;
                    for (std::size_t li = 0; li < m_input.friendlyPassengers.size(); ++li)
                    {
                        if (liveCapperAssigned[li] != 0)
                            continue;
                        const auto & lp = m_input.friendlyPassengers[li];
                        if (!lp.canCapture || lp.gridId < 0 || lp.gridId >= static_cast<int>(gridCount) ||
                            lp.movementPoints <= 0 || lp.tile == INVALID_TILE)
                        {
                            continue;
                        }
                        if (lp.templateIndex >= 0 && !canCarryTemplate(lTmpl, lp.templateIndex))
                            continue;
                        const auto * pFwdPtr = getTileForward(lp.gridId, lp.tile);
                        if (pFwdPtr == nullptr || pFwdPtr->size() < cells)
                            continue;
                        const auto & pFwd = *pFwdPtr;
                        const auto & pGrid = m_input.grids[static_cast<std::size_t>(lp.gridId)];
                        const std::int32_t pMove = std::max<std::int32_t>(1, lp.movementPoints);
                        PassCand pc;
                        pc.li = li;
                        for (int y = 0; y < m_input.height; ++y)
                        {
                            for (int x = 0; x < m_input.width; ++x)
                            {
                                const TilePoint e{x, y};
                                if (!canLoadCellLive(e) || !tileEnterable(pGrid, e))
                                    continue;
                                const std::size_t eIdx = cellIdxOf(e);
                                const std::int32_t trMoveToE = exactMoveTurns(
                                    lTmpl.gridId, liveTr.tile, eIdx, trMove, &trFromLive);
                                const std::int32_t rawCapToE = exactMoveTurns(
                                    lp.gridId, lp.tile, eIdx, pMove, &pFwd);
                                if (trMoveToE >= UNIFIED_PROD_UNREACHABLE_TURNS ||
                                    rawCapToE >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                {
                                    continue;
                                }
                                const std::int32_t capMoveToE = std::max<std::int32_t>(1, rawCapToE);
                                const std::int32_t boardDay = std::max(trMoveToE, capMoveToE);
                                const bool trMovedOnBoard = (trMoveToE > 0 && trMoveToE == boardDay);
                                const std::int32_t sailBase = boardDay + (trMovedOnBoard ? 1 : 0);
                                if (sailBase < ferryH)
                                {
                                    pc.embarks.emplace_back(e, sailBase);
                                    pc.bestSailBase = std::min(pc.bestSailBase, sailBase);
                                }
                            }
                        }
                        if (!pc.embarks.empty())
                            cands.push_back(std::move(pc));
                    }
                    std::ranges::sort(cands, [](const PassCand & a, const PassCand & b) {
                        return std::tuple{a.bestSailBase, a.li} < std::tuple{b.bestSailBase, b.li};
                    });
                    for (auto & pc : cands)
                    {
                        if (static_cast<std::int32_t>(matchedOnMap.size()) >= freeSlots)
                            break;
                        liveCapperAssigned[pc.li] = 1;
                        std::ranges::sort(pc.embarks, [](const auto & a, const auto & b) {
                            return std::tuple{a.second, a.first.x, a.first.y} <
                                   std::tuple{b.second, b.first.x, b.first.y};
                        });
                        MatchedPassenger mp;
                        const auto & lp = m_input.friendlyPassengers[pc.li];
                        mp.capGridId = lp.gridId;
                        mp.capMove = std::max<std::int32_t>(1, lp.movementPoints);
                        mp.capRate = std::max<std::int32_t>(
                            1, lp.captureRate > 0 ? lp.captureRate : static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP));
                        std::vector<std::uint8_t> dom(pc.embarks.size(), 0);
                        for (std::size_t i = 0; i < pc.embarks.size(); ++i)
                        {
                            if (dom[i] != 0)
                                continue;
                            const auto * ef = getTileForward(lTmpl.gridId, pc.embarks[i].first);
                            if (ef == nullptr || ef->size() < cells)
                                continue;
                            mp.departFwds.emplace_back(pc.embarks[i].first, ef, pc.embarks[i].second);
                            for (std::size_t j = i + 1; j < pc.embarks.size(); ++j)
                            {
                                if (dom[j] != 0 || pc.embarks[j].second <= pc.embarks[i].second)
                                    continue;
                                const std::int32_t sailDelta = exactMoveTurns(
                                    lTmpl.gridId, pc.embarks[i].first, cellIdxOf(pc.embarks[j].first), trMove, ef);
                                if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                if (pc.embarks[i].second + sailDelta <= pc.embarks[j].second)
                                    dom[j] = 1;
                            }
                        }
                        if (!mp.departFwds.empty())
                            matchedOnMap.push_back(std::move(mp));
                    }
                }
                const std::int32_t legacyFill =
                    (m_input.friendlyPassengers.empty() && freeSlots > 0)
                        ? std::min<std::int32_t>(freeSlots, remainingLegacyCappers)
                        : 0;
                remainingLegacyCappers = std::max<std::int32_t>(0, remainingLegacyCappers - legacyFill);
                const std::int32_t onMapFill = static_cast<std::int32_t>(matchedOnMap.size()) + legacyFill;
                const std::int32_t unfilledSlots = std::max<std::int32_t>(0, freeSlots - onMapFill);

                std::int32_t maxDischargeUnloadDay = 0;
                TilePoint lastDropTile = INVALID_TILE;

                // 1) Deliver already-loaded cappers directly from liveTr.tile (fresh on Day 1).
                if (loadedCappers > 0)
                {
                    int capGrid = liveTr.loadedCapperGridId;
                    std::int32_t capMove = liveTr.loadedCapperMove;
                    std::int32_t capRate = liveTr.loadedCapperRate;
                    if ((capGrid < 0 || capMove <= 0) && repCapTi >= 0)
                    {
                        const auto & rep = m_input.templates[static_cast<std::size_t>(repCapTi)];
                        capGrid = rep.gridId;
                        capMove = std::max<std::int32_t>(1, rep.movementPoints);
                        capRate = std::max<std::int32_t>(
                            1, rep.captureRate > 0 ? rep.captureRate : static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP));
                    }
                    const auto * dropsPtr = getCapperDropsFor(trTi, capGrid, capMove);
                    if (dropsPtr != nullptr)
                    {
                        const auto & drops = *dropsPtr;
                        const std::int32_t capTurns = std::max<std::int32_t>(
                            1, (m_input.capturePointsToCapture + capRate - 1) / std::max<std::int32_t>(1, capRate));
                        for (std::int32_t ci = 0; ci < loadedCappers; ++ci)
                        {
                            int bestPi = -1;
                            MilliFunds bestMarginal = 0;
                            std::int32_t bestOwn = UNIFIED_PROD_UNREACHABLE_TURNS;
                            std::int32_t bestUnloadDay = 0;
                            TilePoint bestDrop = INVALID_TILE;
                            for (std::size_t pi = 0; pi < propCount; ++pi)
                            {
                                const auto & pr = m_input.properties[pi];
                                if (pr.blocked || drops[pi].empty() ||
                                    isPropGuardedUncovered(pi, fast.baseEnemyCoverage))
                                {
                                    continue;
                                }
                                std::int32_t bestPropArr = UNIFIED_PROD_UNREACHABLE_TURNS;
                                std::int32_t propUnloadDay = 0;
                                TilePoint propDrop = INVALID_TILE;
                                for (const auto & [dTile, walkTurns] : drops[pi])
                                {
                                    const std::size_t dIdx = cellIdxOf(dTile);
                                    const std::int32_t rawSail = exactMoveTurns(
                                        lTmpl.gridId, liveTr.tile, dIdx, trMove, &trFromLive);
                                    if (rawSail >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    {
                                        continue;
                                    }
                                    const std::int32_t sailT = std::max<std::int32_t>(1, rawSail);
                                    const std::int32_t arrT = sailT + 1 + walkTurns;
                                    if (arrT < bestPropArr)
                                    {
                                        bestPropArr = arrT;
                                        propUnloadDay = sailT;
                                        propDrop = dTile;
                                    }
                                }
                                if (bestPropArr >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                if (pr.owner == OwnerSign::Neutral &&
                                    pr.enemyCapperTurn < UNIFIED_PROD_UNREACHABLE_TURNS &&
                                    pr.enemyCapperTurn + 1 < bestPropArr)
                                {
                                    continue;
                                }
                                const std::int32_t ownT = bestPropArr + capTurns;
                                const std::int32_t baseClaim =
                                    std::min(fast.liveTransportClaimTurns[pi], liveWalkFloor[pi]);
                                if (ownT >= ferryH || ownT >= baseClaim)
                                    continue;
                                const MilliFunds marginal = std::max<MilliFunds>(
                                    0, liveFerryPropVal(pi, ownT) - liveFerryPropVal(pi, baseClaim));
                                if (marginal > bestMarginal || (marginal == bestMarginal && marginal > 0 && ownT < bestOwn))
                                {
                                    bestMarginal = marginal;
                                    bestOwn = ownT;
                                    bestPi = static_cast<int>(pi);
                                    bestUnloadDay = propUnloadDay;
                                    bestDrop = propDrop;
                                }
                            }
                            if (bestPi < 0 || bestMarginal <= 0)
                                break;
                            fast.liveTransportClaimTurns[static_cast<std::size_t>(bestPi)] = bestOwn;
                            if (bestUnloadDay >= maxDischargeUnloadDay)
                            {
                                maxDischargeUnloadDay = bestUnloadDay;
                                lastDropTile = bestDrop;
                            }
                            chainLiveFerryCapper(bestPi, bestOwn, capGrid, capMove, capRate);
                        }
                    }
                }

                // 2) Deliver unassigned on-map live cappers matched to liveTr.
                for (const auto & mp : matchedOnMap)
                {
                    const auto * dropsPtr = getCapperDropsFor(trTi, mp.capGridId, mp.capMove);
                    if (dropsPtr == nullptr)
                        continue;
                    const auto & drops = *dropsPtr;
                    const std::int32_t capTurns = std::max<std::int32_t>(
                        1, (m_input.capturePointsToCapture + mp.capRate - 1) / std::max<std::int32_t>(1, mp.capRate));
                    int bestPi = -1;
                    MilliFunds bestMarginal = 0;
                    std::int32_t bestOwn = UNIFIED_PROD_UNREACHABLE_TURNS;
                    std::int32_t bestUnloadDay = 0;
                    TilePoint bestDrop = INVALID_TILE;
                    for (std::size_t pi = 0; pi < propCount; ++pi)
                    {
                        const auto & pr = m_input.properties[pi];
                        if (pr.blocked || drops[pi].empty() ||
                            isPropGuardedUncovered(pi, fast.baseEnemyCoverage))
                        {
                            continue;
                        }
                        std::int32_t bestPropArr = UNIFIED_PROD_UNREACHABLE_TURNS;
                        std::int32_t propUnloadDay = 0;
                        TilePoint propDrop = INVALID_TILE;
                        for (const auto & [emTile, ef, sailBase] : mp.departFwds)
                        {
                            for (const auto & [dTile, walkTurns] : drops[pi])
                            {
                                const std::size_t dIdx = cellIdxOf(dTile);
                                const std::int32_t rawSail = exactMoveTurns(
                                    lTmpl.gridId, emTile, dIdx, trMove, ef);
                                if (rawSail >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                const std::int32_t sailT = std::max<std::int32_t>(1, rawSail);
                                const std::int32_t arrT = sailBase + sailT + walkTurns;
                                if (arrT < bestPropArr)
                                {
                                    bestPropArr = arrT;
                                    propUnloadDay = sailBase + sailT - 1;
                                    propDrop = dTile;
                                }
                            }
                        }
                        if (bestPropArr >= UNIFIED_PROD_UNREACHABLE_TURNS)
                            continue;
                        if (pr.owner == OwnerSign::Neutral &&
                            pr.enemyCapperTurn < UNIFIED_PROD_UNREACHABLE_TURNS &&
                            pr.enemyCapperTurn + 1 < bestPropArr)
                        {
                            continue;
                        }
                        const std::int32_t ownT = bestPropArr + capTurns;
                        const std::int32_t baseClaim =
                            std::min(fast.liveTransportClaimTurns[pi], liveWalkFloor[pi]);
                        if (ownT >= ferryH || ownT >= baseClaim)
                            continue;
                        const MilliFunds marginal = std::max<MilliFunds>(
                            0, liveFerryPropVal(pi, ownT) - liveFerryPropVal(pi, baseClaim));
                        if (marginal > bestMarginal || (marginal == bestMarginal && marginal > 0 && ownT < bestOwn))
                        {
                            bestMarginal = marginal;
                            bestOwn = ownT;
                            bestPi = static_cast<int>(pi);
                            bestUnloadDay = propUnloadDay;
                            bestDrop = propDrop;
                        }
                    }
                    if (bestPi < 0 || bestMarginal <= 0)
                        continue;
                    fast.liveTransportClaimTurns[static_cast<std::size_t>(bestPi)] = bestOwn;
                    if (bestUnloadDay >= maxDischargeUnloadDay)
                    {
                        maxDischargeUnloadDay = bestUnloadDay;
                        lastDropTile = bestDrop;
                    }
                    chainLiveFerryCapper(bestPi, bestOwn, mp.capGridId, mp.capMove, mp.capRate);
                }

                // 3) Legacy synthetic fallback when friendlyPassengers is empty (only friendlyCapperCount set).
                if (legacyFill > 0 && repCapTi >= 0)
                {
                    int bestSite = -1;
                    std::int32_t bestLegs = 0;
                    for (std::size_t si = 0; si < siteCount; ++si)
                    {
                        if (m_input.sites[si].owner != OwnerSign::Ours)
                            continue;
                        const auto & tsd = fast.transportBySiteTmpl[si * tmplCount + trTi];
                        if (static_cast<std::int32_t>(tsd.capperLegs.size()) > bestLegs)
                        {
                            bestLegs = static_cast<std::int32_t>(tsd.capperLegs.size());
                            bestSite = static_cast<int>(si);
                        }
                    }
                    if (bestSite >= 0)
                    {
                        const auto & tsd = fast.transportBySiteTmpl[static_cast<std::size_t>(bestSite) * tmplCount + trTi];
                        for (std::int32_t trip = 0; trip < legacyFill; ++trip)
                        {
                            int bestPi = -1;
                            MilliFunds bestMarginal = 0;
                            std::int32_t bestOwn = UNIFIED_PROD_UNREACHABLE_TURNS;
                            int bestCapGrid = -1;
                            std::int32_t bestCapMove = 1;
                            std::int32_t bestCapRate = static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP);
                            for (const auto & leg : tsd.capperLegs)
                            {
                                const std::size_t pi = static_cast<std::size_t>(leg.propIdx);
                                if (pi >= propCount || m_input.properties[pi].blocked ||
                                    isPropGuardedUncovered(pi, fast.baseEnemyCoverage))
                                {
                                    continue;
                                }
                                const std::int32_t capTurns = std::max<std::int32_t>(
                                    1, (m_input.capturePointsToCapture + leg.capperRate - 1) / leg.capperRate);
                                const std::int32_t ownT = std::max<std::int32_t>(1, leg.arriveTurns - 1) + capTurns;
                                const std::int32_t baseClaim =
                                    std::min(fast.liveTransportClaimTurns[pi], liveWalkFloor[pi]);
                                if (ownT >= ferryH || ownT >= baseClaim)
                                    continue;
                                const MilliFunds marginal = std::max<MilliFunds>(
                                    0, liveFerryPropVal(pi, ownT) - liveFerryPropVal(pi, baseClaim));
                                if (marginal > bestMarginal || (marginal == bestMarginal && marginal > 0 && ownT < bestOwn))
                                {
                                    bestMarginal = marginal;
                                    bestOwn = ownT;
                                    bestPi = leg.propIdx;
                                    bestCapGrid = leg.capperGridId;
                                    bestCapMove = leg.capperMove;
                                    bestCapRate = leg.capperRate;
                                }
                            }
                            if (bestPi < 0 || bestMarginal <= 0)
                                break;
                            fast.liveTransportClaimTurns[static_cast<std::size_t>(bestPi)] = bestOwn;
                            chainLiveFerryCapper(bestPi, bestOwn, bestCapGrid, bestCapMove, bestCapRate);
                        }
                    }
                }

                // 4) Register conserved waiting or post-discharge relay slots for newly built cappers across all domains.
                TilePoint boardStartTile = INVALID_TILE;
                std::int32_t boardStartDelay = 0;
                std::int32_t boardSlots = 0;
                if (unfilledSlots > 0 && liveTr.loadedCount == 0 && onMapFill == 0)
                {
                    boardStartTile = effTrTile;
                    boardStartDelay = 0;
                    boardSlots = unfilledSlots;
                }
                else if (maxDischargeUnloadDay > 0 && maxDischargeUnloadDay < ferryH - 2 &&
                         lastDropTile != INVALID_TILE)
                {
                    boardStartTile = lastDropTile;
                    boardStartDelay = maxDischargeUnloadDay;
                    boardSlots = liveTr.loadingPlace;
                }
                else if (unfilledSlots > 0)
                {
                    boardStartTile = effTrTile;
                    boardStartDelay = liveTr.loadedCount > 0 ? LOADED_TRANSPORT_DISCHARGE_TURNS : 0;
                    boardSlots = unfilledSlots;
                }
                if (boardSlots > 0 && boardStartTile != INVALID_TILE)
                {
                    const std::uint16_t slotStart = static_cast<std::uint16_t>(fast.totalWaitingLiveTransportSlots);
                    const std::uint16_t slotCount = static_cast<std::uint16_t>(boardSlots);
                    fast.totalWaitingLiveTransportSlots += boardSlots;
                    waitingLiveSources.push_back(WaitingLiveTransportSlotSource{
                        trTi, boardStartTile, boardStartDelay, slotStart, slotCount});
                }
            }

            // Populate exact per-(site, capper, waiting-transport) boarding legs whenever ferryEta < footEta.
            for (const auto & wt : waitingLiveSources)
            {
                const auto & lTmpl = m_input.templates[wt.trTmplIdx];
                const auto & trGrid = m_input.grids[static_cast<std::size_t>(lTmpl.gridId)];
                const std::int32_t trMove = std::max<std::int32_t>(1, lTmpl.movementPoints);
                const auto * trFwdPtr = getTileForward(lTmpl.gridId, wt.startTile);
                if (trFwdPtr == nullptr || trFwdPtr->size() < cells)
                    continue;
                const auto & trFwd = *trFwdPtr;
                const auto canLoadCellWt = [&](TilePoint t) -> bool {
                    if (!tileEnterable(trGrid, t))
                        return false;
                    const std::size_t idx = cellIdxOf(t);
                    return lTmpl.canLoadAtCell.empty() ||
                           (idx < lTmpl.canLoadAtCell.size() && lTmpl.canLoadAtCell[idx] != 0);
                };
                for (std::size_t si = 0; si < siteCount; ++si)
                {
                    const auto & ownSite = m_input.sites[si];
                    if (ownSite.owner != OwnerSign::Ours)
                        continue;
                    for (const int cti : ownSite.buildableTemplateIndices)
                    {
                        if (cti < 0 || cti >= static_cast<int>(tmplCount))
                            continue;
                        const auto & cTmpl = m_input.templates[static_cast<std::size_t>(cti)];
                        if (!cTmpl.canCapture || cTmpl.gridId < 0 || cTmpl.gridId >= static_cast<int>(gridCount) ||
                            cTmpl.movementPoints <= 0 || !canCarryTemplate(lTmpl, cti))
                        {
                            continue;
                        }
                        const auto * cFwdPtr = getSiteForward(cTmpl.gridId, static_cast<int>(si));
                        if (cFwdPtr == nullptr || cFwdPtr->size() < cells)
                            continue;
                        const auto & cFwd = *cFwdPtr;
                        const auto & cGrid = m_input.grids[static_cast<std::size_t>(cTmpl.gridId)];
                        const std::int32_t capMove = std::max<std::int32_t>(1, cTmpl.movementPoints);
                        const std::int32_t capRate = std::max<std::int32_t>(
                            1, cTmpl.captureRate > 0 ? cTmpl.captureRate : static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP));
                        const std::int32_t capTurns = std::max<std::int32_t>(
                            1, (m_input.capturePointsToCapture + capRate - 1) / capRate);
                        const auto * dropsPtr = getCapperDropsFor(wt.trTmplIdx, cTmpl.gridId, capMove);
                        if (dropsPtr == nullptr)
                            continue;
                        const auto & drops = *dropsPtr;

                        struct WtEmbark
                        {
                            TilePoint tile{INVALID_TILE};
                            std::int32_t sailBase{UNIFIED_PROD_UNREACHABLE_TURNS};
                        };
                        std::vector<WtEmbark> embarks;
                        for (int y = 0; y < m_input.height; ++y)
                        {
                            for (int x = 0; x < m_input.width; ++x)
                            {
                                const TilePoint e{x, y};
                                if (!canLoadCellWt(e) || !tileEnterable(cGrid, e))
                                    continue;
                                const std::size_t eIdx = cellIdxOf(e);
                                const std::int32_t rawTrToE = exactMoveTurns(
                                    lTmpl.gridId, wt.startTile, eIdx, trMove, &trFwd);
                                const std::int32_t rawCapToE = exactMoveTurns(
                                    cTmpl.gridId, ownSite.tile, eIdx, capMove, &cFwd);
                                if (rawTrToE >= UNIFIED_PROD_UNREACHABLE_TURNS ||
                                    rawCapToE >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                {
                                    continue;
                                }
                                const std::int32_t trMoveToE = wt.startDelay + rawTrToE;
                                const std::int32_t capMoveToE = std::max<std::int32_t>(1, rawCapToE);
                                const std::int32_t boardDay = std::max(trMoveToE, capMoveToE);
                                const bool trMovedOnBoard = (trMoveToE > 0 && trMoveToE == boardDay);
                                const std::int32_t sailBase = boardDay + (trMovedOnBoard ? 1 : 0);
                                if (sailBase + capTurns < ferryH)
                                    embarks.push_back({e, sailBase});
                            }
                        }
                        if (embarks.empty())
                            continue;
                        std::ranges::sort(embarks, [](const WtEmbark & a, const WtEmbark & b) {
                            return std::tuple{a.sailBase, a.tile.x, a.tile.y} <
                                   std::tuple{b.sailBase, b.tile.x, b.tile.y};
                        });
                        std::vector<std::tuple<TilePoint, const std::vector<std::int32_t> *, std::int32_t>> departFwds;
                        departFwds.reserve(embarks.size());
                        std::vector<std::uint8_t> dom(embarks.size(), 0);
                        for (std::size_t i = 0; i < embarks.size(); ++i)
                        {
                            if (dom[i] != 0)
                                continue;
                            const auto * ef = getTileForward(lTmpl.gridId, embarks[i].tile);
                            if (ef == nullptr || ef->size() < cells)
                                continue;
                            departFwds.emplace_back(embarks[i].tile, ef, embarks[i].sailBase);
                            for (std::size_t j = i + 1; j < embarks.size(); ++j)
                            {
                                if (dom[j] != 0 || embarks[j].sailBase <= embarks[i].sailBase)
                                    continue;
                                const std::int32_t sailDelta = exactMoveTurns(
                                    lTmpl.gridId, embarks[i].tile, cellIdxOf(embarks[j].tile), trMove, ef);
                                if (sailDelta >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                    continue;
                                if (embarks[i].sailBase + sailDelta <= embarks[j].sailBase)
                                    dom[j] = 1;
                            }
                        }
                        if (departFwds.empty())
                            continue;
                        auto & outLegs = fast.waitingTransportBySiteCapTmpl[si * tmplCount + static_cast<std::size_t>(cti)];
                        for (std::size_t pi = 0; pi < propCount; ++pi)
                        {
                            if (m_input.properties[pi].blocked || drops[pi].empty())
                                continue;
                            std::int32_t bestArrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                            for (const auto & [emTile, ef, sailBase] : departFwds)
                            {
                                for (const auto & [dTile, walkTurns] : drops[pi])
                                {
                                    const std::size_t dIdx = cellIdxOf(dTile);
                                    const std::int32_t rawSail = exactMoveTurns(
                                        lTmpl.gridId, emTile, dIdx, trMove, ef);
                                    if (rawSail >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                        continue;
                                    const std::int32_t sailT = std::max<std::int32_t>(1, rawSail);
                                    bestArrive = std::min(bestArrive, sailBase + sailT + walkTurns);
                                }
                            }
                            if (bestArrive >= UNIFIED_PROD_UNREACHABLE_TURNS || bestArrive + capTurns >= ferryH)
                                continue;
                            const std::int32_t footMv = travelTurnsSiteToProp(static_cast<int>(si), static_cast<int>(pi), cTmpl);
                            const std::int32_t footArrive = footMv >= UNIFIED_PROD_UNREACHABLE_TURNS
                                ? UNIFIED_PROD_UNREACHABLE_TURNS : std::max<std::int32_t>(1, footMv);
                            if (bestArrive < footArrive)
                            {
                                outLegs.push_back(FastCache::WaitingTransportBoardingLeg{
                                    static_cast<std::int32_t>(pi), bestArrive, cTmpl.gridId, capMove,
                                    wt.slotStart, wt.slotCount});
                            }
                        }
                    }
                }
            }
            // Precompute boarding legs for Wave-0 bought capper transports so same-turn Transport+Capper pairs score exact -1 turn acceleration.
            for (std::size_t trSi = 0; trSi < siteCount; ++trSi)
            {
                const auto & trSite = m_input.sites[trSi];
                if (trSite.owner != OwnerSign::Ours)
                    continue;
                for (const int trTi : trSite.buildableTemplateIndices)
                {
                    if (trTi < 0 || trTi >= static_cast<int>(tmplCount))
                        continue;
                    const auto & lTmpl = m_input.templates[static_cast<std::size_t>(trTi)];
                    if (!lTmpl.isTransporter || lTmpl.loadingPlace <= 0)
                        continue;
                    const std::size_t tsdKey = trSi * tmplCount + static_cast<std::size_t>(trTi);
                    if (tsdKey >= fast.transportBySiteTmpl.size())
                        continue;
                    const auto & tsd = fast.transportBySiteTmpl[tsdKey];
                    if (tsd.capperLegs.empty())
                        continue;
                    for (std::size_t si = 0; si < siteCount; ++si)
                    {
                        const auto & ownSite = m_input.sites[si];
                        if (ownSite.owner != OwnerSign::Ours)
                            continue;
                        for (const int cti : ownSite.buildableTemplateIndices)
                        {
                            if (cti < 0 || cti >= static_cast<int>(tmplCount))
                                continue;
                            const auto & cTmpl = m_input.templates[static_cast<std::size_t>(cti)];
                            if (!cTmpl.canCapture || cTmpl.gridId < 0 || cTmpl.movementPoints <= 0)
                                continue;
                            const bool compat = (!lTmpl.hasExplicitTransportList && lTmpl.transportableTemplateIndices.empty()) ||
                                std::ranges::find(lTmpl.transportableTemplateIndices, cti) !=
                                    lTmpl.transportableTemplateIndices.end();
                            if (!compat)
                                continue;
                            const auto * cFwd = getSiteForward(cTmpl.gridId, static_cast<int>(si));
                            if (cFwd == nullptr || cFwd->size() < cells)
                                continue;
                            const std::int64_t cHorizonCap =
                                static_cast<std::int64_t>(std::max<std::int32_t>(1, H - 1)) *
                                static_cast<std::int64_t>(std::max<std::int32_t>(1, cTmpl.movementPoints));
                            bool reachesEmbark = tsd.embarkTiles.empty();
                            for (const TilePoint em : tsd.embarkTiles)
                            {
                                const std::size_t eIdx = cellIdxOf(em);
                                if (eIdx < cFwd->size() && static_cast<std::int64_t>((*cFwd)[eIdx]) <= cHorizonCap)
                                {
                                    reachesEmbark = true;
                                    break;
                                }
                            }
                            if (!reachesEmbark)
                                continue;
                            auto & outLegs = fast.boughtTransportBySiteCapTmpl[si * tmplCount + static_cast<std::size_t>(cti)];
                            for (const auto & leg : tsd.capperLegs)
                            {
                                bool merged = false;
                                for (auto & existing : outLegs)
                                {
                                    if (existing.propIdx == leg.propIdx)
                                    {
                                        existing.arriveTurns = std::min(existing.arriveTurns, leg.arriveTurns);
                                        merged = true;
                                        break;
                                    }
                                }
                                if (!merged)
                                    outLegs.push_back({leg.propIdx, leg.arriveTurns, cTmpl.gridId, cTmpl.movementPoints, 0, 0});
                            }
                        }
                    }
                }
            }
        }

        // 5. Tabulate O(1) property stream values for both normal horizon and ferry horizon + siteMinCaptureArrival.
        fast.propStreamHorizon = H;
        fast.propStreamByTurn.assign(propCount * static_cast<std::size_t>(H), 0);
        for (std::size_t pi = 0; pi < propCount; ++pi)
        {
            const auto & prop = m_input.properties[pi];
            for (std::int32_t t = 0; t < H; ++t)
            {
                MilliFunds total = 0;
                const MilliFunds swingPerTurn = propertyIncomeSwingPerTurn(prop);
                if (swingPerTurn > 0)
                {
                    const std::int32_t ownedTurns = std::max<std::int32_t>(0, H - t);
                    const MilliFunds rawStream = static_cast<MilliFunds>(ownedTurns) * swingPerTurn;
                    total += scalePaybackToRelevanceHorizon(rawStream, H);
                }
                total += combatBonusCaptureValue(prop.tile, t, H);
                total += siteCaptureProductionSurplus(prop.tile, t, H);
                fast.propStreamByTurn[pi * static_cast<std::size_t>(H) + static_cast<std::size_t>(t)] = total;
            }
        }
        const std::int32_t ferryH = std::max(H, m_ferryHorizon);
        if (fast.propFerryStreamHorizon != ferryH ||
            fast.propFerryStreamByTurn.size() != propCount * static_cast<std::size_t>(ferryH))
        {
            fast.propFerryStreamHorizon = ferryH;
            fast.propFerryStreamByTurn.assign(propCount * static_cast<std::size_t>(ferryH), 0);
            for (std::size_t pi = 0; pi < propCount; ++pi)
            {
                const auto & prop = m_input.properties[pi];
                if (prop.blocked) continue;
                const MilliFunds swingPerTurn = propertyIncomeSwingPerTurn(prop);
                for (std::int32_t t = 0; t < ferryH; ++t)
                {
                    MilliFunds total = scalePaybackToRelevanceHorizon(
                        swingPerTurn * static_cast<MilliFunds>(ferryH - t), ferryH);
                    if (prop.hqEliminationValue > 0 || prop.offensiveBonus > 0 || prop.defensiveBonus > 0 ||
                        prop.powerChargeBonus > 0)
                    {
                        total += combatBonusCaptureValue(prop.tile, t, ferryH);
                    }
                    total += siteCaptureProductionSurplus(prop.tile, t, ferryH);
                    fast.propFerryStreamByTurn[pi * static_cast<std::size_t>(ferryH) + static_cast<std::size_t>(t)] = total;
                }
            }
        }
        fast.siteMinCaptureArrival.assign(siteCount, UNIFIED_PROD_UNREACHABLE_TURNS);
        for (std::size_t si = 0; si < siteCount; ++si)
        {
            std::int32_t best = UNIFIED_PROD_UNREACHABLE_TURNS;
            for (const int ti : m_input.sites[si].buildableTemplateIndices)
            {
                if (ti < 0 || ti >= static_cast<int>(tmplCount)) continue;
                const auto & tmpl = m_input.templates[static_cast<std::size_t>(ti)];
                if (!tmpl.canCapture || tmpl.captureRate <= 0 || tmpl.movementPoints <= 0) continue;
                const std::int32_t capTurns =
                    (m_input.capturePointsToCapture + tmpl.captureRate - 1) / tmpl.captureRate;
                for (int p = 0; p < static_cast<int>(propCount); ++p)
                {
                    const auto & prop = m_input.properties[static_cast<std::size_t>(p)];
                    if (prop.blocked || prop.owner != OwnerSign::Neutral) continue;
                    const std::int32_t mv = travelTurnsSiteToProp(static_cast<int>(si), p, tmpl);
                    if (mv >= UNIFIED_PROD_UNREACHABLE_TURNS) continue;
                    const std::int32_t ownTurn = std::max<std::int32_t>(1, mv) + capTurns;
                    if (ownTurn < prop.claimedTurn && ownTurn < m_input.horizonTurns && ownTurn < best)
                        best = ownTurn;
                }
                const std::size_t bKey = si * tmplCount + static_cast<std::size_t>(ti);
                if (bKey < fast.waitingTransportBySiteCapTmpl.size())
                {
                    for (const auto & leg : fast.waitingTransportBySiteCapTmpl[bKey])
                    {
                        const std::size_t pi = static_cast<std::size_t>(leg.propIdx);
                        if (pi >= propCount || m_input.properties[pi].blocked ||
                            m_input.properties[pi].owner != OwnerSign::Neutral)
                        {
                            continue;
                        }
                        const std::int32_t ownTurn = leg.arriveTurns + capTurns;
                        if (ownTurn < m_input.properties[pi].claimedTurn && ownTurn < ferryH && ownTurn < best)
                            best = ownTurn;
                    }
                }
            }
            fast.siteMinCaptureArrival[si] = best;
        }
        fast.clearDynamicCaches();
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
            if (!m_input.templates[static_cast<std::size_t>(ti)].bypassesGroundDefense)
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
        if (m_fast && siteIdx >= 0 && static_cast<std::size_t>(siteIdx) < m_fast->siteMinCaptureArrival.size())
            return m_fast->siteMinCaptureArrival[static_cast<std::size_t>(siteIdx)];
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
                const std::int32_t ownTurn = std::max<std::int32_t>(1, mv) + capTurns;
                if (ownTurn < prop.claimedTurn && ownTurn < m_input.horizonTurns && ownTurn < best)
                    best = ownTurn;
            }
        }
        return best;
    }

    std::vector<std::int32_t> UnifiedProductionModel::buildClaimedTurns(std::span<const std::int32_t> overrideTurns) const
    {
        const std::int32_t maxClaim = std::max(m_input.horizonTurns, m_ferryHorizon);
        std::vector<std::int32_t> claimed(m_input.properties.size(), maxClaim);
        const bool useLiveTransportClaims = m_fast && m_fast->transportTablesReady;
        for (std::size_t i = 0; i < m_input.properties.size(); ++i)
        {
            std::int32_t c = (i < overrideTurns.size()) ? overrideTurns[i] : m_input.properties[i].claimedTurn;
            if (c >= m_input.horizonTurns)
                c = maxClaim;
            if (useLiveTransportClaims && i < m_fast->liveTransportClaimTurns.size())
                c = std::min(c, m_fast->liveTransportClaimTurns[i]);
            claimed[i] = c;
        }
        return claimed;
    }

    std::vector<double> UnifiedProductionModel::buildInitialCoverage() const
    {
        std::vector<double> cov(m_input.enemies.size(), 0.0);
        for (std::size_t i = 0; i < m_input.enemies.size(); ++i)
            cov[i] = std::max(0.0, m_input.enemies[i].initialFriendlyCoverage);
        return cov;
    }

    std::int32_t UnifiedProductionModel::travelTurnsSiteToProp(int siteIdx, int propIdx, const ProductionUnitTemplate & tmpl) const
    {
        if (tmpl.movementPoints <= 0)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        if (m_fast && tmpl.gridId >= 0 &&
            static_cast<std::size_t>(tmpl.gridId) < m_input.grids.size() &&
            siteIdx >= 0 && static_cast<std::size_t>(siteIdx) < m_input.sites.size() &&
            propIdx >= 0 && static_cast<std::size_t>(propIdx) < m_input.properties.size())
        {
            const auto & grid = m_input.grids[static_cast<std::size_t>(tmpl.gridId)];
            if (grid.maxEdgeCost() > 1)
            {
                const TilePoint sTile = m_input.sites[static_cast<std::size_t>(siteIdx)].tile;
                const TilePoint pTile = m_input.properties[static_cast<std::size_t>(propIdx)].tile;
                if (grid.onGrid(sTile.x, sTile.y) && grid.onGrid(pTile.x, pTile.y))
                {
                    if (const auto * turns = getTurnSteppedTurns(tmpl.gridId, sTile, tmpl.movementPoints))
                    {
                        const std::size_t idx =
                            static_cast<std::size_t>(pTile.y) * static_cast<std::size_t>(m_input.width) +
                            static_cast<std::size_t>(pTile.x);
                        return idx < turns->size() ? (*turns)[idx] : UNIFIED_PROD_UNREACHABLE_TURNS;
                    }
                    return UNIFIED_PROD_UNREACHABLE_TURNS;
                }
            }
        }
        if (m_fast && tmpl.gridId >= 0 &&
            static_cast<std::size_t>(tmpl.gridId) < m_fast->sc->siteToPropByGrid.size())
        {
            const auto & gridTable = m_fast->sc->siteToPropByGrid[static_cast<std::size_t>(tmpl.gridId)];
            if (siteIdx >= 0 && static_cast<std::size_t>(siteIdx) < gridTable.size() &&
                propIdx >= 0 && static_cast<std::size_t>(propIdx) < gridTable[static_cast<std::size_t>(siteIdx)].size())
            {
                const std::int32_t cost = gridTable[static_cast<std::size_t>(siteIdx)][static_cast<std::size_t>(propIdx)];
                if (cost == std::numeric_limits<std::int32_t>::max())
                    return UNIFIED_PROD_UNREACHABLE_TURNS;
                return (cost + tmpl.movementPoints - 1) / tmpl.movementPoints;
            }
        }
        return UNIFIED_PROD_UNREACHABLE_TURNS;
    }

    std::int32_t UnifiedProductionModel::travelTurnsPropToProp(int pA, int pB, const ProductionUnitTemplate & tmpl) const
    {
        if (tmpl.movementPoints <= 0)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        if (m_fast && tmpl.gridId >= 0 &&
            static_cast<std::size_t>(tmpl.gridId) < m_input.grids.size() &&
            pA >= 0 && static_cast<std::size_t>(pA) < m_input.properties.size() &&
            pB >= 0 && static_cast<std::size_t>(pB) < m_input.properties.size())
        {
            const auto & grid = m_input.grids[static_cast<std::size_t>(tmpl.gridId)];
            if (grid.maxEdgeCost() > 1)
            {
                const TilePoint aTile = m_input.properties[static_cast<std::size_t>(pA)].tile;
                const TilePoint bTile = m_input.properties[static_cast<std::size_t>(pB)].tile;
                if (grid.onGrid(aTile.x, aTile.y) && grid.onGrid(bTile.x, bTile.y))
                {
                    if (const auto * turns = getTurnSteppedTurns(tmpl.gridId, aTile, tmpl.movementPoints))
                    {
                        const std::size_t idx =
                            static_cast<std::size_t>(bTile.y) * static_cast<std::size_t>(m_input.width) +
                            static_cast<std::size_t>(bTile.x);
                        return idx < turns->size() ? (*turns)[idx] : UNIFIED_PROD_UNREACHABLE_TURNS;
                    }
                    return UNIFIED_PROD_UNREACHABLE_TURNS;
                }
            }
        }
        if (m_fast && tmpl.gridId >= 0 &&
            static_cast<std::size_t>(tmpl.gridId) < m_fast->sc->propToPropByGrid.size())
        {
            const auto & gridTable = m_fast->sc->propToPropByGrid[static_cast<std::size_t>(tmpl.gridId)];
            if (pA >= 0 && static_cast<std::size_t>(pA) < gridTable.size() &&
                pB >= 0 && static_cast<std::size_t>(pB) < gridTable[static_cast<std::size_t>(pA)].size())
            {
                const std::int32_t cost = gridTable[static_cast<std::size_t>(pA)][static_cast<std::size_t>(pB)];
                if (cost == std::numeric_limits<std::int32_t>::max())
                    return UNIFIED_PROD_UNREACHABLE_TURNS;
                return (cost + tmpl.movementPoints - 1) / tmpl.movementPoints;
            }
        }
        return UNIFIED_PROD_UNREACHABLE_TURNS;
    }

    MilliFunds UnifiedProductionModel::propertyStreamValue(const ProductionCapturableProperty & prop, std::int32_t ownTurn) const
    {
        if (ownTurn >= m_input.horizonTurns)
            return 0;
        if (m_fast && m_fast->propStreamHorizon == m_input.horizonTurns && ownTurn >= 0 &&
            !m_input.properties.empty())
        {
            const auto * base = m_input.properties.data();
            if (&prop >= base && &prop < base + m_input.properties.size())
            {
                const std::size_t pi = static_cast<std::size_t>(&prop - base);
                const std::size_t idx =
                    pi * static_cast<std::size_t>(m_fast->propStreamHorizon) + static_cast<std::size_t>(ownTurn);
                if (idx < m_fast->propStreamByTurn.size())
                    return m_fast->propStreamByTurn[idx];
            }
        }
        MilliFunds total = 0;
        const MilliFunds swingPerTurn = propertyIncomeSwingPerTurn(prop);
        if (swingPerTurn > 0)
        {
            const std::int32_t ownedTurns = std::max<std::int32_t>(0, m_input.horizonTurns - ownTurn);
            const MilliFunds rawStream = static_cast<MilliFunds>(ownedTurns) * swingPerTurn;
            total += scalePaybackToRelevanceHorizon(rawStream, m_input.horizonTurns);
        }
        total += combatBonusCaptureValue(prop.tile, ownTurn, m_input.horizonTurns);
        total += siteCaptureProductionSurplus(prop.tile, ownTurn, m_input.horizonTurns);
        return total;
    }

    std::int32_t UnifiedProductionModel::effectiveDirectVehicles() const
    {
        if (m_input.friendlyDirectVehicleCount > 0)
            return m_input.friendlyDirectVehicleCount;
        if (m_input.friendlyDirectCapital > 0)
            return std::max<std::int32_t>(1, m_input.friendlyCombatUnitCount - m_input.friendlyIndirectCount);
        return 0;
    }

    UnifiedProductionModel::ScreenInventory UnifiedProductionModel::initialScreens() const
    {
        return {effectiveScreenBodies(), m_input.friendlyVehicleScreens};
    }

    std::int32_t UnifiedProductionModel::effectiveScreenBodies() const
    {
        if (m_input.friendlyScreenBodies > 0)
            return m_input.friendlyScreenBodies;
        if (m_input.friendlyCapperCount > 0 || m_input.friendlyDirectVehicleCount > 0)
            return 0;
        if (m_input.friendlyDirectCapital > 0)
        {
            if (m_input.enemyDirectCapital > 0)
            {
                const MilliFunds unitRef = std::max<MilliFunds>(
                    1, m_input.enemyDirectCapital / std::max<std::int32_t>(1, effectiveEnemyDirectCount()));
                return static_cast<std::int32_t>(
                    std::max<MilliFunds>(1, (m_input.friendlyDirectCapital + unitRef - 1) / unitRef));
            }
            return std::max<std::int32_t>(1, m_input.friendlyCombatUnitCount);
        }
        return 0;
    }

    std::int32_t UnifiedProductionModel::enemyAttackTurnsToTile(std::size_t ei, TilePoint target) const
    {
        if (ei >= m_input.enemies.size() || target == INVALID_TILE)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        if (m_fast && ei < m_fast->sc->enemyAttackTurnsGrid.size())
        {
            const auto & g = m_fast->sc->enemyAttackTurnsGrid[ei];
            if (!g.empty() && target.x >= 0 && target.x < m_input.width &&
                target.y >= 0 && target.y < m_input.height)
            {
                return g[static_cast<std::size_t>(target.y) * static_cast<std::size_t>(m_input.width) +
                         static_cast<std::size_t>(target.x)];
            }
            if (g.empty())
                return UNIFIED_PROD_UNREACHABLE_TURNS;
        }
        const auto & e = m_input.enemies[ei];
        if (e.tile == INVALID_TILE)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const std::int32_t minR = std::max<std::int32_t>(1, e.minRange);
        const std::int32_t maxR = std::max<std::int32_t>(minR, e.maxRange);
        const int md = manhattanDistance(e.tile, target);
        if (md >= minR && md <= maxR)
            return e.spawnDelayTurns;
        if (!e.canMoveAndFire || e.movementPoints <= 0 ||
            ei >= m_enemyForwardCost.size() || m_enemyForwardCost[ei].empty())
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const int eGridId = (e.gridId >= 0 && e.gridId < static_cast<int>(m_input.grids.size()))
            ? e.gridId : (!m_input.grids.empty() ? 0 : -1);
        const std::int32_t mt = exactMoveTurnsToRing(
            eGridId, e.tile, target, minR, maxR, e.movementPoints, nullptr, &m_enemyForwardCost[ei]);
        if (mt >= UNIFIED_PROD_UNREACHABLE_TURNS)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        return e.spawnDelayTurns + mt;
    }

    TilePoint UnifiedProductionModel::bestFiringSquareToEnemy(int siteIdx, bool fromSite, TilePoint fromTile,
                                  const ProductionUnitTemplate & tmpl, std::size_t enemyIdx) const
    {
        if (enemyIdx >= m_input.enemies.size())
            return INVALID_TILE;
        const TilePoint enemyTile = m_input.enemies[enemyIdx].tile;
        if (enemyTile == INVALID_TILE)
            return INVALID_TILE;
        const int effGrid = (tmpl.gridId >= 0 && tmpl.gridId < static_cast<int>(m_input.grids.size()))
            ? tmpl.gridId : (!m_input.grids.empty() ? 0 : -1);
        if (effGrid < 0)
            return INVALID_TILE;
        const std::vector<std::int32_t> * fwdPtr = fromSite ? getSiteForward(effGrid, siteIdx) : nullptr;
        if (fwdPtr == nullptr && fromTile != INVALID_TILE)
            fwdPtr = getTileForward(effGrid, fromTile);
        if (fwdPtr == nullptr || fwdPtr->empty())
            return INVALID_TILE;
        const auto & fwd = *fwdPtr;
        const std::int32_t minR = std::max<std::int32_t>(1, tmpl.minRange);
        const std::int32_t maxR = std::max<std::int32_t>(minR, tmpl.maxRange);
        const bool hasSpatialRange = !tmpl.tileMaxRange.empty();
        const std::int32_t scanMaxR = hasSpatialRange ? std::max(maxR, tmpl.maxPossibleRange) : maxR;
        const int x0 = std::max(0, enemyTile.x - scanMaxR);
        const int x1 = std::min(m_input.width - 1, enemyTile.x + scanMaxR);
        const int y0 = std::max(0, enemyTile.y - scanMaxR);
        const int y1 = std::min(m_input.height - 1, enemyTile.y + scanMaxR);
        std::int32_t bestCost = std::numeric_limits<std::int32_t>::max();
        TilePoint bestTile = INVALID_TILE;
        for (int y = y0; y <= y1; ++y)
        {
            for (int x = x0; x <= x1; ++x)
            {
                const int d = manhattanDistance({x, y}, enemyTile);
                const auto [sqMinR, sqMaxR] = hasSpatialRange ? templateRangeAt(tmpl, {x, y}) : std::pair{minR, maxR};
                if (d < sqMinR || d > sqMaxR)
                    continue;
                const std::size_t idx =
                    static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) +
                    static_cast<std::size_t>(x);
                if (idx < fwd.size() && fwd[idx] < bestCost)
                {
                    bestCost = fwd[idx];
                    bestTile = {x, y};
                }
            }
        }
        return bestTile;
    }

    std::int32_t UnifiedProductionModel::siteToSiteAttackTurns(int fromSiteIdx, int toSiteIdx,
                                    const ProductionUnitTemplate & unitTmpl) const
    {
        if (unitTmpl.movementPoints <= 0 ||
            fromSiteIdx < 0 || fromSiteIdx >= static_cast<int>(m_input.sites.size()) ||
            toSiteIdx < 0 || toSiteIdx >= static_cast<int>(m_input.sites.size()))
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const TilePoint fromTile = m_input.sites[static_cast<std::size_t>(fromSiteIdx)].tile;
        const TilePoint targetTile = m_input.sites[static_cast<std::size_t>(toSiteIdx)].tile;
        if (fromTile == INVALID_TILE || targetTile == INVALID_TILE)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const std::vector<std::int32_t> * fwdPtr = getSiteForward(unitTmpl.gridId, fromSiteIdx);
        const std::int32_t minR = std::max<std::int32_t>(1, unitTmpl.minRange);
        const std::int32_t maxR = std::max<std::int32_t>(minR, unitTmpl.maxRange);
        const std::int32_t moveTurns = exactMoveTurnsToRing(
            unitTmpl.gridId, fromTile, targetTile, minR, maxR, unitTmpl.movementPoints,
            !unitTmpl.tileMaxRange.empty() ? &unitTmpl : nullptr, fwdPtr);
        if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        return moveTurns + ((!unitTmpl.canMoveAndFire && moveTurns > 0) ? 1 : 0);
    }

    std::int32_t UnifiedProductionModel::effectiveEnemyDirectCount() const
    {
        if (m_input.enemyDirectCount > 0)
            return m_input.enemyDirectCount;
        std::int32_t count = 0;
        for (const auto & e : m_input.enemies)
        {
            if (e.hp > 0.0 && e.canMoveAndFire)
                ++count;
        }
        return count;
    }

    std::int32_t UnifiedProductionModel::moveTurnsSiteToEnemy(int siteIdx, const ProductionUnitTemplate & tmpl,
                                  std::size_t enemyIdx) const
    {
        if (tmpl.movementPoints <= 0 || enemyIdx >= m_input.enemies.size() ||
            siteIdx < 0 || siteIdx >= static_cast<int>(m_input.sites.size()))
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const TilePoint siteTile = m_input.sites[static_cast<std::size_t>(siteIdx)].tile;
        const TilePoint enemyTile = m_input.enemies[enemyIdx].tile;
        if (siteTile == INVALID_TILE || enemyTile == INVALID_TILE)
            return UNIFIED_PROD_UNREACHABLE_TURNS;
        const std::vector<std::int32_t> * fwdPtr = getSiteForward(tmpl.gridId, siteIdx);
        const std::int32_t minR = std::max<std::int32_t>(1, tmpl.minRange);
        const std::int32_t maxR = std::max<std::int32_t>(minR, tmpl.maxRange);
        return exactMoveTurnsToRing(
            tmpl.gridId, siteTile, enemyTile, minR, maxR, tmpl.movementPoints,
            !tmpl.tileMaxRange.empty() ? &tmpl : nullptr, fwdPtr);
    }

    std::pair<std::int32_t, TilePoint> UnifiedProductionModel::tileToEnemyMoveAndSquare(
        TilePoint origin, const ProductionUnitTemplate & tmpl, std::size_t enemyIdx,
        const std::vector<std::int32_t> * preloadedFwd) const
    {
        if (tmpl.movementPoints <= 0 || enemyIdx >= m_input.enemies.size())
            return {UNIFIED_PROD_UNREACHABLE_TURNS, INVALID_TILE};
        const TilePoint enemyTile = m_input.enemies[enemyIdx].tile;
        if (enemyTile == INVALID_TILE || tmpl.gridId < 0 ||
            tmpl.gridId >= static_cast<int>(m_input.grids.size()) ||
            origin.x < 0 || origin.x >= m_input.width || origin.y < 0 || origin.y >= m_input.height)
            return {UNIFIED_PROD_UNREACHABLE_TURNS, INVALID_TILE};
        const std::vector<std::int32_t> * fwdPtr =
            preloadedFwd != nullptr ? preloadedFwd : getTileForward(tmpl.gridId, origin);
        if (fwdPtr == nullptr || fwdPtr->empty())
            return {UNIFIED_PROD_UNREACHABLE_TURNS, INVALID_TILE};
        const auto & fwd = *fwdPtr;
        const auto & grid = m_input.grids[static_cast<std::size_t>(tmpl.gridId)];
        const std::vector<std::int32_t> * tsPtr =
            grid.maxEdgeCost() > 1 ? getTurnSteppedTurns(tmpl.gridId, origin, tmpl.movementPoints) : nullptr;
        const bool originEnterable = grid.tileEnterable(origin.x, origin.y);
        const std::int32_t minR = std::max<std::int32_t>(1, tmpl.minRange);
        const std::int32_t maxR = std::max<std::int32_t>(minR, tmpl.maxRange);
        const bool hasSpatialRange = !tmpl.tileMaxRange.empty();
        const std::int32_t scanMaxR = hasSpatialRange ? std::max(maxR, tmpl.maxPossibleRange) : maxR;
        std::int32_t bestMoveTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
        std::int32_t bestSqTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
        std::int32_t bestSqCost = std::numeric_limits<std::int32_t>::max();
        TilePoint bestTile = INVALID_TILE;
        const auto visitCell = [&](int x, int y) {
            const std::size_t idx =
                static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) +
                static_cast<std::size_t>(x);
            if (idx >= fwd.size())
                return;
            const std::int32_t c = fwd[idx];
            if (c >= std::numeric_limits<std::int32_t>::max())
                return;
            const std::int32_t t = (tsPtr != nullptr && idx < tsPtr->size())
                ? (*tsPtr)[idx]
                : (c == 0 ? 0 : (c + tmpl.movementPoints - 1) / tmpl.movementPoints);
            if (t >= UNIFIED_PROD_UNREACHABLE_TURNS)
                return;
            if (t < bestSqTurns || (t == bestSqTurns && c < bestSqCost))
            {
                bestSqTurns = t;
                bestSqCost = c;
                bestTile = {x, y};
            }
            if (t < bestMoveTurns && (originEnterable || x != origin.x || y != origin.y))
                bestMoveTurns = t;
        };
        if (!hasSpatialRange && minR == 1 && maxR == 1)
        {
            // Exact (y, x) ascending order matching the bounding-box scan: N, W, E, S.
            static constexpr TilePoint MELEE_DIRS[] = {{0, -1}, {-1, 0}, {1, 0}, {0, 1}};
            for (const TilePoint d : MELEE_DIRS)
            {
                const int x = enemyTile.x + d.x;
                const int y = enemyTile.y + d.y;
                if (x >= 0 && x < m_input.width && y >= 0 && y < m_input.height)
                    visitCell(x, y);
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
                        visitCell(x, y);
                }
            }
        }
        return {bestMoveTurns, bestTile};
    }

    std::int32_t UnifiedProductionModel::moveTurnsTileToEnemy(TilePoint origin, const ProductionUnitTemplate & tmpl,
                                  std::size_t enemyIdx) const
    {
        return tileToEnemyMoveAndSquare(origin, tmpl, enemyIdx).first;
    }

    bool UnifiedProductionModel::isPropGuardedUncovered(std::size_t pi, std::span<const double> coverage) const
    {
        if (!m_fast)
            return false;
        if (pi < m_fast->propGuardedLandFerry.size() && m_fast->propGuardedLandFerry[pi] != 0)
            return true;
        if (pi >= m_fast->propIsGuardedFerry.size() || m_fast->propIsGuardedFerry[pi] == 0)
            return false;
        for (const std::size_t ei : m_fast->propGuardEnemies[pi])
        {
            const double c = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
            if (c < 1.0)
                return true;
        }
        return false;
    }

    bool UnifiedProductionModel::isPropHqBlocked(std::size_t pi, std::span<const double> coverage) const
    {
        if (pi >= m_input.properties.size() || m_input.properties[pi].hqEliminationValue <= 0 || !m_fast)
            return false;
        if (pi < m_fast->propHasEnemyProdOnLand.size() && m_fast->propHasEnemyProdOnLand[pi] != 0)
            return true;
        if (pi < m_fast->propHqGuardEnemies.size())
        {
            for (const std::size_t ei : m_fast->propHqGuardEnemies[pi])
            {
                const double c = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
                if (c < 1.0)
                    return true;
            }
        }
        return false;
    }

    bool UnifiedProductionModel::isSiteOverrunAt(int siteIdx, std::int32_t turn, std::span<const double> coverage,
                                                 MilliFunds frontBoughtCap) const
    {
        if (!m_fast || siteIdx < 0 || static_cast<std::size_t>(siteIdx) >= m_fast->siteOverrunTurn.size())
            return false;
        const std::size_t si = static_cast<std::size_t>(siteIdx);
        if (m_fast->siteOverrunTurn[si] > turn)
            return false;
        if (si >= m_fast->siteOverrunEnemies.size() || m_fast->siteOverrunEnemies[si].empty())
            return true;
        MilliFunds uncovEnemyCap = 0;
        for (const std::size_t ei : m_fast->siteOverrunEnemies[si])
        {
            if (ei >= m_input.enemies.size())
                continue;
            const auto & e = m_input.enemies[ei];
            const double cov = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
            const double rem = enemyRemainingShare(e, cov);
            if (rem > 0.0)
            {
                uncovEnemyCap += static_cast<MilliFunds>(std::llround(
                    (static_cast<double>(e.replacementCost) * e.hp * rem) / UNIFIED_PROD_FULL_HP));
            }
        }
        const MilliFunds localFriendCap = (si < m_fast->siteLocalFriendlyCap.size() ? m_fast->siteLocalFriendlyCap[si] : 0) +
            std::max<MilliFunds>(0, frontBoughtCap);
        return uncovEnemyCap > localFriendCap;
    }

    MilliFunds UnifiedProductionModel::evaluateGuardedIslandUnlockGain(
        int siteIdx, int tmplIdx, std::int32_t spawnTurn, std::int32_t firstFireTurn,
        std::span<const ClaimedEnemyCoverage> claimed, std::span<const double> coverage,
        std::span<const std::int32_t> baseClaims, std::vector<std::int32_t> * commitClaimsOut) const
    {
        (void)siteIdx;
        (void)tmplIdx;
        if (!m_fast || !m_fast->transportTablesReady || m_fast->guardedFerryEnemyList.empty() ||
            claimed.empty() || firstFireTurn >= UNIFIED_PROD_UNREACHABLE_TURNS)
            return 0;
        if (m_input.friendlyCapperCount <= 0 && !m_fast->anyOwnCapperFactory)
            return 0;
        const std::int32_t H = std::max<std::int32_t>(1, std::max(m_input.horizonTurns, m_ferryHorizon));
        if (firstFireTurn >= H)
            return 0;
        const std::int32_t capRate = std::max<std::int32_t>(1, m_fast->bestOwnCapperRate);
        const std::int32_t capTurns =
            std::max<std::int32_t>(1, (m_input.capturePointsToCapture + capRate - 1) / capRate);
        const auto ferryPropVal = [&](std::size_t pi, std::int32_t ownTurn, bool includeHq) -> MilliFunds {
            if (pi >= m_input.properties.size() || ownTurn >= H || m_input.properties[pi].blocked)
                return 0;
            const auto & prop = m_input.properties[pi];
            if (ownTurn >= 0 && m_fast->propFerryStreamHorizon == H)
            {
                const std::size_t idx = pi * static_cast<std::size_t>(H) + static_cast<std::size_t>(ownTurn);
                if (idx < m_fast->propFerryStreamByTurn.size())
                {
                    MilliFunds cached = m_fast->propFerryStreamByTurn[idx];
                    if (!includeHq && prop.hqEliminationValue > 0)
                        cached -= (prop.hqEliminationValue * static_cast<MilliFunds>(H - ownTurn)) / H;
                    return std::max<MilliFunds>(0, cached);
                }
            }
            MilliFunds total = scalePaybackToRelevanceHorizon(
                propertyIncomeSwingPerTurn(prop) * static_cast<MilliFunds>(H - ownTurn), H);
            if (prop.hqEliminationValue > 0 || prop.offensiveBonus > 0 || prop.defensiveBonus > 0 ||
                prop.powerChargeBonus > 0)
            {
                total += combatBonusCaptureValue(prop.tile, ownTurn, H);
                if (!includeHq && prop.hqEliminationValue > 0)
                    total -= (prop.hqEliminationValue * static_cast<MilliFunds>(H - ownTurn)) / H;
            }
            total += siteCaptureProductionSurplus(prop.tile, ownTurn, H);
            return std::max<MilliFunds>(0, total);
        };

        struct GuardedUnlockCand
        {
            std::size_t pi{0};
            std::int32_t readyTurn{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::int32_t baseClaim{0};
            bool includeHq{false};
            MilliFunds valueAtReady{0};
        };
        std::vector<GuardedUnlockCand> cands;
        for (std::size_t pi = 0; pi < m_input.properties.size(); ++pi)
        {
            if (pi >= m_fast->propIsGuardedFerry.size() || m_fast->propIsGuardedFerry[pi] == 0)
                continue;
            // Active enemy production islands spawn immediate counters; a lone ferried unit does not unlock them.
            if (pi < m_fast->propHasEnemyProdOnLand.size() && m_fast->propHasEnemyProdOnLand[pi] != 0)
                continue;
            const auto & guards = m_fast->propGuardEnemies[pi];
            if (guards.empty())
                continue;
            bool touchedGuard = false;
            std::int32_t maxGuardTurn = 0;
            double prevSum = 0.0;
            double afterSum = 0.0;
            for (const std::size_t g : guards)
            {
                const double baseC = (g < coverage.size() && coverage[g] > 0.0) ? coverage[g] : 0.0;
                double addC = 0.0;
                for (const auto & item : claimed)
                {
                    if (item.enemyIdx == g && item.frac > 0.0)
                    {
                        addC += item.frac;
                        const std::int32_t t = item.stopTurn < UNIFIED_PROD_UNREACHABLE_TURNS ? item.stopTurn : firstFireTurn;
                        if (t > maxGuardTurn)
                            maxGuardTurn = t;
                    }
                }
                if (addC > 0.0)
                    touchedGuard = true;
                prevSum += std::min(1.0, baseC);
                afterSum += std::min(1.0, baseC + addC);
            }
            if (!touchedGuard)
                continue;
            // Require full guard clearance so lethal surviving guards cannot be bypassed by fractional credit.
            const double guardCount = static_cast<double>(guards.size());
            if (afterSum < guardCount)
                continue;
            const std::int32_t guardClearTurn = maxGuardTurn > 0 ? maxGuardTurn : firstFireTurn;
            const std::int32_t capArrive = (pi < m_fast->minCapperFerryArrive.size() &&
                                            m_fast->minCapperFerryArrive[pi] < UNIFIED_PROD_UNREACHABLE_TURNS)
                ? (spawnTurn + m_fast->minCapperFerryArrive[pi])
                : guardClearTurn;
            const std::int32_t readyTurn = std::max(guardClearTurn + 1, capArrive);
            const std::int32_t unlockOwnTurn = readyTurn + capTurns;
            const std::int32_t baseClaim = pi < baseClaims.size() ? baseClaims[pi] : H;
            if (unlockOwnTurn >= H || unlockOwnTurn >= baseClaim)
                continue;
            bool hqBlockedAfter = false;
            if (m_input.properties[pi].hqEliminationValue > 0 && pi < m_fast->propHqGuardEnemies.size())
            {
                for (const std::size_t g : m_fast->propHqGuardEnemies[pi])
                {
                    const double baseC = (g < coverage.size() && coverage[g] > 0.0) ? coverage[g] : 0.0;
                    double addC = 0.0;
                    for (const auto & item : claimed)
                    {
                        if (item.enemyIdx == g && item.frac > 0.0)
                            addC += item.frac;
                    }
                    if (baseC + addC < 1.0)
                    {
                        hqBlockedAfter = true;
                        break;
                    }
                }
            }
            const MilliFunds valAtReady = std::max<MilliFunds>(
                0, ferryPropVal(pi, unlockOwnTurn, !hqBlockedAfter) - ferryPropVal(pi, baseClaim, !hqBlockedAfter));
            if (valAtReady <= 0)
                continue;
            cands.push_back({pi, readyTurn, baseClaim, !hqBlockedAfter, valAtReady});
        }
        if (cands.empty())
            return 0;
        // Conserve capper action economy: schedule unlocked captures sequentially on available capper calendars.
        std::ranges::sort(cands, [](const GuardedUnlockCand & a, const GuardedUnlockCand & b) {
            return std::tuple{-a.valueAtReady, a.readyTurn, a.pi} <
                std::tuple{-b.valueAtReady, b.readyTurn, b.pi};
        });
        int refCapperTmplIdx = -1;
        for (int ti = 0; ti < static_cast<int>(m_input.templates.size()); ++ti)
        {
            const auto & t = m_input.templates[static_cast<std::size_t>(ti)];
            if (t.canCapture && t.captureRate > 0 && t.movementPoints > 0)
            {
                refCapperTmplIdx = ti;
                break;
            }
        }
        const std::int32_t ferrySlotsCap = std::max<std::int32_t>(
            1, m_fast->totalWaitingLiveTransportSlots + (m_fast->anyTransportTemplate ? 1 : 0));
        const std::int32_t availCapCount = std::max<std::int32_t>(
            1, std::min<std::int32_t>(
                   m_input.friendlyCapperCount > 0 ? m_input.friendlyCapperCount : 1, ferrySlotsCap));
        struct CapCalendar
        {
            std::int32_t freeTurn{0};
            int lastProp{-1};
        };
        std::vector<CapCalendar> calendars(static_cast<std::size_t>(availCapCount));
        MilliFunds totalUnlock = 0;
        for (const auto & cand : cands)
        {
            int bestCal = -1;
            std::int32_t bestOwnTurn = H;
            for (std::size_t ci = 0; ci < calendars.size(); ++ci)
            {
                std::int32_t walkT = 0;
                if (calendars[ci].lastProp >= 0)
                {
                    if (refCapperTmplIdx >= 0)
                    {
                        const std::int32_t t = travelTurnsPropToProp(
                            calendars[ci].lastProp, static_cast<int>(cand.pi),
                            m_input.templates[static_cast<std::size_t>(refCapperTmplIdx)]);
                        walkT = t < UNIFIED_PROD_UNREACHABLE_TURNS ? std::max<std::int32_t>(1, t) : 1;
                    }
                    else
                    {
                        walkT = 1;
                    }
                }
                const std::int32_t startCap = std::max(cand.readyTurn, calendars[ci].freeTurn + walkT);
                const std::int32_t ownTurn = startCap + capTurns;
                if (ownTurn < bestOwnTurn)
                {
                    bestOwnTurn = ownTurn;
                    bestCal = static_cast<int>(ci);
                }
            }
            if (bestCal < 0 || bestOwnTurn >= H || bestOwnTurn >= cand.baseClaim)
                continue;
            const MilliFunds marginal = std::max<MilliFunds>(
                0, ferryPropVal(cand.pi, bestOwnTurn, cand.includeHq) -
                       ferryPropVal(cand.pi, cand.baseClaim, cand.includeHq));
            if (marginal <= 0)
                continue;
            totalUnlock += marginal;
            calendars[static_cast<std::size_t>(bestCal)].freeTurn = bestOwnTurn;
            calendars[static_cast<std::size_t>(bestCal)].lastProp = static_cast<int>(cand.pi);
            if (commitClaimsOut != nullptr && cand.pi < commitClaimsOut->size() &&
                bestOwnTurn < (*commitClaimsOut)[cand.pi])
            {
                (*commitClaimsOut)[cand.pi] = bestOwnTurn;
            }
        }
        return totalUnlock;
    }

    MilliFunds UnifiedProductionModel::evaluateCapperGain(int siteIdx, int tmplIdx, std::int32_t spawnTurn, bool hasCombatPresence,
                              std::int32_t friendlyCapperCount,
                              std::vector<std::int32_t> & claims,
                              bool hasDirectArmor,
                              std::span<const double> coverage,
                              std::int32_t boughtCapperTransportSlots,
                              const DynamicBitMask & usedLiveCapperTrSlotMask,
                              int * usedLiveTrSlotOut,
                              bool * usedBoughtTrOut) const
    {
        if (usedLiveTrSlotOut != nullptr)
            *usedLiveTrSlotOut = -1;
        if (usedBoughtTrOut != nullptr)
            *usedBoughtTrOut = false;
        (void)friendlyCapperCount;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        const std::int32_t effCapMp = templateMovePointsFor(tmplIdx, spawnTurn);
        if (!tmpl.canCapture || tmpl.captureRate <= 0 || effCapMp <= 0 || m_input.properties.empty())
            return 0;
        ProductionUnitTemplate futCapTmpl;
        const ProductionUnitTemplate & moveTmpl = (effCapMp != tmpl.movementPoints)
            ? (futCapTmpl = tmpl, futCapTmpl.movementPoints = effCapMp, futCapTmpl)
            : tmpl;
        const std::size_t bKey = static_cast<std::size_t>(siteIdx) * m_input.templates.size() +
                                 static_cast<std::size_t>(tmplIdx);
        const auto firstFreeLiveSlot = [&](std::uint16_t slotStart, std::uint16_t slotCount) -> int {
            for (std::uint16_t k = 0; k < slotCount; ++k)
            {
                const std::size_t bit = static_cast<std::size_t>(slotStart) + static_cast<std::size_t>(k);
                if (!usedLiveCapperTrSlotMask.test(bit))
                    return static_cast<int>(bit);
            }
            return -1;
        };
        bool checkLiveTransport = false;
        if (m_fast && m_fast->transportTablesReady &&
            bKey < m_fast->waitingTransportBySiteCapTmpl.size() &&
            !m_fast->waitingTransportBySiteCapTmpl[bKey].empty())
        {
            for (const auto & leg : m_fast->waitingTransportBySiteCapTmpl[bKey])
            {
                if (firstFreeLiveSlot(leg.slotStart, leg.slotCount) >= 0)
                {
                    checkLiveTransport = true;
                    break;
                }
            }
        }
        const bool checkBoughtTransport = spawnTurn == 0 && m_fast && m_fast->transportTablesReady &&
            boughtCapperTransportSlots > 0 &&
            bKey < m_fast->boughtTransportBySiteCapTmpl.size() &&
            !m_fast->boughtTransportBySiteCapTmpl[bKey].empty();
        const bool checkWaitingTransport = checkLiveTransport || checkBoughtTransport;
        std::vector<std::int32_t> origClaims;
        if (checkWaitingTransport)
            origClaims = claims;
        const std::int32_t horizon = m_input.horizonTurns;
        const std::int32_t capTurns =
            (m_input.capturePointsToCapture + tmpl.captureRate - 1) / tmpl.captureRate;

        std::int32_t curTurn = spawnTurn + 1;
        int curProp = -1;
        MilliFunds totalGain = 0;
        while (curTurn < horizon - 1)
        {
            int bestProp = -1;
            std::int32_t bestOwnTurn = horizon;
            MilliFunds bestGain = 0;
            const auto evalProp = [&](int p) {
                const auto & prop = m_input.properties[static_cast<std::size_t>(p)];
                if (prop.blocked || p == curProp ||
                    !(prop.owner == OwnerSign::Neutral || (hasCombatPresence && prop.owner == OwnerSign::Enemy)))
                    return;
                const std::int32_t moveTurns = curProp < 0
                    ? travelTurnsSiteToProp(siteIdx, p, moveTmpl)
                    : travelTurnsPropToProp(curProp, p, moveTmpl);
                if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                    return;
                const bool enemyDefendsProp = (m_fast && static_cast<std::size_t>(p) < m_fast->enemyDefendsProp.size())
                    ? (m_fast->enemyDefendsProp[static_cast<std::size_t>(p)] != 0)
                    : (prop.owner == OwnerSign::Enemy && [&]() {
                          for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                          {
                              const auto & e = m_input.enemies[ei];
                              if (e.hp <= 0.0 || e.isProjected || e.tile == INVALID_TILE)
                                  continue;
                              if (e.tile == prop.tile)
                                  return true;
                              if (!e.canCapture && e.replacementCost > 0 && enemyAttackTurnsToTile(ei, prop.tile) <= 1)
                                  return true;
                          }
                          return false;
                      }());
                // An unescorted capper struck on a contested neutral city loses HP and needs an extra turn to reach 20 CP.
                const bool enemyContestsNeutral = !hasDirectArmor &&
                    ((m_fast && static_cast<std::size_t>(p) < m_fast->enemyContestsNeutralProp.size())
                         ? (m_fast->enemyContestsNeutralProp[static_cast<std::size_t>(p)] != 0)
                         : (prop.owner == OwnerSign::Neutral && [&]() {
                               for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                               {
                                   const auto & e = m_input.enemies[ei];
                                   if (e.hp <= 0.0 || e.isProjected || e.tile == INVALID_TILE)
                                       continue;
                                   if (e.tile == prop.tile || enemyAttackTurnsToTile(ei, prop.tile) <= 1)
                                       return true;
                               }
                               return false;
                           }()));
                const std::int32_t clearTurns = (enemyDefendsProp || enemyContestsNeutral) ? 1 : 0;
                const std::int32_t arrivalTurn = curTurn + std::max<std::int32_t>(1, moveTurns) - 1 + clearTurns;
                if (prop.owner == OwnerSign::Neutral && prop.enemyCapperTurn < UNIFIED_PROD_UNREACHABLE_TURNS &&
                    prop.enemyCapperTurn + 1 < arrivalTurn)
                {
                    return;
                }
                const std::int32_t finishTurn = arrivalTurn + capTurns - 1;
                const std::int32_t ownTurn = finishTurn + 1;
                if (ownTurn >= claims[static_cast<std::size_t>(p)] || ownTurn >= horizon)
                    return;
                // Stop trickling doomed cappers onto properties where an uncovered enemy combat surplus can kill them before capture completes.
                if (m_fast && !m_fast->enemyLocalEnemyCap.empty() &&
                    (!m_input.friendlyCombatUnits.empty() || !m_input.friendlyPassengers.empty()))
                {
                    for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                    {
                        const auto & e = m_input.enemies[ei];
                        if (e.hp <= 0.0 || e.isProjected || e.canCapture || e.replacementCost <= 0)
                            continue;
                        if (m_fast->enemyLocalEnemyCap[ei] <= m_fast->enemyLocalFriendlyCap[ei])
                            continue;
                        const double cov = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
                        const double rem = enemyRemainingShare(e, cov);
                        if (rem <= 0.0)
                            continue;
                        const double eStrike = (ei < tmpl.enemyFirstStrikeVsMe.size() && enemyCanStrikeTemplate(tmpl, ei, e))
                            ? tmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                        if (eStrike * (e.hp * rem / UNIFIED_PROD_FULL_HP) >= UNIFIED_PROD_PERCENT_SCALE &&
                            (e.tile == prop.tile || enemyAttackTurnsToTile(ei, prop.tile) <= finishTurn))
                        {
                            return;
                        }
                    }
                }
                const bool hqBlocked = isPropHqBlocked(static_cast<std::size_t>(p), coverage);
                const auto streamFor = [&](std::int32_t t) -> MilliFunds {
                    MilliFunds v = propertyStreamValue(prop, t);
                    if (hqBlocked && prop.hqEliminationValue > 0 && t < horizon)
                        v -= (prop.hqEliminationValue * static_cast<MilliFunds>(horizon - t)) / std::max<std::int32_t>(1, horizon);
                    return std::max<MilliFunds>(0, v);
                };
                const MilliFunds afterVal = streamFor(ownTurn);
                const MilliFunds beforeVal = streamFor(claims[static_cast<std::size_t>(p)]);
                const MilliFunds gain = afterVal - beforeVal;
                if (gain > bestGain || (gain == bestGain && gain > 0 && ownTurn < bestOwnTurn))
                {
                    bestGain = gain;
                    bestProp = p;
                    bestOwnTurn = ownTurn;
                }
            };
            if (m_fast)
            {
                for (const int p : m_fast->activeCapperProps)
                    evalProp(p);
            }
            else
            {
                for (int p = 0; p < static_cast<int>(m_input.properties.size()); ++p)
                    evalProp(p);
            }
            if (bestProp < 0 || bestGain <= 0)
                break;
            totalGain += bestGain;
            claims[static_cast<std::size_t>(bestProp)] = bestOwnTurn;
            curProp = bestProp;
            curTurn = bestOwnTurn;
        }
        // If an unfilled live friendly transport is waiting, compare walking against boarding it to unlock outer islands.
        if (checkWaitingTransport)
        {
            const std::int32_t ferryH = std::max(horizon, m_ferryHorizon);
            const auto boardPropVal = [&](std::size_t pi, std::int32_t ownT) -> MilliFunds {
                if (pi >= m_input.properties.size() || ownT >= ferryH || m_input.properties[pi].blocked)
                    return 0;
                const auto & pr = m_input.properties[pi];
                const bool includeHq = !isPropHqBlocked(pi, coverage);
                if (ownT >= 0 && m_fast->propFerryStreamHorizon == ferryH)
                {
                    const std::size_t idx = pi * static_cast<std::size_t>(ferryH) + static_cast<std::size_t>(ownT);
                    if (idx < m_fast->propFerryStreamByTurn.size())
                    {
                        MilliFunds cached = m_fast->propFerryStreamByTurn[idx];
                        if (!includeHq && pr.hqEliminationValue > 0)
                            cached -= (pr.hqEliminationValue * static_cast<MilliFunds>(ferryH - ownT)) / ferryH;
                        return std::max<MilliFunds>(0, cached);
                    }
                }
                MilliFunds v = scalePaybackToRelevanceHorizon(
                    propertyIncomeSwingPerTurn(pr) * static_cast<MilliFunds>(ferryH - ownT), ferryH);
                if (pr.hqEliminationValue > 0 || pr.offensiveBonus > 0 || pr.defensiveBonus > 0 ||
                    pr.powerChargeBonus > 0)
                {
                    v += combatBonusCaptureValue(pr.tile, ownT, ferryH);
                    if (!includeHq && pr.hqEliminationValue > 0)
                        v -= (pr.hqEliminationValue * static_cast<MilliFunds>(ferryH - ownT)) / ferryH;
                }
                v += siteCaptureProductionSurplus(pr.tile, ownT, ferryH);
                return std::max<MilliFunds>(0, v);
            };
            int bestStartP = -1;
            std::int32_t bestStartOwn = ferryH;
            MilliFunds bestStartGain = 0;
            int bestStartLiveSlot = -1;
            bool bestStartIsBought = false;
            const auto considerBoardLegs = [&](const std::vector<FastCache::WaitingTransportBoardingLeg> & legs, bool isBought) {
                for (const auto & leg : legs)
                {
                    int chosenSlot = -1;
                    if (!isBought)
                    {
                        chosenSlot = firstFreeLiveSlot(leg.slotStart, leg.slotCount);
                        if (chosenSlot < 0)
                            continue;
                    }
                    const std::size_t pi = static_cast<std::size_t>(leg.propIdx);
                    if (pi >= m_input.properties.size() || pi >= origClaims.size() || m_input.properties[pi].blocked ||
                        isPropGuardedUncovered(pi, coverage))
                        continue;
                    const auto & pr = m_input.properties[pi];
                    const std::int32_t arriveT = spawnTurn + leg.arriveTurns;
                    if (pr.owner == OwnerSign::Neutral && pr.enemyCapperTurn < UNIFIED_PROD_UNREACHABLE_TURNS &&
                        pr.enemyCapperTurn + 1 < arriveT)
                    {
                        continue;
                    }
                    const std::int32_t ownT = arriveT + capTurns;
                    if (ownT >= ferryH || ownT >= origClaims[pi])
                        continue;
                    const MilliFunds g = std::max<MilliFunds>(0, boardPropVal(pi, ownT) - boardPropVal(pi, origClaims[pi]));
                    if (g > bestStartGain || (g == bestStartGain && g > 0 && ownT < bestStartOwn))
                    {
                        bestStartGain = g;
                        bestStartP = leg.propIdx;
                        bestStartOwn = ownT;
                        bestStartLiveSlot = chosenSlot;
                        bestStartIsBought = isBought;
                    }
                }
            };
            if (checkLiveTransport)
                considerBoardLegs(m_fast->waitingTransportBySiteCapTmpl[bKey], false);
            if (checkBoughtTransport)
                considerBoardLegs(m_fast->boughtTransportBySiteCapTmpl[bKey], true);
            if (bestStartP >= 0 && bestStartGain > 0)
            {
                std::vector<std::int32_t> ferryClaims = origClaims;
                MilliFunds ferryGain = bestStartGain;
                ferryClaims[static_cast<std::size_t>(bestStartP)] = bestStartOwn;
                std::int32_t fCurT = bestStartOwn;
                int fCurP = bestStartP;
                if (tmpl.gridId >= 0 &&
                    static_cast<std::size_t>(tmpl.gridId) < m_fast->sc->propToPropByGrid.size() &&
                    !m_fast->sc->propToPropByGrid[static_cast<std::size_t>(tmpl.gridId)].empty())
                {
                    const auto & p2p = m_fast->sc->propToPropByGrid[static_cast<std::size_t>(tmpl.gridId)];
                    while (fCurT < ferryH)
                    {
                        int nextP = -1;
                        std::int32_t nextOwn = ferryH;
                        MilliFunds nextGain = 0;
                        for (std::size_t pi = 0; pi < m_input.properties.size() && pi < ferryClaims.size(); ++pi)
                        {
                            const auto & pr = m_input.properties[pi];
                            if (pr.blocked || isPropGuardedUncovered(pi, coverage)) continue;
                            const std::int32_t c = p2p[static_cast<std::size_t>(fCurP)][pi];
                            if (c >= std::numeric_limits<std::int32_t>::max()) continue;
                            const std::size_t pCell =
                                static_cast<std::size_t>(pr.tile.y) * static_cast<std::size_t>(m_input.width) +
                                static_cast<std::size_t>(pr.tile.x);
                            const std::int32_t mt = exactMoveTurns(
                                tmpl.gridId, m_input.properties[static_cast<std::size_t>(fCurP)].tile,
                                pCell, tmpl.movementPoints);
                            if (mt >= UNIFIED_PROD_UNREACHABLE_TURNS) continue;
                            const std::int32_t wt = std::max<std::int32_t>(0, mt - 1);
                            const std::int32_t arrT = fCurT + wt;
                            if (pr.owner == OwnerSign::Neutral && pr.enemyCapperTurn < UNIFIED_PROD_UNREACHABLE_TURNS &&
                                pr.enemyCapperTurn + 1 < arrT)
                            {
                                continue;
                            }
                            const std::int32_t ownT = arrT + capTurns;
                            if (ownT >= ferryH || ownT >= ferryClaims[pi]) continue;
                            const MilliFunds g = std::max<MilliFunds>(
                                0, boardPropVal(pi, ownT) - boardPropVal(pi, ferryClaims[pi]));
                            if (g > nextGain)
                            {
                                nextGain = g;
                                nextP = static_cast<int>(pi);
                                nextOwn = ownT;
                            }
                        }
                        if (nextP < 0 || nextGain <= 0) break;
                        ferryGain += nextGain;
                        ferryClaims[static_cast<std::size_t>(nextP)] = nextOwn;
                        fCurT = nextOwn;
                        fCurP = nextP;
                    }
                }
                if (ferryGain > totalGain)
                {
                    totalGain = ferryGain;
                    claims = std::move(ferryClaims);
                    if (usedLiveTrSlotOut != nullptr)
                        *usedLiveTrSlotOut = bestStartLiveSlot;
                    if (usedBoughtTrOut != nullptr)
                        *usedBoughtTrOut = bestStartIsBought;
                }
            }
        }
        return totalGain;
    }

    MilliFunds UnifiedProductionModel::evaluateScreenGain(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                              MilliFunds friendlyDirectCapital, std::int32_t friendlyDirectVehicles,
                              std::int32_t friendlyIndirectCount,
                              std::int32_t friendlyScreenBodies,
                              std::span<const double> coverage) const
    {
        const bool profOn = m_fast && m_fast->prof.enabled;
        FastCache::ScopedTimer scrTimer(profOn, m_fast ? &m_fast->prof.scrNs : nullptr);
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        if (!tmpl.canMoveAndFire || tmpl.movementPoints <= 0 || tmpl.cost <= 0)
            return 0;
        MilliFunds minDirectVehicleCost = (m_fast && static_cast<std::size_t>(siteIdx) < m_fast->siteMinDirectVehicleCost.size())
            ? m_fast->siteMinDirectVehicleCost[static_cast<std::size_t>(siteIdx)] : 0;
        if (!m_fast)
        {
            for (const int ti : m_input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices)
            {
                if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                    continue;
                const auto & t = m_input.templates[static_cast<std::size_t>(ti)];
                if (t.hasWeapons && t.canMoveAndFire && !t.canCapture && !t.bypassesGroundDefense && t.cost > 0 &&
                    (minDirectVehicleCost == 0 || t.cost < minDirectVehicleCost))
                {
                    minDirectVehicleCost = t.cost;
                }
            }
        }
        const bool incomingArmor = (friendlyDirectVehicles <= 0 && spawnTurn == 0 &&
                                    minDirectVehicleCost > 0 && m_input.currentFunds >= minDirectVehicleCost);
        if (friendlyDirectVehicles <= 0 && !incomingArmor)
            return 0;
        const MilliFunds curPerUnitCap = friendlyDirectVehicles > 0
            ? std::max<MilliFunds>(1, friendlyDirectCapital / friendlyDirectVehicles)
            : minDirectVehicleCost;
        // Keep Wave-0 and Wave-1 screen anchors time-consistent so delaying an Infantry to Wave 1 never invents extra screen value.
        const MilliFunds basePerUnitCap = (m_input.friendlyDirectCapital > 0 && effectiveDirectVehicles() > 0)
            ? std::max<MilliFunds>(1, m_input.friendlyDirectCapital / effectiveDirectVehicles())
            : minDirectVehicleCost;
        const MilliFunds perCombatUnitCap = (spawnTurn > 0 && basePerUnitCap > 0)
            ? std::min(curPerUnitCap, std::max(basePerUnitCap, minDirectVehicleCost))
            : curPerUnitCap;
        const MilliFunds effDirectCapital = friendlyDirectCapital > 0 ? friendlyDirectCapital : minDirectVehicleCost;
        if (tmpl.cost * 2 > effDirectCapital)
            return 0;

        std::int32_t groundEnemyStrikers =
            (m_fast && static_cast<std::size_t>(tmplIdx) < m_fast->groundEnemyStrikersByTmpl.size())
            ? m_fast->groundEnemyStrikersByTmpl[static_cast<std::size_t>(tmplIdx)] : 0;
        if (!m_fast)
        {
            for (const auto & enemy : m_input.enemies)
            {
                if (enemy.hp > 0.0 && enemy.canMoveAndFire && !enemy.bypassesGroundScreen &&
                    !(enemy.canCapture && enemy.replacementCost <= tmpl.cost) && enemy.spawnDelayTurns <= 0)
                {
                    ++groundEnemyStrikers;
                }
            }
        }
        if (groundEnemyStrikers <= 0)
            return 0;
        const std::int32_t horizon = std::max<std::int32_t>(1, m_input.horizonTurns);
        // Cap Wave-1 screen demand to Wave-0 baseline so delaying a screen to Wave 1 never invents extra screenGain.
        const std::int32_t effScreenDirect = spawnTurn > 0
            ? std::min(friendlyDirectVehicles, effectiveDirectVehicles())
            : friendlyDirectVehicles;
        const std::int32_t effScreenIndirect = spawnTurn > 0
            ? std::min(friendlyIndirectCount, m_input.friendlyIndirectCount)
            : friendlyIndirectCount;
        const std::int32_t rawNeeded = std::min(groundEnemyStrikers, effScreenDirect + effScreenIndirect);
        const std::int32_t neededScreens = m_totalFrontDirectSlots > 0
            ? std::min(rawNeeded, m_totalFrontDirectSlots)
            : rawNeeded;
        if (neededScreens <= 0)
            return 0;
        if (friendlyScreenBodies >= neededScreens && tmpl.cost * 2 > perCombatUnitCap)
            return 0;
        const std::int32_t queueRank = friendlyScreenBodies / neededScreens;
        const std::int32_t screenDenom = friendlyScreenBodies < neededScreens
            ? 1 : (2 + (friendlyScreenBodies - neededScreens));
        ScreenCacheKeyView screenView;
        if (m_fast)
        {
            auto & covBits = m_fast->scratchScreenCovBits;
            covBits.resize(m_fast->liveGroundMobileEnemies.size());
            for (std::size_t i = 0; i < m_fast->liveGroundMobileEnemies.size(); ++i)
            {
                const std::size_t ei = m_fast->liveGroundMobileEnemies[i];
                const double c = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
                covBits[i] = std::bit_cast<std::uint64_t>(c);
            }
            screenView = ScreenCacheKeyView{
                siteIdx, tmplIdx, spawnTurn, perCombatUnitCap, neededScreens, friendlyScreenBodies, covBits};
            if (const auto it = m_fast->screenCache.find(screenView); it != m_fast->screenCache.end())
            {
                if (profOn)
                    ++m_fast->prof.scrHit;
                return it->second;
            }
            if (profOn)
                ++m_fast->prof.scrMiss;
        }

        std::vector<MilliFunds> surpluses;
        const std::size_t enemyCount = m_input.enemies.size();
        const std::size_t siteTmplBase = (static_cast<std::size_t>(siteIdx) * m_input.templates.size() +
                                          static_cast<std::size_t>(tmplIdx)) * enemyCount;
        const TilePoint siteTile = m_input.sites[static_cast<std::size_t>(siteIdx)].tile;
        const auto evalEnemyScreen = [&](std::size_t ei) {
            const auto & enemy = m_input.enemies[ei];
            if (enemy.canCapture && enemy.replacementCost <= tmpl.cost)
                return;
            const double cov = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
            const double effEnemyShare = (enemy.hp / UNIFIED_PROD_FULL_HP) * enemyRemainingShare(enemy, cov);
            if (effEnemyShare <= 0.0)
                return;
            if (m_fast && ei < m_fast->enemyLocalEnemyCap.size() &&
                (!m_input.friendlyCombatUnits.empty() || !m_input.friendlyPassengers.empty()))
            {
                const MilliFunds fLoc = m_fast->enemyLocalFriendlyCap[ei];
                const MilliFunds eLoc = m_fast->enemyLocalEnemyCap[ei];
                const MilliFunds fReachable = ei < m_fast->enemyReachableFriendlyCap.size()
                    ? m_fast->enemyReachableFriendlyCap[ei] : fLoc;
                const std::size_t uSite = static_cast<std::size_t>(siteIdx);
                const MilliFunds siteLocalCap = (siteIdx >= 0 && uSite < m_fast->siteLocalFriendlyCap.size())
                    ? m_fast->siteLocalFriendlyCap[uSite] : fLoc;
                const MilliFunds siteWaveMass = (siteIdx >= 0 && uSite < m_fast->siteCompWave0MassCap.size())
                    ? m_fast->siteCompWave0MassCap[uSite] : 0;
                const MilliFunds fFront = std::max(fLoc, std::min(fReachable, siteLocalCap));
                const bool imminentSiteOverrun = (siteIdx >= 0 && uSite < m_fast->siteOverrunTurn.size() &&
                                                  m_fast->siteOverrunTurn[uSite] <= spawnTurn + 1);
                // Do not credit a screen on a disconnected/doomed front with no reachable friendly force or an overwhelming local enemy swarm.
                if ((fFront <= 0 && !incomingArmor) || (imminentSiteOverrun && fLoc <= 0))
                    return;
                if (eLoc > fFront + siteWaveMass + perCombatUnitCap + tmpl.cost)
                    return;
            }
            const std::int32_t mt = (m_fast && siteTmplBase + ei < m_fast->sc->siteToEnemyMoveTurns.size())
                ? m_fast->sc->siteToEnemyMoveTurns[siteTmplBase + ei]
                : moveTurnsSiteToEnemy(siteIdx, tmpl, ei);
            if (mt >= UNIFIED_PROD_UNREACHABLE_TURNS)
                return;
            // Mobile enemy strikers advance toward us while our screen advances toward them: meet at exact harmonic collision turn.
            const std::int32_t eTurns = enemyAttackTurnsToTile(ei, siteTile);
            const std::int32_t interceptTurns =
                (eTurns > 0 && eTurns < UNIFIED_PROD_UNREACHABLE_TURNS && mt > 0)
                ? std::max<std::int32_t>(1, (mt * eTurns + mt + eTurns - 1) / (mt + eTurns))
                : mt;
            const std::int32_t arriveTurn = spawnTurn + 1 + interceptTurns + queueRank;
            if (arriveTurn >= horizon)
                return;

            MilliFunds protectedThreat = ei < m_enemyPerTurnThreat.size() ? m_enemyPerTurnThreat[ei] : 0;
            if (m_fast && static_cast<std::size_t>(siteIdx) * enemyCount + ei < m_fast->screenThreatBySiteEnemy.size())
            {
                for (const auto & step : m_fast->screenThreatBySiteEnemy[static_cast<std::size_t>(siteIdx) * enemyCount + ei])
                {
                    if (step.cost > perCombatUnitCap)
                        break;
                    protectedThreat = step.threat;
                }
            }
            else
            {
                ProductionEnemyUnit fullEnemy = enemy;
                fullEnemy.hp = UNIFIED_PROD_FULL_HP;
                for (const int pti : m_input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices)
                {
                    if (pti < 0 || pti >= static_cast<int>(m_input.templates.size()))
                        continue;
                    const auto & pTmpl = m_input.templates[static_cast<std::size_t>(pti)];
                    if (pTmpl.canCapture || !pTmpl.hasWeapons || pTmpl.cost > perCombatUnitCap)
                        continue;
                    if (!pTmpl.canMoveAndFire && m_input.friendlyIndirectCount <= 0)
                        continue;
                    const double eStrikeP = (ei < pTmpl.enemyFirstStrikeVsMe.size() && enemyCanStrikeTemplate(pTmpl, ei, enemy))
                        ? pTmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                    const double cDmgP = ei < pTmpl.counterDamageWhenStruck.size()
                        ? pTmpl.counterDamageWhenStruck[ei] : 0.0;
                    const double exchangeLoss = modelEnemyFirstStrikeNetThreat(pTmpl, fullEnemy, eStrikeP, cDmgP);
                    const double pDealtHp = eStrikeP > 0.0
                        ? std::min(UNIFIED_PROD_FULL_HP,
                                   (eStrikeP * modelUnitDefenseFactor(pTmpl, 0, UNIFIED_PROD_FULL_HP)) /
                                       UNIFIED_PROD_HP_PERCENT_PER_STEP)
                        : 0.0;
                    const double pAtk = ei < pTmpl.baseDamageVsEnemy.size() ? pTmpl.baseDamageVsEnemy[ei] : 0.0;
                    const double pRet = ei < pTmpl.returnDamageFromEnemy.size() ? pTmpl.returnDamageFromEnemy[ei] : 0.0;
                    const double lostFirstStrikeSwing = pDealtHp > 0.0
                        ? (pDealtHp / UNIFIED_PROD_FULL_HP) * modelFirstStrikeNetTrade(pTmpl, fullEnemy, pAtk, pRet)
                        : 0.0;
                    const MilliFunds t = static_cast<MilliFunds>(std::llround(exchangeLoss + lostFirstStrikeSwing));
                    protectedThreat = std::max(protectedThreat, t);
                }
            }
            const double eStrikeMe = (ei < tmpl.enemyFirstStrikeVsMe.size() && enemyCanStrikeTemplate(tmpl, ei, enemy))
                ? tmpl.enemyFirstStrikeVsMe[ei] : 0.0;
            const double dealtMe = std::min(
                UNIFIED_PROD_FULL_HP,
                (eStrikeMe * effEnemyShare * modelUnitDefenseFactor(tmpl, 0, UNIFIED_PROD_FULL_HP)) /
                    UNIFIED_PROD_HP_PERCENT_PER_STEP);
            const MilliFunds screenUnitCost = templateCostFor(siteIdx, tmplIdx, spawnTurn);
            const MilliFunds screenBodyCost = static_cast<MilliFunds>(std::llround(
                (static_cast<double>(screenUnitCost) * dealtMe) / UNIFIED_PROD_FULL_HP));
            const double remFrac = static_cast<double>(horizon - arriveTurn) / static_cast<double>(horizon);
            const MilliFunds marginalBenefit = static_cast<MilliFunds>(std::llround(
                ((static_cast<double>(protectedThreat) * effEnemyShare) / static_cast<double>(screenDenom)) * remFrac));
            if (marginalBenefit > screenBodyCost)
                surpluses.push_back(marginalBenefit - screenBodyCost);
        };
        if (m_fast)
        {
            surpluses.reserve(m_fast->liveGroundMobileEnemies.size());
            for (const std::size_t ei : m_fast->liveGroundMobileEnemies)
                evalEnemyScreen(ei);
        }
        else
        {
            for (std::size_t ei = 0; ei < enemyCount; ++ei)
            {
                const auto & enemy = m_input.enemies[ei];
                if (enemy.hp <= 0.0 || !enemy.canMoveAndFire || enemy.bypassesGroundScreen || enemy.spawnDelayTurns > 0)
                    continue;
                evalEnemyScreen(ei);
            }
        }
        MilliFunds bestShieldSurplus = 0;
        if (!surpluses.empty())
        {
            std::ranges::sort(surpluses, std::greater<>{});
            const std::size_t rankIdx = static_cast<std::size_t>(friendlyScreenBodies % neededScreens);
            if (rankIdx < surpluses.size())
                bestShieldSurplus = surpluses[rankIdx];
        }
        if (m_fast)
        {
            ScreenCacheKey key;
            key.siteIdx = screenView.siteIdx;
            key.tmplIdx = screenView.tmplIdx;
            key.spawnTurn = screenView.spawnTurn;
            key.perCombatUnitCap = screenView.perCombatUnitCap;
            key.neededScreens = screenView.neededScreens;
            key.friendlyScreenBodies = screenView.friendlyScreenBodies;
            key.covSpan = appendToArena(m_fast->screenCovArena, screenView.covBits);
            m_fast->screenCache.emplace(key, bestShieldSurplus);
        }
        return bestShieldSurplus;
    }

    MilliFunds UnifiedProductionModel::evaluateTransportGain(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                                                             std::int32_t friendlyCapperCount,
                                                             std::vector<std::int32_t> & claims,
                                                             std::span<const double> coverage,
                                                             std::int32_t combatTransportSlots,
                                                             SmallClaimedCoverage * claimedOut,
                                                             std::int32_t boughtTotalCapperTransportSlots) const
    {
        if (claimedOut != nullptr)
            claimedOut->clear();
        if (!m_fast || !m_fast->transportTablesReady || siteIdx < 0 || tmplIdx < 0 ||
            static_cast<std::size_t>(siteIdx) >= m_input.sites.size() ||
            static_cast<std::size_t>(tmplIdx) >= m_input.templates.size())
            return 0;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        if (!tmpl.isTransporter || tmpl.loadingPlace <= 0 || tmpl.movementPoints <= 0)
            return 0;
        const std::size_t keyIdx =
            static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
        if (keyIdx >= m_fast->transportBySiteTmpl.size())
            return 0;
        const auto & tsd = m_fast->transportBySiteTmpl[keyIdx];
        const MilliFunds transportCost = templateCostFor(siteIdx, tmplIdx, spawnTurn);
        // A transport destroyed on intercept before Wave 1 unloads yields zero continuation value.
        if (transportCost > 0 && tsd.maxInterceptLoss >= transportCost)
            return 0;
        const std::int32_t H = std::max<std::int32_t>(1, m_ferryHorizon);
        if (spawnTurn >= H - 1)
            return 0;

        const auto ferryPropVal = [&](std::size_t pi, std::int32_t ownTurn, std::span<const double> simCov) -> MilliFunds {
            if (pi >= m_input.properties.size() || ownTurn >= H)
                return 0;
            const auto & prop = m_input.properties[pi];
            if (prop.blocked)
                return 0;
            const bool includeHq = !isPropHqBlocked(pi, simCov);
            if (ownTurn >= 0 && m_fast->propFerryStreamHorizon == H)
            {
                const std::size_t idx = pi * static_cast<std::size_t>(H) + static_cast<std::size_t>(ownTurn);
                if (idx < m_fast->propFerryStreamByTurn.size())
                {
                    MilliFunds cached = m_fast->propFerryStreamByTurn[idx];
                    if (!includeHq && prop.hqEliminationValue > 0)
                        cached -= (prop.hqEliminationValue * static_cast<MilliFunds>(H - ownTurn)) / H;
                    return std::max<MilliFunds>(0, cached);
                }
            }
            const MilliFunds rawIncome = propertyIncomeSwingPerTurn(prop) * static_cast<MilliFunds>(H - ownTurn);
            MilliFunds total = scalePaybackToRelevanceHorizon(rawIncome, H);
            if (prop.hqEliminationValue > 0 || prop.offensiveBonus > 0 || prop.defensiveBonus > 0 ||
                prop.powerChargeBonus > 0)
            {
                total += combatBonusCaptureValue(prop.tile, ownTurn, H);
                if (!includeHq && prop.hqEliminationValue > 0)
                    total -= (prop.hqEliminationValue * static_cast<MilliFunds>(H - ownTurn)) / H;
            }
            total += siteCaptureProductionSurplus(prop.tile, ownTurn, H);
            return std::max<MilliFunds>(0, total);
        };

        // Same-landmass counterfactual: prefer actual multi-capper live claims when populated over independent single-walker floors.
        bool hasPrecomputedLiveClaims = false;
        for (const auto & prop : m_input.properties)
        {
            if (!prop.blocked && prop.claimedTurn < m_input.horizonTurns)
            {
                hasPrecomputedLiveClaims = true;
                break;
            }
        }
        std::vector<std::int32_t> walkFloor(claims.size(), H);
        for (std::size_t pi = 0; pi < claims.size() && pi < m_input.properties.size(); ++pi)
        {
            std::int32_t wf = claims[pi];
            if (!hasPrecomputedLiveClaims && pi < m_fast->liveCapperWalkFloor.size())
                wf = std::min(wf, m_fast->liveCapperWalkFloor[pi]);
            else if (wf >= m_input.horizonTurns && pi < m_fast->liveCapperWalkFloor.size() &&
                     m_fast->liveCapperWalkFloor[pi] < H)
            {
                wf = std::min(wf, std::max(m_input.horizonTurns, m_fast->liveCapperWalkFloor[pi]));
            }
            if (pi < m_fast->ownSiteCapperWalkFloorBase.size() &&
                m_fast->ownSiteCapperWalkFloorBase[pi] < UNIFIED_PROD_UNREACHABLE_TURNS)
            {
                wf = std::min(wf, spawnTurn + m_fast->ownSiteCapperWalkFloorBase[pi]);
            }
            walkFloor[pi] = wf;
        }

        const auto runCapperFerry = [&](std::int32_t capSlots, std::span<const double> simCov,
                                        std::vector<std::int32_t> & simClaims,
                                        std::int32_t startDelay = 0) -> MilliFunds {
            if (tsd.capperLegs.empty() || capSlots <= 0)
                return 0;
            MilliFunds gain = 0;
            std::int32_t waveDelay = spawnTurn + startDelay;
            for (int wave = 0; wave < 2; ++wave)
            {
                std::int32_t maxRoundTrip = 0;
                bool anyWaveGain = false;
                for (std::int32_t sIdx = 0; sIdx < capSlots; ++sIdx)
                {
                    int bestLegIdx = -1;
                    MilliFunds bestMarginal = 0;
                    std::int32_t bestOwnTurn = H;
                    for (std::size_t li = 0; li < tsd.capperLegs.size(); ++li)
                    {
                        const auto & leg = tsd.capperLegs[li];
                        const std::size_t pi = static_cast<std::size_t>(leg.propIdx);
                        if (pi >= m_input.properties.size() || pi >= simClaims.size() ||
                            isPropGuardedUncovered(pi, simCov))
                        {
                            continue;
                        }
                        const std::int32_t capTurns = std::max<std::int32_t>(
                            1, (m_input.capturePointsToCapture + leg.capperRate - 1) / leg.capperRate);
                        const std::int32_t ownTurn = waveDelay + leg.arriveTurns + capTurns;
                        const std::int32_t baseClaim = std::min(simClaims[pi], walkFloor[pi]);
                        if (ownTurn >= H || ownTurn >= baseClaim)
                            continue;
                        const MilliFunds marginal = std::max<MilliFunds>(
                            0, ferryPropVal(pi, ownTurn, simCov) - ferryPropVal(pi, baseClaim, simCov));
                        if (marginal > bestMarginal)
                        {
                            bestMarginal = marginal;
                            bestLegIdx = static_cast<int>(li);
                            bestOwnTurn = ownTurn;
                        }
                    }
                    if (bestLegIdx < 0 || bestMarginal <= 0)
                        break;
                    const auto & chosen = tsd.capperLegs[static_cast<std::size_t>(bestLegIdx)];
                    anyWaveGain = true;
                    gain += bestMarginal;
                    simClaims[static_cast<std::size_t>(chosen.propIdx)] = bestOwnTurn;
                    maxRoundTrip = std::max(maxRoundTrip, chosen.roundTripTurns);

                    std::int32_t curTurn = bestOwnTurn;
                    int curProp = chosen.propIdx;
                    if (chosen.capperGridId >= 0 &&
                        static_cast<std::size_t>(chosen.capperGridId) < m_fast->sc->propToPropByGrid.size() &&
                        !m_fast->sc->propToPropByGrid[static_cast<std::size_t>(chosen.capperGridId)].empty())
                    {
                        const auto & p2p = m_fast->sc->propToPropByGrid[static_cast<std::size_t>(chosen.capperGridId)];
                        const std::int32_t capTurns = std::max<std::int32_t>(
                            1, (m_input.capturePointsToCapture + chosen.capperRate - 1) / chosen.capperRate);
                        while (curTurn < H)
                        {
                            int nextP = -1;
                            MilliFunds nextMarginal = 0;
                            std::int32_t nextOwn = H;
                            for (std::size_t pi = 0; pi < m_input.properties.size() && pi < simClaims.size(); ++pi)
                            {
                                if (isPropGuardedUncovered(pi, simCov))
                                    continue;
                                const std::int32_t c = p2p[static_cast<std::size_t>(curProp)][pi];
                                if (c >= std::numeric_limits<std::int32_t>::max()) continue;
                                const std::size_t pCell =
                                    static_cast<std::size_t>(m_input.properties[pi].tile.y) *
                                        static_cast<std::size_t>(m_input.width) +
                                    static_cast<std::size_t>(m_input.properties[pi].tile.x);
                                const std::int32_t mt = exactMoveTurns(
                                    chosen.capperGridId, m_input.properties[static_cast<std::size_t>(curProp)].tile,
                                    pCell, chosen.capperMove);
                                if (mt >= UNIFIED_PROD_UNREACHABLE_TURNS) continue;
                                const std::int32_t wt = std::max<std::int32_t>(0, mt - 1);
                                const std::int32_t ownT = curTurn + wt + capTurns;
                                const std::int32_t baseClaim = std::min(simClaims[pi], walkFloor[pi]);
                                if (ownT >= H || ownT >= baseClaim) continue;
                                const MilliFunds m = std::max<MilliFunds>(
                                    0, ferryPropVal(pi, ownT, simCov) - ferryPropVal(pi, baseClaim, simCov));
                                if (m > nextMarginal)
                                {
                                    nextMarginal = m;
                                    nextP = static_cast<int>(pi);
                                    nextOwn = ownT;
                                }
                            }
                            if (nextP < 0 || nextMarginal <= 0)
                                break;
                            gain += nextMarginal;
                            simClaims[static_cast<std::size_t>(nextP)] = nextOwn;
                            curTurn = nextOwn;
                            curProp = nextP;
                        }
                    }
                }
                if (!anyWaveGain || maxRoundTrip <= 0)
                    break;
                waveDelay += maxRoundTrip;
                if (waveDelay >= H - 2)
                    break;
            }
            return gain;
        };

        const std::int32_t boughtCappers = std::max<std::int32_t>(0, friendlyCapperCount - m_input.friendlyCapperCount);
        const std::int32_t livePlusBoughtCappers =
            (tsd.compatibleLiveCappers > 0 || tsd.hasOwnCapperFactory)
                ? (tsd.compatibleLiveCappers + boughtCappers)
                : friendlyCapperCount;
        const std::int32_t totalCapperTransportSlots =
            tsd.liveCompatibleTransportSlots + std::max<std::int32_t>(0, boughtTotalCapperTransportSlots);
        const std::int32_t excessLiveCappers =
            std::max<std::int32_t>(0, livePlusBoughtCappers - totalCapperTransportSlots);
        // Only pair with one future factory capper on Wave 0 when no compatible live or bought transport is already waiting unmanned.
        const bool useFutureFactoryCapper =
            spawnTurn == 0 && excessLiveCappers == 0 && tsd.hasOwnCapperFactory &&
            tsd.liveCompatibleTransportCount == 0 && boughtTotalCapperTransportSlots == 0;
        const std::int32_t availCappers = excessLiveCappers + (useFutureFactoryCapper ? 1 : 0);

        const std::int32_t boughtCombatSlots =
            std::max<std::int32_t>(0, combatTransportSlots - m_fast->totalWaitingLiveCombatTransportSlots);
        const std::int32_t coveredCombatSlots = tsd.liveCombatTransportSlots + boughtCombatSlots;
        const std::int32_t availLiveCombat = std::max<std::int32_t>(
            0, static_cast<std::int32_t>(tsd.liveCombatLegs.size()) - coveredCombatSlots);

        MilliFunds totalGain = 0;
        if (availLiveCombat == 0)
        {
            const std::int32_t tripPassengers = std::min<std::int32_t>(tmpl.loadingPlace, availCappers);
            // A future Wave-1 factory capper spawns 1 turn later, letting a Wave-0 capper capture the exact -1 turn delta.
            totalGain = runCapperFerry(tripPassengers, coverage, claims, useFutureFactoryCapper ? 1 : 0);
        }
        else
        {
            const auto scoreCombatLeg = [&](const FastCache::TransportCombatFerryLeg & cLeg,
                                            std::span<const double> curCov, std::span<const std::int32_t> curClaims,
                                            SmallClaimedCoverage & legClaimedOut,
                                            std::vector<std::pair<std::size_t, std::int32_t>> & legClaimDeltasOut) -> MilliFunds {
                legClaimedOut.clear();
                legClaimDeltasOut.clear();
                if (cLeg.passengerTmplIdx < 0 || cLeg.passengerTmplIdx >= static_cast<int>(m_input.templates.size()) ||
                    (cLeg.reachableEnemies.empty() && cLeg.evacSavedCapital <= 0))
                {
                    return 0;
                }
                const auto & pTmpl = m_input.templates[static_cast<std::size_t>(cLeg.passengerTmplIdx)];
                const double hpScale = cLeg.passengerHp / UNIFIED_PROD_FULL_HP;
                struct EnemyMatchCand
                {
                    std::size_t ei{0};
                    std::int32_t arriveT{UNIFIED_PROD_UNREACHABLE_TURNS};
                    double scaledTrade{0.0};
                    double frac{0.0};
                    double liveCap{0.0};
                    double retLossHp{0.0};
                };
                std::vector<EnemyMatchCand> cands;
                cands.reserve(cLeg.reachableEnemies.size());
                for (const auto & eLeg : cLeg.reachableEnemies)
                {
                    const std::int32_t arriveT = spawnTurn + eLeg.arriveTurns;
                    if (arriveT >= H || eLeg.enemyIdx >= m_input.enemies.size())
                        continue;
                    const auto & enemy = m_input.enemies[eLeg.enemyIdx];
                    const double cov = (eLeg.enemyIdx < curCov.size() && curCov[eLeg.enemyIdx] > 0.0)
                        ? curCov[eLeg.enemyIdx] : 0.0;
                    const double remaining = enemyRemainingShare(enemy, cov);
                    if (remaining <= 0.0 || enemy.hp <= 0.0 || enemy.replacementCost <= 0)
                        continue;
                    const double baseDmg = eLeg.enemyIdx < pTmpl.baseDamageVsEnemy.size()
                        ? pTmpl.baseDamageVsEnemy[eLeg.enemyIdx] : -1.0;
                    if (baseDmg <= 0.0)
                        continue;
                    const double retDmg = eLeg.enemyIdx < pTmpl.returnDamageFromEnemy.size()
                        ? pTmpl.returnDamageFromEnemy[eLeg.enemyIdx] : 0.0;
                    ProductionEnemyUnit remEnemy = enemy;
                    remEnemy.hp = enemy.hp * remaining;
                    const double netTrade = modelFirstStrikeNetTrade(pTmpl, remEnemy, baseDmg * hpScale, retDmg, pTmpl.minRange);
                    if (netTrade <= 0.0)
                        continue;
                    const double dealtHp = std::min(
                        remEnemy.hp,
                        (baseDmg * hpScale * modelDefenderFactor(enemy, remEnemy.hp)) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                    const double frac = std::min(remaining, dealtHp / enemy.hp);
                    if (frac <= 0.0)
                        continue;
                    const double afterEnemyHp = std::max(0.0, remEnemy.hp - dealtHp);
                    double retLossHp = 0.0;
                    if (afterEnemyHp > 0.0 && retDmg > 0.0 &&
                        canDefenderCounter(pTmpl.minRange, enemy.minRange, enemy.maxRange, enemy.canCounterOnRangeAttacks))
                    {
                        retLossHp = std::min(
                            cLeg.passengerHp,
                            (retDmg * (afterEnemyHp / UNIFIED_PROD_FULL_HP)) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                    }
                    const double liveCap = (static_cast<double>(enemy.replacementCost) * enemy.hp) / UNIFIED_PROD_FULL_HP;
                    const double scaledTrade = netTrade * (static_cast<double>(H - arriveT) / static_cast<double>(H));
                    cands.push_back({eLeg.enemyIdx, arriveT, scaledTrade, frac, liveCap, retLossHp});
                }
                const std::int32_t evacArrive = spawnTurn + cLeg.evacArriveTurns;
                const bool survivesToEmbark = (cLeg.evacDoomTurn >= UNIFIED_PROD_UNREACHABLE_TURNS) ||
                    (spawnTurn + cLeg.evacMeetTurn < cLeg.evacDoomTurn);
                // One-time saved asset capital is horizon-invariant once embark beats the doom turn.
                const MilliFunds evacCredit = (cLeg.evacSavedCapital > 0 && survivesToEmbark && evacArrive < H)
                    ? cLeg.evacSavedCapital
                    : 0;
                if (cands.empty() && evacCredit <= 0)
                    return 0;
                std::ranges::sort(cands, [](const EnemyMatchCand & a, const EnemyMatchCand & b) {
                    if (a.scaledTrade != b.scaledTrade) return a.scaledTrade > b.scaledTrade;
                    if (a.arriveT != b.arriveT) return a.arriveT < b.arriveT;
                    return a.ei < b.ei;
                });
                const MilliFunds capBudget = std::max<MilliFunds>(0, cLeg.passengerCost);
                MilliFunds claimedCap = 0;
                double combatGain = 0.0;
                double curPassengerHp = cLeg.passengerHp;
                std::int32_t firstArrive = UNIFIED_PROD_UNREACHABLE_TURNS;
                for (std::size_t idx = 0; idx < cands.size() && curPassengerHp > 0.0; ++idx)
                {
                    const auto & c = cands[idx];
                    const double hpRatio = cLeg.passengerHp > 0.0 ? (curPassengerHp / cLeg.passengerHp) : 0.0;
                    double effFrac = c.frac * hpRatio;
                    if (idx > 0 && capBudget > 0 && c.liveCap > 0.0)
                    {
                        const MilliFunds remCap = std::max<MilliFunds>(0, capBudget - claimedCap);
                        if (remCap <= 0)
                            break;
                        effFrac = std::min(effFrac, static_cast<double>(remCap) / c.liveCap);
                    }
                    if (effFrac <= 0.0)
                        continue;
                    const double ratio = c.frac > 0.0 ? (effFrac / c.frac) : 0.0;
                    combatGain += c.scaledTrade * ratio;
                    firstArrive = std::min(firstArrive, c.arriveT);
                    legClaimedOut.push_back({c.ei, effFrac, c.arriveT});
                    claimedCap += static_cast<MilliFunds>(std::llround(effFrac * c.liveCap));
                    curPassengerHp = std::max(0.0, curPassengerHp - c.retLossHp);
                }
                std::vector<std::int32_t> unlockClaims(curClaims.begin(), curClaims.end());
                for (std::size_t pi = 0; pi < unlockClaims.size() && pi < walkFloor.size(); ++pi)
                    unlockClaims[pi] = std::min(unlockClaims[pi], walkFloor[pi]);
                const MilliFunds unlockGain = !legClaimedOut.span().empty()
                    ? evaluateGuardedIslandUnlockGain(
                          siteIdx, cLeg.passengerTmplIdx, spawnTurn, firstArrive,
                          legClaimedOut.span(), curCov, unlockClaims, &unlockClaims)
                    : 0;
                const MilliFunds gross = static_cast<MilliFunds>(std::llround(combatGain)) + unlockGain + evacCredit;
                if (gross <= 0)
                {
                    legClaimedOut.clear();
                    return 0;
                }
                for (std::size_t pi = 0; pi < curClaims.size() && pi < unlockClaims.size(); ++pi)
                {
                    if (unlockClaims[pi] < curClaims[pi])
                        legClaimDeltasOut.emplace_back(pi, unlockClaims[pi]);
                }
                return gross;
            };

            const std::int32_t maxCapSlots = std::min<std::int32_t>(tmpl.loadingPlace, availCappers);
            MilliFunds bestTotal = 0;
            std::vector<std::int32_t> bestClaims = claims;
            SmallClaimedCoverage bestClaimed;
            for (std::int32_t cSlots = 0; cSlots <= maxCapSlots; ++cSlots)
            {
                const std::int32_t combatSlots = tmpl.loadingPlace - cSlots;
                std::vector<double> simCov(m_input.enemies.size(), 0.0);
                for (std::size_t ei = 0; ei < simCov.size() && ei < coverage.size(); ++ei)
                    simCov[ei] = coverage[ei];
                std::vector<std::int32_t> simClaims = claims;
                SmallClaimedCoverage simClaimed;
                MilliFunds splitGain = 0;

                if (combatSlots > 0 && availLiveCombat > 0)
                {
                    const std::int32_t liveQuota = std::min(combatSlots, availLiveCombat);
                    std::vector<std::uint8_t> usedLive(tsd.liveCombatLegs.size(), 0);
                    SmallClaimedCoverage candClaimed;
                    std::vector<std::pair<std::size_t, std::int32_t>> candDeltas;
                    SmallClaimedCoverage winClaimed;
                    std::vector<std::pair<std::size_t, std::int32_t>> winDeltas;
                    for (std::int32_t sIdx = 0; sIdx < liveQuota; ++sIdx)
                    {
                        int bestIdx = -1;
                        MilliFunds bestLegGain = 0;
                        winClaimed.clear();
                        winDeltas.clear();
                        for (std::size_t li = 0; li < tsd.liveCombatLegs.size(); ++li)
                        {
                            if (usedLive[li] != 0)
                                continue;
                            const MilliFunds g = scoreCombatLeg(
                                tsd.liveCombatLegs[li], simCov, simClaims, candClaimed, candDeltas);
                            if (g > bestLegGain)
                            {
                                bestLegGain = g;
                                bestIdx = static_cast<int>(li);
                                winClaimed = candClaimed;
                                winDeltas = candDeltas;
                            }
                        }
                        if (bestIdx < 0 || bestLegGain <= 0)
                            break;
                        usedLive[static_cast<std::size_t>(bestIdx)] = 1;
                        splitGain += bestLegGain;
                        for (const auto & item : winClaimed.span())
                        {
                            simClaimed.push_back(item);
                            if (item.enemyIdx < simCov.size())
                                simCov[item.enemyIdx] += item.frac;
                        }
                        for (const auto & [pi, newT] : winDeltas)
                            simClaims[pi] = newT;
                    }
                }
                splitGain += runCapperFerry(cSlots, simCov, simClaims, useFutureFactoryCapper ? 1 : 0);
                if (splitGain > bestTotal)
                {
                    bestTotal = splitGain;
                    bestClaims = std::move(simClaims);
                    bestClaimed = std::move(simClaimed);
                }
            }
            totalGain = bestTotal;
            claims = std::move(bestClaims);
            if (claimedOut != nullptr)
                *claimedOut = std::move(bestClaimed);
        }

        if (tsd.combatFerryGain > 0 && spawnTurn < m_input.horizonTurns)
        {
            const MilliFunds scaledCombat =
                (tsd.combatFerryGain * static_cast<MilliFunds>(m_input.horizonTurns - spawnTurn)) /
                std::max<std::int32_t>(1, m_input.horizonTurns);
            totalGain += scaledCombat;
        }

        if (totalGain > 0 && tsd.maxInterceptLoss > 0)
        {
            const double surviveFrac = transportCost > 0
                ? std::clamp(1.0 - static_cast<double>(tsd.maxInterceptLoss) / static_cast<double>(transportCost), 0.0, 1.0)
                : 1.0;
            totalGain = std::max<MilliFunds>(
                0, static_cast<MilliFunds>(std::llround(static_cast<double>(totalGain) * surviveFrac)) - tsd.maxInterceptLoss);
        }
        return totalGain;
    }

    MilliFunds UnifiedProductionModel::evaluateResupplyGain(
        int siteIdx, int tmplIdx, std::int32_t spawnTurn,
        const DynamicBitMask & rescuedFuelMask,
        DynamicBitMask * newlyRescuedOut) const
    {
        if (newlyRescuedOut != nullptr)
            newlyRescuedOut->clear();
        if (m_input.fuelEndangeredUnits.empty() || siteIdx < 0 || tmplIdx < 0 ||
            static_cast<std::size_t>(siteIdx) >= m_input.sites.size() ||
            static_cast<std::size_t>(tmplIdx) >= m_input.templates.size())
        {
            return 0;
        }
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        const MilliFunds unitCost = templateCostFor(siteIdx, tmplIdx, spawnTurn);
        const std::int32_t effMp = templateMovePointsFor(tmplIdx, spawnTurn);
        if (!tmpl.canResupplyUnits || effMp <= 0 || tmpl.gridId < 0 || unitCost <= 0)
            return 0;
        const std::vector<std::int32_t> * curFwd = getSiteForward(tmpl.gridId, siteIdx);
        if (curFwd == nullptr)
            return 0;
        TilePoint curTile = m_input.sites[static_cast<std::size_t>(siteIdx)].tile;
        const std::size_t unitCount = m_input.fuelEndangeredUnits.size();
        const std::int32_t mp = std::max<std::int32_t>(1, effMp);
        const std::int32_t horizon = m_input.horizonTurns;
        std::int32_t curDay = spawnTurn;
        std::vector<std::uint8_t> rescuedLocal(unitCount, 0);
        for (std::size_t ui = 0; ui < unitCount; ++ui)
        {
            if (rescuedFuelMask.test(ui))
                rescuedLocal[ui] = 1;
        }
        DynamicBitMask addedMask;
        MilliFunds totalSaved = 0;
        for (;;)
        {
            MilliFunds bestCap = 0;
            std::int32_t bestSupplyDay = horizon;
            std::int32_t bestDist = std::numeric_limits<std::int32_t>::max();
            TilePoint bestAdj = INVALID_TILE;
            for (std::size_t ui = 0; ui < unitCount; ++ui)
            {
                if (rescuedLocal[ui] != 0)
                    continue;
                const auto & u = m_input.fuelEndangeredUnits[ui];
                if (u.liveCapital <= 0 || u.crashDay <= curDay || u.crashDay > horizon)
                    continue;
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                {
                    const StepVector step = entryStep(dir);
                    const int ax = u.tile.x + step.dx;
                    const int ay = u.tile.y + step.dy;
                    if (ax < 0 || ay < 0 || ax >= m_input.width || ay >= m_input.height)
                        continue;
                    const std::size_t cell =
                        static_cast<std::size_t>(ay) * static_cast<std::size_t>(m_input.width) +
                        static_cast<std::size_t>(ax);
                    if (cell >= curFwd->size() || (*curFwd)[cell] == std::numeric_limits<std::int32_t>::max())
                        continue;
                    const std::int32_t dist = (*curFwd)[cell];
                    const std::int32_t moveTurns = exactMoveTurns(tmpl.gridId, curTile, cell, mp, curFwd);
                    if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    const std::int32_t supplyDay = curDay + std::max<std::int32_t>(1, moveTurns);
                    if (supplyDay >= u.crashDay)
                        continue;
                    // Area ration refills all adjacent endangered units in one activation (B1).
                    const TilePoint candAdj{ax, ay};
                    MilliFunds clusterCap = 0;
                    for (std::size_t uj = 0; uj < unitCount; ++uj)
                    {
                        if (rescuedLocal[uj] != 0)
                            continue;
                        const auto & ujUnit = m_input.fuelEndangeredUnits[uj];
                        if (ujUnit.liveCapital <= 0 || ujUnit.crashDay <= supplyDay || ujUnit.crashDay > horizon)
                            continue;
                        if (manhattanDistance(ujUnit.tile, candAdj) == 1)
                            clusterCap += ujUnit.liveCapital;
                    }
                    if (clusterCap > bestCap ||
                        (clusterCap == bestCap &&
                         (supplyDay < bestSupplyDay || (supplyDay == bestSupplyDay && dist < bestDist))))
                    {
                        bestCap = clusterCap;
                        bestSupplyDay = supplyDay;
                        bestDist = dist;
                        bestAdj = candAdj;
                    }
                }
            }
            if (bestAdj == INVALID_TILE || bestCap <= 0)
                break;
            for (std::size_t uj = 0; uj < unitCount; ++uj)
            {
                if (rescuedLocal[uj] != 0)
                    continue;
                const auto & ujUnit = m_input.fuelEndangeredUnits[uj];
                if (ujUnit.liveCapital <= 0 || ujUnit.crashDay <= bestSupplyDay || ujUnit.crashDay > horizon)
                    continue;
                if (manhattanDistance(ujUnit.tile, bestAdj) == 1)
                {
                    rescuedLocal[uj] = 1;
                    totalSaved += ujUnit.liveCapital;
                    addedMask.set(uj);
                }
            }
            curDay = bestSupplyDay;
            curTile = bestAdj;
            curFwd = getTileForward(tmpl.gridId, bestAdj);
            if (curFwd == nullptr)
                break;
        }
        const MilliFunds netRescue = std::max<MilliFunds>(0, totalSaved - unitCost);
        if (netRescue <= 0)
            return 0;
        if (newlyRescuedOut != nullptr)
            *newlyRescuedOut = addedMask;
        return netRescue;
    }

    double UnifiedProductionModel::enemyRemainingShare(const ProductionEnemyUnit & enemy, double cov)
    {
        (void)enemy;
        // Integral of 1/(1+c)^2 over [0, inf) equals 1, conserving combat capital continuously across all domains.
        const double denom = 1.0 + std::max(0.0, cov);
        return 1.0 / (denom * denom);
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
        return inc;
    }

    bool UnifiedProductionModel::templateAntiAirCapable(int tmplIdx) const
    {
        if (tmplIdx < 0 || tmplIdx >= static_cast<int>(m_input.templates.size()))
            return false;
        if (m_fast && static_cast<std::size_t>(tmplIdx) < m_fast->tmplAntiAirCapable.size())
            return m_fast->tmplAntiAirCapable[static_cast<std::size_t>(tmplIdx)] != 0;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        if (!tmpl.hasWeapons || tmpl.cost <= 0)
            return false;
        for (std::size_t j = 0; j < m_input.templates.size() && j < tmpl.baseDamageVsTemplate.size(); ++j)
        {
            if (m_input.templates[j].bypassesGroundDefense && tmpl.baseDamageVsTemplate[j] > 0.0)
                return true;
        }
        for (std::size_t ei = 0; ei < m_input.enemies.size() && ei < tmpl.baseDamageVsEnemy.size(); ++ei)
        {
            if (m_input.enemies[ei].bypassesGroundScreen && tmpl.baseDamageVsEnemy[ei] > 0.0)
                return true;
        }
        return false;
    }

    bool UnifiedProductionModel::templateAntiSubCapable(int tmplIdx) const
    {
        if (m_fast && static_cast<std::size_t>(tmplIdx) < m_fast->tmplAntiSubCapable.size())
            return m_fast->tmplAntiSubCapable[static_cast<std::size_t>(tmplIdx)] != 0;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        if (!tmpl.hasWeapons || tmpl.cost <= 0)
            return false;
        bool anyLiveStealthEnemy = false;
        for (const auto & enemy : m_input.enemies)
        {
            if (enemy.hp > 0.0 && enemy.isStealthCapable && enemy.replacementCost > 0)
            {
                anyLiveStealthEnemy = true;
                break;
            }
        }
        if (anyLiveStealthEnemy)
        {
            for (std::size_t ei = 0; ei < m_input.enemies.size() && ei < tmpl.baseDamageVsEnemy.size(); ++ei)
            {
                if (!m_input.enemies[ei].isStealthCapable || m_input.enemies[ei].hp <= 0.0 ||
                    tmpl.baseDamageVsEnemy[ei] <= 0.0)
                {
                    continue;
                }
                const bool canHitStealth = ei < tmpl.canAttackStealthedEnemy.size()
                    ? (tmpl.canAttackStealthedEnemy[ei] != 0) : tmpl.canMoveAndFire;
                if (canHitStealth)
                    return true;
            }
            return false;
        }
        for (std::size_t j = 0; j < m_input.templates.size() && j < tmpl.baseDamageVsTemplate.size(); ++j)
        {
            if (!m_input.templates[j].isStealthCapable || tmpl.baseDamageVsTemplate[j] <= 0.0)
                continue;
            const bool canHitStealth = j < tmpl.canAttackStealthedTemplate.size()
                ? (tmpl.canAttackStealthedTemplate[j] != 0) : tmpl.canMoveAndFire;
            if (canHitStealth)
                return true;
        }
        return false;
    }

    [[gnu::noinline]] bool UnifiedProductionModel::evaluateCombatGainCached(
    int siteIdx, int tmplIdx, std::int32_t spawnTurn, std::span<const double> coverage,
    MilliFunds friendlyDirectCapital, std::int32_t friendlyDirectVehicles,
    std::int32_t friendlyCombatCount, std::int32_t friendlyScreenBodies,
    std::int32_t friendlyIndirectCount, MilliFunds friendlyAntiAirCapital,
    CombatEvalResult & outResult,
    std::span<const std::int32_t> threatStopTurns,
    const NavalState * navalState,
    const DynamicBitMask & combatBoardMask,
    MilliFunds frontBoughtCap) const
    {
        (void)friendlyScreenBodies;
        (void)friendlyCombatCount;
        const bool profOn = m_fast && m_fast->prof.enabled;
        FastCache::ScopedTimer cbtTimer(profOn, m_fast ? &m_fast->prof.cbtNs : nullptr);
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        const MilliFunds unitCost = templateCostFor(siteIdx, tmplIdx, spawnTurn);
        if (!m_fast || !tmpl.hasWeapons || tmpl.movementPoints <= 0 || m_input.enemies.empty())
            return false;
        const std::size_t stKey =
            static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
        DynamicBitMask effCombatBoardMask;
        if (combatBoardMask.any() && m_fast->transportTablesReady)
        {
            if (combatBoardMask.test(0) &&
                stKey < m_fast->waitingTransportCombatBySiteTmpl.size() &&
                !m_fast->waitingTransportCombatBySiteTmpl[stKey].empty())
            {
                effCombatBoardMask.set(0);
            }
            const bool hasBoughtReq = ((combatBoardMask.lo >> 1) != 0ULL) || !combatBoardMask.hi.empty();
            if (hasBoughtReq && stKey < m_fast->boughtTransportCombatBySiteTmpl.size())
            {
                for (const auto & bleg : m_fast->boughtTransportCombatBySiteTmpl[stKey])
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
        if (stKey < m_fast->dynSiteTmplCombat.size() && !m_fast->dynSiteTmplCombat[stKey].ready)
            ensureDynSiteTmplCombat(siteIdx, tmplIdx);
        const auto & meta = sc.siteTmplCombatMeta[stKey];
        const auto & dyn = m_fast->dynSiteTmplCombat[stKey];
        const std::size_t turnBucket = static_cast<std::size_t>(
            std::clamp<std::int32_t>(spawnTurn, 0, static_cast<std::int32_t>(PROD_WAVE_BUCKETS - 1)));

        const NavalState effNaval = navalState != nullptr ? *navalState : initialNavalState();
        const bool isNavalTmpl = (tmpl.unitType & GameEnums::UnitType_Naval) != 0;
        const std::int32_t horizon = m_input.horizonTurns;
        const std::int32_t enemyCount = static_cast<std::int32_t>(m_input.enemies.size());
        const MilliFunds domainDirectCapital = isNavalTmpl ? effNaval.directCapital : friendlyDirectCapital;
        const std::int32_t domainDirectVehicles = isNavalTmpl ? effNaval.directCount : friendlyDirectVehicles;
        const std::int32_t domainIndirectCount = isNavalTmpl ? effNaval.indirectCount : friendlyIndirectCount;
        const std::int32_t domainLiveEnemyCount = isNavalTmpl ? m_liveNavalEnemyCount : m_liveGroundEnemyCount;
        const std::int32_t domainFrontSlots = isNavalTmpl ? 0 : m_totalFrontDirectSlots;
        const std::int32_t totalScreenBodies = isNavalTmpl
            ? effNaval.directCount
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
        const std::int32_t reqScreenBodies = domainFrontSlots > 0
            ? std::min(domainFrontSlots, 2 * nextInd)
            : (isNavalTmpl ? nextInd : 2 * nextInd);
        const std::size_t siteTmplEnemyBase = stKey * m_input.enemies.size();
        // Screen holds E0 when domain frontage is plugged and direct capital matches simultaneous E0 attackers or sacrificial screens absorb E0.
        const bool screenGeometryIntact =
            domainDirectVehicles >= reqDirectVehicles &&
            totalScreenBodies >= reqScreenBodies &&
            domainDirectCapital >= tmpl.cost * static_cast<MilliFunds>(nextInd);
        const std::int32_t reqWallBodies = domainFrontSlots > 0
            ? domainFrontSlots : reqScreenBodies;
        const bool hasDirectParity =
            domainDirectCapital >= static_cast<MilliFunds>(nextInd) * simulEnemyDirectCap;
        const bool hasBodyDepth = (totalScreenBodies - simulAttackers * nextInd >= reqWallBodies);
        const bool isIndirect = !tmpl.canMoveAndFire && tmpl.maxRange > 1;
        const bool indirectProtectedByScreen = isIndirect &&
            screenGeometryIntact && (hasDirectParity || hasBodyDepth);
        MilliFunds minScreenUnitCost = isNavalTmpl
            ? (m_fast->minNavalScreenCost > 0 ? m_fast->minNavalScreenCost : tmpl.cost)
            : (m_fast->minGroundScreenCost > 0 ? m_fast->minGroundScreenCost : tmpl.cost);
        const bool isGroundDirect = tmpl.canMoveAndFire && tmpl.minRange == 1 && !tmpl.bypassesGroundDefense && !isNavalTmpl;
        const std::int32_t screenSupportedIndirects = isNavalTmpl ? totalScreenBodies : totalScreenBodies / 2;
        const std::int32_t frontSupportedIndirects = (!isNavalTmpl && domainFrontSlots > 0)
            ? std::min(screenSupportedIndirects, domainFrontSlots)
            : screenSupportedIndirects;
        const std::int32_t indirectTargetCap = std::max<std::int32_t>(
            1, std::min(frontSupportedIndirects, domainLiveEnemyCount));
        const bool congestedIndirect = isIndirect && !tmpl.bypassesGroundDefense &&
            domainIndirectCount >= indirectTargetCap;

        std::int32_t groundAhead = 0;
        if (isGroundDirect && domainFrontSlots > 0)
        {
            const std::int32_t baseDirectVeh = effectiveDirectVehicles();
            const std::int32_t baseScreens = effectiveScreenBodies();
            if (static_cast<std::size_t>(tmplIdx) < m_fast->liveGroundAheadByTmpl.size() &&
                m_fast->liveGroundAheadByTmpl[static_cast<std::size_t>(tmplIdx)] >= 0)
            {
                groundAhead = m_fast->liveGroundAheadByTmpl[static_cast<std::size_t>(tmplIdx)];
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

        std::int32_t effAntiAirRank = 0;
        std::int32_t effAntiSubRank = 0;
        std::int32_t effGroundAntiFlakRank = 0;
        std::int32_t effStealthAntiSubRank = 0;
        if (stKey < sc.factoryCounters.size())
        {
            const auto & fcs = sc.factoryCounters[stKey];
            if (meta.hasAirAaFactoryCounter && m_input.enemyAirCapital > 0 && !tmpl.bypassesGroundDefense)
            {
                for (const auto & fc : fcs)
                {
                    if (1 + fc.sReachTurns >= horizon)
                        continue;
                    if (fc.airAaThreshold >= 0 && friendlyAntiAirCapital >= fc.airAaThreshold)
                        ++effAntiAirRank;
                }
            }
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
            if (meta.hasGroundAntiFlakFactoryCounter && tmpl.bypassesGroundDefense)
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

        CombatCacheKeyView combatView;
        combatView.siteIdx = siteIdx;
        combatView.tmplIdx = tmplIdx;
        combatView.spawnTurn = spawnTurn;
        combatView.indirectScreened = indirectProtectedByScreen;
        combatView.combatBoardMask = effCombatBoardMask.view();
        combatView.effSacrificialBodies = (indirectProtectedByScreen && !hasDirectParity)
            ? std::max<std::int32_t>(0, totalScreenBodies - simulAttackers * domainIndirectCount)
            : 0;
        combatView.effDirectVehicles = (isGroundDirect && domainFrontSlots > 0 && groundAhead > domainFrontSlots)
            ? groundAhead : 0;
        combatView.effIndirectCap = (isIndirect && !tmpl.bypassesGroundDefense) ? indirectTargetCap : 0;
        combatView.effIndirectCount = isIndirect ? domainIndirectCount : 0;
        combatView.effAntiAirRank = effAntiAirRank;
        combatView.effAntiSubRank = effAntiSubRank;
        combatView.effGroundAntiFlakRank = effGroundAntiFlakRank;
        combatView.effStealthAntiSubRank = effStealthAntiSubRank;
        const bool siteHasOvermatch = static_cast<std::size_t>(siteIdx) < m_fast->siteHasOvermatchFront.size() &&
            m_fast->siteHasOvermatchFront[static_cast<std::size_t>(siteIdx)] != 0;
        const MilliFunds effFrontBoughtCap = siteHasOvermatch ? std::max<MilliFunds>(0, frontBoughtCap) : 0;
        combatView.effFrontBoughtCap = effFrontBoughtCap;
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
                    const std::int32_t earliestFire =
                        std::max(spawnTurn + 1 + te.firstMoveTurns + te.minSetupTurn, te.earliestEngage + te.minSetupTurn);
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
        combatView.coverageBits = covBits;
        combatView.threatStopTurns = stopBuf;
        const bool needClaimedForUnlock = !m_fast->guardedFerryEnemyList.empty() &&
            (canUseCombatBoard ||
             dyn.activeCovMaskUnion[turnBucket].intersects(m_fast->guardedFerryEnemyMask));
        const bool needClaimed = !m_fast->skipClaimedCopy || needClaimedForUnlock;
        std::size_t combatKeyHash = 0;
        if (m_fast->findCombatCache(combatView, combatKeyHash, outResult, needClaimed))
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

        const auto getTarget2Moves = [&](TilePoint origin) -> const std::vector<std::pair<std::int32_t, TilePoint>> * {
            if (tmpl.gridId < 0 || tmpl.gridId >= static_cast<int>(m_input.grids.size()) ||
                origin.x < 0 || origin.x >= m_input.width || origin.y < 0 || origin.y >= m_input.height)
                return nullptr;
            const std::int32_t minR = std::max<std::int32_t>(1, tmpl.minRange);
            const std::int32_t maxR = std::max<std::int32_t>(minR, tmpl.maxRange);
            const bool hasSpatialRange = !tmpl.tileMaxRange.empty();
            const std::int32_t scanMaxR = hasSpatialRange ? std::max(maxR, tmpl.maxPossibleRange) : maxR;
            const Target2MoveKey key{
                tmpl.gridId, hasSpatialRange ? -(tmplIdx + 1) : minR, scanMaxR, tmpl.movementPoints, origin.x, origin.y};
            if (const auto it = sc.target2MoveCache.find(key); it != sc.target2MoveCache.end())
                return &it->second;
            if (m_fast->isParallelWorker)
            {
                if (const auto wit = m_fast->workerTarget2MoveCache.find(key);
                    wit != m_fast->workerTarget2MoveCache.end())
                {
                    return &wit->second;
                }
            }
            {
                const std::vector<std::int32_t> * fwdPtr = getTileForward(tmpl.gridId, origin);
                std::vector<std::pair<std::int32_t, TilePoint>> table(
                    m_input.enemies.size(), {UNIFIED_PROD_UNREACHABLE_TURNS, INVALID_TILE});
                if (fwdPtr != nullptr && !fwdPtr->empty())
                {
                    const auto & fwd = *fwdPtr;
                    const auto & grid = m_input.grids[static_cast<std::size_t>(tmpl.gridId)];
                    const std::vector<std::int32_t> * tsPtr =
                        grid.maxEdgeCost() > 1 ? getTurnSteppedTurns(tmpl.gridId, origin, tmpl.movementPoints) : nullptr;
                    const bool originEnterable = grid.tileEnterable(origin.x, origin.y);
                    for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
                    {
                        const TilePoint enemyTile = m_input.enemies[ei].tile;
                        if (enemyTile == INVALID_TILE)
                            continue;
                        std::int32_t bestMoveTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                        std::int32_t bestSqTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                        std::int32_t bestSqCost = std::numeric_limits<std::int32_t>::max();
                        TilePoint bestTile = INVALID_TILE;
                        const auto visitCell = [&](int x, int y) {
                            const std::size_t idx =
                                static_cast<std::size_t>(y) * static_cast<std::size_t>(m_input.width) +
                                static_cast<std::size_t>(x);
                            if (idx >= fwd.size()) return;
                            const std::int32_t c = fwd[idx];
                            if (c >= std::numeric_limits<std::int32_t>::max()) return;
                            const std::int32_t t = (tsPtr != nullptr && idx < tsPtr->size())
                                ? (*tsPtr)[idx]
                                : (c == 0 ? 0 : (c + tmpl.movementPoints - 1) / tmpl.movementPoints);
                            if (t >= UNIFIED_PROD_UNREACHABLE_TURNS) return;
                            if (t < bestSqTurns || (t == bestSqTurns && c < bestSqCost))
                            {
                                bestSqTurns = t;
                                bestSqCost = c;
                                bestTile = {x, y};
                            }
                            if (t < bestMoveTurns && (originEnterable || x != origin.x || y != origin.y))
                                bestMoveTurns = t;
                        };
                        if (!hasSpatialRange && minR == 1 && maxR == 1)
                        {
                            // Exact (y, x) ascending order matching bounding-box scan: N, W, E, S.
                            static constexpr TilePoint MELEE_DIRS[] = {{0, -1}, {-1, 0}, {1, 0}, {0, 1}};
                            for (const TilePoint d : MELEE_DIRS)
                            {
                                const int x = enemyTile.x + d.x;
                                const int y = enemyTile.y + d.y;
                                if (x >= 0 && x < m_input.width && y >= 0 && y < m_input.height)
                                    visitCell(x, y);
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
                                        visitCell(x, y);
                                }
                            }
                        }
                        table[ei] = {bestMoveTurns, bestTile};
                    }
                }
                if (m_fast->isParallelWorker)
                {
                    auto wit = m_fast->workerTarget2MoveCache.emplace(key, std::move(table)).first;
                    return &wit->second;
                }
                auto it = sc.target2MoveCache.emplace(key, std::move(table)).first;
                return &it->second;
            }
        };

        std::int32_t curTurn = spawnTurn + 1;
        TilePoint curTile = m_input.sites[static_cast<std::size_t>(siteIdx)].tile;
        double curHp = UNIFIED_PROD_FULL_HP;
        const bool hasSplitAmmo = !tmpl.weaponSlotVsEnemy.empty() && (tmpl.maxAmmo1 >= 0 || tmpl.maxAmmo2 >= 0);
        std::int32_t remAmmo = tmpl.maxAmmo > 0 ? tmpl.maxAmmo : horizon;
        std::int32_t remAmmo1 = tmpl.maxAmmo1 > 0 ? tmpl.maxAmmo1 : horizon;
        std::int32_t remAmmo2 = tmpl.maxAmmo2 > 0 ? tmpl.maxAmmo2 : horizon;
        const auto slotForEnemy = [&](int enemyIdx) -> std::uint8_t {
            if (!hasSplitAmmo || enemyIdx < 0 || static_cast<std::size_t>(enemyIdx) >= tmpl.weaponSlotVsEnemy.size())
                return 0;
            const std::uint8_t sl = tmpl.weaponSlotVsEnemy[static_cast<std::size_t>(enemyIdx)];
            if (sl == 1 && tmpl.maxAmmo1 >= 0)
                return 1;
            if (sl == 2 && tmpl.maxAmmo2 >= 0)
                return 2;
            return 0;
        };
        const auto ammoLeftForEnemy = [&](int enemyIdx) -> std::int32_t {
            const std::uint8_t sl = slotForEnemy(enemyIdx);
            if (sl == 1)
                return remAmmo1;
            if (sl == 2)
                return remAmmo2;
            return remAmmo;
        };
        const auto hasAnyAmmoLeft = [&]() -> bool {
            return hasSplitAmmo ? (remAmmo1 > 0 || remAmmo2 > 0 || remAmmo > 0) : (remAmmo > 0);
        };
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

        const auto & hardCounters = sc.tmplHardCounters[static_cast<std::size_t>(tmplIdx)];
        const auto & ambushAlways = sc.tmplAmbushAlways[static_cast<std::size_t>(tmplIdx)];
        const auto & ambushUnscreened = sc.tmplAmbushUnscreened[static_cast<std::size_t>(tmplIdx)];
        const TilePoint siteTile = m_input.sites[static_cast<std::size_t>(siteIdx)].tile;

        // Shared coverage-scaled 1-turn covering hard-counter helper; projected spawns are priced in sc.factoryCounters.
        const auto applyCoveringHardCounterAt = [&](double & hp, TilePoint sq, int skipEi,
                                                    bool screened, bool useBaseCov, std::int32_t atTurn) {
            if (hp <= 0.0 || sq == INVALID_TILE)
                return;
            const HardCounterSqKey hcKey{tmplIdx, sq.x, sq.y, screened};
            const std::vector<std::pair<int, double>> * hcListPtr = nullptr;
            if (const auto hcIt = sc.hardCounterAtSqCache.find(hcKey); hcIt != sc.hardCounterAtSqCache.end())
            {
                hcListPtr = &hcIt->second;
            }
            else if (m_fast->isParallelWorker)
            {
                if (const auto wit = m_fast->workerHardCounterAtSqCache.find(hcKey);
                    wit != m_fast->workerHardCounterAtSqCache.end())
                {
                    hcListPtr = &wit->second;
                }
            }
            if (hcListPtr == nullptr)
            {
                std::vector<std::pair<int, double>> list;
                for (const auto & hc : hardCounters)
                {
                    if (screened && hc.skippedWhenScreened)
                        continue;
                    bool parkedInRange = false;
                    if (!hc.canMoveAndFire)
                    {
                        const auto & rep = m_input.enemies[static_cast<std::size_t>(hc.ej)];
                        const int repDist = manhattanDistance(rep.tile, sq);
                        parkedInRange = repDist >= rep.minRange && repDist <= rep.maxRange;
                        if (!parkedInRange)
                            continue;
                    }
                    if (!parkedInRange)
                    {
                        if (hc.netTradePositive)
                            continue;
                        if (enemyAttackTurnsToTile(static_cast<std::size_t>(hc.ej), sq) > COVER_HARD_COUNTER_RADIUS_TURNS)
                            continue;
                    }
                    list.emplace_back(hc.ej, hc.rawHit);
                }
                std::ranges::sort(list, [](const auto & a, const auto & b) { return a.second > b.second; });
                if (m_fast->isParallelWorker)
                    hcListPtr = &m_fast->workerHardCounterAtSqCache.emplace(hcKey, std::move(list)).first->second;
                else
                    hcListPtr = &sc.hardCounterAtSqCache.emplace(hcKey, std::move(list)).first->second;
            }
            double bestScaledHit = 0.0;
            const double ourDefF = modelUnitDefenseFactor(tmpl, 0, hp);
            for (const auto & [ej, rawHit] : *hcListPtr)
            {
                if (rawHit * ourDefF <= bestScaledHit)
                    break;
                const std::size_t uEj = static_cast<std::size_t>(ej);
                if (ej == skipEi || engaged[uEj] != 0 || uEj >= m_input.enemies.size())
                    continue;
                const auto & rep = m_input.enemies[uEj];
                if (rep.isProjected)
                    continue;
                const double baseC = uEj < m_fast->baseEnemyCoverage.size() ? m_fast->baseEnemyCoverage[uEj] : 0.0;
                double c = baseC;
                if (!useBaseCov && uEj < coverage.size() && coverage[uEj] > baseC)
                {
                    const std::int32_t stopT = uEj < threatStopTurns.size() ? threatStopTurns[uEj] : horizon;
                    if (stopT <= atTurn)
                        c = coverage[uEj];
                }
                const double rem = enemyRemainingShare(rep, c);
                if (rem <= 0.0)
                    continue;
                const double effHit = rawHit * rem * ourDefF;
                if (effHit > bestScaledHit)
                    bestScaledHit = effHit;
            }
            const double worstHardHit = std::min(hp, bestScaledHit);
            if (worstHardHit > 0.0)
                hp = std::max(0.0, hp - worstHardHit);
        };

        // Trapped surviving direct enemies strike on their intervening enemy turn only when the trade is positive for them.
        const auto applyEnemyOwnTurnReply = [&](const ProductionEnemyUnit & enemy,
                                                double eStrike, double counterDmg, bool speculativeUnbuiltAir,
                                                double threatStreamAtTurn, double threatHpNorm,
                                                double & simHp, double & simEnemyHp,
                                                double & minEnemyHpReached, double & remainingCapHp,
                                                double & targetGain) {
            const double ourDefF = modelUnitDefenseFactor(tmpl, 0, simHp);
            const double eHitHp = std::min(
                simHp, (eStrike * (simEnemyHp / UNIFIED_PROD_FULL_HP) * ourDefF) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
            if (eHitHp <= 0.0)
                return;
            const double afterUs = std::max(0.0, simHp - eHitHp);
            const double eUsLoss = (static_cast<double>(unitCost) * eHitHp) / UNIFIED_PROD_FULL_HP;
            double cCapLoss = 0.0;
            double cDenial = 0.0;
            double afterE = simEnemyHp;
            double cCredited = 0.0;
            bool countered = false;
            if (afterUs > 0.0 && counterDmg > 0.0 &&
                canDefenderCounter(enemy.minRange, tmpl.minRange, tmpl.maxRange, tmpl.canCounterOnRangeAttacks))
            {
                const double cHp = std::min(
                    simEnemyHp,
                    (counterDmg * (afterUs / UNIFIED_PROD_FULL_HP) * modelDefenderFactor(enemy, simEnemyHp)) /
                        UNIFIED_PROD_HP_PERCENT_PER_STEP);
                afterE = std::max(0.0, simEnemyHp - cHp);
                const double cProgress = std::max(0.0, minEnemyHpReached - afterE);
                cCredited = std::min(remainingCapHp, cHp);
                cCapLoss = speculativeUnbuiltAir
                    ? 0.0
                    : (static_cast<double>(enemy.replacementCost) * cCredited) / UNIFIED_PROD_FULL_HP;
                cDenial = threatStreamAtTurn * (cProgress / threatHpNorm);
                countered = true;
            }
            if (eUsLoss <= cCapLoss)
                return;
            if (countered)
            {
                minEnemyHpReached = std::min(minEnemyHpReached, afterE);
                remainingCapHp = std::max(0.0, remainingCapHp - cCredited);
                simEnemyHp = afterE;
            }
            simHp = afterUs;
            targetGain += (cCapLoss + cDenial - eUsLoss);
        };

        // Earliest turn an unbuilt enemy factory counter can spawn and reach targetSq through actual terrain.
        const auto factoryCounterArriveAtTile = [&](const FastCache::FactoryCounterEntry & fc,
                                                    TilePoint targetSq) -> std::int32_t {
            if (targetSq == INVALID_TILE || fc.enemySiteIdx < 0 || fc.counterTmplIdx < 0 ||
                static_cast<std::size_t>(fc.counterTmplIdx) >= m_input.templates.size() ||
                m_input.width <= 0 || m_input.height <= 0)
            {
                return spawnTurn + fc.counterArriveTurns;
            }
            const auto & ct = m_input.templates[static_cast<std::size_t>(fc.counterTmplIdx)];
            if (ct.movementPoints <= 0 || ct.gridId < 0 || ct.gridId >= static_cast<int>(m_input.grids.size()) ||
                fc.enemySiteIdx >= static_cast<int>(m_input.sites.size()))
                return UNIFIED_PROD_UNREACHABLE_TURNS;
            const std::vector<std::int32_t> * ctFwd = getSiteForward(ct.gridId, fc.enemySiteIdx);
            const std::int32_t ctMinR = std::max<std::int32_t>(1, ct.minRange);
            const std::int32_t ctMaxR = std::max(ctMinR, ct.maxRange);
            const std::int32_t ctTurns = exactMoveTurnsToRing(
                ct.gridId, m_input.sites[static_cast<std::size_t>(fc.enemySiteIdx)].tile, targetSq,
                ctMinR, ctMaxR, ct.movementPoints, nullptr, ctFwd);
            if (ctTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                return UNIFIED_PROD_UNREACHABLE_TURNS;
            return spawnTurn + 1 + ctTurns + (ct.canMoveAndFire ? 0 : 1);
        };

        const auto simulateDirectTarget1 = [&](std::uint16_t origIdx, double cov, std::int32_t prevStopTurn,
                                               FastCache::BaseT1Entry & entryOut) -> bool {
            const auto & te = meta.targetableEnemies[origIdx];
            const int ei = te.ei;
            const std::int32_t minFireCheck =
                std::max(spawnTurn + 1 + te.firstMoveTurns + te.minSetupTurn, te.earliestEngage + te.minSetupTurn);
            if (minFireCheck >= horizon)
                return false;
            const auto & enemy = m_input.enemies[static_cast<std::size_t>(ei)];
            const double remaining = enemyRemainingShare(enemy, cov);
            if (remaining <= 0.0)
                return false;
            const double uncovered = std::max(0.0, 1.0 - std::max(0.0, cov));
            const std::int32_t moveTurns = te.firstMoveTurns;
            const std::int32_t frontSlots = m_totalFrontDirectSlots > 0
                ? m_totalFrontDirectSlots : enemy.directAttackSlots;
            const bool congestedDirectChoke = isGroundDirect && !enemy.bypassesGroundScreen &&
                frontSlots > 0 && combatView.effDirectVehicles > frontSlots;
            const std::int32_t chokeQueueTurns = congestedDirectChoke
                ? ((combatView.effDirectVehicles - 1) / frontSlots)
                : 0;
            const std::int32_t fireTurn =
                std::max(spawnTurn + 1 + moveTurns + chokeQueueTurns, te.earliestEngage);
            if (fireTurn >= horizon)
                return false;

            const TilePoint bestSq = te.firstBestSq;
            double simHp = UNIFIED_PROD_FULL_HP;
            double simEnemyHp = enemy.hp * remaining;
            std::int32_t simTurn = fireTurn;
            const std::int32_t startSlotAmmo = ammoLeftForEnemy(ei);
            std::int32_t simAmmo = startSlotAmmo;
            double targetGain = 0.0;
            const auto & threatFromTurn = m_enemyThreatFromTurn[static_cast<std::size_t>(ei)];
            const double prevStream =
                (prevStopTurn > 0 && static_cast<std::size_t>(prevStopTurn) < threatFromTurn.size())
                ? static_cast<double>(threatFromTurn[static_cast<std::size_t>(prevStopTurn)]) : 0.0;
            const auto marginalThreatStream = [&](std::int32_t turn) -> double {
                const double baseStream =
                    (turn > 0 && static_cast<std::size_t>(turn) < threatFromTurn.size())
                    ? static_cast<double>(threatFromTurn[static_cast<std::size_t>(turn)]) : 0.0;
                return baseStream * uncovered + std::max(0.0, baseStream - prevStream) * (1.0 - uncovered);
            };
            static constexpr double MIN_THREAT_HP_NORM = 1e-9;
            const double threatHpNorm = std::max(MIN_THREAT_HP_NORM, remaining * UNIFIED_PROD_FULL_HP);
            if (moveTurns > 1 && !enemy.canMoveAndFire && enemy.maxRange >= 2)
            {
                if (te.eStrike > 0.0 && simEnemyHp > 0.0)
                {
                    const std::int32_t moveStep = std::max<std::int32_t>(1, tmpl.movementPoints);
                    const std::int32_t ringSpan = std::max<std::int32_t>(1, enemy.maxRange - enemy.minRange + 1);
                    std::int32_t forcedShots = ringSpan / moveStep;
                    if (siteTile != INVALID_TILE)
                    {
                        const std::int32_t aDist = manhattanDistance(enemy.tile, siteTile);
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
                        targetGain -= (static_cast<double>(unitCost) * dealtToUs) / UNIFIED_PROD_FULL_HP;
                    }
                }
            }
            else if (moveTurns > 1 && enemy.directAttackSlots > 1 && enemy.canMoveAndFire &&
                     enemyAttackTurnsToTile(static_cast<std::size_t>(ei), siteTile) < moveTurns)
            {
                if (te.eStrike > 0.0 && simEnemyHp > 0.0)
                {
                    const double dealtToUs = std::min(
                        simHp,
                        (te.eStrike * (simEnemyHp / UNIFIED_PROD_FULL_HP) * modelUnitDefenseFactor(tmpl, 0, simHp)) /
                            UNIFIED_PROD_HP_PERCENT_PER_STEP);
                    const double afterUs = std::max(0.0, simHp - dealtToUs);
                    const double usLoss = (static_cast<double>(unitCost) * dealtToUs) / UNIFIED_PROD_FULL_HP;
                    double cHp = 0.0;
                    double cCapGain = 0.0;
                    double cDenial = 0.0;
                    if (canDefenderCounter(enemy.minRange, tmpl.minRange, tmpl.maxRange, tmpl.canCounterOnRangeAttacks) &&
                        afterUs > 0.0)
                    {
                        cHp = te.counterDmg > 0.0
                            ? std::min(simEnemyHp,
                                       (te.counterDmg * (afterUs / UNIFIED_PROD_FULL_HP) *
                                        modelDefenderFactor(enemy, simEnemyHp)) /
                                           UNIFIED_PROD_HP_PERCENT_PER_STEP)
                            : 0.0;
                        cCapGain = te.speculativeUnbuiltAir
                            ? 0.0
                            : (static_cast<double>(enemy.replacementCost) * cHp) / UNIFIED_PROD_FULL_HP;
                        cDenial = marginalThreatStream(simTurn) * (cHp / threatHpNorm);
                    }
                    simHp = afterUs;
                    simEnemyHp = std::max(0.0, simEnemyHp - cHp);
                    targetGain += (cCapGain + cDenial - usLoss);
                }
            }
            bool coverCounterApplied = false;
            double minEnemyHpReached = simEnemyHp;
            double remainingCapHp = simEnemyHp;
            while (simTurn < horizon && simHp > 0.0 && simEnemyHp > 0.0 && simAmmo > 0)
            {
                if ((te.openFieldMobile || te.fasterFleeingEnemy) && simTurn > fireTurn)
                    break;
                const double scaledDmg =
                    te.baseDmg * (simHp / UNIFIED_PROD_FULL_HP) * modelDefenderFactor(enemy, simEnemyHp);
                const double dealtHp = std::min(simEnemyHp, scaledDmg / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                if (dealtHp <= 0.0)
                    break;
                const double afterEnemyHp = std::max(0.0, simEnemyHp - dealtHp);
                const double netProgressHp = std::max(0.0, minEnemyHpReached - afterEnemyHp);
                minEnemyHpReached = std::min(minEnemyHpReached, afterEnemyHp);
                const double creditedCapHp = std::min(remainingCapHp, dealtHp);
                remainingCapHp = std::max(0.0, remainingCapHp - creditedCapHp);
                const double enemyCapLoss = te.speculativeUnbuiltAir
                    ? 0.0
                    : (static_cast<double>(enemy.replacementCost) * creditedCapHp) / UNIFIED_PROD_FULL_HP;
                const double denialSaved = marginalThreatStream(simTurn) * (netProgressHp / threatHpNorm);
                double ourCounterLoss = 0.0;
                double retHp = 0.0;
                if (afterEnemyHp > 0.0 && te.retDmg > 0.0)
                {
                    const double ourDefF = modelUnitDefenseFactor(tmpl, 0, simHp);
                    const double scaledRet = te.retDmg * (afterEnemyHp / UNIFIED_PROD_FULL_HP) * ourDefF;
                    retHp = std::min(simHp, scaledRet / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                    ourCounterLoss = (static_cast<double>(unitCost) * retHp) / UNIFIED_PROD_FULL_HP;
                }
                const double stepNet = enemyCapLoss + denialSaved - ourCounterLoss;
                if (stepNet <= 0.0)
                    break;
                targetGain += stepNet;
                simEnemyHp = afterEnemyHp;
                simHp = std::max(0.0, simHp - retHp);
                if (simEnemyHp > 0.0)
                {
                    const double repSteps = enemyRepairSteps(enemy);
                    if (repSteps > 0.0)
                        simEnemyHp = std::min(UNIFIED_PROD_FULL_HP, simEnemyHp + repSteps);
                }
                if (!coverCounterApplied && te.retDmg <= 0.0 && simEnemyHp > 0.0)
                {
                    coverCounterApplied = true;
                    applyCoveringHardCounterAt(simHp, bestSq, ei, false, true, simTurn);
                }
                if (simHp > 0.0 && simEnemyHp > 0.0 && !(te.openFieldMobile || te.fasterFleeingEnemy) &&
                    enemy.canMoveAndFire && te.eStrike > 0.0 && simTurn + 1 < horizon)
                {
                    applyEnemyOwnTurnReply(
                        enemy, te.eStrike, te.counterDmg, te.speculativeUnbuiltAir,
                        marginalThreatStream(simTurn), threatHpNorm,
                        simHp, simEnemyHp, minEnemyHpReached, remainingCapHp, targetGain);
                }
                ++simTurn;
                --simAmmo;
            }
            if (!coverCounterApplied && targetGain > 0.0)
            {
                coverCounterApplied = true;
                applyCoveringHardCounterAt(simHp, bestSq, ei, false, true, fireTurn);
            }
            if (targetGain <= 0.0)
                return false;
            const std::int32_t turnsUsed = std::max<std::int32_t>(1, simTurn - (spawnTurn + 1));
            const double startEnemyHp = enemy.hp * remaining;
            entryOut.ei = ei;
            entryOut.origIdx = origIdx;
            entryOut.rate = targetGain / static_cast<double>(turnsUsed);
            entryOut.gain = targetGain;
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
        };

        while (curTurn < horizon && curHp > 0.0 && hasAnyAmmoLeft())
        {
            int bestEi = -1;
            double bestRate = 0.0;
            double bestGain = 0.0;
            double bestAfterHp = curHp;
            std::int32_t bestAfterScreenBodies = remScreenBodies;
            double bestClaimedFrac = 0.0;
            std::int32_t bestEndTurn = horizon;
            std::int32_t bestFireTurn = UNIFIED_PROD_UNREACHABLE_TURNS;
            std::int32_t bestAmmoSpent = 0;
            TilePoint bestEngageSq = INVALID_TILE;
            bool bestOpenFieldMobile = false;
            bool bestFromBoard = false;
            bool bestFromBoughtBoard = false;
            bool bestBoardScreened = false;

            bool hcCovDirty = false;
            if (firstTarget && !canUseCombatBoard && tmpl.canMoveAndFire)
            {
                for (const auto & hc : hardCounters)
                {
                    if (hc.netTradePositive)
                        continue;
                    const std::size_t uEj = static_cast<std::size_t>(hc.ej);
                    if (uEj < m_input.enemies.size() && m_input.enemies[uEj].isProjected)
                        continue;
                    const double c = (uEj < coverage.size() && coverage[uEj] > 0.0) ? coverage[uEj] : 0.0;
                    if (std::bit_cast<std::uint64_t>(c) != m_fast->baseEnemyCoverageBits[uEj])
                    {
                        hcCovDirty = true;
                        break;
                    }
                }
            }
            if (!hcCovDirty && firstTarget && !canUseCombatBoard && tmpl.canMoveAndFire)
            {
                const BaseT1Key t1Key{stKey, spawnTurn, combatView.effDirectVehicles};
                auto t1It = m_fast->baseT1Cache.find(t1Key);
                if (t1It == m_fast->baseT1Cache.end())
                {
                    std::vector<FastCache::BaseT1Entry> entries;
                    entries.reserve(waveTargetIdxList.size());
                    for (const std::uint16_t origIdx : waveTargetIdxList)
                    {
                        const std::size_t ei = static_cast<std::size_t>(meta.targetableEnemies[origIdx].ei);
                        const double bCov = ei < m_fast->baseEnemyCoverage.size() ? m_fast->baseEnemyCoverage[ei] : 0.0;
                        FastCache::BaseT1Entry entry;
                        if (simulateDirectTarget1(origIdx, bCov, horizon, entry))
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
                    bool isDirty = (std::bit_cast<std::uint64_t>(c) != m_fast->baseEnemyCoverageBits[ei]);
                    if (!isDirty && c > 0.0 && ei < threatStopTurns.size())
                    {
                        const std::int32_t st = threatStopTurns[ei];
                        if (st > 0 && st < horizon && static_cast<std::size_t>(st) < m_enemyThreatFromTurn[ei].size() &&
                            m_enemyThreatFromTurn[ei][static_cast<std::size_t>(st)] > 0)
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
                    bestRate = e.rate;
                    bestGain = e.gain;
                    bestAfterHp = e.afterHp;
                    bestClaimedFrac = e.claimedFrac;
                    bestEndTurn = e.endTurn;
                    bestFireTurn = e.fireTurn;
                    bestAmmoSpent = e.ammoSpent;
                    bestEngageSq = e.engageSq;
                    bestOpenFieldMobile = e.openFieldMobile;
                    bestEi = e.ei;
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
                        const std::int32_t prevStop =
                            ei < threatStopTurns.size() ? threatStopTurns[ei] : horizon;
                        FastCache::BaseT1Entry cand;
                        if (!simulateDirectTarget1(origIdx, cov, prevStop, cand))
                            continue;
                        if (cand.rate > bestRate ||
                            (cand.rate == bestRate && (cand.gain > bestGain ||
                             (cand.gain == bestGain && cand.origIdx < bestOrigIdx))))
                        {
                            bestRate = cand.rate;
                            bestGain = cand.gain;
                            bestAfterHp = cand.afterHp;
                            bestClaimedFrac = cand.claimedFrac;
                            bestEndTurn = cand.endTurn;
                            bestFireTurn = cand.fireTurn;
                            bestAmmoSpent = cand.ammoSpent;
                            bestEngageSq = cand.engageSq;
                            bestOpenFieldMobile = cand.openFieldMobile;
                            bestEi = cand.ei;
                            bestOrigIdx = cand.origIdx;
                        }
                    }
                }
            }
            else
            {
            const std::vector<std::pair<std::int32_t, TilePoint>> * curTarget2Moves =
                firstTarget ? nullptr : getTarget2Moves(curTile);
            for (const std::uint16_t teIdx : waveTargetIdxList)
            {
                const auto & te = meta.targetableEnemies[teIdx];
                const int ei = te.ei;
                if (engaged[static_cast<std::size_t>(ei)] != 0)
                    continue;
                const std::int32_t minFireCheck =
                    std::max(spawnTurn + 1 + te.firstMoveTurns + te.minSetupTurn, te.earliestEngage + te.minSetupTurn);
                if (minFireCheck >= horizon)
                    continue;
                const auto & enemy = m_input.enemies[static_cast<std::size_t>(ei)];
                const double cov = static_cast<std::size_t>(ei) < coverage.size()
                    ? coverage[static_cast<std::size_t>(ei)] : 0.0;
                const double remaining = enemyRemainingShare(enemy, cov);
                if (remaining <= 0.0)
                    continue;
                const double uncovered = std::max(0.0, 1.0 - std::max(0.0, cov));
                std::int32_t moveTurns = UNIFIED_PROD_UNREACHABLE_TURNS;
                TilePoint precomputedBestSq = INVALID_TILE;
                if (firstTarget)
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
                const std::int32_t chokeQueueTurns = congestedDirectChoke
                    ? ((combatView.effDirectVehicles - 1) / frontSlots)
                    : (congestedIndirect
                           ? (domainIndirectCount / indirectTargetCap)
                           : 0);
                const std::int32_t fireTurn =
                    std::max(curTurn + moveTurns + setupTurn + chokeQueueTurns, te.earliestEngage + setupTurn);
                if (fireTurn >= horizon)
                    continue;

                const TilePoint bestSq = firstTarget ? te.firstBestSq : precomputedBestSq;
                const TilePoint approachFrom = firstTarget ? siteTile : curTile;
                const double baseDmg = te.baseDmg;
                const double retDmg = te.retDmg;
                double simHp = curHp;
                double simEnemyHp = enemy.hp * remaining;
                std::int32_t simTurn = fireTurn;
                const std::int32_t startSlotAmmo = ammoLeftForEnemy(ei);
                std::int32_t simAmmo = startSlotAmmo;
                std::int32_t simScreenBodies = remScreenBodies;
                double targetGain = 0.0;
                const auto & threatFromTurn = m_enemyThreatFromTurn[static_cast<std::size_t>(ei)];
                const std::int32_t prevStopTurn =
                    static_cast<std::size_t>(ei) < threatStopTurns.size()
                    ? threatStopTurns[static_cast<std::size_t>(ei)] : horizon;
                const double prevStream =
                    (prevStopTurn > 0 && static_cast<std::size_t>(prevStopTurn) < threatFromTurn.size())
                    ? static_cast<double>(threatFromTurn[static_cast<std::size_t>(prevStopTurn)]) : 0.0;
                // Mirror claimedTurns for enemy threats: earlier stoppers earn the marginal delta without double-counting.
                const auto marginalThreatStream = [&](std::int32_t turn) -> double {
                    const double baseStream =
                        (turn > 0 && static_cast<std::size_t>(turn) < threatFromTurn.size())
                        ? static_cast<double>(threatFromTurn[static_cast<std::size_t>(turn)]) : 0.0;
                    return baseStream * uncovered + std::max(0.0, baseStream - prevStream) * (1.0 - uncovered);
                };
                static constexpr double MIN_THREAT_HP_NORM = 1e-9;
                const double threatHpNorm = std::max(MIN_THREAT_HP_NORM, remaining * UNIFIED_PROD_FULL_HP);
                // Unscreened indirects spending a setup turn absorb first strike before firing; sacrificial screens absorb E0 attackers at body cost.
                if (setupTurn > 0 && bestSq != INVALID_TILE)
                {
                    bool setupScreened = indirectProtectedByScreen;
                    if (indirectProtectedByScreen && !hasDirectParity && simulAttackers > 0)
                    {
                        if (simScreenBodies - simulAttackers >= reqScreenBodies)
                        {
                            targetGain -= static_cast<double>(simulAttackers) * static_cast<double>(minScreenUnitCost);
                            simScreenBodies -= simulAttackers;
                        }
                        else
                        {
                            setupScreened = false;
                        }
                    }
                    double bestAmbushLoss = 0.0;
                    double bestAmbushHpLoss = 0.0;
                    const std::int32_t ambushWindow = fireTurn - spawnTurn;
                    if (firstTarget)
                    {
                        const std::size_t ambEnd = static_cast<std::size_t>(te.ambushOff) + static_cast<std::size_t>(te.ambushLen);
                        for (std::size_t ai = te.ambushOff; ai < ambEnd; ++ai)
                        {
                            const auto & entry = meta.firstTargetAmbushPool[ai];
                            if (entry.unscreenedOnly && setupScreened)
                                continue;
                            if (entry.attackTurns > ambushWindow)
                                continue;
                            const std::size_t ej = static_cast<std::size_t>(entry.ej);
                            const double ambCov = ej < coverage.size() ? coverage[ej] : 0.0;
                            const double ambRem = std::max(0.0, 1.0 - std::max(0.0, ambCov));
                            if (ambRem <= 0.0)
                                continue;
                            const double ambHp = m_input.enemies[ej].hp * ambRem;
                            const double dealtToUs = std::min(
                                simHp,
                                (entry.strike * (ambHp / UNIFIED_PROD_FULL_HP) * modelUnitDefenseFactor(tmpl, 0, simHp)) /
                                    UNIFIED_PROD_HP_PERCENT_PER_STEP);
                            const double loss = (static_cast<double>(unitCost) * dealtToUs) / UNIFIED_PROD_FULL_HP;
                            if (loss > bestAmbushLoss)
                            {
                                bestAmbushLoss = loss;
                                bestAmbushHpLoss = dealtToUs;
                            }
                        }
                    }
                    else
                    {
                        const auto evalAmbushList = [&](const std::vector<FastCache::AmbushEnemyEntry> & list) {
                            for (const auto & entry : list)
                            {
                                const std::size_t ej = static_cast<std::size_t>(entry.ej);
                                const double ambCov = ej < coverage.size() ? coverage[ej] : 0.0;
                                const double ambRem = std::max(0.0, 1.0 - std::max(0.0, ambCov));
                                if (ambRem <= 0.0)
                                    continue;
                                if (enemyAttackTurnsToTile(ej, bestSq) > ambushWindow)
                                    continue;
                                const double ambHp = m_input.enemies[ej].hp * ambRem;
                                const double dealtToUs = std::min(
                                    simHp,
                                    (entry.strike * (ambHp / UNIFIED_PROD_FULL_HP) * modelUnitDefenseFactor(tmpl, 0, simHp)) /
                                        UNIFIED_PROD_HP_PERCENT_PER_STEP);
                                const double loss = (static_cast<double>(unitCost) * dealtToUs) / UNIFIED_PROD_FULL_HP;
                                if (loss > bestAmbushLoss)
                                {
                                    bestAmbushLoss = loss;
                                    bestAmbushHpLoss = dealtToUs;
                                }
                            }
                        };
                        evalAmbushList(ambushAlways);
                        if (!setupScreened)
                            evalAmbushList(ambushUnscreened);
                    }
                    simHp = std::max(0.0, simHp - bestAmbushHpLoss);
                    targetGain -= bestAmbushLoss;
                }
                else if (tmpl.canMoveAndFire && moveTurns > 1 && !enemy.canMoveAndFire && enemy.maxRange >= 2)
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
                            targetGain -= (static_cast<double>(unitCost) * dealtToUs) / UNIFIED_PROD_FULL_HP;
                        }
                    }
                }
                else if (tmpl.canMoveAndFire && moveTurns > 1 && enemy.directAttackSlots > 1 &&
                         enemy.canMoveAndFire &&
                         enemyAttackTurnsToTile(static_cast<std::size_t>(ei), approachFrom) < moveTurns)
                {
                    if (te.eStrike > 0.0 && simEnemyHp > 0.0)
                    {
                        const double dealtToUs = std::min(
                            simHp,
                            (te.eStrike * (simEnemyHp / UNIFIED_PROD_FULL_HP) * modelUnitDefenseFactor(tmpl, 0, simHp)) /
                                UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        const double afterUs = std::max(0.0, simHp - dealtToUs);
                        const double usLoss = (static_cast<double>(unitCost) * dealtToUs) / UNIFIED_PROD_FULL_HP;
                        double cHp = 0.0;
                        double cCapGain = 0.0;
                        double cDenial = 0.0;
                        if (canDefenderCounter(enemy.minRange, tmpl.minRange, tmpl.maxRange, tmpl.canCounterOnRangeAttacks) &&
                        afterUs > 0.0)
                        {
                            cHp = te.counterDmg > 0.0
                                ? std::min(simEnemyHp,
                                           (te.counterDmg * (afterUs / UNIFIED_PROD_FULL_HP) *
                                            modelDefenderFactor(enemy, simEnemyHp)) /
                                               UNIFIED_PROD_HP_PERCENT_PER_STEP)
                                : 0.0;
                            cCapGain = te.speculativeUnbuiltAir
                                ? 0.0
                                : (static_cast<double>(enemy.replacementCost) * cHp) / UNIFIED_PROD_FULL_HP;
                            cDenial = marginalThreatStream(simTurn) * (cHp / threatHpNorm);
                        }
                        simHp = afterUs;
                        simEnemyHp = std::max(0.0, simEnemyHp - cHp);
                        targetGain += (cCapGain + cDenial - usLoss);
                    }
                }
                bool coverCounterApplied = false;
                const bool indirectCanBeRetaliated = firstTarget
                    ? te.firstTargetIndirectRetaliates
                    : (!tmpl.canMoveAndFire && enemy.canMoveAndFire && bestSq != INVALID_TILE &&
                       (enemyAttackTurnsToTile(static_cast<std::size_t>(ei), bestSq) - enemy.spawnDelayTurns) <= 1);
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
                    const double enemyCapLoss = te.speculativeUnbuiltAir
                        ? 0.0
                        : (static_cast<double>(enemy.replacementCost) * creditedCapHp) / UNIFIED_PROD_FULL_HP;
                    const double denialSaved = marginalThreatStream(simTurn) * (netProgressHp / threatHpNorm);
                    double ourCounterLoss = 0.0;
                    double retHp = 0.0;
                    const bool needsFollowupEnemyTurn = afterEnemyHp > 0.0 && (!te.openFieldMobile || simTurn == fireTurn);
                    const bool screenIntactNow = indirectProtectedByScreen &&
                        (hasDirectParity || simScreenBodies - simulAttackers >= reqScreenBodies);
                    if (indirectProtectedByScreen && !hasDirectParity && needsFollowupEnemyTurn &&
                        !te.openFieldMobile && screenIntactNow &&
                        !enemy.bypassesGroundScreen && enemy.maxRange <= 1 && simulAttackers > 0)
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
                        ourCounterLoss = (static_cast<double>(unitCost) * retHp) / UNIFIED_PROD_FULL_HP;
                    }
                    else if (indirectCanBeRetaliated && afterEnemyHp > 0.0 &&
                             !(screenIntactNow && !enemy.bypassesGroundScreen && enemy.maxRange <= 1))
                    {
                        if (te.eStrike > 0.0)
                        {
                            const double ourDefF = modelUnitDefenseFactor(tmpl, 0, simHp);
                            const double scaledStrike = te.eStrike * (afterEnemyHp / UNIFIED_PROD_FULL_HP) * ourDefF;
                            retHp = std::min(simHp, scaledStrike / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                            ourCounterLoss += (static_cast<double>(unitCost) * retHp) / UNIFIED_PROD_FULL_HP;
                        }
                    }
                    const double stepNet = enemyCapLoss + denialSaved - ourCounterLoss;
                    if (stepNet <= 0.0 && (setupTurn == 0 || simTurn > fireTurn))
                        break;
                    targetGain += stepNet;
                    simEnemyHp = afterEnemyHp;
                    simHp = std::max(0.0, simHp - retHp);
                    if (simEnemyHp > 0.0)
                    {
                        const double repSteps = enemyRepairSteps(enemy);
                        if (repSteps > 0.0)
                            simEnemyHp = std::min(UNIFIED_PROD_FULL_HP, simEnemyHp + repSteps);
                    }
                    if (firstTarget && !coverCounterApplied && retDmg <= 0.0 && simEnemyHp > 0.0)
                    {
                        coverCounterApplied = true;
                        applyCoveringHardCounterAt(simHp, bestSq, ei, indirectProtectedByScreen, false, simTurn);
                    }
                    if (tmpl.canMoveAndFire && simHp > 0.0 && simEnemyHp > 0.0 &&
                        !(te.openFieldMobile || te.fasterFleeingEnemy) &&
                        enemy.canMoveAndFire && te.eStrike > 0.0 && simTurn + 1 < horizon)
                    {
                        applyEnemyOwnTurnReply(
                            enemy, te.eStrike, te.counterDmg, te.speculativeUnbuiltAir,
                            marginalThreatStream(simTurn), threatHpNorm,
                            simHp, simEnemyHp, minEnemyHpReached, remainingCapHp, targetGain);
                    }
                    ++simTurn;
                    --simAmmo;
                }
                if (firstTarget && !coverCounterApplied && targetGain > 0.0)
                {
                    coverCounterApplied = true;
                    applyCoveringHardCounterAt(simHp, bestSq, ei, indirectProtectedByScreen, false, fireTurn);
                }
                if (targetGain <= 0.0)
                    continue;
                const std::int32_t turnsUsed = std::max<std::int32_t>(1, simTurn - curTurn);
                const double rate = targetGain / static_cast<double>(turnsUsed);
                if (rate > bestRate || (rate == bestRate && targetGain > bestGain))
                {
                    bestRate = rate;
                    bestGain = targetGain;
                    bestAfterHp = simHp;
                    bestAfterScreenBodies = simScreenBodies;
                    const double startEnemyHp = enemy.hp * remaining;
                    bestClaimedFrac = enemy.hp > 0.0
                        ? std::max(0.0, std::min(remaining, (startEnemyHp - minEnemyHpReached) / enemy.hp))
                        : 0.0;
                    bestEndTurn = simTurn;
                    bestFireTurn = fireTurn;
                    bestAmmoSpent = startSlotAmmo - simAmmo;
                    bestEngageSq = bestSq;
                    bestOpenFieldMobile = te.openFieldMobile;
                    bestFromBoard = false;
                    bestEi = ei;
                }
            }
            if (canUseCombatBoard && (firstTarget || usedBoarding))
            {
                const auto evalBoardLeg = [&](const FastCache::WaitingTransportCombatLeg & bleg, bool fromBought) {
                    const int ei = static_cast<int>(bleg.enemyIdx);
                    if (engaged[bleg.enemyIdx] != 0 || bleg.enemyIdx >= m_input.enemies.size())
                        return;
                    const auto & enemy = m_input.enemies[bleg.enemyIdx];
                    const double cov = bleg.enemyIdx < coverage.size() ? coverage[bleg.enemyIdx] : 0.0;
                    const double remaining = enemyRemainingShare(enemy, cov);
                    if (remaining <= 0.0)
                        return;
                    const double uncovered = std::max(0.0, 1.0 - std::max(0.0, cov));
                    const bool boardScreened = indirectProtectedByScreen && bleg.destHasFriendlyScreen;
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
                        setupTurn = !tmpl.canMoveAndFire ? 1 : 0;
                    }
                    if (moveTurns >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        return;
                    const std::int32_t earliestEngage = enemy.spawnDelayTurns + 1;
                    const std::int32_t fireTurn =
                        std::max(curTurn + moveTurns + setupTurn, earliestEngage + setupTurn);
                    if (fireTurn >= horizon)
                        return;
                    double simHp = curHp;
                    double simEnemyHp = enemy.hp * remaining;
                    std::int32_t simTurn = fireTurn;
                    const std::int32_t startSlotAmmo = ammoLeftForEnemy(ei);
                    std::int32_t simAmmo = startSlotAmmo;
                    std::int32_t simScreenBodies = remScreenBodies;
                    double targetGain = 0.0;
                    const auto & threatFromTurn = m_enemyThreatFromTurn[bleg.enemyIdx];
                    const std::int32_t prevStopTurn =
                        bleg.enemyIdx < threatStopTurns.size() ? threatStopTurns[bleg.enemyIdx] : horizon;
                    const double prevStream =
                        (prevStopTurn > 0 && static_cast<std::size_t>(prevStopTurn) < threatFromTurn.size())
                        ? static_cast<double>(threatFromTurn[static_cast<std::size_t>(prevStopTurn)]) : 0.0;
                    const auto marginalThreatStream = [&](std::int32_t turn) -> double {
                        const double baseStream =
                            (turn > 0 && static_cast<std::size_t>(turn) < threatFromTurn.size())
                            ? static_cast<double>(threatFromTurn[static_cast<std::size_t>(turn)]) : 0.0;
                        return baseStream * uncovered + std::max(0.0, baseStream - prevStream) * (1.0 - uncovered);
                    };
                    static constexpr double MIN_THREAT_HP_NORM = 1e-9;
                    const double threatHpNorm = std::max(MIN_THREAT_HP_NORM, remaining * UNIFIED_PROD_FULL_HP);
                    if ((setupTurn > 0 || (firstTarget && !tmpl.canMoveAndFire)) && bestSq != INVALID_TILE)
                    {
                        bool setupScreened = boardScreened;
                        if (boardScreened && !hasDirectParity && simulAttackers > 0)
                        {
                            if (simScreenBodies - simulAttackers >= reqScreenBodies)
                            {
                                targetGain -= static_cast<double>(simulAttackers) * static_cast<double>(minScreenUnitCost);
                                simScreenBodies -= simulAttackers;
                            }
                            else
                            {
                                setupScreened = false;
                            }
                        }
                        double bestAmbushLoss = 0.0;
                        double bestAmbushHpLoss = 0.0;
                        const std::int32_t ambushWindow = fireTurn - spawnTurn;
                        const auto evalAmbushList = [&](const std::vector<FastCache::AmbushEnemyEntry> & list) {
                            for (const auto & entry : list)
                            {
                                const std::size_t ej = static_cast<std::size_t>(entry.ej);
                                const double ambCov = ej < coverage.size() ? coverage[ej] : 0.0;
                                const double ambRem = std::max(0.0, 1.0 - std::max(0.0, ambCov));
                                if (ambRem <= 0.0 || enemyAttackTurnsToTile(ej, bestSq) > ambushWindow)
                                    continue;
                                const double ambHp = m_input.enemies[ej].hp * ambRem;
                                const double dealtToUs = std::min(
                                    simHp,
                                    (entry.strike * (ambHp / UNIFIED_PROD_FULL_HP) * modelUnitDefenseFactor(tmpl, 0, simHp)) /
                                        UNIFIED_PROD_HP_PERCENT_PER_STEP);
                                const double loss = (static_cast<double>(unitCost) * dealtToUs) / UNIFIED_PROD_FULL_HP;
                                if (loss > bestAmbushLoss)
                                {
                                    bestAmbushLoss = loss;
                                    bestAmbushHpLoss = dealtToUs;
                                }
                            }
                        };
                        evalAmbushList(ambushAlways);
                        if (!setupScreened)
                            evalAmbushList(ambushUnscreened);
                        simHp = std::max(0.0, simHp - bestAmbushHpLoss);
                        targetGain -= bestAmbushLoss;
                    }
                    else if (tmpl.canMoveAndFire && approachFrom != INVALID_TILE && !enemy.canMoveAndFire && enemy.maxRange >= 2)
                    {
                        const std::int32_t aDist = manhattanDistance(enemy.tile, approachFrom);
                        if (aDist >= enemy.minRange && aDist <= enemy.maxRange && bleg.eStrike > 0.0 && simEnemyHp > 0.0)
                        {
                            const double dealtToUs = std::min(
                                simHp,
                                (bleg.eStrike * (simEnemyHp / UNIFIED_PROD_FULL_HP) * modelUnitDefenseFactor(tmpl, 0, simHp)) /
                                    UNIFIED_PROD_HP_PERCENT_PER_STEP);
                            simHp = std::max(0.0, simHp - dealtToUs);
                            targetGain -= (static_cast<double>(unitCost) * dealtToUs) / UNIFIED_PROD_FULL_HP;
                        }
                    }
                    bool coverCounterApplied = false;
                    const bool indirectCanBeRetaliated = firstTarget
                        ? bleg.firstTargetIndirectRetaliates
                        : (!tmpl.canMoveAndFire && enemy.canMoveAndFire && bestSq != INVALID_TILE &&
                           (enemyAttackTurnsToTile(bleg.enemyIdx, bestSq) - enemy.spawnDelayTurns) <= 1);
                    double minEnemyHpReached = simEnemyHp;
                    double remainingCapHp = simEnemyHp;
                    while (simTurn < horizon && simHp > 0.0 && simEnemyHp > 0.0 && simAmmo > 0)
                    {
                        if ((bleg.openFieldMobile || bleg.fasterFleeingEnemy) && simTurn > fireTurn)
                            break;
                        const double scaledDmg =
                            bleg.baseDmg * (simHp / UNIFIED_PROD_FULL_HP) * modelDefenderFactor(enemy, simEnemyHp);
                        const double dealtHp = std::min(simEnemyHp, scaledDmg / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        if (dealtHp <= 0.0)
                            break;
                        const double afterEnemyHp = std::max(0.0, simEnemyHp - dealtHp);
                        const double netProgressHp = std::max(0.0, minEnemyHpReached - afterEnemyHp);
                        minEnemyHpReached = std::min(minEnemyHpReached, afterEnemyHp);
                        const double creditedCapHp = std::min(remainingCapHp, dealtHp);
                        remainingCapHp = std::max(0.0, remainingCapHp - creditedCapHp);
                        const double enemyCapLoss = bleg.speculativeUnbuiltAir
                            ? 0.0
                            : (static_cast<double>(enemy.replacementCost) * creditedCapHp) / UNIFIED_PROD_FULL_HP;
                        const double denialSaved = marginalThreatStream(simTurn) * (netProgressHp / threatHpNorm);
                        double ourCounterLoss = 0.0;
                        double retHp = 0.0;
                        const std::int32_t attackDist = bestSq != INVALID_TILE
                            ? std::max<std::int32_t>(tmpl.minRange, manhattanDistance(bestSq, enemy.tile))
                            : tmpl.minRange;
                        if (canDefenderCounter(attackDist, enemy.minRange, enemy.maxRange, enemy.canCounterOnRangeAttacks) &&
                            afterEnemyHp > 0.0 && bleg.retDmg > 0.0)
                        {
                            const double ourDefF = modelUnitDefenseFactor(tmpl, 0, simHp);
                            const double scaledRet = bleg.retDmg * (afterEnemyHp / UNIFIED_PROD_FULL_HP) * ourDefF;
                            retHp = std::min(simHp, scaledRet / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                            ourCounterLoss = (static_cast<double>(unitCost) * retHp) / UNIFIED_PROD_FULL_HP;
                        }
                        else if (indirectCanBeRetaliated && afterEnemyHp > 0.0 && bleg.eStrike > 0.0)
                        {
                            const double ourDefF = modelUnitDefenseFactor(tmpl, 0, simHp);
                            const double scaledStrike = bleg.eStrike * (afterEnemyHp / UNIFIED_PROD_FULL_HP) * ourDefF;
                            retHp = std::min(simHp, scaledStrike / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                            ourCounterLoss += (static_cast<double>(unitCost) * retHp) / UNIFIED_PROD_FULL_HP;
                        }
                        const double stepNet = enemyCapLoss + denialSaved - ourCounterLoss;
                        if (stepNet <= 0.0 && (setupTurn == 0 || simTurn > fireTurn))
                            break;
                        targetGain += stepNet;
                        simEnemyHp = afterEnemyHp;
                        simHp = std::max(0.0, simHp - retHp);
                        if (simEnemyHp > 0.0)
                        {
                            const double repSteps = enemyRepairSteps(enemy);
                            if (repSteps > 0.0)
                                simEnemyHp = std::min(UNIFIED_PROD_FULL_HP, simEnemyHp + repSteps);
                        }
                        if (firstTarget && !coverCounterApplied && bleg.retDmg <= 0.0 && simEnemyHp > 0.0)
                        {
                            coverCounterApplied = true;
                            applyCoveringHardCounterAt(simHp, bestSq, ei, boardScreened, false, simTurn);
                        }
                        if (tmpl.canMoveAndFire && simHp > 0.0 && simEnemyHp > 0.0 &&
                            !(bleg.openFieldMobile || bleg.fasterFleeingEnemy) &&
                            enemy.canMoveAndFire && bleg.eStrike > 0.0 && simTurn + 1 < horizon)
                        {
                            applyEnemyOwnTurnReply(
                                enemy, bleg.eStrike, bleg.counterDmg, bleg.speculativeUnbuiltAir,
                                marginalThreatStream(simTurn), threatHpNorm,
                                simHp, simEnemyHp, minEnemyHpReached, remainingCapHp, targetGain);
                        }
                        ++simTurn;
                        --simAmmo;
                    }
                    if (firstTarget && !coverCounterApplied && targetGain > 0.0)
                    {
                        coverCounterApplied = true;
                        applyCoveringHardCounterAt(simHp, bestSq, ei, boardScreened, false, fireTurn);
                    }
                    if (targetGain <= 0.0)
                        return;
                    const std::int32_t turnsUsed = std::max<std::int32_t>(1, simTurn - curTurn);
                    const double rate = targetGain / static_cast<double>(turnsUsed);
                    if (rate > bestRate || (rate == bestRate && targetGain > bestGain))
                    {
                        bestRate = rate;
                        bestGain = targetGain;
                        bestAfterHp = simHp;
                        bestAfterScreenBodies = simScreenBodies;
                        const double startEnemyHp = enemy.hp * remaining;
                        bestClaimedFrac = enemy.hp > 0.0
                            ? std::max(0.0, std::min(remaining, (startEnemyHp - minEnemyHpReached) / enemy.hp))
                            : 0.0;
                        bestEndTurn = simTurn;
                        bestFireTurn = fireTurn;
                        bestAmmoSpent = startSlotAmmo - simAmmo;
                        bestEngageSq = bestSq;
                        bestOpenFieldMobile = bleg.openFieldMobile;
                        bestFromBoard = firstTarget;
                        bestFromBoughtBoard = firstTarget && fromBought;
                        bestBoardScreened = boardScreened;
                        bestEi = ei;
                    }
                };
                if (effCombatBoardMask.test(0) &&
                    stKey < m_fast->waitingTransportCombatBySiteTmpl.size())
                {
                    for (const auto & bleg : m_fast->waitingTransportCombatBySiteTmpl[stKey])
                        evalBoardLeg(bleg, false);
                }
                const bool hasBoughtActive = ((effCombatBoardMask.lo >> 1) != 0ULL) || !effCombatBoardMask.hi.empty();
                if (hasBoughtActive && stKey < m_fast->boughtTransportCombatBySiteTmpl.size())
                {
                    for (const auto & bleg : m_fast->boughtTransportCombatBySiteTmpl[stKey])
                    {
                        if (bleg.sourceSiteIdx >= 0 &&
                            effCombatBoardMask.test(static_cast<std::size_t>(bleg.sourceSiteIdx) + 1))
                        {
                            evalBoardLeg(bleg, true);
                        }
                    }
                }
            }
            }
            if (bestEi < 0 || bestGain <= 0.0)
                break;
            if (firstTarget)
            {
                firstFireTurn = bestFireTurn;
                firstEngageSq = bestEngageSq != INVALID_TILE ? bestEngageSq
                                                             : m_input.enemies[static_cast<std::size_t>(bestEi)].tile;
                firstTargetEi = bestEi;
                const auto & fEnemy = m_input.enemies[static_cast<std::size_t>(bestEi)];
                const double fCov = static_cast<std::size_t>(bestEi) < coverage.size()
                    ? coverage[static_cast<std::size_t>(bestEi)] : 0.0;
                firstTargetKilled = bestClaimedFrac >= enemyRemainingShare(fEnemy, fCov) && bestEndTurn == bestFireTurn + 1;
                usedBoarding = bestFromBoard;
                usedBoughtBoarding = bestFromBoughtBoard;
                usedBoardScreened = bestBoardScreened;
                if (usedBoarding && !boardFactoryCountersBuilt && firstEngageSq != INVALID_TILE)
                {
                    boardFactoryCountersBuilt = true;
                    const std::int32_t arriveTurns = std::max<std::int32_t>(1, firstFireTurn - spawnTurn);
                    for (int eSiteIdx = 0; eSiteIdx < static_cast<int>(m_fast->siteCount); ++eSiteIdx)
                    {
                        const auto & eSite = m_input.sites[static_cast<std::size_t>(eSiteIdx)];
                        if (eSite.owner != OwnerSign::Enemy || eSite.buildableTemplateIndices.empty())
                            continue;
                        const MilliFunds baseSiteBudget =
                            eSite.ownerAvailableFunds > 0 ? eSite.ownerAvailableFunds : m_input.nextTurnIncome;
                        const MilliFunds netPerTurn = eSite.ownerNetPerTurnIncome > 0 ? eSite.ownerNetPerTurnIncome : 0;
                        const MilliFunds siteBudget = baseSiteBudget +
                            static_cast<MilliFunds>(std::max<std::int32_t>(0, arriveTurns - 1)) * netPerTurn;
                        const MilliFunds counterOwnerIncome =
                            eSite.ownerIncome > 0 ? eSite.ownerIncome : m_input.nextTurnIncome;
                        for (const int cti : eSite.buildableTemplateIndices)
                        {
                            if (cti < 0 || cti >= static_cast<int>(m_fast->tmplCount))
                                continue;
                            const auto & ct = m_input.templates[static_cast<std::size_t>(cti)];
                            const bool withinEqualCost = ct.cost <= tmpl.cost;
                            const bool affordableHardCounter = ct.bypassesGroundDefense == tmpl.bypassesGroundDefense &&
                                ct.cost <= tmpl.cost * 2 &&
                                counterOwnerIncome > 0 && ct.cost <= counterOwnerIncome;
                            const bool affordableIndirectCounter = !ct.canMoveAndFire && ct.maxRange >= 2 && withinEqualCost;
                            if (!ct.hasWeapons || (!ct.canMoveAndFire && !affordableIndirectCounter) ||
                                ct.canCapture || ct.cost <= 0 || ct.movementPoints <= 0 ||
                                (!withinEqualCost && !affordableHardCounter))
                            {
                                continue;
                            }
                            const bool isAirVsGround = !tmpl.bypassesGroundDefense && ct.bypassesGroundDefense;
                            if (isAirVsGround && m_input.enemyAirCapital <= 0)
                                continue;
                            const bool isStealthCounter = ct.isStealthCapable;
                            if (isStealthCounter && m_input.enemySubCapital <= 0)
                                continue;
                            if (siteBudget > 0 && ct.cost > siteBudget)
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
                            const std::vector<std::int32_t> * ctFwd =
                                (ct.gridId >= 0 && ct.gridId < static_cast<int>(m_input.grids.size()))
                                ? getSiteForward(ct.gridId, eSiteIdx) : nullptr;
                            const std::int32_t ctMinR = std::max<std::int32_t>(1, ct.minRange);
                            const std::int32_t ctMaxR = std::max(ctMinR, ct.maxRange);
                            const std::int32_t ctTurnsToEngage = exactMoveTurnsToRing(
                                ct.gridId, m_input.sites[static_cast<std::size_t>(eSiteIdx)].tile, firstEngageSq,
                                ctMinR, ctMaxR, ct.movementPoints, nullptr, ctFwd);
                            if (ctTurnsToEngage >= UNIFIED_PROD_UNREACHABLE_TURNS)
                                continue;
                            const double myDmg = tmpl.baseDamageVsTemplate[static_cast<std::size_t>(cti)];
                            const double ctRet =
                                canDefenderCounter(tmpl.minRange, ct.minRange, ct.maxRange, ct.canCounterOnRangeAttacks)
                                ? std::max(0.0, ctStrike) : 0.0;
                            const double myCounter =
                                (tmpl.hasWeapons &&
                                 canDefenderCounter(ct.minRange, tmpl.minRange, tmpl.maxRange, tmpl.canCounterOnRangeAttacks))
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
                            const double myTrade = modelFirstStrikeNetTrade(tmpl, ctEnemy, myDmg, ctRet, tmpl.minRange);
                            if (!withinEqualCost && myTrade > 0.0)
                                continue;
                            const double ctThreat =
                                modelEnemyFirstStrikeNetThreat(tmpl, ctEnemy, ctStrike, myCounter, ct.minRange);
                            const double rawExcess = std::max(0.0, ctThreat - std::max(0.0, myTrade));
                            const double ctHitHp = ctThreat > 0.0
                                ? std::min(UNIFIED_PROD_FULL_HP, ctStrike / UNIFIED_PROD_HP_PERCENT_PER_STEP)
                                : 0.0;
                            if (rawExcess <= 0.0 && ctHitHp <= 0.0)
                                continue;
                            const MilliFunds aaThresh = isAirVsGround ? (m_input.enemyAirCapital + ct.cost / 2) : -1;
                            const MilliFunds subThresh = isStealthCounter ? (m_input.enemySubCapital + ct.cost / 2) : -1;
                            const bool isGroundCounterVsAir =
                                tmpl.bypassesGroundDefense && !ct.bypassesGroundDefense &&
                                (ct.unitType & GameEnums::UnitType_Naval) == 0;
                            const MilliFunds groundDeterThresh =
                                isGroundCounterVsAir ? (m_input.enemyDirectCapital + ct.cost / 2) : -1;
                            boardFactoryCounters.push_back({
                                firstFireTurn + ctTurnsToEngage,
                                aaThresh,
                                subThresh,
                                !ct.bypassesGroundDefense && !ct.isStealthCapable && ct.maxRange <= 1,
                                rawExcess,
                                arriveTurns + 1 + ctTurnsToEngage + (ct.canMoveAndFire ? 0 : 1),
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
            }
            firstTarget = false;
            ++targetsEngaged;
            engaged[static_cast<std::size_t>(bestEi)] = 1;
            if (bestClaimedFrac > 0.0)
                claimedCoverage.push_back({static_cast<std::size_t>(bestEi), bestClaimedFrac, bestFireTurn});
            totalOffense += bestGain;
            curTurn = bestEndTurn;
            curHp = bestAfterHp;
            remScreenBodies = bestAfterScreenBodies;
            const std::uint8_t usedSlot = slotForEnemy(bestEi);
            if (usedSlot == 1)
                remAmmo1 = std::max<std::int32_t>(0, remAmmo1 - bestAmmoSpent);
            else if (usedSlot == 2)
                remAmmo2 = std::max<std::int32_t>(0, remAmmo2 - bestAmmoSpent);
            else
                remAmmo = std::max<std::int32_t>(0, remAmmo - bestAmmoSpent);
            curTile = bestEngageSq != INVALID_TILE ? bestEngageSq
                                                   : m_input.enemies[static_cast<std::size_t>(bestEi)].tile;
            // Between targets, unengaged live enemy counters and affordable enemy factory counters strip curHp on their enemy turn.
            if (curHp > 0.0 && curTurn < horizon)
            {
                const bool effScreenedChain = usedBoarding ? usedBoardScreened : indirectProtectedByScreen;
                if (curTile != INVALID_TILE && (!dyn.inHorizonCounterIndices.empty() || usedBoarding))
                {
                    int bestReplyEi = -1;
                    double bestReplyHit = 0.0;
                    bool bestReplyTookCounter = true;
                    const auto considerReplyEnemy = [&](std::size_t rei, double eStrike, double ourCounter,
                                                        double preNetTrade, bool skipScreened) {
                        if (rei >= static_cast<std::size_t>(enemyCount) || engaged[rei] != 0)
                            return;
                        if (effScreenedChain && skipScreened)
                            return;
                        if (replyUsedMask.test(rei))
                            return;
                        const auto & rep = m_input.enemies[rei];
                        if (rep.hp <= 0.0 || rep.isProjected || rep.replacementCost <= 0 || eStrike <= 0.0)
                            return;
                        const std::int32_t tCounter = enemyAttackTurnsToTile(rei, curTile);
                        // Target 1's immediate 1-turn hard counters were already applied in applyCoveringHardCounterAt.
                        if (targetsEngaged == 1 && tCounter <= COVER_HARD_COUNTER_RADIUS_TURNS && preNetTrade <= 0.0)
                            return;
                        if (tCounter >= UNIFIED_PROD_UNREACHABLE_TURNS || curTurn < tCounter)
                            return;
                        const double cov = (rei < coverage.size() && coverage[rei] > 0.0) ? coverage[rei] : 0.0;
                        const double rem = enemyRemainingShare(rep, cov);
                        if (rem <= 0.0)
                            return;
                        const double effEnemyHp = rep.hp * rem;
                        if (inlineEnemyFirstStrikeNetThreatAtHp(
                                tmpl, rep, curHp, effEnemyHp, eStrike, ourCounter, rep.minRange,
                                m_input.useAdvanceWars4DamageFormula, m_input.terrainDefensePerStarPct,
                                m_input.hpDefenseReduction) <= 0.0)
                        {
                            return;
                        }
                        const double hit = std::min(
                            curHp, (eStrike * (effEnemyHp / UNIFIED_PROD_FULL_HP)) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        if (hit > bestReplyHit)
                        {
                            bestReplyHit = hit;
                            bestReplyEi = static_cast<int>(rei);
                            const double afterUs = std::max(0.0, curHp - hit);
                            bestReplyTookCounter = afterUs > 0.0 && ourCounter > 0.0 && tmpl.hasWeapons &&
                                canDefenderCounter(rep.minRange, tmpl.minRange, tmpl.maxRange,
                                                   tmpl.canCounterOnRangeAttacks);
                        }
                    };
                    if (!usedBoarding)
                    {
                        for (const std::uint16_t ci : dyn.inHorizonCounterIndices)
                        {
                            const auto & ce = meta.counterEnemies[ci];
                            considerReplyEnemy(ce.ei, ce.enemyStrike, ce.ourCounter,
                                               ce.preNetTrade, ce.skippedWhenScreened);
                        }
                    }
                    else
                    {
                        for (std::size_t rei = 0; rei < static_cast<std::size_t>(enemyCount); ++rei)
                        {
                            const auto & rep = m_input.enemies[rei];
                            if (rep.hp <= 0.0 || rep.isProjected || rep.replacementCost <= 0)
                                continue;
                            const double eStrike = (rei < tmpl.enemyFirstStrikeVsMe.size() &&
                                                    enemyCanStrikeTemplate(tmpl, rei, rep))
                                ? tmpl.enemyFirstStrikeVsMe[rei] : 0.0;
                            if (eStrike <= 0.0)
                                continue;
                            const double ourCounter = rei < tmpl.counterDamageWhenStruck.size()
                                ? tmpl.counterDamageWhenStruck[rei] : 0.0;
                            const double baseDmg = rei < tmpl.baseDamageVsEnemy.size()
                                ? tmpl.baseDamageVsEnemy[rei] : -1.0;
                            const double retDmg = rei < tmpl.returnDamageFromEnemy.size()
                                ? tmpl.returnDamageFromEnemy[rei] : 0.0;
                            const double preNetTrade = baseDmg > 0.0
                                ? modelFirstStrikeNetTrade(tmpl, rep, baseDmg, retDmg, tmpl.minRange) : 0.0;
                            considerReplyEnemy(rei, eStrike, ourCounter, preNetTrade,
                                               !rep.bypassesGroundScreen && rep.maxRange <= 1);
                        }
                    }
                    if (bestReplyEi >= 0 && bestReplyHit > 0.0)
                    {
                        curHp = std::max(0.0, curHp - bestReplyHit);
                        // Only mark countered enemies as spent; uncountered hitters (0 counter-fire) strike again next enemy turn.
                        if (bestReplyTookCounter)
                            replyUsedMask.set(static_cast<std::size_t>(bestReplyEi));
                    }
                }
                if (!factoryCounterApplied && curHp > 0.0 &&
                    (stKey < sc.factoryCounters.size() || !boardFactoryCounters.empty()))
                {
                    double worstFcHit = 0.0;
                    const auto scanFactoryReply = [&](const std::vector<FastCache::FactoryCounterEntry> & fcVec) {
                        for (const auto & fc : fcVec)
                        {
                            if (fc.strikeHitHp <= 0.0 || 1 + fc.sReachTurns >= horizon)
                                continue;
                            if (effScreenedChain && fc.skippedWhenScreened)
                                continue;
                            if (fc.airAaThreshold >= 0 && friendlyAntiAirCapital >= fc.airAaThreshold)
                                continue;
                            if (fc.subAntiSubThreshold >= 0 && effNaval.antiSubCapital >= fc.subAntiSubThreshold)
                                continue;
                            if (fc.groundDeterThreshold >= 0 && friendlyDirectCapital >= fc.groundDeterThreshold)
                                continue;
                            if (fc.isAntiStealthCounterVsStealth)
                            {
                                const MilliFunds stealthPlusPrey =
                                    effNaval.stealthCapital + fc.existingNonStealthPreyCap;
                                if (stealthPlusPrey <= 0 ||
                                    (fc.stealthVulnThreshold >= 0 && stealthPlusPrey <= fc.stealthVulnThreshold))
                                {
                                    continue;
                                }
                            }
                            const std::int32_t arriveAtSq =
                                factoryCounterArriveAtTile(fc, curTile) + (fc.isAntiStealthCounterVsStealth ? 1 : 0);
                            if (arriveAtSq >= horizon || curTurn < arriveAtSq)
                                continue;
                            if (fc.strikeHitHp > worstFcHit)
                                worstFcHit = fc.strikeHitHp;
                        }
                    };
                    if (stKey < sc.factoryCounters.size())
                        scanFactoryReply(sc.factoryCounters[stKey]);
                    if (!boardFactoryCounters.empty())
                        scanFactoryReply(boardFactoryCounters);
                    if (worstFcHit > 0.0)
                    {
                        curHp = std::max(0.0, curHp - std::min(curHp, worstFcHit));
                        factoryCounterApplied = true;
                    }
                }
            }
            if (bestOpenFieldMobile && !tmpl.canMoveAndFire &&
                !(usedBoarding ? usedBoardScreened : indirectProtectedByScreen))
                break;
        }

        // Screened or terrain-protected indirects deny contested unowned/enemy properties and protect threatened own sites (turn-conserved).
        double combatOffense = totalOffense;
        double zoneDenialOffense = 0.0;
        if (isIndirect && (!m_input.properties.empty() || !m_input.ownStrategicLoss.empty()))
        {
            if (stKey < m_fast->indirectZoneTargets.size())
            {
                double bestPostCombatZone = 0.0;
                std::int32_t bestPostCombatTurn = UNIFIED_PROD_UNREACHABLE_TURNS;
                double bestFullZone = 0.0;
                std::int32_t bestFullZoneTurn = UNIFIED_PROD_UNREACHABLE_TURNS;
                const double postCombatHpFrac = curHp > 0.0 ? (curHp / UNIFIED_PROD_FULL_HP) : 0.0;
                for (const auto & zt : m_fast->indirectZoneTargets[stKey])
                {
                    const std::int32_t moveT =
                        indirectProtectedByScreen ? zt.bestTurnsScreened : zt.bestTurnsUnscreened;
                    if (moveT >= UNIFIED_PROD_UNREACHABLE_TURNS)
                        continue;
                    const std::int32_t zoneTurn = spawnTurn + 1 + moveT + 1;
                    if (zoneTurn >= horizon)
                        continue;
                    const double fullRemFrac = static_cast<double>(horizon - zoneTurn) / static_cast<double>(horizon);
                    const double fullDenial =
                        (zt.fullHorizonStake * fullRemFrac) / static_cast<double>(1 + friendlyIndirectCount);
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
                    const double remFrac = static_cast<double>(horizon - effZoneTurn) / static_cast<double>(horizon);
                    const double postDenial =
                        (zt.fullHorizonStake * remFrac * postCombatHpFrac) /
                        static_cast<double>(1 + friendlyIndirectCount);
                    if (postDenial > bestPostCombatZone)
                    {
                        bestPostCombatZone = postDenial;
                        bestPostCombatTurn = effZoneTurn;
                    }
                }
                if (bestFullZone > combatOffense + bestPostCombatZone)
                {
                    combatOffense = 0.0;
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

        if (firstFireTurn >= UNIFIED_PROD_UNREACHABLE_TURNS && fallbackMoveTurns < UNIFIED_PROD_UNREACHABLE_TURNS)
            firstFireTurn = spawnTurn + 1 + fallbackMoveTurns + (tmpl.canMoveAndFire ? 0 : 1);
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
        const bool effIndirectScreened = usedBoarding ? usedBoardScreened : indirectProtectedByScreen;
        double maxCounterRisk = 0.0;
        for (std::size_t idx = 0; idx < dyn.inHorizonCounterIndices.size(); ++idx)
        {
            const auto & ce = meta.counterEnemies[dyn.inHorizonCounterIndices[idx]];
            if (effIndirectScreened && ce.skippedWhenScreened)
                continue;
            if (ce.needsEngageCheck)
            {
                const std::int32_t enemyTurnsToEngage = firstEngageSq != INVALID_TILE
                    ? enemyAttackTurnsToTile(ce.ei, firstEngageSq)
                    : ce.enemyTurnsToUs;
                const bool coversEngagement =
                    enemyTurnsToEngage <= 1 || (ce.preNetTrade <= 0.0 && enemyTurnsToEngage <= 2);
                if (!coversEngagement)
                    continue;
            }
            const double cov = (ce.ei < coverage.size() && coverage[ce.ei] > 0.0) ? coverage[ce.ei] : 0.0;
            if (std::bit_cast<std::uint64_t>(cov) == m_fast->baseEnemyCoverageBits[ce.ei])
            {
                maxCounterRisk = std::max(maxCounterRisk, dyn.baseCounterThreat[idx]);
                continue;
            }
            const auto & enemy = m_input.enemies[ce.ei];
            const double remaining = enemyRemainingShare(enemy, cov);
            double counterThreat = 0.0;
            if (remaining > 0.0)
            {
                const double threat = inlineEnemyFirstStrikeNetThreat(
                    tmpl, enemy, enemy.hp * remaining, ce.enemyStrike, ce.ourCounter, enemy.minRange,
                    m_input.useAdvanceWars4DamageFormula, m_input.terrainDefensePerStarPct,
                    m_input.hpDefenseReduction);
                if ((ce.hasEnemyPos && ce.enemyTurnsToUs < ce.eReachTurns) || !enemy.canMoveAndFire)
                    counterThreat = threat;
                else
                    counterThreat = std::max(0.0, threat - std::max(0.0, ce.preNetTrade));
            }
            maxCounterRisk = std::max(maxCounterRisk, counterThreat);
        }
        if (usedBoarding && firstEngageSq != INVALID_TILE)
        {
            for (std::size_t ei = 0; ei < m_input.enemies.size(); ++ei)
            {
                const auto & enemy = m_input.enemies[ei];
                if (enemy.hp <= 0.0 || enemy.isProjected || enemy.replacementCost <= 0)
                    continue;
                if (usedBoardScreened && !enemy.bypassesGroundScreen && enemy.maxRange <= 1)
                    continue;
                const double eStrike = (ei < tmpl.enemyFirstStrikeVsMe.size() && enemyCanStrikeTemplate(tmpl, ei, enemy))
                    ? tmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                if (eStrike <= 0.0)
                    continue;
                const double ourCounter = ei < tmpl.counterDamageWhenStruck.size() ? tmpl.counterDamageWhenStruck[ei] : 0.0;
                const double baseDmg = ei < tmpl.baseDamageVsEnemy.size() ? tmpl.baseDamageVsEnemy[ei] : -1.0;
                const double retDmg = ei < tmpl.returnDamageFromEnemy.size() ? tmpl.returnDamageFromEnemy[ei] : 0.0;
                const double preNetTrade = baseDmg > 0.0
                    ? modelFirstStrikeNetTrade(tmpl, enemy, baseDmg, retDmg, tmpl.minRange) : 0.0;
                const std::int32_t turnsToEngage = enemyAttackTurnsToTile(ei, firstEngageSq);
                if (!(turnsToEngage <= 1 || (preNetTrade <= 0.0 && turnsToEngage <= 2)))
                    continue;
                const double cov = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
                const double remaining = enemyRemainingShare(enemy, cov);
                if (remaining <= 0.0)
                    continue;
                const double threat = inlineEnemyFirstStrikeNetThreat(
                    tmpl, enemy, enemy.hp * remaining, eStrike, ourCounter, enemy.minRange,
                    m_input.useAdvanceWars4DamageFormula, m_input.terrainDefensePerStarPct,
                    m_input.hpDefenseReduction);
                const double counterThreat = !enemy.canMoveAndFire
                    ? threat : std::max(0.0, threat - std::max(0.0, preNetTrade));
                maxCounterRisk = std::max(maxCounterRisk, counterThreat);
            }
        }
        const auto scanFactoryRisk = [&](const std::vector<FastCache::FactoryCounterEntry> & fcVec) {
            for (const auto & fc : fcVec)
            {
                if (1 + fc.sReachTurns >= horizon)
                    continue;
                if (effIndirectScreened && fc.skippedWhenScreened)
                    continue;
                if (fc.airAaThreshold >= 0 && friendlyAntiAirCapital >= fc.airAaThreshold)
                    continue;
                if (fc.subAntiSubThreshold >= 0 && effNaval.antiSubCapital >= fc.subAntiSubThreshold)
                    continue;
                if (fc.groundDeterThreshold >= 0 && friendlyDirectCapital >= fc.groundDeterThreshold)
                    continue;
                if (fc.isAntiStealthCounterVsStealth)
                {
                    const MilliFunds stealthPlusPrey = effNaval.stealthCapital + fc.existingNonStealthPreyCap;
                    if (stealthPlusPrey <= 0 ||
                        (fc.stealthVulnThreshold >= 0 && stealthPlusPrey <= fc.stealthVulnThreshold))
                    {
                        continue;
                    }
                }
                double effExcess = fc.rawExcess;
                if ((fc.isGroundCounterVsAir || fc.isAntiStealthCounterVsStealth) && firstEngageSq != INVALID_TILE)
                {
                    const std::int32_t arriveAtSq =
                        factoryCounterArriveAtTile(fc, firstEngageSq) + (fc.isAntiStealthCounterVsStealth ? 1 : 0);
                    if (arriveAtSq >= horizon)
                        continue;
                    if (firstFireTurn < horizon && arriveAtSq > firstFireTurn)
                    {
                        const double remFrac = static_cast<double>(horizon - arriveAtSq) /
                            static_cast<double>(std::max<std::int32_t>(1, horizon - firstFireTurn));
                        effExcess *= remFrac;
                    }
                }
                if (effExcess > maxCounterRisk)
                    maxCounterRisk = effExcess;
            }
        };
        if (stKey < sc.factoryCounters.size())
            scanFactoryRisk(sc.factoryCounters[stKey]);
        if (!boardFactoryCounters.empty())
            scanFactoryRisk(boardFactoryCounters);
        // Conserved multi-unit focus-fire on locally overrun fronts (zero overhead on balanced/winning fronts).
        if (siteHasOvermatch && firstTargetEi >= 0 &&
            static_cast<std::size_t>(firstTargetEi) < m_fast->enemyLocalFriendlyCap.size())
        {
            const MilliFunds waveBudget = (spawnTurn == 0)
                ? m_input.currentFunds
                : std::max<MilliFunds>(0, m_input.nextTurnIncome - m_input.nextTurnRepairBill);
            const MilliFunds otherWaveMass = static_cast<std::size_t>(siteIdx) < m_fast->siteOtherFrontMassCap.size()
                ? std::min<MilliFunds>(std::max<MilliFunds>(0, waveBudget - unitCost),
                                       m_fast->siteOtherFrontMassCap[static_cast<std::size_t>(siteIdx)])
                : 0;
            const MilliFunds localFriendlyCap =
                m_fast->enemyLocalFriendlyCap[static_cast<std::size_t>(firstTargetEi)] +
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
            std::vector<FocusStriker> focusList;
            MilliFunds uncovLocalEnemyCap = 0;
            const auto addFocusCand = [&](std::size_t ei, double eStrike, double ourCtr, bool skipScreened) {
                if (effIndirectScreened && skipScreened)
                    return;
                if (firstTargetKilled && static_cast<int>(ei) == firstTargetEi)
                    return;
                const auto & enemy = m_input.enemies[ei];
                if (enemy.hp <= 0.0 || enemy.isProjected || enemy.replacementCost <= 0 || eStrike <= 0.0)
                    return;
                const double cov = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
                const double rem = enemyRemainingShare(enemy, cov);
                if (rem <= 0.0)
                    return;
                const double effHp = enemy.hp * rem;
                const MilliFunds cap = static_cast<MilliFunds>(std::llround(
                    (static_cast<double>(enemy.replacementCost) * effHp) / UNIFIED_PROD_FULL_HP));
                if (cap <= 0)
                    return;
                uncovLocalEnemyCap += cap;
                focusList.push_back({ei, effHp, eStrike, ourCtr, cap, enemy.minRange <= 1});
            };
            for (const std::size_t cIdx : dyn.inHorizonCounterIndices)
            {
                const auto & ce = meta.counterEnemies[cIdx];
                if (ce.needsEngageCheck)
                {
                    const std::int32_t tEng = firstEngageSq != INVALID_TILE
                        ? enemyAttackTurnsToTile(ce.ei, firstEngageSq)
                        : ce.enemyTurnsToUs;
                    if (!(tEng <= 1 || (ce.preNetTrade <= 0.0 && tEng <= 2)))
                        continue;
                }
                addFocusCand(ce.ei, ce.enemyStrike, ce.ourCounter, ce.skippedWhenScreened);
            }
            if (focusList.size() >= 2 && uncovLocalEnemyCap > localFriendlyCap + unitCost)
            {
                const MilliFunds surplusCap = uncovLocalEnemyCap - localFriendlyCap;
                std::ranges::sort(focusList, [](const FocusStriker & a, const FocusStriker & b) {
                    return a.enemyStrike * a.remHp > b.enemyStrike * b.remHp;
                });
                double simRemHp = UNIFIED_PROD_FULL_HP;
                double focusLoss = 0.0;
                MilliFunds spentSurplus = 0;
                std::int32_t directUsed = 0;
                const std::int32_t directCap = UNIFIED_PROD_OPEN_ADJACENT_SLOTS;
                for (const auto & fs : focusList)
                {
                    if (simRemHp <= 0.0 || spentSurplus >= surplusCap)
                        break;
                    if (fs.isDirect)
                    {
                        if (directUsed >= directCap)
                            continue;
                        ++directUsed;
                    }
                    const auto & enemy = m_input.enemies[fs.ei];
                    const double scaledS = fs.enemyStrike * (fs.remHp / UNIFIED_PROD_FULL_HP) *
                        modelUnitDefenseFactor(tmpl, 0, simRemHp);
                    const double hitHp = std::min(simRemHp, scaledS / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                    if (hitHp <= 0.0)
                        continue;
                    const double afterUs = std::max(0.0, simRemHp - hitHp);
                    const double usLoss = (static_cast<double>(unitCost) * hitHp) / UNIFIED_PROD_FULL_HP;
                    double eCtrLoss = 0.0;
                    if (afterUs > 0.0 && fs.ourCounter > 0.0 &&
                        canDefenderCounter(enemy.minRange, tmpl.minRange, tmpl.maxRange, tmpl.canCounterOnRangeAttacks))
                    {
                        const double enemyDef = combatDefenseFactor(
                            0, enemy.defenseBonusPct, fs.remHp,
                            m_input.useAdvanceWars4DamageFormula, m_input.terrainDefensePerStarPct,
                            m_input.hpDefenseReduction);
                        const double cHp = std::min(
                            fs.remHp,
                            (fs.ourCounter * (afterUs / UNIFIED_PROD_FULL_HP) * enemyDef) /
                                UNIFIED_PROD_HP_PERCENT_PER_STEP);
                        eCtrLoss = (static_cast<double>(enemy.replacementCost) * cHp) / UNIFIED_PROD_FULL_HP;
                    }
                    if (usLoss > eCtrLoss || afterUs <= 0.0)
                    {
                        focusLoss += (usLoss - eCtrLoss);
                        simRemHp = afterUs;
                        spentSurplus += fs.liveCap;
                    }
                }
                if (focusLoss > maxCounterRisk)
                    maxCounterRisk = focusLoss;
                // A unit killed on the first enemy focus-fire reply cannot earn Turn 2+ shots or lost-front threat denial.
                if (simRemHp <= 0.0)
                {
                    const auto & fEnemy = m_input.enemies[static_cast<std::size_t>(firstTargetEi)];
                    const double fBase = static_cast<std::size_t>(firstTargetEi) < tmpl.baseDamageVsEnemy.size()
                        ? tmpl.baseDamageVsEnemy[static_cast<std::size_t>(firstTargetEi)] : 0.0;
                    const double fRet = static_cast<std::size_t>(firstTargetEi) < tmpl.returnDamageFromEnemy.size()
                        ? tmpl.returnDamageFromEnemy[static_cast<std::size_t>(firstTargetEi)] : 0.0;
                    const double shot1Trade = modelFirstStrikeNetTrade(tmpl, fEnemy, fBase, fRet, tmpl.minRange);
                    if (shot1Trade < combatOffense)
                        combatOffense = shot1Trade;
                }
            }
        }

        // Scale net combat surplus by active deployment waves (H - spawnTurn)/H so building today strictly beats delaying.
        const double combatTimeFrac = (spawnTurn > 0 && spawnTurn < horizon && horizon > 0)
            ? static_cast<double>(horizon - spawnTurn) / static_cast<double>(horizon)
            : 1.0;
        const double netCombat = std::max(0.0, combatOffense - maxCounterRisk) * combatTimeFrac;
        const double netZone = std::max(0.0, zoneDenialOffense - std::max(0.0, maxCounterRisk - combatOffense));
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
        int siteIdx, int tmplIdx, std::int32_t spawnTurn, std::span<const double> coverage,
        MilliFunds friendlyDirectCapital, std::int32_t friendlyDirectVehicles,
        std::int32_t friendlyCombatCount, std::int32_t friendlyScreenBodies,
        std::int32_t friendlyIndirectCount, MilliFunds friendlyAntiAirCapital,
        std::span<const std::int32_t> threatStopTurns,
        const NavalState * navalState,
        const DynamicBitMask & combatBoardMask,
        MilliFunds frontBoughtCap) const
    {
        CombatEvalResult res;
        if (evaluateCombatGainCached(
                siteIdx, tmplIdx, spawnTurn, coverage, friendlyDirectCapital, friendlyDirectVehicles,
                friendlyCombatCount, friendlyScreenBodies, friendlyIndirectCount, friendlyAntiAirCapital,
                res, threatStopTurns, navalState, combatBoardMask, frontBoughtCap))
        {
            return res;
        }
        return {0, UNIFIED_PROD_UNREACHABLE_TURNS, false, false, {}};
    }

    void UnifiedProductionModel::applyClaimedCoverage(int tmplIdx, std::span<const ClaimedEnemyCoverage> claimed,
                          std::vector<double> & coverage,
                          std::vector<std::int32_t> & threatStopTurns) const
    {
        (void)tmplIdx;
        for (const auto [ei, frac, stopTurn] : claimed)
        {
            if (ei >= coverage.size() || ei >= m_input.enemies.size() || frac <= 0.0)
                continue;
            const auto & enemy = m_input.enemies[ei];
            const double liveCap = (static_cast<double>(enemy.replacementCost) * enemy.hp) / UNIFIED_PROD_FULL_HP;
            if (liveCap <= 0.0)
                continue;
            coverage[ei] += frac;
            if (ei < threatStopTurns.size() && stopTurn > 0 && stopTurn < threatStopTurns[ei])
                threatStopTurns[ei] = stopTurn;
        }
    }

    UnifiedProductionModel::CandidateScore UnifiedProductionModel::scoreSiteTemplate(int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                                 std::span<const double> coverage,
                                 std::span<const std::int32_t> claimedTurns,
                                 MilliFunds friendlyDirectCapital,
                                 std::int32_t friendlyDirectVehicles,
                                 std::int32_t friendlyCombatCount,
                                 ScreenInventory screens,
                                 std::int32_t friendlyIndirectCount,
                                 std::int32_t friendlyCapperCount,
                                 std::vector<std::int32_t> * commitClaimsOut,
                                 MilliFunds friendlyAntiAirCapital,
                                 std::span<const std::int32_t> threatStopTurns,
                                 const NavalState * navalState,
                                 std::int32_t combatTransportSlots,
                                 const DynamicBitMask & rescuedFuelMask,
                                 MilliFunds frontBoughtCap,
                                 std::int32_t boughtCapperTransportSlots,
                                 const DynamicBitMask & absorbedE0StrikerMask,
                                 std::int32_t boughtTotalCapperTransportSlots,
                                 std::int32_t boughtCombatTransportSlots,
                                 const DynamicBitMask & boughtCombatTrSiteMask,
                                 const DynamicBitMask & usedLiveCapperTrSlotMask) const
    {
        const MilliFunds effAntiAirCap =
            friendlyAntiAirCapital >= 0 ? friendlyAntiAirCapital : m_input.friendlyAntiAirCapital;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        const MilliFunds unitCost = templateCostFor(siteIdx, tmplIdx, spawnTurn);
        CandidateScore out;
        out.templateIndex = tmplIdx;
        out.cost = unitCost;
        if (unitCost <= 0)
            return out;
        if (spawnTurn > 0 && isSiteOverrunAt(siteIdx, spawnTurn, coverage, frontBoughtCap))
            return out;
        const bool hasCombatPresence =
            friendlyDirectCapital > 0 || friendlyCombatCount > 0 || m_input.totalFriendlyCombatCapital > 0;
        const bool hasDirectArmor =
            friendlyDirectCapital > 0 || m_input.totalFriendlyCombatCapital > 0;
        out.survivingCapital = unitCost;
        std::vector<std::int32_t> captureClaims;
        const std::vector<std::pair<std::size_t, std::int32_t>> * captureDeltasRef = nullptr;
        const bool profOn = m_fast && m_fast->prof.enabled;
        if (tmpl.canCapture && tmpl.captureRate > 0 && tmpl.movementPoints > 0 && !m_input.properties.empty())
        {
            FastCache::ScopedTimer capTimer(profOn, m_fast ? &m_fast->prof.capNs : nullptr);
            if (m_fast)
            {
                const std::size_t stKey =
                    static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
                if (stKey < m_fast->sc->siteTmplPrecomputed.size() && m_fast->sc->siteTmplPrecomputed[stKey] == 0)
                    ensureSiteTmplPrecomputed(siteIdx, tmplIdx);
                bool checkLiveTr = false;
                if (m_fast->transportTablesReady &&
                    stKey < m_fast->waitingTransportBySiteCapTmpl.size() &&
                    !m_fast->waitingTransportBySiteCapTmpl[stKey].empty())
                {
                    for (const auto & leg : m_fast->waitingTransportBySiteCapTmpl[stKey])
                    {
                        for (std::uint16_t k = 0; k < leg.slotCount; ++k)
                        {
                            if (!usedLiveCapperTrSlotMask.test(static_cast<std::size_t>(leg.slotStart) + k))
                            {
                                checkLiveTr = true;
                                break;
                            }
                        }
                        if (checkLiveTr)
                            break;
                    }
                }
                const bool checkBoughtTr = spawnTurn == 0 && m_fast->transportTablesReady &&
                    boughtCapperTransportSlots > 0 &&
                    stKey < m_fast->boughtTransportBySiteCapTmpl.size() &&
                    !m_fast->boughtTransportBySiteCapTmpl[stKey].empty();
                const bool checkWaitingTr = checkLiveTr || checkBoughtTr;
                const std::uint8_t waitingTrMode =
                    static_cast<std::uint8_t>((checkLiveTr ? 1 : 0) | (checkBoughtTr ? 2 : 0));
                const bool hasReachableWalk = stKey < m_fast->sc->siteTmplHasReachableCapProp.size()
                    ? (m_fast->sc->siteTmplHasReachableCapProp[stKey] != 0)
                    : true;
                if (hasReachableWalk || checkWaitingTr)
                {
                    const std::size_t gFerryBits = checkWaitingTr ? m_fast->guardedFerryEnemyList.size() : 0;
                    const std::size_t totalGuardBits = gFerryBits + m_fast->hqGuardEnemyList.size();
                    DynamicBitMask guardUncovMask;
                    if (totalGuardBits > 0)
                    {
                        for (std::size_t gi = 0; gi < gFerryBits; ++gi)
                        {
                            const std::size_t gei = m_fast->guardedFerryEnemyList[gi];
                            const double c = (gei < coverage.size() && coverage[gei] > 0.0) ? coverage[gei] : 0.0;
                            if (c < 1.0)
                                guardUncovMask.set(gi);
                        }
                        for (std::size_t hi = 0; hi < m_fast->hqGuardEnemyList.size(); ++hi)
                        {
                            const std::size_t gei = m_fast->hqGuardEnemyList[hi];
                            const double c = (gei < coverage.size() && coverage[gei] > 0.0) ? coverage[gei] : 0.0;
                            if (c < 1.0)
                                guardUncovMask.set(gFerryBits + hi);
                        }
                    }
                    {
                        auto & activeClaims = m_fast->scratchCapClaims;
                        activeClaims.resize(m_fast->activeCapperProps.size());
                        for (std::size_t i = 0; i < m_fast->activeCapperProps.size(); ++i)
                        {
                            const std::size_t pi = static_cast<std::size_t>(m_fast->activeCapperProps[i]);
                            activeClaims[i] = pi < claimedTurns.size() ? claimedTurns[pi] : m_input.horizonTurns;
                        }
                        const DynamicBitMask emptyLiveTrMask;
                        const DynamicBitMaskView keyLiveTrView =
                            checkLiveTr ? usedLiveCapperTrSlotMask.view() : emptyLiveTrMask.view();
                        const CapperCacheKeyView cView{
                            siteIdx, tmplIdx, spawnTurn, hasCombatPresence, hasDirectArmor, waitingTrMode,
                            keyLiveTrView, guardUncovMask.view(), activeClaims};
                        if (const auto it = m_fast->capperCache.find(cView); it != m_fast->capperCache.end())
                        {
                            if (profOn)
                                ++m_fast->prof.capHit;
                            out.capperGain = it->second.gain;
                            out.usedLiveCapperTrSlot = it->second.usedLiveCapperTrSlot;
                            out.usedBoughtCapperTransport = it->second.usedBoughtCapperTransport;
                            captureDeltasRef = &it->second.claimDeltas;
                        }
                        else
                        {
                            if (profOn)
                                ++m_fast->prof.capMiss;
                            captureClaims.assign(claimedTurns.begin(), claimedTurns.end());
                            out.capperGain = evaluateCapperGain(
                                siteIdx, tmplIdx, spawnTurn, hasCombatPresence, friendlyCapperCount, captureClaims,
                                hasDirectArmor, coverage, boughtCapperTransportSlots, usedLiveCapperTrSlotMask,
                                &out.usedLiveCapperTrSlot, &out.usedBoughtCapperTransport);
                            CapperCacheVal cVal;
                            cVal.gain = out.capperGain;
                            cVal.usedLiveCapperTrSlot = out.usedLiveCapperTrSlot;
                            cVal.usedBoughtCapperTransport = out.usedBoughtCapperTransport;
                            for (std::size_t i = 0; i < captureClaims.size() && i < claimedTurns.size(); ++i)
                            {
                                if (captureClaims[i] != claimedTurns[i])
                                    cVal.claimDeltas.emplace_back(i, captureClaims[i]);
                            }
                            CapperCacheKey cKey{
                                siteIdx, tmplIdx, spawnTurn, hasCombatPresence, hasDirectArmor, waitingTrMode,
                                checkLiveTr ? usedLiveCapperTrSlotMask : DynamicBitMask{},
                                std::move(guardUncovMask),
                                appendToArena(m_fast->capperClaimsArena, std::span<const std::int32_t>(activeClaims))};
                            const auto [insIt, _] = m_fast->capperCache.emplace(std::move(cKey), std::move(cVal));
                            captureDeltasRef = &insIt->second.claimDeltas;
                        }
                    }
                }
            }
            else
            {
                captureClaims.assign(claimedTurns.begin(), claimedTurns.end());
                out.capperGain = evaluateCapperGain(
                    siteIdx, tmplIdx, spawnTurn, hasCombatPresence, friendlyCapperCount, captureClaims,
                    hasDirectArmor, coverage, boughtCapperTransportSlots, usedLiveCapperTrSlotMask,
                    &out.usedLiveCapperTrSlot, &out.usedBoughtCapperTransport);
            }
        }
        CombatEvalResult combatRes;
        std::vector<std::int32_t> combatUnlockClaims;
        bool hasCombatUnlockClaims = false;
        if (evaluateCombatGainCached(
                siteIdx, tmplIdx, spawnTurn, coverage, friendlyDirectCapital, friendlyDirectVehicles,
                friendlyCombatCount, screens.additionalBodies, friendlyIndirectCount, effAntiAirCap,
                combatRes, threatStopTurns, navalState,
                makeCombatBoardMask(combatTransportSlots, boughtCombatTransportSlots, boughtCombatTrSiteMask),
                frontBoughtCap))
        {
            out.combatGain = combatRes.gain;
            out.arrivalTurns = combatRes.firstFireTurn;
            out.usedCombatTransport = combatRes.usedCombatTransport;
            out.usedBoughtCombatTransport = combatRes.usedBoughtCombatTransport;
            out.claimedCoverage = std::move(combatRes.claimedCoverage);
            if (out.combatGain > 0 && m_fast && !m_fast->guardedFerryEnemyList.empty())
            {
                if (commitClaimsOut != nullptr)
                {
                    combatUnlockClaims.assign(claimedTurns.begin(), claimedTurns.end());
                    const MilliFunds unlockG = evaluateGuardedIslandUnlockGain(
                        siteIdx, tmplIdx, spawnTurn, out.arrivalTurns, out.claimedCoverage.span(),
                        coverage, claimedTurns, &combatUnlockClaims);
                    if (unlockG > 0)
                    {
                        out.combatGain += unlockG;
                        hasCombatUnlockClaims = true;
                    }
                }
                else
                {
                    out.combatGain += evaluateGuardedIslandUnlockGain(
                        siteIdx, tmplIdx, spawnTurn, out.arrivalTurns, out.claimedCoverage.span(),
                        coverage, claimedTurns, nullptr);
                }
            }
        }
        out.screenGain = evaluateScreenGain(
            siteIdx, tmplIdx, spawnTurn, friendlyDirectCapital, friendlyDirectVehicles,
            friendlyIndirectCount, screens.additionalBodies + screens.assignedVehicles, coverage);
        std::vector<std::int32_t> transportClaims;
        const std::vector<std::pair<std::size_t, std::int32_t>> * transportDeltasRef = nullptr;
        const SmallClaimedCoverage * transportClaimedRef = nullptr;
        SmallClaimedCoverage transportClaimedLocal;
        if (tmpl.isTransporter && tmpl.loadingPlace > 0 && m_fast && m_fast->transportTablesReady)
        {
            FastCache::ScopedTimer trTimer(profOn, &m_fast->prof.trNs);
            const std::size_t keyIdx =
                static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
            if (keyIdx < m_fast->transportBySiteTmpl.size())
            {
                const auto & tsd = m_fast->transportBySiteTmpl[keyIdx];
                const std::int32_t boughtCappers =
                    std::max<std::int32_t>(0, friendlyCapperCount - m_input.friendlyCapperCount);
                const std::int32_t livePlusBoughtCappers =
                    (tsd.compatibleLiveCappers > 0 || tsd.hasOwnCapperFactory)
                        ? (tsd.compatibleLiveCappers + boughtCappers)
                        : friendlyCapperCount;
                const std::int32_t totalCapperTrSlots =
                    tsd.liveCompatibleTransportSlots + std::max<std::int32_t>(0, boughtTotalCapperTransportSlots);
                const std::int32_t excessLiveCappers =
                    std::max<std::int32_t>(0, livePlusBoughtCappers - totalCapperTrSlots);
                const bool useFutureFactoryCapper =
                    spawnTurn == 0 && excessLiveCappers == 0 && tsd.hasOwnCapperFactory &&
                    tsd.liveCompatibleTransportCount == 0 && boughtTotalCapperTransportSlots == 0;
                const std::int32_t availCappers = excessLiveCappers + (useFutureFactoryCapper ? 1 : 0);
                // Distinguish delayed Wave-1 future capper (-1) from same-turn/live availCappers (+1) in cache key.
                const std::int32_t effAvailCappers = useFutureFactoryCapper ? -1 : availCappers;
                const std::int32_t effCombatSlots =
                    m_fast->anyCombatTransportTemplate ? combatTransportSlots : 0;
                auto & trCovBits = m_fast->scratchTransportCovBits;
                trCovBits.resize(tsd.combatCovEnemies.size());
                for (std::size_t i = 0; i < tsd.combatCovEnemies.size(); ++i)
                {
                    const std::size_t ei = tsd.combatCovEnemies[i];
                    const double c = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
                    trCovBits[i] = std::bit_cast<std::uint64_t>(c);
                }
                const TransportCacheKeyView tView{
                    siteIdx, tmplIdx, spawnTurn, effAvailCappers, effCombatSlots, claimedTurns, trCovBits};
                if (const auto it = m_fast->transportCache.find(tView); it != m_fast->transportCache.end())
                {
                    if (profOn)
                        ++m_fast->prof.trHit;
                    out.transportGain = it->second.gain;
                    transportDeltasRef = &it->second.claimDeltas;
                    transportClaimedRef = &it->second.claimedCoverage;
                }
                else
                {
                    if (profOn)
                        ++m_fast->prof.trMiss;
                    transportClaims.assign(claimedTurns.begin(), claimedTurns.end());
                    out.transportGain = evaluateTransportGain(
                        siteIdx, tmplIdx, spawnTurn, friendlyCapperCount, transportClaims,
                        coverage, effCombatSlots, &transportClaimedLocal, boughtTotalCapperTransportSlots);
                    FastCache::TransportCacheVal tVal;
                    tVal.gain = out.transportGain;
                    for (std::size_t i = 0; i < transportClaims.size() && i < claimedTurns.size(); ++i)
                    {
                        if (transportClaims[i] != claimedTurns[i])
                            tVal.claimDeltas.emplace_back(i, transportClaims[i]);
                    }
                    tVal.claimedCoverage = transportClaimedLocal;
                    TransportCacheKey tKey{
                        siteIdx, tmplIdx, spawnTurn, effAvailCappers, effCombatSlots,
                        std::vector<std::int32_t>(claimedTurns.begin(), claimedTurns.end()),
                        std::vector<std::uint64_t>(trCovBits.begin(), trCovBits.end())};
                    const auto [insIt, _] = m_fast->transportCache.emplace(std::move(tKey), std::move(tVal));
                    transportDeltasRef = &insIt->second.claimDeltas;
                    transportClaimedRef = &insIt->second.claimedCoverage;
                }
            }
        }
        DynamicBitMask newlyRescuedMask;
        if (tmpl.canResupplyUnits && !m_input.fuelEndangeredUnits.empty())
        {
            out.resupplyGain = evaluateResupplyGain(
                siteIdx, tmplIdx, spawnTurn, rescuedFuelMask, &newlyRescuedMask);
        }
        // Conserve single-unit action economy: each unit performs one primary role (capture, combat, screen, transport, or resupply).
        out.utility = std::max({out.capperGain, out.combatGain, out.screenGain, out.transportGain, out.resupplyGain});

        const CachedE0Outcome e0 =
            computeE0PadOutcome(siteIdx, tmplIdx, spawnTurn, coverage, absorbedE0StrikerMask);
        if (e0.anyPadEvent)
        {
            MilliFunds oneTurnSiteHoldValue = 0;
            if (m_fast && static_cast<std::size_t>(siteIdx) < m_fast->siteOneTurnHoldValue.size())
            {
                oneTurnSiteHoldValue = m_fast->siteOneTurnHoldValue[static_cast<std::size_t>(siteIdx)];
            }
            else
            {
                const auto & site = m_input.sites[static_cast<std::size_t>(siteIdx)];
                std::int32_t ownSiteCount = 0;
                for (const auto & s : m_input.sites)
                    if (s.owner == OwnerSign::Ours) ++ownSiteCount;
                const MilliFunds incomeHold = ownSiteCount > 0 ? m_input.nextTurnIncome / ownSiteCount : 0;
                const MilliFunds strategicHold = m_input.horizonTurns > 1
                    ? ownStrategicCaptureLoss(site.tile, m_input.horizonTurns) /
                          std::max<std::int32_t>(1, m_input.horizonTurns - 1)
                    : 0;
                oneTurnSiteHoldValue = std::max(incomeHold, strategicHold);
            }
            out.absorbedE0StrikerMask = e0.absorbedKillerMask;
            out.survivingCapital = unitCost - e0.ourSpawnLoss;
            if (e0.remHp <= 0.0)
            {
                out.survivingCapital = 0;
                out.screenGain = 0;
                out.transportGain = 0;
                out.resupplyGain = 0;
                const MilliFunds holdCredit =
                    (e0.anyCapperReaches && !e0.unspentCapperFree) ? oneTurnSiteHoldValue : 0;
                out.capperGain = 0;
                out.combatGain = 0;
                out.utility = std::max<MilliFunds>(
                    0, holdCredit + e0.enemyCounterLoss + e0.absorbedAltThreat - unitCost);
            }
            else
            {
                const double frac = e0.remHp / UNIFIED_PROD_FULL_HP;
                out.capperGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.capperGain) * frac));
                out.combatGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.combatGain) * frac));
                out.screenGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.screenGain) * frac));
                out.transportGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.transportGain) * frac));
                out.resupplyGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.resupplyGain) * frac));
                const MilliFunds bestRole = std::max({out.capperGain, out.combatGain, out.screenGain, out.transportGain, out.resupplyGain});
                const MilliFunds holdCredit =
                    (e0.anyCapperReaches || e0.anyE1CapperReaches) ? oneTurnSiteHoldValue : 0;
                const MilliFunds idleCost = (!tmpl.hasWeapons && !tmpl.canCapture && bestRole <= 0)
                    ? unitCost
                    : e0.ourSpawnLoss;
                out.utility = std::max<MilliFunds>(
                    0, bestRole + holdCredit + e0.enemyCounterLoss + e0.absorbedAltThreat - idleCost);
            }
        }
        // Only the selected surviving role reserves the opportunities it was paid for.
        const MilliFunds roleValue = std::max({out.capperGain, out.combatGain, out.screenGain, out.transportGain, out.resupplyGain});
        if (roleValue > 0 && out.survivingCapital > 0)
        {
            if (out.capperGain == roleValue)
            {
                out.role = ProductionRole::Capture;
                if (commitClaimsOut != nullptr)
                {
                    if (captureDeltasRef != nullptr)
                    {
                        if (commitClaimsOut->data() != claimedTurns.data())
                            commitClaimsOut->assign(claimedTurns.begin(), claimedTurns.end());
                        for (const auto & [pi, newTurn] : *captureDeltasRef)
                        {
                            if (pi < commitClaimsOut->size())
                                (*commitClaimsOut)[pi] = newTurn;
                        }
                    }
                    else
                    {
                        *commitClaimsOut = std::move(captureClaims);
                    }
                }
            }
            else if (out.transportGain == roleValue)
            {
                out.role = ProductionRole::Transport;
                out.usedCombatTransport = false;
                if (transportClaimedRef != nullptr)
                    out.claimedCoverage = *transportClaimedRef;
                else
                    out.claimedCoverage = std::move(transportClaimedLocal);
                if (commitClaimsOut != nullptr)
                {
                    if (transportDeltasRef != nullptr)
                    {
                        if (commitClaimsOut->data() != claimedTurns.data())
                            commitClaimsOut->assign(claimedTurns.begin(), claimedTurns.end());
                        for (const auto & [pi, newTurn] : *transportDeltasRef)
                        {
                            if (pi < commitClaimsOut->size())
                                (*commitClaimsOut)[pi] = newTurn;
                        }
                    }
                    else
                    {
                        *commitClaimsOut = std::move(transportClaims);
                    }
                }
            }
            else if (out.combatGain == roleValue)
            {
                out.role = ProductionRole::Combat;
                if (commitClaimsOut != nullptr && hasCombatUnlockClaims)
                    *commitClaimsOut = std::move(combatUnlockClaims);
            }
            else if (out.resupplyGain == roleValue)
            {
                out.role = ProductionRole::Resupply;
                out.rescuedFuelMask = newlyRescuedMask;
                out.usedCombatTransport = false;
            }
            else
            {
                out.role = ProductionRole::Screen;
                out.usedCombatTransport = false;
            }
        }
        if (out.role != ProductionRole::Capture)
        {
            out.usedLiveCapperTrSlot = -1;
            out.usedBoughtCapperTransport = false;
        }
        if (out.role != ProductionRole::Combat)
        {
            out.usedCombatTransport = false;
            out.usedBoughtCombatTransport = false;
        }
        if (out.role != ProductionRole::Resupply)
            out.rescuedFuelMask.clear();
        return out;
    }

    std::vector<UnifiedProductionModel::CandidateScore> UnifiedProductionModel::paretoScoresForSite(
        int siteIdx, MilliFunds budget, std::int32_t spawnTurn,
        std::span<const double> coverage,
        const std::vector<std::int32_t> & claimedTurns,
        MilliFunds friendlyDirectCapital,
        std::int32_t friendlyDirectVehicles,
        std::int32_t friendlyCombatCount,
        ScreenInventory screens,
        std::int32_t friendlyIndirectCount,
        std::int32_t friendlyCapperCount,
        MilliFunds friendlyAntiAirCapital,
        std::span<const std::int32_t> threatStopTurns,
        const NavalState * navalState,
        std::int32_t combatTransportSlots,
        const DynamicBitMask & rescuedFuelMask,
        MilliFunds frontBoughtCap,
        std::int32_t boughtCapperTransportSlots,
        const DynamicBitMask & absorbedE0StrikerMask,
        std::int32_t boughtTotalCapperTransportSlots,
        std::int32_t boughtCombatTransportSlots,
        const DynamicBitMask & boughtCombatTrSiteMask,
        const DynamicBitMask & usedLiveCapperTrSlotMask) const
    {
        const auto & site = m_input.sites[static_cast<std::size_t>(siteIdx)];
        std::vector<CandidateScore> scored;
        scored.reserve(site.buildableTemplateIndices.size());
        for (const int ti : site.buildableTemplateIndices)
        {
            if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                continue;
            if (templateCostFor(siteIdx, ti, spawnTurn) > budget)
                continue;
            const auto sc = scoreSiteTemplate(
                siteIdx, ti, spawnTurn, coverage, claimedTurns, friendlyDirectCapital,
                friendlyDirectVehicles, friendlyCombatCount, screens,
                friendlyIndirectCount, friendlyCapperCount, nullptr, friendlyAntiAirCapital,
                threatStopTurns, navalState, combatTransportSlots, rescuedFuelMask, frontBoughtCap,
                boughtCapperTransportSlots, absorbedE0StrikerMask, boughtTotalCapperTransportSlots,
                boughtCombatTransportSlots, boughtCombatTrSiteMask, usedLiveCapperTrSlotMask);
            if (sc.utility > 0)
                scored.push_back(sc);
        }
        return FastCache::selectParetoFrontier(scored, m_input.templates);
    }

    std::vector<int> UnifiedProductionModel::paretoTemplatesForSite(int siteIdx, MilliFunds budget, std::int32_t spawnTurn,
                                        std::span<const double> coverage,
                                        std::vector<std::int32_t> claimedTurns,
                                        MilliFunds friendlyDirectCapital,
                                        std::int32_t friendlyDirectVehicles,
                                        std::int32_t friendlyCombatCount,
                                        ScreenInventory screens,
                                        std::int32_t friendlyIndirectCount,
                                        std::int32_t friendlyCapperCount,
                                        MilliFunds friendlyAntiAirCapital,
                                        std::span<const std::int32_t> threatStopTurns,
                                        const NavalState * navalState,
                                        std::int32_t combatTransportSlots,
                                        const DynamicBitMask & rescuedFuelMask,
                                        MilliFunds frontBoughtCap,
                                        std::int32_t boughtCapperTransportSlots,
                                        const DynamicBitMask & absorbedE0StrikerMask,
                                        std::int32_t boughtTotalCapperTransportSlots,
                                        std::int32_t boughtCombatTransportSlots,
                                        const DynamicBitMask & boughtCombatTrSiteMask,
                                        const DynamicBitMask & usedLiveCapperTrSlotMask) const
    {
        const auto combined = paretoScoresForSite(
            siteIdx, budget, spawnTurn, coverage, claimedTurns, friendlyDirectCapital,
            friendlyDirectVehicles, friendlyCombatCount, screens,
            friendlyIndirectCount, friendlyCapperCount, friendlyAntiAirCapital,
            threatStopTurns, navalState, combatTransportSlots, rescuedFuelMask, frontBoughtCap,
            boughtCapperTransportSlots, absorbedE0StrikerMask, boughtTotalCapperTransportSlots,
            boughtCombatTransportSlots, boughtCombatTrSiteMask, usedLiveCapperTrSlotMask);
        std::vector<int> ids;
        ids.reserve(combined.size());
        for (const auto & sc : combined)
            ids.push_back(sc.templateIndex);
        return ids;
    }

    void UnifiedProductionModel::advancePurchase(GreedyTurnOutcome & state, const CandidateScore & sc, int siteIdx) const
    {
        const bool profOn = m_fast && m_fast->prof.enabled;
        FastCache::ScopedTimer applyTimer(profOn, m_fast ? &m_fast->prof.applyNs : nullptr);
        state.remainingFunds -= sc.cost;
        state.utility += sc.utility;
        if (sc.absorbedE0StrikerMask.any())
            state.absorbedE0StrikerMask.orWith(sc.absorbedE0StrikerMask);
        if (sc.survivingCapital <= 0)
            return;
        const auto & tmpl = m_input.templates[sc.templateIndex];
        MilliFunds claimedCap = 0;
        if ((sc.role == ProductionRole::Combat || sc.role == ProductionRole::Transport) &&
            !sc.effectiveClaimedCoverage().empty())
        {
            applyClaimedCoverage(sc.templateIndex, sc.effectiveClaimedCoverage(), state.coverage, state.threatStopTurns);
            for (const auto & [ei, frac, stopTurn] : sc.effectiveClaimedCoverage())
            {
                if (ei >= m_input.enemies.size() || frac <= 0.0)
                    continue;
                const auto & enemy = m_input.enemies[ei];
                const double liveCap = (static_cast<double>(enemy.replacementCost) * enemy.hp) / UNIFIED_PROD_FULL_HP;
                if (liveCap > 0.0)
                    claimedCap += static_cast<MilliFunds>(std::llround(frac * liveCap));
            }
        }
        // Only credit unclaimed surviving capital to frontBoughtCap so coverage and frontBoughtCap never double-count.
        if (tmpl.hasWeapons && m_fast && siteIdx >= 0 &&
            static_cast<std::size_t>(siteIdx) < m_fast->siteFrontComp.size())
        {
            const int comp = m_fast->siteFrontComp[static_cast<std::size_t>(siteIdx)];
            if (comp >= 0 && static_cast<std::size_t>(comp) < UNIFIED_PROD_MAX_FRONT_COMPONENTS)
            {
                const MilliFunds unclaimedCap = std::max<MilliFunds>(0, sc.survivingCapital - claimedCap);
                if (unclaimedCap > 0)
                    state.frontBoughtCap[static_cast<std::size_t>(comp)] += unclaimedCap;
            }
        }
        if ((sc.role == ProductionRole::Transport || sc.role == ProductionRole::None) && m_fast &&
            static_cast<std::size_t>(sc.templateIndex) < m_fast->tmplCarriesCombat.size() &&
            m_fast->tmplCarriesCombat[static_cast<std::size_t>(sc.templateIndex)] != 0)
        {
            state.combatTransportSlots += tmpl.loadingPlace;
            state.boughtCombatTransportSlots += tmpl.loadingPlace;
            if (siteIdx >= 0)
                state.boughtCombatTrSiteMask.set(static_cast<std::size_t>(siteIdx));
        }
        else if (sc.role == ProductionRole::Combat && sc.usedCombatTransport && state.combatTransportSlots > 0)
        {
            --state.combatTransportSlots;
            if (sc.usedBoughtCombatTransport && state.boughtCombatTransportSlots > 0)
                --state.boughtCombatTransportSlots;
        }
        if (sc.role == ProductionRole::Capture)
        {
            if (sc.usedLiveCapperTrSlot >= 0)
                state.usedLiveCapperTrSlotMask.set(static_cast<std::size_t>(sc.usedLiveCapperTrSlot));
            else if (sc.usedBoughtCapperTransport && state.boughtCapperTransportSlots > 0)
                --state.boughtCapperTransportSlots;
        }
        if (sc.role == ProductionRole::Transport && tmpl.loadingPlace > 0 && m_fast && siteIdx >= 0)
        {
            const std::size_t trKey =
                static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(sc.templateIndex);
            if (trKey < m_fast->transportBySiteTmpl.size() &&
                !m_fast->transportBySiteTmpl[trKey].capperLegs.empty())
            {
                const auto & tsd = m_fast->transportBySiteTmpl[trKey];
                const std::int32_t waitingLive = std::max<std::int32_t>(
                    0, tsd.compatibleLiveCappers - (tsd.liveCompatibleTransportSlots + state.boughtTotalCapperTransportSlots));
                state.boughtCapperTransportSlots += std::max<std::int32_t>(0, tmpl.loadingPlace - waitingLive);
                state.boughtTotalCapperTransportSlots += tmpl.loadingPlace;
            }
        }
        if (sc.role == ProductionRole::Resupply && sc.rescuedFuelMask.any())
            state.rescuedFuelMask.orWith(sc.rescuedFuelMask);
        const bool isDirectVehicle =
            tmpl.hasWeapons && tmpl.canMoveAndFire && !tmpl.canCapture &&
            !tmpl.bypassesGroundDefense && (tmpl.unitType & GameEnums::UnitType_Naval) == 0;
        const bool isGroundMobileBody =
            !tmpl.bypassesGroundDefense && (tmpl.unitType & GameEnums::UnitType_Naval) == 0 &&
            tmpl.canMoveAndFire && tmpl.movementPoints > 0;
        // Count surviving non-capturing ground bodies toward screen depth regardless of whether Combat or Screen won max().
        if (sc.role == ProductionRole::Screen)
        {
            if (isDirectVehicle)
                ++state.screens.assignedVehicles;
            else if (isGroundMobileBody)
                ++state.screens.additionalBodies;
        }
        else if (sc.role == ProductionRole::Combat && isGroundMobileBody && !isDirectVehicle)
        {
            ++state.screens.additionalBodies;
        }
        if (tmpl.canCapture)
            ++state.capperCount;
        if (tmpl.hasWeapons)
        {
            ++state.combatCount;
            if (templateAntiAirCapable(sc.templateIndex))
                state.antiAirCapital += sc.survivingCapital;
            if (templateAntiSubCapable(sc.templateIndex))
                state.naval.antiSubCapital += sc.survivingCapital;
            if (tmpl.isStealthCapable)
                state.naval.stealthCapital += sc.survivingCapital;
            if ((tmpl.unitType & GameEnums::UnitType_Naval) != 0)
            {
                if (tmpl.canMoveAndFire && !tmpl.canCapture)
                {
                    state.naval.directCapital += sc.survivingCapital;
                    ++state.naval.directCount;
                }
                else if (!tmpl.canMoveAndFire && tmpl.maxRange > 1)
                {
                    ++state.naval.indirectCount;
                }
            }
            else if (isDirectVehicle)
            {
                state.directCapital += sc.survivingCapital;
                ++state.directVehicles;
            }
            else if (!tmpl.canMoveAndFire && tmpl.maxRange > 1)
                ++state.indirectCount;
        }
    }

    UnifiedProductionModel::CandidateScore UnifiedProductionModel::quotePurchase(int site, int ti, int wave, GreedyTurnOutcome & state, bool commit) const
    {
        const MilliFunds fbCap = (m_fast && site >= 0 && static_cast<std::size_t>(site) < m_fast->siteFrontComp.size())
            ? state.frontBoughtCap[static_cast<std::size_t>(m_fast->siteFrontComp[static_cast<std::size_t>(site)])] : 0;
        return scoreSiteTemplate(site, ti, wave, state.coverage, state.claims, state.directCapital,
                                 state.directVehicles, state.combatCount, state.screens,
                                 state.indirectCount, state.capperCount, commit ? &state.claims : nullptr,
                                 state.antiAirCapital, state.threatStopTurns, &state.naval,
                                 state.combatTransportSlots, state.rescuedFuelMask, fbCap,
                                 state.boughtCapperTransportSlots, state.absorbedE0StrikerMask,
                                 state.boughtTotalCapperTransportSlots,
                                 state.boughtCombatTransportSlots, state.boughtCombatTrSiteMask,
                                 state.usedLiveCapperTrSlotMask);
    }

    UnifiedProductionModel::CandidateScore UnifiedProductionModel::quotePurchaseReadOnly(int site, int ti, int wave, const GreedyTurnOutcome & state) const
    {
        const MilliFunds fbCap = (m_fast && site >= 0 && static_cast<std::size_t>(site) < m_fast->siteFrontComp.size())
            ? state.frontBoughtCap[static_cast<std::size_t>(m_fast->siteFrontComp[static_cast<std::size_t>(site)])] : 0;
        return scoreSiteTemplate(site, ti, wave, state.coverage, state.claims, state.directCapital,
                                 state.directVehicles, state.combatCount, state.screens,
                                 state.indirectCount, state.capperCount, nullptr,
                                 state.antiAirCapital, state.threatStopTurns, &state.naval,
                                 state.combatTransportSlots, state.rescuedFuelMask, fbCap,
                                 state.boughtCapperTransportSlots, state.absorbedE0StrikerMask,
                                 state.boughtTotalCapperTransportSlots,
                                 state.boughtCombatTransportSlots, state.boughtCombatTrSiteMask,
                                 state.usedLiveCapperTrSlotMask);
    }

    UnifiedProductionModel::IncrementalDirtyFlags UnifiedProductionModel::computeDirtyFlags(
        const GreedyScalarSnapshot & before, const GreedyTurnOutcome & after, const CandidateScore & sc) const
    {
        IncrementalDirtyFlags d;
        if (sc.survivingCapital > 0)
        {
            if (sc.role == ProductionRole::Capture || sc.role == ProductionRole::Transport ||
                sc.usedCombatTransport ||
                (sc.role == ProductionRole::Combat && m_fast && !m_fast->guardedFerryEnemyList.empty()))
            {
                d.claimsChanged = true;
            }
            if (sc.role == ProductionRole::Combat || sc.role == ProductionRole::Transport)
            {
                for (const auto & c : sc.effectiveClaimedCoverage())
                {
                    if (c.frac > 0.0)
                        d.covOrStopChangedMask.set(c.enemyIdx);
                }
            }
        }
        d.directCapChanged = (after.directCapital != before.directCapital);
        d.directVehChanged = (after.directVehicles != before.directVehicles);
        d.hasDirectArmorChanged =
            m_input.totalFriendlyCombatCapital == 0 && ((before.directCapital > 0) != (after.directCapital > 0));
        const bool hadCombat =
            before.directCapital > 0 || before.combatCount > 0 || m_input.totalFriendlyCombatCapital > 0;
        const bool hasCombat =
            after.directCapital > 0 || after.combatCount > 0 || m_input.totalFriendlyCombatCapital > 0;
        d.combatPresenceChanged = (hadCombat != hasCombat);
        d.screensChanged = (after.screens.additionalBodies != before.screens.additionalBodies ||
                            after.screens.assignedVehicles != before.screens.assignedVehicles);
        d.indirectChanged = (after.indirectCount != before.indirectCount);
        d.directChokeChanged = m_totalFrontDirectSlots > 0 &&
            (d.directVehChanged || d.directCapChanged || d.screensChanged || d.indirectChanged);
        d.capperCountChanged = (after.capperCount != before.capperCount);
        d.aaChanged = (after.antiAirCapital != before.antiAirCapital);
        d.navalChanged = !(after.naval == before.naval);
        d.combatTransportSlotsChanged = (after.combatTransportSlots != before.combatTransportSlots ||
                                         after.boughtCombatTransportSlots != before.boughtCombatTransportSlots ||
                                         after.boughtCombatTrSiteMask != before.boughtCombatTrSiteMask);
        d.rescuedFuelChanged = (after.rescuedFuelMask != before.rescuedFuelMask);
        d.capperTransportSlotsChanged = (after.boughtCapperTransportSlots != before.boughtCapperTransportSlots ||
                                         after.boughtTotalCapperTransportSlots != before.boughtTotalCapperTransportSlots);
        d.liveCapperTrSlotsChanged = (after.usedLiveCapperTrSlotMask != before.usedLiveCapperTrSlotMask);
        d.absorbedE0Changed = (after.absorbedE0StrikerMask != before.absorbedE0StrikerMask);
        for (std::size_t c = 0; c < UNIFIED_PROD_MAX_FRONT_COMPONENTS; ++c)
        {
            if (after.frontBoughtCap[c] != before.frontBoughtCap[c])
                d.frontCapChangedMask |= static_cast<std::uint8_t>(std::uint8_t{1} << c);
        }
        return d;
    }

    UnifiedProductionModel::IncrementalDirtyFlags UnifiedProductionModel::computeDirtyFlags(
        const GreedyTurnOutcome & before, const GreedyTurnOutcome & after, const CandidateScore & sc) const
    {
        return computeDirtyFlags(snapshotScalars(before), after, sc);
    }

    UnifiedProductionModel::IncrementalDirtyFlags UnifiedProductionModel::computeStateDiff(
        const GreedyTurnOutcome & before, const GreedyTurnOutcome & after) const
    {
        IncrementalDirtyFlags d;
        const std::size_t nEnemies = std::min(before.coverage.size(), after.coverage.size());
        for (std::size_t ei = 0; ei < nEnemies; ++ei)
        {
            const bool covDiff =
                std::bit_cast<std::uint64_t>(before.coverage[ei]) != std::bit_cast<std::uint64_t>(after.coverage[ei]);
            const bool stopDiff =
                ei < before.threatStopTurns.size() && ei < after.threatStopTurns.size() &&
                before.threatStopTurns[ei] != after.threatStopTurns[ei];
            if (covDiff || stopDiff)
                d.covOrStopChangedMask.set(ei);
        }
        d.claimsChanged = (before.claims != after.claims);
        d.directCapChanged = (after.directCapital != before.directCapital);
        d.directVehChanged = (after.directVehicles != before.directVehicles);
        d.hasDirectArmorChanged =
            m_input.totalFriendlyCombatCapital == 0 && ((before.directCapital > 0) != (after.directCapital > 0));
        const bool hadCombat =
            before.directCapital > 0 || before.combatCount > 0 || m_input.totalFriendlyCombatCapital > 0;
        const bool hasCombat =
            after.directCapital > 0 || after.combatCount > 0 || m_input.totalFriendlyCombatCapital > 0;
        d.combatPresenceChanged = (hadCombat != hasCombat);
        d.screensChanged = (after.screens.additionalBodies != before.screens.additionalBodies ||
                            after.screens.assignedVehicles != before.screens.assignedVehicles);
        d.indirectChanged = (after.indirectCount != before.indirectCount);
        d.directChokeChanged = m_totalFrontDirectSlots > 0 &&
            (d.directVehChanged || d.directCapChanged || d.screensChanged || d.indirectChanged);
        d.capperCountChanged = (after.capperCount != before.capperCount);
        d.aaChanged = (after.antiAirCapital != before.antiAirCapital);
        d.navalChanged = !(after.naval == before.naval);
        d.combatTransportSlotsChanged = (after.combatTransportSlots != before.combatTransportSlots ||
                                         after.boughtCombatTransportSlots != before.boughtCombatTransportSlots ||
                                         after.boughtCombatTrSiteMask != before.boughtCombatTrSiteMask);
        d.rescuedFuelChanged = (after.rescuedFuelMask != before.rescuedFuelMask);
        d.capperTransportSlotsChanged = (after.boughtCapperTransportSlots != before.boughtCapperTransportSlots ||
                                         after.boughtTotalCapperTransportSlots != before.boughtTotalCapperTransportSlots);
        d.liveCapperTrSlotsChanged = (after.usedLiveCapperTrSlotMask != before.usedLiveCapperTrSlotMask);
        d.absorbedE0Changed = (after.absorbedE0StrikerMask != before.absorbedE0StrikerMask);
        for (std::size_t c = 0; c < UNIFIED_PROD_MAX_FRONT_COMPONENTS; ++c)
        {
            if (after.frontBoughtCap[c] != before.frontBoughtCap[c])
                d.frontCapChangedMask |= static_cast<std::uint8_t>(std::uint8_t{1} << c);
        }
        return d;
    }

    std::uint8_t UnifiedProductionModel::dirtyComponentMask(
        int siteIdx, int tmplIdx, std::int32_t spawnTurn, const IncrementalDirtyFlags & dirty,
        const DynamicBitMask & combatBoardMask) const
    {
        if (!m_fast)
            return CachedTemplateScore::VALID_ALL;
        const std::size_t sIdx = static_cast<std::size_t>(siteIdx);
        const int sComp = (siteIdx >= 0 && sIdx < m_fast->siteFrontComp.size())
            ? m_fast->siteFrontComp[sIdx] : -1;
        const bool frontCapDirty = sComp >= 0 &&
            (dirty.frontCapChangedMask & static_cast<std::uint8_t>(std::uint8_t{1} << sComp)) != 0;
        if (spawnTurn > 0 && siteIdx >= 0 && sIdx < m_fast->siteOverrunTurn.size() &&
            m_fast->siteOverrunTurn[sIdx] <= spawnTurn &&
            (dirty.covOrStopChangedMask.any() || frontCapDirty))
        {
            return CachedTemplateScore::VALID_ALL;
        }
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        const std::size_t stKey =
            static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
        std::uint8_t dirtyMask = 0;
        if (tmpl.canCapture && tmpl.captureRate > 0 && tmpl.movementPoints > 0)
        {
            const bool hasAnyBoardTr = m_fast->totalWaitingLiveTransportSlots > 0 || m_fast->anyTransportTemplate;
            const bool guardCapDirty = hasAnyBoardTr &&
                !m_fast->guardedFerryEnemyList.empty() &&
                ((stKey < m_fast->waitingTransportBySiteCapTmpl.size() &&
                  !m_fast->waitingTransportBySiteCapTmpl[stKey].empty()) ||
                 (spawnTurn == 0 && stKey < m_fast->boughtTransportBySiteCapTmpl.size() &&
                  !m_fast->boughtTransportBySiteCapTmpl[stKey].empty())) &&
                dirty.covOrStopChangedMask.intersects(m_fast->guardedFerryEnemyMask);
            const bool hqGuardCapDirty = !m_fast->hqGuardEnemyList.empty() &&
                dirty.covOrStopChangedMask.intersects(m_fast->hqGuardEnemyMask);
            if (dirty.claimsChanged || dirty.combatPresenceChanged || dirty.hasDirectArmorChanged ||
                dirty.capperTransportSlotsChanged ||
                (dirty.liveCapperTrSlotsChanged && hasAnyBoardTr) ||
                guardCapDirty || hqGuardCapDirty)
            {
                dirtyMask |= CachedTemplateScore::VALID_CAP;
            }
        }
        if (tmpl.isTransporter && tmpl.loadingPlace > 0)
        {
            bool trCovDirty = false;
            if (stKey < m_fast->transportBySiteTmpl.size())
            {
                const auto & tsd = m_fast->transportBySiteTmpl[stKey];
                trCovDirty = tsd.combatCovMask.any() && dirty.covOrStopChangedMask.intersects(tsd.combatCovMask);
            }
            if (dirty.claimsChanged || dirty.capperCountChanged || dirty.combatTransportSlotsChanged ||
                dirty.capperTransportSlotsChanged || trCovDirty)
                dirtyMask |= CachedTemplateScore::VALID_TR;
        }
        if (tmpl.canResupplyUnits && !m_input.fuelEndangeredUnits.empty() && dirty.rescuedFuelChanged)
            dirtyMask |= CachedTemplateScore::VALID_RESUP;
        if (tmpl.canMoveAndFire && tmpl.movementPoints > 0 &&
            static_cast<std::size_t>(tmplIdx) < m_fast->groundEnemyStrikersByTmpl.size() &&
            m_fast->groundEnemyStrikersByTmpl[static_cast<std::size_t>(tmplIdx)] > 0)
        {
            if (dirty.directCapChanged || dirty.directVehChanged || dirty.screensChanged || dirty.indirectChanged ||
                dirty.covOrStopChangedMask.intersects(m_fast->liveGroundMobileMask))
                dirtyMask |= CachedTemplateScore::VALID_SCR;
        }
        if (tmpl.hasWeapons && tmpl.movementPoints > 0)
        {
            const auto & sc = *m_fast->sc;
            const bool hasBoardLegs =
                (stKey < m_fast->waitingTransportCombatBySiteTmpl.size() &&
                 !m_fast->waitingTransportCombatBySiteTmpl[stKey].empty()) ||
                (stKey < m_fast->boughtTransportCombatBySiteTmpl.size() &&
                 !m_fast->boughtTransportCombatBySiteTmpl[stKey].empty());
            if (stKey >= sc.siteTmplCombatMeta.size() || sc.siteTmplPrecomputed[stKey] == 0 ||
                stKey >= m_fast->dynSiteTmplCombat.size() || !m_fast->dynSiteTmplCombat[stKey].ready)
            {
                dirtyMask |= CachedTemplateScore::VALID_CBT;
            }
            else if (hasBoardLegs && (dirty.combatTransportSlotsChanged ||
                     (combatBoardMask.any() && (dirty.claimsChanged || dirty.covOrStopChangedMask.any()))))
            {
                dirtyMask |= CachedTemplateScore::VALID_CBT;
            }
            else
            {
                const auto & meta = sc.siteTmplCombatMeta[stKey];
                const auto & dyn = m_fast->dynSiteTmplCombat[stKey];
                const std::size_t turnBkt = static_cast<std::size_t>(
                    std::clamp<std::int32_t>(spawnTurn, 0, static_cast<std::int32_t>(PROD_WAVE_BUCKETS - 1)));
                const bool isNaval = (tmpl.unitType & GameEnums::UnitType_Naval) != 0;
                const bool isIndirect = !tmpl.canMoveAndFire && tmpl.maxRange > 1;
                const bool isGroundDirect =
                    tmpl.canMoveAndFire && tmpl.minRange == 1 && !tmpl.bypassesGroundDefense && !isNaval;
                const bool aaHit = dirty.aaChanged && meta.hasAirAaFactoryCounter &&
                    m_input.enemyAirCapital > 0 && !tmpl.bypassesGroundDefense;
                const bool antiSubHit = dirty.navalChanged && meta.hasSubAntiSubFactoryCounter &&
                    m_input.enemySubCapital > 0;
                const bool groundAntiFlakHit = dirty.directCapChanged && meta.hasGroundAntiFlakFactoryCounter &&
                    tmpl.bypassesGroundDefense;
                const bool antiStealthHit = dirty.navalChanged && meta.hasAntiStealthFactoryCounter &&
                    tmpl.isStealthCapable;
                const bool guardUnlockClaimsDirty = (dirty.claimsChanged && !m_fast->guardedFerryEnemyList.empty() &&
                    (isIndirect ? dyn.activeCovMaskUnion[turnBkt] : dyn.activeCovMask[turnBkt][0])
                        .intersects(m_fast->guardedFerryEnemyMask)) ||
                    (!m_fast->guardedFerryEnemyList.empty() && !m_fast->hqGuardEnemyList.empty() &&
                     dirty.covOrStopChangedMask.intersects(m_fast->hqGuardEnemyMask));
                const bool overmatchFrontHit = frontCapDirty &&
                    siteIdx >= 0 && sIdx < m_fast->siteHasOvermatchFront.size() &&
                    m_fast->siteHasOvermatchFront[sIdx] != 0;
                if (isIndirect)
                {
                    if (dirty.covOrStopChangedMask.intersects(dyn.activeCovMaskUnion[turnBkt]) ||
                        dirty.directCapChanged || dirty.directVehChanged ||
                        dirty.screensChanged || dirty.indirectChanged ||
                        (isNaval && dirty.navalChanged) || aaHit || antiSubHit || antiStealthHit ||
                        guardUnlockClaimsDirty || overmatchFrontHit)
                    {
                        dirtyMask |= CachedTemplateScore::VALID_CBT;
                    }
                }
                else
                {
                    if (dirty.covOrStopChangedMask.intersects(dyn.activeCovMask[turnBkt][0]) ||
                        (isGroundDirect && dirty.directChokeChanged) ||
                        (isNaval && dirty.navalChanged) || aaHit || antiSubHit || groundAntiFlakHit ||
                        antiStealthHit || guardUnlockClaimsDirty || overmatchFrontHit)
                    {
                        dirtyMask |= CachedTemplateScore::VALID_CBT;
                    }
                }
            }
        }
        if (static_cast<std::size_t>(siteIdx) < m_fast->siteHasE0PadEvent.size() &&
            m_fast->siteHasE0PadEvent[static_cast<std::size_t>(siteIdx)] != 0)
        {
            const std::size_t si = static_cast<std::size_t>(siteIdx);
            if (spawnTurn == 0)
            {
                if (dirty.absorbedE0Changed)
                    dirtyMask |= CachedTemplateScore::VALID_E0;
            }
            else
            {
                if (dirty.covOrStopChangedMask.intersects(m_fast->sc->siteE0StrikerMask[si]) ||
                    (spawnTurn == 1 && dirty.covOrStopChangedMask.intersects(m_fast->sc->siteE1CapperMask[si])))
                {
                    dirtyMask |= CachedTemplateScore::VALID_E0;
                }
            }
        }
        return dirtyMask;
    }

    UnifiedProductionModel::CachedE0Outcome UnifiedProductionModel::computeE0PadOutcome(
        int siteIdx, int tmplIdx, std::int32_t spawnTurn, std::span<const double> coverage,
        const DynamicBitMask & absorbedE0StrikerMask) const
    {
        CachedE0Outcome res;
        const auto & site = m_input.sites[static_cast<std::size_t>(siteIdx)];
        const bool mayHavePadEvent = site.owner == OwnerSign::Ours &&
            (m_fast ? (static_cast<std::size_t>(siteIdx) < m_fast->siteHasE0PadEvent.size() &&
                       m_fast->siteHasE0PadEvent[static_cast<std::size_t>(siteIdx)] != 0)
                    : (!site.enemyCanStrikeInE0.empty() ||
                       (spawnTurn == 0 && !site.enemyCapperCanStepInE0.empty()) ||
                       (spawnTurn == 1 && !site.enemyCapperCanStepInE1.empty())));
        if (!mayHavePadEvent)
            return res;
        const bool profOn = m_fast && m_fast->prof.enabled;
        FastCache::ScopedTimer e0Timer(profOn, m_fast ? &m_fast->prof.e0Ns : nullptr);
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        const MilliFunds unitCost = templateCostFor(siteIdx, tmplIdx, spawnTurn);
        const std::int32_t siteDefStars = siteDefenseStarsFor(siteIdx, tmplIdx);
        const auto simulateE0 = [&](std::vector<std::size_t> & strikers,
                                    const std::vector<std::size_t> * e0Cappers,
                                    const std::vector<std::size_t> * e1Cappers,
                                    auto && strikerEffHp,
                                    const DynamicBitMask & absorbedMask) -> CachedE0Outcome {
            CachedE0Outcome out;
            const bool hasE0Cappers = spawnTurn == 0 && e0Cappers != nullptr && !e0Cappers->empty();
            bool hasUncovE1Capper = false;
            if (spawnTurn == 1 && e1Cappers != nullptr)
            {
                for (const std::size_t ei : *e1Cappers)
                {
                    if (strikerEffHp(ei) > 0.0)
                    {
                        hasUncovE1Capper = true;
                        break;
                    }
                }
            }
            out.anyPadEvent = !strikers.empty() || hasE0Cappers || hasUncovE1Capper;
            if (!out.anyPadEvent)
                return out;
            out.anyE1CapperReaches = hasUncovE1Capper;
            std::stable_sort(strikers.begin(), strikers.end(), [&](std::size_t a, std::size_t b) {
                const double dA = a < tmpl.enemyFirstStrikeVsMe.size()
                    ? tmpl.enemyFirstStrikeVsMe[a] * strikerEffHp(a) : 0.0;
                const double dB = b < tmpl.enemyFirstStrikeVsMe.size()
                    ? tmpl.enemyFirstStrikeVsMe[b] * strikerEffHp(b) : 0.0;
                return dA > dB;
            });
            std::vector<std::size_t> usedKillerIds;
            for (const std::size_t ei : strikers)
            {
                if (out.remHp <= 0.0)
                    break;
                // Conserve each enemy striker's single E0 action across all Wave-0 factories.
                if (spawnTurn == 0 && absorbedMask.test(ei))
                    continue;
                const auto & enemy = m_input.enemies[ei];
                const double effHp = strikerEffHp(ei);
                if (effHp <= 0.0)
                    continue;
                const double rawStrike = ei < tmpl.enemyFirstStrikeVsMe.size() ? tmpl.enemyFirstStrikeVsMe[ei] : 0.0;
                const double defFactor = modelUnitDefenseFactor(tmpl, siteDefStars, out.remHp);
                const double scaledStrike = rawStrike * (effHp / UNIFIED_PROD_FULL_HP) * defFactor;
                const double hitHp = std::min(out.remHp, scaledStrike / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                if (hitHp <= 0.0)
                    continue;
                const double afterUs = std::max(0.0, out.remHp - hitHp);
                const double rawC = (afterUs > 0.0 && tmpl.hasWeapons &&
                                     canDefenderCounter(enemy.minRange, tmpl.minRange, tmpl.maxRange,
                                                        tmpl.canCounterOnRangeAttacks) &&
                                     ei < tmpl.counterDamageWhenStruck.size())
                    ? tmpl.counterDamageWhenStruck[ei] : 0.0;
                const double eDefFactor = combatDefenseFactor(
                    enemy.defenseBonusPct, 0, effHp, true, m_input.useAdvanceWars4DamageFormula,
                    m_input.terrainDefensePerStarPct, m_input.hpDefenseReduction);
                const double counterHp = std::min(
                    effHp, (rawC * (afterUs / UNIFIED_PROD_FULL_HP) * eDefFactor) / UNIFIED_PROD_HP_PERCENT_PER_STEP);
                const MilliFunds usLoss = static_cast<MilliFunds>(std::llround(
                    (static_cast<double>(unitCost) * hitHp) / UNIFIED_PROD_FULL_HP));
                const MilliFunds eLoss = static_cast<MilliFunds>(std::llround(
                    (static_cast<double>(enemy.replacementCost) * counterHp) / UNIFIED_PROD_FULL_HP));
                const MilliFunds altThreat =
                    (spawnTurn == 0 && enemy.bestE0FriendlyStrikeNet > 0) ? enemy.bestE0FriendlyStrikeNet : 0;
                if ((usLoss - eLoss) > altThreat || (altThreat == 0 && afterUs <= 0.0))
                {
                    out.remHp = afterUs;
                    out.ourSpawnLoss += usLoss;
                    out.enemyCounterLoss += eLoss;
                    out.absorbedAltThreat += altThreat;
                    if (spawnTurn == 0)
                        out.absorbedKillerMask.set(ei);
                    if (hasE0Cappers)
                        usedKillerIds.push_back(ei);
                }
            }
            if (hasE0Cappers)
            {
                for (const std::size_t ei : *e0Cappers)
                {
                    out.anyCapperReaches = true;
                    const bool spentEarlier = absorbedMask.test(ei);
                    if (!spentEarlier && std::ranges::find(usedKillerIds, ei) == usedKillerIds.end())
                        out.unspentCapperFree = true;
                }
            }
            return out;
        };

        const DynamicBitMask emptyMask;
        const std::size_t stKey =
            static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
        if (spawnTurn == 0 && m_fast && stKey < m_fast->sc->siteTmplE0Spawn0Ready.size())
        {
            auto & sc = *m_fast->sc;
            const std::size_t sIdx = static_cast<std::size_t>(siteIdx);
            bool anyRelevantAbsorbed = absorbedE0StrikerMask.intersects(sc.siteE0StrikerMask[sIdx]);
            if (!anyRelevantAbsorbed && absorbedE0StrikerMask.any())
            {
                for (const std::size_t ei : m_fast->siteE0Cappers[sIdx])
                {
                    if (absorbedE0StrikerMask.test(ei))
                    {
                        anyRelevantAbsorbed = true;
                        break;
                    }
                }
            }
            auto fullHp = [&](std::size_t ei) -> double {
                return ei < m_input.enemies.size() ? m_input.enemies[ei].hp : 0.0;
            };
            if (anyRelevantAbsorbed)
            {
                auto & strikers = m_fast->scratchE0Strikers;
                strikers.assign(m_fast->siteE0Strikers[sIdx].begin(), m_fast->siteE0Strikers[sIdx].end());
                return simulateE0(strikers, &m_fast->siteE0Cappers[sIdx], nullptr, fullHp, absorbedE0StrikerMask);
            }
            const FastCache::E0Spawn0Result * cachedPtr = nullptr;
            if (sc.siteTmplE0Spawn0Ready[stKey] != 0)
            {
                cachedPtr = &sc.siteTmplE0Spawn0[stKey];
            }
            else if (m_fast->isParallelWorker)
            {
                if (const auto wit = m_fast->workerSiteTmplE0Spawn0.find(stKey);
                    wit != m_fast->workerSiteTmplE0Spawn0.end())
                {
                    cachedPtr = &wit->second;
                }
            }
            if (cachedPtr == nullptr)
            {
                auto & strikers = m_fast->scratchE0Strikers;
                strikers.assign(m_fast->siteE0Strikers[sIdx].begin(), m_fast->siteE0Strikers[sIdx].end());
                const CachedE0Outcome computed =
                    simulateE0(strikers, &m_fast->siteE0Cappers[sIdx], nullptr, fullHp, emptyMask);
                FastCache::E0Spawn0Result cached;
                cached.remHp = computed.remHp;
                cached.ourSpawnLoss = computed.ourSpawnLoss;
                cached.enemyCounterLoss = computed.enemyCounterLoss;
                cached.absorbedAltThreat = computed.absorbedAltThreat;
                cached.absorbedKillerMask = computed.absorbedKillerMask;
                cached.anyPadEvent = computed.anyPadEvent;
                cached.anyCapperReaches = computed.anyCapperReaches;
                cached.unspentCapperFree = computed.unspentCapperFree;
                cached.anyE1CapperReaches = computed.anyE1CapperReaches;
                if (m_fast->isParallelWorker)
                {
                    cachedPtr = &m_fast->workerSiteTmplE0Spawn0.emplace(stKey, cached).first->second;
                }
                else
                {
                    sc.siteTmplE0Spawn0[stKey] = cached;
                    sc.siteTmplE0Spawn0Ready[stKey] = 1;
                    cachedPtr = &sc.siteTmplE0Spawn0[stKey];
                }
            }
            const auto & cached = *cachedPtr;
            res.remHp = cached.remHp;
            res.ourSpawnLoss = cached.ourSpawnLoss;
            res.enemyCounterLoss = cached.enemyCounterLoss;
            res.absorbedAltThreat = cached.absorbedAltThreat;
            res.absorbedKillerMask = cached.absorbedKillerMask;
            res.anyPadEvent = cached.anyPadEvent;
            res.anyCapperReaches = cached.anyCapperReaches;
            res.unspentCapperFree = cached.unspentCapperFree;
            res.anyE1CapperReaches = cached.anyE1CapperReaches;
            return res;
        }
        if (spawnTurn > 0 && m_fast)
        {
            const std::size_t sIdx = static_cast<std::size_t>(siteIdx);
            auto strikerEffHp = [&](std::size_t ei) -> double {
                const double cov = ei < coverage.size() ? coverage[ei] : 0.0;
                return ei < m_input.enemies.size()
                    ? (m_input.enemies[ei].hp * std::max(0.0, 1.0 - std::max(0.0, cov)))
                    : 0.0;
            };
            auto & strikers = m_fast->scratchE0Strikers;
            strikers.clear();
            for (const std::size_t ei : m_fast->siteE0Strikers[sIdx])
            {
                if (strikerEffHp(ei) > 0.0)
                    strikers.push_back(ei);
            }
            const std::vector<std::size_t> * e1Caps =
                spawnTurn == 1 ? &m_fast->siteE1Cappers[sIdx] : nullptr;
            return simulateE0(strikers, nullptr, e1Caps, strikerEffHp, emptyMask);
        }
        // Fallback when m_fast is null.
        auto strikerEffHp = [&](std::size_t ei) -> double {
            if (ei >= m_input.enemies.size() || m_input.enemies[ei].hp <= 0.0)
                return 0.0;
            if (spawnTurn == 0)
                return m_input.enemies[ei].hp;
            const double cov = ei < coverage.size() ? coverage[ei] : 0.0;
            return m_input.enemies[ei].hp * std::max(0.0, 1.0 - std::max(0.0, cov));
        };
        std::vector<std::size_t> strikers;
        for (std::size_t ei = 0; ei < site.enemyCanStrikeInE0.size() && ei < m_input.enemies.size(); ++ei)
        {
            if (site.enemyCanStrikeInE0[ei] != 0 && strikerEffHp(ei) > 0.0)
                strikers.push_back(ei);
        }
        std::vector<std::size_t> e0Caps;
        if (spawnTurn == 0)
        {
            for (std::size_t ei = 0; ei < site.enemyCapperCanStepInE0.size() && ei < m_input.enemies.size(); ++ei)
            {
                if (site.enemyCapperCanStepInE0[ei] != 0)
                    e0Caps.push_back(ei);
            }
        }
        std::vector<std::size_t> e1Caps;
        if (spawnTurn == 1)
        {
            for (std::size_t ei = 0; ei < site.enemyCapperCanStepInE1.size() && ei < m_input.enemies.size(); ++ei)
            {
                if (site.enemyCapperCanStepInE1[ei] != 0)
                    e1Caps.push_back(ei);
            }
        }
        return simulateE0(strikers, spawnTurn == 0 ? &e0Caps : nullptr, spawnTurn == 1 ? &e1Caps : nullptr,
                          strikerEffHp, spawnTurn == 0 ? absorbedE0StrikerMask : emptyMask);
    }

    void UnifiedProductionModel::finalizeCachedTemplateScore(
        int siteIdx, int tmplIdx, std::int32_t spawnTurn, CachedTemplateScore & slot) const
    {
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        const MilliFunds unitCost = templateCostFor(siteIdx, tmplIdx, spawnTurn);
        CandidateScore & out = slot.finalized;
        out.templateIndex = tmplIdx;
        out.role = ProductionRole::None;
        out.cost = unitCost;
        out.survivingCapital = unitCost;
        out.capperGain = slot.rawCapper;
        out.combatGain = slot.rawCombat;
        out.screenGain = slot.rawScreen;
        out.transportGain = slot.rawTransport;
        out.resupplyGain = slot.rawResupply;
        out.arrivalTurns = slot.combatArrival;
        out.usedCombatTransport = false;
        out.usedBoughtCombatTransport = false;
        out.usedLiveCapperTrSlot = -1;
        out.usedBoughtCapperTransport = false;
        out.rescuedFuelMask.clear();
        out.absorbedE0StrikerMask.clear();
        out.utility = std::max({out.capperGain, out.combatGain, out.screenGain, out.transportGain, out.resupplyGain});
        if (slot.e0.anyPadEvent)
        {
            const MilliFunds oneTurnSiteHoldValue =
                (m_fast && static_cast<std::size_t>(siteIdx) < m_fast->siteOneTurnHoldValue.size())
                ? m_fast->siteOneTurnHoldValue[static_cast<std::size_t>(siteIdx)]
                : 0;
            out.absorbedE0StrikerMask = slot.e0.absorbedKillerMask;
            out.survivingCapital = unitCost - slot.e0.ourSpawnLoss;
            if (slot.e0.remHp <= 0.0)
            {
                out.survivingCapital = 0;
                out.screenGain = 0;
                out.transportGain = 0;
                out.resupplyGain = 0;
                const MilliFunds holdCredit =
                    (slot.e0.anyCapperReaches && !slot.e0.unspentCapperFree) ? oneTurnSiteHoldValue : 0;
                out.capperGain = 0;
                out.combatGain = 0;
                out.utility = std::max<MilliFunds>(
                    0, holdCredit + slot.e0.enemyCounterLoss + slot.e0.absorbedAltThreat - unitCost);
            }
            else
            {
                const double frac = slot.e0.remHp / UNIFIED_PROD_FULL_HP;
                out.capperGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.capperGain) * frac));
                out.combatGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.combatGain) * frac));
                out.screenGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.screenGain) * frac));
                out.transportGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.transportGain) * frac));
                out.resupplyGain = static_cast<MilliFunds>(std::llround(static_cast<double>(out.resupplyGain) * frac));
                const MilliFunds bestRole = std::max({out.capperGain, out.combatGain, out.screenGain, out.transportGain, out.resupplyGain});
                const MilliFunds holdCredit =
                    (slot.e0.anyCapperReaches || slot.e0.anyE1CapperReaches) ? oneTurnSiteHoldValue : 0;
                const MilliFunds idleCost = (!tmpl.hasWeapons && !tmpl.canCapture && bestRole <= 0)
                    ? unitCost : slot.e0.ourSpawnLoss;
                out.utility = std::max<MilliFunds>(
                    0, bestRole + holdCredit + slot.e0.enemyCounterLoss + slot.e0.absorbedAltThreat - idleCost);
            }
        }
        const MilliFunds roleValue = std::max({out.capperGain, out.combatGain, out.screenGain, out.transportGain, out.resupplyGain});
        if (roleValue > 0 && out.survivingCapital > 0)
        {
            if (out.capperGain == roleValue)
                out.role = ProductionRole::Capture;
            else if (out.transportGain == roleValue)
                out.role = ProductionRole::Transport;
            else if (out.combatGain == roleValue)
                out.role = ProductionRole::Combat;
            else if (out.resupplyGain == roleValue)
            {
                out.role = ProductionRole::Resupply;
                out.rescuedFuelMask = slot.resupplyMask;
            }
            else
                out.role = ProductionRole::Screen;
        }
        out.usedCombatTransport = (out.role == ProductionRole::Combat) && slot.combatUsedTransport;
        out.usedBoughtCombatTransport = (out.role == ProductionRole::Combat) && slot.combatUsedBoughtTransport;
        out.usedLiveCapperTrSlot = (out.role == ProductionRole::Capture) ? slot.capperUsedLiveTrSlot : -1;
        out.usedBoughtCapperTransport = (out.role == ProductionRole::Capture) && slot.capperUsedBoughtTransport;
        if (!m_fast || !m_fast->skipClaimedCopy)
        {
            if (out.role == ProductionRole::Transport)
                out.claimedCoverage = slot.transportClaimed;
            else
                out.claimedCoverage = slot.combatClaimed;
        }
    }

    UnifiedProductionModel::CandidateScore UnifiedProductionModel::scoreSiteTemplateIncremental(
        int siteIdx, int tmplIdx, std::int32_t spawnTurn,
        const GreedyTurnOutcome & state, CachedTemplateScore & slot) const
    {
        if (slot.validMask == CachedTemplateScore::VALID_ALL)
            return slot.finalized;
        const auto & tmpl = m_input.templates[static_cast<std::size_t>(tmplIdx)];
        const MilliFunds unitCost = templateCostFor(siteIdx, tmplIdx, spawnTurn);
        if (unitCost <= 0 || !m_fast)
        {
            slot.finalized = quotePurchaseReadOnly(siteIdx, tmplIdx, spawnTurn, state);
            slot.validMask = CachedTemplateScore::VALID_ALL;
            return slot.finalized;
        }
        const MilliFunds fbCap = (siteIdx >= 0 && static_cast<std::size_t>(siteIdx) < m_fast->siteFrontComp.size())
            ? state.frontBoughtCap[static_cast<std::size_t>(m_fast->siteFrontComp[static_cast<std::size_t>(siteIdx)])] : 0;
        if (spawnTurn > 0 && isSiteOverrunAt(siteIdx, spawnTurn, state.coverage, fbCap))
        {
            slot.finalized = CandidateScore{};
            slot.finalized.templateIndex = tmplIdx;
            slot.finalized.cost = unitCost;
            slot.validMask = CachedTemplateScore::VALID_ALL;
            return slot.finalized;
        }
        const bool profOn = m_fast->prof.enabled;
        const MilliFunds effAntiAirCap =
            state.antiAirCapital >= 0 ? state.antiAirCapital : m_input.friendlyAntiAirCapital;
        if ((slot.validMask & CachedTemplateScore::VALID_CAP) == 0)
        {
            slot.rawCapper = 0;
            slot.capperUsedLiveTrSlot = -1;
            slot.capperUsedBoughtTransport = false;
            if (tmpl.canCapture && tmpl.captureRate > 0 && tmpl.movementPoints > 0 && !m_input.properties.empty())
            {
                FastCache::ScopedTimer capTimer(profOn, &m_fast->prof.capNs);
                const std::size_t stKey =
                    static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
                if (stKey < m_fast->sc->siteTmplPrecomputed.size() && m_fast->sc->siteTmplPrecomputed[stKey] == 0)
                    ensureSiteTmplPrecomputed(siteIdx, tmplIdx);
                bool checkLiveTr = false;
                if (m_fast->transportTablesReady &&
                    stKey < m_fast->waitingTransportBySiteCapTmpl.size() &&
                    !m_fast->waitingTransportBySiteCapTmpl[stKey].empty())
                {
                    for (const auto & leg : m_fast->waitingTransportBySiteCapTmpl[stKey])
                    {
                        for (std::uint16_t k = 0; k < leg.slotCount; ++k)
                        {
                            if (!state.usedLiveCapperTrSlotMask.test(static_cast<std::size_t>(leg.slotStart) + k))
                            {
                                checkLiveTr = true;
                                break;
                            }
                        }
                        if (checkLiveTr)
                            break;
                    }
                }
                const bool checkBoughtTr = spawnTurn == 0 && m_fast->transportTablesReady &&
                    state.boughtCapperTransportSlots > 0 &&
                    stKey < m_fast->boughtTransportBySiteCapTmpl.size() &&
                    !m_fast->boughtTransportBySiteCapTmpl[stKey].empty();
                const bool checkWaitingTr = checkLiveTr || checkBoughtTr;
                const std::uint8_t waitingTrMode =
                    static_cast<std::uint8_t>((checkLiveTr ? 1 : 0) | (checkBoughtTr ? 2 : 0));
                const bool hasReachableWalk = stKey < m_fast->sc->siteTmplHasReachableCapProp.size()
                    ? (m_fast->sc->siteTmplHasReachableCapProp[stKey] != 0) : true;
                if (hasReachableWalk || checkWaitingTr)
                {
                    const bool hasCombatPresence =
                        state.directCapital > 0 || state.combatCount > 0 || m_input.totalFriendlyCombatCapital > 0;
                    const bool hasDirectArmor =
                        state.directCapital > 0 || m_input.totalFriendlyCombatCapital > 0;
                    const std::size_t gFerryBits = checkWaitingTr ? m_fast->guardedFerryEnemyList.size() : 0;
                    const std::size_t totalGuardBits = gFerryBits + m_fast->hqGuardEnemyList.size();
                    DynamicBitMask guardUncovMask;
                    if (totalGuardBits > 0)
                    {
                        for (std::size_t gi = 0; gi < gFerryBits; ++gi)
                        {
                            const std::size_t gei = m_fast->guardedFerryEnemyList[gi];
                            const double c = (gei < state.coverage.size() && state.coverage[gei] > 0.0)
                                ? state.coverage[gei] : 0.0;
                            if (c < 1.0)
                                guardUncovMask.set(gi);
                        }
                        for (std::size_t hi = 0; hi < m_fast->hqGuardEnemyList.size(); ++hi)
                        {
                            const std::size_t gei = m_fast->hqGuardEnemyList[hi];
                            const double c = (gei < state.coverage.size() && state.coverage[gei] > 0.0)
                                ? state.coverage[gei] : 0.0;
                            if (c < 1.0)
                                guardUncovMask.set(gFerryBits + hi);
                        }
                    }
                    {
                        auto & activeClaims = m_fast->scratchCapClaims;
                        activeClaims.resize(m_fast->activeCapperProps.size());
                        for (std::size_t i = 0; i < m_fast->activeCapperProps.size(); ++i)
                        {
                            const std::size_t pi = static_cast<std::size_t>(m_fast->activeCapperProps[i]);
                            activeClaims[i] = pi < state.claims.size() ? state.claims[pi] : m_input.horizonTurns;
                        }
                        const DynamicBitMask emptyLiveTrMask;
                        const DynamicBitMaskView keyLiveTrView =
                            checkLiveTr ? state.usedLiveCapperTrSlotMask.view() : emptyLiveTrMask.view();
                        const CapperCacheKeyView cView{
                            siteIdx, tmplIdx, spawnTurn, hasCombatPresence, hasDirectArmor, waitingTrMode,
                            keyLiveTrView, guardUncovMask.view(), activeClaims};
                        if (const auto it = m_fast->capperCache.find(cView); it != m_fast->capperCache.end())
                        {
                            if (profOn)
                                ++m_fast->prof.capHit;
                            slot.rawCapper = it->second.gain;
                            slot.capperUsedLiveTrSlot = it->second.usedLiveCapperTrSlot;
                            slot.capperUsedBoughtTransport = it->second.usedBoughtCapperTransport;
                        }
                        else
                        {
                            if (profOn)
                                ++m_fast->prof.capMiss;
                            std::vector<std::int32_t> captureClaims(state.claims.begin(), state.claims.end());
                            slot.rawCapper = evaluateCapperGain(
                                siteIdx, tmplIdx, spawnTurn, hasCombatPresence, state.capperCount, captureClaims,
                                hasDirectArmor, state.coverage, state.boughtCapperTransportSlots,
                                state.usedLiveCapperTrSlotMask, &slot.capperUsedLiveTrSlot,
                                &slot.capperUsedBoughtTransport);
                            CapperCacheVal cVal;
                            cVal.gain = slot.rawCapper;
                            cVal.usedLiveCapperTrSlot = slot.capperUsedLiveTrSlot;
                            cVal.usedBoughtCapperTransport = slot.capperUsedBoughtTransport;
                            for (std::size_t i = 0; i < captureClaims.size() && i < state.claims.size(); ++i)
                            {
                                if (captureClaims[i] != state.claims[i])
                                    cVal.claimDeltas.emplace_back(i, captureClaims[i]);
                            }
                            CapperCacheKey cKey{
                                siteIdx, tmplIdx, spawnTurn, hasCombatPresence, hasDirectArmor, waitingTrMode,
                                checkLiveTr ? state.usedLiveCapperTrSlotMask : DynamicBitMask{},
                                std::move(guardUncovMask),
                                appendToArena(m_fast->capperClaimsArena, std::span<const std::int32_t>(activeClaims))};
                            m_fast->capperCache.emplace(std::move(cKey), std::move(cVal));
                        }
                    }
                }
            }
        }
        if ((slot.validMask & CachedTemplateScore::VALID_CBT) == 0)
        {
            slot.rawCombat = 0;
            slot.combatArrival = UNIFIED_PROD_UNREACHABLE_TURNS;
            slot.combatUsedTransport = false;
            slot.combatUsedBoughtTransport = false;
            if (!m_fast->skipClaimedCopy)
                slot.combatClaimed.clear();
            CombatEvalResult combatRes;
            if (evaluateCombatGainCached(
                    siteIdx, tmplIdx, spawnTurn, state.coverage, state.directCapital, state.directVehicles,
                    state.combatCount, state.screens.additionalBodies, state.indirectCount, effAntiAirCap,
                    combatRes, state.threatStopTurns, &state.naval,
                    makeCombatBoardMask(state.combatTransportSlots, state.boughtCombatTransportSlots, state.boughtCombatTrSiteMask),
                    fbCap))
            {
                slot.rawCombat = combatRes.gain;
                slot.combatArrival = combatRes.firstFireTurn;
                slot.combatUsedTransport = combatRes.usedCombatTransport;
                slot.combatUsedBoughtTransport = combatRes.usedBoughtCombatTransport;
                if (slot.rawCombat > 0 && !m_fast->guardedFerryEnemyList.empty())
                {
                    slot.rawCombat += evaluateGuardedIslandUnlockGain(
                        siteIdx, tmplIdx, spawnTurn, slot.combatArrival, combatRes.claimedCoverage.span(),
                        state.coverage, state.claims, nullptr);
                }
                if (!m_fast->skipClaimedCopy)
                    slot.combatClaimed = std::move(combatRes.claimedCoverage);
            }
        }
        if ((slot.validMask & CachedTemplateScore::VALID_SCR) == 0)
        {
            slot.rawScreen = evaluateScreenGain(
                siteIdx, tmplIdx, spawnTurn, state.directCapital, state.directVehicles,
                state.indirectCount, state.screens.additionalBodies + state.screens.assignedVehicles,
                state.coverage);
        }
        if ((slot.validMask & CachedTemplateScore::VALID_TR) == 0)
        {
            slot.rawTransport = 0;
            if (!m_fast->skipClaimedCopy)
                slot.transportClaimed.clear();
            if (tmpl.isTransporter && tmpl.loadingPlace > 0 && m_fast->transportTablesReady)
            {
                FastCache::ScopedTimer trTimer(profOn, &m_fast->prof.trNs);
                const std::size_t keyIdx =
                    static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
                if (keyIdx < m_fast->transportBySiteTmpl.size())
                {
                    const auto & tsd = m_fast->transportBySiteTmpl[keyIdx];
                    const std::int32_t boughtCappers =
                        std::max<std::int32_t>(0, state.capperCount - m_input.friendlyCapperCount);
                    const std::int32_t livePlusBoughtCappers =
                        (tsd.compatibleLiveCappers > 0 || tsd.hasOwnCapperFactory)
                            ? (tsd.compatibleLiveCappers + boughtCappers) : state.capperCount;
                    const std::int32_t totalCapperTrSlots =
                        tsd.liveCompatibleTransportSlots + std::max<std::int32_t>(0, state.boughtTotalCapperTransportSlots);
                    const std::int32_t excessLiveCappers =
                        std::max<std::int32_t>(0, livePlusBoughtCappers - totalCapperTrSlots);
                    const bool useFutureFactoryCapper =
                        spawnTurn == 0 && excessLiveCappers == 0 && tsd.hasOwnCapperFactory &&
                        tsd.liveCompatibleTransportCount == 0 && state.boughtTotalCapperTransportSlots == 0;
                    const std::int32_t availCappers = excessLiveCappers + (useFutureFactoryCapper ? 1 : 0);
                    const std::int32_t effAvailCappers = useFutureFactoryCapper ? -1 : availCappers;
                    const std::int32_t effCombatSlots =
                        m_fast->anyCombatTransportTemplate ? state.combatTransportSlots : 0;
                    auto & trCovBits = m_fast->scratchTransportCovBits;
                    trCovBits.resize(tsd.combatCovEnemies.size());
                    for (std::size_t i = 0; i < tsd.combatCovEnemies.size(); ++i)
                    {
                        const std::size_t ei = tsd.combatCovEnemies[i];
                        const double c = (ei < state.coverage.size() && state.coverage[ei] > 0.0)
                            ? state.coverage[ei] : 0.0;
                        trCovBits[i] = std::bit_cast<std::uint64_t>(c);
                    }
                    const TransportCacheKeyView tView{
                        siteIdx, tmplIdx, spawnTurn, effAvailCappers, effCombatSlots, state.claims, trCovBits};
                    if (const auto it = m_fast->transportCache.find(tView); it != m_fast->transportCache.end())
                    {
                        if (profOn)
                            ++m_fast->prof.trHit;
                        slot.rawTransport = it->second.gain;
                        if (!m_fast->skipClaimedCopy)
                            slot.transportClaimed = it->second.claimedCoverage;
                    }
                    else
                    {
                        if (profOn)
                            ++m_fast->prof.trMiss;
                        std::vector<std::int32_t> transportClaims(state.claims.begin(), state.claims.end());
                        SmallClaimedCoverage trClaimed;
                        slot.rawTransport = evaluateTransportGain(
                            siteIdx, tmplIdx, spawnTurn, state.capperCount, transportClaims,
                            state.coverage, effCombatSlots, &trClaimed, state.boughtTotalCapperTransportSlots);
                        FastCache::TransportCacheVal tVal;
                        tVal.gain = slot.rawTransport;
                        for (std::size_t i = 0; i < transportClaims.size() && i < state.claims.size(); ++i)
                        {
                            if (transportClaims[i] != state.claims[i])
                                tVal.claimDeltas.emplace_back(i, transportClaims[i]);
                        }
                        tVal.claimedCoverage = trClaimed;
                        if (!m_fast->skipClaimedCopy)
                            slot.transportClaimed = std::move(trClaimed);
                        TransportCacheKey tKey{
                            siteIdx, tmplIdx, spawnTurn, effAvailCappers, effCombatSlots,
                            std::vector<std::int32_t>(state.claims.begin(), state.claims.end()),
                            std::vector<std::uint64_t>(trCovBits.begin(), trCovBits.end())};
                        m_fast->transportCache.emplace(std::move(tKey), std::move(tVal));
                    }
                }
            }
        }
        if ((slot.validMask & CachedTemplateScore::VALID_RESUP) == 0)
        {
            slot.rawResupply = 0;
            slot.resupplyMask.clear();
            if (tmpl.canResupplyUnits && !m_input.fuelEndangeredUnits.empty())
            {
                slot.rawResupply = evaluateResupplyGain(
                    siteIdx, tmplIdx, spawnTurn, state.rescuedFuelMask, &slot.resupplyMask);
            }
        }
        if ((slot.validMask & CachedTemplateScore::VALID_E0) == 0)
            slot.e0 = computeE0PadOutcome(siteIdx, tmplIdx, spawnTurn, state.coverage, state.absorbedE0StrikerMask);
        slot.validMask = CachedTemplateScore::VALID_ALL;
        finalizeCachedTemplateScore(siteIdx, tmplIdx, spawnTurn, slot);
        return slot.finalized;
    }

    [[gnu::noinline]] UnifiedProductionModel::GreedyTurnOutcome UnifiedProductionModel::evaluateSingleTurnGreedy(std::span<const int> siteIndices, MilliFunds budget,
                                           std::int32_t spawnTurn, std::vector<double> coverage,
                                           std::vector<std::int32_t> claimedTurns,
                                           MilliFunds friendlyDirectCapital,
                                           std::int32_t friendlyDirectVehicles,
                                           std::int32_t friendlyCombatCount,
                                           ScreenInventory screens,
                                           std::int32_t friendlyIndirectCount,
                                           std::int32_t friendlyCapperCount,
                                           MilliFunds friendlyAntiAirCapital,
                                           bool trySeeds,
                                           std::vector<std::int32_t> threatStopTurns,
                                           std::optional<NavalState> navalState,
                                           bool projectActiveClaims,
                                           std::int32_t combatTransportSlots,
                                           const DynamicBitMask & rescuedFuelMask,
                                           std::int32_t boughtCombatTransportSlots,
                                           const DynamicBitMask & boughtCombatTrSiteMask,
                                           const DynamicBitMask & usedLiveCapperTrSlotMask) const
    {
        const bool profOn = m_fast && m_fast->prof.enabled;
        if (profOn)
            ++m_fast->prof.greedyCalls;
        FastCache::ScopedTimer greedyTimer(profOn, m_fast ? &m_fast->prof.greedyNs : nullptr);
        if (threatStopTurns.size() != m_input.enemies.size())
            threatStopTurns.assign(m_input.enemies.size(), m_input.horizonTurns);
        const MilliFunds initAntiAir =
            friendlyAntiAirCapital >= 0 ? friendlyAntiAirCapital : m_input.friendlyAntiAirCapital;
        const NavalState initNaval = navalState.has_value() ? *navalState : initialNavalState();
        GreedyTurnOutcome emptyOut{0, std::max<MilliFunds>(0, budget), coverage, claimedTurns,
                                   friendlyDirectCapital, friendlyDirectVehicles, friendlyCombatCount,
                                   screens, friendlyIndirectCount, friendlyCapperCount, initAntiAir,
                                   threatStopTurns, initNaval, combatTransportSlots, rescuedFuelMask,
                                   {}, 0, {}, 0, boughtCombatTransportSlots, boughtCombatTrSiteMask,
                                   usedLiveCapperTrSlotMask};
        if (siteIndices.empty() || budget <= 0)
            return emptyOut;
        // Pre-score initial state once across all sites/templates so greedy packs, incremental reuse, and Pareto seeds share it.
        const std::size_t nSites = siteIndices.size();
        const std::size_t nTmpls = m_input.templates.size();
        const bool useIncremental = m_fast != nullptr;
        std::vector<std::vector<CandidateScore>> initScores(nSites);
        std::vector<std::vector<CachedTemplateScore>> initSlots(nSites);
        for (std::size_t s = 0; s < nSites; ++s)
        {
            const int siteIdx = siteIndices[s];
            const auto & buildables = m_input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices;
            if (useIncremental)
                initSlots[s].resize(buildables.size());
            if (m_fast && static_cast<std::size_t>(siteIdx) < m_fast->siteMinBuildableCost.size() &&
                budget < m_fast->siteMinBuildableCost[static_cast<std::size_t>(siteIdx)])
            {
                continue;
            }
            initScores[s].reserve(buildables.size());
            for (std::size_t bi = 0; bi < buildables.size(); ++bi)
            {
                const int ti = buildables[bi];
                if (ti < 0 || static_cast<std::size_t>(ti) >= nTmpls)
                    continue;
                if (templateCostFor(siteIdx, ti, spawnTurn) > budget)
                    continue;
                const MilliFunds fbCap = (m_fast && siteIdx >= 0 && static_cast<std::size_t>(siteIdx) < m_fast->siteFrontComp.size())
                    ? emptyOut.frontBoughtCap[static_cast<std::size_t>(m_fast->siteFrontComp[static_cast<std::size_t>(siteIdx)])] : 0;
                const CandidateScore sc = useIncremental
                    ? scoreSiteTemplateIncremental(siteIdx, ti, spawnTurn, emptyOut, initSlots[s][bi])
                    : scoreSiteTemplate(
                          siteIdx, ti, spawnTurn, coverage, claimedTurns, friendlyDirectCapital,
                          friendlyDirectVehicles, friendlyCombatCount, screens,
                          friendlyIndirectCount, friendlyCapperCount, nullptr, initAntiAir,
                          threatStopTurns, &initNaval, combatTransportSlots, rescuedFuelMask, fbCap,
                          0, {}, 0, boughtCombatTransportSlots, boughtCombatTrSiteMask, usedLiveCapperTrSlotMask);
                if (sc.utility > 0)
                    initScores[s].push_back(sc);
            }
        }
        const auto paretoFromScored = [&](const std::vector<CandidateScore> & scored) -> std::vector<int> {
            const auto combined = FastCache::selectParetoFrontier(scored, m_input.templates);
            std::vector<int> ids;
            ids.reserve(combined.size());
            for (const auto & sc : combined) ids.push_back(sc.templateIndex);
            return ids;
        };

        const bool useCarryTail = trySeeds && spawnTurn == UNIFIED_PROD_FUTURE_WAVES;
        const bool useGreedyMemo = trySeeds && m_fast && m_fast->frontHasOvermatchMask == 0;
        const std::size_t waveBkt = static_cast<std::size_t>(
            std::clamp<std::int32_t>(spawnTurn, 0, static_cast<std::int32_t>(PROD_WAVE_BUCKETS - 1)));
        if (useGreedyMemo)
        {
            m_fast->greedyMemoCovArena.clear();
            m_fast->greedyMemoClaimsArena.clear();
            m_fast->greedyMemoStopArena.clear();
        }
        std::unordered_map<FastCache::GreedyMemoArenaKey, FastCache::GreedyMemoVal,
                           FastCache::GreedyMemoKeyHash, FastCache::GreedyMemoKeyEq> greedyMemo(
            useGreedyMemo ? PROD_GREEDY_MEMO_BUCKETS : 1,
            FastCache::GreedyMemoKeyHash{
                m_fast ? &m_fast->greedyMemoCovArena : nullptr,
                m_fast ? &m_fast->greedyMemoClaimsArena : nullptr,
                m_fast ? &m_fast->greedyMemoStopArena : nullptr},
            FastCache::GreedyMemoKeyEq{
                m_fast ? &m_fast->greedyMemoCovArena : nullptr,
                m_fast ? &m_fast->greedyMemoClaimsArena : nullptr,
                m_fast ? &m_fast->greedyMemoStopArena : nullptr});

        const DynamicBitMask emptyMask;
        const auto buildGreedyMemoView = [&](const DynamicBitMask & usedMask, const GreedyTurnOutcome & st) -> FastCache::GreedyMemoKeyView {
            const auto & scRef = *m_fast->sc;
            const auto & waveCovEnemies = m_fast->ownCovRelevantEnemiesByWave[waveBkt];
            const auto & waveStopEnemies = m_fast->ownStopRelevantEnemiesByWave[waveBkt];
            auto & covBits = m_fast->scratchCoverageBits;
            covBits.resize(waveCovEnemies.size());
            for (std::size_t i = 0; i < waveCovEnemies.size(); ++i)
            {
                const std::size_t ei = waveCovEnemies[i];
                const double c = (ei < st.coverage.size() && st.coverage[ei] > 0.0) ? st.coverage[ei] : 0.0;
                covBits[i] = std::bit_cast<std::uint64_t>(c);
            }
            const std::int32_t horizon = m_input.horizonTurns;
            std::span<const std::int32_t> claimsSpan = st.claims;
            if (projectActiveClaims)
            {
                auto & activeClaims = m_fast->scratchWaveClaims;
                activeClaims.resize(m_fast->activeCapperProps.size());
                for (std::size_t i = 0; i < m_fast->activeCapperProps.size(); ++i)
                {
                    const std::size_t pi = static_cast<std::size_t>(m_fast->activeCapperProps[i]);
                    activeClaims[i] = pi < st.claims.size() ? st.claims[pi] : horizon;
                }
                claimsSpan = activeClaims;
            }
            auto & stopBuf = m_fast->scratchStopTurns;
            stopBuf.resize(waveStopEnemies.size());
            for (std::size_t i = 0; i < waveStopEnemies.size(); ++i)
            {
                const std::size_t ei = waveStopEnemies[i];
                const double c = ei < st.coverage.size() ? st.coverage[ei] : 0.0;
                const bool hasThreat = ei < m_enemyPerTurnThreat.size() && m_enemyPerTurnThreat[ei] > 0;
                stopBuf[i] = (c > 0.0 && hasThreat && ei < st.threatStopTurns.size())
                    ? st.threatStopTurns[ei] : horizon;
            }
            NavalState effNaval = m_fast->hasOwnNavalSite ? st.naval : NavalState{};
            effNaval.stealthCapital = m_fast->hasAnyStealthTemplate ? st.naval.stealthCapital : 0;
            if (m_input.enemySubCapital <= 0 || scRef.maxOwnSubAntiSubThreshold <= 0)
                effNaval.antiSubCapital = 0;
            else
                effNaval.antiSubCapital = std::min(effNaval.antiSubCapital, scRef.maxOwnSubAntiSubThreshold);
            return FastCache::GreedyMemoKeyView{
                usedMask.view(),
                st.remainingFunds,
                st.directCapital,
                st.directVehicles,
                (st.directCapital > 0 || st.combatCount > 0 || m_input.totalFriendlyCombatCapital > 0) ? 1 : 0,
                st.screens.additionalBodies,
                st.screens.assignedVehicles,
                st.indirectCount,
                (m_fast->anyTransportTemplate || m_fast->totalWaitingLiveTransportSlots > 0) ? st.capperCount : 0,
                (m_input.enemyAirCapital > 0 && scRef.maxOwnAirAaThreshold > 0)
                    ? std::min(st.antiAirCapital, scRef.maxOwnAirAaThreshold) : 0,
                effNaval,
                m_fast->anyCombatTransportTemplate ? st.combatTransportSlots : 0,
                m_fast->anyCombatTransportTemplate ? st.boughtCombatTransportSlots : 0,
                m_fast->anyTransportTemplate ? st.boughtCapperTransportSlots : 0,
                m_fast->anyCombatTransportTemplate ? st.boughtCombatTrSiteMask.view() : emptyMask.view(),
                m_input.fuelEndangeredUnits.empty() ? emptyMask.view() : st.rescuedFuelMask.view(),
                m_fast->totalWaitingLiveTransportSlots > 0 ? st.usedLiveCapperTrSlotMask.view() : emptyMask.view(),
                covBits,
                claimsSpan,
                stopBuf};
        };
        const auto commitGreedyMemoKey = [&](const FastCache::GreedyMemoKeyView & v) -> FastCache::GreedyMemoArenaKey {
            FastCache::GreedyMemoArenaKey k;
            k.usedMask = DynamicBitMask::fromView(v.usedMask);
            k.remainingFunds = v.remainingFunds;
            k.directCapital = v.directCapital;
            k.directVehicles = v.directVehicles;
            k.combatFlag = v.combatFlag;
            k.screenBodies = v.screenBodies;
            k.screenVehicles = v.screenVehicles;
            k.indirectCount = v.indirectCount;
            k.capperCount = v.capperCount;
            k.antiAirCapital = v.antiAirCapital;
            k.naval = v.naval;
            k.combatTransportSlots = v.combatTransportSlots;
            k.boughtCombatTransportSlots = v.boughtCombatTransportSlots;
            k.boughtCapperTransportSlots = v.boughtCapperTransportSlots;
            k.boughtCombatTrSiteMask = DynamicBitMask::fromView(v.boughtCombatTrSiteMask);
            k.rescuedFuelMask = DynamicBitMask::fromView(v.rescuedFuelMask);
            k.usedLiveCapperTrSlotMask = DynamicBitMask::fromView(v.usedLiveCapperTrSlotMask);
            k.covSpan = appendToArena(m_fast->greedyMemoCovArena, v.covBits);
            k.claimsSpan = appendToArena(m_fast->greedyMemoClaimsArena, v.claims);
            k.stopSpan = appendToArena(m_fast->greedyMemoStopArena, v.stopTurns);
            return k;
        };

        // Compare greedy efficiency pack and raw-utility pack, plus single highest-value unit + greedy fill.
        int effFirstSite = -1;
        int effFirstTmpl = -1;
        int topSite = -1;
        int topTmpl = -1;
        std::vector<std::uint8_t> used(nSites, 0);
        std::vector<std::vector<CachedTemplateScore>> curSlots;
        if (useIncremental)
            curSlots.resize(nSites);
        GreedyTurnOutcome scratchOut;
        GreedyTurnOutcome best;
        MilliFunds bestScore = -1;

        const auto runGreedyInto = [&](int forcedSite, int forcedTmpl, bool packByRawUtility,
                                       GreedyTurnOutcome & out,
                                       int * recordedFirstSite = nullptr,
                                       int * recordedFirstTmpl = nullptr,
                                       int * recordedPickCount = nullptr) -> MilliFunds {
            out.utility = 0;
            out.remainingFunds = budget;
            out.coverage = coverage;
            out.claims = claimedTurns;
            out.directCapital = friendlyDirectCapital;
            out.directVehicles = friendlyDirectVehicles;
            out.combatCount = friendlyCombatCount;
            out.screens = screens;
            out.indirectCount = friendlyIndirectCount;
            out.capperCount = friendlyCapperCount;
            out.antiAirCapital = initAntiAir;
            out.threatStopTurns = threatStopTurns;
            out.naval = initNaval;
            out.combatTransportSlots = combatTransportSlots;
            out.rescuedFuelMask = rescuedFuelMask;
            out.frontBoughtCap.fill(0);
            out.boughtCapperTransportSlots = 0;
            out.absorbedE0StrikerMask.clear();
            out.boughtTotalCapperTransportSlots = 0;
            out.boughtCombatTransportSlots = boughtCombatTransportSlots;
            out.boughtCombatTrSiteMask = boughtCombatTrSiteMask;
            out.usedLiveCapperTrSlotMask = usedLiveCapperTrSlotMask;
            std::fill(used.begin(), used.end(), 0);
            DynamicBitMask usedMask;
            int pickCount = 0;
            bool curSlotsReady = false;
            const auto initIncrementalFromBase = [&]() {
                if (!useIncremental || curSlotsReady)
                    return;
                curSlots = initSlots;
                curSlotsReady = true;
            };
            const auto invalidateAfterPick = [&](const GreedyScalarSnapshot & before, const CandidateScore & sc) {
                if (!useIncremental)
                    return;
                initIncrementalFromBase();
                const IncrementalDirtyFlags dirty = computeDirtyFlags(before, out, sc);
                const DynamicBitMask cBoardMask = makeCombatBoardMask(
                    out.combatTransportSlots, out.boughtCombatTransportSlots, out.boughtCombatTrSiteMask);
                for (std::size_t s = 0; s < nSites; ++s)
                {
                    if (used[s])
                        continue;
                    const int siteIdx = siteIndices[s];
                    if (out.remainingFunds < m_fast->siteMinBuildableCost[static_cast<std::size_t>(siteIdx)])
                        continue;
                    const auto & buildables = m_input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices;
                    for (std::size_t bi = 0; bi < buildables.size(); ++bi)
                    {
                        if (curSlots[s][bi].validMask == 0)
                            continue;
                        const int ti = buildables[bi];
                        if (ti < 0 || static_cast<std::size_t>(ti) >= nTmpls ||
                            templateCostFor(siteIdx, ti, spawnTurn) > out.remainingFunds)
                        {
                            continue;
                        }
                        curSlots[s][bi].validMask &= ~dirtyComponentMask(siteIdx, ti, spawnTurn, dirty, cBoardMask);
                    }
                }
            };

            const auto canStageGreedyCombatFerry = [&](int sIdx, int tIdx, const GreedyTurnOutcome & st, const CandidateScore & sc) -> bool {
                if (!m_fast || !m_fast->transportTablesReady || !m_fast->anyCombatTransportTemplate ||
                    m_fast->totalLiveIdleCombatTransportCount > 0 || st.combatTransportSlots > 0 ||
                    sc.survivingCapital <= 0)
                {
                    return false;
                }
                const std::size_t stKey =
                    static_cast<std::size_t>(sIdx) * m_input.templates.size() + static_cast<std::size_t>(tIdx);
                if (stKey >= m_fast->transportBySiteTmpl.size())
                    return false;
                const auto & tsd = m_fast->transportBySiteTmpl[stKey];
                return !tsd.factoryCombatLegs.empty() &&
                    tsd.maxInterceptLoss < templateCostFor(sIdx, tIdx, spawnTurn);
            };
            const bool allowMemo = useGreedyMemo && !packByRawUtility;
            std::vector<std::pair<FastCache::GreedyMemoArenaKey, MilliFunds>> pendingMemo;
            if (forcedSite >= 0 && forcedTmpl >= 0)
            {
                const int forcedSiteIdx = siteIndices[static_cast<std::size_t>(forcedSite)];
                const CandidateScore * cachedForced = nullptr;
                for (const auto & cand : initScores[static_cast<std::size_t>(forcedSite)])
                {
                    if (cand.templateIndex == forcedTmpl)
                    {
                        cachedForced = &cand;
                        break;
                    }
                }
                const GreedyScalarSnapshot before = snapshotScalars(out);
                CandidateScore committedSc;
                bool forcedIsStaging = false;
                const MilliFunds forcedFbCap = (m_fast && forcedSiteIdx >= 0 && static_cast<std::size_t>(forcedSiteIdx) < m_fast->siteFrontComp.size())
                    ? out.frontBoughtCap[static_cast<std::size_t>(m_fast->siteFrontComp[static_cast<std::size_t>(forcedSiteIdx)])] : 0;
                if (cachedForced != nullptr && cachedForced->cost <= out.remainingFunds && cachedForced->utility > 0)
                {
                    committedSc = *cachedForced;
                }
                else if (m_fast && m_fast->anyCombatTransportTemplate &&
                         m_fast->totalLiveIdleCombatTransportCount == 0 && out.combatTransportSlots == 0 &&
                         templateCostFor(forcedSiteIdx, forcedTmpl, spawnTurn) <= out.remainingFunds)
                {
                    committedSc = scoreSiteTemplate(
                        forcedSiteIdx, forcedTmpl, spawnTurn, out.coverage,
                        out.claims, out.directCapital, out.directVehicles, out.combatCount, out.screens,
                        out.indirectCount, out.capperCount, &out.claims, out.antiAirCapital, out.threatStopTurns,
                        &out.naval, out.combatTransportSlots, out.rescuedFuelMask, forcedFbCap,
                        out.boughtCapperTransportSlots, out.absorbedE0StrikerMask,
                        out.boughtTotalCapperTransportSlots,
                        out.boughtCombatTransportSlots, out.boughtCombatTrSiteMask,
                        out.usedLiveCapperTrSlotMask);
                    forcedIsStaging = canStageGreedyCombatFerry(forcedSiteIdx, forcedTmpl, out, committedSc);
                }
                if (committedSc.templateIndex < 0 || committedSc.cost > out.remainingFunds ||
                    (committedSc.utility <= 0 && !forcedIsStaging))
                {
                    out = emptyOut;
                    if (recordedPickCount != nullptr) *recordedPickCount = 0;
                    return (useCarryTail && out.remainingFunds > 0)
                        ? (out.utility + evaluateWaveCarryoverLp(siteIndices, out, spawnTurn + 1, projectActiveClaims))
                        : out.utility;
                }
                if (!forcedIsStaging &&
                    (m_input.templates[static_cast<std::size_t>(forcedTmpl)].canCapture ||
                     m_input.templates[static_cast<std::size_t>(forcedTmpl)].isTransporter ||
                     committedSc.usedCombatTransport ||
                     (committedSc.role == ProductionRole::Combat && m_fast && !m_fast->guardedFerryEnemyList.empty())))
                {
                    committedSc = scoreSiteTemplate(
                        forcedSiteIdx, forcedTmpl, spawnTurn, out.coverage,
                        out.claims, out.directCapital, out.directVehicles, out.combatCount, out.screens,
                        out.indirectCount, out.capperCount, &out.claims, out.antiAirCapital, out.threatStopTurns,
                        &out.naval, out.combatTransportSlots, out.rescuedFuelMask, forcedFbCap,
                        out.boughtCapperTransportSlots, out.absorbedE0StrikerMask,
                        out.boughtTotalCapperTransportSlots,
                        out.boughtCombatTransportSlots, out.boughtCombatTrSiteMask,
                        out.usedLiveCapperTrSlotMask);
                    if (committedSc.cost > out.remainingFunds || committedSc.utility <= 0)
                    {
                        out = emptyOut;
                        if (recordedPickCount != nullptr) *recordedPickCount = 0;
                        return (useCarryTail && out.remainingFunds > 0)
                            ? (out.utility + evaluateWaveCarryoverLp(siteIndices, out, spawnTurn + 1, projectActiveClaims))
                            : out.utility;
                    }
                }
                advancePurchase(out, committedSc, forcedSiteIdx);
                used[static_cast<std::size_t>(forcedSite)] = 1;
                usedMask.set(static_cast<std::size_t>(forcedSite));
                ++pickCount;
                if (allowMemo && pickCount < static_cast<int>(nSites))
                {
                    const FastCache::GreedyMemoKeyView mv = buildGreedyMemoView(usedMask, out);
                    if (const auto it = greedyMemo.find(mv); it != greedyMemo.end())
                    {
                        if (profOn)
                            ++m_fast->prof.greedyMemoHit;
                        const MilliFunds finalUtil = out.utility + it->second.deltaUtility;
                        const MilliFunds finalScore = finalUtil + it->second.carryTail;
                        if (bestScore < 0 || finalScore > bestScore ||
                            (finalScore == bestScore && finalUtil > best.utility))
                        {
                            out = it->second.finalOutcome;
                            out.utility = finalUtil;
                        }
                        else
                        {
                            out.utility = finalUtil;
                        }
                        return finalScore;
                    }
                    pendingMemo.emplace_back(commitGreedyMemoKey(mv), out.utility);
                }
                invalidateAfterPick(before, committedSc);
            }
            bool firstPick = true;
            for (;;)
            {
                int bestS = -1;
                CandidateScore bestCand;
                double bestEfficiency = -1.0;
                const bool useInitScores = firstPick && forcedSite < 0;
                for (int s = 0; s < static_cast<int>(nSites); ++s)
                {
                    if (used[static_cast<std::size_t>(s)])
                        continue;
                    if (useInitScores)
                    {
                        for (const auto & sc : initScores[static_cast<std::size_t>(s)])
                        {
                            if (sc.cost > out.remainingFunds || sc.utility <= 0)
                                continue;
                            const double eff = packByRawUtility
                                ? static_cast<double>(sc.utility)
                                : (static_cast<double>(sc.utility) /
                                   static_cast<double>(std::max<MilliFunds>(1, sc.cost)));
                            if (eff > bestEfficiency ||
                                (eff == bestEfficiency && sc.utility > bestCand.utility))
                            {
                                bestEfficiency = eff;
                                bestCand = sc;
                                bestS = s;
                            }
                        }
                        continue;
                    }
                    const int siteIdx = siteIndices[static_cast<std::size_t>(s)];
                    if (m_fast && static_cast<std::size_t>(siteIdx) < m_fast->siteMinBuildableCost.size() &&
                        out.remainingFunds < m_fast->siteMinBuildableCost[static_cast<std::size_t>(siteIdx)])
                    {
                        continue;
                    }
                    const auto & buildables = m_input.sites[static_cast<std::size_t>(siteIdx)].buildableTemplateIndices;
                    for (std::size_t bi = 0; bi < buildables.size(); ++bi)
                    {
                        const int ti = buildables[bi];
                        if (ti < 0 || static_cast<std::size_t>(ti) >= nTmpls)
                            continue;
                        if (templateCostFor(siteIdx, ti, spawnTurn) > out.remainingFunds)
                            continue;
                        CandidateScore sc;
                        if (useIncremental && curSlotsReady)
                        {
                            auto & slot = curSlots[static_cast<std::size_t>(s)][bi];
                            if (slot.validMask == CachedTemplateScore::VALID_ALL)
                            {
                                if (profOn)
                                    ++m_fast->prof.incHit;
                                sc = slot.finalized;
                            }
                            else
                            {
                                if (profOn)
                                    ++m_fast->prof.incMiss;
                                sc = scoreSiteTemplateIncremental(siteIdx, ti, spawnTurn, out, slot);
                            }
                        }
                        else
                        {
                            if (profOn)
                                ++m_fast->prof.incMiss;
                            const MilliFunds sFbCap = (m_fast && siteIdx >= 0 && static_cast<std::size_t>(siteIdx) < m_fast->siteFrontComp.size())
                                ? out.frontBoughtCap[static_cast<std::size_t>(m_fast->siteFrontComp[static_cast<std::size_t>(siteIdx)])] : 0;
                            sc = scoreSiteTemplate(
                                siteIdx, ti, spawnTurn, out.coverage, out.claims, out.directCapital,
                                out.directVehicles, out.combatCount, out.screens, out.indirectCount,
                                out.capperCount, nullptr, out.antiAirCapital, out.threatStopTurns,
                                &out.naval, out.combatTransportSlots, out.rescuedFuelMask, sFbCap,
                                out.boughtCapperTransportSlots, out.absorbedE0StrikerMask,
                                out.boughtTotalCapperTransportSlots,
                                out.boughtCombatTransportSlots, out.boughtCombatTrSiteMask,
                                out.usedLiveCapperTrSlotMask);
                        }
                        if (sc.utility <= 0)
                            continue;
                        const double eff = packByRawUtility
                            ? static_cast<double>(sc.utility)
                            : (static_cast<double>(sc.utility) /
                               static_cast<double>(std::max<MilliFunds>(1, sc.cost)));
                        if (eff > bestEfficiency ||
                            (eff == bestEfficiency && sc.utility > bestCand.utility))
                        {
                            bestEfficiency = eff;
                            bestCand = sc;
                            bestS = s;
                        }
                    }
                }
                if (bestS < 0 || bestCand.utility <= 0)
                    break;
                if (firstPick && recordedFirstSite != nullptr && recordedFirstTmpl != nullptr)
                {
                    *recordedFirstSite = bestS;
                    *recordedFirstTmpl = bestCand.templateIndex;
                }
                firstPick = false;
                const GreedyScalarSnapshot before = snapshotScalars(out);
                CandidateScore committedSc = bestCand;
                const int bestSiteIdx = siteIndices[static_cast<std::size_t>(bestS)];
                const MilliFunds bestFbCap = (m_fast && bestSiteIdx >= 0 && static_cast<std::size_t>(bestSiteIdx) < m_fast->siteFrontComp.size())
                    ? out.frontBoughtCap[static_cast<std::size_t>(m_fast->siteFrontComp[static_cast<std::size_t>(bestSiteIdx)])] : 0;
                if (m_input.templates[static_cast<std::size_t>(bestCand.templateIndex)].canCapture ||
                    m_input.templates[static_cast<std::size_t>(bestCand.templateIndex)].isTransporter ||
                    committedSc.usedCombatTransport ||
                    (committedSc.role == ProductionRole::Combat && m_fast && !m_fast->guardedFerryEnemyList.empty()))
                {
                    committedSc = scoreSiteTemplate(
                        bestSiteIdx, bestCand.templateIndex, spawnTurn, out.coverage,
                        out.claims, out.directCapital, out.directVehicles, out.combatCount, out.screens,
                        out.indirectCount, out.capperCount, &out.claims, out.antiAirCapital, out.threatStopTurns,
                        &out.naval, out.combatTransportSlots, out.rescuedFuelMask, bestFbCap,
                        out.boughtCapperTransportSlots, out.absorbedE0StrikerMask,
                        out.boughtTotalCapperTransportSlots,
                        out.boughtCombatTransportSlots, out.boughtCombatTrSiteMask,
                        out.usedLiveCapperTrSlotMask);
                }
                advancePurchase(out, committedSc, bestSiteIdx);
                used[static_cast<std::size_t>(bestS)] = 1;
                usedMask.set(static_cast<std::size_t>(bestS));
                ++pickCount;
                if (allowMemo && pickCount < static_cast<int>(nSites))
                {
                    const FastCache::GreedyMemoKeyView mv = buildGreedyMemoView(usedMask, out);
                    if (const auto it = greedyMemo.find(mv); it != greedyMemo.end())
                    {
                        if (profOn)
                            ++m_fast->prof.greedyMemoHit;
                        const MilliFunds finalUtil = out.utility + it->second.deltaUtility;
                        const MilliFunds finalScore = finalUtil + it->second.carryTail;
                        if (bestScore < 0 || finalScore > bestScore ||
                            (finalScore == bestScore && finalUtil > best.utility))
                        {
                            out = it->second.finalOutcome;
                            out.utility = finalUtil;
                        }
                        else
                        {
                            out.utility = finalUtil;
                        }
                        if (recordedPickCount != nullptr)
                            *recordedPickCount = pickCount;
                        for (auto & [pk, baseU] : pendingMemo)
                        {
                            GreedyTurnOutcome memoOut = it->second.finalOutcome;
                            memoOut.utility = finalUtil - baseU;
                            greedyMemo.emplace(std::move(pk), FastCache::GreedyMemoVal{finalUtil - baseU, it->second.carryTail, std::move(memoOut)});
                        }
                        return finalScore;
                    }
                    pendingMemo.emplace_back(commitGreedyMemoKey(mv), out.utility);
                }
                invalidateAfterPick(before, committedSc);
            }
            if (recordedPickCount != nullptr)
                *recordedPickCount = pickCount;
            const MilliFunds carryTail = (useCarryTail && out.remainingFunds > 0)
                ? evaluateWaveCarryoverLp(siteIndices, out, spawnTurn + 1, projectActiveClaims)
                : 0;
            for (auto & [pk, baseU] : pendingMemo)
            {
                GreedyTurnOutcome memoOut = out;
                memoOut.utility = out.utility - baseU;
                greedyMemo.emplace(std::move(pk), FastCache::GreedyMemoVal{out.utility - baseU, carryTail, std::move(memoOut)});
            }
            return out.utility + carryTail;
        };

        bestScore = runGreedyInto(-1, -1, false, best, &effFirstSite, &effFirstTmpl);
        int rawPackPickCount = 0;
        const MilliFunds rawScore = runGreedyInto(-1, -1, true, scratchOut, &topSite, &topTmpl, &rawPackPickCount);
        if (rawScore > bestScore || (rawScore == bestScore && scratchOut.utility > best.utility))
        {
            std::swap(best, scratchOut);
            bestScore = rawScore;
        }
        if (!trySeeds)
            return best;
        // Seed greedy fill from each Pareto cost tier on the lead site per site type so expensive units never lock out higher-total mixes.
        std::vector<int> seedSites;
        if (topSite >= 0)
            seedSites.push_back(topSite);
        std::vector<QString> seenBuildingIds;
        if (topSite >= 0)
            seenBuildingIds.push_back(m_input.sites[static_cast<std::size_t>(siteIndices[static_cast<std::size_t>(topSite)])].buildingId);
        for (int s = 0; s < static_cast<int>(nSites); ++s)
        {
            const QString & bId = m_input.sites[static_cast<std::size_t>(siteIndices[static_cast<std::size_t>(s)])].buildingId;
            if (std::ranges::find(seenBuildingIds, bId) == seenBuildingIds.end())
            {
                seenBuildingIds.push_back(bId);
                seedSites.push_back(s);
            }
        }
        for (const int seedS : seedSites)
        {
            std::vector<int> seedTemplates = paretoFromScored(initScores[static_cast<std::size_t>(seedS)]);
            if (seedS == topSite && topTmpl >= 0 &&
                std::ranges::find(seedTemplates, topTmpl) == seedTemplates.end())
            {
                seedTemplates.push_back(topTmpl);
            }
            if (m_fast && m_fast->transportTablesReady && m_fast->anyCombatTransportTemplate &&
                m_fast->totalLiveIdleCombatTransportCount == 0 && combatTransportSlots == 0)
            {
                const int sSiteIdx = siteIndices[static_cast<std::size_t>(seedS)];
                for (const int cti : m_input.sites[static_cast<std::size_t>(sSiteIdx)].buildableTemplateIndices)
                {
                    if (cti < 0 || static_cast<std::size_t>(cti) >= nTmpls)
                        continue;
                    const auto & ct = m_input.templates[static_cast<std::size_t>(cti)];
                    const MilliFunds ctCost = templateCostFor(sSiteIdx, cti, spawnTurn);
                    if (!ct.isTransporter || ct.loadingPlace <= 0 || ctCost <= 0 || ctCost > budget)
                        continue;
                    const std::size_t stKey =
                        static_cast<std::size_t>(sSiteIdx) * nTmpls + static_cast<std::size_t>(cti);
                    if (stKey < m_fast->transportBySiteTmpl.size() &&
                        !m_fast->transportBySiteTmpl[stKey].factoryCombatLegs.empty() &&
                        m_fast->transportBySiteTmpl[stKey].maxInterceptLoss < ctCost &&
                        std::ranges::find(seedTemplates, cti) == seedTemplates.end())
                    {
                        seedTemplates.push_back(cti);
                    }
                }
            }
            for (const int ti : seedTemplates)
            {
                if (seedS == effFirstSite && ti == effFirstTmpl)
                    continue;
                if (rawPackPickCount <= 1 && seedS == topSite && ti == topTmpl)
                    continue;
                const MilliFunds altScore = runGreedyInto(seedS, ti, false, scratchOut);
                if (altScore > bestScore || (altScore == bestScore && scratchOut.utility > best.utility))
                {
                    std::swap(best, scratchOut);
                    bestScore = altScore;
                }
            }
        }
        return best;
    }

    MilliFunds UnifiedProductionModel::evaluateWaveCarryoverLp(
        std::span<const int> allOwnSites, const GreedyTurnOutcome & postWave, std::int32_t nextWave,
        bool projectActiveClaims) const
    {
        const bool profOn = m_fast && m_fast->prof.enabled;
        FastCache::ScopedTimer carryTimer(profOn, m_fast ? &m_fast->prof.carryNs : nullptr);
        if (allOwnSites.empty() || postWave.remainingFunds <= 0 || nextWave >= m_input.horizonTurns - 1)
            return 0;
        const MilliFunds waveRepair = (nextWave == 2) ? m_input.wave2RepairBill : 0;
        const MilliFunds nextIncome = std::max<MilliFunds>(0, scheduledIncomeForWave(nextWave, postWave.claims) - waveRepair);
        const MilliFunds nextFunds = nextIncome + postWave.remainingFunds;
        if (nextFunds <= nextIncome)
            return 0;
        const std::size_t siteCount = allOwnSites.size();
        const std::size_t tmplCount = m_input.templates.size();
        FastCache::CarryoverLpCurve localCurve;
        FastCache::CarryoverLpCurve * curvePtr = &localCurve;
        if (m_fast)
        {
            const auto & sc = *m_fast->sc;
            const std::int32_t horizon = m_input.horizonTurns;
            const std::int32_t baseDirectVeh = effectiveDirectVehicles();
            const MilliFunds anchor = (m_input.friendlyDirectCapital > 0 && baseDirectVeh > 0)
                ? std::max(std::max<MilliFunds>(1, m_input.friendlyDirectCapital / baseDirectVeh),
                           sc.maxOwnMinDirectVehicleCost)
                : (2 * m_fast->maxOwnBuildableCost);
            const std::int32_t kMax = static_cast<std::int32_t>(siteCount);
            const __int128 c1 = static_cast<__int128>(anchor) * static_cast<__int128>(postWave.directVehicles + kMax);
            const __int128 maxIndReq = std::max(m_fast->maxOwnBuildableCost, m_fast->groundSimulEnemyDirectCap);
            const __int128 c2 = maxIndReq * static_cast<__int128>(postWave.indirectCount + kMax + 1);
            const __int128 c3 = static_cast<__int128>(m_fast->maxOwnBuildableCost) * 2;
            const __int128 sat128 = std::max<__int128>({c1, c2, c3, 1});
            const MilliFunds satDirectCap = sat128 > static_cast<__int128>(std::numeric_limits<MilliFunds>::max())
                ? std::numeric_limits<MilliFunds>::max()
                : static_cast<MilliFunds>(sat128);
            const MilliFunds effDirectCap = std::min(postWave.directCapital, satDirectCap);
            const MilliFunds effAntiAir = (m_input.enemyAirCapital > 0 && sc.maxOwnAirAaThreshold > 0)
                ? std::min(postWave.antiAirCapital, sc.maxOwnAirAaThreshold) : 0;
            NavalState effNaval = m_fast->hasOwnNavalSite ? postWave.naval : NavalState{};
            effNaval.stealthCapital = m_fast->hasAnyStealthTemplate ? postWave.naval.stealthCapital : 0;
            if (m_input.enemySubCapital <= 0 || sc.maxOwnSubAntiSubThreshold <= 0)
                effNaval.antiSubCapital = 0;
            else
                effNaval.antiSubCapital = std::min(effNaval.antiSubCapital, sc.maxOwnSubAntiSubThreshold);
            const std::int32_t hasCombatFlag =
                (postWave.directCapital > 0 || postWave.combatCount > 0 || m_input.totalFriendlyCombatCapital > 0) ? 1 : 0;
            const std::int32_t effCapperCount =
                (m_fast->anyTransportTemplate || m_fast->totalWaitingLiveTransportSlots > 0) ? postWave.capperCount : 0;

            const std::size_t carryWaveBkt = static_cast<std::size_t>(
                std::clamp<std::int32_t>(nextWave, 0, static_cast<std::int32_t>(PROD_WAVE_BUCKETS - 1)));
            const auto & waveCovEnemies = m_fast->ownCovRelevantEnemiesByWave[carryWaveBkt];
            const auto & waveStopEnemies = m_fast->ownStopRelevantEnemiesByWave[carryWaveBkt];
            auto & covBits = m_fast->scratchCoverageBits;
            covBits.resize(waveCovEnemies.size());
            for (std::size_t i = 0; i < waveCovEnemies.size(); ++i)
            {
                const std::size_t ei = waveCovEnemies[i];
                const double c = (ei < postWave.coverage.size() && postWave.coverage[ei] > 0.0) ? postWave.coverage[ei] : 0.0;
                covBits[i] = std::bit_cast<std::uint64_t>(c);
            }
            // Any Wave-nextWave capper/transporter has ownTurn >= nextWave + 1; scheduledIncomeForWave is already computed above.
            const std::int32_t minMeaningfulClaim = nextWave + 1;
            auto & activeClaims = m_fast->scratchWaveClaims;
            if (projectActiveClaims)
            {
                activeClaims.resize(m_fast->activeCapperProps.size());
                for (std::size_t i = 0; i < m_fast->activeCapperProps.size(); ++i)
                {
                    const std::size_t pi = static_cast<std::size_t>(m_fast->activeCapperProps[i]);
                    const std::int32_t rawC = pi < postWave.claims.size() ? postWave.claims[pi] : horizon;
                    activeClaims[i] = std::max(rawC, minMeaningfulClaim);
                }
            }
            else
            {
                activeClaims.resize(postWave.claims.size());
                for (std::size_t i = 0; i < postWave.claims.size(); ++i)
                    activeClaims[i] = std::max(postWave.claims[i], minMeaningfulClaim);
            }
            const std::span<const std::int32_t> claimsSpan = activeClaims;
            auto & stopBuf = m_fast->scratchStopTurns;
            stopBuf.resize(waveStopEnemies.size());
            for (std::size_t i = 0; i < waveStopEnemies.size(); ++i)
            {
                const std::size_t ei = waveStopEnemies[i];
                const double c = ei < postWave.coverage.size() ? postWave.coverage[ei] : 0.0;
                const bool hasThreat = ei < m_enemyPerTurnThreat.size() && m_enemyPerTurnThreat[ei] > 0;
                stopBuf[i] = (c > 0.0 && hasThreat && ei < postWave.threatStopTurns.size())
                    ? postWave.threatStopTurns[ei] : horizon;
            }
            const DynamicBitMask emptyCarryMask;
            const FastCache::CarryoverLpKeyView view{
                nextWave,
                static_cast<std::int32_t>(siteCount),
                allOwnSites.front(),
                effDirectCap,
                postWave.directVehicles,
                hasCombatFlag,
                postWave.screens.additionalBodies,
                postWave.screens.assignedVehicles,
                postWave.indirectCount,
                effCapperCount,
                effAntiAir,
                effNaval,
                projectActiveClaims,
                m_fast->anyCombatTransportTemplate ? postWave.combatTransportSlots : 0,
                m_fast->anyCombatTransportTemplate ? postWave.boughtCombatTransportSlots : 0,
                m_fast->anyCombatTransportTemplate ? postWave.boughtCombatTrSiteMask.view() : emptyCarryMask.view(),
                m_input.fuelEndangeredUnits.empty() ? emptyCarryMask.view() : postWave.rescuedFuelMask.view(),
                m_fast->totalWaitingLiveTransportSlots > 0 ? postWave.usedLiveCapperTrSlotMask.view() : emptyCarryMask.view(),
                covBits,
                claimsSpan,
                stopBuf};
            auto it = m_fast->carryoverLpCache.find(view);
            if (it == m_fast->carryoverLpCache.end())
            {
                FastCache::CarryoverLpKey key;
                key.nextWave = view.nextWave;
                key.siteCount = view.siteCount;
                key.firstSite = view.firstSite;
                key.directCapital = view.directCapital;
                key.directVehicles = view.directVehicles;
                key.combatCount = view.combatCount;
                key.screenBodies = view.screenBodies;
                key.screenVehicles = view.screenVehicles;
                key.indirectCount = view.indirectCount;
                key.capperCount = view.capperCount;
                key.antiAirCapital = view.antiAirCapital;
                key.naval = view.naval;
                key.projectedClaims = view.projectedClaims;
                key.combatTransportSlots = view.combatTransportSlots;
                key.boughtCombatTransportSlots = view.boughtCombatTransportSlots;
                key.boughtCombatTrSiteMask = DynamicBitMask::fromView(view.boughtCombatTrSiteMask);
                key.rescuedFuelMask = DynamicBitMask::fromView(view.rescuedFuelMask);
                key.usedLiveCapperTrSlotMask = DynamicBitMask::fromView(view.usedLiveCapperTrSlotMask);
                key.covSpan = appendToArena(m_fast->carryCovArena, view.coverageBits);
                key.claimsSpan = appendToArena(m_fast->carryClaimsArena, view.claims);
                key.stopSpan = appendToArena(m_fast->carryStopArena, view.threatStopTurns);
                it = m_fast->carryoverLpCache.emplace(std::move(key), FastCache::CarryoverLpCurve{}).first;
            }
            curvePtr = &it->second;
        }

        auto & curve = *curvePtr;
        if (profOn)
        {
            if (!curve.exhausted && nextFunds > curve.solvedUpTo)
                ++m_fast->prof.carryMiss;
            else
                ++m_fast->prof.carryHit;
        }
        if (!curve.exhausted && nextFunds > curve.solvedUpTo)
        {
            if (curve.curTmpl.size() != siteCount)
            {
                curve.curTmpl.assign(siteCount, -1);
                curve.curCost.assign(siteCount, 0);
                curve.curUtil.assign(siteCount, 0);
                curve.activeSiteCount = 0;
                curve.spent = 0;
            }
            GreedyTurnOutcome initState = postWave;
            initState.utility = 0;
            initState.remainingFunds = nextFunds;
            initState.frontBoughtCap.fill(0);
            std::vector<GreedyTurnOutcome> localPrefix;
            GreedyTurnOutcome localReplay;
            auto & prefixState = m_fast ? m_fast->scratchCarryPrefix : localPrefix;
            auto & replayBuf = m_fast ? m_fast->scratchCarryReplay : localReplay;
            prefixState.resize(siteCount + 1);
            prefixState[0] = initState;
            auto updatePrefixFrom = [&](std::size_t startIdx) {
                for (std::size_t j = startIdx; j < siteCount; ++j)
                {
                    prefixState[j + 1] = prefixState[j];
                    if (curve.curTmpl[j] >= 0)
                    {
                        const CandidateScore sc =
                            quotePurchase(allOwnSites[j], curve.curTmpl[j], nextWave, prefixState[j + 1], true);
                        advancePurchase(prefixState[j + 1], sc, allOwnSites[j]);
                    }
                }
            };
            updatePrefixFrom(0);
            int lastActiveSite = -1;
            for (int j = static_cast<int>(siteCount) - 1; j >= 0; --j)
            {
                if (curve.curTmpl[static_cast<std::size_t>(j)] >= 0)
                {
                    lastActiveSite = j;
                    break;
                }
            }
            auto replayWithout = [&](std::size_t excludedIdx) {
                replayBuf = prefixState[excludedIdx];
                for (std::size_t j = excludedIdx + 1; j < siteCount; ++j)
                {
                    if (curve.curTmpl[j] < 0)
                        continue;
                    const CandidateScore sc = quotePurchase(allOwnSites[j], curve.curTmpl[j], nextWave, replayBuf, true);
                    advancePurchase(replayBuf, sc, allOwnSites[j]);
                }
            };
            const bool useCarryInc = m_fast != nullptr;
            std::vector<std::vector<CachedTemplateScore>> siteSlots;
            std::vector<std::uint8_t> siteHasPrevBase;
            std::vector<std::uint8_t> sitePrevWasCur;
            std::vector<GreedyTurnOutcome> prevActiveBase;
            GreedyTurnOutcome prevCurState;
            bool hasPrevCurState = false;
            int lastUpgradedBk = -1;
            std::vector<MilliFunds> siteTmplUtil;
            std::vector<std::uint8_t> siteCacheValid;
            if (useCarryInc)
            {
                siteSlots.resize(siteCount);
                for (std::size_t k = 0; k < siteCount; ++k)
                {
                    const int site = allOwnSites[k];
                    siteSlots[k].resize(m_input.sites[static_cast<std::size_t>(site)].buildableTemplateIndices.size());
                }
                siteHasPrevBase.assign(siteCount, 0);
                sitePrevWasCur.assign(siteCount, 0);
                prevActiveBase.resize(siteCount);
            }
            else
            {
                siteTmplUtil.assign(siteCount * tmplCount, -1);
                siteCacheValid.assign(siteCount, 0);
            }
            while (curve.spent < nextFunds)
            {
                int bestK = -1;
                int bestTi = -1;
                MilliFunds bestDC = 0;
                MilliFunds bestDU = 0;
                MilliFunds bestNewU = 0;
                const GreedyTurnOutcome & curState = prefixState[siteCount];
                const IncrementalDirtyFlags curStateDirty = (useCarryInc && hasPrevCurState)
                    ? computeStateDiff(prevCurState, curState)
                    : IncrementalDirtyFlags{};
                for (std::size_t k = 0; k < siteCount; ++k)
                {
                    const int site = allOwnSites[k];
                    if (m_fast && static_cast<std::size_t>(site) < m_fast->siteMaxBuildableCost.size() &&
                        curve.curCost[k] >= m_fast->siteMaxBuildableCost[static_cast<std::size_t>(site)])
                    {
                        continue;
                    }
                    const auto & buildables = m_input.sites[static_cast<std::size_t>(site)].buildableTemplateIndices;
                    if (useCarryInc)
                    {
                        const GreedyTurnOutcome * baseForK = nullptr;
                        bool skipRescore = false;
                        if (curve.curTmpl[k] < 0)
                        {
                            baseForK = &curState;
                            if (siteHasPrevBase[k] != 0)
                            {
                                const IncrementalDirtyFlags & d = (sitePrevWasCur[k] != 0 && hasPrevCurState)
                                    ? curStateDirty
                                    : computeStateDiff(prevActiveBase[k], curState);
                                for (std::size_t bi = 0; bi < buildables.size(); ++bi)
                                {
                                    if (siteSlots[k][bi].validMask == 0)
                                        continue;
                                    const int ti = buildables[bi];
                                    if (ti < 0 || ti >= static_cast<int>(tmplCount) ||
                                        templateCostFor(site, ti, nextWave) <= curve.curCost[k])
                                    {
                                        continue;
                                    }
                                    siteSlots[k][bi].validMask &= ~dirtyComponentMask(
                                        site, ti, nextWave, d,
                                        makeCombatBoardMask(curState.combatTransportSlots,
                                                            curState.boughtCombatTransportSlots,
                                                            curState.boughtCombatTrSiteMask));
                                }
                            }
                            siteHasPrevBase[k] = 1;
                            sitePrevWasCur[k] = 1;
                        }
                        else if (siteHasPrevBase[k] != 0 && static_cast<int>(k) == lastUpgradedBk)
                        {
                            // Upgrading bk never changes replayWithout(bk), so bk's slots remain completely valid.
                            skipRescore = true;
                        }
                        else
                        {
                            if (curve.activeSiteCount <= 1)
                                baseForK = &initState;
                            else if (static_cast<int>(k) >= lastActiveSite)
                                baseForK = &prefixState[k];
                            else
                            {
                                replayWithout(k);
                                baseForK = &replayBuf;
                            }
                            if (siteHasPrevBase[k] != 0)
                            {
                                const GreedyTurnOutcome & oldBase =
                                    (sitePrevWasCur[k] != 0) ? prevCurState : prevActiveBase[k];
                                const IncrementalDirtyFlags d = computeStateDiff(oldBase, *baseForK);
                                for (std::size_t bi = 0; bi < buildables.size(); ++bi)
                                {
                                    if (siteSlots[k][bi].validMask == 0)
                                        continue;
                                    const int ti = buildables[bi];
                                    if (ti < 0 || ti >= static_cast<int>(tmplCount) ||
                                        templateCostFor(site, ti, nextWave) <= curve.curCost[k])
                                    {
                                        continue;
                                    }
                                    siteSlots[k][bi].validMask &= ~dirtyComponentMask(
                                        site, ti, nextWave, d,
                                        makeCombatBoardMask(baseForK->combatTransportSlots,
                                                            baseForK->boughtCombatTransportSlots,
                                                            baseForK->boughtCombatTrSiteMask));
                                }
                            }
                            prevActiveBase[k] = *baseForK;
                            siteHasPrevBase[k] = 1;
                            sitePrevWasCur[k] = 0;
                        }
                        {
                            const bool prevSkip = m_fast->skipClaimedCopy;
                            m_fast->skipClaimedCopy = true;
                            for (std::size_t bi = 0; bi < buildables.size(); ++bi)
                            {
                                const int ti = buildables[bi];
                                if (ti < 0 || ti >= static_cast<int>(tmplCount))
                                    continue;
                                const MilliFunds c = templateCostFor(site, ti, nextWave);
                                if (c <= curve.curCost[k])
                                    continue;
                                auto & slot = siteSlots[k][bi];
                                if (!skipRescore && slot.validMask != CachedTemplateScore::VALID_ALL)
                                    scoreSiteTemplateIncremental(site, ti, nextWave, *baseForK, slot);
                                const MilliFunds scUtil = slot.finalized.utility;
                                const MilliFunds dU = scUtil - curve.curUtil[k];
                                const MilliFunds dC = c - curve.curCost[k];
                                if (dU <= 0 || dC <= 0)
                                    continue;
                                if (bestK < 0 ||
                                    static_cast<__int128>(dU) * bestDC > static_cast<__int128>(bestDU) * dC ||
                                    (static_cast<__int128>(dU) * bestDC == static_cast<__int128>(bestDU) * dC && dU > bestDU))
                                {
                                    bestK = static_cast<int>(k);
                                    bestTi = ti;
                                    bestDC = dC;
                                    bestDU = dU;
                                    bestNewU = scUtil;
                                }
                            }
                            m_fast->skipClaimedCopy = prevSkip;
                        }
                        continue;
                    }
                    if (siteCacheValid[k] == 0)
                    {
                        const GreedyTurnOutcome * baseForK = nullptr;
                        if (curve.curTmpl[k] < 0)
                        {
                            baseForK = &curState;
                        }
                        else if (curve.activeSiteCount <= 1)
                        {
                            baseForK = &initState;
                        }
                        else if (static_cast<int>(k) >= lastActiveSite)
                        {
                            baseForK = &prefixState[k];
                        }
                        else
                        {
                            replayWithout(k);
                            baseForK = &replayBuf;
                        }
                        for (const int ti : buildables)
                        {
                            if (ti < 0 || ti >= static_cast<int>(tmplCount))
                                continue;
                            if (templateCostFor(site, ti, nextWave) <= curve.curCost[k])
                                continue;
                            siteTmplUtil[k * tmplCount + static_cast<std::size_t>(ti)] =
                                quotePurchaseReadOnly(site, ti, nextWave, *baseForK).utility;
                        }
                        siteCacheValid[k] = 1;
                    }
                    for (const int ti : buildables)
                    {
                        if (ti < 0 || ti >= static_cast<int>(tmplCount))
                            continue;
                        const MilliFunds c = templateCostFor(site, ti, nextWave);
                        if (c <= curve.curCost[k])
                            continue;
                        const MilliFunds scUtil = siteTmplUtil[k * tmplCount + static_cast<std::size_t>(ti)];
                        const MilliFunds dU = scUtil - curve.curUtil[k];
                        const MilliFunds dC = c - curve.curCost[k];
                        if (dU <= 0 || dC <= 0)
                            continue;
                        if (bestK < 0 ||
                            static_cast<__int128>(dU) * bestDC > static_cast<__int128>(bestDU) * dC ||
                            (static_cast<__int128>(dU) * bestDC == static_cast<__int128>(bestDU) * dC && dU > bestDU))
                        {
                            bestK = static_cast<int>(k);
                            bestTi = ti;
                            bestDC = dC;
                            bestDU = dU;
                            bestNewU = scUtil;
                        }
                    }
                }
                if (bestK < 0)
                {
                    curve.exhausted = true;
                    break;
                }
                const MilliFunds nextSpent = curve.spent + bestDC;
                curve.segments.push_back({curve.spent, nextSpent, bestDU, bestDC});
                const std::size_t bk = static_cast<std::size_t>(bestK);
                if (curve.curTmpl[bk] < 0)
                    ++curve.activeSiteCount;
                curve.curTmpl[bk] = bestTi;
                curve.curCost[bk] = templateCostFor(allOwnSites[bk], bestTi, nextWave);
                curve.curUtil[bk] = bestNewU;
                curve.spent = nextSpent;
                curve.solvedUpTo = nextSpent;
                if (nextSpent >= nextFunds)
                    break;
                if (useCarryInc)
                {
                    prevCurState = prefixState[siteCount];
                    hasPrevCurState = true;
                    if (sitePrevWasCur[bk] != 0)
                    {
                        prevActiveBase[bk] = prevCurState;
                        sitePrevWasCur[bk] = 0;
                    }
                    lastUpgradedBk = bestK;
                }
                if (bestK > lastActiveSite)
                    lastActiveSite = bestK;
                updatePrefixFrom(bk);
                if (!useCarryInc)
                {
                    // Upgrading bk never changes replayWithout(bk), so bk's cached utilities remain valid.
                    for (std::size_t k = 0; k < siteCount; ++k)
                    {
                        if (k != bk)
                            siteCacheValid[k] = 0;
                    }
                }
            }
        }
        MilliFunds tailGain = 0;
        for (const auto & seg : curve.segments)
        {
            if (seg.spentLo >= nextFunds)
                break;
            const MilliFunds lo = std::max(seg.spentLo, nextIncome);
            const MilliFunds hi = std::min(seg.spentHi, nextFunds);
            if (hi > lo)
            {
                tailGain += static_cast<MilliFunds>(
                    (static_cast<__int128>(hi - lo) * seg.dU) / seg.dC);
            }
        }
        return tailGain;
    }

    MilliFunds UnifiedProductionModel::evaluateTomorrowBest(std::span<const int> allOwnSites, MilliFunds tomorrowFunds,
                                const std::vector<double> & coverage,
                                const std::vector<std::int32_t> & claimedTurns,
                                MilliFunds friendlyDirectCapital,
                                std::int32_t friendlyDirectVehicles,
                                std::int32_t friendlyCombatCount,
                                ScreenInventory screens,
                                std::int32_t friendlyIndirectCount,
                                std::int32_t friendlyCapperCount,
                                MilliFunds friendlyAntiAirCapital,
                                std::int32_t startWave,
                                const std::vector<std::int32_t> & threatStopTurns,
                                std::optional<NavalState> navalState,
                                bool projectActiveClaims,
                                std::int32_t combatTransportSlots,
                                const DynamicBitMask & rescuedFuelMask,
                                std::int32_t boughtCombatTransportSlots,
                                const DynamicBitMask & boughtCombatTrSiteMask,
                                const DynamicBitMask & usedLiveCapperTrSlotMask) const
    {
        const bool profOn = m_fast && m_fast->prof.enabled;
        const bool outerTmrw = profOn && m_fast->prof.tmrwDepth == 0;
        if (profOn)
            ++m_fast->prof.tmrwDepth;
        struct DepthGuard
        {
            std::int32_t * d{nullptr};
            ~DepthGuard() noexcept { if (d != nullptr) --(*d); }
        } depthGuard{profOn ? &m_fast->prof.tmrwDepth : nullptr};
        FastCache::ScopedTimer tmrwTimer(outerTmrw, m_fast ? &m_fast->prof.tmrwNs : nullptr);
        if (allOwnSites.empty() || startWave <= 0 ||
            startWave > UNIFIED_PROD_FUTURE_WAVES || startWave >= m_input.horizonTurns - 1)
            return 0;
        const bool hasValidStops = threatStopTurns.size() == m_input.enemies.size();
        std::vector<std::int32_t> fallbackStops;
        if (!hasValidStops)
            fallbackStops.assign(m_input.enemies.size(), m_input.horizonTurns);
        const std::vector<std::int32_t> & initStopTurns = hasValidStops ? threatStopTurns : fallbackStops;
        const MilliFunds waveFunds = std::max<MilliFunds>(0, tomorrowFunds);
        const MilliFunds initAntiAir =
            friendlyAntiAirCapital >= 0 ? friendlyAntiAirCapital : m_input.friendlyAntiAirCapital;
        const NavalState initNaval = navalState.has_value() ? *navalState : initialNavalState();
        const std::int32_t hasCombatFlag =
            (friendlyDirectCapital > 0 || friendlyCombatCount > 0 || m_input.totalFriendlyCombatCapital > 0) ? 1 : 0;
        MilliFunds effDirectCap = friendlyDirectCapital;
        MilliFunds effAntiAir = m_input.enemyAirCapital > 0 ? initAntiAir : 0;
        NavalState effNaval = (m_fast && m_fast->hasOwnNavalSite) ? initNaval : NavalState{};
        effNaval.stealthCapital = (m_fast && m_fast->hasAnyStealthTemplate) ? initNaval.stealthCapital : 0;
        if (m_input.enemySubCapital <= 0)
            effNaval.antiSubCapital = 0;
        if (m_fast)
        {
            const auto & sc = *m_fast->sc;
            const std::int32_t horizon = m_input.horizonTurns;
            const std::int32_t baseDirectVeh = effectiveDirectVehicles();
            const MilliFunds anchor = (m_input.friendlyDirectCapital > 0 && baseDirectVeh > 0)
                ? std::max(std::max<MilliFunds>(1, m_input.friendlyDirectCapital / baseDirectVeh),
                           sc.maxOwnMinDirectVehicleCost)
                : (2 * m_fast->maxOwnBuildableCost);
            const std::int32_t kMax = 2 * static_cast<std::int32_t>(allOwnSites.size());
            const __int128 c1 = static_cast<__int128>(anchor) * static_cast<__int128>(friendlyDirectVehicles + kMax);
            const __int128 maxIndReq = std::max(m_fast->maxOwnBuildableCost, m_fast->groundSimulEnemyDirectCap);
            const __int128 c2 = maxIndReq * static_cast<__int128>(friendlyIndirectCount + kMax + 1);
            const __int128 c3 = static_cast<__int128>(m_fast->maxOwnBuildableCost) * 2;
            const __int128 sat128 = std::max<__int128>({c1, c2, c3, 1});
            const MilliFunds satDirectCap = sat128 > static_cast<__int128>(std::numeric_limits<MilliFunds>::max())
                ? std::numeric_limits<MilliFunds>::max()
                : static_cast<MilliFunds>(sat128);
            effDirectCap = std::min(friendlyDirectCapital, satDirectCap);
            effAntiAir = (m_input.enemyAirCapital > 0 && sc.maxOwnAirAaThreshold > 0)
                ? std::min(initAntiAir, sc.maxOwnAirAaThreshold) : 0;
            if (m_input.enemySubCapital <= 0 || sc.maxOwnSubAntiSubThreshold <= 0)
                effNaval.antiSubCapital = 0;
            else
                effNaval.antiSubCapital = std::min(effNaval.antiSubCapital, sc.maxOwnSubAntiSubThreshold);

            const std::size_t tmrwWaveBkt = static_cast<std::size_t>(
                std::clamp<std::int32_t>(startWave, 0, static_cast<std::int32_t>(PROD_WAVE_BUCKETS - 1)));
            const auto & waveCovEnemies = m_fast->ownCovRelevantEnemiesByWave[tmrwWaveBkt];
            const auto & waveStopEnemies = m_fast->ownStopRelevantEnemiesByWave[tmrwWaveBkt];
            auto & qCov = m_fast->scratchQuantizedCov;
            qCov.resize(waveCovEnemies.size());
            for (std::size_t i = 0; i < waveCovEnemies.size(); ++i)
            {
                const std::size_t ei = waveCovEnemies[i];
                const double c = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
                qCov[i] = static_cast<std::int32_t>(std::llround(c * UNIFIED_PROD_COVERAGE_CACHE_SCALE));
            }
            std::span<const std::int32_t> claimsSpan = claimedTurns;
            if (projectActiveClaims)
            {
                auto & activeClaims = m_fast->scratchWaveClaims;
                activeClaims.resize(m_fast->activeCapperProps.size());
                for (std::size_t i = 0; i < m_fast->activeCapperProps.size(); ++i)
                {
                    const std::size_t pi = static_cast<std::size_t>(m_fast->activeCapperProps[i]);
                    activeClaims[i] = pi < claimedTurns.size() ? claimedTurns[pi] : horizon;
                }
                claimsSpan = activeClaims;
            }
            auto & stopBuf = m_fast->scratchStopTurns;
            stopBuf.resize(waveStopEnemies.size());
            for (std::size_t i = 0; i < waveStopEnemies.size(); ++i)
            {
                const std::size_t ei = waveStopEnemies[i];
                const double c = ei < coverage.size() ? coverage[ei] : 0.0;
                const bool hasThreat = ei < m_enemyPerTurnThreat.size() && m_enemyPerTurnThreat[ei] > 0;
                stopBuf[i] = (c > 0.0 && hasThreat && ei < initStopTurns.size())
                    ? initStopTurns[ei] : horizon;
            }
            const DynamicBitMask emptyTmrwMask;
            const FastCache::TomorrowCacheKeyView view{
                startWave,
                static_cast<std::int32_t>(allOwnSites.size()),
                allOwnSites.front(),
                waveFunds,
                effDirectCap,
                friendlyDirectVehicles,
                hasCombatFlag,
                screens.additionalBodies,
                screens.assignedVehicles,
                friendlyIndirectCount,
                0,
                effAntiAir,
                effNaval,
                projectActiveClaims,
                m_fast->anyCombatTransportTemplate ? combatTransportSlots : 0,
                m_fast->anyCombatTransportTemplate ? boughtCombatTransportSlots : 0,
                m_fast->anyCombatTransportTemplate ? boughtCombatTrSiteMask.view() : emptyTmrwMask.view(),
                m_input.fuelEndangeredUnits.empty() ? emptyTmrwMask.view() : rescuedFuelMask.view(),
                m_fast->totalWaitingLiveTransportSlots > 0 ? usedLiveCapperTrSlotMask.view() : emptyTmrwMask.view(),
                qCov,
                claimsSpan,
                stopBuf};
            if (const auto it = m_fast->tomorrowCache.find(view); it != m_fast->tomorrowCache.end())
            {
                if (profOn)
                    ++m_fast->prof.tmrwHit;
                return it->second;
            }
            if (profOn)
                ++m_fast->prof.tmrwMiss;
        }

        // Roll continuation across waves startWave..UNIFIED_PROD_FUTURE_WAVES with scheduled capture income.
        const bool canAffordAny = waveFunds > 0 && (!m_fast || waveFunds >= m_fast->sc->minOwnBuildableCost);
        GreedyTurnOutcome out = canAffordAny
            ? evaluateSingleTurnGreedy(
                  allOwnSites, waveFunds, startWave, coverage, claimedTurns,
                  friendlyDirectCapital, friendlyDirectVehicles, friendlyCombatCount,
                  screens, friendlyIndirectCount, friendlyCapperCount, initAntiAir,
                  startWave == 1, initStopTurns, initNaval, projectActiveClaims, combatTransportSlots,
                  rescuedFuelMask, boughtCombatTransportSlots, boughtCombatTrSiteMask, usedLiveCapperTrSlotMask)
            : GreedyTurnOutcome{0, waveFunds, coverage, claimedTurns, friendlyDirectCapital,
                                friendlyDirectVehicles, friendlyCombatCount, screens,
                                friendlyIndirectCount, friendlyCapperCount, initAntiAir,
                                initStopTurns, initNaval, combatTransportSlots, rescuedFuelMask,
                                {}, 0, {}, 0, boughtCombatTransportSlots, boughtCombatTrSiteMask,
                                usedLiveCapperTrSlotMask};
        MilliFunds totalFuture = out.utility;
        const std::int32_t nextWave = startWave + 1;
        if (nextWave < m_input.horizonTurns - 1)
        {
            const MilliFunds maxCost = m_fast ? m_fast->maxOwnBuildableCost : 0;
            const MilliFunds waveRepair = (nextWave == 2) ? m_input.wave2RepairBill : 0;
            const MilliFunds nextIncome = std::max<MilliFunds>(0, scheduledIncomeForWave(nextWave, out.claims) - waveRepair);
            const bool horizonSaturated =
                out.utility == 0 && ((maxCost > 0 && waveFunds >= maxCost) || nextIncome <= 0);
            if (!horizonSaturated)
            {
                const MilliFunds nextFunds = std::max<MilliFunds>(0, out.remainingFunds + nextIncome);
                if (nextWave <= UNIFIED_PROD_FUTURE_WAVES)
                {
                    totalFuture += evaluateTomorrowBest(
                        allOwnSites, nextFunds, out.coverage, out.claims,
                        out.directCapital, out.directVehicles, out.combatCount,
                        out.screens, out.indirectCount, out.capperCount, out.antiAirCapital,
                        nextWave, out.threatStopTurns, out.naval, projectActiveClaims,
                        out.combatTransportSlots, out.rescuedFuelMask,
                        out.boughtCombatTransportSlots, out.boughtCombatTrSiteMask,
                        out.usedLiveCapperTrSlotMask);
                }
                else if (out.remainingFunds > 0 && nextFunds > 0)
                {
                    totalFuture += evaluateWaveCarryoverLp(allOwnSites, out, nextWave, projectActiveClaims);
                }
            }
        }
        if (m_fast)
        {
            const auto & sc = *m_fast->sc;
            const std::int32_t horizon = m_input.horizonTurns;
            FastCache::TomorrowArenaKey cacheKey;
            cacheKey.startWave = startWave;
            cacheKey.siteCount = static_cast<std::int32_t>(allOwnSites.size());
            cacheKey.firstSite = allOwnSites.front();
            cacheKey.tomorrowFunds = waveFunds;
            cacheKey.directCapital = effDirectCap;
            cacheKey.directVehicles = friendlyDirectVehicles;
            cacheKey.combatCount = hasCombatFlag;
            cacheKey.screenBodies = screens.additionalBodies;
            cacheKey.screenVehicles = screens.assignedVehicles;
            cacheKey.indirectCount = friendlyIndirectCount;
            cacheKey.capperCount = 0;
            cacheKey.antiAirCapital = effAntiAir;
            cacheKey.naval = effNaval;
            cacheKey.projectedClaims = projectActiveClaims;
            cacheKey.combatTransportSlots = m_fast->anyCombatTransportTemplate ? combatTransportSlots : 0;
            cacheKey.boughtCombatTransportSlots = m_fast->anyCombatTransportTemplate ? boughtCombatTransportSlots : 0;
            cacheKey.boughtCombatTrSiteMask = m_fast->anyCombatTransportTemplate ? boughtCombatTrSiteMask : DynamicBitMask{};
            cacheKey.rescuedFuelMask = m_input.fuelEndangeredUnits.empty() ? DynamicBitMask{} : rescuedFuelMask;
            cacheKey.usedLiveCapperTrSlotMask =
                m_fast->totalWaitingLiveTransportSlots > 0 ? usedLiveCapperTrSlotMask : DynamicBitMask{};
            const std::size_t tmrwWaveBkt = static_cast<std::size_t>(
                std::clamp<std::int32_t>(startWave, 0, static_cast<std::int32_t>(PROD_WAVE_BUCKETS - 1)));
            const auto & waveCovEnemies = m_fast->ownCovRelevantEnemiesByWave[tmrwWaveBkt];
            const auto & waveStopEnemies = m_fast->ownStopRelevantEnemiesByWave[tmrwWaveBkt];
            auto & qCov = m_fast->scratchQuantizedCov;
            qCov.resize(waveCovEnemies.size());
            for (std::size_t i = 0; i < waveCovEnemies.size(); ++i)
            {
                const std::size_t ei = waveCovEnemies[i];
                const double c = (ei < coverage.size() && coverage[ei] > 0.0) ? coverage[ei] : 0.0;
                qCov[i] = static_cast<std::int32_t>(std::llround(c * UNIFIED_PROD_COVERAGE_CACHE_SCALE));
            }
            cacheKey.qcovSpan = appendToArena(m_fast->tomorrowQcovArena, std::span<const std::int32_t>(qCov));
            if (projectActiveClaims)
            {
                auto & activeClaims = m_fast->scratchWaveClaims;
                activeClaims.resize(m_fast->activeCapperProps.size());
                for (std::size_t i = 0; i < m_fast->activeCapperProps.size(); ++i)
                {
                    const std::size_t pi = static_cast<std::size_t>(m_fast->activeCapperProps[i]);
                    activeClaims[i] = pi < claimedTurns.size() ? claimedTurns[pi] : horizon;
                }
                cacheKey.claimsSpan = appendToArena(m_fast->tomorrowClaimsArena, std::span<const std::int32_t>(activeClaims));
            }
            else
            {
                cacheKey.claimsSpan = appendToArena(m_fast->tomorrowClaimsArena, std::span<const std::int32_t>(claimedTurns));
            }
            auto & stopBuf = m_fast->scratchStopTurns;
            stopBuf.resize(waveStopEnemies.size());
            for (std::size_t i = 0; i < waveStopEnemies.size(); ++i)
            {
                const std::size_t ei = waveStopEnemies[i];
                const double c = ei < coverage.size() ? coverage[ei] : 0.0;
                const bool hasThreat = ei < m_enemyPerTurnThreat.size() && m_enemyPerTurnThreat[ei] > 0;
                stopBuf[i] = (c > 0.0 && hasThreat && ei < initStopTurns.size())
                    ? initStopTurns[ei] : horizon;
            }
            cacheKey.stopSpan = appendToArena(m_fast->tomorrowStopArena, std::span<const std::int32_t>(stopBuf));
            m_fast->tomorrowCache.emplace(std::move(cacheKey), totalFuture);
        }
        return totalFuture;
    }

    UnifiedProductionModel::GreedyTurnOutcome UnifiedProductionModel::initialProductionState(MilliFunds funds, const std::vector<double> & coverage,
                                        const std::vector<std::int32_t> & claims) const
    {
        return {0, funds, coverage, claims, m_input.friendlyDirectCapital, effectiveDirectVehicles(),
                m_input.friendlyCombatUnitCount, initialScreens(), m_input.friendlyIndirectCount,
                m_input.friendlyCapperCount, m_input.friendlyAntiAirCapital,
                std::vector<std::int32_t>(m_input.enemies.size(), m_input.horizonTurns),
                initialNavalState(),
                m_fast ? m_fast->totalWaitingLiveCombatTransportSlots : 0,
                {}, {}, 0, {}, 0, 0, {}, {}};
    }

    MilliFunds UnifiedProductionModel::tomorrowAfter(std::span<const int> sites, const GreedyTurnOutcome & state,
                                                     bool projectActiveClaims) const
    {
        return evaluateTomorrowBest(sites,
            std::max<MilliFunds>(0, state.remainingFunds + scheduledIncomeForWave(1, state.claims) - m_input.nextTurnRepairBill),
            state.coverage, state.claims, state.directCapital, state.directVehicles, state.combatCount,
            state.screens, state.indirectCount, state.capperCount, state.antiAirCapital,
            1, state.threatStopTurns, state.naval, projectActiveClaims, state.combatTransportSlots,
            state.rescuedFuelMask, state.boughtCombatTransportSlots, state.boughtCombatTrSiteMask,
            state.usedLiveCapperTrSlotMask);
    }

    ProductionBuildOrder UnifiedProductionModel::purchaseOrder(int site, const CandidateScore & sc) const
    {
        return {.tile = m_input.sites[site].tile, .unitId = m_input.templates[sc.templateIndex].unitId,
                .templateIndex = sc.templateIndex, .cost = sc.cost, .survivingCapital = sc.survivingCapital, .utility = sc.utility,
                .capperGain = sc.capperGain, .combatGain = sc.combatGain, .transportGain = sc.transportGain,
                .resupplyGain = sc.resupplyGain, .rescuedFuelMask = sc.rescuedFuelMask.lo, .arrivalTurns = sc.arrivalTurns};
    }

    bool UnifiedProductionModel::affordableSearchFits(std::span<const int> sites, MilliFunds funds) const
    {
        std::map<MilliFunds, std::size_t> counts{{0, 1}};
        std::size_t total = 1;
        for (const int site : sites)
        {
            auto next = counts;
            for (const int ti : m_input.sites[site].buildableTemplateIndices)
            {
                if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                    continue;
                const MilliFunds cost = templateCostFor(site, ti, 0);
                if (cost <= 0 || cost > funds)
                    continue;
                for (const auto & [spent, ways] : counts)
                {
                    if (spent > funds - cost)
                        break;
                    total += ways;
                    if (total > UNIFIED_PROD_EXHAUSTIVE_PLAN_LIMIT)
                        return false;
                    next[spent + cost] += ways;
                }
            }
            counts = std::move(next);
        }
        return true;
    }

    void UnifiedProductionModel::searchExactToday(std::span<const int> sites, std::span<const int> futureSites,
                      MilliFunds funds, const std::vector<double> & coverage,
                      const std::vector<std::int32_t> & claims, ProductionPlan & best, bool exhaustive,
                      bool cacheSubsets) const
    {
        const bool profOn = m_fast && m_fast->prof.enabled;
        if (profOn)
        {
            ++m_fast->prof.exactCalls;
            if (exhaustive)
                ++m_fast->prof.exactExhCalls;
        }
        FastCache::ScopedTimer exactTimer(profOn, m_fast ? &m_fast->prof.exactNs : nullptr);
        const GreedyTurnOutcome rootState = initialProductionState(funds, coverage, claims);
        const std::size_t nSites = sites.size();
        const bool trackSubmasks = cacheSubsets && m_fast && nSites > 0 && nSites <= UNIFIED_PROD_EXACT_SITE_LIMIT;
        const std::size_t maskCount = trackSubmasks ? (std::size_t{1} << nSites) : 0;
        std::array<ProductionPlan, PROD_MAX_EXACT_SUBMASKS> bestSubmask;
        if (trackSubmasks)
        {
            for (std::size_t m = 0; m < maskCount; ++m)
                bestSubmask[m] = best;
        }

        const bool useExactIncremental =
            !exhaustive && m_fast && nSites <= UNIFIED_PROD_EXACT_SITE_LIMIT;
        struct ExactScoreFrame
        {
            std::array<std::vector<CachedTemplateScore>, UNIFIED_PROD_EXACT_SITE_LIMIT> siteScores;
        };
        std::array<ExactScoreFrame, UNIFIED_PROD_EXACT_SITE_LIMIT + 1> scoreStack;
        if (useExactIncremental)
        {
            for (std::size_t d = 0; d <= nSites; ++d)
            {
                for (std::size_t p = 0; p < nSites; ++p)
                {
                    const std::size_t bSz =
                        m_input.sites[static_cast<std::size_t>(sites[p])].buildableTemplateIndices.size();
                    scoreStack[d].siteScores[p].resize(bSz);
                }
            }
        }

        const auto makeSubmaskKey = [&](std::size_t m) -> ExactSubsetPlanKey {
            ExactSubsetPlanKey key;
            key.funds = funds;
            std::uint8_t cnt = 0;
            for (std::size_t p = 0; p < nSites; ++p)
            {
                if ((m & (std::size_t{1} << p)) != 0)
                    key.sites[cnt++] = sites[p];
            }
            key.count = cnt;
            return key;
        };
        const auto mergePlanInto = [](ProductionPlan & dst, const ProductionPlan & cand) {
            if (std::tie(cand.totalValue, cand.todayUtility) > std::tie(dst.totalValue, dst.todayUtility))
                dst = cand;
        };

        const auto canStageCombatFerry = [&](int siteIdx, int tmplIdx, const GreedyTurnOutcome & st,
                                             const CandidateScore & sc) -> bool {
            if (!m_fast || !m_fast->transportTablesReady || !m_fast->anyCombatTransportTemplate ||
                m_fast->totalLiveIdleCombatTransportCount > 0 || st.combatTransportSlots > 0 ||
                sc.survivingCapital <= 0)
            {
                return false;
            }
            const std::size_t stKey =
                static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
            if (stKey >= m_fast->transportBySiteTmpl.size())
                return false;
            const auto & tsd = m_fast->transportBySiteTmpl[stKey];
            return !tsd.factoryCombatLegs.empty() &&
                tsd.maxInterceptLoss < templateCostFor(siteIdx, tmplIdx, 0);
        };
        std::vector<std::uint8_t> laterSiteHasCapperTransport(nSites + 1, 0);
        if (m_fast && m_fast->transportTablesReady && m_fast->anyTransportTemplate)
        {
            for (int p = static_cast<int>(nSites) - 1; p >= 0; --p)
            {
                bool hasTr = laterSiteHasCapperTransport[static_cast<std::size_t>(p + 1)] != 0;
                const int sIdx = sites[static_cast<std::size_t>(p)];
                for (const int ti : m_input.sites[static_cast<std::size_t>(sIdx)].buildableTemplateIndices)
                {
                    if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                        continue;
                    const auto & t = m_input.templates[static_cast<std::size_t>(ti)];
                    if (!t.isTransporter || t.loadingPlace <= 0)
                        continue;
                    const std::size_t trKey =
                        static_cast<std::size_t>(sIdx) * m_input.templates.size() + static_cast<std::size_t>(ti);
                    if (trKey < m_fast->transportBySiteTmpl.size() &&
                        !m_fast->transportBySiteTmpl[trKey].capperLegs.empty())
                    {
                        hasTr = true;
                        break;
                    }
                }
                laterSiteHasCapperTransport[static_cast<std::size_t>(p)] = hasTr ? 1 : 0;
            }
        }
        const auto canStageWave0Capper = [&](std::size_t pos, int siteIdx, int tmplIdx,
                                             const GreedyTurnOutcome & st, const CandidateScore & sc) -> bool {
            if (!m_fast || !m_fast->transportTablesReady || !m_fast->anyTransportTemplate ||
                pos + 1 >= laterSiteHasCapperTransport.size() || laterSiteHasCapperTransport[pos + 1] == 0 ||
                sc.survivingCapital <= 0 || st.boughtCapperTransportSlots > 0 ||
                !m_input.templates[static_cast<std::size_t>(tmplIdx)].canCapture)
            {
                return false;
            }
            const std::size_t stKey =
                static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
            return stKey < m_fast->boughtTransportBySiteCapTmpl.size() &&
                !m_fast->boughtTransportBySiteCapTmpl[stKey].empty();
        };
        const auto runExactSubtree = [&](const UnifiedProductionModel & mdl,
                                         std::size_t startPos,
                                         const GreedyTurnOutcome & startState,
                                         std::vector<ProductionBuildOrder> initOrders,
                                         std::vector<std::pair<int, int>> initOrderSiteTmpl,
                                         std::size_t initUsedMask,
                                         bool initStagedCapper,
                                         bool allowSuffixCacheLookup,
                                         ProductionPlan & localBest,
                                         std::array<ProductionPlan, PROD_MAX_EXACT_SUBMASKS> & localSubmask) {
            const bool localProfOn = mdl.m_fast && mdl.m_fast->prof.enabled;
            const bool localUseExactInc =
                !exhaustive && mdl.m_fast && nSites <= UNIFIED_PROD_EXACT_SITE_LIMIT;
            std::array<ExactScoreFrame, UNIFIED_PROD_EXACT_SITE_LIMIT + 1> localScoreStack;
            if (localUseExactInc)
            {
                for (std::size_t d = 0; d <= nSites; ++d)
                {
                    for (std::size_t p = 0; p < nSites; ++p)
                    {
                        const std::size_t bSz =
                            m_input.sites[static_cast<std::size_t>(sites[p])].buildableTemplateIndices.size();
                        localScoreStack[d].siteScores[p].resize(bSz);
                    }
                }
            }
            std::vector<ProductionBuildOrder> localOrders = std::move(initOrders);
            std::vector<std::pair<int, int>> localOrderSiteTmpl = std::move(initOrderSiteTmpl);
            const auto localConsiderLeaf = [&](const GreedyTurnOutcome & leafState,
                                               const std::vector<ProductionBuildOrder> & leafOrders,
                                               std::size_t usedMask) {
                if (localProfOn)
                    ++mdl.m_fast->prof.exactLeaves;
                const MilliFunds tomorrow = mdl.tomorrowAfter(futureSites, leafState, cacheSubsets);
                const MilliFunds total = leafState.utility + tomorrow;
                if (std::tie(total, leafState.utility) > std::tie(localBest.totalValue, localBest.todayUtility))
                {
                    localBest.orders = leafOrders;
                    localBest.totalValue = total;
                    localBest.todayUtility = leafState.utility;
                    localBest.tomorrowUtility = tomorrow;
                    localBest.remainingFunds = leafState.remainingFunds;
                    localBest.spentFunds = funds - leafState.remainingFunds;
                }
                if (trackSubmasks)
                {
                    for (std::size_t m = 1; m < maskCount; ++m)
                    {
                        if ((m & usedMask) != usedMask)
                            continue;
                        auto & b = localSubmask[m];
                        if (total > b.totalValue || (total == b.totalValue && leafState.utility > b.todayUtility))
                        {
                            b.orders = leafOrders;
                            b.totalValue = total;
                            b.todayUtility = leafState.utility;
                            b.tomorrowUtility = tomorrow;
                            b.remainingFunds = leafState.remainingFunds;
                            b.spentFunds = funds - leafState.remainingFunds;
                        }
                    }
                }
            };
            const auto visit = [&](auto & self, std::size_t pos, const GreedyTurnOutcome & state,
                                   std::size_t usedMask, std::size_t frameDepth, bool hasStagedCapper) -> void {
                if (!detail::threadLocalInUnifiedPool())
                    pumpUiEventsIfDue();
                if (pos == nSites)
                {
                    if (localOrders.empty()) return; // The common SAVE baseline already priced this leaf.
                    if (!hasStagedCapper)
                        localConsiderLeaf(state, localOrders, usedMask);
                    // Simultaneous-spawn canonicalization: price transports before cappers and closer cappers before farther ones.
                    int capperOrders = 0;
                    bool seenCap = false;
                    bool capBeforeTr = false;
                    for (const auto & [sIdx, tIdx] : localOrderSiteTmpl)
                    {
                        const auto & t = m_input.templates[static_cast<std::size_t>(tIdx)];
                        if (t.canCapture)
                        {
                            ++capperOrders;
                            seenCap = true;
                        }
                        else if (seenCap && t.isTransporter)
                        {
                            capBeforeTr = true;
                        }
                    }
                    if (capperOrders >= 2 || capBeforeTr)
                    {
                        std::vector<std::size_t> perm(localOrderSiteTmpl.size());
                        for (std::size_t i = 0; i < perm.size(); ++i)
                            perm[i] = i;
                        std::ranges::sort(perm, [&](std::size_t a, std::size_t b) {
                            const bool capA = m_input.templates[static_cast<std::size_t>(localOrderSiteTmpl[a].second)].canCapture;
                            const bool capB = m_input.templates[static_cast<std::size_t>(localOrderSiteTmpl[b].second)].canCapture;
                            const std::int32_t arrA = capA ? mdl.siteMinCaptureArrival(localOrderSiteTmpl[a].first) : 0;
                            const std::int32_t arrB = capB ? mdl.siteMinCaptureArrival(localOrderSiteTmpl[b].first) : 0;
                            return std::tuple{capA ? 1 : 0, arrA, a} < std::tuple{capB ? 1 : 0, arrB, b};
                        });
                        bool differs = false;
                        for (std::size_t i = 0; i < perm.size(); ++i)
                            if (perm[i] != i) { differs = true; break; }
                        if (differs)
                        {
                            GreedyTurnOutcome canonState = rootState;
                            std::vector<ProductionBuildOrder> canonOrders;
                            canonOrders.reserve(perm.size());
                            bool allValid = true;
                            for (const std::size_t idx : perm)
                            {
                                const auto [sIdx, tIdx] = localOrderSiteTmpl[idx];
                                const auto sc = mdl.quotePurchase(sIdx, tIdx, 0, canonState, true);
                                if (sc.utility <= 0 && !canStageCombatFerry(sIdx, tIdx, canonState, sc)) { allValid = false; break; }
                                mdl.advancePurchase(canonState, sc, sIdx);
                                canonOrders.push_back(mdl.purchaseOrder(sIdx, sc));
                            }
                            if (allValid)
                                localConsiderLeaf(canonState, canonOrders, usedMask);
                        }
                    }
                    return;
                }
                bool skippedViaSuffixCache = false;
                if (allowSuffixCacheLookup && localOrders.empty() && trackSubmasks && pos + 1 < nSites)
                {
                    const std::size_t suffixBits =
                        ((std::size_t{1} << nSites) - 1) & ~((std::size_t{1} << (pos + 1)) - 1);
                    const auto fullIt = m_fast->exactSubsetPlanCache.find(makeSubmaskKey(suffixBits));
                    if (fullIt != m_fast->exactSubsetPlanCache.end() &&
                        (exhaustive ? fullIt->second.hasExh : fullIt->second.hasPareto))
                    {
                        std::array<const ProductionPlan *, PROD_MAX_EXACT_SUBMASKS> cachedSub{};
                        bool allFound = true;
                        for (std::size_t sub = suffixBits; sub != 0; sub = (sub - 1) & suffixBits)
                        {
                            const auto sIt = m_fast->exactSubsetPlanCache.find(makeSubmaskKey(sub));
                            if (sIt == m_fast->exactSubsetPlanCache.end() ||
                                !(exhaustive ? sIt->second.hasExh : sIt->second.hasPareto))
                            {
                                allFound = false;
                                break;
                            }
                            cachedSub[sub] = exhaustive ? &sIt->second.exhPlan : &sIt->second.paretoPlan;
                        }
                        if (allFound)
                        {
                            mergePlanInto(localBest, *cachedSub[suffixBits]);
                            for (std::size_t m = 1; m < maskCount; ++m)
                            {
                                const std::size_t sub = m & suffixBits;
                                if (sub != 0)
                                    mergePlanInto(localSubmask[m], *cachedSub[sub]);
                            }
                            if (localProfOn)
                                ++mdl.m_fast->prof.submaskHits;
                            skippedViaSuffixCache = true;
                        }
                    }
                }
                if (!skippedViaSuffixCache)
                    self(self, pos + 1, state, usedMask, frameDepth, hasStagedCapper);
                const int site = sites[pos];
                if (mdl.m_fast && static_cast<std::size_t>(site) < mdl.m_fast->siteMinBuildableCost.size() &&
                    state.remainingFunds < mdl.m_fast->siteMinBuildableCost[static_cast<std::size_t>(site)])
                {
                    return;
                }
                const std::size_t nextUsedMask = usedMask | (std::size_t{1} << pos);
                if (exhaustive)
                {
                    for (const int ti : m_input.sites[site].buildableTemplateIndices)
                    {
                        if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                            continue;
                        const MilliFunds tCost = mdl.templateCostFor(site, ti, 0);
                        if (tCost <= 0 || tCost > state.remainingFunds)
                            continue;
                        auto next = state;
                        const auto sc = mdl.quotePurchase(site, ti, 0, next, true);
                        const bool stagedCap = sc.utility <= 0 && canStageWave0Capper(pos, site, ti, state, sc);
                        if (sc.utility <= 0 && !canStageCombatFerry(site, ti, state, sc) && !stagedCap)
                            continue;
                        mdl.advancePurchase(next, sc, site);
                        localOrders.push_back(mdl.purchaseOrder(site, sc));
                        localOrderSiteTmpl.emplace_back(site, ti);
                        self(self, pos + 1, next, nextUsedMask, frameDepth, hasStagedCapper || stagedCap);
                        localOrderSiteTmpl.pop_back();
                        localOrders.pop_back();
                    }
                }
                else
                {
                    // Score once per site/template and reuse non-capper CandidateScore instead of re-scoring on commit.
                    const auto & siteInfo = m_input.sites[static_cast<std::size_t>(site)];
                    std::vector<CandidateScore> scored;
                    scored.reserve(siteInfo.buildableTemplateIndices.size());
                    std::vector<CandidateScore> stagedTransports;
                    std::optional<CandidateScore> cheapestStagedCapper;
                    const MilliFunds exactFbCap = (mdl.m_fast && site >= 0 && static_cast<std::size_t>(site) < mdl.m_fast->siteFrontComp.size())
                        ? state.frontBoughtCap[static_cast<std::size_t>(mdl.m_fast->siteFrontComp[static_cast<std::size_t>(site)])] : 0;
                    for (std::size_t bi = 0; bi < siteInfo.buildableTemplateIndices.size(); ++bi)
                    {
                        const int ti = siteInfo.buildableTemplateIndices[bi];
                        if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                            continue;
                        if (mdl.templateCostFor(site, ti, 0) > state.remainingFunds)
                            continue;
                        const CandidateScore sc = localUseExactInc
                            ? mdl.scoreSiteTemplateIncremental(site, ti, 0, state, localScoreStack[frameDepth].siteScores[pos][bi])
                            : mdl.scoreSiteTemplate(
                                  site, ti, 0, state.coverage, state.claims, state.directCapital,
                                  state.directVehicles, state.combatCount, state.screens,
                                  state.indirectCount, state.capperCount, nullptr, state.antiAirCapital,
                                  state.threatStopTurns, &state.naval, state.combatTransportSlots, state.rescuedFuelMask, exactFbCap,
                                  state.boughtCapperTransportSlots, state.absorbedE0StrikerMask,
                                  state.boughtTotalCapperTransportSlots,
                                  state.boughtCombatTransportSlots, state.boughtCombatTrSiteMask,
                                  state.usedLiveCapperTrSlotMask);
                        if (sc.utility > 0)
                            scored.push_back(sc);
                        else if (canStageCombatFerry(site, ti, state, sc))
                            stagedTransports.push_back(sc);
                        else if (canStageWave0Capper(pos, site, ti, state, sc) &&
                                 (!cheapestStagedCapper.has_value() || sc.cost < cheapestStagedCapper->cost))
                        {
                            cheapestStagedCapper = sc;
                        }
                    }
                    auto combined = FastCache::selectParetoFrontier(scored, m_input.templates);
                    if (!stagedTransports.empty())
                    {
                        std::ranges::sort(stagedTransports, [&](const CandidateScore & a, const CandidateScore & b) {
                            const std::int32_t capA = m_input.templates[static_cast<std::size_t>(a.templateIndex)].loadingPlace;
                            const std::int32_t capB = m_input.templates[static_cast<std::size_t>(b.templateIndex)].loadingPlace;
                            return std::tuple{a.cost, -capA, a.templateIndex} < std::tuple{b.cost, -capB, b.templateIndex};
                        });
                        std::int32_t bestCap = 0;
                        for (const auto & stSc : stagedTransports)
                        {
                            const std::int32_t cap = m_input.templates[static_cast<std::size_t>(stSc.templateIndex)].loadingPlace;
                            if (cap > bestCap)
                            {
                                bestCap = cap;
                                combined.push_back(stSc);
                            }
                        }
                    }
                    if (cheapestStagedCapper.has_value())
                        combined.push_back(*cheapestStagedCapper);
                    for (const auto & preSc : combined)
                    {
                        const int ti = preSc.templateIndex;
                        if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                            continue;
                        const MilliFunds tCost = mdl.templateCostFor(site, ti, 0);
                        if (tCost <= 0 || tCost > state.remainingFunds)
                            continue;
                        auto next = state;
                        CandidateScore committedSc = preSc;
                        bool stagedCap = false;
                        if (m_input.templates[static_cast<std::size_t>(ti)].canCapture ||
                            m_input.templates[static_cast<std::size_t>(ti)].isTransporter ||
                            preSc.usedCombatTransport ||
                            (preSc.role == ProductionRole::Combat && mdl.m_fast && !mdl.m_fast->guardedFerryEnemyList.empty()))
                        {
                            committedSc = mdl.quotePurchase(site, ti, 0, next, true);
                            stagedCap = committedSc.utility <= 0 && canStageWave0Capper(pos, site, ti, state, committedSc);
                            if (committedSc.utility <= 0 && !canStageCombatFerry(site, ti, state, committedSc) && !stagedCap)
                                continue;
                        }
                        mdl.advancePurchase(next, committedSc, site);
                        localOrders.push_back(mdl.purchaseOrder(site, committedSc));
                        localOrderSiteTmpl.emplace_back(site, ti);
                        std::size_t childDepth = frameDepth;
                        if (localUseExactInc && pos + 1 < nSites)
                        {
                            childDepth = frameDepth + 1;
                            const IncrementalDirtyFlags dirty = mdl.computeDirtyFlags(state, next, committedSc);
                            for (std::size_t p = pos + 1; p < nSites; ++p)
                            {
                                const int fSite = sites[p];
                                const auto & fBuild = m_input.sites[static_cast<std::size_t>(fSite)].buildableTemplateIndices;
                                localScoreStack[childDepth].siteScores[p] = localScoreStack[frameDepth].siteScores[p];
                                for (std::size_t bi = 0; bi < fBuild.size(); ++bi)
                                {
                                    if (localScoreStack[childDepth].siteScores[p][bi].validMask == 0)
                                        continue;
                                    const int fTi = fBuild[bi];
                                    if (fTi >= 0 && fTi < static_cast<int>(m_input.templates.size()))
                                    {
                                        localScoreStack[childDepth].siteScores[p][bi].validMask &=
                                            ~mdl.dirtyComponentMask(
                                                fSite, fTi, 0, dirty,
                                                makeCombatBoardMask(next.combatTransportSlots,
                                                                    next.boughtCombatTransportSlots,
                                                                    next.boughtCombatTrSiteMask));
                                    }
                                }
                            }
                        }
                        self(self, pos + 1, next, nextUsedMask, childDepth, hasStagedCapper || stagedCap);
                        localOrderSiteTmpl.pop_back();
                        localOrders.pop_back();
                    }
                }
            };
            visit(visit, startPos, startState, initUsedMask, 0, initStagedCapper);
        };

        const int exactThreads = resolvedUnifiedThreadCount();
        bool ranParallel = false;
        if (m_fast && nSites >= PROD_PARALLEL_EXACT_MIN_SITES &&
            exactThreads > 1 && !detail::threadLocalInUnifiedPool())
        {
            struct ExactRootBranch
            {
                GreedyTurnOutcome state;
                std::vector<ProductionBuildOrder> orders;
                std::vector<std::pair<int, int>> orderSiteTmpl;
                std::size_t usedMask{0};
                bool stagedCapper{false};
            };
            bool rootSkippedViaSuffix = false;
            if (trackSubmasks && nSites > 1)
            {
                const std::size_t suffixBits = ((std::size_t{1} << nSites) - 1) & ~std::size_t{1};
                const auto fullIt = m_fast->exactSubsetPlanCache.find(makeSubmaskKey(suffixBits));
                if (fullIt != m_fast->exactSubsetPlanCache.end() &&
                    (exhaustive ? fullIt->second.hasExh : fullIt->second.hasPareto))
                {
                    std::array<const ProductionPlan *, PROD_MAX_EXACT_SUBMASKS> cachedSub{};
                    bool allFound = true;
                    for (std::size_t sub = suffixBits; sub != 0; sub = (sub - 1) & suffixBits)
                    {
                        const auto sIt = m_fast->exactSubsetPlanCache.find(makeSubmaskKey(sub));
                        if (sIt == m_fast->exactSubsetPlanCache.end() ||
                            !(exhaustive ? sIt->second.hasExh : sIt->second.hasPareto))
                        {
                            allFound = false;
                            break;
                        }
                        cachedSub[sub] = exhaustive ? &sIt->second.exhPlan : &sIt->second.paretoPlan;
                    }
                    if (allFound)
                    {
                        mergePlanInto(best, *cachedSub[suffixBits]);
                        for (std::size_t m = 1; m < maskCount; ++m)
                        {
                            const std::size_t sub = m & suffixBits;
                            if (sub != 0)
                                mergePlanInto(bestSubmask[m], *cachedSub[sub]);
                        }
                        if (profOn)
                            ++m_fast->prof.submaskHits;
                        rootSkippedViaSuffix = true;
                    }
                }
            }
            std::vector<ExactRootBranch> rootBranches;
            if (!rootSkippedViaSuffix)
            {
                ExactRootBranch skipBr;
                skipBr.state = rootState;
                rootBranches.push_back(std::move(skipBr));
            }
            const int site0 = sites[0];
            if (static_cast<std::size_t>(site0) >= m_fast->siteMinBuildableCost.size() ||
                rootState.remainingFunds >= m_fast->siteMinBuildableCost[static_cast<std::size_t>(site0)])
            {
                if (exhaustive)
                {
                    for (const int ti : m_input.sites[site0].buildableTemplateIndices)
                    {
                        if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                            continue;
                        const MilliFunds tCost = templateCostFor(site0, ti, 0);
                        if (tCost <= 0 || tCost > rootState.remainingFunds)
                            continue;
                        auto next = rootState;
                        const auto sc = quotePurchase(site0, ti, 0, next, true);
                        const bool stagedCap = sc.utility <= 0 && canStageWave0Capper(0, site0, ti, rootState, sc);
                        if (sc.utility <= 0 && !canStageCombatFerry(site0, ti, rootState, sc) && !stagedCap)
                            continue;
                        advancePurchase(next, sc, site0);
                        ExactRootBranch br;
                        br.state = std::move(next);
                        br.orders.push_back(purchaseOrder(site0, sc));
                        br.orderSiteTmpl.emplace_back(site0, ti);
                        br.usedMask = std::size_t{1};
                        br.stagedCapper = stagedCap;
                        rootBranches.push_back(std::move(br));
                    }
                }
                else
                {
                    const auto & siteInfo = m_input.sites[static_cast<std::size_t>(site0)];
                    std::vector<CandidateScore> scored;
                    scored.reserve(siteInfo.buildableTemplateIndices.size());
                    std::vector<CandidateScore> stagedTransports;
                    std::optional<CandidateScore> cheapestStagedCapper;
                    const MilliFunds exactFbCap = (site0 >= 0 && static_cast<std::size_t>(site0) < m_fast->siteFrontComp.size())
                        ? rootState.frontBoughtCap[static_cast<std::size_t>(m_fast->siteFrontComp[static_cast<std::size_t>(site0)])] : 0;
                    for (std::size_t bi = 0; bi < siteInfo.buildableTemplateIndices.size(); ++bi)
                    {
                        const int ti = siteInfo.buildableTemplateIndices[bi];
                        if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                            continue;
                        if (templateCostFor(site0, ti, 0) > rootState.remainingFunds)
                            continue;
                        const CandidateScore sc = useExactIncremental
                            ? scoreSiteTemplateIncremental(site0, ti, 0, rootState, scoreStack[0].siteScores[0][bi])
                            : scoreSiteTemplate(
                                  site0, ti, 0, rootState.coverage, rootState.claims, rootState.directCapital,
                                  rootState.directVehicles, rootState.combatCount, rootState.screens,
                                  rootState.indirectCount, rootState.capperCount, nullptr, rootState.antiAirCapital,
                                  rootState.threatStopTurns, &rootState.naval, rootState.combatTransportSlots,
                                  rootState.rescuedFuelMask, exactFbCap, rootState.boughtCapperTransportSlots,
                                  rootState.absorbedE0StrikerMask, rootState.boughtTotalCapperTransportSlots,
                                  rootState.boughtCombatTransportSlots, rootState.boughtCombatTrSiteMask,
                                  rootState.usedLiveCapperTrSlotMask);
                        if (sc.utility > 0)
                            scored.push_back(sc);
                        else if (canStageCombatFerry(site0, ti, rootState, sc))
                            stagedTransports.push_back(sc);
                        else if (canStageWave0Capper(0, site0, ti, rootState, sc) &&
                                 (!cheapestStagedCapper.has_value() || sc.cost < cheapestStagedCapper->cost))
                        {
                            cheapestStagedCapper = sc;
                        }
                    }
                    auto combined = FastCache::selectParetoFrontier(scored, m_input.templates);
                    if (!stagedTransports.empty())
                    {
                        std::ranges::sort(stagedTransports, [&](const CandidateScore & a, const CandidateScore & b) {
                            const std::int32_t capA = m_input.templates[static_cast<std::size_t>(a.templateIndex)].loadingPlace;
                            const std::int32_t capB = m_input.templates[static_cast<std::size_t>(b.templateIndex)].loadingPlace;
                            return std::tuple{a.cost, -capA, a.templateIndex} < std::tuple{b.cost, -capB, b.templateIndex};
                        });
                        std::int32_t bestCap = 0;
                        for (const auto & stSc : stagedTransports)
                        {
                            const std::int32_t cap = m_input.templates[static_cast<std::size_t>(stSc.templateIndex)].loadingPlace;
                            if (cap > bestCap)
                            {
                                bestCap = cap;
                                combined.push_back(stSc);
                            }
                        }
                    }
                    if (cheapestStagedCapper.has_value())
                        combined.push_back(*cheapestStagedCapper);
                    for (const auto & preSc : combined)
                    {
                        const int ti = preSc.templateIndex;
                        if (ti < 0 || ti >= static_cast<int>(m_input.templates.size()))
                            continue;
                        const MilliFunds tCost = templateCostFor(site0, ti, 0);
                        if (tCost <= 0 || tCost > rootState.remainingFunds)
                            continue;
                        auto next = rootState;
                        CandidateScore committedSc = preSc;
                        bool stagedCap = false;
                        if (m_input.templates[static_cast<std::size_t>(ti)].canCapture ||
                            m_input.templates[static_cast<std::size_t>(ti)].isTransporter ||
                            preSc.usedCombatTransport ||
                            (preSc.role == ProductionRole::Combat && !m_fast->guardedFerryEnemyList.empty()))
                        {
                            committedSc = quotePurchase(site0, ti, 0, next, true);
                            stagedCap = committedSc.utility <= 0 && canStageWave0Capper(0, site0, ti, rootState, committedSc);
                            if (committedSc.utility <= 0 && !canStageCombatFerry(site0, ti, rootState, committedSc) && !stagedCap)
                                continue;
                        }
                        advancePurchase(next, committedSc, site0);
                        ExactRootBranch br;
                        br.state = std::move(next);
                        br.orders.push_back(purchaseOrder(site0, committedSc));
                        br.orderSiteTmpl.emplace_back(site0, ti);
                        br.usedMask = std::size_t{1};
                        br.stagedCapper = stagedCap;
                        rootBranches.push_back(std::move(br));
                    }
                }
            }
            const int branchCount = static_cast<int>(rootBranches.size());
            if (branchCount >= PROD_PARALLEL_EXACT_MIN_BRANCHES)
            {
                ranParallel = true;
                const int numWorkers = std::min(exactThreads, branchCount);
                std::vector<UnifiedProductionModel> workers;
                workers.reserve(static_cast<std::size_t>(numWorkers));
                for (int w = 0; w < numWorkers; ++w)
                    workers.push_back(cloneForParallelWorker());
                struct ExactBranchOut
                {
                    ProductionPlan best;
                    std::array<ProductionPlan, PROD_MAX_EXACT_SUBMASKS> submask;
                };
                std::vector<ExactBranchOut> branchOuts(static_cast<std::size_t>(branchCount));
                for (auto & bo : branchOuts)
                {
                    bo.best = best;
                    if (trackSubmasks)
                    {
                        for (std::size_t m = 0; m < maskCount; ++m)
                            bo.submask[m] = bestSubmask[m];
                    }
                }
                UnifiedThreadPool::instance().parallelFor(
                    branchCount, numWorkers,
                    [&](int workerIdx, int bIdx) {
                        const auto & br = rootBranches[static_cast<std::size_t>(bIdx)];
                        auto & out = branchOuts[static_cast<std::size_t>(bIdx)];
                        runExactSubtree(
                            workers[static_cast<std::size_t>(workerIdx)],
                            1, br.state, br.orders, br.orderSiteTmpl, br.usedMask, br.stagedCapper,
                            false, out.best, out.submask);
                    });
                for (int bIdx = 0; bIdx < branchCount; ++bIdx)
                {
                    const auto & bo = branchOuts[static_cast<std::size_t>(bIdx)];
                    mergePlanInto(best, bo.best);
                    if (trackSubmasks)
                    {
                        for (std::size_t m = 1; m < maskCount; ++m)
                            mergePlanInto(bestSubmask[m], bo.submask[m]);
                    }
                }
            }
            else
            {
                ranParallel = true;
                for (auto & br : rootBranches)
                {
                    runExactSubtree(
                        *this, 1, br.state, std::move(br.orders), std::move(br.orderSiteTmpl),
                        br.usedMask, br.stagedCapper, true, best, bestSubmask);
                }
            }
        }
        if (!ranParallel)
            runExactSubtree(*this, 0, rootState, {}, {}, 0, false, true, best, bestSubmask);
        if (trackSubmasks)
        {
            for (std::size_t m = 1; m < maskCount; ++m)
            {
                const ExactSubsetPlanKey key = makeSubmaskKey(m);
                auto & plan = bestSubmask[m];
                plan.choseSave = plan.orders.empty() && plan.saveOnlyValue > 0;
                auto & entry = m_fast->exactSubsetPlanCache[key];
                if (exhaustive)
                {
                    if (!entry.hasExh)
                    {
                        entry.exhPlan = std::move(plan);
                        entry.hasExh = true;
                    }
                }
                else
                {
                    if (!entry.hasPareto)
                    {
                        entry.paretoPlan = std::move(plan);
                        entry.hasPareto = true;
                    }
                }
            }
        }
    }

    [[gnu::noinline]] void UnifiedProductionModel::searchGreedyWithBigAlternatives(std::span<const int> sites, std::span<const int> futureSites,
                                     MilliFunds funds, const std::vector<double> & coverage,
                                     const std::vector<std::int32_t> & claims, ProductionPlan & best,
                                     bool projectActiveClaims) const
    {
        const bool profOn = m_fast && m_fast->prof.enabled;
        if (profOn)
            ++m_fast->prof.bigCalls;
        FastCache::ScopedTimer bigTimer(profOn, m_fast ? &m_fast->prof.bigNs : nullptr);
        using Assignment = std::vector<int>;
        using Rank = std::pair<MilliFunds, MilliFunds>; // total, then today's utility (existing tie-break)
        const Assignment empty(sites.size(), -1);
        Assignment bestChoices = empty;
        Rank bestRank{best.totalValue, best.todayUtility};
        std::unordered_map<Assignment, Rank, AssignmentVecHash> priced;
        priced.reserve(PROD_PRICED_ASSIGNMENT_INITIAL_BUCKETS);
        priced.emplace(empty, bestRank);
        const auto initial = initialProductionState(funds, coverage, claims);
        const auto canStageBigCombatFerry = [&](int siteIdx, int tmplIdx, const GreedyTurnOutcome & st,
                                                const CandidateScore & sc) -> bool {
            if (!m_fast || !m_fast->transportTablesReady || !m_fast->anyCombatTransportTemplate ||
                m_fast->totalLiveIdleCombatTransportCount > 0 || st.combatTransportSlots > 0 ||
                sc.survivingCapital <= 0)
            {
                return false;
            }
            const std::size_t stKey =
                static_cast<std::size_t>(siteIdx) * m_input.templates.size() + static_cast<std::size_t>(tmplIdx);
            if (stKey >= m_fast->transportBySiteTmpl.size())
                return false;
            const auto & tsd = m_fast->transportBySiteTmpl[stKey];
            return !tsd.factoryCombatLegs.empty() &&
                tsd.maxInterceptLoss < templateCostFor(siteIdx, tmplIdx, 0);
        };
        const auto replayOn = [&](const UnifiedProductionModel & mdl, const Assignment & choices,
                                  std::vector<ProductionBuildOrder> * orders = nullptr,
                                  bool * hadZeroUtility = nullptr) {
            auto state = initial;
            if (hadZeroUtility) *hadZeroUtility = false;
            // Replay transports before cappers whenever a chosen capper precedes a chosen transport so Wave-0 pairing is site-order invariant.
            bool seenCapper = false;
            bool reorderForTransport = false;
            for (std::size_t pos = 0; pos < sites.size(); ++pos)
            {
                if (choices[pos] < 0) continue;
                const auto & t = m_input.templates[static_cast<std::size_t>(choices[pos])];
                if (t.canCapture)
                    seenCapper = true;
                else if (seenCapper && t.isTransporter)
                    reorderForTransport = true;
            }
            const auto stepPos = [&](std::size_t pos) {
                if (choices[pos] < 0) return;
                const auto sc = mdl.quotePurchase(sites[pos], choices[pos], 0, state, true);
                if (sc.utility <= 0 && !canStageBigCombatFerry(sites[pos], choices[pos], state, sc) && hadZeroUtility)
                    *hadZeroUtility = true;
                mdl.advancePurchase(state, sc, sites[pos]);
                if (orders) orders->push_back(mdl.purchaseOrder(sites[pos], sc));
            };
            if (!reorderForTransport)
            {
                for (std::size_t pos = 0; pos < sites.size(); ++pos)
                    stepPos(pos);
            }
            else
            {
                for (std::size_t pos = 0; pos < sites.size(); ++pos)
                    if (choices[pos] >= 0 && !m_input.templates[static_cast<std::size_t>(choices[pos])].canCapture)
                        stepPos(pos);
                for (std::size_t pos = 0; pos < sites.size(); ++pos)
                    if (choices[pos] >= 0 && m_input.templates[static_cast<std::size_t>(choices[pos])].canCapture)
                        stepPos(pos);
            }
            return state;
        };
        const auto replay = [&](const Assignment & choices, std::vector<ProductionBuildOrder> * orders = nullptr,
                                bool * hadZeroUtility = nullptr) {
            return replayOn(*this, choices, orders, hadZeroUtility);
        };
        const auto evalRankOn = [&](const UnifiedProductionModel & mdl, const Assignment & choices) -> Rank {
            if (!detail::threadLocalInUnifiedPool())
                pumpUiEventsIfDue();
            bool hadZero = false;
            const auto state = replayOn(mdl, choices, nullptr, &hadZero);
            if (hadZero)
                return Rank{-1, -1};
            return Rank{state.utility + mdl.tomorrowAfter(futureSites, state, projectActiveClaims), state.utility};
        };
        // Every seed and every challenger is priced in the same site order from the unchanged board.
        const auto price = [&](const Assignment & choices) {
            if (const auto it = priced.find(choices); it != priced.end()) return it->second;
            if (profOn)
                ++m_fast->prof.bigEvals;
            const Rank rank = evalRankOn(*this, choices);
            priced.emplace(choices, rank);
            if (rank > bestRank)
            {
                bestRank = rank;
                bestChoices = choices;
            }
            return rank;
        };
        const auto scoredOptionsOn = [&](const UnifiedProductionModel & mdl, std::size_t pos, MilliFunds budget,
                                         const GreedyTurnOutcome & state) {
            const int site = sites[pos];
            const MilliFunds bigFbCap = (mdl.m_fast && site >= 0 && static_cast<std::size_t>(site) < mdl.m_fast->siteFrontComp.size())
                ? state.frontBoughtCap[static_cast<std::size_t>(mdl.m_fast->siteFrontComp[static_cast<std::size_t>(site)])] : 0;
            return mdl.paretoScoresForSite(
                site, budget, 0, state.coverage, state.claims, state.directCapital,
                state.directVehicles, state.combatCount, state.screens, state.indirectCount,
                state.capperCount, state.antiAirCapital, state.threatStopTurns, &state.naval,
                state.combatTransportSlots, state.rescuedFuelMask, bigFbCap,
                state.boughtCapperTransportSlots, state.absorbedE0StrikerMask,
                state.boughtTotalCapperTransportSlots,
                state.boughtCombatTransportSlots, state.boughtCombatTrSiteMask,
                state.usedLiveCapperTrSlotMask);
        };
        const auto scoredOptions = [&](std::size_t pos, MilliFunds budget, const GreedyTurnOutcome & state) {
            return scoredOptionsOn(*this, pos, budget, state);
        };
        struct Addition { std::size_t pos; int ti; double key; MilliFunds utility; };
        const auto capBigAlternatives = [](std::vector<CandidateScore> & list) {
            if (list.size() <= MAX_BIG_ALT_TMPLS_PER_SITE)
                return;
            std::ranges::sort(list, [](const CandidateScore & a, const CandidateScore & b) {
                if (a.utility != b.utility)
                    return a.utility > b.utility;
                return std::tuple{a.cost, a.templateIndex} < std::tuple{b.cost, b.templateIndex};
            });
            std::vector<CandidateScore> kept;
            kept.reserve(MAX_BIG_ALT_TMPLS_PER_SITE);
            std::vector<std::uint8_t> used(list.size(), 0);
            constexpr auto ROLES = std::to_array<ProductionRole>({
                ProductionRole::Capture, ProductionRole::Combat, ProductionRole::Transport,
                ProductionRole::Resupply, ProductionRole::Screen});
            for (const ProductionRole role : ROLES)
            {
                if (kept.size() >= MAX_BIG_ALT_TMPLS_PER_SITE)
                    break;
                for (std::size_t i = 0; i < list.size(); ++i)
                {
                    if (used[i] == 0 && list[i].role == role)
                    {
                        kept.push_back(list[i]);
                        used[i] = 1;
                        break;
                    }
                }
            }
            for (std::size_t i = 0; i < list.size() && kept.size() < MAX_BIG_ALT_TMPLS_PER_SITE; ++i)
            {
                if (used[i] == 0)
                    kept.push_back(list[i]);
            }
            list = std::move(kept);
        };
        const bool boundBigSearch = sites.size() > BIG_REINVEST_BOUND_MIN_SITES;
        const auto appendPackAdditions = [&](const UnifiedProductionModel & mdl, std::size_t pos,
                                             const GreedyTurnOutcome & st, bool byRaw,
                                             std::vector<Addition> & additions) {
            auto opts = scoredOptionsOn(mdl, pos, st.remainingFunds, st);
            if (!boundBigSearch)
            {
                for (const auto & sc : opts)
                {
                    if (sc.utility <= 0) continue;
                    const double key = byRaw ? static_cast<double>(sc.utility) :
                        static_cast<double>(sc.utility) / static_cast<double>(sc.cost);
                    additions.push_back({pos, sc.templateIndex, key, sc.utility});
                }
                return;
            }
            std::vector<Addition> siteAdds;
            siteAdds.reserve(opts.size());
            for (const auto & sc : opts)
            {
                if (sc.utility <= 0) continue;
                const double key = byRaw ? static_cast<double>(sc.utility) :
                    static_cast<double>(sc.utility) / static_cast<double>(sc.cost);
                siteAdds.push_back({pos, sc.templateIndex, key, sc.utility});
            }
            if (siteAdds.empty())
                return;
            std::stable_sort(siteAdds.begin(), siteAdds.end(), [](const Addition & a, const Addition & b) {
                return std::tie(a.key, a.utility) > std::tie(b.key, b.utility);
            });
            additions.push_back(siteAdds.front());
            if (siteAdds.size() > 1 && MAX_BIG_PACK_OPTIONS_PER_SITE > 1)
            {
                std::size_t bestRawIdx = 0;
                for (std::size_t i = 1; i < siteAdds.size(); ++i)
                {
                    if (siteAdds[i].utility > siteAdds[bestRawIdx].utility)
                        bestRawIdx = i;
                }
                if (bestRawIdx != 0)
                    additions.push_back(siteAdds[bestRawIdx]);
            }
        };
        const auto pack = [&](Assignment choices, bool byRaw) {
            Rank incumbent = price(choices);
            for (;;)
            {
                auto state = replay(choices);
                std::vector<Addition> additions;
                for (std::size_t pos = 0; pos < sites.size(); ++pos)
                {
                    if (choices[pos] >= 0) continue;
                    appendPackAdditions(*this, pos, state, byRaw, additions);
                }
                std::stable_sort(additions.begin(), additions.end(), [](const Addition & a, const Addition & b) {
                    return std::tie(a.key, a.utility) > std::tie(b.key, b.utility);
                });
                bool added = false;
                for (const auto & add : additions)
                {
                    choices[add.pos] = add.ti;
                    const Rank take = price(choices);
                    if (take > incumbent)
                    {
                        incumbent = take;
                        added = true;
                        break;
                    }
                    choices[add.pos] = -1;
                }
                if (!added) return;
            }
        };
        struct BigSeedJob
        {
            Assignment seed;
            bool byRaw{false};
        };
        std::vector<BigSeedJob> seedJobs;
        seedJobs.reserve(2 + sites.size() * 2);
        seedJobs.push_back({empty, false});
        seedJobs.push_back({empty, true});
        for (std::size_t pos = 0; pos < sites.size(); ++pos)
        {
            int top = -1;
            MilliFunds gain = 0;
            for (const auto & sc : scoredOptions(pos, funds, initial))
            {
                if (sc.utility > gain) { top = sc.templateIndex; gain = sc.utility; }
            }
            if (top >= 0)
            {
                auto seed = empty;
                seed[pos] = top;
                seedJobs.push_back({seed, false});
                seedJobs.push_back({std::move(seed), true});
            }
            if (m_fast && m_fast->transportTablesReady && m_fast->anyCombatTransportTemplate &&
                m_fast->totalLiveIdleCombatTransportCount == 0 && initial.combatTransportSlots == 0)
            {
                const int sIdx = sites[pos];
                int bestStagedTi = -1;
                MilliFunds bestStagedCost = std::numeric_limits<MilliFunds>::max();
                for (const int cti : m_input.sites[static_cast<std::size_t>(sIdx)].buildableTemplateIndices)
                {
                    if (cti < 0 || cti == top || cti >= static_cast<int>(m_input.templates.size()))
                        continue;
                    const auto & ct = m_input.templates[static_cast<std::size_t>(cti)];
                    const MilliFunds ctCost = templateCostFor(sIdx, cti, 0);
                    if (!ct.isTransporter || ct.loadingPlace <= 0 || ctCost <= 0 || ctCost > funds)
                        continue;
                    const std::size_t stKey =
                        static_cast<std::size_t>(sIdx) * m_input.templates.size() + static_cast<std::size_t>(cti);
                    if (stKey < m_fast->transportBySiteTmpl.size() &&
                        !m_fast->transportBySiteTmpl[stKey].factoryCombatLegs.empty() &&
                        m_fast->transportBySiteTmpl[stKey].maxInterceptLoss < ctCost &&
                        ctCost < bestStagedCost)
                    {
                        bestStagedCost = ctCost;
                        bestStagedTi = cti;
                    }
                }
                if (bestStagedTi >= 0)
                {
                    auto seed = empty;
                    seed[pos] = bestStagedTi;
                    seedJobs.push_back({seed, false});
                    seedJobs.push_back({std::move(seed), true});
                }
            }
        }
        const int bigThreads = resolvedUnifiedThreadCount();
        std::vector<UnifiedProductionModel> bigWorkers;
        if (m_fast && bigThreads > 1 && !detail::threadLocalInUnifiedPool() &&
            seedJobs.size() >= PROD_PARALLEL_BIG_MIN_JOBS)
        {
            const int numWorkers = std::min(bigThreads, static_cast<int>(seedJobs.size()));
            bigWorkers.reserve(static_cast<std::size_t>(numWorkers));
            for (int w = 0; w < numWorkers; ++w)
                bigWorkers.push_back(cloneForParallelWorker());
            struct SeedPackOut
            {
                Rank bestRank{-1, -1};
                Assignment bestChoices;
                std::vector<std::pair<Assignment, Rank>> pricedEntries;
            };
            std::vector<SeedPackOut> seedOuts(seedJobs.size());
            UnifiedThreadPool::instance().parallelFor(
                static_cast<int>(seedJobs.size()), numWorkers,
                [&](int workerIdx, int jIdx) {
                    const auto & mdl = bigWorkers[static_cast<std::size_t>(workerIdx)];
                    const auto & job = seedJobs[static_cast<std::size_t>(jIdx)];
                    auto & out = seedOuts[static_cast<std::size_t>(jIdx)];
                    std::unordered_map<Assignment, Rank, AssignmentVecHash> localPriced;
                    localPriced.reserve(PROD_PRICED_ASSIGNMENT_INITIAL_BUCKETS);
                    localPriced.emplace(empty, bestRank);
                    out.bestRank = bestRank;
                    out.bestChoices = empty;
                    const auto localPrice = [&](const Assignment & ch) -> Rank {
                        if (const auto it = localPriced.find(ch); it != localPriced.end())
                            return it->second;
                        const Rank r = evalRankOn(mdl, ch);
                        localPriced.emplace(ch, r);
                        out.pricedEntries.emplace_back(ch, r);
                        if (r > out.bestRank)
                        {
                            out.bestRank = r;
                            out.bestChoices = ch;
                        }
                        return r;
                    };
                    Assignment choices = job.seed;
                    Rank incumbent = localPrice(choices);
                    for (;;)
                    {
                        auto st = replayOn(mdl, choices);
                        std::vector<Addition> additions;
                        for (std::size_t pos = 0; pos < sites.size(); ++pos)
                        {
                            if (choices[pos] >= 0) continue;
                            appendPackAdditions(mdl, pos, st, job.byRaw, additions);
                        }
                        std::stable_sort(additions.begin(), additions.end(), [](const Addition & a, const Addition & b) {
                            return std::tie(a.key, a.utility) > std::tie(b.key, b.utility);
                        });
                        bool added = false;
                        for (const auto & add : additions)
                        {
                            choices[add.pos] = add.ti;
                            const Rank take = localPrice(choices);
                            if (take > incumbent)
                            {
                                incumbent = take;
                                added = true;
                                break;
                            }
                            choices[add.pos] = -1;
                        }
                        if (!added) break;
                    }
                });
            for (auto & so : seedOuts)
            {
                for (auto & [ch, rk] : so.pricedEntries)
                    priced.emplace(std::move(ch), rk);
                if (so.bestRank > bestRank)
                {
                    bestRank = so.bestRank;
                    bestChoices = std::move(so.bestChoices);
                }
            }
        }
        else
        {
            for (const auto & job : seedJobs)
                pack(job.seed, job.byRaw);
        }
        const auto cost = [&](std::size_t sPos, int ti) -> MilliFunds {
            return ti < 0 ? 0 : templateCostFor(sites[sPos], ti, 0);
        };
        const std::size_t basePerPosTwoSiteCap = sites.empty()
            ? 0 : std::max<std::size_t>(1, MAX_TWO_SITE_REINVEST_TRIALS / sites.size());
        const std::size_t remPerPosTwoSiteCap = sites.empty()
            ? 0 : (MAX_TWO_SITE_REINVEST_TRIALS % sites.size());
        struct TwoSiteCand
        {
            MilliFunds scoreHint{0};
            std::size_t other{0};
            int ti{-1};
            int replacement{-1};
            Assignment trial;
        };
        for (int pass = 0; pass < UNIFIED_PROD_GREEDY_SWAP_PASSES; ++pass)
        {
            const Assignment start = bestChoices;
            Assignment cachedOtherBase;
            std::vector<std::vector<CandidateScore>> cachedOtherScored(sites.size());
            std::vector<std::uint8_t> cachedOtherReady(sites.size(), 0);
            MilliFunds cachedMaxBaseCost = 0;
            for (std::size_t pos = 0; pos < sites.size(); ++pos)
            {
                const Assignment base = bestChoices;
                const auto state = replay(base);
                if (cachedOtherBase != base)
                {
                    cachedOtherBase = base;
                    std::fill(cachedOtherReady.begin(), cachedOtherReady.end(), 0);
                    cachedMaxBaseCost = 0;
                    for (std::size_t p = 0; p < sites.size(); ++p)
                        cachedMaxBaseCost = std::max(cachedMaxBaseCost, cost(p, base[p]));
                }
                const MilliFunds oldCost = cost(pos, base[pos]);
                auto altScores = scoredOptions(pos, state.remainingFunds + oldCost, state);
                capBigAlternatives(altScores);
                std::vector<std::pair<int, MilliFunds>> alternatives;
                alternatives.reserve(altScores.size() + 1);
                for (const auto & sc : altScores)
                    alternatives.emplace_back(sc.templateIndex, sc.utility);
                alternatives.emplace_back(-1, 0);
                std::vector<CandidateScore> filteredOther;
                std::vector<Assignment> pendingTrials;
                std::unordered_map<Assignment, std::uint8_t, AssignmentVecHash> seenTrial;
                const auto queueTrial = [&](const Assignment & tr) {
                    if (!priced.contains(tr) && seenTrial.emplace(tr, 1).second)
                        pendingTrials.push_back(tr);
                };
                std::vector<TwoSiteCand> twoSiteCands;
                for (const auto & [ti, altUtil] : alternatives)
                {
                    if (ti == base[pos]) continue;
                    auto trial = base;
                    trial[pos] = ti;
                    queueTrial(trial);
                    if (cost(pos, ti) >= oldCost) continue;
                    // Reinvest the released cash at a second site even if downsizing alone loses.
                    const MilliFunds rem = state.remainingFunds + oldCost - cost(pos, ti);
                    for (std::size_t other = 0; other < sites.size(); ++other)
                    {
                        if (other == pos) continue;
                        if (cachedOtherReady[other] == 0)
                        {
                            cachedOtherReady[other] = 1;
                            cachedOtherScored[other].clear();
                            const MilliFunds maxOtherBudget = state.remainingFunds + cachedMaxBaseCost + cost(other, base[other]);
                            const auto & buildables = m_input.sites[static_cast<std::size_t>(sites[other])].buildableTemplateIndices;
                            cachedOtherScored[other].reserve(buildables.size());
                            for (const int uti : buildables)
                            {
                                if (uti < 0 || uti >= static_cast<int>(m_input.templates.size()))
                                    continue;
                                if (templateCostFor(sites[other], uti, 0) > maxOtherBudget)
                                    continue;
                                const auto sc = quotePurchaseReadOnly(sites[other], uti, 0, state);
                                if (sc.utility > 0)
                                    cachedOtherScored[other].push_back(sc);
                            }
                        }
                        const MilliFunds subBudget = rem + cost(other, base[other]);
                        filteredOther.clear();
                        for (const auto & sc : cachedOtherScored[other])
                        {
                            if (sc.cost <= subBudget)
                                filteredOther.push_back(sc);
                        }
                        auto paretoOther = FastCache::selectParetoFrontier(filteredOther, m_input.templates);
                        capBigAlternatives(paretoOther);
                        for (const auto & sc : paretoOther)
                        {
                            const int replacement = sc.templateIndex;
                            if (replacement == base[other]) continue;
                            trial[other] = replacement;
                            if (!priced.contains(trial))
                                twoSiteCands.push_back({altUtil + sc.utility, other, ti, replacement, trial});
                        }
                        trial[other] = base[other];
                    }
                }
                if (boundBigSearch)
                {
                    const std::size_t perPosCap = basePerPosTwoSiteCap + (pos < remPerPosTwoSiteCap ? 1 : 0);
                    if (twoSiteCands.size() > perPosCap)
                    {
                        std::ranges::sort(twoSiteCands, [](const TwoSiteCand & a, const TwoSiteCand & b) {
                            if (a.scoreHint != b.scoreHint)
                                return a.scoreHint > b.scoreHint;
                            return std::tuple{a.other, a.ti, a.replacement} <
                                   std::tuple{b.other, b.ti, b.replacement};
                        });
                        twoSiteCands.resize(perPosCap);
                    }
                }
                for (const auto & cand : twoSiteCands)
                    queueTrial(cand.trial);
                if (!bigWorkers.empty() && pendingTrials.size() >= PROD_PARALLEL_BIG_MIN_JOBS)
                {
                    if (profOn)
                        m_fast->prof.bigEvals += static_cast<std::int64_t>(pendingTrials.size());
                    std::vector<Rank> trialRanks(pendingTrials.size(), Rank{-1, -1});
                    const int activeW = std::min(static_cast<int>(bigWorkers.size()), static_cast<int>(pendingTrials.size()));
                    UnifiedThreadPool::instance().parallelFor(
                        static_cast<int>(pendingTrials.size()), activeW,
                        [&](int workerIdx, int tIdx) {
                            trialRanks[static_cast<std::size_t>(tIdx)] =
                                evalRankOn(bigWorkers[static_cast<std::size_t>(workerIdx)],
                                           pendingTrials[static_cast<std::size_t>(tIdx)]);
                        });
                    for (std::size_t tIdx = 0; tIdx < pendingTrials.size(); ++tIdx)
                    {
                        const Rank rk = trialRanks[tIdx];
                        priced.emplace(pendingTrials[tIdx], rk);
                        if (rk > bestRank)
                        {
                            bestRank = rk;
                            bestChoices = pendingTrials[tIdx];
                        }
                    }
                }
                else
                {
                    for (const auto & tr : pendingTrials)
                        price(tr);
                }
            }
            if (bestChoices == start) break;
        }
        best.orders.clear();
        const auto selected = replay(bestChoices, &best.orders);
        best.totalValue = bestRank.first;
        best.todayUtility = selected.utility;
        best.tomorrowUtility = best.totalValue - best.todayUtility;
        best.remainingFunds = selected.remainingFunds;
        best.spentFunds = funds - selected.remainingFunds;
    }
}
