#include "ai/coordinator/decisiontrace.h"

#include <utility>

#include <QByteArray>
#include <QFile>
#include <QIODevice>
#include <QLatin1StringView>
#include <QMutex>
#include <QMutexLocker>
#include <QStringList>
#include <QtDebug>
#include <QtEnvironmentVariables>

#include "ai/coordinator/bundlevaluation.h"
#include "ai/coordinator/ownershipschedule.h"
#include "ai/coordinator/turnplan.h"

namespace
{
    struct TraceFileState
    {
        QMutex mutex;
        QStringList initializedPaths;
        QStringList failedPaths;
    };

    TraceFileState & traceFileState()
    {
        static TraceFileState state;
        return state;
    }

    QString formatTraceLine(
        const Coordinator::DecisionTraceIdentity & identity,
        const QString & category,
        const QString & fields)
    {
        QString line =
            QStringLiteral("[COORD][%1] day=%2 player=%3 ai=COORDINATED rng=unused plan=%4 horizon=%5")
                .arg(category)
                .arg(identity.day)
                .arg(identity.playerId)
                .arg(identity.planSequence)
                .arg(identity.horizonTurns);
        if (!fields.isEmpty())
        {
            line += QLatin1Char(' ');
            line += fields;
        }
        return line;
    }

    bool writeTraceLines(const QString & path, const QStringList & lines)
    {
        TraceFileState & state = traceFileState();
        QMutexLocker lock(&state.mutex);
        if (state.failedPaths.contains(path))
        {
            return false;
        }
        const bool initialized = state.initializedPaths.contains(path);
        QFile file(path);
        QIODevice::OpenMode mode = QIODevice::WriteOnly | QIODevice::Text;
        mode |= initialized ? QIODevice::Append : QIODevice::Truncate;
        if (!file.open(mode))
        {
            qWarning("Failed to open decision trace file '%s': %s",
                     qUtf8Printable(path),
                     qUtf8Printable(file.errorString()));
            state.failedPaths.push_back(path);
            return false;
        }
        QByteArray payload;
        for (const QString & line : lines)
        {
            payload += line.toUtf8();
            payload += '\n';
        }
        if (file.write(payload) != payload.size() || !file.flush())
        {
            qWarning("Failed to write decision trace file '%s': %s",
                     qUtf8Printable(path),
                     qUtf8Printable(file.errorString()));
            state.failedPaths.push_back(path);
            return false;
        }
        if (!initialized)
        {
            state.initializedPaths.push_back(path);
        }
        return true;
    }

    class FileDecisionTrace final : public Coordinator::DecisionTrace
    {
    public:
        FileDecisionTrace(
            Coordinator::DecisionTraceIdentity identity,
            QString path,
            bool candidateDetails,
            bool stockDetails)
            : m_identity(identity),
              m_path(std::move(path)),
              m_candidateDetails(candidateDetails),
              m_stockDetails(stockDetails)
        {
        }

        bool candidateDetailsEnabled() const override
        {
            return m_active && m_candidateDetails;
        }

        bool stockDetailsEnabled() const override
        {
            return m_active && m_stockDetails;
        }

        void record(const QString & category, const QString & fields) override
        {
            if (!m_active)
            {
                return;
            }
            m_pendingLines.push_back(formatTraceLine(m_identity, category, fields));
        }

        bool flush() override
        {
            if (!m_active || m_pendingLines.isEmpty())
            {
                return m_active;
            }
            const bool wrote = writeTraceLines(m_path, m_pendingLines);
            m_pendingLines.clear();
            m_active = wrote;
            return wrote;
        }

    private:
        Coordinator::DecisionTraceIdentity m_identity;
        QString m_path;
        QStringList m_pendingLines;
        bool m_candidateDetails{false};
        bool m_stockDetails{false};
        bool m_active{true};
    };
}

bool Coordinator::appendTraceRecords(const QString & path, const QStringList & lines)
{
    return writeTraceLines(path, lines);
}

bool Coordinator::planningTimingAuditEnabled()
{
#if defined(GAMEDEBUG) || defined(COW_COORDINATED_REFINEMENT_TESTING)
    return qEnvironmentVariable("COW_COORDINATED_TIMING_AUDIT") == QLatin1StringView("1");
#else
    return false;
#endif
}

std::unique_ptr<Coordinator::DecisionTrace>
Coordinator::openDecisionTrace(
    const DecisionTraceIdentity & identity,
    const QString & filePath,
    bool candidateDetails,
    bool stockDetails)
{
#ifdef GAMEDEBUG
    if (filePath.isEmpty() || !writeTraceLines(filePath, QStringList{}))
    {
        return nullptr;
    }
    return std::make_unique<FileDecisionTrace>(identity, filePath, candidateDetails, stockDetails);
#else
    static_cast<void>(identity);
    static_cast<void>(filePath);
    static_cast<void>(candidateDetails);
    static_cast<void>(stockDetails);
    return nullptr;
#endif
}

void Coordinator::writePlanningTimingAudit(
    const DecisionTraceIdentity & identity,
    const QString & filePath,
    const QString & fields,
    PlanningTimingKind kind)
{
#if defined(GAMEDEBUG) || defined(COW_COORDINATED_REFINEMENT_TESTING)
    if (!planningTimingAuditEnabled() || filePath.isEmpty())
    {
        return;
    }
    const QString category = kind == PlanningTimingKind::Call
        ? QStringLiteral("PLANNING_CALL")
        : QStringLiteral("PHASE_TIMING");
    writeTraceLines(filePath, QStringList{formatTraceLine(identity, category, fields)});
#else
    static_cast<void>(identity);
    static_cast<void>(filePath);
    static_cast<void>(fields);
    static_cast<void>(kind);
#endif
}

QString Coordinator::traceBool(bool value)
{
    return value ? QStringLiteral("true") : QStringLiteral("false");
}

QString Coordinator::traceTile(const TilePoint & tile)
{
    return QStringLiteral("(%1,%2)").arg(tile.x).arg(tile.y);
}

QString Coordinator::tracePath(std::span<const TilePoint> path)
{
    QString text;
    for (std::size_t slot = 0; slot < path.size(); ++slot)
    {
        if (slot > 0)
        {
            text += QLatin1StringView("->");
        }
        text += traceTile(path[slot]);
    }
    return text;
}

QString Coordinator::traceIndices(std::span<const std::int32_t> indices)
{
    QString text;
    for (std::size_t slot = 0; slot < indices.size(); ++slot)
    {
        if (slot > 0)
        {
            text += QLatin1Char(',');
        }
        text += QString::number(indices[slot]);
    }
    return text;
}

QString Coordinator::traceBundleKind(PlanBundleKind kind)
{
    switch (kind)
    {
        case PlanBundleKind::Wait:
            return QStringLiteral("WAIT");
        case PlanBundleKind::Move:
            return QStringLiteral("POSITIONAL");
        case PlanBundleKind::Fire:
            return QStringLiteral("FIRE");
        case PlanBundleKind::MoveAndFire:
            return QStringLiteral("MOVE_AND_FIRE");
        case PlanBundleKind::Capture:
            return QStringLiteral("CAPTURE");
        case PlanBundleKind::MoveAndCapture:
            return QStringLiteral("MOVE_AND_CAPTURE");
        case PlanBundleKind::Service:
            return QStringLiteral("SERVICE");
        case PlanBundleKind::MoveAndService:
            return QStringLiteral("MOVE_AND_SERVICE");
        case PlanBundleKind::Compound:
            return QStringLiteral("COMPOUND");
    }
    return QStringLiteral("UNKNOWN");
}

QString Coordinator::traceOwnerSign(OwnerSign owner)
{
    switch (owner)
    {
        case OwnerSign::Enemy:
            return QStringLiteral("ENEMY");
        case OwnerSign::Neutral:
            return QStringLiteral("NEUTRAL");
        case OwnerSign::Ours:
            return QStringLiteral("OURS");
    }
    return QStringLiteral("UNKNOWN");
}

QString Coordinator::traceReservationResult(ReservationResult result)
{
    switch (result)
    {
        case ReservationResult::Granted:
            return QStringLiteral("GRANTED");
        case ReservationResult::Conflict:
            return QStringLiteral("CONFLICT");
        case ReservationResult::Overkill:
            return QStringLiteral("OVERKILL");
        case ReservationResult::StaleTarget:
            return QStringLiteral("STALE_TARGET");
        case ReservationResult::Invalid:
            return QStringLiteral("INVALID");
    }
    return QStringLiteral("UNKNOWN");
}

QString Coordinator::tracePlanActionState(PlanActionState state)
{
    switch (state)
    {
        case PlanActionState::Pending:
            return QStringLiteral("PENDING");
        case PlanActionState::Blocked:
            return QStringLiteral("BLOCKED");
        case PlanActionState::Committed:
            return QStringLiteral("COMMITTED");
        case PlanActionState::Abandoned:
            return QStringLiteral("ABANDONED");
    }
    return QStringLiteral("UNKNOWN");
}
