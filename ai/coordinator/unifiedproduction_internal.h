#pragma once

#include "ai/coordinator/unifiedproduction.h"
#include "ai/coordinator/unifiedspecialactions.h"
#include "ai/coordinator/bundlebuilder.h"
#include "ai/coordinator/unifiedthreadpool.h"
#include "game/GameEnums.h"

#include <QByteArray>
#include <QDebug>
#include <QFile>
#include <QString>
#include <QtGlobal>
#include <QtLogging>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <map>
#include <mutex>
#include <unordered_map>

namespace Coordinator
{
    // Keep fuel-rescue indices stable. A live ferry passenger's slot
    // follows the fuel roster, and is remapped when the model rolls a dawn.
    inline std::size_t ferryPassengerReservation(const ProductionModelInput & input, std::size_t passenger)
    {
        return input.fuelEndangeredUnits.size() + passenger;
    }

    // Cache stop streams share their arena with a serialized dated relief suffix.
    // Scoring and replay retain the typed, enemy-indexed bands.
    void appendCoveredReliefKey(std::vector<std::int32_t> & words, std::span<const CoveredReliefBand> bands,
                                const DynamicBitMask * observed = nullptr, std::int32_t earliestFire = 0);
    void appendBoughtDeterrentsKey(std::vector<std::int32_t> & words,
                                   std::span<const BoughtDeterrentUnit> units);
    void canonicalizeCoveredReliefDates(std::vector<CoveredReliefBand> & bands, double covered);
    bool templateCanDeterAnyEnemySite(const ProductionModelInput & input, int tmplIdx) noexcept;

    namespace ProdInternal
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
        constexpr std::size_t PROD_GREEDY_MEMO_BUCKETS = 256;
        constexpr std::size_t PROD_WAVE_BUCKETS = 3;
        constexpr std::size_t PROD_BASE_T1_CACHE_BUCKETS = 256;
        constexpr std::size_t PROD_COMBAT_CACHE_INIT_SLOTS = 2048;
        constexpr std::size_t PROD_COMBAT_CACHE_MAX_SLOTS = 1048576;
        constexpr std::size_t PROD_COMBAT_ARENA_MAX_ELEMS = 16'777'216;
        constexpr std::size_t PROD_SCREEN_CACHE_MAX_ENTRIES = 65536;
        constexpr std::size_t PROD_CARRY_CACHE_MAX_ENTRIES = 262144;
        constexpr std::size_t PROD_TMRW_CACHE_MAX_ENTRIES = 262144;
        constexpr std::size_t PROD_CARRY_COV_READS_MAX_ENTRIES = 64;
        constexpr std::size_t PROD_MAX_TOMORROW_EXTRA_INTERVALS = 32;
        constexpr std::int32_t PROD_EXACT_SUBTREE_KEY_TAG_BASE = -2000;
        constexpr std::size_t PROD_STATE_BOUND_CACHE_BUCKETS = 256;
        constexpr std::size_t PROD_EXACT_SUBTREE_CACHE_BUCKETS = 512;

        using LpSlopeSeg = UnifiedProductionModel::ProdLpSlopeSeg;
        constexpr std::size_t PROD_CAPPER_CACHE_MAX_ENTRIES = 65536;
        constexpr std::size_t PROD_TRANSPORT_CACHE_MAX_ENTRIES = 32768;
        constexpr std::size_t PROD_GREEDY_MEMO_MAX_ENTRIES = 65536;
        constexpr std::size_t PROD_PARALLEL_PRECOMPUTE_MIN_PAIRS = 8;
        constexpr std::size_t PROD_PARALLEL_EXACT_MIN_SITES = 3;
        constexpr int PROD_PARALLEL_EXACT_MIN_BRANCHES = 3;
        constexpr std::size_t PROD_COMBAT_CLAIMED_ARENA_MAX_ELEMS = 4'194'304;
        constexpr std::size_t PROD_HASH_TAG_SHIFT = 32;
        constexpr std::int32_t MAX_DIAL_MP = 128;

        inline bool isNavalUnitType(std::int32_t unitType) noexcept
        {
            return (unitType & GameEnums::UnitType_Naval) != 0;
        }

        // Legacy synthetic test fixtures sometimes set bypassesGroundDefense with unitType == 0 for air units.
        inline bool isAirUnitType(std::int32_t unitType, bool legacyTerrainBypass = false) noexcept
        {
            return (unitType & GameEnums::UnitType_Air) != 0 || (unitType == 0 && legacyTerrainBypass);
        }

        inline bool isGroundDomainUnit(std::int32_t unitType, bool legacyTerrainBypass = false) noexcept
        {
            return !isNavalUnitType(unitType) && !isAirUnitType(unitType, legacyTerrainBypass);
        }

        inline QString readUnifiedEnvString(const char * varName)
        {
            return qEnvironmentVariable(varName);
        }

        void appendUnifiedProfileLine(const QString & path, const QByteArray & line);
        MilliFunds frontBoughtCapAt(const std::vector<int> & siteFrontComp, int siteIdx,
                                    const std::vector<MilliFunds> & frontBoughtCap) noexcept;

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

        std::size_t hashFerryBoardings(std::span<const ProductionFerryBoarding> boardings) noexcept;

        struct CapperCacheKey
        {
            int siteIdx{0};
            int tmplIdx{0};
            std::int32_t spawnTurn{0};
            std::uint8_t waitingTransportMode{0};
            std::int32_t boughtCapperTransportSlots{0};
            std::int32_t boughtTotalCapperTransportSlots{0};
            DynamicBitMask capperFerrySeatState;
            DynamicBitMask guardedIslandUncoveredMask;
            ArenaSpan claimsSpan;
            std::vector<ProductionFerryBoarding> ferryBoardings;
        };
        struct CapperCacheKeyView
        {
            int siteIdx{0};
            int tmplIdx{0};
            std::int32_t spawnTurn{0};
            std::uint8_t waitingTransportMode{0};
            std::int32_t boughtCapperTransportSlots{0};
            std::int32_t boughtTotalCapperTransportSlots{0};
            DynamicBitMaskView capperFerrySeatState;
            DynamicBitMaskView guardedIslandUncoveredMask;
            std::span<const std::int32_t> claims;
            std::span<const ProductionFerryBoarding> ferryBoardings;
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
                prodHashCombine(h, static_cast<std::size_t>(k.waitingTransportMode));
                prodHashCombine(h, static_cast<std::size_t>(k.boughtCapperTransportSlots));
                prodHashCombine(h, static_cast<std::size_t>(k.boughtTotalCapperTransportSlots));
                prodHashCombine(h, bitMaskHash(k.capperFerrySeatState));
                prodHashCombine(h, bitMaskHash(k.guardedIslandUncoveredMask));
                prodHashCombine(h, hashFerryBoardings(k.ferryBoardings));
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
                    a.waitingTransportMode == b.waitingTransportMode &&
                    a.boughtCapperTransportSlots == b.boughtCapperTransportSlots &&
                    a.boughtTotalCapperTransportSlots == b.boughtTotalCapperTransportSlots &&
                    bitMaskEqual(a.capperFerrySeatState, b.capperFerrySeatState) &&
                    bitMaskEqual(a.guardedIslandUncoveredMask, b.guardedIslandUncoveredMask) &&
                    std::ranges::equal(a.ferryBoardings, b.ferryBoardings) &&
                    spanEqual<std::int32_t>(claimsOf(a), claimsOf(b));
            }
        };
        struct CapperCacheVal
        {
            MilliFunds gain{0};
            std::ptrdiff_t usedCapperFerrySeat{-1};
            bool usedBoughtCapperTransport{false};
            std::optional<ProductionFerryBoarding> ferryBoarding;
            TilePoint lastCapTile{INVALID_TILE};
            std::int32_t lastCapDoneTurn{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::vector<std::pair<std::size_t, std::int32_t>> claimDeltas;
        };

        struct ScreenCacheKey
        {
            int siteIdx{0};
            int tmplIdx{0};
            std::int32_t spawnTurn{0};
            TilePoint originTile{INVALID_TILE};
            std::int32_t startActiveTurn{0};
            bool isResidual{false};
            bool hasIndirect{false};
            bool hasDirectArmor{false};
            std::int32_t domainFrontSlots{0};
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
            TilePoint originTile{INVALID_TILE};
            std::int32_t startActiveTurn{0};
            bool isResidual{false};
            bool hasIndirect{false};
            bool hasDirectArmor{false};
            std::int32_t domainFrontSlots{0};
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
                prodHashCombine(h, static_cast<std::size_t>(k.originTile.x));
                prodHashCombine(h, static_cast<std::size_t>(k.originTile.y));
                prodHashCombine(h, static_cast<std::size_t>(k.startActiveTurn));
                const std::size_t flags =
                    static_cast<std::size_t>(k.isResidual) |
                    (static_cast<std::size_t>(k.hasIndirect) << 1U) |
                    (static_cast<std::size_t>(k.hasDirectArmor) << 2U);
                prodHashCombine(h, flags);
                prodHashCombine(h, static_cast<std::size_t>(k.domainFrontSlots));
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
                    a.spawnTurn == b.spawnTurn && a.originTile == b.originTile &&
                    a.startActiveTurn == b.startActiveTurn && a.isResidual == b.isResidual &&
                    a.hasIndirect == b.hasIndirect && a.hasDirectArmor == b.hasDirectArmor &&
                    a.domainFrontSlots == b.domainFrontSlots && a.perCombatUnitCap == b.perCombatUnitCap &&
                    a.neededScreens == b.neededScreens && a.friendlyScreenBodies == b.friendlyScreenBodies &&
                    spanEqual<std::uint64_t>(covOf(a), covOf(b));
            }
        };

        struct TransportCacheKey
        {
            int siteIdx{0};
            int tmplIdx{0};
            std::int32_t spawnTurn{0};
            std::int32_t combatTransportSlots{0};
            std::int32_t boughtTotalCapperTransportSlots{0};
            std::int32_t boughtCapperCount{0};
            std::vector<std::int32_t> claims;
            std::vector<std::uint64_t> guardCovBits;
            DynamicBitMask reservedPassengers;
            DynamicBitMaskView passengerView() const noexcept { return reservedPassengers.view(); }
            friend bool operator==(const TransportCacheKey &, const TransportCacheKey &) = default;
        };
        struct TransportCacheKeyView
        {
            int siteIdx{0};
            int tmplIdx{0};
            std::int32_t spawnTurn{0};
            std::int32_t combatTransportSlots{0};
            std::int32_t boughtTotalCapperTransportSlots{0};
            std::int32_t boughtCapperCount{0};
            std::span<const std::int32_t> claims;
            std::span<const std::uint64_t> guardCovBits;
            DynamicBitMaskView reservedPassengers;
            DynamicBitMaskView passengerView() const noexcept { return reservedPassengers; }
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
                prodHashCombine(h, static_cast<std::size_t>(k.combatTransportSlots));
                prodHashCombine(h, static_cast<std::size_t>(k.boughtTotalCapperTransportSlots));
                prodHashCombine(h, static_cast<std::size_t>(k.boughtCapperCount));
                for (const std::int32_t c : k.claims)
                    prodHashCombine(h, static_cast<std::size_t>(c));
                for (const std::uint64_t b : k.guardCovBits)
                    prodHashCombine(h, static_cast<std::size_t>(b));
                const auto passengers = k.passengerView();
                prodHashCombine(h, DynamicBitMask::hashMask(passengers.lo, passengers.hi));
                return h;
            }
        };
        struct TransportCacheKeyEq
        {
            using is_transparent = void;
            template <typename A, typename B>
            bool operator()(const A & a, const B & b) const noexcept
            {
                const auto left = a.passengerView();
                const auto right = b.passengerView();
                return DynamicBitMask::equalMasks(left.lo, left.hi, right.lo, right.hi) &&
                    a.siteIdx == b.siteIdx && a.tmplIdx == b.tmplIdx &&
                    a.spawnTurn == b.spawnTurn &&
                    a.combatTransportSlots == b.combatTransportSlots &&
                    a.boughtTotalCapperTransportSlots == b.boughtTotalCapperTransportSlots &&
                    a.boughtCapperCount == b.boughtCapperCount &&
                    spanEqual<std::int32_t>(a.claims, b.claims) &&
                    spanEqual<std::uint64_t>(a.guardCovBits, b.guardCovBits);
            }
        };

        struct CombatCacheKey
        {
            int siteIdx{0};
            int tmplIdx{0};
            std::int32_t spawnTurn{0};
            TilePoint originTile{INVALID_TILE};
            std::int32_t startActiveTurn{-1};
            bool indirectScreened{false};
            bool hasDirectParity{false};
            bool optimisticNoOtherEnemyCounter{false};
            DynamicBitMask combatBoardMask;
            std::int32_t effSacrificialBodies{0};
            std::int32_t effScreenWallBodies{0};
            std::int32_t effDirectVehicles{0};
            std::int32_t effIndirectCap{0};
            std::int32_t effIndirectCount{0};
            MilliFunds effFrontBoughtCap{0};
            std::int32_t effDomainFrontSlots{0};
            UnifiedProductionModel::NavalState effNavalState;
            ArenaSpan covSpan;
            ArenaSpan stopSpan;
        };
        struct CombatCacheKeyView
        {
            int siteIdx{0};
            int tmplIdx{0};
            std::int32_t spawnTurn{0};
            TilePoint originTile{INVALID_TILE};
            std::int32_t startActiveTurn{-1};
            bool indirectScreened{false};
            bool hasDirectParity{false};
            bool optimisticNoOtherEnemyCounter{false};
            DynamicBitMaskView combatBoardMask;
            std::int32_t effSacrificialBodies{0};
            std::int32_t effScreenWallBodies{0};
            std::int32_t effDirectVehicles{0};
            std::int32_t effIndirectCap{0};
            std::int32_t effIndirectCount{0};
            MilliFunds effFrontBoughtCap{0};
            std::int32_t effDomainFrontSlots{0};
            UnifiedProductionModel::NavalState effNavalState;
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
                prodHashCombine(h, static_cast<std::size_t>(k.originTile.x));
                prodHashCombine(h, static_cast<std::size_t>(k.originTile.y));
                prodHashCombine(h, static_cast<std::size_t>(k.startActiveTurn));
                prodHashCombine(h, static_cast<std::size_t>(k.indirectScreened));
                prodHashCombine(h, static_cast<std::size_t>(k.hasDirectParity));
                prodHashCombine(h, static_cast<std::size_t>(k.optimisticNoOtherEnemyCounter));
                prodHashCombine(h, bitMaskHash(k.combatBoardMask));
                prodHashCombine(h, static_cast<std::size_t>(k.effSacrificialBodies));
                prodHashCombine(h, static_cast<std::size_t>(k.effScreenWallBodies));
                prodHashCombine(h, static_cast<std::size_t>(k.effDirectVehicles));
                prodHashCombine(h, static_cast<std::size_t>(k.effIndirectCap));
                prodHashCombine(h, static_cast<std::size_t>(k.effIndirectCount));
                prodHashCombine(h, static_cast<std::size_t>(k.effFrontBoughtCap));
                prodHashCombine(h, static_cast<std::size_t>(k.effDomainFrontSlots));
                prodHashCombine(h, static_cast<std::size_t>(k.effNavalState.directCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.effNavalState.directCount));
                prodHashCombine(h, static_cast<std::size_t>(k.effNavalState.indirectCount));
                prodHashCombine(h, static_cast<std::size_t>(k.effNavalState.stealthCapital));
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
                    a.originTile == b.originTile && a.startActiveTurn == b.startActiveTurn &&
                    a.indirectScreened == b.indirectScreened &&
                    a.hasDirectParity == b.hasDirectParity &&
                    a.optimisticNoOtherEnemyCounter == b.optimisticNoOtherEnemyCounter &&
                    bitMaskEqual(a.combatBoardMask, b.combatBoardMask) &&
                    a.effSacrificialBodies == b.effSacrificialBodies &&
                    a.effScreenWallBodies == b.effScreenWallBodies &&
                    a.effDirectVehicles == b.effDirectVehicles &&
                    a.effIndirectCap == b.effIndirectCap &&
                    a.effIndirectCount == b.effIndirectCount &&
                    a.effFrontBoughtCap == b.effFrontBoughtCap &&
                    a.effDomainFrontSlots == b.effDomainFrontSlots &&
                    a.effNavalState == b.effNavalState &&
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

        struct FactoryArriveKey
        {
            int enemySiteIdx{0};
            int counterTmplIdx{0};
            int x{0};
            int y{0};
            friend bool operator==(const FactoryArriveKey &, const FactoryArriveKey &) = default;
        };
        struct FactoryArriveKeyHash
        {
            std::size_t operator()(const FactoryArriveKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.enemySiteIdx) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.counterTmplIdx));
                prodHashCombine(h, static_cast<std::size_t>(k.x));
                prodHashCombine(h, static_cast<std::size_t>(k.y));
                return h;
            }
        };

        struct SpatialDeterKey
        {
            int counterTmplIdx{0};
            int x{0};
            int y{0};
            std::int32_t arriveAtSq{0};
            friend bool operator==(const SpatialDeterKey &, const SpatialDeterKey &) = default;
        };
        struct SpatialDeterKeyHash
        {
            std::size_t operator()(const SpatialDeterKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.counterTmplIdx) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.x));
                prodHashCombine(h, static_cast<std::size_t>(k.y));
                prodHashCombine(h, static_cast<std::size_t>(k.arriveAtSq));
                return h;
            }
        };

        struct ExactSubsetPlanKey
        {
            MilliFunds funds{0};
            bool projectActiveClaims{true};
            std::vector<int> sites;
            std::vector<std::int32_t> claimedTurns;
            friend bool operator==(const ExactSubsetPlanKey &, const ExactSubsetPlanKey &) = default;
        };
        struct ExactSubsetPlanKeyHash
        {
            std::size_t operator()(const ExactSubsetPlanKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.funds) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.projectActiveClaims));
                prodHashCombine(h, k.sites.size());
                for (const int s : k.sites)
                    prodHashCombine(h, static_cast<std::size_t>(s));
                for (const std::int32_t c : k.claimedTurns)
                    prodHashCombine(h, static_cast<std::size_t>(c));
                return h;
            }
        };
        struct ExactSubsetSupersetBucketKey
        {
            MilliFunds funds{0};
            bool projectActiveClaims{true};
            std::vector<std::int32_t> claimedTurns;
            friend bool operator==(const ExactSubsetSupersetBucketKey &, const ExactSubsetSupersetBucketKey &) = default;
        };
        struct ExactSubsetSupersetBucketKeyHash
        {
            std::size_t operator()(const ExactSubsetSupersetBucketKey & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.funds) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.projectActiveClaims));
                for (const std::int32_t c : k.claimedTurns)
                    prodHashCombine(h, static_cast<std::size_t>(c));
                return h;
            }
        };
        struct ExactSubsetPlanVal
        {
            struct LeaveOneOutBound
            {
                int siteIdx{-1};
                MilliFunds bestWithout{0};
                MilliFunds maxPrunedUb{0};
            };
            bool ready{false};
            ProductionPlan plan;
            std::vector<int> sortedOpenSites;
            std::vector<int> sortedUsedSites;
            std::vector<LeaveOneOutBound> leaveOneOut;
        };

        struct BaseT1Key
        {
            std::size_t stKey{0};
            std::int32_t spawnTurn{0};
            std::int32_t effDirectVehicles{0};
            bool hasCombatBoard{false};
            friend bool operator==(const BaseT1Key &, const BaseT1Key &) = default;
        };
        struct BaseT1KeyHash
        {
            std::size_t operator()(const BaseT1Key & k) const noexcept
            {
                std::size_t h = k.stKey * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.spawnTurn));
                prodHashCombine(h, static_cast<std::size_t>(k.effDirectVehicles));
                prodHashCombine(h, static_cast<std::size_t>(k.hasCombatBoard));
                return h;
            }
        };

        bool canDefenderCounter(std::int32_t fireDist, std::int32_t defMinR, std::int32_t defMaxR,
                                bool defCanCounterRanged) noexcept;

        struct SlotAssignmentScratch
        {
            std::vector<std::size_t> active;
            std::vector<std::size_t> cols;
            std::vector<std::pair<MilliFunds, std::size_t>> ranked;
            std::vector<MilliFunds> weights;
            std::vector<MilliFunds> fastTop;
            std::vector<std::uint32_t> colStamp;
            std::uint32_t colGen{0};
            std::vector<MilliFunds> u;
            std::vector<MilliFunds> v;
            std::vector<std::size_t> p;
            std::vector<std::size_t> way;
            std::vector<MilliFunds> minv;
            std::vector<std::uint8_t> used;
        };

        // Exact max-weight assignment of rowCount time slots to colCount distinct properties.
        MilliFunds exactSlotAssignmentUpperBound(std::size_t rowCount, std::size_t colCount,
                                                 std::span<const MilliFunds> rowMajorWeights,
                                                 SlotAssignmentScratch & scratch);
        MilliFunds exactSlotAssignmentUpperBound(std::size_t rowCount, std::size_t colCount,
                                                 std::span<const MilliFunds> rowMajorWeights);

        double inlineEnemyFirstStrikeNetThreatAtHp(
            const ProductionUnitTemplate & unit, const ProductionEnemyUnit & enemy,
            double ourCurHp, double remHp, double enemyStrikeDmg, double ourCounterDmg,
            std::int32_t fireDist, bool useAw4 = false,
            double defensePerStarPct = UNIFIED_PROD_DEFENSE_PER_STAR_PCT,
            bool hpDefenseReduction = true) noexcept;

        double inlineEnemyFirstStrikeNetThreat(
            const ProductionUnitTemplate & unit, const ProductionEnemyUnit & enemy,
            double remHp, double enemyStrikeDmg, double ourCounterDmg, std::int32_t fireDist,
            bool useAw4 = false, double defensePerStarPct = UNIFIED_PROD_DEFENSE_PER_STAR_PCT,
            bool hpDefenseReduction = true) noexcept;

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

    } // namespace ProdInternal

    using namespace ProdInternal;

    struct ProductionFerryWork
    {
        std::int64_t & used;
        std::int64_t limit;
        mutable bool exhausted{false};
        bool * collisionSink{nullptr};
        bool relaxPassengerCollisions{false};

        void noteCollision() const noexcept
        {
            if (collisionSink != nullptr)
                *collisionSink = true;
        }

        bool charge(std::int64_t cost = 1) const noexcept
        {
            if (cost > limit - used)
            {
                used = limit;
                exhausted = true;
                return false;
            }
            used += cost;
            return true;
        }
    };

    using ProductionFerryVisitor = std::function<bool(const ProductionFerryBoarding &)>;

    using ProductionFerryOfferVisitor = std::function<bool(const ProductionFerryBoarding &, MilliFunds)>;

    struct PaidFerryLegFilter
    {
        static constexpr std::ptrdiff_t INVALID_HULL = -1;
        static constexpr std::int32_t INVALID_TURN = -1;
        std::ptrdiff_t hull{INVALID_HULL};
        TilePoint embark{INVALID_TILE};
        TilePoint dock{INVALID_TILE};
        TilePoint landing{INVALID_TILE};
        std::int32_t boardTurn{INVALID_TURN};
        std::int32_t unloadTurn{INVALID_TURN};
        bool operator==(const PaidFerryLegFilter &) const = default;
    };

    struct ProductionFerryEnumeration
    {
        const ProductionFerryWork & work;
        const ProductionFerryOfferVisitor & visit;
        bool expandFootprints{true};
        bool compactHullOffers{false};
        MilliFunds minRequiredGain{0};
        const PaidFerryLegFilter * legFilter{nullptr};
    };

    // Optimistic dates ignore occupied transit and competing bookings. Keep
    // a preferred embark witness for the greedy seed, and keep all indexed stops for exact search.
    struct PaidFerryDockLabel
    {
        std::int32_t unloadLowerBound{UNIFIED_PROD_UNREACHABLE_TURNS};
        TilePoint embark{INVALID_TILE};
    };

    std::vector<PaidFerryDockLabel> buildOptimisticPaidFerryDockField(
        const MobilityCostGrid & grid, std::span<const std::pair<TilePoint, std::int32_t>> embarks,
        std::int32_t movePoints, std::int32_t horizon);

    bool paidFerryPassengerFuelIsAmple(const ProductionUnitTemplate & rider, std::int32_t horizon);
    std::int32_t paidFerryPassengerFuelAtUnload(const UnifiedProductionModel & model, int riderTemplate,
        const ProductionUnitTemplate & rider, const ProductionUnitTemplate & hull, TilePoint origin,
        std::int32_t firstTurn, const ProductionFerryBoarding & ride, const ProductionFerryWork * work);
    std::int32_t paidFerryPassengerFuelAfterMove(const ProductionModelInput & input, const ProductionUnitTemplate & rider,
        TilePoint from, std::int32_t fromTurn, bool afterMovement, std::int32_t fuel, TilePoint to, std::int32_t arrival,
        const ProductionFerryWork * work,
        std::optional<std::int32_t> clearSourceAfterTurn = std::nullopt);
    // One movement query can try several clearance days. Keep its last
    // complete opening frontier before clearance, at the same origin/target.
    struct PaidFerryArrivalPrefix
    {
        std::int32_t turn{0};
        std::vector<std::int32_t> openingFuel;
        std::vector<std::shared_ptr<const std::vector<std::int32_t>>> openingHistory;
    };
    struct PaidFerryArrivalWitnesses
    {
        std::span<std::vector<ProductionFerryMovementStop>> routes;
        std::optional<std::span<const ProductionFerryMovementStop>> required;
        bool exactClearance{false};
    };
    bool paidFerryPassengerFuelAtArrivals(const ProductionModelInput & input, const ProductionUnitTemplate & rider,
        TilePoint from, std::int32_t fromTurn, bool afterMovement, std::int32_t fuel, TilePoint to,
        std::int32_t firstArrival, std::span<std::int32_t> arrivals, const ProductionFerryWork * work,
        std::optional<std::int32_t> clearSourceAfterTurn, std::span<const std::uint8_t> acquiredService = {},
        std::span<const ProductionFerryBoarding> bookings = {}, bool ignoreFuel = false,
        PaidFerryArrivalPrefix * prefix = nullptr, PaidFerryArrivalWitnesses witnesses = {});
    struct PaidFerryArrivalLeg
    {
        const ProductionModelInput & input;
        const ProductionUnitTemplate & rider;
        TilePoint from;
        std::int32_t fromTurn;
        bool afterMovement;
        std::int32_t fuel;
        TilePoint to;
        std::int32_t arrival;
        const ProductionFerryWork * work;
        std::optional<std::int32_t> clearSourceAfterTurn;
        std::span<const std::uint8_t> acquiredService;
        std::span<const ProductionFerryBoarding> bookings;
        bool ignoreFuel;
    };
    using PaidFerryFootprintVisitor = std::function<bool(std::int32_t, std::span<const ProductionFerryMovementStop>)>;
    bool visitAlternatePaidFerryFootprints(const PaidFerryArrivalLeg & leg,
        std::span<const ProductionFerryMovementStop> approach, const PaidFerryFootprintVisitor & visit);
    bool paidFerryRouteCanMeetBookings(const UnifiedProductionModel & model, const ProductionUnitTemplate & rider,
        TilePoint from, std::int32_t firstMove, std::int32_t deadline,
        std::span<const ProductionFerryBoarding> bookings, const ProductionFerryWork * work);
    std::int32_t ferryLandingReleaseDeadline(const ProductionModelInput & input,
        std::span<const ProductionFerryBoarding> bookings, TilePoint landing, std::int32_t unload,
        std::int32_t release, const ProductionFerryWork * work);
    bool ferryPassengerOccupiesTile(const ProductionModelInput & input, std::span<const ProductionFerryBoarding> bookings,
        TilePoint tile,
        std::int32_t begin, std::int32_t end, const ProductionFerryWork * work);
    struct PaidFerryVacateEndpoint
    {
        std::size_t cell;
        std::int32_t fuel;
    };
    // Local to a single rider template and production input snapshot.
    using PaidFerryVacateCache = std::map<std::pair<std::size_t, std::int32_t>, std::vector<PaidFerryVacateEndpoint>>;
    bool visitPaidFerryPassengerVacateStops(const ProductionModelInput & input, const ProductionUnitTemplate & rider,
        TilePoint from, std::int32_t firstTurn, std::int32_t departureTurn, std::int32_t fuel, bool captured,
        std::span<const ProductionFerryBoarding> committed, const ProductionFerryWork * work,
        PaidFerryVacateCache & cache, TilePoint requiredStop, const std::function<bool(TilePoint)> & visit);
    struct PaidFerryCaptureFuel
    {
        bool captured{false};
        std::int32_t departure{-1};
    };
    PaidFerryCaptureFuel paidFerryPassengerFuelThroughCapture(const ProductionModelInput & input,
        const ProductionUnitTemplate & rider, const ProductionCapturableProperty & property, std::int32_t arrival,
        std::int32_t completion, std::int32_t available, const ProductionFerryWork * work);

    std::optional<ProductionFerryBoarding> findProductionFerryBoarding(
        const UnifiedProductionModel & model, const ProductionUnitTemplate & hull, TilePoint origin,
        std::int32_t firstActiveTurn, std::int32_t freeSeats, std::span<const ProductionFerryBoarding> committed,
        ProductionFerryBoarding route, std::int32_t firstBoard, std::int32_t unloadDeadline, std::int32_t sailTurns,
        bool captureOnLanding, bool refreshedPassenger = false,
        const ProductionFerryBoarding * requiredBoarding = nullptr,
        const ProductionFerryVisitor * visit = nullptr, const ProductionFerryWork * work = nullptr,
        int hullTemplate = -1);

    struct UnifiedProductionModel::FastCache
    {
        struct TomorrowArenaKey
        {
            std::int32_t startWave{1};
            MilliFunds tomorrowFunds{0};
            MilliFunds directCapital{0};
            std::int32_t directVehicles{0};
            std::int32_t combatCount{0};
            std::int32_t screenBodies{0};
            std::int32_t screenVehicles{0};
            std::int32_t indirectCount{0};
            std::int32_t capperCount{0};
            NavalState naval;
            bool projectedClaims{true};
            std::int32_t combatTransportSlots{0};
            std::int32_t boughtCombatTransportSlots{0};
            std::int32_t boughtCapperTransportSlots{0};
            std::int32_t boughtTotalCapperTransportSlots{0};
            DynamicBitMask boughtCombatTrSiteMask;
            DynamicBitMask supportReservationMask;
            DynamicBitMask capperFerrySeatState;
            DynamicBitMask absorbedE0StrikerMask;
            ArenaSpan sitesSpan;
            ArenaSpan qcovSpan;
            ArenaSpan claimsSpan;
            ArenaSpan stopSpan;
            ArenaSpan frontCapSpan;
        };

        struct TomorrowCacheKeyView
        {
            std::int32_t startWave{1};
            MilliFunds tomorrowFunds{0};
            MilliFunds directCapital{0};
            std::int32_t directVehicles{0};
            std::int32_t combatCount{0};
            std::int32_t screenBodies{0};
            std::int32_t screenVehicles{0};
            std::int32_t indirectCount{0};
            std::int32_t capperCount{0};
            NavalState naval;
            bool projectedClaims{true};
            std::int32_t combatTransportSlots{0};
            std::int32_t boughtCombatTransportSlots{0};
            std::int32_t boughtCapperTransportSlots{0};
            std::int32_t boughtTotalCapperTransportSlots{0};
            DynamicBitMaskView boughtCombatTrSiteMask;
            DynamicBitMaskView supportReservationMask;
            DynamicBitMaskView capperFerrySeatState;
            DynamicBitMaskView absorbedE0StrikerMask;
            std::span<const int> sites;
            std::span<const std::uint64_t> quantizedCoverage;
            std::span<const std::int32_t> claims;
            std::span<const std::int32_t> threatStopTurns;
            std::span<const MilliFunds> frontBoughtCap;
        };

        struct TomorrowCacheKeyHash
        {
            using is_transparent = void;
            const std::vector<int> * sitesArena{nullptr};
            const std::vector<std::uint64_t> * qcovArena{nullptr};
            const std::vector<std::int32_t> * claimsArena{nullptr};
            const std::vector<std::int32_t> * stopArena{nullptr};
            const std::vector<MilliFunds> * frontCapArena{nullptr};

            std::span<const int> sitesOf(const TomorrowArenaKey & k) const noexcept { return resolveArenaSpan(*sitesArena, k.sitesSpan); }
            std::span<const int> sitesOf(const TomorrowCacheKeyView & k) const noexcept { return k.sites; }
            std::span<const std::uint64_t> qcovOf(const TomorrowArenaKey & k) const noexcept { return resolveArenaSpan(*qcovArena, k.qcovSpan); }
            std::span<const std::uint64_t> qcovOf(const TomorrowCacheKeyView & k) const noexcept { return k.quantizedCoverage; }
            std::span<const std::int32_t> claimsOf(const TomorrowArenaKey & k) const noexcept { return resolveArenaSpan(*claimsArena, k.claimsSpan); }
            std::span<const std::int32_t> claimsOf(const TomorrowCacheKeyView & k) const noexcept { return k.claims; }
            std::span<const std::int32_t> stopOf(const TomorrowArenaKey & k) const noexcept { return resolveArenaSpan(*stopArena, k.stopSpan); }
            std::span<const std::int32_t> stopOf(const TomorrowCacheKeyView & k) const noexcept { return k.threatStopTurns; }
            std::span<const MilliFunds> frontCapOf(const TomorrowArenaKey & k) const noexcept { return resolveArenaSpan(*frontCapArena, k.frontCapSpan); }
            std::span<const MilliFunds> frontCapOf(const TomorrowCacheKeyView & k) const noexcept { return k.frontBoughtCap; }

            template <typename KeyT>
            std::size_t operator()(const KeyT & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.startWave) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.tomorrowFunds));
                prodHashCombine(h, static_cast<std::size_t>(k.directCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.directVehicles));
                prodHashCombine(h, static_cast<std::size_t>(k.combatCount));
                prodHashCombine(h, static_cast<std::size_t>(k.screenBodies));
                prodHashCombine(h, static_cast<std::size_t>(k.screenVehicles));
                prodHashCombine(h, static_cast<std::size_t>(k.indirectCount));
                prodHashCombine(h, static_cast<std::size_t>(k.capperCount));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.directCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.directCount));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.indirectCount));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.stealthCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.projectedClaims));
                prodHashCombine(h, static_cast<std::size_t>(k.combatTransportSlots));
                prodHashCombine(h, static_cast<std::size_t>(k.boughtCombatTransportSlots));
                prodHashCombine(h, static_cast<std::size_t>(k.boughtCapperTransportSlots));
                prodHashCombine(h, static_cast<std::size_t>(k.boughtTotalCapperTransportSlots));
                prodHashCombine(h, bitMaskHash(k.boughtCombatTrSiteMask));
                prodHashCombine(h, bitMaskHash(k.supportReservationMask));
                prodHashCombine(h, bitMaskHash(k.capperFerrySeatState));
                prodHashCombine(h, bitMaskHash(k.absorbedE0StrikerMask));
                for (const int s : sitesOf(k)) prodHashCombine(h, static_cast<std::size_t>(s));
                for (const std::uint64_t v : qcovOf(k)) prodHashCombine(h, static_cast<std::size_t>(v));
                for (const std::int32_t c : claimsOf(k)) prodHashCombine(h, static_cast<std::size_t>(c));
                for (const std::int32_t t : stopOf(k)) prodHashCombine(h, static_cast<std::size_t>(t));
                for (const MilliFunds fc : frontCapOf(k)) prodHashCombine(h, static_cast<std::size_t>(fc));
                return h;
            }
        };

        struct TomorrowCacheKeyEq
        {
            using is_transparent = void;
            const std::vector<int> * sitesArena{nullptr};
            const std::vector<std::uint64_t> * qcovArena{nullptr};
            const std::vector<std::int32_t> * claimsArena{nullptr};
            const std::vector<std::int32_t> * stopArena{nullptr};
            const std::vector<MilliFunds> * frontCapArena{nullptr};

            std::span<const int> sitesOf(const TomorrowArenaKey & k) const noexcept { return resolveArenaSpan(*sitesArena, k.sitesSpan); }
            std::span<const int> sitesOf(const TomorrowCacheKeyView & k) const noexcept { return k.sites; }
            std::span<const std::uint64_t> qcovOf(const TomorrowArenaKey & k) const noexcept { return resolveArenaSpan(*qcovArena, k.qcovSpan); }
            std::span<const std::uint64_t> qcovOf(const TomorrowCacheKeyView & k) const noexcept { return k.quantizedCoverage; }
            std::span<const std::int32_t> claimsOf(const TomorrowArenaKey & k) const noexcept { return resolveArenaSpan(*claimsArena, k.claimsSpan); }
            std::span<const std::int32_t> claimsOf(const TomorrowCacheKeyView & k) const noexcept { return k.claims; }
            std::span<const std::int32_t> stopOf(const TomorrowArenaKey & k) const noexcept { return resolveArenaSpan(*stopArena, k.stopSpan); }
            std::span<const std::int32_t> stopOf(const TomorrowCacheKeyView & k) const noexcept { return k.threatStopTurns; }
            std::span<const MilliFunds> frontCapOf(const TomorrowArenaKey & k) const noexcept { return resolveArenaSpan(*frontCapArena, k.frontCapSpan); }
            std::span<const MilliFunds> frontCapOf(const TomorrowCacheKeyView & k) const noexcept { return k.frontBoughtCap; }

            template <typename A, typename B>
            bool operator()(const A & a, const B & b) const noexcept
            {
                return a.startWave == b.startWave && a.tomorrowFunds == b.tomorrowFunds &&
                    a.directCapital == b.directCapital && a.directVehicles == b.directVehicles &&
                    a.combatCount == b.combatCount && a.screenBodies == b.screenBodies &&
                    a.screenVehicles == b.screenVehicles && a.indirectCount == b.indirectCount &&
                    a.capperCount == b.capperCount &&
                    a.naval == b.naval && a.projectedClaims == b.projectedClaims &&
                    a.combatTransportSlots == b.combatTransportSlots &&
                    a.boughtCombatTransportSlots == b.boughtCombatTransportSlots &&
                    a.boughtCapperTransportSlots == b.boughtCapperTransportSlots &&
                    a.boughtTotalCapperTransportSlots == b.boughtTotalCapperTransportSlots &&
                    bitMaskEqual(a.boughtCombatTrSiteMask, b.boughtCombatTrSiteMask) &&
                    bitMaskEqual(a.supportReservationMask, b.supportReservationMask) &&
                    bitMaskEqual(a.capperFerrySeatState, b.capperFerrySeatState) &&
                    bitMaskEqual(a.absorbedE0StrikerMask, b.absorbedE0StrikerMask) &&
                    spanEqual<int>(sitesOf(a), sitesOf(b)) &&
                    spanEqual<std::uint64_t>(qcovOf(a), qcovOf(b)) &&
                    spanEqual<std::int32_t>(claimsOf(a), claimsOf(b)) &&
                    spanEqual<std::int32_t>(stopOf(a), stopOf(b)) &&
                    spanEqual<MilliFunds>(frontCapOf(a), frontCapOf(b));
            }
        };

        struct CarryoverLpKey
        {
            std::int32_t nextWave{2};
            MilliFunds directCapital{0};
            std::int32_t directVehicles{0};
            std::int32_t combatCount{0};
            std::int32_t screenBodies{0};
            std::int32_t screenVehicles{0};
            std::int32_t indirectCount{0};
            std::int32_t capperCount{0};
            NavalState naval;
            bool projectedClaims{true};
            std::int32_t combatTransportSlots{0};
            std::int32_t boughtCombatTransportSlots{0};
            std::int32_t boughtCapperTransportSlots{0};
            std::int32_t boughtTotalCapperTransportSlots{0};
            DynamicBitMask boughtCombatTrSiteMask;
            DynamicBitMask supportReservationMask;
            DynamicBitMask capperFerrySeatState;
            DynamicBitMask absorbedE0StrikerMask;
            ArenaSpan sitesSpan;
            ArenaSpan covSpan;
            ArenaSpan claimsSpan;
            ArenaSpan stopSpan;
            ArenaSpan frontCapSpan;
        };

        struct CarryoverLpKeyView
        {
            std::int32_t nextWave{2};
            MilliFunds directCapital{0};
            std::int32_t directVehicles{0};
            std::int32_t combatCount{0};
            std::int32_t screenBodies{0};
            std::int32_t screenVehicles{0};
            std::int32_t indirectCount{0};
            std::int32_t capperCount{0};
            NavalState naval;
            bool projectedClaims{true};
            std::int32_t combatTransportSlots{0};
            std::int32_t boughtCombatTransportSlots{0};
            std::int32_t boughtCapperTransportSlots{0};
            std::int32_t boughtTotalCapperTransportSlots{0};
            DynamicBitMaskView boughtCombatTrSiteMask;
            DynamicBitMaskView supportReservationMask;
            DynamicBitMaskView capperFerrySeatState;
            DynamicBitMaskView absorbedE0StrikerMask;
            std::span<const int> sites;
            std::span<const std::uint64_t> coverageBits;
            std::span<const std::int32_t> claims;
            std::span<const std::int32_t> threatStopTurns;
            std::span<const MilliFunds> frontBoughtCap;
        };

        struct CarryoverLpKeyHash
        {
            using is_transparent = void;
            const std::vector<int> * sitesArena{nullptr};
            const std::vector<std::uint64_t> * covArena{nullptr};
            const std::vector<std::int32_t> * claimsArena{nullptr};
            const std::vector<std::int32_t> * stopArena{nullptr};
            const std::vector<MilliFunds> * frontCapArena{nullptr};

            std::span<const int> sitesOf(const CarryoverLpKey & k) const noexcept { return resolveArenaSpan(*sitesArena, k.sitesSpan); }
            std::span<const int> sitesOf(const CarryoverLpKeyView & k) const noexcept { return k.sites; }
            std::span<const std::uint64_t> covOf(const CarryoverLpKey & k) const noexcept { return resolveArenaSpan(*covArena, k.covSpan); }
            std::span<const std::uint64_t> covOf(const CarryoverLpKeyView & k) const noexcept { return k.coverageBits; }
            std::span<const std::int32_t> claimsOf(const CarryoverLpKey & k) const noexcept { return resolveArenaSpan(*claimsArena, k.claimsSpan); }
            std::span<const std::int32_t> claimsOf(const CarryoverLpKeyView & k) const noexcept { return k.claims; }
            std::span<const std::int32_t> stopOf(const CarryoverLpKey & k) const noexcept { return resolveArenaSpan(*stopArena, k.stopSpan); }
            std::span<const std::int32_t> stopOf(const CarryoverLpKeyView & k) const noexcept { return k.threatStopTurns; }
            std::span<const MilliFunds> frontCapOf(const CarryoverLpKey & k) const noexcept { return resolveArenaSpan(*frontCapArena, k.frontCapSpan); }
            std::span<const MilliFunds> frontCapOf(const CarryoverLpKeyView & k) const noexcept { return k.frontBoughtCap; }

            template <typename KeyT>
            std::size_t operator()(const KeyT & k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.nextWave) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.directCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.directVehicles));
                prodHashCombine(h, static_cast<std::size_t>(k.combatCount));
                prodHashCombine(h, static_cast<std::size_t>(k.screenBodies));
                prodHashCombine(h, static_cast<std::size_t>(k.screenVehicles));
                prodHashCombine(h, static_cast<std::size_t>(k.indirectCount));
                prodHashCombine(h, static_cast<std::size_t>(k.capperCount));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.directCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.directCount));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.indirectCount));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.stealthCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.projectedClaims));
                prodHashCombine(h, static_cast<std::size_t>(k.combatTransportSlots));
                prodHashCombine(h, static_cast<std::size_t>(k.boughtCombatTransportSlots));
                prodHashCombine(h, static_cast<std::size_t>(k.boughtCapperTransportSlots));
                prodHashCombine(h, static_cast<std::size_t>(k.boughtTotalCapperTransportSlots));
                prodHashCombine(h, bitMaskHash(k.boughtCombatTrSiteMask));
                prodHashCombine(h, bitMaskHash(k.supportReservationMask));
                prodHashCombine(h, bitMaskHash(k.capperFerrySeatState));
                prodHashCombine(h, bitMaskHash(k.absorbedE0StrikerMask));
                for (const int s : sitesOf(k)) prodHashCombine(h, static_cast<std::size_t>(s));
                for (const std::uint64_t b : covOf(k)) prodHashCombine(h, static_cast<std::size_t>(b));
                for (const std::int32_t c : claimsOf(k)) prodHashCombine(h, static_cast<std::size_t>(c));
                for (const std::int32_t t : stopOf(k)) prodHashCombine(h, static_cast<std::size_t>(t));
                for (const MilliFunds fc : frontCapOf(k)) prodHashCombine(h, static_cast<std::size_t>(fc));
                return h;
            }
        };

        struct CarryoverLpKeyEq
        {
            using is_transparent = void;
            const std::vector<int> * sitesArena{nullptr};
            const std::vector<std::uint64_t> * covArena{nullptr};
            const std::vector<std::int32_t> * claimsArena{nullptr};
            const std::vector<std::int32_t> * stopArena{nullptr};
            const std::vector<MilliFunds> * frontCapArena{nullptr};

            std::span<const int> sitesOf(const CarryoverLpKey & k) const noexcept { return resolveArenaSpan(*sitesArena, k.sitesSpan); }
            std::span<const int> sitesOf(const CarryoverLpKeyView & k) const noexcept { return k.sites; }
            std::span<const std::uint64_t> covOf(const CarryoverLpKey & k) const noexcept { return resolveArenaSpan(*covArena, k.covSpan); }
            std::span<const std::uint64_t> covOf(const CarryoverLpKeyView & k) const noexcept { return k.coverageBits; }
            std::span<const std::int32_t> claimsOf(const CarryoverLpKey & k) const noexcept { return resolveArenaSpan(*claimsArena, k.claimsSpan); }
            std::span<const std::int32_t> claimsOf(const CarryoverLpKeyView & k) const noexcept { return k.claims; }
            std::span<const std::int32_t> stopOf(const CarryoverLpKey & k) const noexcept { return resolveArenaSpan(*stopArena, k.stopSpan); }
            std::span<const std::int32_t> stopOf(const CarryoverLpKeyView & k) const noexcept { return k.threatStopTurns; }
            std::span<const MilliFunds> frontCapOf(const CarryoverLpKey & k) const noexcept { return resolveArenaSpan(*frontCapArena, k.frontCapSpan); }
            std::span<const MilliFunds> frontCapOf(const CarryoverLpKeyView & k) const noexcept { return k.frontBoughtCap; }

            template <typename A, typename B>
            bool operator()(const A & a, const B & b) const noexcept
            {
                return a.nextWave == b.nextWave &&
                    a.directCapital == b.directCapital && a.directVehicles == b.directVehicles &&
                    a.combatCount == b.combatCount && a.screenBodies == b.screenBodies &&
                    a.screenVehicles == b.screenVehicles && a.indirectCount == b.indirectCount &&
                    a.capperCount == b.capperCount &&
                    a.naval == b.naval && a.projectedClaims == b.projectedClaims &&
                    a.combatTransportSlots == b.combatTransportSlots &&
                    a.boughtCombatTransportSlots == b.boughtCombatTransportSlots &&
                    a.boughtCapperTransportSlots == b.boughtCapperTransportSlots &&
                    a.boughtTotalCapperTransportSlots == b.boughtTotalCapperTransportSlots &&
                    bitMaskEqual(a.boughtCombatTrSiteMask, b.boughtCombatTrSiteMask) &&
                    bitMaskEqual(a.supportReservationMask, b.supportReservationMask) &&
                    bitMaskEqual(a.capperFerrySeatState, b.capperFerrySeatState) &&
                    bitMaskEqual(a.absorbedE0StrikerMask, b.absorbedE0StrikerMask) &&
                    spanEqual<int>(sitesOf(a), sitesOf(b)) &&
                    spanEqual<std::uint64_t>(covOf(a), covOf(b)) &&
                    spanEqual<std::int32_t>(claimsOf(a), claimsOf(b)) &&
                    spanEqual<std::int32_t>(stopOf(a), stopOf(b)) &&
                    spanEqual<MilliFunds>(frontCapOf(a), frontCapOf(b));
            }
        };

        struct CarryoverLpSiteHullItem
        {
            int tmplIdx{-1};
            MilliFunds cost{0};
            MilliFunds util{0};
        };

        struct CarryoverLpEndpoint
        {
            MilliFunds nominalCost;
            GreedyTurnOutcome outcome;
        };

        struct CarryRootQuotes
        {
            std::vector<int> sites;
            GreedyTurnOutcome base;
            std::vector<std::vector<CachedTemplateScore>> scores;
            std::vector<std::vector<CarryoverLpSiteHullItem>> hulls;
            std::shared_ptr<const std::vector<std::vector<std::pair<MilliFunds, std::size_t>>>> priceOrder;
        };

        struct CarryCoverageReads
        {
            std::int32_t wave{0};
            std::vector<int> sites;
            DynamicBitMask observed;
            bool observesAll{};
        };

        struct CarryoverLpCurve
        {
            std::vector<MilliFunds> prices;
            std::shared_ptr<std::vector<CarryoverLpEndpoint>> bestEndpoints;
            std::optional<std::size_t> pendingRepriceSite;
            MilliFunds solvedUpTo{0};
            bool exhausted{false};
            std::vector<int> curTmpl;
            std::vector<MilliFunds> curCost;
            std::vector<MilliFunds> curUtil;
            std::vector<std::vector<CarryoverLpSiteHullItem>> siteHulls;
            std::vector<std::size_t> siteHullPos;
            int activeSiteCount{0};
            MilliFunds spent{0};

            std::span<const CarryoverLpEndpoint> endpoints() const noexcept
            {
                if (!bestEndpoints)
                    return {};
                return *bestEndpoints;
            }

            std::vector<CarryoverLpEndpoint> & ensureEndpoints()
            {
                if (!bestEndpoints)
                    bestEndpoints = std::make_shared<std::vector<CarryoverLpEndpoint>>();
                return *bestEndpoints;
            }
        };

        struct FactoryCounterEntry
        {
            std::int32_t sReachTurns{0};
            bool skippedWhenScreened{false};
            double rawExcess{0.0};
            std::int32_t counterArriveTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
            double strikeHitHp{0.0};
            int enemySiteIdx{-1};
            int counterTmplIdx{-1};
        };

        struct IndirectZoneEntry
        {
            TilePoint targetTile{INVALID_TILE};
            MilliFunds ownLoss{0};
            MilliFunds neutralIncome{0};
            std::int32_t capTurns{1};
            std::int32_t bestTurnsScreened{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::int32_t bestTurnsUnscreened{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::vector<std::size_t> occupyingEnemies;
            std::int32_t propIdx{-1};
            std::vector<std::size_t> threateningEnemies;
        };

        struct HardCounterAtSqEntry
        {
            int ej{0};
            double rawHit{0.0};
            std::int32_t attackTurns{0};
            bool isDirect{true};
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
            bool offLandmass{false};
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

        struct StrandedCombatUnlock
        {
            std::size_t passenger{};
            MilliFunds stake{};
            std::int32_t arrive{UNIFIED_PROD_UNREACHABLE_TURNS};
        };

        struct TransportSiteData
        {
            std::int32_t compatibleLiveCappers{0};
            std::vector<std::size_t> compatibleLiveCapperIndices;
            std::int32_t liveCompatibleTransportSlots{0};
            // A bought source marker precedes the concrete seat bits for this site and template.
            std::ptrdiff_t boughtCapperSourceBit{-1};
            int boughtCapperSeatCount{0};
            std::int32_t liveCombatTransportCount{0};
            std::int32_t liveCombatTransportSlots{0};
            MilliFunds repCapperCost{0};
            bool hasOwnCapperFactory{false};
            std::vector<TransportFerryLeg> capperLegs;
            std::vector<TransportCombatFerryLeg> liveCombatLegs;
            std::vector<TransportCombatFerryLeg> factoryCombatLegs;
            std::vector<std::size_t> combatCovEnemies;
            std::vector<std::size_t> relevantClaimProps;
            DynamicBitMask combatCovMask;
            std::vector<StrandedCombatUnlock> combatUnlockEntries;
            MilliFunds maxInterceptLoss{0};
        };

        struct WaitingTransportBoardingLeg
        {
            std::int32_t propIdx{-1};
            std::int32_t arriveTurns{UNIFIED_PROD_UNREACHABLE_TURNS};
            int capperGridId{-1};
            std::int32_t capperMove{1};
            std::ptrdiff_t slotStart{0};
            int slotCount{0};
            int hullTemplate{-1};
            TilePoint hullOrigin{INVALID_TILE};
            TilePoint embark{INVALID_TILE};
            TilePoint dock{INVALID_TILE};
            std::size_t paidEmbarksRow{std::numeric_limits<std::size_t>::max()};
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
            DynamicBitMask reservedPassengers;
            int usedCapperSeats{};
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

        struct Target1CounterEntry
        {
            std::uint16_t metaCounterIdx{0};
            std::int32_t tEng{UNIFIED_PROD_UNREACHABLE_TURNS};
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
            std::uint32_t counterOff{0};
            std::uint32_t counterLen{0};
            DynamicBitMask firstTargetCounterMask;
            bool fasterFleeingFlank{false};
            bool openFieldMobile{false};
            bool fasterFleeingEnemy{false};
            bool firstTargetIndirectRetaliates{false};
            bool escapableOffshoreNaval{false};
        };

        struct SiteTmplCombatMeta
        {
            std::vector<TargetableEnemyEntry> targetableEnemies;
            std::vector<Target1AmbushEntry> firstTargetAmbushPool;
            std::vector<Target1CounterEntry> firstTargetCounterPool;
            std::vector<CounterEnemyEntry> counterEnemies;
            std::vector<std::size_t> covRelevantEnemies;
            std::vector<std::size_t> stopRelevantEnemies;
            DynamicBitMask covRelevantMask;
            std::int32_t maxFrontSlots{1};
            bool maroonedGroundLandmass{false};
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
            std::vector<std::int32_t> counterIdxToDynPos;
            std::vector<double> baseCounterThreat;
            bool ready{false};
        };

        struct BaseT1Entry
        {
            int ei{0};
            std::uint16_t origIdx{0};
            double rate{0.0};
            double gain{0.0};
            double denialGain{0.0};
            double afterHp{0.0};
            double claimedFrac{0.0};
            std::int32_t endTurn{0};
            std::int32_t fireTurn{UNIFIED_PROD_UNREACHABLE_TURNS};
            std::int32_t ammoSpent{0};
            TilePoint engageSq{INVALID_TILE};
            bool openFieldMobile{false};
            SmallClaimedCoverage relief;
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
            std::int32_t spawnTurn{0};
            bool trySeeds{true};
            bool projectActiveClaims{true};
            bool exactIfSmall{false};
            DynamicBitMask usedMask;
            MilliFunds remainingFunds{0};
            MilliFunds directCapital{0};
            std::int32_t directVehicles{0};
            std::int32_t combatFlag{0};
            std::int32_t screenBodies{0};
            std::int32_t screenVehicles{0};
            std::int32_t indirectCount{0};
            std::int32_t capperCount{0};
            NavalState naval;
            std::int32_t combatTransportSlots{0};
            std::int32_t boughtCombatTransportSlots{0};
            std::int32_t boughtCapperTransportSlots{0};
            std::int32_t boughtTotalCapperTransportSlots{0};
            DynamicBitMask boughtCombatTrSiteMask;
            DynamicBitMask supportReservationMask;
            DynamicBitMask capperFerrySeatState;
            DynamicBitMask absorbedE0StrikerMask;
            ArenaSpan sitesSpan;
            ArenaSpan covSpan;
            ArenaSpan claimsSpan;
            ArenaSpan stopSpan;
            ArenaSpan frontCapSpan;
            std::vector<ProductionFerryBoarding> ferryBoardings;
        };
        struct GreedyMemoKeyView
        {
            std::int32_t spawnTurn{0};
            bool trySeeds{true};
            bool projectActiveClaims{true};
            bool exactIfSmall{false};
            DynamicBitMaskView usedMask;
            MilliFunds remainingFunds{0};
            MilliFunds directCapital{0};
            std::int32_t directVehicles{0};
            std::int32_t combatFlag{0};
            std::int32_t screenBodies{0};
            std::int32_t screenVehicles{0};
            std::int32_t indirectCount{0};
            std::int32_t capperCount{0};
            NavalState naval;
            std::int32_t combatTransportSlots{0};
            std::int32_t boughtCombatTransportSlots{0};
            std::int32_t boughtCapperTransportSlots{0};
            std::int32_t boughtTotalCapperTransportSlots{0};
            DynamicBitMaskView boughtCombatTrSiteMask;
            DynamicBitMaskView supportReservationMask;
            DynamicBitMaskView capperFerrySeatState;
            DynamicBitMaskView absorbedE0StrikerMask;
            std::span<const int> sites;
            std::span<const std::uint64_t> covBits;
            std::span<const std::int32_t> claims;
            std::span<const std::int32_t> stopTurns;
            std::span<const MilliFunds> frontBoughtCap;
            std::span<const ProductionFerryBoarding> ferryBoardings;
        };
        struct GreedyMemoKeyHash
        {
            using is_transparent = void;
            const std::vector<int> * sitesArena{nullptr};
            const std::vector<std::uint64_t> * covArena{nullptr};
            const std::vector<std::int32_t> * claimsArena{nullptr};
            const std::vector<std::int32_t> * stopArena{nullptr};
            const std::vector<MilliFunds> * frontCapArena{nullptr};

            std::span<const int> sitesOf(const GreedyMemoArenaKey & k) const noexcept { return resolveArenaSpan(*sitesArena, k.sitesSpan); }
            std::span<const int> sitesOf(const GreedyMemoKeyView & k) const noexcept { return k.sites; }
            std::span<const std::uint64_t> covOf(const GreedyMemoArenaKey & k) const noexcept { return resolveArenaSpan(*covArena, k.covSpan); }
            std::span<const std::uint64_t> covOf(const GreedyMemoKeyView & k) const noexcept { return k.covBits; }
            std::span<const std::int32_t> claimsOf(const GreedyMemoArenaKey & k) const noexcept { return resolveArenaSpan(*claimsArena, k.claimsSpan); }
            std::span<const std::int32_t> claimsOf(const GreedyMemoKeyView & k) const noexcept { return k.claims; }
            std::span<const std::int32_t> stopOf(const GreedyMemoArenaKey & k) const noexcept { return resolveArenaSpan(*stopArena, k.stopSpan); }
            std::span<const std::int32_t> stopOf(const GreedyMemoKeyView & k) const noexcept { return k.stopTurns; }
            std::span<const MilliFunds> frontCapOf(const GreedyMemoArenaKey & k) const noexcept { return resolveArenaSpan(*frontCapArena, k.frontCapSpan); }
            std::span<const MilliFunds> frontCapOf(const GreedyMemoKeyView & k) const noexcept { return k.frontBoughtCap; }

            template <typename KeyT>
            std::size_t operator()(const KeyT & k) const noexcept
            {
                std::size_t h = bitMaskHash(k.usedMask) * PROD_HASH_MIX;
                prodHashCombine(h, static_cast<std::size_t>(k.spawnTurn));
                const std::size_t memoFlags =
                    static_cast<std::size_t>(k.trySeeds) |
                    (static_cast<std::size_t>(k.projectActiveClaims) << 1U) |
                    (static_cast<std::size_t>(k.exactIfSmall) << 2U);
                prodHashCombine(h, memoFlags);
                prodHashCombine(h, static_cast<std::size_t>(k.remainingFunds));
                prodHashCombine(h, static_cast<std::size_t>(k.directCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.directVehicles));
                prodHashCombine(h, static_cast<std::size_t>(k.combatFlag));
                prodHashCombine(h, static_cast<std::size_t>(k.screenBodies));
                prodHashCombine(h, static_cast<std::size_t>(k.screenVehicles));
                prodHashCombine(h, static_cast<std::size_t>(k.indirectCount));
                prodHashCombine(h, static_cast<std::size_t>(k.capperCount));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.directCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.directCount));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.indirectCount));
                prodHashCombine(h, static_cast<std::size_t>(k.naval.stealthCapital));
                prodHashCombine(h, static_cast<std::size_t>(k.combatTransportSlots));
                prodHashCombine(h, static_cast<std::size_t>(k.boughtCombatTransportSlots));
                prodHashCombine(h, static_cast<std::size_t>(k.boughtCapperTransportSlots));
                prodHashCombine(h, static_cast<std::size_t>(k.boughtTotalCapperTransportSlots));
                prodHashCombine(h, bitMaskHash(k.boughtCombatTrSiteMask));
                prodHashCombine(h, bitMaskHash(k.supportReservationMask));
                prodHashCombine(h, bitMaskHash(k.capperFerrySeatState));
                prodHashCombine(h, hashFerryBoardings(k.ferryBoardings));
                prodHashCombine(h, bitMaskHash(k.absorbedE0StrikerMask));
                for (const int s : sitesOf(k)) prodHashCombine(h, static_cast<std::size_t>(s));
                for (const std::uint64_t b : covOf(k)) prodHashCombine(h, static_cast<std::size_t>(b));
                for (const std::int32_t c : claimsOf(k)) prodHashCombine(h, static_cast<std::size_t>(c));
                for (const std::int32_t t : stopOf(k)) prodHashCombine(h, static_cast<std::size_t>(t));
                for (const MilliFunds fc : frontCapOf(k)) prodHashCombine(h, static_cast<std::size_t>(fc));
                return h;
            }
        };
        struct GreedyMemoKeyEq
        {
            using is_transparent = void;
            const std::vector<int> * sitesArena{nullptr};
            const std::vector<std::uint64_t> * covArena{nullptr};
            const std::vector<std::int32_t> * claimsArena{nullptr};
            const std::vector<std::int32_t> * stopArena{nullptr};
            const std::vector<MilliFunds> * frontCapArena{nullptr};

            std::span<const int> sitesOf(const GreedyMemoArenaKey & k) const noexcept { return resolveArenaSpan(*sitesArena, k.sitesSpan); }
            std::span<const int> sitesOf(const GreedyMemoKeyView & k) const noexcept { return k.sites; }
            std::span<const std::uint64_t> covOf(const GreedyMemoArenaKey & k) const noexcept { return resolveArenaSpan(*covArena, k.covSpan); }
            std::span<const std::uint64_t> covOf(const GreedyMemoKeyView & k) const noexcept { return k.covBits; }
            std::span<const std::int32_t> claimsOf(const GreedyMemoArenaKey & k) const noexcept { return resolveArenaSpan(*claimsArena, k.claimsSpan); }
            std::span<const std::int32_t> claimsOf(const GreedyMemoKeyView & k) const noexcept { return k.claims; }
            std::span<const std::int32_t> stopOf(const GreedyMemoArenaKey & k) const noexcept { return resolveArenaSpan(*stopArena, k.stopSpan); }
            std::span<const std::int32_t> stopOf(const GreedyMemoKeyView & k) const noexcept { return k.stopTurns; }
            std::span<const MilliFunds> frontCapOf(const GreedyMemoArenaKey & k) const noexcept { return resolveArenaSpan(*frontCapArena, k.frontCapSpan); }
            std::span<const MilliFunds> frontCapOf(const GreedyMemoKeyView & k) const noexcept { return k.frontBoughtCap; }

            template <typename A, typename B>
            bool operator()(const A & a, const B & b) const noexcept
            {
                return a.spawnTurn == b.spawnTurn && a.trySeeds == b.trySeeds &&
                    a.projectActiveClaims == b.projectActiveClaims && a.exactIfSmall == b.exactIfSmall &&
                    bitMaskEqual(a.usedMask, b.usedMask) && a.remainingFunds == b.remainingFunds &&
                    a.directCapital == b.directCapital && a.directVehicles == b.directVehicles &&
                    a.combatFlag == b.combatFlag && a.screenBodies == b.screenBodies &&
                    a.screenVehicles == b.screenVehicles && a.indirectCount == b.indirectCount &&
                    a.capperCount == b.capperCount &&
                    a.naval == b.naval && a.combatTransportSlots == b.combatTransportSlots &&
                    a.boughtCombatTransportSlots == b.boughtCombatTransportSlots &&
                    a.boughtCapperTransportSlots == b.boughtCapperTransportSlots &&
                    a.boughtTotalCapperTransportSlots == b.boughtTotalCapperTransportSlots &&
                    bitMaskEqual(a.boughtCombatTrSiteMask, b.boughtCombatTrSiteMask) &&
                    bitMaskEqual(a.supportReservationMask, b.supportReservationMask) &&
                    bitMaskEqual(a.capperFerrySeatState, b.capperFerrySeatState) &&
                    std::ranges::equal(a.ferryBoardings, b.ferryBoardings) &&
                    bitMaskEqual(a.absorbedE0StrikerMask, b.absorbedE0StrikerMask) &&
                    spanEqual<int>(sitesOf(a), sitesOf(b)) &&
                    spanEqual<std::uint64_t>(covOf(a), covOf(b)) &&
                    spanEqual<std::int32_t>(claimsOf(a), claimsOf(b)) &&
                    spanEqual<std::int32_t>(stopOf(a), stopOf(b)) &&
                    spanEqual<MilliFunds>(frontCapOf(a), frontCapOf(b));
            }
        };
        struct GreedyMemoVal
        {
            MilliFunds deltaUtility{0};
            MilliFunds carryTail{0};
            GreedyTurnOutcome finalOutcome;
            std::vector<int> choices;
        };

        // Shared across cloneForNextWave in O(1) (immutable geometry, combat metadata, and lazy static caches).
        struct StaticCache
        {
            struct ScopedFreeze
            {
                StaticCache * target{nullptr};
                bool prev{false};
                explicit ScopedFreeze(StaticCache * s) noexcept : target(s), prev(s ? s->frozen : false)
                {
                    if (target)
                        target->frozen = true;
                }
                ~ScopedFreeze() noexcept
                {
                    if (target)
                        target->frozen = prev;
                }
            };

            bool frozen{false};
            std::vector<std::vector<std::vector<std::int32_t>>> siteForwardByGrid;
            std::vector<std::vector<std::vector<std::int32_t>>> siteToPropByGrid;
            std::vector<std::vector<std::vector<std::int32_t>>> propToPropByGrid;
            std::vector<std::vector<std::int32_t>> enemyAttackTurnsGrid;
            std::vector<std::uint8_t> siteTmplPrecomputed;
            std::vector<std::uint8_t> siteTmplHasReachableCapProp;
            std::vector<std::int32_t> siteToEnemyMoveTurns;
            std::vector<TilePoint> siteToEnemyBestSq;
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
            std::unordered_map<ProdTileKey, std::vector<std::int32_t>, ProdTileKeyHash> tileForwardCost;
            std::unordered_map<TurnSteppedKey, std::vector<std::int32_t>, TurnSteppedKeyHash> turnSteppedTurns;
            std::unordered_map<Target2MoveKey, std::vector<std::pair<std::int32_t, TilePoint>>, Target2MoveKeyHash> target2MoveCache;
            std::unordered_map<HardCounterSqKey, std::vector<HardCounterAtSqEntry>, HardCounterSqKeyHash> hardCounterAtSqCache;
            std::unordered_map<FactoryArriveKey, std::int32_t, FactoryArriveKeyHash> factoryArriveCache;
            std::vector<std::vector<std::vector<std::pair<TilePoint, std::int32_t>>>> propDropsByTrTmpl;
            std::vector<int> bestCapTiByTrTmpl;
        };

        struct EnemySurplusTable
        {
            std::shared_ptr<const UnifiedProductionModel> mirroredModel;
            std::vector<std::pair<std::int32_t, std::shared_ptr<const UnifiedProductionModel>>> enemyModelsByOwner;
            std::vector<MilliFunds> surplusByIdx;
            std::vector<MilliFunds> oneTimeByIdx;
            std::vector<MilliFunds> ownLossByIdx;
            std::vector<MilliFunds> ownLossOneTimeByIdx;
        };

        struct DynamicSnapshot
        {
            bool transportTablesReady{false};
            std::vector<MilliFunds> siteCaptureSurplusByIdx;
            std::vector<MilliFunds> siteCaptureOneTimeSurplusByIdx;
            std::vector<MilliFunds> ownSiteLossSurplusByIdx;
            std::vector<MilliFunds> ownSiteLossOneTimeSurplusByIdx;
            mutable std::shared_ptr<std::mutex> enemySurplusMutex{std::make_shared<std::mutex>()};
            mutable std::shared_ptr<const EnemySurplusTable> enemySurplusSnap;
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
            std::vector<std::size_t> capperDoomEnemyList;
            DynamicBitMask capperDoomEnemyMask;
            std::vector<std::int32_t> minCapperFerryArrive;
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
            DynamicBitMask frontHasOvermatchMask;
            std::size_t frontCompCount{0};
            std::vector<std::int32_t> liveGroundAheadByTmpl;
            MilliFunds maxLiveFriendlyDirectCost{0};
            MilliFunds maxLiveFriendlyIndirectCost{0};
            std::array<std::vector<std::vector<ScreenThreatStep>>, 2> screenThreatByEnemy;
            std::vector<std::vector<IndirectZoneEntry>> indirectZoneTargets;
            std::vector<TransportSiteData> transportBySiteTmpl;
            std::vector<std::int32_t> liveTransportClaimTurns;
            std::vector<std::vector<WaitingTransportBoardingLeg>> waitingTransportBySiteCapTmpl;
            std::vector<std::vector<WaitingTransportBoardingLeg>> boughtTransportBySiteCapTmpl;
            // Sorted by earliest activation or walk duration. These rows retain spatial alternatives.
            using FerryStopRow = std::vector<std::pair<TilePoint, std::int32_t>>;
            std::vector<FerryStopRow> paidFerryEmbarks;
            std::map<std::tuple<std::size_t, int, std::int32_t>, std::vector<FerryStopRow>> paidFerryDocks;
            std::vector<std::vector<WaitingTransportCombatLeg>> waitingTransportCombatBySiteTmpl;
            std::vector<std::vector<WaitingTransportCombatLeg>> boughtTransportCombatBySiteTmpl;
            std::vector<DynamicBitMask> boardCombatCovMask;
            std::vector<std::vector<std::size_t>> boardCombatAllCovEnemies;
            std::vector<std::vector<std::uint16_t>> boardCombatAllStopEnemies;
            std::int32_t totalWaitingLiveTransportSlots{0};
            std::int32_t totalWaitingLiveCombatTransportSlots{0};
            std::int32_t totalLiveIdleCombatTransportCount{0};
            std::int32_t propStreamHorizon{0};
            std::vector<MilliFunds> propStreamByTurn;
            std::vector<std::int32_t> siteMinCaptureArrival;
            std::vector<double> baseEnemyCoverage;
            std::vector<std::uint64_t> baseEnemyCoverageBits;
            std::vector<DynSiteTmplCombat> dynSiteTmplCombat;
            std::array<std::vector<std::size_t>, PROD_WAVE_BUCKETS> ownCovRelevantEnemiesByWave;
            std::array<std::vector<std::size_t>, PROD_WAVE_BUCKETS> ownStopRelevantEnemiesByWave;
        };

        struct SiteTemplatePrice
        {
            MilliFunds today{0};
            MilliFunds future{0};
        };
        struct SitePriceRow
        {
            std::vector<SiteTemplatePrice> overrides;
            MilliFunds maxFutureBuildCost{0};
        };
        using SitePriceIndex = std::vector<SitePriceRow>;
        static std::shared_ptr<const SitePriceIndex> buildSitePriceIndex(const ProductionModelInput & input);
        std::shared_ptr<const SitePriceIndex> sitePrices;

        std::shared_ptr<StaticCache> sc{std::make_shared<StaticCache>()};
        std::shared_ptr<const DynamicSnapshot> dynSnap{std::make_shared<const DynamicSnapshot>()};
        std::shared_ptr<DynamicSnapshot> mutableDynSnap;
        std::size_t siteCount{0};
        std::size_t tmplCount{0};
        std::size_t enemyCount{0};
        std::int32_t ownSiteCount{0};
        bool hasOwnNavalSite{false};
        bool hasAnyStealthTemplate{false};
        bool anyTransportTemplate{false};
        bool anyCombatTransportTemplate{false};
        bool anyOwnCapperFactory{false};
        std::int32_t bestOwnCapperRate{static_cast<std::int32_t>(UNIFIED_PROD_FULL_HP)};
        std::vector<std::uint8_t> tmplCarriesCombat;
        std::vector<std::uint8_t> tmplCanDeterEnemySite;
        MilliFunds maxOwnBuildableCost{0};
        MilliFunds liveDirectEnemyCap{0};
        MilliFunds minGroundScreenCost{0};
        MilliFunds minGroundIndirectCost{0};
        MilliFunds liveNavalDirectEnemyCap{0};
        MilliFunds minNavalScreenCost{0};
        MilliFunds minNavalIndirectCost{0};
        std::int32_t groundDirectEnemyCount{0};
        MilliFunds groundSimulEnemyDirectCap{0};
        std::int32_t navalDirectEnemyCount{0};
        MilliFunds navalSimulEnemyDirectCap{0};
        std::vector<std::uint8_t> enemyDefendsProp;
        std::vector<std::vector<std::size_t>> enemyContestingNeutralPropEnemies;
        std::vector<std::size_t> neutralContestEnemyList;
        DynamicBitMask neutralContestEnemyMask;
        std::vector<int> activeCapperProps;
        std::vector<int> futureMemoClaimProps;
        std::vector<std::int32_t> indirectZoneMinMoveByProp;
        static std::vector<int> buildFutureMemoClaimProps(
            std::span<const int> activeCapperProps, std::span<const ProductionCapturableProperty> properties,
            std::span<const std::int32_t> indirectZoneMinMoveByProp);
        std::vector<MilliFunds> siteMinDirectVehicleCost;
        std::vector<MilliFunds> siteMinBuildableCost;
        std::vector<MilliFunds> siteMaxBuildableCost;
        std::vector<std::uint8_t> siteHasE0PadEvent;
        std::vector<std::vector<std::size_t>> siteE0Strikers;
        std::vector<std::vector<std::size_t>> siteE0Cappers;
        std::vector<std::vector<std::size_t>> siteE1Cappers;
        std::vector<std::uint8_t> siteBuildsOnlyAir;
        std::vector<std::int32_t> siteMinArrival;
        std::vector<MilliFunds> sortedDirectEnemyCaps;
        std::vector<MilliFunds> sortedNavalDirectEnemyCaps;
        std::vector<std::int32_t> groundEnemyStrikersByTmpl;
        std::vector<std::size_t> liveGroundMobileEnemies;
        DynamicBitMask liveGroundMobileMask;
        std::vector<std::int32_t> enemyCorridorWidthByEnemy;
        std::vector<std::vector<IndirectZoneEntry>> baseIndirectZoneTargets;
        std::vector<TransportSiteData> baseTransportBySiteTmpl;
        std::vector<std::int32_t> liveCapperWalkFloor;
        std::vector<std::int32_t> ownSiteCapperWalkFloorBase;
        std::vector<std::uint64_t> scratchTransportCovBits;
        std::vector<std::int32_t> scratchTransportClaims;
        std::vector<int> tileToProp;
        std::vector<int> tileToNonOwnSite;
        std::vector<int> tileToOwnSite;
        std::vector<std::uint64_t> scratchCoverageBits;
        std::vector<std::int32_t> scratchStopTurns;
        std::vector<std::uint64_t> scratchQuantizedCov;
        struct CapperClaimRule
        {
            std::size_t property;
            std::int32_t cutoff;
        };
        std::map<std::pair<std::size_t, std::int32_t>, std::vector<CapperClaimRule>> walkingCapperClaimRules;
        std::vector<std::int32_t> scratchCapClaims;
        std::vector<std::int32_t> scratchWaveClaims;
        std::vector<std::uint8_t> scratchEngaged;
        std::vector<std::size_t> scratchE0Strikers;
        std::vector<std::int32_t> scratchDatedClaims;
        std::vector<double> scratchDatedCoverage;
        std::vector<std::int32_t> scratchDatedStops;
        std::vector<GreedyTurnOutcome> scratchCarryPrefix;
        GreedyTurnOutcome scratchCarryReplay;
        std::vector<std::vector<CachedTemplateScore>> scratchCarrySlots;
        std::vector<std::uint8_t> scratchCarryHasPrevBase;
        std::vector<std::uint8_t> scratchCarryPrevWasCur;
        std::vector<GreedyTurnOutcome> scratchCarryPrevBase;
        GreedyTurnOutcome scratchCarryPrevCurState;
        std::vector<MilliFunds> scratchCarryTmplUtil;
        std::vector<std::uint8_t> scratchCarryCacheValid;
        std::unordered_map<BaseT1Key, std::vector<BaseT1Entry>, BaseT1KeyHash> baseT1Cache;
        std::vector<std::uint64_t> combatCovArena;
        std::vector<std::int32_t> combatStopArena;
        std::vector<ClaimedEnemyCoverage> combatClaimedArena;
        std::vector<std::uint32_t> combatHashes;
        std::vector<FlatCombatEntry> combatEntries;
        std::size_t combatEntryCount{0};
        bool skipClaimedCopy{false};
        std::vector<int> greedyMemoSiteArena;
        std::vector<std::uint64_t> greedyMemoCovArena;
        std::vector<std::int32_t> greedyMemoClaimsArena;
        std::vector<std::int32_t> greedyMemoStopArena;
        std::vector<MilliFunds> greedyMemoFrontCapArena;
        std::vector<std::int32_t> capperClaimsArena;
        std::vector<int> tomorrowSiteArena;
        std::vector<std::uint64_t> tomorrowQcovArena;
        std::vector<std::int32_t> tomorrowClaimsArena;
        std::vector<std::int32_t> tomorrowStopArena;
        std::vector<MilliFunds> tomorrowFrontCapArena;
        std::vector<int> subCacheSiteArena;
        std::vector<std::uint64_t> subCacheQcovArena;
        std::vector<std::int32_t> subCacheClaimsArena;
        std::vector<std::int32_t> subCacheStopArena;
        std::vector<MilliFunds> subCacheFrontCapArena;
        std::vector<int> carrySiteArena;
        std::vector<std::uint64_t> carryCovArena;
        std::vector<std::int32_t> carryClaimsArena;
        std::vector<std::int32_t> carryStopArena;
        std::vector<MilliFunds> carryFrontCapArena;
        std::vector<std::uint64_t> screenCovArena;
        std::vector<std::uint64_t> scratchScreenCovBits;
        std::vector<MilliFunds> scratchScreenSurpluses;
        std::unordered_map<GreedyMemoArenaKey, GreedyMemoVal, GreedyMemoKeyHash, GreedyMemoKeyEq> greedyMemo;
        struct TomorrowCashInterval
        {
            MilliFunds value{};
            MilliFunds minFunds{};
            MilliFunds maxFunds{};
        };
        struct TomorrowValue
        {
            MilliFunds value{};
            MilliFunds minFunds{};
            MilliFunds maxFunds{std::numeric_limits<MilliFunds>::max()};
            std::vector<TomorrowCashInterval> extra;

            bool includes(MilliFunds funds) const noexcept
            {
                return find(funds).has_value();
            }

            std::optional<TomorrowCashInterval> find(MilliFunds funds) const noexcept
            {
                if (minFunds <= funds && funds <= maxFunds)
                    return TomorrowCashInterval{value, minFunds, maxFunds};
                for (const auto & iv : extra)
                {
                    if (iv.minFunds <= funds && funds <= iv.maxFunds)
                        return iv;
                }
                return std::nullopt;
            }
        };
        struct StateBoundEntry
        {
            std::vector<ProdInternal::LpSlopeSeg> wave0SuffixHull;
            std::vector<ProdInternal::LpSlopeSeg> wave1Hull;
            std::vector<ProdInternal::LpSlopeSeg> jointW1CarryHull;
            std::vector<ProdInternal::LpSlopeSeg> carryAboveOrdMergedHull;
            std::vector<ProdInternal::LpSlopeSeg> allCarryMergedHull;
            std::vector<ProdInternal::LpSlopeSeg> allFutureHull;
            std::vector<ProdInternal::LpSlopeSeg> tailWave1Hull;
            std::vector<ProdInternal::LpSlopeSeg> tailJointHull;
            std::vector<ProdInternal::LpSlopeSeg> tailAllFutureHull;
            MilliFunds wave1BaseU{0};
            MilliFunds jointBaseU{0};
            MilliFunds allFutureBaseU{0};
            MilliFunds carryWaveSum{0};
            MilliFunds carrySynergyAndJumpAllowance{0};
            MilliFunds allCarryCumOrd{0};
        };
        struct ExactSubtreeEntry
        {
            bool exactSolved{false};
            MilliFunds bestLeafTotal{0};
            MilliFunds bestRemainingFunds{0};
            MilliFunds bestTodayUtility{0};
            MilliFunds upperFloor{0};
            std::vector<ProductionBuildOrder> suffixOrders;
        };
        std::unordered_map<TomorrowArenaKey, TomorrowValue, TomorrowCacheKeyHash, TomorrowCacheKeyEq> tomorrowCache;
        std::unordered_map<TomorrowArenaKey, StateBoundEntry, TomorrowCacheKeyHash, TomorrowCacheKeyEq> stateBoundCache;
        std::unordered_map<TomorrowArenaKey, ExactSubtreeEntry, TomorrowCacheKeyHash, TomorrowCacheKeyEq> exactSubtreeCache;
        void clearSubtreeCaches()
        {
            stateBoundCache.clear();
            exactSubtreeCache.clear();
            subCacheSiteArena.clear();
            subCacheQcovArena.clear();
            subCacheClaimsArena.clear();
            subCacheStopArena.clear();
            subCacheFrontCapArena.clear();
        }
        struct CombatAmbushStrikerCand
        {
            double strike{0.0};
            double ambHp{0.0};
            bool isDirect{true};
        };
        struct CombatReplyStrikeCand
        {
            std::size_t ei{0};
            double hit{0.0};
            double net1v1{0.0};
            bool tookCounter{true};
            bool isDirect{true};
            bool nearT1Counter{false};
        };
        struct CombatFactorySiteHitCand
        {
            int enemySiteIdx{-1};
            double hitHp{0.0};
            bool isDirect{true};
            MilliFunds unitCost{0};
            MilliFunds ownerBudget{0};
            std::int32_t ownerId{0};
        };
        struct CombatFactorySiteRiskCand
        {
            int enemySiteIdx{-1};
            double excess{0.0};
            bool isDirect{true};
            MilliFunds unitCost{0};
            MilliFunds ownerBudget{0};
            std::int32_t ownerId{0};
        };
        struct CombatFocusStriker
        {
            std::size_t ei{0};
            double remHp{0.0};
            double enemyStrike{0.0};
            double ourCounter{0.0};
            double arrivalScale{1.0};
            MilliFunds liveCap{0};
            bool isDirect{true};
        };
        std::vector<CombatAmbushStrikerCand> scratchAmbushCands;
        std::vector<CombatReplyStrikeCand> scratchReplyCands;
        std::vector<CombatFactorySiteHitCand> scratchFactorySiteHits;
        std::vector<CombatFactorySiteRiskCand> scratchFactorySiteRisks;
        std::vector<std::pair<double, bool>> scratchCounterRisks;
        std::vector<CombatFocusStriker> scratchFocusStrikers;
        std::vector<FactoryCounterEntry> scratchBoardFactoryCounters;
        std::unordered_map<CarryoverLpKey, CarryoverLpCurve, CarryoverLpKeyHash, CarryoverLpKeyEq> carryoverLpCache;
        std::map<std::int32_t, CarryRootQuotes> carryRootQuotes;
        std::vector<CarryCoverageReads> carryCoverageReads;
        std::unordered_map<SpatialDeterKey, double, SpatialDeterKeyHash> spatialDeterCache;
        std::unordered_map<CapperCacheKey, CapperCacheVal, CapperCacheKeyHash, CapperCacheKeyEq> capperCache;
        std::unordered_map<TransportCacheKey, TransportCacheVal, TransportCacheKeyHash, TransportCacheKeyEq> transportCache;
        std::unordered_map<ScreenCacheKey, MilliFunds, ScreenCacheKeyHash, ScreenCacheKeyEq> screenCache;
        std::unordered_map<ExactSubsetPlanKey, ExactSubsetPlanVal, ExactSubsetPlanKeyHash> exactSubsetPlanCache;
        std::unordered_map<ExactSubsetSupersetBucketKey, std::vector<ExactSubsetPlanKey>, ExactSubsetSupersetBucketKeyHash>
            exactSubsetSupersetBuckets;
        bool isParallelWorker{false};
        bool surplusSkipUnthreatenedOwnSites{false};
        bool surplusSkipAllOwnSites{false};
        bool surplusWorkExhausted{false};
        std::int64_t surplusMinWorkBudget{0};
        std::vector<std::uint8_t> surplusNonOwnSiteMask;
        struct ReusableEnemyWorkerClone
        {
            const UnifiedProductionModel * srcModel{nullptr};
            std::unique_ptr<UnifiedProductionModel> workerClone;
        };
        mutable std::vector<ReusableEnemyWorkerClone> reusableEnemyWorkerClones;
        // Imported distances and shared next-wave rows lack current terrain provenance.
        bool hasFreshCapperTerrain{false};
        const FastCache * masterTomorrowReadCache{nullptr};
        const FastCache * masterCarryReadCache{nullptr};
        const FastCache * masterExactPlanReadCache{nullptr};
        mutable std::vector<ProdInternal::LpSlopeSeg> scratchCustomToday;
        mutable std::vector<ProdInternal::LpSlopeSeg> scratchMergeTmp;
        mutable std::vector<CarryoverLpSiteHullItem> scratchFilteredItems;
        mutable std::vector<CarryoverLpSiteHullItem> scratchFilteredHull;
        mutable std::vector<std::span<const ProdInternal::LpSlopeSeg>> scratchKWaySpans;
        mutable std::vector<std::size_t> scratchKWayIdx;
        mutable std::vector<std::int32_t> scratchProjectedClaims;
        mutable std::vector<std::uint64_t> scratchProjectedCovBits;
        mutable std::vector<std::int32_t> scratchProjectedStopKey;
        mutable bool * paidFerryCollisionSink{nullptr};
        mutable bool relaxPaidFerryPassengerCollisions{false};
        mutable std::span<const MilliFunds> paidFerryRelaxedExtraIncomeByWave;
        std::unordered_map<ProdTileKey, std::vector<std::int32_t>, ProdTileKeyHash> workerTileForwardCost;
        std::unordered_map<TurnSteppedKey, std::vector<std::int32_t>, TurnSteppedKeyHash> workerTurnSteppedTurns;
        std::map<std::tuple<int, int, int, int, bool>, std::vector<std::int32_t>> paidFerryTurnFields;
        using PaidFerryFuelPrefix = std::vector<std::tuple<std::int32_t, bool, int, int>>;
        std::map<std::pair<int, PaidFerryFuelPrefix>, std::int32_t> paidFerryFuelByPrefix;
        struct PaidFerryPassengerLoadPrefix
        {
            std::vector<std::vector<std::int32_t>> openingFuelByTurn;
            std::unordered_map<std::uint64_t, std::int32_t> loadFuelByTurnCell;
        };
        using PaidFerryPassengerLoadKey = std::tuple<int, int, std::size_t, std::int32_t>;
        std::map<PaidFerryPassengerLoadKey, PaidFerryPassengerLoadPrefix> paidFerryPassengerLoadCache;
        std::unordered_map<Target2MoveKey, std::vector<std::pair<std::int32_t, TilePoint>>, Target2MoveKeyHash> workerTarget2MoveCache;
        std::unordered_map<HardCounterSqKey, std::vector<HardCounterAtSqEntry>, HardCounterSqKeyHash> workerHardCounterAtSqCache;
        std::unordered_map<FactoryArriveKey, std::int32_t, FactoryArriveKeyHash> workerFactoryArriveCache;
        std::unordered_map<std::size_t, E0Spawn0Result> workerSiteTmplE0Spawn0;

        static std::uint32_t makeCombatHashTag(std::size_t h) noexcept
        {
            return static_cast<std::uint32_t>(h ^ (h >> PROD_HASH_TAG_SHIFT)) | std::uint32_t{1};
        }

        void resetCombatCache();
        void rehashCombatCache(std::size_t newSlots);
        bool findCombatCache(const CombatCacheKeyView & view, std::size_t & outFullHash,
                             CombatEvalResult & outResult, bool needClaimed) const;
        void insertCombatCache(std::size_t fullHash, const CombatCacheKeyView & view,
                               MilliFunds gain, std::int32_t firstFireTurn,
                               std::span<const ClaimedEnemyCoverage> claimed,
                               bool usedCombatTransport = false,
                               bool usedBoughtCombatTransport = false);


        static constexpr double PROD_PROF_NS_TO_MS = 1'000'000.0;
        struct ProdProfileStats
        {
            QString profilePath;
            bool enabled{false};
            std::int32_t tmrwDepth{0};
            std::int64_t planCalls{0};
            std::int64_t planNs{0};
            std::int64_t exactCalls{0};
            std::int64_t exactExhCalls{0};
            std::int64_t exactLeaves{0};
            std::int64_t submaskHits{0};
            std::int64_t exactNs{0};
            std::int64_t exactPreparationNs{0};
            std::int64_t exactSeedNs{0};
            std::int64_t exactRootNs{0};
            std::int64_t exactPrewarmNs{0};
            std::int64_t exactTaskSetupNs{0};
            std::int64_t exactTaskDispatchNs{0};
            std::int64_t exactTaskReductionNs{0};
            std::int64_t exactBranchBatches{0};
            std::int64_t exactBranchTasks{0};
            std::int64_t exactBranchWork{0};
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

        FastCache();
        ~FastCache();
        void clearDynamicCaches();
        const DynamicSnapshot & snap() const noexcept { return mutableDynSnap ? *mutableDynSnap : *dynSnap; }
        DynamicSnapshot & editSnap() noexcept { return *mutableDynSnap; }
    };

    struct UnifiedProductionInternalAccess
    {
        using FastCache = UnifiedProductionModel::FastCache;
        using StaticCache = UnifiedProductionModel::FastCache::StaticCache;
        using DynamicSnapshot = UnifiedProductionModel::FastCache::DynamicSnapshot;
        using NavalState = UnifiedProductionModel::NavalState;
        using ProductionRole = UnifiedProductionModel::ProductionRole;
        using ScreenInventory = UnifiedProductionModel::ScreenInventory;
        using CandidateScore = UnifiedProductionModel::CandidateScore;
        using CombatEvalResult = UnifiedProductionModel::CombatEvalResult;
        using ProductionSearchState = UnifiedProductionModel::ProductionSearchState;
        using GreedyTurnOutcome = UnifiedProductionModel::GreedyTurnOutcome;
        using GreedyScalarSnapshot = UnifiedProductionModel::GreedyScalarSnapshot;
        using IncrementalDirtyFlags = UnifiedProductionModel::IncrementalDirtyFlags;
        using CachedTemplateScore = UnifiedProductionModel::CachedTemplateScore;
        using CachedE0Outcome = UnifiedProductionModel::CachedE0Outcome;
        using SmallClaimedCoverage = UnifiedProductionModel::SmallClaimedCoverage;
        using TransportSiteData = UnifiedProductionModel::FastCache::TransportSiteData;

        static const ProductionModelInput & input(const UnifiedProductionModel & m) noexcept { return m.m_input; }
        static const std::vector<MilliFunds> & enemyPerTurnThreat(const UnifiedProductionModel & m) noexcept { return m.m_enemyPerTurnThreat; }
        static std::vector<MilliFunds> & enemyPerTurnThreat(UnifiedProductionModel & m) noexcept { return m.m_enemyPerTurnThreat; }
        static std::vector<std::vector<MilliFunds>> & enemyThreatFromTurn(UnifiedProductionModel & m) noexcept { return m.m_enemyThreatFromTurn; }
        static const std::vector<std::vector<MilliFunds>> & enemyThreatFromTurn(const UnifiedProductionModel & m) noexcept { return m.m_enemyThreatFromTurn; }
        static const std::vector<std::vector<std::int32_t>> & combatMoveTurns(const UnifiedProductionModel & m) noexcept { return m.m_combatMoveTurns; }
        static std::int32_t totalFrontDirectSlots(const UnifiedProductionModel & m) noexcept { return m.m_totalFrontDirectSlots; }
        static std::int32_t navalFrontDirectSlots(const UnifiedProductionModel & m) noexcept { return m.m_navalFrontDirectSlots; }
        static std::int32_t liveNavalEnemyCount(const UnifiedProductionModel & m) noexcept { return m.m_liveNavalEnemyCount; }
        static std::int32_t liveGroundEnemyCount(const UnifiedProductionModel & m) noexcept { return m.m_liveGroundEnemyCount; }
        static UnifiedProductionModel::FastCache & fast(const UnifiedProductionModel & m) noexcept { return *m.m_fast; }
        static UnifiedProductionModel::FastCache * fastPtr(const UnifiedProductionModel & m) noexcept { return m.m_fast.get(); }
        static const std::vector<std::int32_t> * getSiteForward(const UnifiedProductionModel & m, int gridId, int siteIdx)
        {
            return m.getSiteForward(gridId, siteIdx);
        }
        static const std::vector<std::int32_t> * getTileForward(const UnifiedProductionModel & m, int gridId, TilePoint tile)
        {
            return m.getTileForward(gridId, tile);
        }
        static const std::vector<std::int32_t> * getTurnSteppedTurns(const UnifiedProductionModel & m, int gridId, TilePoint origin, std::int32_t mp)
        {
            return m.getTurnSteppedTurns(gridId, origin, mp);
        }
        static std::pair<std::int32_t, TilePoint> findBestEnemyApproachSquare(
            const UnifiedProductionModel & m, TilePoint origin, TilePoint enemyTile,
            const ProductionUnitTemplate & tmpl, const std::vector<std::int32_t> & fwd,
            const std::vector<std::int32_t> * tsPtr, bool originEnterable,
            std::int32_t minR, std::int32_t maxR, bool hasSpatialRange, std::int32_t scanMaxR)
        {
            return m.findBestEnemyApproachSquare(
                origin, enemyTile, tmpl, fwd, tsPtr, originEnterable, minR, maxR, hasSpatialRange, scanMaxR);
        }
        static std::int32_t exactPaidFerryMoveTurns(const UnifiedProductionModel & m,
            const ProductionUnitTemplate & unit, TilePoint origin, std::size_t destCell, const ProductionFerryWork * work)
        {
            return m.exactPaidFerryMoveTurns(unit, origin, destCell, work);
        }
        static std::int32_t exactMoveTurns(
            const UnifiedProductionModel & m, int gridId, TilePoint origin, std::size_t cellIdx,
            std::int32_t mp, const std::vector<std::int32_t> * fwdPtr)
        {
            return m.exactMoveTurns(gridId, origin, cellIdx, mp, fwdPtr);
        }
        static std::int32_t exactMoveTurnsToRing(
            const UnifiedProductionModel & m, int gridId, TilePoint origin, TilePoint targetTile,
            std::int32_t minR, std::int32_t maxR, std::int32_t mp,
            const ProductionUnitTemplate * optSpatialTmpl = nullptr,
            const std::vector<std::int32_t> * fwdPtr = nullptr)
        {
            return m.exactMoveTurnsToRing(gridId, origin, targetTile, minR, maxR, mp, optSpatialTmpl, fwdPtr);
        }
        static std::int32_t enemyAttackTurnsToTile(const UnifiedProductionModel & m, std::size_t ei, TilePoint sq)
        {
            return m.enemyAttackTurnsToTile(ei, sq);
        }
        static std::int32_t travelTurnsSiteToProp(const UnifiedProductionModel & m, int siteIdx, int propIdx, const ProductionUnitTemplate & tmpl)
        {
            return m.travelTurnsSiteToProp(siteIdx, propIdx, tmpl);
        }
        static std::int32_t siteToSiteAttackTurns(const UnifiedProductionModel & m, int fromSiteIdx, int toSiteIdx, const ProductionUnitTemplate & attacker)
        {
            return m.siteToSiteAttackTurns(fromSiteIdx, toSiteIdx, attacker);
        }
        static std::pair<std::int32_t, std::int32_t> templateRangeAt(const UnifiedProductionModel & m, const ProductionUnitTemplate & tmpl, TilePoint sq)
        {
            return m.templateRangeAt(tmpl, sq);
        }
        static double modelUnitDefenseFactor(const UnifiedProductionModel & m, const ProductionUnitTemplate & tmpl, std::int32_t terrainDefStars, double hp)
        {
            return m.modelUnitDefenseFactor(tmpl, terrainDefStars, hp);
        }
        static double modelDefenderFactor(const UnifiedProductionModel & m, const ProductionEnemyUnit & enemy, double hp)
        {
            return m.modelDefenderFactor(enemy, hp);
        }
        static bool enemyCanStrikeTemplate(const UnifiedProductionModel &, const ProductionUnitTemplate & tmpl, std::size_t enemyIdx, const ProductionEnemyUnit & enemy)
        {
            return ProdInternal::enemyCanStrikeTemplate(tmpl, enemyIdx, enemy);
        }
        static double modelFirstStrikeNetTrade(const UnifiedProductionModel & m, const ProductionUnitTemplate & tmpl, const ProductionEnemyUnit & enemy, double baseDmg, double retDmg, std::int32_t range)
        {
            return m.modelFirstStrikeNetTrade(tmpl, enemy, baseDmg, retDmg, range);
        }
        static double modelEnemyFirstStrikeNetThreat(const UnifiedProductionModel & m, const ProductionUnitTemplate & tmpl, const ProductionEnemyUnit & enemy, double eStrike, double ourCounter, std::int32_t range)
        {
            return m.modelEnemyFirstStrikeNetThreat(tmpl, enemy, eStrike, ourCounter, range);
        }
        static MilliFunds templateCostFor(const UnifiedProductionModel & m, int siteIdx, int tmplIdx, std::int32_t spawnTurn)
        {
            return m.templateCostFor(siteIdx, tmplIdx, spawnTurn);
        }
        static bool enemyBlockedByScreenWall(const UnifiedProductionModel & m, std::size_t ei, std::int32_t screenBodies, bool hasDirectParity, std::int32_t domainFrontSlots)
        {
            return m.enemyBlockedByScreenWall(ei, screenBodies, hasDirectParity, domainFrontSlots);
        }
        static double enemyRemainingShare(const UnifiedProductionModel & m, const ProductionEnemyUnit & enemy, double coveredFrac)
        {
            return m.enemyRemainingShare(enemy, coveredFrac);
        }
        static ProductionModelInput buildMirroredEnemyInput(const ProductionModelInput & src,
                                                            std::int64_t * workLeft = nullptr);
        static void bindWorkerMasterReadCaches(UnifiedProductionModel & worker,
                                               const UnifiedProductionModel & master) noexcept
        {
            if (worker.m_fast && master.m_fast)
            {
                worker.m_fast->masterTomorrowReadCache = master.m_fast.get();
                worker.m_fast->masterCarryReadCache = master.m_fast.get();
                worker.m_fast->masterExactPlanReadCache = master.m_fast.get();
            }
        }
        static void resetWorkerSearchCaches(UnifiedProductionModel & worker);
        static std::int32_t effectiveDirectVehicles(const UnifiedProductionModel & m)
        {
            return m.effectiveDirectVehicles();
        }
        static DynamicBitMask makeCombatBoardMask(std::int32_t totalSlots, std::int32_t boughtSlots, const DynamicBitMask & boughtSiteMask)
        {
            return UnifiedProductionModel::makeCombatBoardMask(totalSlots, boughtSlots, boughtSiteMask);
        }
        static IncrementalDirtyFlags computeStateDiff(const UnifiedProductionModel & m, const GreedyTurnOutcome & before, const GreedyTurnOutcome & after)
        {
            return m.computeStateDiff(before, after);
        }
        static double combatDefenseFactor(double defNoTerrainPct, std::int32_t defStars, double defenderHp,
                                          bool bypassesTerrain, bool useAdvanceWars4DamageFormula,
                                          double terrainDefensePerStarPct, double hpDefenseReduction)
        {
            return UnifiedProductionModel::combatDefenseFactor(
                defNoTerrainPct, defStars, defenderHp, bypassesTerrain,
                useAdvanceWars4DamageFormula, terrainDefensePerStarPct, hpDefenseReduction);
        }
        static UnifiedProductionModel::CandidateScore quotePurchaseReadOnly(
            const UnifiedProductionModel & m, int site, int ti, int wave,
            const UnifiedProductionModel::GreedyTurnOutcome & state, const ProductionFerryWork * ferryWork = nullptr)
        {
            return m.quotePurchaseReadOnly(site, ti, wave, state, ferryWork);
        }
        static std::int32_t effectiveScreenBodies(const UnifiedProductionModel & m)
        {
            return m.effectiveScreenBodies();
        }
        static std::int32_t travelTurnsPropToProp(const UnifiedProductionModel & m, int pA, int pB, const ProductionUnitTemplate & tmpl)
        {
            return m.travelTurnsPropToProp(pA, pB, tmpl);
        }
        static MilliFunds propertyStreamValue(const UnifiedProductionModel & m, const ProductionCapturableProperty & prop, std::int32_t ownTurn)
        {
            return m.propertyStreamValue(prop, ownTurn);
        }
        static std::int32_t moveTurnsSiteToEnemy(const UnifiedProductionModel & m, int siteIdx, const ProductionUnitTemplate & tmpl, std::size_t enemyIdx)
        {
            return m.moveTurnsSiteToEnemy(siteIdx, tmpl, enemyIdx);
        }
        static std::int32_t moveTurnsTileToEnemy(const UnifiedProductionModel & m, TilePoint origin, const ProductionUnitTemplate & tmpl, std::size_t enemyIdx)
        {
            return m.moveTurnsTileToEnemy(origin, tmpl, enemyIdx);
        }
        static bool isPropGuardedUncovered(const UnifiedProductionModel & m, std::size_t pi, std::span<const double> coverage)
        {
            return m.isPropGuardedUncovered(pi, coverage);
        }
        static bool isPropHqBlocked(const UnifiedProductionModel & m, std::size_t pi, std::span<const double> coverage)
        {
            return m.isPropHqBlocked(pi, coverage);
        }
        static bool evaluateCombatGainCached(const UnifiedProductionModel & m, int siteIdx, int tmplIdx, std::int32_t spawnTurn,
                                             const UnifiedProductionModel::ProductionSearchState & state,
                                             UnifiedProductionModel::CombatEvalResult & out)
        {
            return m.evaluateCombatGainCached(siteIdx, tmplIdx, spawnTurn, state, out);
        }
        static MilliFunds evaluateGuardedIslandUnlockGain(const UnifiedProductionModel & m, int siteIdx, int tmplIdx,
                                                        std::int32_t spawnTurn, std::int32_t firstFireTurn,
                                                        std::span<const UnifiedProductionModel::ClaimedEnemyCoverage> claimed,
                                                        std::span<const double> coverage,
                                                        std::span<const std::int32_t> baseClaims,
                                                        std::vector<std::int32_t> * commitClaimsOut)
        {
            return m.evaluateGuardedIslandUnlockGain(
                siteIdx, tmplIdx, spawnTurn, firstFireTurn, claimed, coverage, baseClaims, commitClaimsOut);
        }
        static MilliFunds evaluateCapperGain(const UnifiedProductionModel & m, int siteIdx, int tmplIdx,
                                             std::int32_t spawnTurn,
                                             std::int32_t friendlyCapperCount, std::vector<std::int32_t> & claims,
                                             std::span<const double> coverage,
                                             std::int32_t boughtCapperTransportSlots,
                                             const DynamicBitMask & capperFerrySeatState,
                                             std::ptrdiff_t * usedFerrySeatOut, bool * usedBoughtTrOut,
                                             TilePoint * lastCapTileOut, std::int32_t * lastCapDoneTurnOut,
                                             std::span<const ProductionFerryBoarding> ferryBoardings,
                                             std::optional<ProductionFerryBoarding> * ferryBoardingOut,
                                             const ProductionFerryBoarding * requiredBoarding = nullptr,
                                             const ProductionFerryWork * ferryWork = nullptr, bool allowPaidFerry = true)
        {
            return m.evaluateCapperGain(
                siteIdx, tmplIdx, spawnTurn, friendlyCapperCount, claims,
                coverage, boughtCapperTransportSlots, capperFerrySeatState,
                usedFerrySeatOut, usedBoughtTrOut, lastCapTileOut, lastCapDoneTurnOut, ferryBoardings, ferryBoardingOut,
                requiredBoarding, nullptr, ferryWork, allowPaidFerry);
        }
        static MilliFunds evaluateScreenGainFrom(const UnifiedProductionModel & m, int siteIdx, int tmplIdx,
                                                 std::int32_t spawnTurn, TilePoint originTile,
                                                 std::int32_t startActiveTurn, bool isResidual,
                                                 MilliFunds friendlyDirectCapital, std::int32_t friendlyDirectVehicles,
                                                 std::int32_t friendlyIndirectCount, std::int32_t friendlyScreenBodies,
                                                 std::span<const double> coverage)
        {
            return m.evaluateScreenGainFrom(
                siteIdx, tmplIdx, spawnTurn, originTile, startActiveTurn, isResidual,
                friendlyDirectCapital, friendlyDirectVehicles, friendlyIndirectCount, friendlyScreenBodies, coverage);
        }
        static MilliFunds evaluateTransportGain(const UnifiedProductionModel & m, int siteIdx, int tmplIdx,
                                                std::int32_t spawnTurn,
                                                std::vector<std::int32_t> & claims, std::span<const double> coverage,
                                                std::int32_t combatTransportSlots,
                                                UnifiedProductionModel::SmallClaimedCoverage * claimedOut,
                                                std::int32_t boughtTotalCapperTransportSlots,
                                                const DynamicBitMask & supportReservationMask,
                                                DynamicBitMask * reservedPassengers, int * usedCapperSeats,
                                                std::int32_t boughtCapperCount = 0)
        {
            return m.evaluateTransportGain(
                siteIdx, tmplIdx, spawnTurn, claims, coverage,
                combatTransportSlots, claimedOut, boughtTotalCapperTransportSlots,
                supportReservationMask, reservedPassengers, usedCapperSeats, boughtCapperCount);
        }
        static MilliFunds evaluateResupplyGain(const UnifiedProductionModel & m, int siteIdx, int tmplIdx,
                                               std::int32_t spawnTurn, const DynamicBitMask & supportReservationMask,
                                               DynamicBitMask * newlyRescuedOut)
        {
            return m.evaluateResupplyGain(siteIdx, tmplIdx, spawnTurn, supportReservationMask, newlyRescuedOut);
        }
        static UnifiedProductionModel::CachedE0Outcome computeE0PadOutcome(
            const UnifiedProductionModel & m, int siteIdx, int tmplIdx, std::int32_t spawnTurn,
            std::span<const double> coverage, const DynamicBitMask & absorbedE0StrikerMask)
        {
            return m.computeE0PadOutcome(siteIdx, tmplIdx, spawnTurn, coverage, absorbedE0StrikerMask);
        }
        static MilliFunds scheduledIncomeForWave(
            const UnifiedProductionModel & m, std::int32_t wave, std::span<const std::int32_t> claims)
        {
            return m.scheduledIncomeForWave(wave, claims);
        }
        static std::int32_t templateMovePointsFor(const UnifiedProductionModel & m, int tmplIdx, std::int32_t spawnTurn)
        {
            return m.templateMovePointsFor(tmplIdx, spawnTurn);
        }
        static std::int32_t siteDefenseStarsFor(const UnifiedProductionModel & m, int siteIdx, int tmplIdx)
        {
            return m.siteDefenseStarsFor(siteIdx, tmplIdx);
        }
        static UnifiedProductionModel::ProductionSearchState searchStateFromOutcome(
            const UnifiedProductionModel & m, const UnifiedProductionModel::GreedyTurnOutcome & s, int siteIdx = -1)
        {
            return m.searchStateFromOutcome(s, siteIdx);
        }
        static void ensureSiteTmplPrecomputed(const UnifiedProductionModel & m, int siteIdx, int tmplIdx)
        {
            m.ensureSiteTmplPrecomputed(siteIdx, tmplIdx);
        }
        static void ensureDynSiteTmplCombat(const UnifiedProductionModel & m, int siteIdx, int tmplIdx)
        {
            m.ensureDynSiteTmplCombat(siteIdx, tmplIdx);
        }
        static std::vector<double> buildInitialCoverage(const UnifiedProductionModel & m)
        {
            return m.buildInitialCoverage();
        }
        static std::vector<std::int32_t> buildClaimedTurns(
            const UnifiedProductionModel & m, std::span<const std::int32_t> overrideTurns)
        {
            return m.buildClaimedTurns(overrideTurns);
        }
        static UnifiedProductionModel::GreedyTurnOutcome initialProductionState(
            const UnifiedProductionModel & m, MilliFunds funds, const std::vector<double> & coverage,
            const std::vector<std::int32_t> & claims)
        {
            return m.initialProductionState(funds, coverage, claims);
        }
        static void advancePurchase(const UnifiedProductionModel & m,
                                    UnifiedProductionModel::GreedyTurnOutcome & state,
                                    const UnifiedProductionModel::CandidateScore & sc, int siteIdx,
                                    std::int32_t spawnTurn = 0)
        {
            m.advancePurchase(state, sc, siteIdx, spawnTurn);
        }
        static UnifiedProductionModel::CandidateScore quotePurchase(
            const UnifiedProductionModel & m, int site, int ti, int wave,
            UnifiedProductionModel::GreedyTurnOutcome & state, bool commit,
            const ProductionFerryBoarding * requiredBoarding = nullptr, const ProductionFerryWork * ferryWork = nullptr,
            bool allowPaidFerry = true, std::optional<MilliFunds> enumeratedCaptureGain = std::nullopt)
        {
            return m.quotePurchase(site, ti, wave, state, commit, requiredBoarding, ferryWork, allowPaidFerry,
                enumeratedCaptureGain);
        }
        static void visitPaidFerryCaptures(const UnifiedProductionModel & m, int site, int ti,
                                          const UnifiedProductionModel::GreedyTurnOutcome & state,
                                          const ProductionFerryEnumeration & enumerate)
        {
            m.visitPaidFerryCaptures(site, ti, state, enumerate);
        }
        static MilliFunds probePaidFerryFastSoloAndUpperBound(
            const UnifiedProductionModel & m, int site, int ti,
            const UnifiedProductionModel::GreedyTurnOutcome & state, const ProductionFerryWork * work,
            std::optional<ProductionFerryBoarding> & soloBoardingOut)
        {
            return m.probePaidFerryFastSoloAndUpperBound(site, ti, state, work, soloBoardingOut);
        }
        static ProductionBuildOrder purchaseOrder(const UnifiedProductionModel & m, int site,
                                                  const UnifiedProductionModel::CandidateScore & sc)
        {
            return m.purchaseOrder(site, sc);
        }
        static MilliFunds tomorrowAfter(const UnifiedProductionModel & m, std::span<const int> sites,
                                        const UnifiedProductionModel::GreedyTurnOutcome & state,
                                        bool projectActiveClaims = true,
                                        std::int64_t workBudgetOverride = 0,
                                        bool * budgetExhaustedOut = nullptr,
                                        std::int64_t * workUsedOut = nullptr,
                                        MilliFunds floorHint = 0,
                                        bool * prunedByFloorOut = nullptr,
                                        const UnifiedProductionModel::ProdCarryBoundHint * carryHint = nullptr)
        {
            return m.tomorrowAfter(sites, state, projectActiveClaims, workBudgetOverride, budgetExhaustedOut,
                                   workUsedOut, floorHint, prunedByFloorOut, carryHint);
        }
        static MilliFunds evaluateWaveCarryoverLp(const UnifiedProductionModel & m, std::span<const int> allOwnSites,
                                                  const UnifiedProductionModel::GreedyTurnOutcome & postWave,
                                                  std::int32_t nextWave, bool projectActiveClaims = true,
                                                  std::int64_t * workUsedOut = nullptr,
                                                  std::int64_t workBudgetOverride = 0,
                                                  bool * budgetExhaustedOut = nullptr,
                                                  std::pair<MilliFunds, MilliFunds> * cashRangeOut = nullptr,
                                                  MilliFunds floorHint = 0,
                                                  bool * prunedByFloorOut = nullptr)
        {
            return m.evaluateWaveCarryoverLp(allOwnSites, postWave, nextWave, projectActiveClaims, workUsedOut,
                                            workBudgetOverride, budgetExhaustedOut, cashRangeOut, floorHint,
                                            prunedByFloorOut);
        }
        static UnifiedProductionModel::CandidateScore scoreSiteTemplate(
            const UnifiedProductionModel & m, int siteIdx, int tmplIdx, std::int32_t spawnTurn,
            const UnifiedProductionModel::ProductionSearchState & state,
            std::vector<std::int32_t> * commitClaimsOut)
        {
            return m.scoreSiteTemplate(siteIdx, tmplIdx, spawnTurn, state, commitClaimsOut);
        }
        static UnifiedProductionModel::CandidateScore scoreSiteTemplateIncremental(
            const UnifiedProductionModel & m, int siteIdx, int tmplIdx, std::int32_t spawnTurn,
            const UnifiedProductionModel::GreedyTurnOutcome & state,
            UnifiedProductionModel::CachedTemplateScore & slot, const ProductionFerryWork * ferryWork = nullptr)
        {
            return m.scoreSiteTemplateIncremental(siteIdx, tmplIdx, spawnTurn, state, slot, ferryWork);
        }
        static std::vector<UnifiedProductionModel::CandidateScore> paretoScoresForSite(
            const UnifiedProductionModel & m, int siteIdx, MilliFunds budget, std::int32_t spawnTurn,
            const UnifiedProductionModel::ProductionSearchState & state)
        {
            return m.paretoScoresForSite(siteIdx, budget, spawnTurn, state);
        }
        static UnifiedProductionModel::IncrementalDirtyFlags computeDirtyFlags(
            const UnifiedProductionModel & m, const UnifiedProductionModel::GreedyScalarSnapshot & before,
            const UnifiedProductionModel::GreedyTurnOutcome & after,
            const UnifiedProductionModel::CandidateScore & sc)
        {
            return m.computeDirtyFlags(before, after, sc);
        }
        static std::uint8_t dirtyComponentMask(
            const UnifiedProductionModel & m, int siteIdx, int tmplIdx, std::int32_t spawnTurn,
            const UnifiedProductionModel::IncrementalDirtyFlags & dirty,
            const DynamicBitMask & combatBoardMask = {})
        {
            return m.dirtyComponentMask(siteIdx, tmplIdx, spawnTurn, dirty, combatBoardMask);
        }
        static bool canStageCapperFerryBase(
            const UnifiedProductionModel & m, int siteIdx, int tmplIdx,
            const UnifiedProductionModel::GreedyTurnOutcome & st,
            const UnifiedProductionModel::CandidateScore & sc, std::int32_t additionalCappers,
            std::int32_t spawnTurn = 0)
        {
            return m.canStageCapperFerryBase(siteIdx, tmplIdx, st, sc, additionalCappers, spawnTurn);
        }
        static std::int32_t siteMinCaptureArrival(const UnifiedProductionModel & m, int siteIdx)
        {
            return m.siteMinCaptureArrival(siteIdx);
        }
        static bool isSiteOverrunAt(const UnifiedProductionModel & m, int siteIdx, std::int32_t turn,
                                    std::span<const double> coverage, MilliFunds frontBoughtCap,
                                    bool optimisticCover = false)
        {
            return m.isSiteOverrunAt(siteIdx, turn, coverage, frontBoughtCap, optimisticCover);
        }
        struct SiteCaptureSurplusContext
        {
            const std::vector<int> & ownSites;
            MilliFunds steadyBudget{0};
            MilliFunds growthBudget{0};
            std::int32_t incWaves{1};
            const std::vector<double> & baseCoverage;
            const std::vector<double> & futureCoverage;
            const std::vector<std::int32_t> & baseClaimed;
            const std::vector<std::int32_t> & futureClaimed;
            MilliFunds baselineLive{0};
            MilliFunds baselineFuture{0};
            MilliFunds baselineGrowth{0};
            std::span<const std::int64_t> siteWorkShares{};
            std::vector<std::int64_t> * siteWorkUsed{nullptr};
            std::vector<std::uint8_t> * siteWorkExhausted{nullptr};
            std::vector<MilliFunds> & computedSurplus;
            std::vector<MilliFunds> & computedOneTime;
            std::vector<MilliFunds> & computedOwnLoss;
            std::vector<MilliFunds> & computedOwnOneTime;
        };

        static MilliFunds evaluateSitesSurplusWith(const UnifiedProductionModel & m,
                                                   std::span<const int> sites,
                                                   MilliFunds budget,
                                                   const std::vector<double> & cov,
                                                   const std::vector<std::int32_t> & claims,
                                                   std::int64_t workBudget = 0,
                                                   std::int64_t * workUsedOut = nullptr,
                                                   bool * budgetExhaustedOut = nullptr);
        static MilliFunds evaluateSitesMultiWavePerWaveSurplus(const UnifiedProductionModel & m,
                                                               std::span<const int> sites,
                                                               MilliFunds waveBudget,
                                                               std::int32_t maxWaves,
                                                               const std::vector<double> & cov,
                                                               const std::vector<std::int32_t> & claims,
                                                               std::int64_t workBudget = 0,
                                                               std::int64_t * workUsedOut = nullptr,
                                                               bool * budgetExhaustedOut = nullptr);
        static void evaluateSingleSiteCaptureSurplus(const UnifiedProductionModel & m, int si,
                                                     const SiteCaptureSurplusContext & ctx);
        static void mergeWorkerReadCachesIntoMaster(UnifiedProductionModel & master,
                                                    std::span<UnifiedProductionModel> workers);
        static void mergeWorkerBaseT1CachesIntoMaster(UnifiedProductionModel & master,
                                                      std::span<UnifiedProductionModel> workers);
        static bool surplusWorkExhausted(const UnifiedProductionModel & m) noexcept;
        static std::int64_t surplusMinWorkBudget(const UnifiedProductionModel & m) noexcept;
        struct SurplusPrecomputeOptions
        {
            bool skipUnthreatenedOwnSites{false};
            bool skipAllOwnSites{false};
            std::span<const std::uint8_t> nonOwnSiteMask{};
        };

        static UnifiedProductionModel buildModelWithSurplusOptions(
            ProductionModelInput input,
            std::vector<UnifiedProductionModel::PrecomputedForwardGrid> precomputedForward,
            SurplusPrecomputeOptions opts);
        static UnifiedProductionModel cloneForNextWaveWithSurplusOptions(
            const UnifiedProductionModel & src, ProductionModelInput next,
            SurplusPrecomputeOptions opts);
        static bool tryLookupCachedExactPlan(
            const UnifiedProductionModel & m, std::span<const TilePoint> openFriendlySites,
            MilliFunds spendableFunds, std::int64_t * liveWorkLeft, ProductionPlan & outPlan);
        static bool tryLookupCachedMarginalOpenSites(
            const UnifiedProductionModel & m, std::span<const TilePoint> openFriendlySites,
            MilliFunds spendableFunds, std::span<const std::int32_t> claimedTurnOverride,
            std::int64_t * liveWorkLeft, bool * budgetExhausted,
            MilliFunds & outMarginal);
        static bool tryLookupCertifiedLeaveOneOut(
            const UnifiedProductionModel & m, std::span<const TilePoint> fullOpenSites,
            TilePoint excludedTile, MilliFunds spendableFunds, MilliFunds & outVal);
        static std::vector<int> collectSortedActiveOpenSites(
            const UnifiedProductionModel & m, std::span<const TilePoint> openFriendlySites,
            MilliFunds spendableFunds);

        static UnifiedProductionModel::GreedyTurnOutcome cloneParallelWorker(const UnifiedProductionModel &) = delete;
        static UnifiedProductionModel::GreedyScalarSnapshot snapshotScalars(const UnifiedProductionModel::GreedyTurnOutcome & s)
        {
            return UnifiedProductionModel::snapshotScalars(s);
        }
    };

} // namespace Coordinator
