#include "ai/coordinator/refinementledger.h"

#include <algorithm>
#include <cassert>
#include <limits>

namespace Coordinator
{
    RefinementLedger::WorkLimit::WorkLimit(RefinementLedger & ledger, std::int64_t maximum)
        : m_ledger(ledger), m_previous(ledger.m_workLimit)
    {
        auto allowed = std::max<std::int64_t>(maximum, 0);
        if (m_previous)
        {
            allowed = std::min(allowed, m_previous->second - (ledger.m_stats.granted - m_previous->first));
        }
        ledger.m_workLimit = std::pair{ledger.m_stats.granted, allowed};
    }

    RefinementLedger::WorkLimit::~WorkLimit()
    {
        m_ledger.m_workLimit = m_previous;
    }

    bool RefinementLedger::open(std::int64_t total)
    {
        if (total < 0 || m_workLimit)
        {
            return false;
        }
        m_stats = RefinementLedgerStats{};
        m_stats.total = total;
        m_balance = total;
        m_grants.clear();
        m_lastRefusal.reset();
        assertConservation();
        return true;
    }

    GrantId RefinementLedger::draw(std::int64_t states, RefinementWork work)
    {
        if (!canReserve(states, work, true))
        {
            return NO_GRANT;
        }
        m_grants.push_back(GrantRecord{states, 0, work});
        reserve(states, work);
        assertConservation();
        return static_cast<GrantId>(m_grants.size() - 1);
    }

    bool RefinementLedger::consume(std::int64_t states, RefinementWork work)
    {
        if (!canReserve(states, work, false))
        {
            return false;
        }
        reserve(states, work);
        m_stats.consumed += states;
        assertConservation();
        return true;
    }

    bool RefinementLedger::refund(GrantId grant, std::int64_t states)
    {
        if (grant < 0 || static_cast<std::size_t>(grant) >= m_grants.size() || states < 0)
        {
            recordRefundClamp();
            return false;
        }
        GrantRecord & record = m_grants[static_cast<std::size_t>(grant)];
        const std::int64_t outstanding = record.granted - record.refunded;
        if (states > outstanding)
        {
            recordRefundClamp();
            return false;
        }
        record.refunded += states;
        m_balance += states;
        m_stats.refunded += states;
        m_stats.refundedByWork[static_cast<std::size_t>(record.work)] += states;
        assertConservation();
        return true;
    }

    std::int64_t RefinementLedger::available() const
    {
        if (!m_workLimit)
        {
            return m_balance;
        }
        const std::int64_t limitRemaining = std::max<std::int64_t>(
            m_workLimit->second - (m_stats.granted - m_workLimit->first), 0);
        return std::min(m_balance, limitRemaining);
    }

    std::int64_t RefinementLedger::outstandingGranted() const
    {
        std::int64_t total = m_stats.consumed;
        for (const GrantRecord & record : m_grants)
        {
            const std::int64_t outstanding = record.granted - record.refunded;
            assert(outstanding >= 0);
            assert(outstanding <= m_stats.total - total);
            total += outstanding;
        }
        return total;
    }

    bool RefinementLedger::canReserve(std::int64_t states, RefinementWork work, bool needsRecord)
    {
        const auto workValue = static_cast<std::int32_t>(work);
        if (states < 0 || workValue < 0 ||
            workValue >= static_cast<std::int32_t>(REFINEMENT_WORK_CLASSES))
        {
            return false;
        }
        if (states > m_balance ||
            (m_workLimit && states > m_workLimit->second - (m_stats.granted - m_workLimit->first)) ||
            states > std::numeric_limits<std::int64_t>::max() - m_stats.granted ||
            (needsRecord && m_grants.size() > static_cast<std::size_t>(std::numeric_limits<GrantId>::max())))
        {
            recordRefusal(states, work, needsRecord);
            assertConservation();
            return false;
        }
        return true;
    }

    void RefinementLedger::reserve(std::int64_t states, RefinementWork work)
    {
        m_balance -= states;
        m_stats.granted += states;
        m_stats.grantedByWork[static_cast<std::size_t>(work)] += states;
    }

    void RefinementLedger::recordRefusal(std::int64_t states, RefinementWork work, bool refundable)
    {
        auto reason = RefinementRefusalReason::GrantCapacity;
        if (states > m_balance ||
            (m_workLimit && states > m_workLimit->second - (m_stats.granted - m_workLimit->first)))
        {
            reason = RefinementRefusalReason::Balance;
        }
        else if (states > std::numeric_limits<std::int64_t>::max() - m_stats.granted)
        {
            reason = RefinementRefusalReason::AccountingOverflow;
        }
        m_lastRefusal = RefinementRefusal{work, reason, states, m_balance, refundable};
        const auto slot = static_cast<std::size_t>(work);
        if (m_stats.refusals < std::numeric_limits<std::int64_t>::max())
        {
            ++m_stats.refusals;
        }
        if (m_stats.refusalsByWork[slot] < std::numeric_limits<std::int64_t>::max())
        {
            ++m_stats.refusalsByWork[slot];
        }
    }

    void RefinementLedger::recordRefundClamp()
    {
        if (m_stats.refundClamps < std::numeric_limits<std::int64_t>::max())
        {
            ++m_stats.refundClamps;
        }
    }

    void RefinementLedger::assertConservation() const
    {
        const std::int64_t spent = m_stats.spent();
        assert(m_stats.total >= 0);
        assert(m_balance >= 0 && m_balance <= m_stats.total);
        assert(spent >= 0 && spent <= m_stats.total);
        assert(m_stats.consumed >= 0 && m_stats.consumed <= spent);
        assert(m_balance == m_stats.total - spent);
        assert(outstandingGranted() == spent);
    }
}
