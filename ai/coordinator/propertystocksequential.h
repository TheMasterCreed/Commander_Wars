#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "ai/coordinator/propertystock.h"

namespace Coordinator
{
    constexpr std::int32_t NO_SEQUENTIAL_NODE = -1;
    constexpr std::int32_t NO_SEQUENTIAL_CLASS = -1;
    constexpr std::int64_t SEQUENTIAL_SEARCH_STATE_CAP = 100000;

    enum class SequentialWitnessPolicy : std::int8_t
    {
        ImprovementOnly,
        BookedValue,
    };

    enum class SequentialTierAuditMode : std::int8_t
    {
        Full,
        CountersOnly,
    };

    enum class SequentialPackingPolicy : std::int8_t
    {
        LegacySuffix,
        CompatibleRows,
    };

    struct SequentialClassKey
    {
        std::int32_t gridIdentity{NO_STOCK_ROW};
        std::int32_t movementPoints{0};
        std::int32_t ratePerTurn{0};

        friend constexpr auto operator<=>(const SequentialClassKey &, const SequentialClassKey &) = default;
    };

    class SequentialClassTable
    {
    public:
        void build(std::span<const PropertyStockColumn> nodeColumns,
                   std::span<const std::int32_t> interArrivals,
                   std::int32_t captureTurnsFromZero,
                   std::int32_t horizonTurns);

        void buildFromPrizes(std::int32_t nodeCount,
                             std::span<const MilliFunds> nodeTurnPrizes,
                             std::span<const std::int32_t> interArrivals,
                             std::int32_t captureTurnsFromZero,
                             std::int32_t horizonTurns);

        std::int32_t continuationOwnedTurn(std::int32_t node,
                                           std::int32_t turn,
                                           std::int32_t next) const;

        MilliFunds valueAt(std::int32_t node, std::int32_t turn) const
        {
            return m_values[cellOf(node, turn)];
        }

        std::int32_t witnessAt(std::int32_t node, std::int32_t turn) const
        {
            return m_witnesses[cellOf(node, turn)];
        }

        std::int32_t nodeCount() const
        {
            return m_nodeCount;
        }

        bool hasValidTransitions() const
        {
            return m_nodeCount >= 0 && m_horizonTurns >= 0 &&
                m_interArrivals.size() == static_cast<std::uint64_t>(m_nodeCount) *
                                          static_cast<std::uint64_t>(m_nodeCount);
        }

        std::int32_t horizonTurns() const
        {
            return m_horizonTurns;
        }

    private:
        std::size_t cellOf(std::int32_t node, std::int32_t turn) const
        {
            return static_cast<std::size_t>(node) *
                       static_cast<std::size_t>(m_horizonTurns) +
                   static_cast<std::size_t>(turn);
        }

        std::int32_t m_nodeCount{0};
        std::int32_t m_horizonTurns{0};
        std::int32_t m_captureTurnsFromZero{NO_CAPTURE_TURNS};
        std::vector<std::int32_t> m_interArrivals;
        std::vector<MilliFunds> m_values;
        std::vector<std::int32_t> m_witnesses;
    };

    // Raw movement label to a node: arrival activations, then points spent inside that activation.
    struct SequentialApproach
    {
        std::int32_t activations{UNREACHABLE};
        std::int32_t spent{UNREACHABLE};

        constexpr bool reachable() const
        {
            return activations != UNREACHABLE && spent != UNREACHABLE;
        }

        friend constexpr auto operator<=>(const SequentialApproach &, const SequentialApproach &) = default;
    };

    enum class SequentialLaterState : std::int8_t
    {
        Unknown,
        Complete,
    };

    // The checks no captured-node clearing can repair; the first one to fail is kept.
    enum class SequentialLaterCheck : std::int8_t
    {
        Unprepared,
        Overflow,
        NegativeStream,
        Passed,
    };

    struct SequentialLaterEntry
    {
        std::int32_t node{NO_SEQUENTIAL_NODE};
        std::int32_t turn{NO_CAPTURE_TURNS};
        MilliFunds stream{0};

        friend constexpr bool operator==(const SequentialLaterEntry &, const SequentialLaterEntry &) = default;
    };

    // Every node first owned at or past the horizon, in key order: turn ascending, stream descending, node ascending.
    struct SequentialLaterList
    {
        std::vector<SequentialLaterEntry> entries;
        SequentialLaterCheck check{SequentialLaterCheck::Unprepared};
        // Routed positive-stream nodes owned below turn 1 that no clearing has removed yet.
        std::int32_t earlyNodes{0};
        std::int32_t earlyNode{NO_SEQUENTIAL_NODE};
        SequentialLaterState state{SequentialLaterState::Unknown};

        friend constexpr bool operator==(const SequentialLaterList &, const SequentialLaterList &) = default;
    };

    constexpr bool laterEntryBefore(const SequentialLaterEntry & left, const SequentialLaterEntry & right)
    {
        if (left.turn != right.turn)
        {
            return left.turn < right.turn;
        }
        if (left.stream != right.stream)
        {
            return left.stream > right.stream;
        }
        return left.node < right.node;
    }

    constexpr void settleLaterState(SequentialLaterList & later)
    {
        later.state = later.check == SequentialLaterCheck::Passed && later.earlyNodes == 0
            ? SequentialLaterState::Complete : SequentialLaterState::Unknown;
    }

    constexpr void offerLaterEntry(SequentialLaterList & later, const SequentialLaterEntry & entry)
    {
        later.entries.insert(std::upper_bound(later.entries.begin(), later.entries.end(), entry, laterEntryBefore),
                             entry);
    }

    constexpr void noteEarlyLaterNode(SequentialLaterList & later, std::int32_t node)
    {
        ++later.earlyNodes;
        later.earlyNode = later.earlyNodes == 1 ? node : NO_SEQUENTIAL_NODE;
    }

    // Idempotent: a second clearing of the same node finds neither its entry nor its blocker id.
    constexpr void clearLaterNode(SequentialLaterList & later, std::int32_t node)
    {
        std::erase_if(later.entries, [node](const SequentialLaterEntry & entry) { return entry.node == node; });
        if (later.earlyNodes == 1 && later.earlyNode == node)
        {
            later.earlyNodes = 0;
            later.earlyNode = NO_SEQUENTIAL_NODE;
        }
        settleLaterState(later);
    }

    enum class SequentialLaterKeyState : std::int8_t
    {
        Unknown,
        NeverPositive,
        FirstPositive,
    };

    struct SequentialLaterKey
    {
        SequentialLaterKeyState state{SequentialLaterKeyState::Unknown};
        std::int32_t turn{NO_CAPTURE_TURNS};
        MilliFunds stream{0};
        std::int32_t examined{0};
    };

    // Every qualifying node is listed in key order, so the first free one is the best free node; each is funded first.
    template <typename Fund>
    std::optional<SequentialLaterKey> sequentialLaterKey(const SequentialLaterList & later,
                                                         const std::vector<bool> & used, Fund fund)
    {
        SequentialLaterKey key;
        if (later.state != SequentialLaterState::Complete)
        {
            return key;
        }
        while (static_cast<std::size_t>(key.examined) < later.entries.size())
        {
            if (!fund())
            {
                return std::nullopt;
            }
            const auto & entry = later.entries[static_cast<std::size_t>(key.examined++)];
            if (!used[static_cast<std::size_t>(entry.node)])
            {
                key.state = SequentialLaterKeyState::FirstPositive;
                key.turn = entry.turn;
                key.stream = entry.stream;
                return key;
            }
        }
        key.state = SequentialLaterKeyState::NeverPositive;
        return key;
    }

    constexpr bool sequentialLaterKeyBetter(const SequentialLaterKey & candidate, const SequentialLaterKey & running)
    {
        if (candidate.state != SequentialLaterKeyState::FirstPositive ||
            running.state == SequentialLaterKeyState::Unknown)
        {
            return false;
        }
        return running.state == SequentialLaterKeyState::NeverPositive || candidate.turn < running.turn ||
            (candidate.turn == running.turn && candidate.stream > running.stream);
    }

    struct SequentialRow
    {
        std::int32_t classIndex{NO_SEQUENTIAL_CLASS};
        std::vector<MilliFunds> weight;
        std::vector<std::int32_t> ownedTurn;
        // Empty means no movement detail, which never breaks a tie.
        std::vector<SequentialApproach> approach;
        SequentialLaterList later;
    };

    struct SequentialInstance
    {
        std::int32_t horizonTurns{0};
        std::span<const PropertyStockColumn> nodeColumns;
        std::span<const SequentialClassTable> classes;
        std::vector<SequentialRow> rows;
        std::vector<bool> capturedNodes;

        std::int32_t nodeCount() const
        {
            return static_cast<std::int32_t>(nodeColumns.size());
        }
    };

    constexpr std::int32_t sequentialFirstOwnedTurn(std::int32_t ownedTurns,
                                                     std::int32_t horizonTurns)
    {
        if (ownedTurns < 1 || ownedTurns >= horizonTurns)
        {
            return NO_CAPTURE_TURNS;
        }
        return ownedTurns;
    }

    namespace SequentialDetail
    {
        struct WitnessStep
        {
            std::int32_t node{NO_SEQUENTIAL_NODE};
            std::int32_t turn{NO_CAPTURE_TURNS};
        };

        inline MilliFunds chainPrize(const SequentialInstance & instance,
                                     std::int32_t node,
                                     std::int32_t turn)
        {
            return columnStreamValue(
                instance.nodeColumns[static_cast<std::size_t>(node)],
                turn,
                instance.horizonTurns);
        }

        struct RowOption
        {
            std::vector<std::int32_t> nodes;
            MilliFunds value{0};
            std::vector<WitnessStep> steps;
        };

        struct EnumerationBudget
        {
            std::int64_t states{0};
            std::int64_t stateCap{0};
            bool truncated{false};

            bool spend()
            {
                if (truncated)
                {
                    return false;
                }
                ++states;
                if (states >= stateCap)
                {
                    truncated = true;
                    return false;
                }
                return true;
            }
        };

        using RowOptionMap = std::map<std::vector<std::int32_t>, RowOption>;

        struct CachedRowEnumeration
        {
            std::vector<RowOption> options;
            std::int64_t statesSpent{0};
        };

        struct SequentialRowOptionSource
        {
            virtual ~SequentialRowOptionSource() = default;
            virtual bool lookup(std::int32_t rowIndex,
                                std::span<const RowOption> & options,
                                std::int64_t & statesSpent) = 0;
            virtual void store(std::int32_t rowIndex,
                               std::span<const RowOption> options,
                               std::int64_t statesSpent) = 0;
#ifdef COW_COORDINATED_REFINEMENT_TESTING
            virtual bool onceCharge(
                std::int32_t,
                std::int64_t statesSpent,
                std::int64_t & chargedStates) const
            {
                chargedStates = statesSpent;
                return false;
            }
            virtual void recordCharge(std::int32_t)
            {
            }
#endif
        };

        void recordOption(RowOptionMap & options,
                          const std::vector<WitnessStep> & steps,
                          MilliFunds value,
                          std::int64_t & itinerariesEnumerated);

        void enumerateChain(const SequentialInstance & instance,
                            const SequentialClassTable & table,
                            EnumerationBudget & budget,
                            RowOptionMap & options,
                            std::vector<WitnessStep> & steps,
                            std::vector<bool> & visited,
                            std::int32_t node,
                            std::int32_t turn,
                            MilliFunds value,
                            std::int64_t & itinerariesEnumerated);

        std::vector<RowOption> enumerateRowOptions(
            const SequentialInstance & instance,
            std::int32_t rowIndex,
            const std::vector<MilliFunds> & enriched,
            EnumerationBudget & budget,
            std::int64_t & itinerariesEnumerated);
    }

    struct SequentialWitnessStep
    {
        std::int32_t node{NO_SEQUENTIAL_NODE};
        std::int32_t turn{NO_CAPTURE_TURNS};
        MilliFunds gain{0};

        friend constexpr bool operator==(
            const SequentialWitnessStep &,
            const SequentialWitnessStep &) = default;
    };

    struct SequentialRowWitness
    {
        std::int32_t row{NO_STOCK_ROW};
        std::vector<SequentialWitnessStep> steps;
        MilliFunds value{0};

        friend bool operator==(const SequentialRowWitness &,
                               const SequentialRowWitness &) = default;
    };

    struct SequentialWarmStart
    {
        std::span<const SequentialRowWitness> witness;
        MilliFunds value{0};
    };

    constexpr std::int64_t sequentialWarmStartWork(std::int64_t rows, std::int64_t nodes)
    {
        // Flag initialization, replay visits and the owned result copy.
        constexpr std::int64_t WITNESS_PASSES = 3;
        constexpr auto maximumRecords = std::numeric_limits<std::int64_t>::max() / WITNESS_PASSES - 1;
        if (rows < 0 || nodes < 0 || rows > maximumRecords || nodes > maximumRecords - rows)
        {
            return -1;
        }
        return WITNESS_PASSES * (rows + nodes + 1);
    }

#ifdef COW_COORDINATED_REFINEMENT_TESTING
    struct SequentialRowPhaseAudit
    {
        std::int32_t row{NO_STOCK_ROW};
        std::int64_t cacheQuotedStates{0};
        std::int64_t cacheChargedStates{0};
        std::int64_t constructionStates{0};
        std::int64_t uniqueOptions{0};
        bool cacheLookup{false};
        bool cacheHit{false};
        bool complete{false};
    };

    struct SequentialRowCatalogAudit
    {
        std::int32_t row{NO_STOCK_ROW};
        std::vector<SequentialDetail::RowOption> options;
    };
#endif

    struct SequentialTierResult
    {
        MilliFunds floorValue{0};
        MilliFunds relaxedValue{0};
        MilliFunds repairValue{0};
        MilliFunds searchValue{0};
        MilliFunds bookedValue{0};
        std::int64_t searchStates{0};
        std::int64_t itinerariesEnumerated{0};
        std::int64_t itineraryOptionsKept{0};
        std::int64_t rowsSearched{0};
        std::int64_t cacheHits{0};
        std::int64_t cacheFallbacks{0};
#ifdef COW_COORDINATED_REFINEMENT_TESTING
        std::int64_t rowCacheLookups{0};
        std::int64_t rowCacheQuotedStates{0};
        std::int64_t rowCacheChargedStates{0};
        std::int64_t rowConstructionStates{0};
        std::int64_t totalUniqueRowOptions{0};
        std::int64_t packingStates{0};
        std::int64_t packingLeaves{0};
        std::int64_t packingPrunes{0};
        std::int64_t packingIncumbentImprovements{0};
        std::int64_t unexploredPackingBranches{0};
        MilliFunds maximumUnexploredPackingBound{0};
#endif
        bool continuationSeen{false};
        bool certificate{false};
        bool searchCompleted{false};
        bool warmStartAccepted{false};
#ifdef COW_COORDINATED_REFINEMENT_TESTING
        bool warmStartSelected{false};
        bool rowOptionDomainsComplete{false};
        bool packingAttempted{false};
        bool packingResidualUpperValid{false};
        std::vector<SequentialRowPhaseAudit> rowPhases;
        std::vector<PropertyStockColumn> nodeColumns;
        std::vector<SequentialRowCatalogAudit> rowCatalogs;
#endif
        std::vector<SequentialRowWitness> witness;
    };

    struct SequentialCostAudit
    {
        bool countOperations{false};
        bool overflow{false};
        std::uint64_t solves{0};
        std::uint64_t packingCalls{0};
        std::uint64_t optionsVisited{0};
        std::uint64_t boundRejectedOptions{0};
        std::uint64_t occupancyProbes{0};
        std::uint64_t conflictingOptions{0};
        std::uint64_t admittedOptions{0};
        std::uint64_t refusedOptions{0};
        std::uint64_t optionsAfterTruncation{0};
        std::uint64_t compatibleBoundCalls{0};
        std::uint64_t compatibleBoundWork{0};
        std::uint64_t compatibleBoundPrunes{0};
        std::uint64_t compatibleBoundIncomplete{0};
        std::int64_t relaxationRepairNanos{0};
        std::int64_t rowOptionsNanos{0};
        std::int64_t packingNanos{0};
        std::int64_t finalWitnessNanos{0};

        void count(std::uint64_t & value)
        {
            if (value == std::numeric_limits<std::uint64_t>::max())
            {
                overflow = true;
            }
            else
            {
                ++value;
            }
        }
    };

    namespace SequentialDetail
    {
        class CostAuditScope final
        {
        public:
            CostAuditScope(SequentialCostAudit* audit, std::int64_t SequentialCostAudit::* field)
                : m_audit(audit), m_field(field)
            {
                if (m_audit != nullptr)
                {
                    m_start = Clock::now();
                }
            }

            ~CostAuditScope()
            {
                finish();
            }

            void finish()
            {
                if (m_audit != nullptr)
                {
                    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        Clock::now() - m_start).count();
                    auto & total = m_audit->*m_field;
                    if (elapsed < 0 || total > std::numeric_limits<std::int64_t>::max() - elapsed)
                    {
                        m_audit->overflow = true;
                    }
                    else
                    {
                        total += elapsed;
                    }
                    m_audit = nullptr;
                }
            }

            CostAuditScope(const CostAuditScope &) = delete;
            CostAuditScope & operator=(const CostAuditScope &) = delete;

        private:
            using Clock = std::chrono::steady_clock;
            SequentialCostAudit* m_audit;
            std::int64_t SequentialCostAudit::* m_field;
            Clock::time_point m_start;
        };

        MilliFunds continuationGain(const SequentialInstance & instance,
                                    const SequentialRow & row,
                                    std::int32_t node);

        struct RelaxedMatch
        {
            std::int32_t row{NO_STOCK_ROW};
            std::int32_t node{NO_SEQUENTIAL_NODE};
            MilliFunds enrichedWeight{0};
        };

        std::vector<WitnessStep> realizeWitness(
            const SequentialInstance & instance,
            const SequentialRow & row,
            std::int32_t head);

        SequentialRowWitness ownedWitness(
            const SequentialInstance & instance,
            const SequentialRow & row,
            std::int32_t rowIndex,
            std::span<const WitnessStep> steps);

        void sortOwnedWitness(
            std::vector<SequentialRowWitness> & witness);

        struct PackedRow
        {
            std::int32_t row{NO_STOCK_ROW};
            std::span<const RowOption> options;
            MilliFunds bestValue{0};
        };

        template<typename Spend>
        inline std::optional<MilliFunds> compatibleRowUpper(
            std::span<const PackedRow> rows, std::size_t depth, MilliFunds value,
            std::span<const std::uint8_t> used, Spend && spend)
        {
            if (depth > rows.size() || value < 0)
            {
                return std::nullopt;
            }
            auto upper = value;
            for (std::size_t row = depth; row < rows.size(); ++row)
            {
                if (!spend())
                {
                    return std::nullopt;
                }
                MilliFunds best = 0;
                for (const auto & option : rows[row].options)
                {
                    if (!spend())
                    {
                        return std::nullopt;
                    }
                    bool free = true;
                    for (const auto node : option.nodes)
                    {
                        if (!spend() || node < 0 || static_cast<std::size_t>(node) >= used.size())
                        {
                            return std::nullopt;
                        }
                        if (used[static_cast<std::size_t>(node)])
                        {
                            free = false;
                            break;
                        }
                    }
                    if (free)
                    {
                        // Row options are ordered by descending value.
                        best = std::max<MilliFunds>(option.value, 0);
                        break;
                    }
                }
                if (upper > std::numeric_limits<MilliFunds>::max() - best)
                {
                    return std::nullopt;
                }
                upper += best;
            }
            return upper;
        }

        enum class IncumbentWitnessSource : std::int8_t
        {
            Untracked,
            Missing,
            Repair,
            Packing,
            WarmStart,
        };

        struct PackSearch
        {
            std::span<const PackedRow> rows;
            std::vector<MilliFunds> suffixBound;
            // Byte flags avoid proxies in hot conflict checks.
            std::vector<std::uint8_t> used;
            EnumerationBudget* pBudget{nullptr};
            MilliFunds incumbent{0};
            MilliFunds relaxedValue{0};
            std::vector<const RowOption*>* pCurrentChoices{nullptr};
            std::vector<const RowOption*>* pBestChoices{nullptr};
            IncumbentWitnessSource witnessSource{IncumbentWitnessSource::Untracked};
#ifdef COW_COORDINATED_REFINEMENT_TESTING
            std::int64_t leaves{0};
            std::int64_t prunes{0};
            std::int64_t incumbentImprovements{0};
            std::int64_t unexploredBranches{0};
            MilliFunds maximumUnexploredBound{0};
#endif
            bool exact{false};
        };

        inline bool canImproveOrWitness(const PackSearch & pack, MilliFunds upper)
        {
            return upper > pack.incumbent ||
                (upper == pack.incumbent && pack.witnessSource == IncumbentWitnessSource::Missing);
        }

        template<bool CountOperations = false, bool CompatibleRows = false>
        inline void packOptionRows(PackSearch & pack,
                                   std::size_t depth,
                                   MilliFunds value,
                                   [[maybe_unused]] SequentialCostAudit* audit = nullptr)
        {
            if constexpr (CountOperations)
            {
                if (audit != nullptr)
                {
                    audit->count(audit->packingCalls);
                }
            }
            if (pack.exact)
            {
                return;
            }
            if (pack.pBudget->truncated)
            {
#ifdef COW_COORDINATED_REFINEMENT_TESTING
                ++pack.unexploredBranches;
                pack.maximumUnexploredBound =
                    std::max(pack.maximumUnexploredBound,
                             value + pack.suffixBound[depth]);
#endif
                return;
            }
            if (depth == pack.rows.size())
            {
#ifdef COW_COORDINATED_REFINEMENT_TESTING
                ++pack.leaves;
#endif
                if (canImproveOrWitness(pack, value))
                {
#ifdef COW_COORDINATED_REFINEMENT_TESTING
                    if (value > pack.incumbent)
                    {
                        ++pack.incumbentImprovements;
                    }
#endif
                    pack.incumbent = value;
                    if (pack.pCurrentChoices != nullptr)
                    {
                        *pack.pBestChoices = *pack.pCurrentChoices;
                        pack.witnessSource = IncumbentWitnessSource::Packing;
                    }
                    if (pack.incumbent == pack.relaxedValue)
                    {
                        pack.exact = true;
                    }
                }
                return;
            }
            if (!canImproveOrWitness(pack, value + pack.suffixBound[depth]))
            {
#ifdef COW_COORDINATED_REFINEMENT_TESTING
                ++pack.prunes;
#endif
                return;
            }
            if constexpr (CompatibleRows)
            {
                if constexpr (CountOperations)
                {
                    audit->count(audit->compatibleBoundCalls);
                }
                const auto upper = compatibleRowUpper(pack.rows, depth, value, pack.used, [&] {
                    if constexpr (CountOperations)
                    {
                        audit->count(audit->compatibleBoundWork);
                    }
                    return pack.pBudget->spend();
                });
                if (!upper)
                {
                    if constexpr (CountOperations)
                    {
                        audit->count(audit->compatibleBoundIncomplete);
                    }
                    if (pack.pBudget->truncated)
                    {
#ifdef COW_COORDINATED_REFINEMENT_TESTING
                        ++pack.unexploredBranches;
                        pack.maximumUnexploredBound = std::max(
                            pack.maximumUnexploredBound, value + pack.suffixBound[depth]);
#endif
                        return;
                    }
                }
                else if (!canImproveOrWitness(pack, *upper))
                {
                    if constexpr (CountOperations)
                    {
                        audit->count(audit->compatibleBoundPrunes);
                    }
#ifdef COW_COORDINATED_REFINEMENT_TESTING
                    ++pack.prunes;
#endif
                    return;
                }
            }
            for (const RowOption & option : pack.rows[depth].options)
            {
                if constexpr (CountOperations)
                {
                    audit->count(audit->optionsVisited);
                    if (pack.pBudget->truncated)
                    {
                        audit->count(audit->optionsAfterTruncation);
                    }
                }
                if (!canImproveOrWitness(pack, value + option.value + pack.suffixBound[depth + 1]))
                {
                    if constexpr (CountOperations)
                    {
                        audit->count(audit->boundRejectedOptions);
                    }
#ifdef COW_COORDINATED_REFINEMENT_TESTING
                    ++pack.prunes;
#endif
                    break;
                }
                bool free = true;
                for (const std::int32_t node : option.nodes)
                {
                    if constexpr (CountOperations)
                    {
                        audit->count(audit->occupancyProbes);
                    }
                    if (pack.used[static_cast<std::size_t>(node)])
                    {
                        free = false;
                        break;
                    }
                }
                if (!free)
                {
                    if constexpr (CountOperations)
                    {
                        audit->count(audit->conflictingOptions);
                    }
                    continue;
                }
                if (!pack.pBudget->spend())
                {
                    if constexpr (CountOperations)
                    {
                        audit->count(audit->refusedOptions);
                    }
#ifdef COW_COORDINATED_REFINEMENT_TESTING
                    ++pack.unexploredBranches;
                    pack.maximumUnexploredBound =
                        std::max(
                            pack.maximumUnexploredBound,
                            value + option.value +
                                pack.suffixBound[depth + 1]);
#endif
                    return;
                }
                if constexpr (CountOperations)
                {
                    audit->count(audit->admittedOptions);
                }
                for (const std::int32_t node : option.nodes)
                {
                    pack.used[static_cast<std::size_t>(node)] = true;
                }
                if (pack.pCurrentChoices != nullptr)
                {
                    (*pack.pCurrentChoices)[depth] = &option;
                }
                packOptionRows<CountOperations, CompatibleRows>(pack, depth + 1, value + option.value, audit);
                for (const std::int32_t node : option.nodes)
                {
                    pack.used[static_cast<std::size_t>(node)] = false;
                }
                if (pack.exact)
                {
                    return;
                }
            }
            if (pack.pCurrentChoices != nullptr)
            {
                (*pack.pCurrentChoices)[depth] = nullptr;
            }
            packOptionRows<CountOperations, CompatibleRows>(pack, depth + 1, value, audit);
        }
    }

    bool replaySequentialWitness(
        const SequentialInstance & instance,
        std::span<const SequentialRowWitness> witness,
        MilliFunds expectedValue);

    // One single-node row per matched row, returned only if it replays at exactly expectedValue.
    std::optional<std::vector<SequentialRowWitness>> replayedFloorWitness(
        const SequentialInstance & instance,
        std::span<const std::int32_t> nodeOfRow,
        MilliFunds expectedValue);

    SequentialTierResult solveSequentialPacking(
        const SequentialInstance & instance,
        MilliFunds floorValue,
        std::int64_t stateCap,
        SequentialDetail::SequentialRowOptionSource* pRowSource = nullptr,
        bool captureWitness = false,
        SequentialWitnessPolicy witnessPolicy = SequentialWitnessPolicy::ImprovementOnly,
        [[maybe_unused]] SequentialTierAuditMode auditMode = SequentialTierAuditMode::Full,
        const SequentialWarmStart* pWarmStart = nullptr,
        SequentialCostAudit* pCostAudit = nullptr,
        SequentialPackingPolicy packingPolicy = SequentialPackingPolicy::LegacySuffix);
}
