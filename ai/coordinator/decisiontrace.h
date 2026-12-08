#pragma once

#include <cstdint>
#include <memory>
#include <span>

#include <QString>
#include <QStringList>

#include "ai/coordinator/coordinatorcommon.h"
#include "ai/coordinator/ownershipschedule.h"
#include "ai/coordinator/turnplan.h"

namespace Coordinator
{
    struct DecisionTraceIdentity
    {
        std::int32_t day{0};
        std::int32_t playerId{NO_OWNER};
        std::uint64_t planSequence{0};
        std::int32_t horizonTurns{0};
    };

    class DecisionTrace
    {
    public:
        virtual ~DecisionTrace() = default;

        virtual bool candidateDetailsEnabled() const = 0;
        virtual bool stockDetailsEnabled() const = 0;
        virtual void record(const QString & category, const QString & fields) = 0;
        virtual bool flush() = 0;
    };

    bool appendTraceRecords(const QString & path, const QStringList & lines);
    bool planningTimingAuditEnabled();
    std::unique_ptr<DecisionTrace> openDecisionTrace(
        const DecisionTraceIdentity & identity,
        const QString & filePath,
        bool candidateDetails,
        bool stockDetails);
    enum class PlanningTimingKind { Phases, Call };
    void writePlanningTimingAudit(
        const DecisionTraceIdentity & identity,
        const QString & filePath,
        const QString & fields,
        PlanningTimingKind kind);

    QString traceBool(bool value);
    QString traceTile(const TilePoint & tile);
    QString tracePath(std::span<const TilePoint> path);
    QString traceIndices(std::span<const std::int32_t> indices);
    QString traceBundleKind(PlanBundleKind kind);
    QString traceOwnerSign(OwnerSign owner);
    QString traceReservationResult(ReservationResult result);
    QString tracePlanActionState(PlanActionState state);
}
