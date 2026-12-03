#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "ai/coordinator/coordinatorcommon.h"

namespace Coordinator
{
    enum class RefinementWork : std::int8_t
    {
        MandatoryPrecompute,
        OurAdmission,
        EnemyEntry,
        SearchSlice,
        PackingDualCertificate,
        MasterPreparation,
        MasterExpansion,
        MasterBoundScan,
        MasterDualOptimization,
        MasterDualVerification,
        MasterValuation,
        MasterWitness,
        MasterReplay,
        MasterInstallation,
        Count,
    };

    constexpr std::size_t REFINEMENT_WORK_CLASSES =
        static_cast<std::size_t>(RefinementWork::Count);

    using GrantId = std::int32_t;
    constexpr GrantId NO_GRANT = -1;

    enum class RefinementRefusalReason : std::int8_t
    {
        Balance,
        AccountingOverflow,
        GrantCapacity,
    };

    struct RefinementRefusal
    {
        RefinementWork work;
        RefinementRefusalReason reason;
        std::int64_t requested;
        std::int64_t balance;
        bool refundable;

        bool operator==(const RefinementRefusal &) const = default;
    };

    struct RefinementLedgerStats
    {
        std::int64_t total{0};
        std::int64_t granted{0};
        std::int64_t refunded{0};
        std::int64_t consumed{0};
        std::int64_t refusals{0};
        std::int64_t refundClamps{0};
        std::array<std::int64_t, REFINEMENT_WORK_CLASSES> grantedByWork{};
        std::array<std::int64_t, REFINEMENT_WORK_CLASSES> refundedByWork{};
        std::array<std::int64_t, REFINEMENT_WORK_CLASSES> refusalsByWork{};

        bool operator==(const RefinementLedgerStats &) const = default;

        std::int64_t spent() const
        {
            return granted - refunded;
        }
    };

    class RefinementLedger
    {
    public:
        class WorkLimit final
        {
        public:
            WorkLimit(RefinementLedger & ledger, std::int64_t maximum);
            ~WorkLimit();

            WorkLimit(const WorkLimit &) = delete;
            WorkLimit & operator=(const WorkLimit &) = delete;

        private:
            RefinementLedger & m_ledger;
            std::optional<std::pair<std::int64_t, std::int64_t>> m_previous;
        };

        bool open(std::int64_t total);
        GrantId draw(std::int64_t states, RefinementWork work);
        bool consume(std::int64_t states, RefinementWork work);
        bool refund(GrantId grant, std::int64_t states);

        std::int64_t balance() const
        {
            return m_balance;
        }

        std::int64_t available() const;

        bool exhausted() const
        {
            return m_balance == 0;
        }

        std::int64_t outstandingGranted() const;

        const RefinementLedgerStats & stats() const
        {
            return m_stats;
        }

        const std::optional<RefinementRefusal> & lastRefusal() const
        {
            return m_lastRefusal;
        }

        std::size_t retainedGrantCount() const
        {
            return m_grants.size();
        }

        std::size_t refundableStorageBytes() const
        {
            return m_grants.capacity() * sizeof(GrantRecord);
        }

    private:
        bool canReserve(std::int64_t states, RefinementWork work, bool needsRecord);
        void reserve(std::int64_t states, RefinementWork work);
        void recordRefusal(std::int64_t states, RefinementWork work, bool refundable);
        void recordRefundClamp();
        void assertConservation() const;

        struct GrantRecord
        {
            std::int64_t granted{0};
            std::int64_t refunded{0};
            RefinementWork work{RefinementWork::MandatoryPrecompute};
        };

        std::int64_t m_balance{0};
        std::vector<GrantRecord> m_grants;
        RefinementLedgerStats m_stats;
        std::optional<RefinementRefusal> m_lastRefusal;
        std::optional<std::pair<std::int64_t, std::int64_t>> m_workLimit;
    };
}
