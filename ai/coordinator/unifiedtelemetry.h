#pragma once

#include <QJsonArray>
#include <QJsonObject>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <set>
#include <utility>
#include <vector>

#include "ai/coordinator/combatforecast.h"
#include "ai/coordinator/coordinatorcommon.h"
#include "ai/coordinator/economicledger.h"
#include "ai/coordinator/masterassignmentproblem.h"
#include "ai/coordinator/replypassevaluation.h"
#include "ai/coordinator/unifiedteamvalue.h"

namespace Coordinator
{
    struct DecisionTraceIdentity;

    using Cell = std::pair<int, int>;

    // Capacity is a count of legal purchases sharing one treasury, never a monetary term.
    struct PurchaseWindow
    {
        std::vector<std::pair<MilliFunds, Cell>> sitesByCost;
        MilliFunds treasury{0};
        int unitSlots{0};

        int affordable(const std::set<Cell> & occupied, int available) const;
    };

    struct PurchaseBoundary
    {
        std::set<Cell> occupied;
        int available{0};
        std::vector<std::pair<int, TilePoint>> defenders;
    };

    struct FastBuildSlots
    {
        static constexpr std::size_t INLINE_SITE_CAP = 64;

        const MasterAssignmentProblem * problem{nullptr};
        const CombatTerrain * terrain{nullptr};
        const PurchaseWindow * window{nullptr};
        int width{0};
        int height{0};
        bool useFallback{false};
        std::vector<std::int16_t> siteIndexAtGrid;
        std::vector<std::pair<int, std::int16_t>> nonActorUnitsOnSites;

        FastBuildSlots(const MasterAssignmentProblem & prob, const CombatTerrain & terr, const PurchaseWindow & win);
        int count(const ReplyPassEvaluation & eval) const;
    };

    class ScopedProfileLogger final
    {
    public:
        using Clock = std::chrono::steady_clock;

        explicit ScopedProfileLogger(const char * profilePath);
        ~ScopedProfileLogger();

        ScopedProfileLogger(const ScopedProfileLogger &) = delete;
        ScopedProfileLogger & operator=(const ScopedProfileLogger &) = delete;

        bool enabled() const
        {
            return m_enabled;
        }

        void markTerrain();
        void markProd();
        void markRef();
        void markSearch();
        void markFinal();

    private:
        double elapsedMsAndReset();

        const char * m_profilePath{nullptr};
        bool m_enabled{false};
        Clock::time_point m_phaseStart{};
        double m_terrainMs{0.0};
        double m_prodMs{0.0};
        double m_refMs{0.0};
        double m_searchMs{0.0};
        double m_finalMs{0.0};
    };

    QJsonArray tileJson(TilePoint point);
    QJsonObject unifiedScoreToJson(const UnifiedTeamScore & s);
    PurchaseBoundary purchaseBoundary(const MasterAssignmentProblem & problem, const CombatTerrain & terrain,
                                      const ReplyPassEvaluation & team, int available);
    QJsonObject buildPhysicalTeamJson(const DecisionTraceIdentity & identity, const MasterAssignmentProblem & problem,
                                      int horizonTurns, const ReplyPassEvaluation & team, CombatFireOrder fire,
                                      const QJsonObject & receipt);
}
