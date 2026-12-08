#include "ai/coordinator/unifiedtelemetry.h"

#include <QByteArray>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>

#include "ai/coordinator/combatmilestone.h"
#include "ai/coordinator/decisiontrace.h"

namespace Coordinator
{
    namespace
    {
        constexpr double PROFILE_NS_TO_MS = 1'000'000.0;
    }

    CombatMode combatMode()
    {
        const auto value = qgetenv("COW_COORDINATED_COMBAT");
        if (value == "acting")
            return CombatMode::Acting;
        if (value == "recorded")
            return CombatMode::Recorded;
        return CombatMode::Off;
    }

    QJsonArray tileJson(TilePoint point)
    {
        return {point.x, point.y};
    }

    QJsonObject unifiedScoreToJson(const UnifiedTeamScore & s)
    {
        return QJsonObject{
            {"valid", s.valid},
            {"terminalClass", int(std::get<0>(s.worstHqRank))},
            {"worstEconomicValue", qint64(s.worstEconomicValue)},
            {"geodesicProgress", qint64(s.geodesicProgress)},
            {"realizedMaterial", qint64(s.realizedMaterial)},
            {"postReplyStock", qint64(s.postReplyStock)},
            {"forwardCoverage", qint64(s.forwardCoverage)},
            {"enemyDenial", qint64(s.enemyDenial)},
            {"ownCaptureRisk", qint64(s.ownCaptureRisk)},
            {"factoryValue", qint64(s.factoryValue)},
            {"ownFactoryValue", qint64(s.ownFactoryValue)},
            {"ownServiceSpend", qint64(s.ownServiceSpend)},
            {"transportValue", qint64(s.transportValue)}};
    }

    int PurchaseWindow::affordable(const std::set<Cell> & occupied, int available) const
    {
        MilliFunds funds = treasury;
        int builds = 0;
        for (const auto & [cost, site] : sitesByCost)
        {
            if (builds >= available || cost > funds)
                break;
            if (occupied.contains(site))
                continue;
            funds -= cost;
            ++builds;
        }
        return builds;
    }

    PurchaseBoundary purchaseBoundary(const MasterAssignmentProblem & problem, const CombatTerrain & terrain,
                                      const ReplyPassEvaluation & team, int available)
    {
        PurchaseBoundary result{{}, available, {}};
        std::vector<bool> acted(terrain.units.size(), false);
        for (const auto & actor : team.actors)
        {
            const auto & member = problem.actors()[static_cast<std::size_t>(actor.actorSlot)];
            acted[static_cast<std::size_t>(member.knowledgeUnitIndex)] = true;
            if (actor.stepsAfterOwnActions > 0)
            {
                const auto at = member.candidates[static_cast<std::size_t>(actor.candidateIndex)].destination;
                result.occupied.emplace(at.x, at.y);
                result.defenders.emplace_back(member.knowledgeUnitIndex, at);
            }
            else if (result.available < std::numeric_limits<int>::max())
            {
                ++result.available;
            }
        }
        for (int i = 0; i < static_cast<int>(terrain.units.size()); ++i)
        {
            const auto & unit = terrain.units[static_cast<std::size_t>(i)];
            if (!unit.present || acted[static_cast<std::size_t>(i)])
                continue;
            const auto hp = team.enemyAfterOwn.find(i);
            if (hp != team.enemyAfterOwn.end() && hp->second <= 0)
                continue;
            result.occupied.emplace(unit.tile.x, unit.tile.y);
            if (!unit.enemy)
                result.defenders.emplace_back(i, unit.tile);
        }
        return result;
    }

    FastBuildSlots::FastBuildSlots(const MasterAssignmentProblem & prob, const CombatTerrain & terr,
                                   const PurchaseWindow & win)
        : problem(&prob), terrain(&terr), window(&win), width(std::max(0, terr.width)), height(std::max(0, terr.height))
    {
        if (win.sitesByCost.empty() || win.treasury < win.sitesByCost.front().first)
            return;
        if (width <= 0 || height <= 0 ||
            win.sitesByCost.size() > static_cast<std::size_t>(std::numeric_limits<std::int16_t>::max()))
        {
            useFallback = true;
            return;
        }
        siteIndexAtGrid.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), -1);
        for (std::size_t k = 0; k < win.sitesByCost.size(); ++k)
        {
            const Cell site = win.sitesByCost[k].second;
            if (site.first < 0 || site.second < 0 || site.first >= width || site.second >= height)
            {
                useFallback = true;
                return;
            }
            const std::size_t ci = static_cast<std::size_t>(site.second) * static_cast<std::size_t>(width) +
                static_cast<std::size_t>(site.first);
            if (siteIndexAtGrid[ci] >= 0)
            {
                useFallback = true;
                return;
            }
            siteIndexAtGrid[ci] = static_cast<std::int16_t>(k);
        }
        std::vector<std::uint8_t> isActorKi(terr.units.size(), 0);
        for (const auto & member : prob.actors())
        {
            if (member.knowledgeUnitIndex >= 0 && member.knowledgeUnitIndex < static_cast<int>(isActorKi.size()))
                isActorKi[static_cast<std::size_t>(member.knowledgeUnitIndex)] = 1;
        }
        for (int i = 0; i < static_cast<int>(terr.units.size()); ++i)
        {
            const auto & unit = terr.units[static_cast<std::size_t>(i)];
            if (!unit.present || isActorKi[static_cast<std::size_t>(i)] != 0)
                continue;
            if (unit.tile.x < 0 || unit.tile.y < 0 || unit.tile.x >= width || unit.tile.y >= height)
                continue;
            const std::size_t ci = static_cast<std::size_t>(unit.tile.y) * static_cast<std::size_t>(width) +
                static_cast<std::size_t>(unit.tile.x);
            if (siteIndexAtGrid[ci] >= 0)
                nonActorUnitsOnSites.emplace_back(i, siteIndexAtGrid[ci]);
        }
    }

    int FastBuildSlots::count(const ReplyPassEvaluation & eval) const
    {
        if (window->sitesByCost.empty() || window->treasury < window->sitesByCost.front().first)
            return 0;
        if (useFallback || eval.actors.size() != problem->actors().size())
        {
            const auto at = purchaseBoundary(*problem, *terrain, eval, window->unitSlots);
            return window->affordable(at.occupied, at.available);
        }
        const std::size_t siteCount = window->sitesByCost.size();
        std::array<std::uint8_t, INLINE_SITE_CAP> stackOcc{};
        std::vector<std::uint8_t> heapOcc;
        std::uint8_t * occ = stackOcc.data();
        if (siteCount > INLINE_SITE_CAP)
        {
            heapOcc.assign(siteCount, 0);
            occ = heapOcc.data();
        }
        int available = window->unitSlots;
        for (const auto & actor : eval.actors)
        {
            if (actor.stepsAfterOwnActions > 0)
            {
                const TilePoint at = problem->actors()[static_cast<std::size_t>(actor.actorSlot)]
                    .candidates[static_cast<std::size_t>(actor.candidateIndex)].destination;
                if (at.x >= 0 && at.y >= 0 && at.x < width && at.y < height)
                {
                    const std::int16_t sIdx = siteIndexAtGrid[static_cast<std::size_t>(at.y) * static_cast<std::size_t>(width) +
                        static_cast<std::size_t>(at.x)];
                    if (sIdx >= 0)
                        occ[static_cast<std::size_t>(sIdx)] = 1;
                }
            }
            else if (available < std::numeric_limits<int>::max())
            {
                ++available;
            }
        }
        for (const auto & [uIdx, sIdx] : nonActorUnitsOnSites)
        {
            if (occ[static_cast<std::size_t>(sIdx)] != 0)
                continue;
            const auto hp = eval.enemyAfterOwn.find(uIdx);
            if (hp != eval.enemyAfterOwn.end() && hp->second <= 0)
                continue;
            occ[static_cast<std::size_t>(sIdx)] = 1;
        }
        MilliFunds funds = window->treasury;
        int builds = 0;
        for (std::size_t k = 0; k < siteCount; ++k)
        {
            const MilliFunds cost = window->sitesByCost[k].first;
            if (builds >= available || cost > funds)
                break;
            if (occ[k] != 0)
                continue;
            funds -= cost;
            ++builds;
        }
        return builds;
    }

    QJsonObject buildPhysicalTeamJson(const DecisionTraceIdentity & identity, const MasterAssignmentProblem & problem,
                                      int horizonTurns, const ReplyPassEvaluation & team, CombatFireOrder fire,
                                      const QJsonObject & receipt)
    {
        QJsonArray orders;
        QJsonArray execution;
        for (const auto & a : team.actors)
        {
            const auto & candidate = problem.actors()[static_cast<std::size_t>(a.actorSlot)]
                .candidates[static_cast<std::size_t>(a.candidateIndex)];
            const auto & action = team.replay.plan.action(a.actionIndex);
            QJsonArray path;
            for (const auto & at : action.path)
                path.append(tileJson(at));
            QJsonObject shot;
            if (a.ownShot.target != NO_UNIT)
                shot = {{"actorHp", a.ownShot.attackerAfter}, {"targetHp", a.ownShot.targetAfter}};
            orders.append(QJsonObject{{"combatAfter", shot}, {"slot", a.actorSlot}, {"unit", a.engineUnitId},
                {"candidate", a.candidateIndex}, {"kind", int(candidate.actionKind)}, {"action", action.actionId},
                {"from", tileJson(candidate.origin)}, {"to", tileJson(action.destination)}, {"target", tileJson(action.target)},
                {"targetUnit", action.targetUnitId}, {"path", path}, {"actionIndex", a.actionIndex}});
        }
        for (int i : team.replay.ordering.order)
            execution.append(i);
        return QJsonObject{{"day", identity.day}, {"player", identity.playerId},
            {"planSequence", static_cast<qint64>(identity.planSequence)}, {"horizon", horizonTurns},
            {"orders", orders}, {"executionOrder", execution}, {"fireOrder", QJsonArray{fire.first, fire.second}},
            {"purchaseBoundary", receipt.value("purchaseBoundary")}};
    }

    ScopedProfileLogger::ScopedProfileLogger(const char * profilePath)
        : m_profilePath(profilePath),
          m_enabled(profilePath != nullptr && profilePath[0] != '\0'),
          m_phaseStart(m_enabled ? Clock::now() : Clock::time_point{})
    {
    }

    ScopedProfileLogger::~ScopedProfileLogger()
    {
        if (!m_enabled)
            return;
        if (std::FILE * f = std::fopen(m_profilePath, "a"))
        {
            std::fprintf(f, "plan_terrain=%.1f plan_prod=%.1f plan_ref=%.1f plan_search=%.1f plan_final=%.1f\n",
                         m_terrainMs, m_prodMs, m_refMs, m_searchMs, m_finalMs);
            std::fclose(f);
        }
    }

    double ScopedProfileLogger::elapsedMsAndReset()
    {
        if (!m_enabled)
            return 0.0;
        const auto now = Clock::now();
        const double ms = std::chrono::duration_cast<std::chrono::nanoseconds>(now - m_phaseStart).count() /
            PROFILE_NS_TO_MS;
        m_phaseStart = now;
        return ms;
    }

    void ScopedProfileLogger::markTerrain()
    {
        m_terrainMs = elapsedMsAndReset();
    }

    void ScopedProfileLogger::markProd()
    {
        m_prodMs = elapsedMsAndReset();
    }

    void ScopedProfileLogger::markRef()
    {
        m_refMs = elapsedMsAndReset();
    }

    void ScopedProfileLogger::markSearch()
    {
        m_searchMs = elapsedMsAndReset();
    }

    void ScopedProfileLogger::markFinal()
    {
        m_finalMs = elapsedMsAndReset();
    }
}
