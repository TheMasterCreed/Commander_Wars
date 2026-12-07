#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <span>
#include <utility>
#include <vector>

#include "ai/coordinator/candidatebundle.h"
#include "ai/coordinator/ownactionmeasurement.h"
#include "ai/coordinator/replyfacts.h"

namespace Coordinator
{
    // Contiguous sorted int-key map eliminating per-node std::map heap allocations on hot reply paths.
    template <typename V>
    class FlatIntMap
    {
    public:
        using Entry = std::pair<int, V>;
        using value_type = Entry;
        using iterator = typename std::vector<Entry>::iterator;
        using const_iterator = typename std::vector<Entry>::const_iterator;

        FlatIntMap() = default;
        FlatIntMap(std::initializer_list<Entry> init)
        {
            m_data.reserve(init.size());
            for (const auto & kv : init)
                (*this)[kv.first] = kv.second;
        }

        iterator begin() noexcept { return m_data.begin(); }
        iterator end() noexcept { return m_data.end(); }
        const_iterator begin() const noexcept { return m_data.begin(); }
        const_iterator end() const noexcept { return m_data.end(); }
        bool empty() const noexcept { return m_data.empty(); }
        std::size_t size() const noexcept { return m_data.size(); }
        void clear() noexcept { m_data.clear(); }
        void reserve(std::size_t n) { m_data.reserve(n); }

        iterator find(int key)
        {
            const auto it = lowerBound(key);
            return (it != m_data.end() && it->first == key) ? it : m_data.end();
        }

        const_iterator find(int key) const
        {
            const auto it = lowerBound(key);
            return (it != m_data.end() && it->first == key) ? it : m_data.end();
        }

        bool contains(int key) const { return find(key) != m_data.end(); }

        V & operator[](int key)
        {
            const auto it = lowerBound(key);
            if (it != m_data.end() && it->first == key)
                return it->second;
            return m_data.emplace(it, key, V{})->second;
        }

        V & at(int key)
        {
            const auto it = find(key);
            assert(it != m_data.end());
            return it->second;
        }

        const V & at(int key) const
        {
            const auto it = find(key);
            assert(it != m_data.end());
            return it->second;
        }

        template <typename... Args>
        std::pair<iterator, bool> emplace(int key, Args &&... args)
        {
            const auto it = lowerBound(key);
            if (it != m_data.end() && it->first == key)
                return {it, false};
            return {m_data.emplace(it, key, V(std::forward<Args>(args)...)), true};
        }

        template <typename... Args>
        std::pair<iterator, bool> try_emplace(int key, Args &&... args)
        {
            return emplace(key, std::forward<Args>(args)...);
        }

        bool operator==(const FlatIntMap & other) const = default;

    private:
        iterator lowerBound(int key)
        {
            return std::lower_bound(
                m_data.begin(), m_data.end(), key,
                [](const value_type & entry, int k) noexcept { return entry.first < k; });
        }

        const_iterator lowerBound(int key) const
        {
            return std::lower_bound(
                m_data.begin(), m_data.end(), key,
                [](const value_type & entry, int k) noexcept { return entry.first < k; });
        }

        std::vector<value_type> m_data;
    };

    struct PlanReplyAction
    {
        const CandidateBundle* pCandidate{nullptr};
        std::int32_t engineUnitId{NO_UNIT};
        std::int32_t actionIndex{NO_ACTION};
    };

    constexpr std::size_t NO_FAILED_ACTION = static_cast<std::size_t>(-1);

    // targets runs parallel to entries; when incomplete, own.status says why failedAction could not be measured.
    struct ResolvedPlanReply
    {
        bool complete{false};
        std::vector<PlanReplyEntry> entries;
        std::vector<ReplyTargetFacts> targets;
        OwnActionMeasurement own;
        FlatIntMap<std::int32_t> startHp;
        std::size_t failedAction{NO_FAILED_ACTION};
    };

    namespace ReplyPredictionDetail
    {
        // shots runs parallel to tile->shooters, so every listed shooter needs its shot.
        inline bool resolvable(const PlanReplyAction & action)
        {
            if (action.pCandidate == nullptr || action.pCandidate->replyFacts == nullptr)
            {
                return false;
            }
            const ReplyFacts & facts = *action.pCandidate->replyFacts;
            return facts.tile != nullptr && facts.shots.size() >= facts.tile->shooters.size();
        }

        ResolvedPlanReply refused(StockQuoteStatus status, std::size_t failedAction);
    }

    // Every action moves its unit; call only once every action is resolvable.
    PlannedOccupancy planReplyOccupancy(std::span<const PlanReplyAction> actions, const ReplyBoard & board);
    // actions arrive live and in execution order; anything the own-action measurement cannot take leaves it incomplete.
    ResolvedPlanReply resolvePlanReply(std::span<const PlanReplyAction> actions, const ReplyBoard & board,
                                       const OwnFireAt *fireAt = nullptr,
                                       std::span<const ObservedReplyDefender> spent = {});
    PlanReplyRun runResolvedPlanReply(const ResolvedPlanReply & resolved);
    PlanReplyPrediction planReplyPrediction(const ResolvedPlanReply & resolved, const PlanReplyRun & run);
    PlanReplyPrediction predictPlanReply(std::span<const PlanReplyAction> actions, const ReplyBoard & board);
}
