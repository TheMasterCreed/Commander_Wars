#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "ai/coordinator/masterassignmentfuture.h"
#include "ai/coordinator/masterplanpricing.h"
#include "ai/coordinator/propertyeconomics.h"
#include "ai/coordinator/propertystockbuilder.h"

namespace Coordinator
{
    enum class ReplyStockStatus : std::int8_t
    {
        Valid,
        InvalidKey,
        PreparationFailed,
        NoPrices,
        Invalid,
        ArithmeticFailure,
        LimitReached,
        ReplayRejected,
        Inverted,
    };

    inline constexpr std::array REPLY_STOCK_STATUS_NAMES{
        "VALID", "INVALID_KEY", "PREPARATION_FAILED", "NO_PRICES", "INVALID", "ARITHMETIC_FAILURE", "LIMIT_REACHED",
        "REPLAY_REJECTED", "INVERTED",
    };

    enum class ReplyStockFloorSource : std::int8_t
    {
        None,
        Prefix,
        Tuner,
    };

    inline constexpr std::array REPLY_STOCK_FLOOR_SOURCE_NAMES{"NONE", "PREFIX", "TUNER"};

    enum class ReplyStockFloorPolish : std::int8_t
    {
        None,
        Unchanged,
        Improved,
        LimitReached,
        Rejected,
    };

    inline constexpr std::array REPLY_STOCK_FLOOR_POLISH_NAMES{"NONE", "UNCHANGED", "IMPROVED", "LIMIT_REACHED",
                                                               "REJECTED"};

    enum class ReplyStockTuneStart : std::int8_t
    {
        Zero,
        InstalledPrices,
    };

    struct ReplyStockPriceInstall
    {
        ReplyStockStatus status{ReplyStockStatus::NoPrices};
        std::uint64_t version{0};
    };

    struct ReplyStockCounters
    {
        std::int64_t actionsAdded{0};
        std::int64_t classesAdded{0};
        std::int64_t classTablesPriced{0};
        std::int64_t rowScans{0};
        std::int64_t tableHits{0};
        std::int64_t rowHits{0};
    };

    struct ReplyStockCeiling
    {
        ReplyStockStatus status{ReplyStockStatus::NoPrices};
        MilliFunds ceiling{0};
        std::uint64_t priceVersion{0};
        ReplyStockCounters counters;
        std::int64_t work{0};
    };

    struct ReplyStockOwned
    {
        ReplyStockStatus status{ReplyStockStatus::InvalidKey};
        MilliFunds owned{0};
    };

    struct ReplyStockFloorCounters
    {
        std::int64_t reusedRows{0};
        std::int64_t prefixRows{0};
        std::int64_t fallbackRows{0};
        std::int64_t emptyRows{0};
        std::int64_t steps{0};
        std::int64_t polishedRows{0};
        std::int64_t adaptedRows{0};
    };

    struct ReplyStockFloor
    {
        ReplyStockStatus status{ReplyStockStatus::NoPrices};
        MilliFunds floor{0};
        ContinuationKey key;
        std::vector<SequentialRowWitness> witness;
        std::uint64_t priceVersion{0};
        ReplyStockFloorCounters counters;
        ReplyStockFloorPolish polish{ReplyStockFloorPolish::None};
        ReplyStockCounters pricing;
        std::int64_t work{0};
    };

    inline constexpr MilliFunds REPLY_STOCK_PARTS_PER_MILLION = 1'000'000;

    // Splitting the division keeps the product from overflowing for any non-negative ceiling.
    constexpr std::optional<MilliFunds> replyStockTargetGap(MilliFunds ceiling, MilliFunds ppm)
    {
        if (ppm < 0 || ppm > REPLY_STOCK_PARTS_PER_MILLION)
        {
            return std::nullopt;
        }
        const MilliFunds base = ceiling < 0 ? 0 : ceiling;
        return base / REPLY_STOCK_PARTS_PER_MILLION * ppm +
            base % REPLY_STOCK_PARTS_PER_MILLION * ppm / REPLY_STOCK_PARTS_PER_MILLION;
    }

    struct ReplyStockTuneLimits
    {
        std::int64_t evaluationWork{0};
        std::int64_t pricingWork{0};
        std::int64_t buildWork{0};
        std::int64_t builds{0};
        MasterPlanPricingLimits limits;
#ifdef COW_COORDINATED_REFINEMENT_TESTING
        std::int64_t preparationWork{0};
#endif
    };

    struct ReplyStockTune
    {
        ReplyStockStatus status{ReplyStockStatus::Invalid};
        ReplyStockTuneStart start{ReplyStockTuneStart::Zero};
        MilliFunds targetGap{0};
        MasterPlanPricingStatus tunerStatus{MasterPlanPricingStatus::Unavailable};
        std::int32_t rounds{0};
        bool stoppedOnTarget{false};
        MilliFunds ceiling{0};
        ReplyStockFloor floor;
        ReplyStockFloorSource floorSource{ReplyStockFloorSource::None};
        ReplyStockTuneLimits limits;
        std::int64_t tunerWork{0};
#ifdef COW_COORDINATED_REFINEMENT_TESTING
        std::int64_t tunerPricingWork{0};
        std::int64_t tunerPreparationWork{0};
        std::int64_t tunerWitnessWork{0};
        MasterPlanWitnessStats witnessStats;
#endif
        std::int64_t work{0};
    };

#ifdef COW_COORDINATED_REFINEMENT_TESTING
    struct DiagnosticPricingModels
    {
        std::size_t classes{0};
        std::vector<std::optional<MasterPlanPricingModel>> models;
        // The built catalog, its action rows as built and before any captured node is cleared.
        std::shared_ptr<const MasterFutureCatalog> catalog;
        LaterListMeasure laterList;
    };
#endif

    // Prices our side of one turn's reply keys on a private copy of the field; never touches a live session.
    class ReplyStockContext final
    {
    public:
        explicit ReplyStockContext(const PropertyStockField & field,
            std::int64_t allowance = std::numeric_limits<std::int64_t>::max(),
            std::span<const MobilityCostGrid> projectedGrids = {}, std::span<const int> gridOfUnit = {});

        bool valid() const
        {
            return m_valid;
        }

        ReplyStockPriceInstall installPrices(std::span<const MilliFunds> prices);
        ReplyStockCeiling ceiling(const ContinuationKey & key);
        ReplyStockOwned owned(const ContinuationKey & key);
        ReplyStockFloor floor(const ContinuationKey & key, const ReplyStockFloor * reference = nullptr,
                              std::span<const std::uint8_t> blockedNodes = {}, bool claimPartialCaptures = false);
        // Needs no prices: a witness's value depends only on the key's rows.
        ReplyStockFloor replayWitness(const ContinuationKey & key, std::span<const SequentialRowWitness> witness);
        ReplyStockTune tune(const ContinuationKey & key, std::int32_t rounds,
                            ReplyStockTuneStart start = ReplyStockTuneStart::Zero,
                            const ReplyStockFloor * reference = nullptr, MilliFunds targetGap = 0);

        std::size_t nodeCount() const
        {
            return m_nodeSlots.size();
        }

        std::size_t classCount() const
        {
            return m_classTables.size();
        }

        std::size_t actionCount() const
        {
            return m_actions.size();
        }

        std::size_t rowCount() const
        {
            return m_dayRows.size();
        }

        std::uint64_t priceVersion() const
        {
            return m_priceVersion;
        }

        // Any price installation, including the one tune makes, invalidates this view.
        std::span<const MilliFunds> installedPrices() const
        {
            return m_prices;
        }

        std::int64_t work() const
        {
            return m_meter.stats().granted;
        }

        MilliFunds enemyOptimum() const
        {
            return m_field ? m_field->enemyOptimum() : 0;
        }

        TilePoint nodeTile(std::size_t node) const
        {
            if (!m_field || node >= m_nodeSlots.size()) return INVALID_TILE;
            return m_field->m_columnTiles[static_cast<std::size_t>(m_nodeSlots[node])];
        }

        OwnerSign nodeOwner(std::size_t node) const
        {
            return node < m_nodeColumns.size() ? m_nodeColumns[node].ownerBefore : OwnerSign::Neutral;
        }

        bool enemyClaimsNeutralBeforeUs(std::size_t node,
                                        std::span<const std::int32_t> killedEnemyKnowledge = {}) const;

        MilliFunds futureFactorySpawnGain(const ContinuationKey & key, const ReplyStockFloor & floor,
                                          std::span<const PropertyFacts> properties, std::int32_t observerId,
                                          std::span<const std::uint8_t> blockedNodes = {}) const;

    private:
        struct PricedRow
        {
            MilliFunds upper{0};
            std::vector<std::int32_t> chain;
        };

        struct ActionEntry
        {
            SequentialRow row;
            std::int32_t capturedColumn{NO_STOCK_COLUMN};
            std::int32_t capturedNode{NO_SEQUENTIAL_NODE};
            std::optional<PricedRow> priced;
        };

        struct EnemyClaim
        {
            std::int32_t turns{0};
            std::size_t row{0};
            std::size_t col{0};

            friend constexpr auto operator<=>(const EnemyClaim &, const EnemyClaim &) = default;
        };

        struct KilledRowsHash
        {
            static constexpr std::size_t HASH_MIX = 0x9e3779b97f4a7c15ULL;
            static constexpr std::size_t HASH_SHIFT = 6;

            std::size_t operator()(const std::vector<std::size_t> & rows) const noexcept
            {
                std::size_t h = rows.size() * HASH_MIX;
                for (const std::size_t r : rows)
                {
                    h ^= r + HASH_MIX + (h << HASH_SHIFT) + (h >> 2);
                }
                return h;
            }
        };

        ReplyStockStatus extend(const ContinuationKey & key, ReplyStockCounters & counters);
        ReplyStockStatus claimKey(const ContinuationKey & key, std::vector<bool> & capturedNodes,
                                  std::vector<bool> & acting, std::span<const std::uint8_t> blockedNodes = {}) const;
        ReplyStockStatus keyInstance(const ContinuationKey & key, SequentialInstance & instance,
                                     std::span<const std::uint8_t> blockedNodes = {}) const;
        ReplyStockStatus syncScratchInstance(const ContinuationKey & key,
                                             std::span<const std::uint8_t> blockedNodes = {});
        bool prepareScratchForcedModel(const ContinuationKey & key,
                                       std::span<const std::uint8_t> blockedNodes = {});
        ReplyStockStatus composeCeiling(const ContinuationKey & key, ReplyStockCeiling & result);
        ReplyStockStatus composeFloor(const ContinuationKey & key, const ReplyStockFloor * reference,
                                      ReplyStockFloor & result, std::span<const std::uint8_t> blockedNodes = {},
                                      bool claimPartialCaptures = false);
        ReplyStockStatus tuneKey(const ContinuationKey & key, std::int32_t rounds, const ReplyStockFloor * reference,
                                 ReplyStockTune & result);
        std::optional<MasterPlanPricingModel> forcedModel(const ContinuationKey & key,
                                                          std::span<const std::uint8_t> blockedNodes = {}) const;
        ReplyStockStatus tuneLimits(const MasterPlanPricingModel & model, std::int32_t rounds,
                                    ReplyStockTuneLimits & result);
        bool chargeFloor(std::size_t work);
        ReplyStockStatus publishFloor(const SequentialInstance & instance,
                                      std::span<const SequentialRowWitness> source, ReplyStockFloor & result);
        void polishFloor(const ContinuationKey & key, const SequentialInstance & instance,
                         const std::vector<bool> & reused, ReplyStockFloor & result,
                         std::span<const std::uint8_t> blockedNodes = {});
        ReplyStockStatus rowUpper(const SequentialRow & row, std::optional<PricedRow> & cached,
                                  ReplyStockCounters & counters);
        ReplyStockStatus priceClass(std::int32_t classIndex, ReplyStockCounters & counters);

        std::unique_ptr<PropertyStockField> m_field;
        std::vector<std::int32_t> m_nodeSlots;
        std::vector<std::int32_t> m_nodeOfSlot;
        std::vector<PropertyStockColumn> m_nodeColumns;
        std::vector<SequentialClassKey> m_classKeys;
        std::vector<SequentialClassTable> m_classTables;
        std::vector<std::int32_t> m_classOfRow;
        std::vector<SequentialRow> m_dayRows;
        std::vector<std::int32_t> m_minOurDayTurn;
        std::vector<std::int32_t> m_enemyRowByKnowledge;
        std::vector<EnemyClaim> m_allEnemyClaims;
        std::vector<std::int32_t> m_baseClaimedEnemyTurn;
        mutable std::uint64_t m_lastKilledMask{0};
        mutable const std::vector<std::int32_t>* m_pLastClaimedTurn{nullptr};
        mutable std::unordered_map<std::uint64_t, std::vector<std::int32_t>> m_claimedEnemyTurnByMask;
        mutable std::unordered_map<std::vector<std::size_t>, std::vector<std::int32_t>, KilledRowsHash>
            m_claimedEnemyTurnByRows;
        std::unordered_map<CanonicalPlanActionKey, ActionEntry, CanonicalPlanActionKeyHash> m_actions;
        std::vector<MilliFunds> m_prices;
        std::uint64_t m_priceVersion{0};
        std::vector<MasterFuturePricedClass> m_pricedClasses;
        std::vector<bool> m_classPriced;
        std::vector<std::optional<PricedRow>> m_pricedDayRows;
        SequentialInstance m_scratchInstance;
        MasterPlanPricingModel m_scratchForcedModel;
        RefinementLedger m_meter;
        bool m_valid{false};
    };
}
