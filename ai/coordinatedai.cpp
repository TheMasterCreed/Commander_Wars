#include "ai/coordinatedai.h"
#include "ai/coordinator/combatmilestone.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <optional>
#include <tuple>
#include <utility>

#include <QCoreApplication>
#include <QDataStream>
#include <QDebug>
#include <QEventLoop>
#include <QFile>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include "ai/coordinator/attackopportunitybuilder.h"
#include "ai/coordinator/bundlebuilder.h"
#include "ai/coordinator/decisiontrace.h"
#include "game/building.h"
#include "game/unitpathfindingsystem.h"
#include "ai/coordinator/engineactionbuilder.h"
#include "ai/coordinator/masterassignmentproblem.h"
#include "ai/coordinator/masterplanhandoff.h"
#include "ai/coordinator/propertyeconomicsbuilder.h"
#include "ai/coordinator/replyfactsbuilder.h"
#include "ai/coordinator/unifiedproductionlive.h"
#include "ai/coordinator/unifiedspecialactions.h"
#include "ai/coordinator/unifiedteamvalue.h"

#include "coreengine/globalutils.h"
#include "coreengine/interpreter.h"
#include "coreengine/mainapp.h"
#include "coreengine/memorymanagement.h"
#include "coreengine/qmlvector.h"
#include "coreengine/settings.h"

#include <QRandomGenerator>
#include <QThread>

#include "game/actionperformer.h"
#include "game/co.h"
#include "game/gameanimation/gameanimationfactory.h"
#include "game/gamemap.h"
#include "game/gamerules.h"
#include "game/player.h"
#include "game/unit.h"
#include "gameinput/markedfielddata.h"
#include "menue/gamemenue.h"


namespace
{
constexpr std::chrono::milliseconds COORDINATED_UI_PUMP_INTERVAL{40};
constexpr int COORDINATED_UI_PUMP_MAX_SLICE_MS = 5;
constexpr double PROFILE_NS_TO_MS = 1'000'000.0;
constexpr qint32 CO_BONUS_PCT_DENOM = 100;
std::atomic<QThread *> g_uiPumpMainThread{nullptr};

// Keeps Qt/Oxygine cursor and repaint live while CoordinatedAi runs JS extraction on the UI thread.
void pumpCoordinatedUiEvents()
{
    QThread * const uiThread = g_uiPumpMainThread.load(std::memory_order_relaxed);
    if (uiThread == nullptr || QThread::currentThread() != uiThread || QCoreApplication::closingDown())
    {
        return;
    }
    static auto lastPump = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - lastPump < COORDINATED_UI_PUMP_INTERVAL)
    {
        return;
    }
    lastPump = now;
    if (QCoreApplication::instance() != nullptr)
    {
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, COORDINATED_UI_PUMP_MAX_SLICE_MS);
    }
}

std::int64_t planningNanosSince(std::chrono::steady_clock::time_point start, bool timed)
{
    if (!timed)
    {
        return 0;
    }
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start).count();
}

QString unifiedProfilePath()
{
    return qEnvironmentVariable("COW_UNIFIED_PROFILE");
}

void appendProfileLine(const QString & profilePath, const QString & line)
{
    if (profilePath.isEmpty())
    {
        return;
    }
    QFile file(profilePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
    {
        qWarning() << "CoordinatedAi failed to open profile file:" << profilePath << file.errorString();
        return;
    }
    const QByteArray bytes = (line + QLatin1Char('\n')).toUtf8();
    if (file.write(bytes) != bytes.size())
    {
        qWarning() << "CoordinatedAi failed writing profile file:" << profilePath << file.errorString();
    }
}

bool isDecisionTraceActive()
{
#ifdef GAMEDEBUG
    Settings * pSettings = Settings::getInstance();
    return pSettings != nullptr && pSettings->getCoordinatedDecisionLog();
#else
    return false;
#endif
}

bool isCombatJsonlEnabled()
{
    return isDecisionTraceActive() ||
           qEnvironmentVariable("COW_COORDINATED_COMBAT") == QLatin1StringView("1") ||
           qEnvironmentVariable("COW_COORDINATED_COMBAT_LOG") == QLatin1StringView("1");
}

QString combatJsonlPath()
{
    Settings * pSettings = Settings::getInstance();
    return pSettings != nullptr
        ? (pSettings->getUserPath() + QStringLiteral("coordinated-ai-combat.jsonl"))
        : QStringLiteral("coordinated-ai-combat.jsonl");
}

std::unique_ptr<Coordinator::DecisionTrace> openDecisionTraceFor(
    const Coordinator::DecisionTraceIdentity & identity)
{
#ifdef GAMEDEBUG
    Settings * pSettings = Settings::getInstance();
    if (pSettings == nullptr || !pSettings->getCoordinatedDecisionLog())
    {
        return nullptr;
    }
    return Coordinator::openDecisionTrace(
        identity,
        pSettings->getUserPath() + QStringLiteral("coordinated-ai.log"),
        pSettings->getCoordinatedDecisionLogCandidates(),
        pSettings->getCoordinatedDecisionLogStock());
#else
    static_cast<void>(identity);
    return nullptr;
#endif
}

void writePlanningTimingAuditFor(
    const Coordinator::DecisionTraceIdentity & identity,
    const QString & fields,
    Coordinator::PlanningTimingKind kind)
{
#if defined(GAMEDEBUG) || defined(COW_COORDINATED_REFINEMENT_TESTING)
    Settings * pSettings = Settings::getInstance();
    if (!Coordinator::planningTimingAuditEnabled() || pSettings == nullptr)
    {
        return;
    }
    Coordinator::writePlanningTimingAudit(
        identity,
        pSettings->getUserPath() + QStringLiteral("coordinated-ai-timing.log"),
        fields,
        kind);
#else
    static_cast<void>(identity);
    static_cast<void>(fields);
    static_cast<void>(kind);
#endif
}

QJsonArray serializeAuditProdOrders(const std::vector<Coordinator::ProductionBuildOrder> & orders)
{
    QJsonArray arr;
    for (const auto & o : orders)
    {
        arr.append(QJsonObject{
            {"tile", QJsonArray{o.tile.x, o.tile.y}},
            {"unitId", o.unitId},
            {"cost", static_cast<qint64>(o.cost)},
            {"utility", static_cast<qint64>(o.utility)},
            {"capperGain", static_cast<qint64>(o.capperGain)},
            {"combatGain", static_cast<qint64>(o.combatGain)},
            {"arrivalTurns", o.arrivalTurns},
        });
    }
    return arr;
}

// Post-plan production replay audit gated on COW_HUMAN_AUDIT_DUMP (zero cost when unset).
void runProductionHumanAuditIfEnabled(
    const Coordinator::UnifiedProductionModel & model,
    const Coordinator::ProductionPlan & creedfishPlan,
    std::span<const Coordinator::TilePoint> openSites,
    Coordinator::MilliFunds spendableFunds,
    qint32 currentDay,
    qint32 observerId)
{
    const QString specPath = qEnvironmentVariable("COW_HUMAN_AUDIT_DUMP");
    if (specPath.isEmpty())
        return;
    QFile specFile(specPath);
    if (!specFile.open(QIODevice::ReadOnly))
        return;
    const QJsonDocument doc = QJsonDocument::fromJson(specFile.readAll());
    if (!doc.isObject())
        return;
    const QJsonObject root = doc.object();
    const QString outPath = root.value("outPath").toString();
    if (outPath.isEmpty())
        return;
    QJsonObject turnObj;
    bool foundTurn = false;
    for (const QJsonValue & tv : root.value("turns").toArray())
    {
        const QJsonObject obj = tv.toObject();
        if (obj.value("day").toInt(-1) == currentDay && obj.value("player").toInt(-1) == observerId)
        {
            turnObj = obj;
            foundTurn = true;
            break;
        }
    }
    if (!foundTurn || !turnObj.contains("builds"))
        return;

    const QJsonArray specBuilds = turnObj.value("builds").toArray();
    Coordinator::ProductionModelInput humanInp = model.input();
    std::vector<Coordinator::TilePoint> humanSites;
    QJsonArray missingBuilds;
    QJsonArray humanSingles;
    for (const QJsonValue & bv : specBuilds)
    {
        const QJsonObject bObj = bv.toObject();
        const QJsonArray tArr = bObj.value("tile").toArray();
        if (tArr.size() != 2)
            continue;
        const Coordinator::TilePoint tile{tArr[0].toInt(-1), tArr[1].toInt(-1)};
        const QString unitType = bObj.value("unitType").toString();
        int tmplIdx = -1;
        for (std::size_t ti = 0; ti < humanInp.templates.size(); ++ti)
        {
            if (humanInp.templates[ti].unitId == unitType)
            {
                tmplIdx = static_cast<int>(ti);
                break;
            }
        }
        bool siteFound = false;
        if (tmplIdx >= 0)
        {
            for (auto & s : humanInp.sites)
            {
                if (s.owner == Coordinator::OwnerSign::Ours && s.tile == tile)
                {
                    const auto it = std::ranges::find(s.buildableTemplateIndices, tmplIdx);
                    if (it != s.buildableTemplateIndices.end())
                    {
                        s.buildableTemplateIndices = {tmplIdx};
                        humanSites.push_back(tile);
                        siteFound = true;
                        const Coordinator::MilliFunds gross = model.zeroCostSpawnHorizonValue(tile, tmplIdx);
                        const Coordinator::MilliFunds cost = humanInp.templates[static_cast<std::size_t>(tmplIdx)].cost;
                        humanSingles.append(QJsonObject{
                            {"tile", QJsonArray{tile.x, tile.y}},
                            {"unitType", unitType},
                            {"cost", static_cast<qint64>(cost)},
                            {"grossValue", static_cast<qint64>(gross)},
                            {"netValue", static_cast<qint64>(gross - cost)},
                        });
                    }
                    break;
                }
            }
        }
        if (!siteFound)
        {
            missingBuilds.append(QJsonObject{
                {"tile", QJsonArray{tile.x, tile.y}},
                {"unitType", unitType},
                {"reason", QStringLiteral("BUILD_MISSING")},
            });
        }
    }

    const Coordinator::ProductionPlan deferPlan = model.planBuilds({}, spendableFunds);
    const Coordinator::UnifiedProductionModel humanModel(std::move(humanInp));
    const Coordinator::ProductionPlan humanPlan = humanModel.planBuilds(humanSites, spendableFunds);
    QJsonArray openArr;
    for (const auto & st : openSites)
        openArr.append(QJsonArray{st.x, st.y});
    QJsonObject rec{
        {"type", QStringLiteral("prod_audit")},
        {"day", currentDay},
        {"player", observerId},
        {"spendableFunds", static_cast<qint64>(spendableFunds)},
        {"openSites", openArr},
        {"deferValue", static_cast<qint64>(deferPlan.totalValue)},
        {"creedfishValue", static_cast<qint64>(creedfishPlan.totalValue)},
        {"creedfishOrders", serializeAuditProdOrders(creedfishPlan.orders)},
        {"humanValue", static_cast<qint64>(humanPlan.totalValue)},
        {"humanOrders", serializeAuditProdOrders(humanPlan.orders)},
        {"humanSingles", humanSingles},
        {"missing", missingBuilds},
    };
    QFile outFile(outPath);
    if (outFile.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
    {
        outFile.write(QJsonDocument(rec).toJson(QJsonDocument::Compact));
        outFile.write("\n");
        outFile.flush();
    }
}

QString relationName(Coordinator::Relation relation)
{
    switch (relation)
    {
        case Coordinator::Relation::Own:
            return QStringLiteral("OWN");
        case Coordinator::Relation::Allied:
            return QStringLiteral("ALLIED");
        case Coordinator::Relation::Enemy:
            return QStringLiteral("ENEMY");
        case Coordinator::Relation::Neutral:
            return QStringLiteral("NEUTRAL");
    }
    return QStringLiteral("UNKNOWN");
}

QString engineActionFailureName(
    Coordinator::EngineActionFailure failure)
{
    switch (failure)
    {
        case Coordinator::EngineActionFailure::None:
            return QStringLiteral("NONE");
        case Coordinator::EngineActionFailure::InvalidShape:
            return QStringLiteral("INVALID_SHAPE");
        case Coordinator::EngineActionFailure::ActorUnavailable:
            return QStringLiteral("ACTOR_UNAVAILABLE");
        case Coordinator::EngineActionFailure::OriginMismatch:
            return QStringLiteral("ORIGIN_MISMATCH");
        case Coordinator::EngineActionFailure::IllegalAction:
            return QStringLiteral("ILLEGAL_ACTION");
        case Coordinator::EngineActionFailure::TargetUnavailable:
            return QStringLiteral("TARGET_UNAVAILABLE");
        case Coordinator::EngineActionFailure::InvalidTargetStep:
            return QStringLiteral("INVALID_TARGET_STEP");
    }
    return QStringLiteral("UNKNOWN");
}

const Coordinator::BundleComponent* captureComponentOf(
    const Coordinator::CandidateBundle* pCandidate)
{
    if (pCandidate == nullptr)
    {
        return nullptr;
    }
    const Coordinator::BundleComponent* pComponent =
        Coordinator::singleComponentOf(pCandidate->bundle);
    if (pComponent == nullptr ||
        pComponent->kind != Coordinator::ComponentKind::Capture)
    {
        return nullptr;
    }
    return pComponent;
}

QString selectionDecisionBasis(
    Coordinator::AssignmentResult::SelectionPhase phase)
{
    switch (phase)
    {
        case Coordinator::AssignmentResult::SelectionPhase::None:
            return QStringLiteral("NONE");
        case Coordinator::AssignmentResult::SelectionPhase::Greedy:
            return QStringLiteral("GREEDY_SEATED_VALUE");
        case Coordinator::AssignmentResult::SelectionPhase::Settling:
            return QStringLiteral(
                "SETTLING_CHALLENGER_COMPLETE_VALUE");
        case Coordinator::AssignmentResult::SelectionPhase::
            PairRefinement:
            return QStringLiteral("PAIR_COMPARE_PLAN_BOUNDS");
        case Coordinator::AssignmentResult::SelectionPhase::Cluster:
            return QStringLiteral("CLUSTER_PLAN_COMPLETE_VALUE");
        case Coordinator::AssignmentResult::SelectionPhase::Master:
            return QStringLiteral("MASTER_CERTIFIED_PLAN_BOUNDS");
    }
    return QStringLiteral("UNKNOWN");
}

struct ScopedUnpoweredCos
{
    CO * co0{nullptr};
    CO * co1{nullptr};
    GameEnums::PowerMode prev0{GameEnums::PowerMode_Off};
    GameEnums::PowerMode prev1{GameEnums::PowerMode_Off};

    explicit ScopedUnpoweredCos(Player & player)
    {
        if (CO * c0 = player.getCO(0); c0 != nullptr && c0->getPowerMode() != GameEnums::PowerMode_Off)
        {
            co0 = c0;
            prev0 = c0->getPowerMode();
            c0->setPowerMode(GameEnums::PowerMode_Off);
        }
        if (CO * c1 = player.getCO(1); c1 != nullptr && c1->getPowerMode() != GameEnums::PowerMode_Off)
        {
            co1 = c1;
            prev1 = c1->getPowerMode();
            c1->setPowerMode(GameEnums::PowerMode_Off);
        }
    }

    ~ScopedUnpoweredCos()
    {
        if (co0 != nullptr)
        {
            co0->setPowerMode(prev0);
        }
        if (co1 != nullptr)
        {
            co1->setPowerMode(prev1);
        }
    }
};

constexpr std::int64_t PROD_WORK_RESERVE_DIVISOR = 4;

bool hasAffordableOwnedProductionSite(GameMap * pMap, Player * pPlayer)
{
    if (pMap == nullptr || pPlayer == nullptr)
        return false;
    const qint32 funds = pPlayer->getFunds();
    if (funds <= 0)
        return false;
    spQmlVectorBuilding pBuildings = pPlayer->getSpBuildings();
    if (pBuildings.get() == nullptr)
        return false;
    for (qint32 i = 0; i < pBuildings->size(); ++i)
    {
        Building * pBuilding = pBuildings->at(i);
        if (pBuilding == nullptr || !pBuilding->isProductionBuilding())
            continue;
        const QPoint pos(pBuilding->Building::getX(), pBuilding->Building::getY());
        for (const QString & unitId : pBuilding->getConstructionList())
        {
            const qint32 cost = pPlayer->getCosts(unitId, pos);
            if (cost > 0 && cost <= funds)
                return true;
        }
    }
    return false;
}

std::vector<Coordinator::TilePoint> collectOpenProductionSites(GameMap * pMap, Player * pPlayer)
{
    std::vector<Coordinator::TilePoint> openSites;
    if (pMap == nullptr || pPlayer == nullptr)
    {
        return openSites;
    }
    spQmlVectorBuilding pBuildings = pPlayer->getSpBuildings();
    if (pBuildings.get() == nullptr)
    {
        return openSites;
    }
    spGameAction probeAction = MemoryManagement::create<GameAction>(CoreAI::ACTION_BUILD_UNITS, pMap);
    for (qint32 i = 0; i < pBuildings->size(); ++i)
    {
        Building * pBuilding = pBuildings->at(i);
        if (pBuilding == nullptr || !pBuilding->isProductionBuilding() ||
            pBuilding->getTerrain() == nullptr || pBuilding->getTerrain()->getUnit() != nullptr)
        {
            continue;
        }
        const qint32 bx = pBuilding->Building::getX();
        const qint32 by = pBuilding->Building::getY();
        probeAction->setTarget(QPoint(bx, by));
        if (probeAction->canBePerformed())
        {
            openSites.push_back(Coordinator::TilePoint{bx, by});
        }
    }
    return openSites;
}

template <typename AttachFn>
spGameAction createBuildUnitGameAction(
    GameMap * pMap,
    const Coordinator::ProductionBuildOrder & order,
    AttachFn && attachMenuItem,
    qint32 * pOutCost = nullptr)
{
    if (pMap == nullptr)
    {
        return spGameAction{};
    }
    spGameAction pAction = MemoryManagement::create<GameAction>(CoreAI::ACTION_BUILD_UNITS, pMap);
    pAction->setTarget(QPoint(order.tile.x, order.tile.y));
    if (!pAction->canBePerformed())
    {
        return spGameAction{};
    }
    spMenuData pData = pAction->getMenuStepData();
    if (pData.get() == nullptr || !pData->validData())
    {
        return spGameAction{};
    }
    const auto actionIds = pData->getActionIDs();
    const auto enableList = pData->getEnabledList();
    const auto costList = pData->getCostList();
    for (qint32 i = 0; i < actionIds.size(); ++i)
    {
        if (enableList[i] && actionIds[i] == order.unitId)
        {
            attachMenuItem(pAction, order.unitId, costList[i]);
            if (pAction->isFinalStep() && pAction->canBePerformed())
            {
                if (pOutCost != nullptr)
                {
                    *pOutCost = costList[i];
                }
                return pAction;
            }
            return spGameAction{};
        }
    }
    return spGameAction{};
}
}

CoordinatedAi::CoordinatedAi(GameMap* pMap)
    : NormalAi(
          pMap,
          NormalAi::DEFAULT_INI_FILE,
          GameEnums::AiTypes_Coordinated,
          NormalAi::DEFAULT_JS_NAME,
          ScriptBinding::Deferred)
{
#ifdef GRAPHICSUPPORT
    setObjectName("CoordinatedAi");
#endif
    Mainapp * pApp = Mainapp::getInstance();
    if (pApp != nullptr && !pApp->getNoUi())
    {
        if (Interpreter * pInterpreter = Interpreter::getInstance(); pInterpreter != nullptr)
        {
            g_uiPumpMainThread.store(pInterpreter->thread(), std::memory_order_relaxed);
            Coordinator::uiMainThread().store(pInterpreter->thread(), std::memory_order_relaxed);
        }
        Coordinator::uiEventPumpHook().store(&pumpCoordinatedUiEvents, std::memory_order_relaxed);
    }
    setupJsThis(this);
}

qint32 CoordinatedAi::getVersion() const
{
    return COORDINATED_SERIALIZE_VERSION;
}

void CoordinatedAi::serializeObject(QDataStream & pStream) const
{
    CoreAI::serializeObject(pStream);
    pStream << m_nextSyntheticStealthId;
    pStream << m_prevEndOfTurnDay;
    pStream << m_turnLuckDay;
    pStream << m_turnLuckNonce;
    pStream << static_cast<qint32>(m_prevEndOfTurnFriendlies.size());
    for (const auto & f : m_prevEndOfTurnFriendlies)
    {
        pStream << f.engineUnitId << f.unitId << f.tile.x << f.tile.y << f.hpRounded << f.lowFuel;
    }
    pStream << static_cast<qint32>(m_prevEndOfTurnVisibleEnemies.size());
    for (const auto & e : m_prevEndOfTurnVisibleEnemies)
    {
        pStream << e.engineUnitId << e.unitId << e.ownerId << e.tile.x << e.tile.y
                << e.hpRounded << e.movementPoints << e.lowFuel;
    }
    pStream << static_cast<qint32>(m_stealthMemory.size());
    for (const auto & [uid, mem] : m_stealthMemory)
    {
        pStream << uid << mem.engineUnitId << mem.unitId << mem.ownerId
                << mem.lastSeenTile.x << mem.lastSeenTile.y << mem.lastSeenDay
                << mem.lastSeenHp << mem.lastSeenFuel << mem.movementPoints
                << mem.unitType << static_cast<qint64>(mem.cost) << mem.stealthDailyFuel
                << static_cast<qint32>(mem.beliefTiles.size());
        for (const auto & bt : mem.beliefTiles)
        {
            pStream << bt.x << bt.y;
        }
    }
    pStream << static_cast<qint32>(m_visibleEnemyUnitIdsAtPlanStart.size());
    for (const qint32 vid : m_visibleEnemyUnitIdsAtPlanStart)
    {
        pStream << vid;
    }
    for (const auto & [uid, mem] : m_stealthMemory)
    {
        pStream << mem.ignoresCollision;
    }
}

void CoordinatedAi::deserializeObject(QDataStream & pStream)
{
    qint32 version = 0;
    pStream >> version;
    CoreAI::deserializeObjectVersion(pStream, version);
    m_stealthMemory.clear();
    m_prevEndOfTurnFriendlies.clear();
    m_prevEndOfTurnVisibleEnemies.clear();
    m_visibleEnemyUnitIdsAtPlanStart.clear();
    m_prevEndOfTurnDay = UNBUILT_DAY;
    m_nextSyntheticStealthId = SYNTHETIC_STEALTH_UNIT_ID_START;
    m_turnLuckDay = UNBUILT_DAY;
    m_turnLuckNonce = 0;
    if (version >= COORDINATED_STEALTH_MEMORY_VERSION)
    {
        pStream >> m_nextSyntheticStealthId;
        pStream >> m_prevEndOfTurnDay;
        pStream >> m_turnLuckDay;
        pStream >> m_turnLuckNonce;
        qint32 fCount = 0;
        pStream >> fCount;
        m_prevEndOfTurnFriendlies.reserve(static_cast<std::size_t>(std::max<qint32>(0, fCount)));
        for (qint32 i = 0; i < fCount; ++i)
        {
            PreviousFriendlyUnitSnapshot f;
            pStream >> f.engineUnitId >> f.unitId >> f.tile.x >> f.tile.y >> f.hpRounded >> f.lowFuel;
            m_prevEndOfTurnFriendlies.push_back(std::move(f));
        }
        qint32 eCount = 0;
        pStream >> eCount;
        m_prevEndOfTurnVisibleEnemies.reserve(static_cast<std::size_t>(std::max<qint32>(0, eCount)));
        for (qint32 i = 0; i < eCount; ++i)
        {
            PreviousEnemyUnitSnapshot e;
            pStream >> e.engineUnitId >> e.unitId >> e.ownerId >> e.tile.x >> e.tile.y
                    >> e.hpRounded >> e.movementPoints >> e.lowFuel;
            m_prevEndOfTurnVisibleEnemies.push_back(std::move(e));
        }
        qint32 mCount = 0;
        pStream >> mCount;
        for (qint32 i = 0; i < mCount; ++i)
        {
            qint32 uid = 0;
            StealthMemoryEntry mem;
            qint64 costVal = 0;
            qint32 btCount = 0;
            pStream >> uid >> mem.engineUnitId >> mem.unitId >> mem.ownerId
                    >> mem.lastSeenTile.x >> mem.lastSeenTile.y >> mem.lastSeenDay
                    >> mem.lastSeenHp >> mem.lastSeenFuel >> mem.movementPoints
                    >> mem.unitType >> costVal >> mem.stealthDailyFuel >> btCount;
            mem.cost = costVal;
            mem.beliefTiles.reserve(static_cast<std::size_t>(std::max<qint32>(0, btCount)));
            for (qint32 b = 0; b < btCount; ++b)
            {
                Coordinator::TilePoint bt;
                pStream >> bt.x >> bt.y;
                mem.beliefTiles.push_back(bt);
            }
            m_stealthMemory.emplace(uid, std::move(mem));
        }
        qint32 vCount = 0;
        pStream >> vCount;
        for (qint32 i = 0; i < vCount; ++i)
        {
            qint32 vid = 0;
            pStream >> vid;
            m_visibleEnemyUnitIdsAtPlanStart.insert(vid);
        }
        if (version >= COORDINATED_STEALTH_COLLISION_VERSION)
        {
            for (auto & [uid, mem] : m_stealthMemory)
            {
                pStream >> mem.ignoresCollision;
            }
        }
    }
    resetTurnPlanState();
    m_factLayersDay = UNBUILT_DAY;
    m_planDay = UNBUILT_DAY;
    m_turnWorkDay = UNBUILT_DAY;
    m_turnWorkRemaining = 0;
    m_coPowerDay = UNBUILT_DAY;
    m_coBoardCheckedDay = UNBUILT_DAY;
    m_unifiedProductionDay = UNBUILT_DAY;
    m_unifiedProductionFunds = 0;
    m_unifiedOpenSites.clear();
    m_unifiedBuildQueue.clear();
    m_unifiedBuildCursor = 0;
    invalidateActionCaches();
    m_enemyProdCache.clear();
}

Coordinator::DamageOracle & CoordinatedAi::sharedAverageOracle()
{
    if (!m_sharedAverageOracle.has_value())
    {
        m_sharedAverageOracle.emplace(*m_pMap);
    }
    m_sharedAverageOracle->clearLuckPeek();
    m_sharedAverageOracle->ensureActionEpoch(*m_pMap);
    return *m_sharedAverageOracle;
}

Coordinator::DamageOracle & CoordinatedAi::sharedLuckOracle()
{
    if (!m_sharedLuckOracle.has_value())
    {
        m_sharedLuckOracle.emplace(*m_pMap);
    }
    m_sharedLuckOracle->ensureActionEpoch(*m_pMap);
    return *m_sharedLuckOracle;
}

void CoordinatedAi::invalidateActionCaches()
{
    if (m_sharedAverageOracle.has_value())
    {
        m_sharedAverageOracle->invalidateActionEpoch();
    }
    if (m_sharedLuckOracle.has_value())
    {
        m_sharedLuckOracle->invalidateActionEpoch();
    }
}

std::int64_t & CoordinatedAi::ensureTurnWorkPool(bool * freshlySeededOut)
{
    const qint32 curDay = m_pMap != nullptr ? m_pMap->getCurrentDay() : UNBUILT_DAY;
    const bool fresh = m_turnWorkDay != curDay;
    if (fresh)
    {
        m_turnWorkDay = curDay;
        m_turnWorkRemaining = Coordinator::UNIFIED_FULL_SEARCH_WORK_BUDGET;
        m_enemyProdCache.clear();
        invalidateActionCaches();
    }
    if (freshlySeededOut != nullptr)
        *freshlySeededOut = fresh;
    return m_turnWorkRemaining;
}

void CoordinatedAi::resetTurnPlanState()
{
    m_executionCursor = 0;
    m_teamSelection = TurnPlanState::Unbuilt;
    m_planHasOmniscientPostKill = false;
    m_expectedFireResults.clear();
    m_pendingExpectedFire.reset();
    m_pendingTerrainFire.reset();
    m_pendingUnload = false;
    m_assignment = Coordinator::AssignmentResult{};
    m_lastCoachBaselineScore = Coordinator::UnifiedTeamScore{};
    m_lastCoachSelectedScore = Coordinator::UnifiedTeamScore{};
}

void CoordinatedAi::process()
{
    if (holdForPause())
    {
        return;
    }
    if (m_pMenu != nullptr &&
        ((m_pMenu->getActionPerformer() != nullptr && m_pMenu->getActionPerformer()->getActionRunning()) ||
         GameAnimationFactory::getAnimationCount() > 0))
    {
        return;
    }
    if (m_turnMode == GameEnums::AiTurnMode_StartOfDay &&
        ensureFactLayers())
    {
        if (m_coPowerDay != m_pMap->getCurrentDay())
        {
            m_coPowerDay = m_pMap->getCurrentDay();
            const bool timed =
                isDecisionTraceActive() ||
                Coordinator::planningTimingAuditEnabled();
            std::chrono::steady_clock::time_point coPowerStart;
            if (timed)
            {
                coPowerStart = std::chrono::steady_clock::now();
            }
            const bool usedCoPower = useStartOfDayCoPower();
            if (timed)
            {
                m_coPowerCheckNanos +=
                    std::chrono::duration_cast<
                        std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() -
                        coPowerStart)
                        .count();
            }
            else
            {
                m_coPowerCheckNanos = 0;
            }
            if (usedCoPower)
            {
                m_factLayersDay = UNBUILT_DAY;
                return;
            }
        }
        if (unifiedSpecialActionsActive() &&
            m_planDay != m_pMap->getCurrentDay() &&
            tryPrePlanSpecialActions())
        {
            m_factLayersDay = UNBUILT_DAY;
            return;
        }
        ensureTurnPlan();
    }
    if (m_assignment.stockConstructionStatus != Coordinator::StockConstructionStatus::NotRequested &&
        m_assignment.stockConstructionStatus != Coordinator::StockConstructionStatus::Complete)
    {
        return;
    }
    if (executeNextPlannedAction())
    {
        return;
    }
    const bool specialActive = unifiedSpecialActionsActive();
    if (specialActive && tryPostPlanSpecialActions())
    {
        return;
    }
    if (m_directUnifiedTurnActive)
    {
        spQmlVectorBuilding pBuildings = m_pPlayer->getSpBuildings();
        spQmlVectorUnit pUnits = m_pPlayer->getSpUnits();
        if (!specialActive && useBuildingActions(pBuildings, pUnits))
        {
            return;
        }
        spQmlVectorUnit pEnemyUnits;
        spQmlVectorBuilding pEnemyBuildings;
        m_turnMode = GameEnums::AiTurnMode_DuringDay;
        if (buildUnits(pBuildings, pUnits, pEnemyUnits, pEnemyBuildings))
        {
            return;
        }
        prepareEnemieData(pUnits, pBuildings, pEnemyUnits, pEnemyBuildings);
        m_turnMode = GameEnums::AiTurnMode_EndOfDay;
        if (useCOPower(pUnits, pEnemyUnits))
        {
            m_turnMode = GameEnums::AiTurnMode_DuringDay;
            return;
        }
        m_turnMode = GameEnums::AiTurnMode_StartOfDay;
        recordEndOfTurnFriendlies();
        finishTurn();
        return;
    }
    NormalAi::process();
}

bool CoordinatedAi::ensureFactLayers()
{
    if (m_pMap == nullptr || m_pPlayer == nullptr)
    {
        return false;
    }
    if (m_factLayersDay != m_pMap->getCurrentDay())
    {
        buildFactLayers();
        m_factLayersDay = m_pMap->getCurrentDay();
    }
    return true;
}

void CoordinatedAi::buildFactLayers()
{
    using Clock = std::chrono::steady_clock;
    const QString profilePath = unifiedProfilePath();
    const bool profileEnabled = !profilePath.isEmpty();
    const bool timed =
        isDecisionTraceActive() ||
        Coordinator::planningTimingAuditEnabled();
    Clock::time_point factStart;
    Clock::time_point profStart;
    double profCaptureMs = 0.0;
    double profAttackMs = 0.0;
    double profPropsMs = 0.0;
    double profStockMs = 0.0;
    if (timed)
    {
        factStart = Clock::now();
    }
    if (profileEnabled)
    {
        profStart = Clock::now();
    }
    m_dayStartKnowledge =
        Coordinator::BattlefieldKnowledge::capture(*m_pMap, *m_pPlayer);
    updateStealthMemory(m_dayStartKnowledge);
    Coordinator::pumpUiEventsIfDue();
    if (profileEnabled)
    {
        const auto now = Clock::now();
        profCaptureMs = std::chrono::duration_cast<std::chrono::nanoseconds>(now - profStart).count() / PROFILE_NS_TO_MS;
        profStart = now;
    }
    // MobilityFieldCache validates MobilityEpoch on lookup and invalidates on terrain, weather, CO, or owner changes.
    m_attackOpportunities =
        Coordinator::buildAttackOpportunityField(
            *m_pMap, m_dayStartKnowledge, m_mobilityFields);
    Coordinator::pumpUiEventsIfDue();
    if (profileEnabled)
    {
        const auto now = Clock::now();
        profAttackMs = std::chrono::duration_cast<std::chrono::nanoseconds>(now - profStart).count() / PROFILE_NS_TO_MS;
        profStart = now;
    }
    m_properties =
        Coordinator::buildPropertyEconomics(*m_pMap, m_dayStartKnowledge);
    Coordinator::pumpUiEventsIfDue();
    if (profileEnabled)
    {
        const auto now = Clock::now();
        profPropsMs = std::chrono::duration_cast<std::chrono::nanoseconds>(now - profStart).count() / PROFILE_NS_TO_MS;
        profStart = now;
    }
    Clock::time_point propertyStockStart;
    if (timed)
    {
        propertyStockStart = Clock::now();
    }
    m_propertyStock = Coordinator::buildPropertyStockField(
        *m_pMap,
        m_dayStartKnowledge,
        m_properties,
        m_mobilityFields,
        Coordinator::makeValuationContext(*m_pMap).horizonTurns);
    if (profileEnabled)
    {
        profStockMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - profStart).count() /
            PROFILE_NS_TO_MS;
        appendProfileLine(
            profilePath,
            QStringLiteral("ai_facts_capture=%1 ai_facts_attack=%2 ai_facts_props=%3 ai_facts_stock=%4")
                .arg(profCaptureMs, 0, 'f', 1)
                .arg(profAttackMs, 0, 'f', 1)
                .arg(profPropsMs, 0, 'f', 1)
                .arg(profStockMs, 0, 'f', 1));
    }
    if (timed)
    {
        const Clock::time_point factEnd = Clock::now();
        m_propertyStockBuildNanos +=
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                factEnd - propertyStockStart)
                .count();
        m_factLayersNanos +=
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                factEnd - factStart)
                .count();
    }
    else
    {
        m_propertyStockBuildNanos = 0;
        m_factLayersNanos = 0;
    }
}

void CoordinatedAi::ensureTurnPlan()
{
    if (m_planDay == m_pMap->getCurrentDay())
    {
        return;
    }
    const bool timed = Coordinator::planningTimingAuditEnabled() || isDecisionTraceActive();
    const auto started = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const auto preparationNanos = m_factLayersNanos + m_coPowerCheckNanos;
    buildTurnPlan();
    m_planDay = m_pMap->getCurrentDay();
    if (timed)
    {
        const auto nanos =
            preparationNanos + planningNanosSince(started, true);
        const Coordinator::DecisionTraceIdentity identity{
            .day = m_planDay, .playerId = m_pPlayer->getPlayerID(),
            .planSequence = m_planSequence, .horizonTurns = m_propertyStock.horizonTurns()};
        const auto fields = QStringLiteral("planningCallNanos=%1 planSequence=%2").arg(nanos).arg(m_planSequence);
        if (m_decisionTrace)
        {
            m_decisionTrace->record(QStringLiteral("PLANNING_CALL"), fields);
            m_decisionTrace->flush();
        }
        writePlanningTimingAuditFor(identity, fields, Coordinator::PlanningTimingKind::Call);
    }
}

bool CoordinatedAi::localSessionMenu() const
{
    auto* menu = dynamic_cast<GameMenue*>(m_pMenu);
    return menu != nullptr && !menu->isNetworkGame() && !menu->getIsReplay();
}


namespace
{
    Coordinator::UnifiedTeamScore parseCoachScoreObject(const QJsonObject & obj)
    {
        Coordinator::UnifiedTeamScore s;
        if (obj.isEmpty())
            return s;
        s.valid = obj.value(QStringLiteral("valid")).toBool(true);
        std::get<0>(s.worstHqRank) =
            static_cast<Coordinator::TerminalClass>(obj.value(QStringLiteral("terminalClass")).toInteger(0));
        s.worstEconomicValue =
            static_cast<Coordinator::MilliFunds>(obj.value(QStringLiteral("worstEconomicValue")).toInteger(0));
        s.realizedMaterial =
            static_cast<Coordinator::MilliFunds>(obj.value(QStringLiteral("realizedMaterial")).toInteger(0));
        s.postReplyStock =
            static_cast<Coordinator::MilliFunds>(obj.value(QStringLiteral("postReplyStock")).toInteger(0));
        s.forwardCoverage =
            static_cast<Coordinator::MilliFunds>(obj.value(QStringLiteral("forwardCoverage")).toInteger(0));
        s.enemyDenial =
            static_cast<Coordinator::MilliFunds>(obj.value(QStringLiteral("enemyDenial")).toInteger(0));
        s.ownCaptureRisk =
            static_cast<Coordinator::MilliFunds>(obj.value(QStringLiteral("ownCaptureRisk")).toInteger(0));
        s.factoryValue =
            static_cast<Coordinator::MilliFunds>(obj.value(QStringLiteral("factoryValue")).toInteger(0));
        s.ownFactoryValue =
            static_cast<Coordinator::MilliFunds>(obj.value(QStringLiteral("ownFactoryValue")).toInteger(0));
        s.ownServiceSpend =
            static_cast<Coordinator::MilliFunds>(obj.value(QStringLiteral("ownServiceSpend")).toInteger(0));
        s.transportValue =
            static_cast<Coordinator::MilliFunds>(obj.value(QStringLiteral("transportValue")).toInteger(0));
        s.geodesicProgress = static_cast<std::int64_t>(obj.value(QStringLiteral("geodesicProgress")).toInteger(0));
        return s;
    }
}

struct CoordinatedAi::TurnPlanWorkspace
{
    using Clock = std::chrono::steady_clock;

    explicit TurnPlanWorkspace(GameMap & mapRef, const Coordinator::BattlefieldKnowledge & know,
                               const Coordinator::AttackOpportunityField & reach,
                               std::span<const Coordinator::PropertyFacts> props,
                               const Coordinator::PropertyStockField & stock,
                               Coordinator::DamageOracle & luckOracleRef,
                               Coordinator::DamageOracle & avgOracleRef)
        : oracle(luckOracleRef)
        , replyOracle(avgOracleRef)
        , replyFacts(mapRef, know, reach, props, stock, replyOracle)
    {
    }

    Coordinator::DecisionTraceIdentity traceIdentity;
    bool timed{false};
    bool profileEnabled{false};
    QString profilePath;
    bool directUnifiedActing{false};
    Coordinator::AssignmentInput input;
    std::optional<Coordinator::JointPlanStockValuer> stockValuer;
    Coordinator::DamageOracle & oracle;
    Coordinator::DamageOracle & replyOracle;
    Coordinator::ReplyFactsBuilder replyFacts;
    std::shared_ptr<const Coordinator::ReplyBoard> replyBoard;
    Coordinator::BundleBuildStats buildStats;
    Coordinator::BundleBuildCache buildCache;
    std::vector<Coordinator::TilePoint> followTiles;
    std::int64_t candidateBuildNanos{0};
    std::int32_t maxCandidatesPerActor{0};
    std::int32_t stockCoupledActors{0};
    double profCandGenMs{0.0};
    double profBreakthroughMs{0.0};
    bool hasUnresolvedBreakableTerrainKill{false};
    std::int64_t combatCompareNanos{0};
};

void CoordinatedAi::recordPropertyDecisionTrace() const
{
    if (m_decisionTrace == nullptr)
    {
        return;
    }
    for (std::size_t propertyIndex = 0; propertyIndex < m_properties.size(); ++propertyIndex)
    {
        const Coordinator::PropertyFacts & facts = m_properties[propertyIndex];
        const Coordinator::TilePoint tile{facts.x, facts.y};
        m_decisionTrace->record(
            QStringLiteral("PROPERTY"),
            QStringLiteral(
                "property=%1 stockColumn=%2 coordinate=%3 ownerId=%4 ownerSign=%5 capturable=%6 income=%7 currentCapturePoints=%8 currentCapturerKnowledge=%9 captureRate=%10 captureTurnsRemaining=%11")
                .arg(propertyIndex)
                .arg(m_propertyStock.columnSlotAt(tile))
                .arg(Coordinator::traceTile(tile))
                .arg(facts.ownerId)
                .arg(relationName(m_dayStartKnowledge.relation(facts.ownerId)))
                .arg(Coordinator::traceBool(facts.capturable))
                .arg(facts.incomePerTurn)
                .arg(facts.capturePoints)
                .arg(facts.capturerIndex)
                .arg(facts.captureRate)
                .arg(facts.captureTurnsRemaining));
    }
}

void CoordinatedAi::ensureTurnLuckNonce()
{
    if (m_turnLuckDay == m_pMap->getCurrentDay())
    {
        return;
    }
    m_turnLuckDay = m_pMap->getCurrentDay();
    if (GlobalUtils::getUseSeed())
    {
        m_turnLuckNonce = Coordinator::computePeekedShotSeed(
            GlobalUtils::getSeed(), m_pPlayer->getPlayerID(),
            Coordinator::TilePoint{m_turnLuckDay, m_pMap->getMapWidth()},
            Coordinator::TilePoint{m_pMap->getMapHeight(), static_cast<qint32>(m_properties.size())},
            0.0, 0.0);
    }
    else
    {
        m_turnLuckNonce = QRandomGenerator::global()->bounded(1u, std::numeric_limits<quint32>::max());
    }
}

void CoordinatedAi::buildAssignmentActors(TurnPlanWorkspace & ws)
{
    using Clock = std::chrono::steady_clock;
    const std::vector<Coordinator::KnownUnit> & units = m_dayStartKnowledge.units();
    std::vector<Unit*> plannableUnits;
    std::vector<Coordinator::TilePoint> plannableTiles;
    plannableUnits.reserve(units.size());
    for (const Coordinator::KnownUnit & known : units)
    {
        Unit* pUnit = plannableUnit(known, true);
        plannableUnits.push_back(pUnit);
        if (pUnit != nullptr)
        {
            plannableTiles.push_back(Coordinator::TilePoint{known.x, known.y});
        }
    }
    ws.followTiles = Coordinator::followTilesFor(true, std::move(plannableTiles));
    const Clock::time_point profCandStart = ws.profileEnabled ? Clock::now() : Clock::time_point{};
    for (std::size_t slot = 0; slot < units.size(); ++slot)
    {
        Coordinator::pumpUiEventsIfDue();
        Unit* pUnit = plannableUnits[slot];
        if (m_decisionTrace != nullptr &&
            m_dayStartKnowledge.relation(units[slot].ownerId) == Coordinator::Relation::Own)
        {
            Unit* pLive = pUnit != nullptr ? pUnit : Coordinator::liveUnitFor(*m_pMap, units[slot]);
            m_decisionTrace->record(
                QStringLiteral("ACTOR"),
                QStringLiteral(
                    "actorKnowledge=%1 actor=%2 type=%3 origin=%4 hpSteps=%5 movementPoints=%6 canCapture=%7 captureRate=%8 hasMoved=%9 aiMode=%10 plannable=%11")
                    .arg(slot)
                    .arg(pLive == nullptr ? Coordinator::NO_UNIT : pLive->getUniqueID())
                    .arg(units[slot].unitId)
                    .arg(Coordinator::traceTile(Coordinator::TilePoint{units[slot].x, units[slot].y}))
                    .arg(units[slot].hpRounded)
                    .arg(units[slot].movementPoints)
                    .arg(Coordinator::traceBool(units[slot].canCapture))
                    .arg(units[slot].captureRate)
                    .arg(Coordinator::traceBool(units[slot].hasMoved))
                    .arg(pLive == nullptr ? -1 : static_cast<qint32>(pLive->getAiMode()))
                    .arg(Coordinator::traceBool(pUnit != nullptr)));
        }
        if (pUnit == nullptr)
        {
            continue;
        }
        Coordinator::AssignmentActor actor;
        actor.knowledgeUnitIndex = static_cast<qint32>(slot);
        actor.engineUnitId = pUnit->getUniqueID();
        const Clock::time_point candidateStart = ws.timed ? Clock::now() : Clock::time_point{};
        const std::int32_t generatedBefore = ws.buildStats.candidateCount;
        actor.candidates = candidatesFor(
            m_dayStartKnowledge, m_attackOpportunities, m_properties, m_propertyStock,
            ws.oracle, actor.knowledgeUnitIndex, ws.buildStats, &ws.replyFacts,
            ws.followTiles, &actor.todayCandidates, &ws.buildCache);
        if (ws.timed)
        {
            const std::int32_t generatedCandidateCount = ws.buildStats.candidateCount - generatedBefore;
            ws.candidateBuildNanos += std::chrono::duration_cast<std::chrono::nanoseconds>(
                Clock::now() - candidateStart).count();
            ws.maxCandidatesPerActor = std::max(ws.maxCandidatesPerActor, generatedCandidateCount);
        }
        ws.input.actors.push_back(std::move(actor));
    }
    if (ws.profileEnabled)
    {
        ws.profCandGenMs = std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now() - profCandStart).count() / PROFILE_NS_TO_MS;
    }
}

bool CoordinatedAi::runBreakthroughCandidatePasses(TurnPlanWorkspace & ws)
{
    using Clock = std::chrono::steady_clock;
    const Clock::time_point profBtStart = ws.profileEnabled ? Clock::now() : Clock::time_point{};
    bool hasUnresolvedTerrainKill = false;
    const std::vector<Coordinator::KnownUnit> & units = m_dayStartKnowledge.units();
    if (ws.directUnifiedActing && !ws.input.actors.empty())
    {
        const Coordinator::BundleBuildContext breakthroughCtx{
            .map = *m_pMap,
            .player = *m_pPlayer,
            .knowledge = m_dayStartKnowledge,
            .enemyReach = m_attackOpportunities,
            .properties = m_properties,
            .mobility = m_mobilityFields,
            .propertyStock = m_propertyStock,
            .oracle = ws.oracle,
            .valuation = Coordinator::makeValuationContext(*m_pMap),
            .pTrace = m_decisionTrace.get(),
            .pReplyFacts = &ws.replyFacts,
            .followTiles = ws.followTiles,
            .pCache = &ws.buildCache,
        };
        std::vector<std::uint8_t> knownKillableMask(units.size(), 0);
        for (;;)
        {
            std::vector<std::int32_t> maxDmgByEnemyKi(units.size(), 0);
            std::map<std::pair<qint32, qint32>, std::int32_t> maxDmgByTerrain;
            for (const Coordinator::AssignmentActor & actor : ws.input.actors)
            {
                std::map<std::int32_t, std::int32_t> actorBestByEnemy;
                std::map<std::pair<qint32, qint32>, std::int32_t> actorBestByTerrain;
                for (const Coordinator::CandidateBundle & cand : actor.candidates)
                {
                    if (!cand.valuation.valid)
                    {
                        continue;
                    }
                    for (const auto & comp : cand.bundle.components)
                    {
                        if (comp.kind != Coordinator::ComponentKind::Fire)
                        {
                            continue;
                        }
                        if (Coordinator::isTerrainTargetId(comp.fire.targetUnitId))
                        {
                            if (comp.fire.targetTile != Coordinator::INVALID_TILE)
                            {
                                auto & bestT = actorBestByTerrain[{comp.fire.targetTile.x, comp.fire.targetTile.y}];
                                bestT = std::max(bestT, comp.fire.damageSteps);
                            }
                            continue;
                        }
                        const std::int32_t eKi = comp.fire.targetUnitId;
                        if (eKi >= 0 && eKi < static_cast<std::int32_t>(units.size()))
                        {
                            auto & best = actorBestByEnemy[eKi];
                            best = std::max(best, comp.fire.damageSteps);
                        }
                    }
                }
                for (const auto & [eKi, dmg] : actorBestByEnemy)
                {
                    maxDmgByEnemyKi[static_cast<std::size_t>(eKi)] += dmg;
                }
                for (const auto & [tPt, dmg] : actorBestByTerrain)
                {
                    maxDmgByTerrain[tPt] += dmg;
                }
            }
            for (const auto & [tPt, dmg] : maxDmgByTerrain)
            {
                if (m_pMap->onMap(tPt.first, tPt.second))
                {
                    Terrain * pTerrain = m_pMap->getTerrain(tPt.first, tPt.second);
                    const qint32 hp = pTerrain != nullptr ? pTerrain->getHp() : 0;
                    if (hp > 0 && dmg >= hp)
                    {
                        hasUnresolvedTerrainKill = true;
                    }
                }
            }
            std::vector<Coordinator::KillableEnemyTarget> killableEnemies;
            bool discoveredNewTarget = false;
            for (std::size_t eKi = 0; eKi < units.size(); ++eKi)
            {
                if (maxDmgByEnemyKi[eKi] < units[eKi].hpRounded || eKi >= ws.input.unitLinks.size())
                {
                    continue;
                }
                const auto & link = ws.input.unitLinks[eKi];
                if (link.engineUnitId == Coordinator::NO_UNIT || link.tile == Coordinator::INVALID_TILE)
                {
                    continue;
                }
                if (knownKillableMask[eKi] == 0)
                {
                    knownKillableMask[eKi] = 1;
                    discoveredNewTarget = true;
                }
                killableEnemies.push_back({static_cast<std::int32_t>(eKi), link.engineUnitId, link.tile});
            }
            if (killableEnemies.empty() || !discoveredNewTarget)
            {
                break;
            }
            std::size_t addedCandidates = 0;
            for (Coordinator::AssignmentActor & actor : ws.input.actors)
            {
                const Clock::time_point btStart = ws.timed ? Clock::now() : Clock::time_point{};
                const std::size_t countBefore = actor.candidates.size();
                const std::int32_t btBefore = ws.buildStats.candidateCount;
                Coordinator::appendKillBreakthroughCandidates(
                    breakthroughCtx, killableEnemies, actor.knowledgeUnitIndex,
                    actor.candidates, &actor.todayCandidates, ws.buildStats);
                addedCandidates += (actor.candidates.size() > countBefore) ? (actor.candidates.size() - countBefore) : 0U;
                if (ws.timed)
                {
                    ws.candidateBuildNanos += std::chrono::duration_cast<std::chrono::nanoseconds>(
                        Clock::now() - btStart).count();
                    ws.maxCandidatesPerActor = std::max<std::int32_t>(
                        ws.maxCandidatesPerActor, ws.buildStats.candidateCount - btBefore);
                }
            }
            if (addedCandidates == 0)
            {
                break;
            }
        }
    }
    if (ws.profileEnabled)
    {
        ws.profBreakthroughMs = std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now() - profBtStart).count() / PROFILE_NS_TO_MS;
        appendProfileLine(
            ws.profilePath,
            QStringLiteral("ai_candgen=%1 ai_breakthrough=%2")
                .arg(ws.profCandGenMs, 0, 'f', 1)
                .arg(ws.profBreakthroughMs, 0, 'f', 1));
    }
    return hasUnresolvedTerrainKill;
}

void CoordinatedAi::seedAndSolveUnifiedAssignment(TurnPlanWorkspace & ws)
{
    using Clock = std::chrono::steady_clock;
    m_directUnifiedTurnActive = true;
    m_assignment = Coordinator::AssignmentResult{};
    if (ws.input.actors.empty() && !m_coachQuietMode)
    {
        m_teamSelection = TurnPlanState::UnifiedReady;
        recordCaptureDecisions(ws.input);
        return;
    }
    std::vector<Coordinator::MasterActorSelection> selections;
    selections.reserve(ws.input.actors.size());
    m_assignment.selections.reserve(ws.input.actors.size());
    bool seedValid = true;
    for (const Coordinator::AssignmentActor & actor : ws.input.actors)
    {
        int waitOpt = Coordinator::NO_CANDIDATE;
        for (int opt = 0; opt < static_cast<int>(actor.candidates.size()); ++opt)
        {
            const auto & cand = actor.candidates[static_cast<std::size_t>(opt)];
            if (!Coordinator::isPlannableCandidate(ws.input.actionIds, ws.input.unitLinks, cand) ||
                Coordinator::isFollowCandidate(actor, static_cast<std::size_t>(opt)))
                continue;
            if (Coordinator::planBundleKindOf(cand.bundle) == Coordinator::PlanBundleKind::Wait &&
                cand.bundle.destination == cand.bundle.origin &&
                cand.bundle.components.empty())
            {
                waitOpt = opt;
                break;
            }
            if (waitOpt == Coordinator::NO_CANDIDATE)
                waitOpt = opt;
        }
        if (waitOpt == Coordinator::NO_CANDIDATE)
        {
            seedValid = false;
            break;
        }
        const auto & cand = actor.candidates[static_cast<std::size_t>(waitOpt)];
        const Coordinator::PlannedAction action = Coordinator::plannedActionFrom(
            ws.input.actionIds, ws.input.unitLinks, actor.engineUnitId, cand);
        const std::int32_t actionIndex = m_assignment.plan.addAction(action);
        if (Coordinator::claimFor(m_assignment.plan, actionIndex, cand) !=
            Coordinator::ReservationResult::Granted)
        {
            seedValid = false;
            break;
        }
        const Coordinator::MilliFunds seated = Coordinator::checkedSeatedCandidateValue(
            cand, m_assignment.plan.action(actionIndex).plannedDamageSteps).value_or(0);
        m_assignment.selections.push_back(Coordinator::AssignmentResult::Selection{
            .knowledgeUnitIndex = actor.knowledgeUnitIndex,
            .engineUnitId = actor.engineUnitId,
            .actionIndex = actionIndex,
            .candidateIndex = waitOpt,
            .greedyCandidateIndex = waitOpt,
            .seatedValue = seated,
            .stockCoupled = ws.stockValuer->affectsStock(actor.engineUnitId),
            .phase = Coordinator::AssignmentResult::SelectionPhase::Master,
        });
        selections.push_back(Coordinator::MasterActorSelection{
            .engineUnitId = actor.engineUnitId,
            .actionIndex = actionIndex,
            .candidateIndex = waitOpt,
            .role = Coordinator::MasterActorRole::Mutable,
            .stockRow = ws.stockValuer->stockRow(actor.engineUnitId),
            .seatedValue = std::nullopt,
        });
    }
    if (seedValid)
    {
        static_cast<void>(m_assignment.plan.rebuildVacateEdges(Coordinator::planOccupancy(m_assignment.plan)));
        m_assignment.executionOrder = m_assignment.plan.executionOrder().order;
        static std::atomic<std::uint64_t> s_unifiedSessionId{1};
        const std::uint64_t sid = s_unifiedSessionId.fetch_add(1, std::memory_order_relaxed);
        const auto built = Coordinator::buildMasterAssignmentProblem(
            ws.input,
            Coordinator::MasterAssignmentBuildRequest{
                .sessionIdentity = sid,
                .selections = selections,
                .pIncumbentPlan = &m_assignment.plan,
                .incumbentExecutionOrder = m_assignment.executionOrder,
            });
        const auto handoff = Coordinator::handOffMasterPlan(
            built.valid() && built.problem ? &*built.problem : nullptr, m_assignment);
        if (handoff.status == Coordinator::MasterPlanHandoffStatus::Ready && handoff.handoff && ws.replyBoard)
        {
            bool seedTurnPool = false;
            std::int64_t & turnWork = ensureTurnWorkPool(&seedTurnPool);
            // Reserve a deterministic production slice so tactical search cannot starve buildUnits to zero work.
            std::int64_t prodReserve = 0;
            if (hasAffordableOwnedProductionSite(m_pMap, m_pPlayer) && turnWork > 0)
            {
                prodReserve = turnWork / PROD_WORK_RESERVE_DIVISOR;
                turnWork -= prodReserve;
            }
            const std::int64_t combatAllowance = turnWork;
            const auto rememberedStealth = rememberedStealthEnemies();
            const bool logCombat = isCombatJsonlEnabled();
            const bool timeCombat = ws.timed || logCombat || ws.profileEnabled;
            const auto combatStart = timeCombat ? Clock::now() : Clock::time_point{};
            auto evidence = Coordinator::planUnifiedTurn(
                ws.traceIdentity, *m_pMap, m_dayStartKnowledge, m_mobilityFields, *handoff.handoff,
                *ws.replyBoard, m_propertyStock, m_assignment, m_properties, combatAllowance,
                &ws.replyFacts, m_turnLuckNonce, rememberedStealth, &turnWork, seedTurnPool,
                &ws.replyOracle, &ws.oracle, &m_enemyProdCache);
            turnWork += prodReserve;
            ws.combatCompareNanos = planningNanosSince(combatStart, timeCombat);
            if (timeCombat)
            {
                evidence["elapsedNanos"] = static_cast<qint64>(ws.combatCompareNanos);
            }
            evidence["allocatedCombatWork"] = static_cast<qint64>(combatAllowance);
            evidence["remainingTurnWork"] = static_cast<qint64>(turnWork);
            if (m_coachQuietMode)
            {
                const QJsonObject hearing = evidence.value(QStringLiteral("openTacticalHearing")).toObject();
                if (!hearing.isEmpty())
                {
                    m_lastCoachBaselineScore = parseCoachScoreObject(hearing.value(QStringLiteral("baseline")).toObject());
                    m_lastCoachSelectedScore = parseCoachScoreObject(hearing.value(QStringLiteral("selected")).toObject());
                }
            }
            else if (logCombat)
            {
                const QString combatPath = combatJsonlPath();
                if (!Coordinator::appendTraceRecords(
                        combatPath, {QString::fromUtf8(QJsonDocument(evidence).toJson(QJsonDocument::Compact))}))
                {
                    qWarning() << "Combat comparison record write failed:" << combatPath;
                }
            }
            if (evidence.value("installed").toBool())
            {
                m_teamSelection = TurnPlanState::UnifiedReady;
                m_planHasOmniscientPostKill = ws.directUnifiedActing && !ws.hasUnresolvedBreakableTerrainKill;
                const auto selectedTeam =
                    evidence.value("openTacticalHearing").toObject().value("selectedPhysicalTeam").toObject();
                for (const auto & entry : selectedTeam.value("orders").toArray())
                {
                    const auto order = entry.toObject();
                    const auto after = order.value("combatAfter").toObject();
                    if (!after.isEmpty())
                    {
                        m_expectedFireResults.emplace(order["actionIndex"].toInt(), ExpectedFireResult{
                            order["unit"].toInt(), order["targetUnit"].toInt(),
                            after["actorHp"].toDouble(), after["targetHp"].toDouble()});
                    }
                }
                recordCaptureDecisions(ws.input);
                if (m_decisionTrace != nullptr)
                {
                    m_decisionTrace->record(
                        QStringLiteral("BUILD_STATS"),
                        QStringLiteral(
                            "actors=%1 totalCandidates=%2 validCandidates=%3 invalidCandidates=%4 missingUnits=%5 damageOracleCalls=%6 damageOracleHits=%7 maxCandidatesPerActor=%8 stockCoupledActors=%9")
                            .arg(ws.input.actors.size())
                            .arg(ws.buildStats.candidateCount)
                            .arg(ws.buildStats.candidateCount - ws.buildStats.invalidCount)
                            .arg(ws.buildStats.invalidCount)
                            .arg(ws.buildStats.missingUnits)
                            .arg(ws.buildStats.oracleCalls)
                            .arg(ws.buildStats.oracleHits)
                            .arg(ws.maxCandidatesPerActor)
                            .arg(ws.stockCoupledActors));
                    m_decisionTrace->flush();
                }
                return;
            }
        }
    }
    if (m_coachQuietMode)
    {
        m_teamSelection = TurnPlanState::UnifiedReady;
        m_assignment = Coordinator::AssignmentResult{};
        Coordinator::dropFollowCandidates(ws.input);
        return;
    }
    const QString errMsg = QStringLiteral("[COORD][ERROR] Direct unified planning failed on day %1 player %2 (actors=%3)")
        .arg(m_pMap->getCurrentDay())
        .arg(m_pPlayer->getPlayerID())
        .arg(ws.input.actors.size());
    CONSOLE_PRINT(errMsg, GameConsole::eERROR);
    if (isCombatJsonlEnabled())
    {
        const QString errPath = combatJsonlPath();
        const QJsonObject errObj{
            {"status", "DIRECT_UNIFIED_PLAN_FAILED"},
            {"day", m_pMap->getCurrentDay()},
            {"player", m_pPlayer->getPlayerID()},
            {"actors", static_cast<qint64>(ws.input.actors.size())},
            {"strict", strictCoordinatedFailureMode()},
        };
        if (!Coordinator::appendTraceRecords(errPath, {QString::fromUtf8(QJsonDocument(errObj).toJson(QJsonDocument::Compact))}))
        {
            qWarning() << "Combat error record write failed:" << errPath;
        }
    }
    m_teamSelection = TurnPlanState::UnifiedReady;
    m_assignment = Coordinator::AssignmentResult{};
    Coordinator::dropFollowCandidates(ws.input);
}

void CoordinatedAi::buildTurnPlan()
{
    resetTurnPlanState();
    ++m_planSequence;
    const Coordinator::DecisionTraceIdentity traceIdentity{
        .day = m_pMap->getCurrentDay(),
        .playerId = m_pPlayer->getPlayerID(),
        .planSequence = m_planSequence,
        .horizonTurns = m_propertyStock.horizonTurns(),
    };
    m_decisionTrace = m_coachQuietMode ? nullptr : openDecisionTraceFor(traceIdentity);
    if (m_decisionTrace != nullptr)
    {
        m_decisionTrace->record(
            QStringLiteral("PLAN_BEGIN"),
            QStringLiteral("mapWidth=%1 mapHeight=%2 properties=%3")
                .arg(m_dayStartKnowledge.width())
                .arg(m_dayStartKnowledge.height())
                .arg(m_properties.size()));
        if (!m_decisionTrace->flush())
        {
            m_decisionTrace.reset();
        }
    }
    const bool timed = m_decisionTrace != nullptr || Coordinator::planningTimingAuditEnabled();
    m_factLayersNanos = 0;
    m_propertyStockBuildNanos = 0;
    m_coPowerCheckNanos = 0;
    recordPropertyDecisionTrace();

    const auto combat = Coordinator::combatMode();
    const bool legacyHarnessRequested =
        qgetenv("COW_AI_ARENA_TEST") == "1" ||
        qgetenv("COW_COMBAT_EXECUTE_FIXED_ORDERS") == "1" ||
        qgetenv("COW_COORDINATED_LEGACY_TRIALS") == "1" ||
        !localSessionMenu();
    const bool directUnifiedActing = m_coachQuietMode
        ? true
        : ((combat == Coordinator::CombatMode::Acting) && !legacyHarnessRequested);
    m_directUnifiedTurnActive = directUnifiedActing;
    if (!directUnifiedActing)
    {
        m_assignment = Coordinator::AssignmentResult{};
        return;
    }

    TurnPlanWorkspace ws(*m_pMap, m_dayStartKnowledge, m_attackOpportunities, m_properties, m_propertyStock,
                         sharedLuckOracle(), sharedAverageOracle());
    ws.traceIdentity = traceIdentity;
    ws.timed = timed;
    ws.profilePath = unifiedProfilePath();
    ws.profileEnabled = !ws.profilePath.isEmpty();
    ws.directUnifiedActing = directUnifiedActing;
    ws.input.actionIds = Coordinator::engineActionIds();
    ws.input.unitLinks = linkKnownUnits(m_dayStartKnowledge);
    ws.stockValuer.emplace(m_propertyStock, ws.input.unitLinks, Coordinator::SequentialTierAuditMode::Full);
    ws.input.pStockValuer = &*ws.stockValuer;
    ws.input.pTrace = m_decisionTrace.get();
    ws.input.measureTimings = timed;

    ensureTurnLuckNonce();
    ws.oracle.setLuckPeek(m_turnLuckNonce, m_pPlayer->getPlayerID());
    ws.replyBoard = std::make_shared<const Coordinator::ReplyBoard>(Coordinator::replyBoardOf(m_dayStartKnowledge));
    if (localSessionMenu())
    {
        ws.input.replyPrediction = {
            .mode = Coordinator::ReplyPrediction::Recorded,
            .board = ws.replyBoard,
            .tally = std::make_shared<Coordinator::ReplyPredictionTally>(),
        };
    }

    buildAssignmentActors(ws);
    ws.hasUnresolvedBreakableTerrainKill = runBreakthroughCandidatePasses(ws);
    if (ws.timed)
    {
        for (const Coordinator::AssignmentActor & actor : ws.input.actors)
        {
            if (ws.stockValuer->affectsStock(actor.engineUnitId))
            {
                ++ws.stockCoupledActors;
            }
        }
    }
    seedAndSolveUnifiedAssignment(ws);
}

Unit* CoordinatedAi::plannableUnit(
    const Coordinator::KnownUnit & known, bool changesHeadquartersRoute) const
{
    // Each fact is read only where every earlier one admits the unit, so the engine and script calls stop early.
    Coordinator::PlannableUnitFacts facts{.movedInSnapshot = known.hasMoved};
    if (!facts.movedInSnapshot)
    {
        facts.relation = m_dayStartKnowledge.relation(known.ownerId);
    }
    Unit* pUnit = nullptr;
    if (!facts.movedInSnapshot && facts.relation == Coordinator::Relation::Own)
    {
        pUnit = Coordinator::liveUnitFor(*m_pMap, known);
        facts.mapped = pUnit != nullptr;
    }
    if (facts.mapped)
    {
        facts.movedLive = pUnit->getHasMoved();
    }
    if (facts.mapped && !facts.movedLive)
    {
        facts.normalAi = pUnit->getAiMode() == GameEnums::GameAi_Normal;
    }
    if (facts.normalAi)
    {
        Terrain * pActorTerrain = m_pMap->onMap(known.x, known.y) ? m_pMap->getTerrain(known.x, known.y) : nullptr;
        Building * pActorBuilding = pActorTerrain != nullptr ? pActorTerrain->getBuilding() : nullptr;
        const bool occupiesOwnFactory =
            pActorBuilding != nullptr && pActorBuilding->getOwner() == m_pPlayer && pActorBuilding->isProductionBuilding();
        facts.firesOrCaptures = known.canFire || pUnit->canCapture() || occupiesOwnFactory;
    }
    if (!Coordinator::unitPlannable(facts,changesHeadquartersRoute))
    {
        return nullptr;
    }
    return pUnit;
}

std::vector<Coordinator::KnownUnitLink>
CoordinatedAi::linkKnownUnits(
    const Coordinator::BattlefieldKnowledge & knowledge) const
{
    std::vector<Coordinator::KnownUnitLink> links;
    links.reserve(knowledge.units().size());
    for (const Coordinator::KnownUnit & known : knowledge.units())
    {
        Coordinator::KnownUnitLink link;
        Unit* pUnit = Coordinator::liveUnitFor(*m_pMap, known);
        if (pUnit != nullptr)
        {
            link.engineUnitId = pUnit->getUniqueID();
            link.tile = Coordinator::TilePoint{known.x, known.y};
        }
        links.push_back(link);
    }
    return links;
}

std::vector<Coordinator::CandidateBundle>
CoordinatedAi::candidatesFor(
    const Coordinator::BattlefieldKnowledge & knowledge,
    const Coordinator::AttackOpportunityField & enemyReach,
    std::span<const Coordinator::PropertyFacts> properties,
    const Coordinator::PropertyStockField & propertyStock,
    Coordinator::DamageOracle & oracle,
    qint32 actorUnitIndex,
    Coordinator::BundleBuildStats & stats,
    Coordinator::ReplyFactsBuilder* pReplyFacts,
    std::span<const Coordinator::TilePoint> followTiles,
    std::optional<std::size_t>* pTodayCount,
    Coordinator::BundleBuildCache* pCache)
{
    const Coordinator::BundleBuildContext context{
        .map = *m_pMap,
        .player = *m_pPlayer,
        .knowledge = knowledge,
        .enemyReach = enemyReach,
        .properties = properties,
        .mobility = m_mobilityFields,
        .propertyStock = propertyStock,
        .oracle = oracle,
        .valuation = Coordinator::makeValuationContext(*m_pMap),
        .pTrace = m_decisionTrace.get(),
        .pReplyFacts = pReplyFacts,
        .followTiles = followTiles,
        .pCache = pCache,
    };
    return Coordinator::buildCandidateBundles(
        context, actorUnitIndex, stats, pTodayCount);
}

const Coordinator::AssignmentResult::Selection*
CoordinatedAi::selectionForAction(qint32 actionIndex) const
{
    for (const Coordinator::AssignmentResult::Selection &
         selection : m_assignment.selections)
    {
        if (selection.actionIndex == actionIndex)
        {
            return &selection;
        }
    }
    return nullptr;
}

void CoordinatedAi::recordCaptureDecisions(
    const Coordinator::AssignmentInput & input)
{
    if (m_decisionTrace == nullptr)
    {
        return;
    }
    const std::vector<Coordinator::KnownUnit> & units =
        m_dayStartKnowledge.units();
    for (std::size_t knowledgeIndex = 0;
         knowledgeIndex < units.size();
         ++knowledgeIndex)
    {
        const Coordinator::KnownUnit & known =
            units[knowledgeIndex];
        if (!known.canCapture ||
            m_dayStartKnowledge.relation(known.ownerId) !=
                Coordinator::Relation::Own)
        {
            continue;
        }
        const Coordinator::AssignmentActor* pActor =
            nullptr;
        for (const Coordinator::AssignmentActor & actor :
             input.actors)
        {
            if (actor.knowledgeUnitIndex ==
                static_cast<std::int32_t>(
                    knowledgeIndex))
            {
                pActor = &actor;
                break;
            }
        }
        if (pActor == nullptr)
        {
            Unit* pLive = Coordinator::liveUnitFor(
                *m_pMap, known);
            QString exclusionReason =
                QStringLiteral("NOT_PLANNABLE");
            if (known.hasMoved)
            {
                exclusionReason =
                    QStringLiteral("KNOWLEDGE_HAS_MOVED");
            }
            else if (pLive == nullptr)
            {
                exclusionReason =
                    QStringLiteral("LIVE_UNIT_MISSING");
            }
            else if (pLive->getHasMoved())
            {
                exclusionReason =
                    QStringLiteral("LIVE_UNIT_HAS_MOVED");
            }
            else if (pLive->getAiMode() !=
                     GameEnums::GameAi_Normal)
            {
                exclusionReason =
                    QStringLiteral("AI_MODE_NOT_NORMAL");
            }
            const Coordinator::TilePoint origin{
                known.x, known.y};
            const std::int32_t currentProperty =
                m_propertyStock.propertyIndexAt(origin);
            const Coordinator::PropertyFacts* pCurrent =
                currentProperty ==
                        Coordinator::NO_PROPERTY_INDEX
                    ? nullptr
                    : &m_properties[
                          static_cast<std::size_t>(
                              currentProperty)];
            const std::int32_t engineUnitId =
                knowledgeIndex <
                        input.unitLinks.size()
                    ? input.unitLinks[knowledgeIndex]
                          .engineUnitId
                    : Coordinator::NO_UNIT;
            m_decisionTrace->record(
                QStringLiteral("CAPTURE_DECISION"),
                QStringLiteral(
                    "actor=%1 actorKnowledge=%2 type=%3 origin=%4 currentProperty=%5 currentCapturePoints=%6 currentCapturerKnowledge=%7 incumbentCandidate=-1 incumbentKind=NONE incumbentDst=(-1,-1) incumbentCompleteValue=NA selectedCandidate=-1 selectedKind=NONE selectedDst=(-1,-1) selectedSeatedValue=0 selectedCompleteValue=NA selectionPhase=NONE stayCaptureCandidate=-1 stayCaptureCompleteValue=NA abandonedPartialCapture=NA partialCaptureAtPlanStart=%8 abandonmentReason=NO_COORDINATED_FINAL_ACTION incumbentCompleteKnown=false selectedCompleteKnown=false stayCaptureCompleteKnown=false completeValueScope=NONE decisionBasis=EXCLUDED diagnosticApplicable=false excluded=true exclusionReason=%9")
                    .arg(engineUnitId)
                    .arg(knowledgeIndex)
                    .arg(known.unitId)
                    .arg(Coordinator::traceTile(origin))
                    .arg(currentProperty)
                    .arg(
                        pCurrent == nullptr
                            ? 0
                            : pCurrent->capturePoints)
                    .arg(
                        pCurrent == nullptr
                            ? Coordinator::NO_CAPTURER
                            : pCurrent->capturerIndex)
                    .arg(Coordinator::traceBool(
                        pCurrent != nullptr &&
                        pCurrent->capturerIndex ==
                            static_cast<std::int32_t>(
                                knowledgeIndex) &&
                        pCurrent->capturePoints > 0))
                    .arg(exclusionReason));
            continue;
        }
        const Coordinator::AssignmentActor & actor =
            *pActor;
        const Coordinator::AssignmentResult::Selection*
            pSelection = nullptr;
        for (const Coordinator::AssignmentResult::Selection &
             selection : m_assignment.selections)
        {
            if (selection.engineUnitId ==
                actor.engineUnitId)
            {
                pSelection = &selection;
                break;
            }
        }
        const Coordinator::TilePoint origin{
            known.x, known.y};
        const std::int32_t currentProperty =
            m_propertyStock.propertyIndexAt(origin);
        const Coordinator::PropertyFacts* pCurrent =
            currentProperty == Coordinator::NO_PROPERTY_INDEX
                ? nullptr
                : &m_properties[
                      static_cast<std::size_t>(
                          currentProperty)];

        const auto candidateAt =
            [&](std::int32_t candidateIndex)
                -> const Coordinator::CandidateBundle*
        {
            if (candidateIndex < 0 ||
                candidateIndex >=
                    static_cast<std::int32_t>(
                        actor.candidates.size()))
            {
                return nullptr;
            }
            return &actor.candidates[
                static_cast<std::size_t>(
                    candidateIndex)];
        };
        const auto completeKnown =
            [&](std::int32_t candidateIndex)
        {
            return pSelection != nullptr &&
                   candidateIndex >= 0 &&
                   candidateIndex <
                       static_cast<std::int32_t>(
                           pSelection->completeValues.size()) &&
                   pSelection
                       ->completeValues[
                           static_cast<std::size_t>(
                               candidateIndex)]
                       .known;
        };
        const auto completeValue =
            [&](std::int32_t candidateIndex)
        {
            if (!completeKnown(candidateIndex))
            {
                return QStringLiteral("NA");
            }
            return QString::number(
                pSelection
                    ->completeValues[
                        static_cast<std::size_t>(
                            candidateIndex)]
                    .value);
        };

        const std::int32_t incumbentCandidate =
            pSelection == nullptr
                ? Coordinator::NO_CANDIDATE
                : pSelection->greedyCandidateIndex;
        const std::int32_t selectedCandidate =
            pSelection == nullptr
                ? Coordinator::NO_CANDIDATE
                : pSelection->candidateIndex;
        const Coordinator::CandidateBundle* pIncumbent =
            candidateAt(incumbentCandidate);
        const Coordinator::CandidateBundle* pSelected =
            candidateAt(selectedCandidate);
        std::int32_t stayCaptureCandidate =
            Coordinator::NO_CANDIDATE;
        for (std::size_t candidateIndex = 0;
             candidateIndex < actor.candidates.size();
             ++candidateIndex)
        {
            const Coordinator::CandidateBundle & candidate =
                actor.candidates[candidateIndex];
            if (candidate.bundle.destination == origin &&
                captureComponentOf(&candidate) != nullptr)
            {
                stayCaptureCandidate =
                    static_cast<std::int32_t>(
                        candidateIndex);
                break;
            }
        }
        const bool partialCapture =
            pCurrent != nullptr &&
            pCurrent->capturerIndex ==
                actor.knowledgeUnitIndex &&
            pCurrent->capturePoints > 0;
        const bool continuesCurrentCapture =
            pCurrent != nullptr &&
            pSelected != nullptr &&
            pSelected->bundle.destination == origin &&
            captureComponentOf(pSelected) != nullptr;
        const bool abandonedPartialCapture =
            partialCapture && !continuesCurrentCapture;

        m_decisionTrace->record(
            QStringLiteral("CAPTURE_DECISION"),
            QStringLiteral(
                "actor=%1 actorKnowledge=%2 type=%3 origin=%4 currentProperty=%5 currentCapturePoints=%6 currentCapturerKnowledge=%7 incumbentCandidate=%8 incumbentKind=%9 incumbentDst=%10 incumbentCompleteValue=%11 selectedCandidate=%12 selectedKind=%13 selectedDst=%14 selectedSeatedValue=%15 selectedCompleteValue=%16 selectionPhase=%17 stayCaptureCandidate=%18 stayCaptureCompleteValue=%19 abandonedPartialCapture=%20 incumbentCompleteKnown=%21 selectedCompleteKnown=%22 stayCaptureCompleteKnown=%23 completeValueScope=SETTLING_TRIAL_SNAPSHOT decisionBasis=%24 diagnosticApplicable=true excluded=false exclusionReason=NONE")
                .arg(actor.engineUnitId)
                .arg(actor.knowledgeUnitIndex)
                .arg(known.unitId)
                .arg(Coordinator::traceTile(origin))
                .arg(currentProperty)
                .arg(
                    pCurrent == nullptr
                        ? 0
                        : pCurrent->capturePoints)
                .arg(
                    pCurrent == nullptr
                        ? Coordinator::NO_CAPTURER
                        : pCurrent->capturerIndex)
                .arg(incumbentCandidate)
                .arg(
                    pIncumbent == nullptr
                        ? QStringLiteral("NONE")
                        : Coordinator::traceBundleKind(
                              Coordinator::planBundleKindOf(
                                  pIncumbent->bundle)))
                .arg(
                    pIncumbent == nullptr
                        ? Coordinator::traceTile(
                              Coordinator::INVALID_TILE)
                        : Coordinator::traceTile(
                              pIncumbent->bundle.destination))
                .arg(completeValue(
                    incumbentCandidate))
                .arg(selectedCandidate)
                .arg(
                    pSelected == nullptr
                        ? QStringLiteral("NONE")
                        : Coordinator::traceBundleKind(
                              Coordinator::planBundleKindOf(
                                  pSelected->bundle)))
                .arg(
                    pSelected == nullptr
                        ? Coordinator::traceTile(
                              Coordinator::INVALID_TILE)
                        : Coordinator::traceTile(
                              pSelected->bundle.destination))
                .arg(
                    pSelection == nullptr
                        ? 0
                        : pSelection->seatedValue)
                .arg(completeValue(
                    selectedCandidate))
                .arg(
                    pSelection == nullptr
                        ? QStringLiteral("NONE")
                        : Coordinator::traceSelectionPhase(
                              pSelection->phase))
                .arg(stayCaptureCandidate)
                .arg(completeValue(
                    stayCaptureCandidate))
                .arg(Coordinator::traceBool(
                    abandonedPartialCapture))
                .arg(Coordinator::traceBool(
                    completeKnown(incumbentCandidate)))
                .arg(Coordinator::traceBool(
                    completeKnown(selectedCandidate)))
                .arg(Coordinator::traceBool(
                    completeKnown(stayCaptureCandidate)))
                .arg(
                    pSelection == nullptr
                        ? QStringLiteral("NONE")
                        : selectionDecisionBasis(
                              pSelection->phase)));
    }
}

bool CoordinatedAi::useStartOfDayCoPower()
{
    spQmlVectorUnit pUnits = m_pPlayer->getSpUnits();
    spQmlVectorBuilding pBuildings = m_pPlayer->getSpBuildings();
    spQmlVectorUnit pEnemyUnits;
    spQmlVectorBuilding pEnemyBuildings;
    prepareEnemieData(
        pUnits, pBuildings, pEnemyUnits, pEnemyBuildings);
    return useCOPower(pUnits, pEnemyUnits);
}

void CoordinatedAi::invalidateSelectedTeam(qint32 actionIndex,qint32 unit,const QString &reason,bool &replanAllowed)
{
    if (isCombatJsonlEnabled())
    {
        const QString status = m_teamSelection == TurnPlanState::UnifiedReady
            ? QStringLiteral("OPEN_TACTICAL_TEAM_INVALIDATED")
            : QStringLiteral("UNIFIED_PLAN_UNBUILT_INVALIDATED");
        const QJsonObject invalidation{{"status", status},
            {"day", m_pMap->getCurrentDay()}, {"player", m_pPlayer->getPlayerID()},
            {"planSequence", static_cast<qint64>(m_planSequence)}, {"unit", unit},
            {"actionIndex", actionIndex}, {"reason", reason}};
        const QString path = combatJsonlPath();
        if (!Coordinator::appendTraceRecords(path, {QString::fromUtf8(QJsonDocument(invalidation).toJson(QJsonDocument::Compact))}))
        {
            qWarning() << "Selected team invalidation record write failed:" << path;
        }
    }
    const bool directActive = m_directUnifiedTurnActive;
    resetTurnPlanState();
    m_teamSelection = directActive ? TurnPlanState::UnifiedReady : TurnPlanState::Unbuilt;
    if (replanAllowed)
    {
        replanAllowed = false;
        m_factLayersDay = UNBUILT_DAY;
        m_planDay = UNBUILT_DAY;
        if (ensureFactLayers())
        {
            ensureTurnPlan();
        }
    }
    else if (directActive)
    {
        const QString errMsg = QStringLiteral("[COORD][ERROR] Direct unified replan budget exhausted on day %1 player %2 unit %3 reason=%4")
            .arg(m_pMap->getCurrentDay())
            .arg(m_pPlayer->getPlayerID())
            .arg(unit)
            .arg(reason);
        CONSOLE_PRINT(errMsg, GameConsole::eERROR);
    }
}

bool CoordinatedAi::executeNextPlannedAction()
{
    bool replanAllowed = true;
    if(m_pendingExpectedFire)
    {
        const auto index=*m_pendingExpectedFire;
        const auto outcome=m_expectedFireResults.at(index);
        m_pendingExpectedFire.reset();
        // Only replan when alive/dead or rounded HP steps diverge while later orders stay legal.
        const auto observed=[&](qint32 id){
            auto *unit=m_pMap->getUnit(id);
            return unit?std::max(0.0,double(unit->getHp())):0.0;
        };
        constexpr double COMBAT_HP_STEP_EPSILON = 1e-6;
        const auto roundedSteps=[&](double hp){
            return hp <= 0.0 ? 0 : static_cast<qint32>(std::ceil(hp - COMBAT_HP_STEP_EPSILON));
        };
        const double obsShooter = observed(outcome.shooter);
        const double obsTarget = observed(outcome.target);
        // Only replan on step divergence when outcomes worsened or another queued unit still targets this victim.
        bool laterActionSharesTarget = false;
        for (std::size_t k = m_executionCursor; k < m_assignment.executionOrder.size(); ++k)
        {
            const auto & pending = m_assignment.plan.action(m_assignment.executionOrder[k]);
            if (pending.state == Coordinator::PlanActionState::Pending &&
                pending.targetUnitId == outcome.target)
            {
                laterActionSharesTarget = true;
                break;
            }
        }
        const bool shooterWorse = roundedSteps(obsShooter) < roundedSteps(outcome.shooterHp);
        const bool targetStronger = roundedSteps(obsTarget) > roundedSteps(outcome.targetHp);
        const bool sharedTargetStepsChanged =
            laterActionSharesTarget && roundedSteps(obsTarget) != roundedSteps(outcome.targetHp);
        const bool outcomeChanged =
            (obsShooter <= 0.0) != (outcome.shooterHp <= 0.0) ||
            (obsTarget <= 0.0) != (outcome.targetHp <= 0.0) ||
            shooterWorse || targetStronger || sharedTargetStepsChanged;
        // Replan after a kill if a remaining unmoved friendly can now traverse the opened tile or cleared ZoC.
        bool killOpenedPathForRemaining = false;
        if (!outcomeChanged && !m_planHasOmniscientPostKill && obsTarget <= 0.0 && m_executionCursor < m_assignment.executionOrder.size())
        {
            const Coordinator::TilePoint clearedTile = m_assignment.plan.action(index).target;
            if (clearedTile != Coordinator::INVALID_TILE)
            {
                for (std::size_t k = m_executionCursor; k < m_assignment.executionOrder.size(); ++k)
                {
                    const auto & pending = m_assignment.plan.action(m_assignment.executionOrder[k]);
                    if (pending.state != Coordinator::PlanActionState::Pending)
                        continue;
                    Unit * pPendingUnit = m_pMap->getUnit(pending.unitId);
                    if (pPendingUnit == nullptr || pPendingUnit->getHasMoved())
                        continue;
                    Coordinator::SingleTurnMoveMap pendingPfs(m_mobilityFields, *m_pMap, *pPendingUnit, *m_pPlayer);
                    if (pendingPfs.isReachable(clearedTile.x, clearedTile.y))
                    {
                        killOpenedPathForRemaining = true;
                        break;
                    }
                    for (const Coordinator::EntryDirection dir : Coordinator::ENTRY_DIRECTIONS)
                    {
                        const Coordinator::StepVector step = Coordinator::entryStep(dir);
                        const qint32 nx = clearedTile.x + step.dx;
                        const qint32 ny = clearedTile.y + step.dy;
                        if (m_pMap->onMap(nx, ny) && pendingPfs.isReachable(nx, ny))
                        {
                            killOpenedPathForRemaining = true;
                            break;
                        }
                    }
                    if (killOpenedPathForRemaining)
                        break;
                }
            }
        }
        if (obsTarget <= 0.0)
            m_stealthMemory.erase(outcome.target);
        if (outcomeChanged)
            invalidateSelectedTeam(index, outcome.shooter, QStringLiteral("NATIVE_COMBAT_OUTCOME_CHANGED"), replanAllowed);
        else if (killOpenedPathForRemaining)
            invalidateSelectedTeam(index, outcome.shooter, QStringLiteral("ENEMY_KILLED_TILE_OPENED"), replanAllowed);
    }
    if (m_executionCursor < m_assignment.executionOrder.size())
    {
        bool newlyRevealedEnemy = false;
        const qint32 playerCount = m_pMap->getPlayerCount();
        for (qint32 pid = 0; pid < playerCount && !newlyRevealedEnemy; ++pid)
        {
            Player * pOther = m_pMap->getPlayer(pid);
            if (pOther == nullptr || pOther->getIsDefeated() || m_pPlayer->checkAlliance(pOther) != GameEnums::Alliance_Enemy)
            {
                continue;
            }
            spQmlVectorUnit pEnemyUnits = pOther->getSpUnits();
            if (pEnemyUnits.get() == nullptr)
            {
                continue;
            }
            for (qint32 ui = 0; ui < pEnemyUnits->size(); ++ui)
            {
                Unit * pU = pEnemyUnits->at(ui);
                if (pU == nullptr || pU->getHpRounded() <= 0)
                {
                    continue;
                }
                if (!pU->isStealthed(m_pPlayer) && !m_visibleEnemyUnitIdsAtPlanStart.contains(pU->getUniqueID()))
                {
                    newlyRevealedEnemy = true;
                    break;
                }
            }
        }
        if (newlyRevealedEnemy)
        {
            const qint32 prevIdx = static_cast<qint32>(m_executionCursor > 0 ? m_executionCursor - 1 : 0);
            invalidateSelectedTeam(prevIdx, Coordinator::NO_UNIT, QStringLiteral("HIDDEN_ENEMY_REVEALED"), replanAllowed);
        }
    }
    // Replan immediately if a previous ACTION_UNLOAD placed a refreshed unmoved plannable unit onto the map.
    if (m_pendingUnload)
    {
        m_pendingUnload = false;
        bool unloadedUnitReady = false;
        const spQmlVectorUnit pOwnUnits = m_pPlayer->getSpUnits();
        if (pOwnUnits.get() != nullptr)
        {
            for (qint32 uIdx = 0; uIdx < pOwnUnits->size(); ++uIdx)
            {
                Unit * pU = pOwnUnits->at(uIdx);
                if (pU == nullptr || pU->getHasMoved() || pU->getAiMode() != GameEnums::GameAi_Normal)
                    continue;
                qint32 existingAct = Coordinator::NO_ACTION;
                const qint32 targetUid = pU->getUniqueID();
                for (qint32 aIdx = 0; aIdx < m_assignment.plan.actionCount(); ++aIdx)
                {
                    if (m_assignment.plan.action(aIdx).unitId == targetUid)
                    {
                        existingAct = aIdx;
                        break;
                    }
                }
                if (existingAct == Coordinator::NO_ACTION)
                {
                    unloadedUnitReady = true;
                    break;
                }
            }
        }
        if (unloadedUnitReady)
        {
            const qint32 prevIdx = static_cast<qint32>(m_executionCursor > 0 ? m_executionCursor - 1 : 0);
            invalidateSelectedTeam(prevIdx, Coordinator::NO_UNIT, QStringLiteral("UNLOADED_UNIT_READY"), replanAllowed);
        }
    }
    if (m_pendingTerrainFire)
    {
        const auto terrainFire = *m_pendingTerrainFire;
        m_pendingTerrainFire.reset();
        Terrain * pTargetTerrain = m_pMap->onMap(terrainFire.tile.x, terrainFire.tile.y)
            ? m_pMap->getTerrain(terrainFire.tile.x, terrainFire.tile.y)
            : nullptr;
        if (pTargetTerrain == nullptr || pTargetTerrain->getHp() <= 0)
        {
            invalidateSelectedTeam(
                static_cast<qint32>(m_executionCursor > 0 ? m_executionCursor - 1 : 0),
                terrainFire.shooter,
                QStringLiteral("TERRAIN_DESTROYED_TILE_OPENED"),
                replanAllowed);
        }
    }
    replanAllowed = true;
    while (m_executionCursor <
           m_assignment.executionOrder.size())
    {
        const qint32 actionIndex =
            m_assignment.executionOrder[m_executionCursor];
        ++m_executionCursor;
        if (m_assignment.plan.action(actionIndex).state !=
            Coordinator::PlanActionState::Pending)
        {
            continue;
        }
        if (performPlannedAction(actionIndex, replanAllowed))
        {
            return true;
        }
    }
    return m_assignment.stockConstructionStatus!=Coordinator::StockConstructionStatus::NotRequested &&
           m_assignment.stockConstructionStatus!=Coordinator::StockConstructionStatus::Complete;
}

bool CoordinatedAi::performPlannedAction(
    qint32 actionIndex, bool & replanAllowed)
{
    const Coordinator::PlannedAction original =
        m_assignment.plan.action(actionIndex);
    const Coordinator::AssignmentResult::Selection*
        pSelection = selectionForAction(actionIndex);
    if (m_decisionTrace != nullptr)
    {
        m_decisionTrace->record(
            QStringLiteral("EXECUTION_ATTEMPT"),
            QStringLiteral(
                "actor=%1 actionIndex=%2 candidate=%3 kind=%4 actionId=%5 path=%6 destination=%7 target=%8 targetUnit=%9")
                .arg(original.unitId)
                .arg(actionIndex)
                .arg(
                    pSelection == nullptr
                        ? Coordinator::NO_CANDIDATE
                        : pSelection->candidateIndex)
                .arg(Coordinator::traceBundleKind(
                    original.kind))
                .arg(original.actionId)
                .arg(Coordinator::tracePath(
                    original.path))
                .arg(Coordinator::traceTile(
                    original.destination))
                .arg(Coordinator::traceTile(
                    original.target))
                .arg(original.targetUnitId));
    }
    const std::optional<quint32> luckPeekNonce =
        (m_teamSelection == TurnPlanState::UnifiedReady && m_turnLuckDay == m_pMap->getCurrentDay())
            ? std::optional<quint32>(m_turnLuckNonce)
            : std::nullopt;
    Coordinator::EngineActionBuildResult result =
        Coordinator::buildEngineAction(
            *m_pMap,
            *m_pPlayer,
            m_assignment.plan.action(actionIndex),
            luckPeekNonce);
    if (m_decisionTrace != nullptr)
    {
        m_decisionTrace->record(
            QStringLiteral("EXECUTION_BUILD"),
            QStringLiteral(
                "actor=%1 actionIndex=%2 attempt=INITIAL success=%3 failure=%4")
                .arg(original.unitId)
                .arg(actionIndex)
                .arg(Coordinator::traceBool(
                    static_cast<bool>(result)))
                .arg(engineActionFailureName(
                    result.failure)));
    }
    if (!result)
    {
        invalidateSelectedTeam(actionIndex, original.unitId, engineActionFailureName(result.failure), replanAllowed);
        return false;
    }
    const bool committed =
        m_assignment.plan.commit(actionIndex);
    if (m_decisionTrace != nullptr)
    {
        m_decisionTrace->record(
            QStringLiteral("EXECUTION_COMMIT"),
            QStringLiteral(
                "actor=%1 actionIndex=%2 success=%3")
                .arg(original.unitId)
                .arg(actionIndex)
                .arg(Coordinator::traceBool(committed)));
    }
    if (!committed)
    {
        invalidateSelectedTeam(actionIndex, original.unitId, QStringLiteral("COMMIT_FAILED"), replanAllowed);
        return false;
    }
    if (m_decisionTrace != nullptr)
    {
        const Coordinator::PlannedAction & finalAction =
            m_assignment.plan.action(actionIndex);
        m_decisionTrace->record(
            QStringLiteral("EXECUTION_RESULT"),
            QStringLiteral(
                "actor=%1 actionIndex=%2 success=true finalKind=%3 finalActionId=%4 finalDestination=%5 finalTarget=%6")
                .arg(finalAction.unitId)
                .arg(actionIndex)
                .arg(Coordinator::traceBundleKind(
                    finalAction.kind))
                .arg(finalAction.actionId)
                .arg(Coordinator::traceTile(
                    finalAction.destination))
                .arg(Coordinator::traceTile(
                    finalAction.target)));
        m_decisionTrace->flush();
    }
    const Coordinator::PlannedAction & finalActionRef = m_assignment.plan.action(actionIndex);
    spGameAction actionToEmit = result.action;
    if (m_teamSelection == TurnPlanState::UnifiedReady)
    {
        if (m_expectedFireResults.contains(actionIndex))
        {
            m_pendingExpectedFire = actionIndex;
        }
        else if (Coordinator::isTerrainTargetId(finalActionRef.targetUnitId))
        {
            m_pendingTerrainFire = ExpectedTerrainFire{finalActionRef.target, finalActionRef.unitId};
        }
    }
    if (actionToEmit.get() != nullptr && actionToEmit->getActionID() == QLatin1String(ACTION_UNLOAD))
    {
        m_pendingUnload = true;
    }
    invalidateActionCaches();
    emit sigPerformAction(actionToEmit);
    return true;
}

bool CoordinatedAi::buildUnits(spQmlVectorBuilding & pBuildings, spQmlVectorUnit & pUnits,
                               spQmlVectorUnit & pEnemyUnits, spQmlVectorBuilding & pEnemyBuildings)
{
    Q_UNUSED(pBuildings)
    Q_UNUSED(pUnits)
    Q_UNUSED(pEnemyUnits)
    Q_UNUSED(pEnemyBuildings)
    if (m_pMap == nullptr || m_pPlayer == nullptr)
    {
        return false;
    }
    m_aiStep = AISteps::buildUnits;
    const qint32 currentDay = m_pMap->getCurrentDay();
    const qint32 currentFunds = m_pPlayer->getFunds();
    const std::vector<Coordinator::TilePoint> openSites = collectOpenProductionSites(m_pMap, m_pPlayer);
    // Plan once per day, or replan whenever mid-day funds or the open production site set changes.
    if (m_unifiedProductionDay != currentDay || currentFunds != m_unifiedProductionFunds ||
        openSites != m_unifiedOpenSites)
    {
        m_unifiedBuildQueue.clear();
        m_unifiedBuildCursor = 0;
        m_unifiedProductionDay = currentDay;
        m_unifiedProductionFunds = currentFunds;
        m_unifiedOpenSites = openSites;
        if (!openSites.empty() && currentFunds > 0)
        {
            using ProfileClock = std::chrono::steady_clock;
            const QString profilePath = unifiedProfilePath();
            const bool profileEnabled = !profilePath.isEmpty();
            ProfileClock::time_point profStart;
            double profPrepMs = 0.0;
            double profModelMs = 0.0;
            double profPlanMs = 0.0;
            if (profileEnabled)
            {
                profStart = ProfileClock::now();
            }
            const auto liveKnowledge = Coordinator::BattlefieldKnowledge::capture(*m_pMap, *m_pPlayer);
            updateStealthMemory(liveKnowledge);
            const auto liveProperties = Coordinator::buildPropertyEconomics(*m_pMap, liveKnowledge);
            Coordinator::DamageOracle & liveOracle = sharedAverageOracle();
            if (profileEnabled)
            {
                const auto now = ProfileClock::now();
                profPrepMs = std::chrono::duration_cast<std::chrono::nanoseconds>(now - profStart).count() / PROFILE_NS_TO_MS;
                profStart = now;
            }
            const auto rememberedStealth = rememberedStealthEnemies();
            std::int64_t & turnWork = ensureTurnWorkPool();
            const std::int64_t prodAllowanceBefore = turnWork;
            // Reserve half of turnWork for own planBuilds so enemy rollouts cannot starve it.
            const std::int64_t modelShare = turnWork / 2;
            std::int64_t modelWork = modelShare;
            const auto model = Coordinator::buildLiveUnifiedProductionModel(
                *m_pMap, *m_pPlayer, liveKnowledge, m_mobilityFields, liveOracle, liveProperties, m_propertyStock, false,
                rememberedStealth, &modelWork, &m_enemyProdCache);
            const std::int64_t modelUsed = std::max<std::int64_t>(0, modelShare - std::max<std::int64_t>(0, modelWork));
            turnWork = std::max<std::int64_t>(0, turnWork - modelUsed);
            if (profileEnabled)
            {
                const auto now = ProfileClock::now();
                profModelMs = std::chrono::duration_cast<std::chrono::nanoseconds>(now - profStart).count() / PROFILE_NS_TO_MS;
                profStart = now;
            }
            const auto planStart = ProfileClock::now();
            Coordinator::ProductionPlan plan;
            Coordinator::runOffMainThreadWithUiPump([&]() {
                plan = model.planBuilds(openSites, Coordinator::toMilliFunds(currentFunds), {}, &turnWork);
            });
            profPlanMs = std::chrono::duration_cast<std::chrono::nanoseconds>(ProfileClock::now() - planStart).count() /
                PROFILE_NS_TO_MS;
            if (profileEnabled)
            {
                appendProfileLine(
                    profilePath,
                    QStringLiteral("ai_build_prep=%1 ai_build_model=%2 ai_build_plan=%3")
                        .arg(profPrepMs, 0, 'f', 1)
                        .arg(profModelMs, 0, 'f', 1)
                        .arg(profPlanMs, 0, 'f', 1));
            }
            m_unifiedBuildQueue = plan.orders;
            runProductionHumanAuditIfEnabled(
                model, plan, openSites, Coordinator::toMilliFunds(currentFunds),
                m_pMap->getCurrentDay(), m_pPlayer->getPlayerID());

            if (isCombatJsonlEnabled())
            {
                QJsonArray orderArr;
                for (const auto & ord : plan.orders)
                {
                    orderArr.append(QJsonObject{
                        {"tile", QJsonArray{ord.tile.x, ord.tile.y}},
                        {"unitId", ord.unitId},
                        {"cost", qint64(ord.cost)},
                        {"utility", qint64(ord.utility)},
                        {"capperGain", qint64(ord.capperGain)},
                        {"combatGain", qint64(ord.combatGain)},
                        {"arrivalTurns", ord.arrivalTurns},
                    });
                }
                QJsonArray openSiteArr;
                for (const auto & st : openSites)
                {
                    const bool builtThisSite = std::ranges::any_of(plan.orders, [&](const Coordinator::ProductionBuildOrder & o) {
                        return o.tile == st;
                    });
                    QString bldgId;
                    Coordinator::MilliFunds minSiteCost = 0;
                    Coordinator::MilliFunds maxAffordUtil = 0;
                    for (const auto & s : model.input().sites)
                    {
                        if (s.owner != Coordinator::OwnerSign::Ours || s.tile != st)
                        {
                            continue;
                        }
                        bldgId = s.buildingId;
                        const bool siteBuildsCapper = std::ranges::any_of(s.buildableTemplateIndices, [&](int ti) {
                            return ti >= 0 && static_cast<std::size_t>(ti) < model.input().templates.size() &&
                                model.input().templates[static_cast<std::size_t>(ti)].canCapture;
                        });
                        const bool probeUtil = !builtThisSite && !siteBuildsCapper;
                        for (std::size_t k = 0; k < s.buildableTemplateIndices.size(); ++k)
                        {
                            const int ti = s.buildableTemplateIndices[k];
                            if (ti < 0 || static_cast<std::size_t>(ti) >= model.input().templates.size())
                            {
                                continue;
                            }
                            const Coordinator::MilliFunds c = k < s.buildableTemplateCosts.size()
                                ? s.buildableTemplateCosts[k]
                                : model.input().templates[static_cast<std::size_t>(ti)].cost;
                            if (c <= 0)
                            {
                                continue;
                            }
                            if (minSiteCost == 0 || c < minSiteCost)
                            {
                                minSiteCost = c;
                            }
                            if (probeUtil && c <= plan.remainingFunds)
                            {
                                const Coordinator::MilliFunds u = model.zeroCostSpawnHorizonValue(st, ti) - c;
                                if (u > maxAffordUtil)
                                {
                                    maxAffordUtil = u;
                                }
                            }
                        }
                        break;
                    }
                    openSiteArr.append(QJsonObject{
                        {"tile", QJsonArray{st.x, st.y}},
                        {"buildingId", bldgId},
                        {"minCost", qint64(minSiteCost)},
                        {"maxAffordableUtility", qint64(maxAffordUtil)},
                    });
                }
                const QJsonObject prodRecord{
                    {"mode", "UNIFIED_PRODUCTION"},
                    {"day", currentDay},
                    {"player", m_pPlayer->getPlayerID()},
                    {"funds", currentFunds},
                    {"nextTurnIncome", qint64(model.nextTurnIncome())},
                    {"openSites", static_cast<qint32>(openSites.size())},
                    {"openSiteDetails", openSiteArr},
                    {"choseSave", plan.choseSave},
                    {"todayUtility", qint64(plan.todayUtility)},
                    {"tomorrowUtility", qint64(plan.tomorrowUtility)},
                    {"totalValue", qint64(plan.totalValue)},
                    {"saveOnlyValue", qint64(plan.saveOnlyValue)},
                    {"spentFunds", qint64(plan.spentFunds)},
                    {"planMs", profPlanMs},
                    {"prodAllowanceBefore", qint64(prodAllowanceBefore)},
                    {"remainingTurnWork", qint64(turnWork)},
                    {"workUsed", qint64(plan.workUsed)},
                    {"budgetExhausted", plan.budgetExhausted},
                    {"orders", orderArr},
                };
                const QString prodPath = combatJsonlPath();
                if (!Coordinator::appendTraceRecords(
                        prodPath, {QString::fromUtf8(QJsonDocument(prodRecord).toJson(QJsonDocument::Compact))}))
                {
                    qWarning() << "Production comparison record write failed:" << prodPath;
                }
            }
        }
    }

    while (m_unifiedBuildCursor < m_unifiedBuildQueue.size())
    {
        const Coordinator::ProductionBuildOrder & order = m_unifiedBuildQueue[m_unifiedBuildCursor++];
        qint32 matchedCost = 0;
        spGameAction pAction = createBuildUnitGameAction(
            m_pMap, order,
            [this](spGameAction & act, const QString & id, qint32 cost) { addMenuItemData(act, id, cost); },
            &matchedCost);
        if (pAction.get() != nullptr)
        {
            m_unifiedProductionFunds = std::max<qint32>(0, m_pPlayer->getFunds() - matchedCost);
            std::erase(m_unifiedOpenSites, order.tile);
            invalidateActionCaches();
            emit sigPerformAction(pAction);
            return true;
        }
    }
    m_unifiedProductionFunds = m_pPlayer->getFunds();
    return false;
}

bool CoordinatedAi::strictCoordinatedFailureMode() const
{
    const QString envStrict = qEnvironmentVariable("COW_COORDINATED_STRICT");
    if (envStrict == QLatin1StringView("1"))
    {
        return true;
    }
    if (envStrict == QLatin1StringView("0"))
    {
        return false;
    }
    Mainapp * pApp = Mainapp::getInstance();
    return pApp != nullptr && pApp->getNoUi();
}

bool CoordinatedAi::unifiedSpecialActionsActive() const
{
    if (m_pMap == nullptr || m_pPlayer == nullptr)
    {
        return false;
    }
    if (Coordinator::combatMode() != Coordinator::CombatMode::Acting)
    {
        return false;
    }
    if (qEnvironmentVariable("COW_AI_ARENA_TEST") == QLatin1StringView("1") ||
        qEnvironmentVariable("COW_COMBAT_EXECUTE_FIXED_ORDERS") == QLatin1StringView("1") ||
        qEnvironmentVariable("COW_COORDINATED_LEGACY_TRIALS") == QLatin1StringView("1") ||
        !localSessionMenu())
    {
        return false;
    }
    return true;
}

bool CoordinatedAi::useBuildingActions(spQmlVectorBuilding & pBuildings, spQmlVectorUnit & pUnits)
{
    Q_UNUSED(pBuildings)
    Q_UNUSED(pUnits)
    if (unifiedSpecialActionsActive())
    {
        return tryExecuteUnifiedBuildingActions(true);
    }
    return CoreAI::useBuilding(pBuildings, pUnits);
}

bool CoordinatedAi::tryPrePlanSpecialActions()
{
    if (tryExecuteUnifiedBuildingActions(false))
    {
        return true;
    }
    if (tryExecuteUnifiedCoBoarding())
    {
        return true;
    }
    if (tryExecuteUnifiedSiloAction(false))
    {
        return true;
    }
    return false;
}

bool CoordinatedAi::tryPostPlanSpecialActions()
{
    if (tryExecuteUnifiedUnitSpecialActions())
    {
        return true;
    }
    if (tryExecuteUnifiedSiloAction(true))
    {
        return true;
    }
    if (tryExecuteUnifiedBuildingActions(true))
    {
        return true;
    }
    return false;
}

namespace
{
    qint32 effectiveUnpoweredMovement(Unit* pUnit, QPoint pos)
    {
        if (pUnit == nullptr)
        {
            return 0;
        }
        Player* pOwner = pUnit->getOwner();
        if (pOwner == nullptr)
        {
            return std::max<qint32>(0, pUnit->getMovementpoints(pos));
        }
        const ScopedUnpoweredCos guard(*pOwner);
        return std::max<qint32>(0, pUnit->getMovementpoints(pos));
    }

    template <typename NeedsRefuelFn>
    std::vector<Coordinator::SpecialActionUnit> collectSpecialActionBoardUnits(
        GameMap* pMap, Player* pViewer, Unit*& pSampleFriendly, NeedsRefuelFn && needsRefuelFn)
    {
        std::vector<Coordinator::SpecialActionUnit> boardUnits;
        if (pMap == nullptr || pViewer == nullptr)
        {
            return boardUnits;
        }
        const qint32 playerCount = pMap->getPlayerCount();
        for (qint32 pid = 0; pid < playerCount; ++pid)
        {
            Player* pOwner = pMap->getPlayer(pid);
            if (pOwner == nullptr || pOwner->getIsDefeated())
            {
                continue;
            }
            const bool isEnemy = pViewer->isEnemy(pOwner);
            spQmlVectorUnit pUnits = pOwner->getSpUnits();
            if (pUnits.get() == nullptr)
            {
                continue;
            }
            for (qint32 ui = 0; ui < pUnits->size(); ++ui)
            {
                Unit* pUnit = pUnits->at(ui);
                if (pUnit == nullptr || pUnit->getHpRounded() <= 0 || pUnit->isStealthed(pViewer))
                {
                    continue;
                }
                const qint32 x = pUnit->Unit::getX();
                const qint32 y = pUnit->Unit::getY();
                if (!pMap->onMap(x, y))
                {
                    continue;
                }
                Terrain* pTerrain = pMap->getTerrain(x, y);
                if (pTerrain == nullptr || pTerrain->getUnit() != pUnit)
                {
                    continue;
                }
                if (isEnemy && !pViewer->getFieldVisible(x, y))
                {
                    continue;
                }
                if (!isEnemy && pSampleFriendly == nullptr)
                {
                    pSampleFriendly = pUnit;
                }
                boardUnits.push_back(Coordinator::SpecialActionUnit{
                    .tile = Coordinator::TilePoint{x, y},
                    .replacementCost = Coordinator::toMilliFunds(std::max<qint32>(0, pUnit->getUnitCosts())),
                    .hpSteps = pUnit->getHpRounded(),
                    .isEnemy = isEnemy,
                    .hasMoved = pUnit->getHasMoved(),
                    .needsSupplyRefill = needsRefuelFn(pUnit),
                    .engineUnitId = pUnit->getUniqueID(),
                    .realHp = pUnit->getHp(),
                    .loadedCargoCapital = Coordinator::visibleLoadedCargoCapital(pUnit, pViewer),
                    .isExactOwner = (pUnit->getOwner() == pViewer),
                });
            }
        }
        return boardUnits;
    }

    class ScopedTemporaryCoUnit
    {
    public:
        ScopedTemporaryCoUnit(CO* pCo, Unit* pUnit)
            : m_pCo(pCo)
        {
            if (m_pCo != nullptr)
            {
                m_pCo->setCOUnit(pUnit, true);
            }
        }

        ~ScopedTemporaryCoUnit()
        {
            if (m_pCo != nullptr)
            {
                // swap=true skips onCOUnitLost side effects during hypothetical aura probes.
                m_pCo->setCOUnit(nullptr, true);
            }
        }

        ScopedTemporaryCoUnit(const ScopedTemporaryCoUnit &) = delete;
        ScopedTemporaryCoUnit & operator=(const ScopedTemporaryCoUnit &) = delete;

    private:
        CO* m_pCo{nullptr};
    };

    class ScopedTemporaryPlayerFunds
    {
    public:
        ScopedTemporaryPlayerFunds(Player* pPlayer, qint32 deductFunds)
            : m_pPlayer(pPlayer)
            , m_savedFunds(pPlayer != nullptr ? pPlayer->getFunds() : 0)
        {
            if (m_pPlayer != nullptr && deductFunds > 0)
            {
                m_pPlayer->setFunds(std::max<qint32>(0, m_savedFunds - deductFunds));
                m_modified = true;
            }
        }

        ~ScopedTemporaryPlayerFunds()
        {
            if (m_pPlayer != nullptr && m_modified)
            {
                m_pPlayer->setFunds(m_savedFunds);
            }
        }

        ScopedTemporaryPlayerFunds(const ScopedTemporaryPlayerFunds &) = delete;
        ScopedTemporaryPlayerFunds & operator=(const ScopedTemporaryPlayerFunds &) = delete;

    private:
        Player* m_pPlayer{nullptr};
        qint32 m_savedFunds{0};
        bool m_modified{false};
    };

    std::vector<Coordinator::TilePoint> collectProjectedOpenProductionSites(
        GameMap* pMap, Player* pPlayer, const Coordinator::AssignmentResult & assignment)
    {
        std::vector<Coordinator::TilePoint> openSites;
        if (pMap == nullptr || pPlayer == nullptr)
        {
            return openSites;
        }
        spQmlVectorBuilding pBuildings = pPlayer->getSpBuildings();
        if (pBuildings.get() == nullptr)
        {
            return openSites;
        }
        std::set<std::pair<qint32, qint32>> vacatedTiles;
        std::set<std::pair<qint32, qint32>> occupiedDestTiles;
        for (const qint32 actionIdx : assignment.executionOrder)
        {
            const Coordinator::PlannedAction & pa = assignment.plan.action(actionIdx);
            const Coordinator::TilePoint orig = !pa.path.empty() ? pa.path.front() : pa.destination;
            if (pa.destination != orig)
            {
                vacatedTiles.emplace(orig.x, orig.y);
            }
            if (pa.actionId != CoreAI::ACTION_LOAD)
            {
                occupiedDestTiles.emplace(pa.destination.x, pa.destination.y);
            }
        }
        spGameAction probeAction = MemoryManagement::create<GameAction>(CoreAI::ACTION_BUILD_UNITS, pMap);
        for (qint32 i = 0; i < pBuildings->size(); ++i)
        {
            Building* pBuilding = pBuildings->at(i);
            if (pBuilding == nullptr || !pBuilding->isProductionBuilding() || pBuilding->getTerrain() == nullptr)
            {
                continue;
            }
            const qint32 bx = pBuilding->Building::getX();
            const qint32 by = pBuilding->Building::getY();
            const Coordinator::TilePoint tile{bx, by};
            if (occupiedDestTiles.contains({bx, by}))
            {
                continue;
            }
            Unit* pOccupant = pBuilding->getTerrain()->getUnit();
            if (pOccupant != nullptr)
            {
                if (pOccupant->getOwner() != pPlayer || !vacatedTiles.contains({bx, by}))
                {
                    continue;
                }
                if (pBuilding->getConstructionList().isEmpty())
                {
                    continue;
                }
                openSites.push_back(tile);
                continue;
            }
            probeAction->setTarget(QPoint(bx, by));
            if (probeAction->canBePerformed())
            {
                openSites.push_back(tile);
            }
        }
        return openSites;
    }
} // namespace

bool CoordinatedAi::tryExecuteUnifiedBuildingActions(bool allowFriendlySplash)
{
    if (m_pMap == nullptr || m_pPlayer == nullptr)
    {
        return false;
    }

    spQmlVectorBuilding pBuildings = m_pPlayer->getSpBuildings();
    if (pBuildings.get() == nullptr || pBuildings->size() <= 0)
    {
        return false;
    }

    const qint32 width = m_pMap->getMapWidth();
    const qint32 height = m_pMap->getMapHeight();
    Unit* pSampleFriendly = nullptr;
    std::optional<std::vector<Coordinator::SpecialActionUnit>> cachedBoardUnits;
    const auto ensureBoardUnits = [&]() -> const std::vector<Coordinator::SpecialActionUnit> & {
        if (!cachedBoardUnits.has_value())
        {
            cachedBoardUnits = collectSpecialActionBoardUnits(
                m_pMap, m_pPlayer, pSampleFriendly, [this](Unit* pU) { return needsRefuel(pU); });
        }
        return *cachedBoardUnits;
    };

    const GameRules* pRules = m_pMap->getGameRules();
    const bool specialDestruction = pRules != nullptr && pRules->getSpecialDestruction();
    Interpreter* pInterpreter = Interpreter::getInstance();
    std::int64_t & buildingProdWork = ensureTurnWorkPool();
    std::optional<Coordinator::UnifiedProductionModel> cachedProdModel;
    const auto ensureProdModel = [&]() -> const Coordinator::UnifiedProductionModel & {
        if (!cachedProdModel.has_value())
        {
            const auto liveKnowledge = Coordinator::BattlefieldKnowledge::capture(*m_pMap, *m_pPlayer);
            const auto liveProperties = Coordinator::buildPropertyEconomics(*m_pMap, liveKnowledge);
            Coordinator::DamageOracle & liveOracle = sharedAverageOracle();
            const auto rememberedStealth = rememberedStealthEnemies();
            cachedProdModel.emplace(Coordinator::buildLiveUnifiedProductionModel(
                *m_pMap, *m_pPlayer, liveKnowledge, m_mobilityFields, liveOracle, liveProperties, m_propertyStock, true,
                rememberedStealth, &buildingProdWork, &m_enemyProdCache));
        }
        return *cachedProdModel;
    };

    for (qint32 bi = 0; bi < pBuildings->size(); ++bi)
    {
        Building* pBuilding = pBuildings->at(bi);
        if (pBuilding == nullptr)
        {
            continue;
        }
        const qint32 bx = pBuilding->Building::getX();
        const qint32 by = pBuilding->Building::getY();
        const QStringList actions = pBuilding->getActionList();
        for (const QString & actionId : actions)
        {
            if (actionId.isEmpty() || actionId == QLatin1String(ACTION_BUILD_UNITS))
            {
                continue;
            }
            const bool isBhDoor1 = actionId == QLatin1String(ACTION_BLACKHOLEFACTORY_DOOR1);
            const bool isBhDoor2 = actionId == QLatin1String(ACTION_BLACKHOLEFACTORY_DOOR2);
            const bool isBhDoor3 = actionId == QLatin1String(ACTION_BLACKHOLEFACTORY_DOOR3);
            const bool isNestDoor = actionId == QLatin1String(ACTION_NEST_FACTORY_DOOR);
            const bool isFreeOozium = actionId == QLatin1String(ACTION_PRODUCE_OOZIUM_FREE);
            const bool isSpawner = isBhDoor1 || isBhDoor2 || isBhDoor3 || isNestDoor || isFreeOozium;
            if (!allowFriendlySplash && (isNestDoor || isFreeOozium))
            {
                continue;
            }
            spGameAction pAction = MemoryManagement::create<GameAction>(actionId, m_pMap);
            pAction->setTarget(QPoint(bx, by));
            if (!pAction->canBePerformed())
            {
                continue;
            }

            if (isSpawner)
            {
                spMenuData pMenu = pAction->getMenuStepData();
                if (!pMenu->validData())
                {
                    continue;
                }
                const QStringList menuIds = pMenu->getActionIDs();
                const QVector<qint32> costList = pMenu->getCostList();
                const QVector<bool> enableList = pMenu->getEnabledList();
                QStringList enabledIds;
                for (qint32 i = 0; i < menuIds.size() && i < enableList.size(); ++i)
                {
                    if (enableList[i])
                    {
                        enabledIds.push_back(menuIds[i]);
                    }
                }
                if (enabledIds.isEmpty())
                {
                    continue;
                }
                Coordinator::TilePoint spawnTile{bx, by};
                const QPoint offset = pBuilding->getActionTargetOffset();
                if (isBhDoor1 || isBhDoor2 || isBhDoor3)
                {
                    if (offset != QPoint(0, 0))
                    {
                        spawnTile = Coordinator::TilePoint{bx + offset.x(), by + offset.y()};
                    }
                    else
                    {
                        const qint32 bw = std::max<qint32>(1, pBuilding->getBuildingWidth());
                        qint32 doorOrdinal = 2;
                        if (isBhDoor1)
                        {
                            doorOrdinal = 0;
                        }
                        else if (isBhDoor2)
                        {
                            doorOrdinal = 1;
                        }
                        spawnTile = Coordinator::TilePoint{bx + (doorOrdinal - (bw - 1)), by + 1};
                    }
                }
                else if (isFreeOozium || isNestDoor)
                {
                    spawnTile = Coordinator::TilePoint{bx + offset.x(), by + offset.y()};
                }
                const QString bestId = Coordinator::selectZeroCostDoorUnit(
                    ensureProdModel(), spawnTile, enabledIds);
                for (qint32 i = 0; i < menuIds.size() && i < enableList.size() && i < costList.size(); ++i)
                {
                    if (enableList[i] && menuIds[i] == bestId)
                    {
                        addMenuItemData(pAction, bestId, costList[i]);
                        break;
                    }
                }
                if (pAction->isFinalStep() && pAction->canBePerformed())
                {
                    invalidateActionCaches();
                    emit sigPerformAction(pAction);
                    return true;
                }
                continue;
            }

            // Generic single-target field-selection building weapon (Black Cannon, Mini Cannon, modded cannons).
            if (!pAction->isFinalStep() && pAction->getStepInputType() == QStringLiteral("FIELD"))
            {
                spMarkedFieldData pData = pAction->getMarkedFieldStepData();
                if (pData.get() == nullptr)
                {
                    continue;
                }
                QPoint bestTarget(-1, -1);
                Coordinator::MilliFunds bestGain = 0;
                const QVector<QPoint>* pPoints = pData->getPoints();
                if (pPoints != nullptr)
                {
                    for (const QPoint & pt : *pPoints)
                    {
                        if (!m_pMap->onMap(pt.x(), pt.y()) || !m_pPlayer->getFieldVisible(pt.x(), pt.y()))
                        {
                            continue;
                        }
                        Unit* pTarget = m_pMap->getTerrain(pt.x(), pt.y())->getUnit();
                        if (pTarget == nullptr || pTarget->isStealthed(m_pPlayer) || !m_pPlayer->isEnemyUnit(pTarget))
                        {
                            continue;
                        }
                        const std::int32_t dmgSteps = std::max<std::int32_t>(
                            0, static_cast<std::int32_t>(std::llround(pBuilding->getDamage(pTarget))));
                        const Coordinator::MilliFunds gain = Coordinator::specialDamageCapitalDelta(
                            Coordinator::toMilliFunds(std::max<qint32>(0, pTarget->getUnitCosts())),
                            pTarget->getHpRounded(),
                            dmgSteps,
                            specialDestruction,
                            pTarget->getHp(),
                            Coordinator::visibleLoadedCargoCapital(pTarget, m_pPlayer));
                        if (gain > bestGain)
                        {
                            bestGain = gain;
                            bestTarget = pt;
                        }
                    }
                }
                if (bestGain > 0 && m_pMap->onMap(bestTarget.x(), bestTarget.y()))
                {
                    addSelectedFieldData(pAction, bestTarget);
                    if (pAction->isFinalStep() && pAction->canBePerformed())
                    {
                        invalidateActionCaches();
                        emit sigPerformAction(pAction);
                        return true;
                    }
                }
                continue;
            }

            if (!pAction->isFinalStep())
            {
                continue;
            }

            // Generic instant AoE building weapon/heal (Lasers, Death Rays, Talon Gun, Crystals, Mortars, modded weapons).
            spQmlVectorPoint pFields(pBuilding->getActionTargetFields());
            if (pFields.get() == nullptr || pFields->size() <= 0)
            {
                continue;
            }
            const QPoint offset = pBuilding->getActionTargetOffset();
            std::vector<Coordinator::TilePoint> areaTiles;
            areaTiles.reserve(static_cast<std::size_t>(pFields->size()));
            for (const QPoint & rel : pFields->getVector())
            {
                const qint32 tx = bx + offset.x() + rel.x();
                const qint32 ty = by + offset.y() + rel.y();
                if (m_pMap->onMap(tx, ty))
                {
                    areaTiles.push_back(Coordinator::TilePoint{tx, ty});
                }
            }
            if (areaTiles.empty())
            {
                continue;
            }
            const std::vector<Coordinator::SpecialActionUnit> & boardUnits = ensureBoardUnits();
            std::int32_t dmgSteps = static_cast<std::int32_t>(std::llround(pBuilding->getDamage(nullptr)));
            if (dmgSteps == 0 && pSampleFriendly != nullptr)
            {
                dmgSteps = static_cast<std::int32_t>(std::llround(pBuilding->getDamage(pSampleFriendly)));
            }
            if (dmgSteps == 0)
            {
                continue;
            }

            qint32 mortarRadius = 0;
            if (pInterpreter != nullptr)
            {
                const QJSValue radiusProp = pInterpreter->getGlobal(actionId).property(QStringLiteral("radius"));
                if (radiusProp.isNumber())
                {
                    mortarRadius = radiusProp.toInt();
                }
            }
            if (mortarRadius > 0 && dmgSteps > 0)
            {
                Coordinator::SiloStrikeQuote bestMortar;
                for (const Coordinator::TilePoint center : areaTiles)
                {
                    Coordinator::MilliFunds enemyLoss = 0;
                    Coordinator::MilliFunds friendlyLoss = 0;
                    bool hitsUnmovedFriendly = false;
                    for (const auto & unit : boardUnits)
                    {
                        if (Coordinator::manhattanDistance(unit.tile, center) > mortarRadius)
                        {
                            continue;
                        }
                        const Coordinator::MilliFunds delta = Coordinator::specialDamageCapitalDelta(
                            unit.replacementCost, unit.hpSteps, dmgSteps, specialDestruction,
                            unit.realHp, unit.loadedCargoCapital);
                        if (unit.isEnemy)
                        {
                            enemyLoss += delta;
                        }
                        else
                        {
                            friendlyLoss += delta;
                            if (!unit.hasMoved && delta > 0)
                            {
                                hitsUnmovedFriendly = true;
                            }
                        }
                    }
                    const Coordinator::MilliFunds net = enemyLoss - friendlyLoss;
                    if (net > bestMortar.netValue)
                    {
                        bestMortar.netValue = net;
                        bestMortar.friendlyLoss = friendlyLoss;
                        bestMortar.hitsUnmovedFriendly = hitsUnmovedFriendly;
                    }
                }
                const bool splashOk = allowFriendlySplash ||
                    (!bestMortar.hitsUnmovedFriendly && bestMortar.friendlyLoss == 0);
                if (bestMortar.netValue > 0 && splashOk)
                {
                    invalidateActionCaches();
                    emit sigPerformAction(pAction);
                    return true;
                }
                continue;
            }

            const GameEnums::BuildingTarget mode =
                dmgSteps < 0 ? GameEnums::BuildingTarget_Own : pBuilding->getBuildingTargets();
            const Coordinator::AreaBuildingActionQuote quote = Coordinator::evaluateAreaBuildingAction(
                areaTiles, boardUnits, dmgSteps, mode, specialDestruction);
            const bool friendlySafe = (dmgSteps < 0) || (mode == GameEnums::BuildingTarget_Enemy) ||
                allowFriendlySplash || (quote.friendlyLoss == 0);
            if (quote.netValue > 0 && friendlySafe)
            {
                invalidateActionCaches();
                emit sigPerformAction(pAction);
                return true;
            }
        }
    }
    return false;
}

namespace
{
    Coordinator::MilliFunds estimateTileCounterExposure(
        GameMap & map,
        Player & ownPlayer,
        const Coordinator::BattlefieldKnowledge & knowledge,
        const Coordinator::AttackOpportunityField & attackOpp,
        Coordinator::DamageOracle & oracle,
        Unit * pUnit,
        qint32 actorKi,
        Coordinator::TilePoint tile)
    {
        if (pUnit == nullptr || actorKi < 0 || !map.onMap(tile.x, tile.y))
        {
            return 0;
        }
        const Coordinator::MilliFunds unitCost =
            Coordinator::toMilliFunds(std::max<qint32>(0, pUnit->getUnitCosts()));
        Coordinator::MilliFunds worstLoss = 0;
        for (const std::int32_t slot : attackOpp.attackerSlotsAt(tile.x, tile.y))
        {
            const auto & spec = attackOpp.attacker(slot);
            if (spec.unitIndex < 0 || spec.unitIndex >= static_cast<std::int32_t>(knowledge.units().size()))
            {
                continue;
            }
            const auto & kEnemy = knowledge.units()[static_cast<std::size_t>(spec.unitIndex)];
            Terrain * pEnemyTerrain = map.getTerrain(kEnemy.x, kEnemy.y);
            Unit * pEnemy = pEnemyTerrain != nullptr ? pEnemyTerrain->getUnit() : nullptr;
            if (pEnemy == nullptr || pEnemy->getHpRounded() <= 0 || !ownPlayer.isEnemyUnit(pEnemy))
            {
                continue;
            }
            const auto est = oracle.estimate(spec.unitIndex, *pEnemy, {kEnemy.x, kEnemy.y}, actorKi, *pUnit, tile);
            if (est.possible && est.damageSteps > 0)
            {
                const Coordinator::MilliFunds loss = Coordinator::bookDamage(
                    unitCost, std::min(pUnit->getHpRounded(), est.damageSteps));
                worstLoss = std::max(worstLoss, loss);
            }
        }
        return worstLoss;
    }
}

bool CoordinatedAi::tryExecuteUnifiedSiloAction(bool allowUnmovedFriendlySplash)
{
    if (m_pMap == nullptr || m_pPlayer == nullptr)
    {
        return false;
    }
    std::vector<Unit*> ownSiloActors;
    spQmlVectorUnit pOwnUnits = m_pPlayer->getSpUnits();
    if (pOwnUnits.get() != nullptr)
    {
        for (qint32 ui = 0; ui < pOwnUnits->size(); ++ui)
        {
            Unit* pUnit = pOwnUnits->at(ui);
            if (pUnit == nullptr || pUnit->getHpRounded() <= 0 || pUnit->getHasMoved() ||
                pUnit->getAiMode() != GameEnums::GameAi_Normal || !pUnit->canCapture() ||
                !pUnit->getActionList().contains(QLatin1String(ACTION_MISSILE)))
            {
                continue;
            }
            const qint32 ux = pUnit->Unit::getX();
            const qint32 uy = pUnit->Unit::getY();
            if (!m_pMap->onMap(ux, uy) || m_pMap->getTerrain(ux, uy)->getUnit() != pUnit)
            {
                continue;
            }
            ownSiloActors.push_back(pUnit);
        }
    }
    if (ownSiloActors.empty())
    {
        return false;
    }

    const auto siloRules = Coordinator::probeSiloParameters(*m_pMap);
    if (siloRules.damageSteps == 0)
        return false;
    std::vector<Coordinator::TilePoint> openSilos;
    const qint32 width = m_pMap->getMapWidth();
    const qint32 height = m_pMap->getMapHeight();
    for (qint32 y = 0; y < height; ++y)
    {
        for (qint32 x = 0; x < width; ++x)
        {
            Terrain* pTerrain = m_pMap->getTerrain(x, y);
            Building* pBuilding = pTerrain != nullptr ? pTerrain->getBuilding() : nullptr;
            Unit* pSiloOcc = pTerrain != nullptr ? pTerrain->getUnit() : nullptr;
            const bool ownReadySiloActor = pSiloOcc != nullptr &&
                pSiloOcc->getOwner() == m_pPlayer && !pSiloOcc->getHasMoved() &&
                pSiloOcc->getAiMode() == GameEnums::GameAi_Normal && pSiloOcc->canCapture() &&
                pSiloOcc->getActionList().contains(QLatin1String(ACTION_MISSILE));
            if (pBuilding != nullptr && siloRules.launchBuildings.contains(pBuilding->getBuildingID()) &&
                (pSiloOcc == nullptr || ownReadySiloActor))
            {
                openSilos.push_back(Coordinator::TilePoint{x, y});
            }
        }
    }
    if (openSilos.empty())
    {
        return false;
    }

    Unit* pIgnoredSample = nullptr;
    const std::vector<Coordinator::SpecialActionUnit> boardUnits = collectSpecialActionBoardUnits(
        m_pMap, m_pPlayer, pIgnoredSample, [this](Unit* pU) { return needsRefuel(pU); });

    const GameRules* pRules = m_pMap->getGameRules();
    const bool specialDestruction = pRules != nullptr && pRules->getSpecialDestruction();
    const std::int32_t horizon = std::max<std::int32_t>(0, m_propertyStock.horizonTurns());
    const std::int32_t capPts = m_propertyStock.capturePointsToCapture() > 0
        ? m_propertyStock.capturePointsToCapture() : Unit::MAX_CAPTURE_POINTS;
    Coordinator::DamageOracle & oracle = sharedAverageOracle();

    spGameAction bestAction;
    Coordinator::TilePoint bestTargetCenter = Coordinator::INVALID_TILE;
    Coordinator::MilliFunds bestSurplus = 0;

    for (Unit* pUnit : ownSiloActors)
    {
        const Coordinator::TilePoint origin{pUnit->Unit::getX(), pUnit->Unit::getY()};
        const Coordinator::MilliFunds unitCost =
            Coordinator::toMilliFunds(std::max<qint32>(0, pUnit->getUnitCosts()));
        const std::int32_t actorKi = m_dayStartKnowledge.unitIndexAt(origin.x, origin.y);
        Coordinator::SingleTurnMoveMap pfs(m_mobilityFields, *m_pMap, *pUnit, *m_pPlayer);

        Coordinator::MilliFunds origForfeit = 0;
        Coordinator::MilliFunds bestAltCapture = 0;
        Coordinator::MilliFunds bestAltFire = 0;
        bool forfeitsEnemyHq = false;
        for (const auto & prop : m_properties)
        {
            const Coordinator::Relation rel = m_dayStartKnowledge.relation(prop.ownerId);
            if (!prop.capturable || rel == Coordinator::Relation::Own || rel == Coordinator::Relation::Allied)
            {
                continue;
            }
            const bool isEnemyHq =
                prop.objective == Coordinator::ObjectiveKind::Headquarters && rel == Coordinator::Relation::Enemy;
            const Coordinator::OwnerSign beforeSign = Coordinator::captureOwnerBefore(prop.ownerId, rel);
            if (prop.x == origin.x && prop.y == origin.y && pUnit->getCapturePoints() > 0)
            {
                if (isEnemyHq)
                {
                    forfeitsEnemyHq = true;
                    break;
                }
                const std::int32_t remOwnedTurns = std::max<std::int32_t>(
                    0, horizon - std::max<std::int32_t>(0, prop.captureTurnsRemaining));
                if (remOwnedTurns > 0)
                {
                    const Coordinator::MilliFunds rawForfeit = std::max<Coordinator::MilliFunds>(
                        0, Coordinator::incomeSwing(Coordinator::captureIncome(prop), remOwnedTurns, beforeSign,
                                                    Coordinator::OwnerSign::Ours));
                    origForfeit = Coordinator::scalePaybackToRelevanceHorizon(rawForfeit, horizon);
                }
                continue;
            }
            if (QPoint(prop.x, prop.y) != pUnit->getPosition() && !pfs.isReachable(prop.x, prop.y))
            {
                continue;
            }
            const auto pathPts = pfs.getPathFast(prop.x, prop.y);
            if (pathPts.empty() && QPoint(prop.x, prop.y) != pUnit->getPosition())
            {
                continue;
            }
            const std::int32_t rate = std::max<std::int32_t>(1, pUnit->getCaptureRate(QPoint(prop.x, prop.y)));
            const std::int32_t turns = Coordinator::captureTurnsFor(rate, rate, capPts);
            if (isEnemyHq && turns <= 0)
            {
                forfeitsEnemyHq = true;
                break;
            }
            if (turns >= 0 && turns < horizon)
            {
                const Coordinator::MilliFunds rawCap = std::max<Coordinator::MilliFunds>(
                    0, Coordinator::incomeSwing(Coordinator::captureIncome(prop), horizon - turns, beforeSign,
                                                Coordinator::OwnerSign::Ours));
                const Coordinator::MilliFunds capVal =
                    Coordinator::scalePaybackToRelevanceHorizon(rawCap, horizon);
                bestAltCapture = std::max(bestAltCapture, capVal);
            }
        }
        if (forfeitsEnemyHq)
        {
            continue;
        }
        if (actorKi >= 0 && actorKi < static_cast<std::int32_t>(m_dayStartKnowledge.units().size()) &&
            pUnit->hasWeapons() && pUnit->getActionList().contains(QLatin1String(ACTION_FIRE)))
        {
            const bool canMoveFire = m_dayStartKnowledge.units()[static_cast<std::size_t>(actorKi)].canMoveAndFire;
            std::vector<QPoint> fireOrigins;
            fireOrigins.push_back(QPoint(origin.x, origin.y));
            if (canMoveFire)
            {
                for (const QPoint & pt : pfs.getAllNodePointsFast())
                {
                    if (pt == QPoint(origin.x, origin.y) || !m_pMap->onMap(pt.x(), pt.y()))
                        continue;
                    if (m_pMap->getTerrain(pt.x(), pt.y())->getUnit() == nullptr)
                        fireOrigins.push_back(pt);
                }
            }
            for (const QPoint & fPt : fireOrigins)
            {
                const qint32 fMinR = std::max<qint32>(1, pUnit->getMinRange(fPt));
                const qint32 fMaxR = std::max<qint32>(fMinR, pUnit->getMaxRange(fPt));
                for (const auto & bu : boardUnits)
                {
                    if (!bu.isEnemy)
                        continue;
                    const qint32 md = Coordinator::manhattanDistance({fPt.x(), fPt.y()}, bu.tile);
                    if (md < fMinR || md > fMaxR)
                        continue;
                    const std::int32_t enemyKi = m_dayStartKnowledge.unitIndexAt(bu.tile.x, bu.tile.y);
                    Unit* pEnemy = m_pMap->getTerrain(bu.tile.x, bu.tile.y)->getUnit();
                    if (enemyKi < 0 || pEnemy == nullptr)
                        continue;
                    if (oracle.baseDamageAgainst(*pUnit, *pEnemy, md, fMinR, fMaxR) <= 0.0)
                        continue;
                    const auto est = oracle.estimate(actorKi, *pUnit, {fPt.x(), fPt.y()}, enemyKi, *pEnemy, bu.tile);
                    if (est.possible && est.damageSteps > 0)
                    {
                        const std::int32_t eHp = pEnemy->getHpRounded();
                        Coordinator::MilliFunds eLoss = Coordinator::bookDamage(
                            bu.replacementCost, std::min(eHp, est.damageSteps));
                        if (est.damageSteps >= eHp)
                            eLoss += bu.loadedCargoCapital;
                        const Coordinator::MilliFunds selfLoss = est.counterSteps > 0
                            ? Coordinator::bookDamage(unitCost, std::min(pUnit->getHpRounded(), est.counterSteps))
                            : 0;
                        bestAltFire = std::max(bestAltFire, eLoss - selfLoss);
                    }
                }
            }
        }
        const Coordinator::MilliFunds originExposure = estimateTileCounterExposure(
            *m_pMap, *m_pPlayer, m_dayStartKnowledge, m_attackOpportunities, oracle, pUnit, actorKi, origin);
        const Coordinator::MilliFunds baseOpportunity = std::max({origForfeit, bestAltCapture, bestAltFire});

        for (const Coordinator::TilePoint siloTile : openSilos)
        {
            std::vector<QPoint> enginePath;
            if (origin == siloTile)
            {
                enginePath.push_back(QPoint(origin.x, origin.y));
            }
            else
            {
                if (m_pMap->getTerrain(siloTile.x, siloTile.y)->getUnit() != nullptr)
                {
                    continue;
                }
                if (!pfs.isReachable(siloTile.x, siloTile.y))
                {
                    continue;
                }
                enginePath = pfs.getPathFast(siloTile.x, siloTile.y);
                if (enginePath.empty())
                {
                    continue;
                }
            }
            const qint32 moveCost = pfs.getCosts(enginePath);
            spGameAction probe = MemoryManagement::create<GameAction>(ACTION_MISSILE, m_pMap);
            probe->setTarget(QPoint(origin.x, origin.y));
            probe->setMovepath(enginePath, moveCost);
            if (!probe->canBePerformed(ACTION_MISSILE, false, m_pPlayer))
            {
                continue;
            }
            const Coordinator::SiloStrikeQuote quote = Coordinator::evaluateBestSiloStrike(
                width, height, origin, siloTile, unitCost, pUnit->getHpRounded(), boardUnits, specialDestruction,
                siloRules.damageSteps, siloRules.blastRadius);
            if (quote.netValue <= 0 || (!allowUnmovedFriendlySplash && quote.hitsUnmovedFriendly) ||
                quote.targetCenter == Coordinator::INVALID_TILE)
            {
                continue;
            }
            const Coordinator::MilliFunds siloExposure = estimateTileCounterExposure(
                *m_pMap, *m_pPlayer, m_dayStartKnowledge, m_attackOpportunities, oracle, pUnit, actorKi, siloTile);
            const Coordinator::MilliFunds exposureDelta = std::max<Coordinator::MilliFunds>(0, siloExposure - originExposure);
            const Coordinator::MilliFunds surplus = quote.netValue - (baseOpportunity + exposureDelta);
            if (surplus > bestSurplus)
            {
                bestSurplus = surplus;
                bestTargetCenter = quote.targetCenter;
                bestAction = probe;
            }
        }
    }

    if (bestSurplus > 0 && bestAction.get() != nullptr && bestTargetCenter != Coordinator::INVALID_TILE)
    {
        addSelectedFieldData(bestAction, QPoint(bestTargetCenter.x, bestTargetCenter.y));
        if (bestAction->isFinalStep() && bestAction->canBePerformed())
        {
            invalidateActionCaches();
            emit sigPerformAction(bestAction);
            return true;
        }
    }
    return false;
}

struct CoordinatedAi::CounterfactualCoPlanSnapshot
{
    Coordinator::BattlefieldKnowledge dayStartKnowledge;
    Coordinator::AttackOpportunityField attackOpportunities;
    std::vector<Coordinator::PropertyFacts> properties;
    Coordinator::PropertyStockField propertyStock;
    qint32 factLayersDay{UNBUILT_DAY};
    qint32 planDay{UNBUILT_DAY};
    TurnPlanState teamSelection{TurnPlanState::Unbuilt};
    bool directUnifiedTurnActive{false};
    bool planHasOmniscientPostKill{false};
    Coordinator::AssignmentResult assignment;
    std::map<qint32, ExpectedFireResult> expectedFireResults;
};

class CoordinatedAi::ScopedCoBoardingStateGuard
{
public:
    explicit ScopedCoBoardingStateGuard(CoordinatedAi & ai, std::int64_t probeWorkBudget)
        : m_ai(ai)
        , m_probeWorkBudget(std::max<std::int64_t>(0, probeWorkBudget))
        , m_savedQuiet(ai.m_coachQuietMode)
        , m_savedSeq(ai.m_planSequence)
        , m_savedFactDay(ai.m_factLayersDay)
        , m_savedPlanDay(ai.m_planDay)
        , m_savedWorkDay(ai.m_turnWorkDay)
        , m_savedWorkRem(ai.m_turnWorkRemaining)
        , m_savedKnowledge(ai.m_dayStartKnowledge)
        , m_savedAttackOpp(ai.m_attackOpportunities)
        , m_savedProperties(ai.m_properties)
        , m_savedPropertyStock(ai.m_propertyStock)
        , m_savedTeamSel(ai.m_teamSelection)
        , m_savedDirect(ai.m_directUnifiedTurnActive)
        , m_savedOmni(ai.m_planHasOmniscientPostKill)
        , m_savedCursor(ai.m_executionCursor)
        , m_savedPendingFire(ai.m_pendingExpectedFire)
        , m_savedPendingTerrain(ai.m_pendingTerrainFire)
        , m_savedPendingUnload(ai.m_pendingUnload)
        , m_savedExpectedFire(std::move(ai.m_expectedFireResults))
        , m_savedAssignment(std::move(ai.m_assignment))
        , m_savedBaseScore(ai.m_lastCoachBaselineScore)
        , m_savedSelScore(ai.m_lastCoachSelectedScore)
        , m_savedStealth(ai.m_stealthMemory)
        , m_savedVisibleEnemies(ai.m_visibleEnemyUnitIdsAtPlanStart)
        , m_savedFactNanos(ai.m_factLayersNanos)
        , m_savedStockNanos(ai.m_propertyStockBuildNanos)
    {
    }

    ~ScopedCoBoardingStateGuard()
    {
        const std::int64_t spent = std::max<std::int64_t>(0, m_probeWorkBudget - m_ai.m_turnWorkRemaining);
        m_ai.m_coachQuietMode = m_savedQuiet;
        m_ai.m_planSequence = m_savedSeq;
        m_ai.m_factLayersDay = m_savedFactDay;
        m_ai.m_planDay = m_savedPlanDay;
        m_ai.m_turnWorkDay = m_savedWorkDay;
        m_ai.m_turnWorkRemaining = std::max<std::int64_t>(0, m_savedWorkRem - spent);
        m_ai.m_dayStartKnowledge = std::move(m_savedKnowledge);
        m_ai.m_attackOpportunities = std::move(m_savedAttackOpp);
        m_ai.m_properties = std::move(m_savedProperties);
        m_ai.m_propertyStock = std::move(m_savedPropertyStock);
        m_ai.m_teamSelection = m_savedTeamSel;
        m_ai.m_directUnifiedTurnActive = m_savedDirect;
        m_ai.m_planHasOmniscientPostKill = m_savedOmni;
        m_ai.m_executionCursor = m_savedCursor;
        m_ai.m_pendingExpectedFire = m_savedPendingFire;
        m_ai.m_pendingTerrainFire = m_savedPendingTerrain;
        m_ai.m_pendingUnload = m_savedPendingUnload;
        m_ai.m_expectedFireResults = std::move(m_savedExpectedFire);
        m_ai.m_assignment = std::move(m_savedAssignment);
        m_ai.m_lastCoachBaselineScore = m_savedBaseScore;
        m_ai.m_lastCoachSelectedScore = m_savedSelScore;
        m_ai.m_stealthMemory = std::move(m_savedStealth);
        m_ai.m_visibleEnemyUnitIdsAtPlanStart = std::move(m_savedVisibleEnemies);
        m_ai.m_factLayersNanos = m_savedFactNanos;
        m_ai.m_propertyStockBuildNanos = m_savedStockNanos;
        m_ai.m_decisionTrace.reset();
    }

    ScopedCoBoardingStateGuard(const ScopedCoBoardingStateGuard &) = delete;
    ScopedCoBoardingStateGuard & operator=(const ScopedCoBoardingStateGuard &) = delete;

    qint32 savedFactDay() const { return m_savedFactDay; }

private:
    CoordinatedAi & m_ai;
    std::int64_t m_probeWorkBudget{0};
    bool m_savedQuiet{false};
    std::uint64_t m_savedSeq{0};
    qint32 m_savedFactDay{UNBUILT_DAY};
    qint32 m_savedPlanDay{UNBUILT_DAY};
    qint32 m_savedWorkDay{UNBUILT_DAY};
    std::int64_t m_savedWorkRem{0};
    Coordinator::BattlefieldKnowledge m_savedKnowledge;
    Coordinator::AttackOpportunityField m_savedAttackOpp;
    std::vector<Coordinator::PropertyFacts> m_savedProperties;
    Coordinator::PropertyStockField m_savedPropertyStock;
    TurnPlanState m_savedTeamSel{TurnPlanState::Unbuilt};
    bool m_savedDirect{false};
    bool m_savedOmni{false};
    std::size_t m_savedCursor{0};
    std::optional<qint32> m_savedPendingFire;
    std::optional<ExpectedTerrainFire> m_savedPendingTerrain;
    bool m_savedPendingUnload{false};
    std::map<qint32, ExpectedFireResult> m_savedExpectedFire;
    Coordinator::AssignmentResult m_savedAssignment;
    Coordinator::UnifiedTeamScore m_savedBaseScore;
    Coordinator::UnifiedTeamScore m_savedSelScore;
    std::map<qint32, StealthMemoryEntry> m_savedStealth;
    std::set<qint32> m_savedVisibleEnemies;
    std::int64_t m_savedFactNanos{0};
    std::int64_t m_savedStockNanos{0};
};

CoordinatedAi::CounterfactualCoEval CoordinatedAi::evaluateCounterfactualCoBoarding(
    CO* pCo, Unit* pCandidateUnit, qint32 boardFunds, std::int64_t probeWorkBudget,
    CounterfactualCoPlanSnapshot* baselinePlanOut)
{
    CounterfactualCoEval out;
    if (m_pMap == nullptr || m_pPlayer == nullptr)
    {
        return out;
    }
    std::int64_t & liveTurnWork = ensureTurnWorkPool();
    const std::int64_t clampedBudget = std::min(liveTurnWork, std::max<std::int64_t>(0, probeWorkBudget));
    if (clampedBudget <= 0)
    {
        return out;
    }
    const ScopedCoBoardingStateGuard stateGuard(*this, clampedBudget);

    const std::optional<ScopedTemporaryCoUnit> tempCoGuard =
        (pCo != nullptr && pCandidateUnit != nullptr)
            ? std::optional<ScopedTemporaryCoUnit>{std::in_place, pCo, pCandidateUnit}
            : std::nullopt;
    const ScopedTemporaryPlayerFunds tempFundsGuard(m_pPlayer, boardFunds);
    m_coachQuietMode = true;
    const qint32 currentDay = m_pMap->getCurrentDay();
    m_turnWorkDay = currentDay;
    m_turnWorkRemaining = clampedBudget;
    const bool reuseFactLayers = (pCandidateUnit == nullptr && stateGuard.savedFactDay() == currentDay);
    m_factLayersDay = reuseFactLayers ? currentDay : UNBUILT_DAY;
    m_planDay = UNBUILT_DAY;
    resetTurnPlanState();
    if (!reuseFactLayers)
    {
        buildFactLayers();
    }
    buildTurnPlan();

    const Coordinator::UnifiedTeamScore & tac = m_lastCoachSelectedScore;
    if (!tac.valid || m_turnWorkRemaining <= 0)
    {
        return out;
    }

    const std::vector<Coordinator::TilePoint> postPlanOpenSites =
        collectProjectedOpenProductionSites(m_pMap, m_pPlayer, m_assignment);
    const Coordinator::MilliFunds baseFunds =
        Coordinator::toMilliFunds(std::max<qint32>(0, m_pPlayer->getFunds()));
    const Coordinator::MilliFunds spendableFunds =
        std::max<Coordinator::MilliFunds>(0, baseFunds - tac.ownServiceSpend);
    Coordinator::DamageOracle & prodOracle = sharedAverageOracle();
    const auto rememberedStealth = rememberedStealthEnemies();
    const auto model = Coordinator::buildLiveUnifiedProductionModel(
        *m_pMap, *m_pPlayer, m_dayStartKnowledge, m_mobilityFields, prodOracle, m_properties, m_propertyStock, false,
        rememberedStealth, &m_turnWorkRemaining, &m_enemyProdCache);
    Coordinator::ProductionPlan prodPlan;
    Coordinator::runOffMainThreadWithUiPump([&]() {
        prodPlan = model.planBuilds(postPlanOpenSites, spendableFunds, {}, &m_turnWorkRemaining);
    });
    if (prodPlan.budgetExhausted)
    {
        return out;
    }

    if (baselinePlanOut != nullptr && pCandidateUnit == nullptr)
    {
        baselinePlanOut->dayStartKnowledge = m_dayStartKnowledge;
        baselinePlanOut->attackOpportunities = m_attackOpportunities;
        baselinePlanOut->properties = m_properties;
        baselinePlanOut->propertyStock = m_propertyStock;
        baselinePlanOut->factLayersDay = currentDay;
        baselinePlanOut->planDay = currentDay;
        baselinePlanOut->teamSelection = m_teamSelection;
        baselinePlanOut->directUnifiedTurnActive = m_directUnifiedTurnActive;
        baselinePlanOut->planHasOmniscientPostKill = m_planHasOmniscientPostKill;
        baselinePlanOut->assignment = m_assignment;
        baselinePlanOut->expectedFireResults = m_expectedFireResults;
    }

    out.valid = true;
    out.worstHqRank = tac.worstHqRank;
    out.combinedEconomicValue =
        (tac.worstEconomicValue - tac.ownFactoryValue) + prodPlan.totalValue - Coordinator::toMilliFunds(boardFunds);
    return out;
}

bool CoordinatedAi::tryExecuteUnifiedCoBoarding()
{
    if (m_pMap == nullptr || m_pPlayer == nullptr)
    {
        return false;
    }
    const qint32 currentDay = m_pMap->getCurrentDay();
    if (m_coBoardCheckedDay == currentDay)
    {
        return false;
    }

    const qint32 horizon = std::max<qint32>(0, m_propertyStock.horizonTurns());
    if (horizon <= 0)
    {
        m_coBoardCheckedDay = currentDay;
        return false;
    }

    std::vector<Unit*> ownMapUnits;
    spQmlVectorUnit pOwnUnits = m_pPlayer->getSpUnits();
    if (pOwnUnits.get() != nullptr)
    {
        ownMapUnits.reserve(static_cast<std::size_t>(pOwnUnits->size()));
        for (qint32 ui = 0; ui < pOwnUnits->size(); ++ui)
        {
            Unit* pU = pOwnUnits->at(ui);
            if (pU == nullptr || pU->getHpRounded() <= 0)
            {
                continue;
            }
            const qint32 ux = pU->Unit::getX();
            const qint32 uy = pU->Unit::getY();
            if (!m_pMap->onMap(ux, uy) || m_pMap->getTerrain(ux, uy)->getUnit() != pU)
            {
                continue;
            }
            ownMapUnits.push_back(pU);
        }
    }
    if (ownMapUnits.empty())
    {
        m_coBoardCheckedDay = currentDay;
        return false;
    }

    struct CoBoardSlotCandidates
    {
        quint8 slot{0};
        CO* pCO{nullptr};
        QString actionId;
        std::vector<Unit*> units;
    };
    std::vector<CoBoardSlotCandidates> slotGroups;
    std::size_t totalCandidates = 0;
    for (quint8 slot = 0; slot < Coordinator::MobilityEpoch::CO_SLOT_COUNT; ++slot)
    {
        CO* pCO = m_pPlayer->getCO(slot);
        if (pCO == nullptr || pCO->getCOUnit() != nullptr || !pCO->getCoRangeEnabled() || pCO->getGlobalCoZone())
        {
            continue;
        }
        const QString actionId = QString::fromLatin1(slot == 0 ? ACTION_CO_UNIT_0 : ACTION_CO_UNIT_1);
        CoBoardSlotCandidates group{slot, pCO, actionId, {}};
        for (Unit* pUnit : ownMapUnits)
        {
            if (pUnit->getHasMoved() || pUnit->getAiMode() != GameEnums::GameAi_Normal)
            {
                continue;
            }
            spGameAction probe = MemoryManagement::create<GameAction>(actionId, m_pMap);
            probe->setTarget(pUnit->getPosition());
            if (probe->canBePerformed() && probe->isFinalStep())
            {
                group.units.push_back(pUnit);
            }
        }
        if (!group.units.empty())
        {
            totalCandidates += group.units.size();
            slotGroups.push_back(std::move(group));
        }
    }
    if (slotGroups.empty())
    {
        m_coBoardCheckedDay = currentDay;
        return false;
    }

    std::size_t remainingProbes = 1 + totalCandidates + 1;
    const auto allocateProbeBudget = [&]() -> std::int64_t {
        const std::int64_t pool = ensureTurnWorkPool();
        const std::int64_t share = pool / static_cast<std::int64_t>(std::max<std::size_t>(1, remainingProbes));
        if (remainingProbes > 1)
        {
            --remainingProbes;
        }
        return share;
    };

    CounterfactualCoPlanSnapshot baselinePlan;
    const CounterfactualCoEval baseline = evaluateCounterfactualCoBoarding(
        nullptr, nullptr, 0, allocateProbeBudget(), &baselinePlan);
    if (!baseline.valid)
    {
        m_coBoardCheckedDay = currentDay;
        return false;
    }

    auto bestKey = std::tuple{std::get<0>(baseline.worstHqRank), baseline.combinedEconomicValue};
    Unit* bestUnit = nullptr;
    QString bestActionId;
    for (const auto & group : slotGroups)
    {
        for (Unit* pUnit : group.units)
        {
            const std::int64_t candBudget = allocateProbeBudget();
            if (candBudget <= 0)
            {
                break;
            }
            const qint32 boardFunds = std::max<qint32>(0, pUnit->getUnitCosts()) / 2;
            const CounterfactualCoEval cand = evaluateCounterfactualCoBoarding(group.pCO, pUnit, boardFunds, candBudget);
            if (!cand.valid)
            {
                continue;
            }
            const auto candKey = std::tuple{std::get<0>(cand.worstHqRank), cand.combinedEconomicValue};
            if (candKey > bestKey)
            {
                bestKey = candKey;
                bestUnit = pUnit;
                bestActionId = group.actionId;
            }
        }
    }
    if (bestUnit != nullptr)
    {
        spGameAction pAction = MemoryManagement::create<GameAction>(bestActionId, m_pMap);
        pAction->setTarget(bestUnit->getPosition());
        if (pAction->canBePerformed() && pAction->isFinalStep())
        {
            invalidateActionCaches();
            emit sigPerformAction(pAction);
            return true;
        }
    }
    if (baselinePlan.planDay == currentDay && !isDecisionTraceActive() && !isCombatJsonlEnabled())
    {
        m_dayStartKnowledge = std::move(baselinePlan.dayStartKnowledge);
        m_attackOpportunities = std::move(baselinePlan.attackOpportunities);
        m_properties = std::move(baselinePlan.properties);
        m_propertyStock = std::move(baselinePlan.propertyStock);
        m_factLayersDay = baselinePlan.factLayersDay;
        m_planDay = baselinePlan.planDay;
        m_teamSelection = baselinePlan.teamSelection;
        m_directUnifiedTurnActive = baselinePlan.directUnifiedTurnActive;
        m_planHasOmniscientPostKill = baselinePlan.planHasOmniscientPostKill;
        m_assignment = std::move(baselinePlan.assignment);
        m_expectedFireResults = std::move(baselinePlan.expectedFireResults);
        m_executionCursor = 0;
        m_pendingExpectedFire.reset();
        m_pendingTerrainFire.reset();
        m_pendingUnload = false;
    }
    m_coBoardCheckedDay = currentDay;
    return false;
}

bool CoordinatedAi::tryExecuteUnifiedUnitSpecialActions()
{
    if (m_pMap == nullptr || m_pPlayer == nullptr)
    {
        return false;
    }
    spQmlVectorUnit pOwnUnits = m_pPlayer->getSpUnits();
    if (pOwnUnits.get() == nullptr || pOwnUnits->size() <= 0)
    {
        return false;
    }
    const qint32 width = m_pMap->getMapWidth();
    const qint32 height = m_pMap->getMapHeight();
    const GameRules* pRules = m_pMap->getGameRules();
    const bool specialDestruction = pRules != nullptr && pRules->getSpecialDestruction();
    Unit* pIgnoredSample = nullptr;
    std::optional<std::vector<Coordinator::SpecialActionUnit>> cachedBoardUnits;
    const auto ensureBoardUnits = [&]() -> const std::vector<Coordinator::SpecialActionUnit> & {
        if (!cachedBoardUnits.has_value())
        {
            cachedBoardUnits = collectSpecialActionBoardUnits(
                m_pMap, m_pPlayer, pIgnoredSample, [this](Unit* pU) { return needsRefuel(pU); });
        }
        return *cachedBoardUnits;
    };

    Coordinator::MilliFunds bestNet = 0;
    spGameAction bestAction;

    for (qint32 ui = 0; ui < pOwnUnits->size(); ++ui)
    {
        Unit* pUnit = pOwnUnits->at(ui);
        if (pUnit == nullptr || pUnit->getHpRounded() <= 0 || pUnit->getHasMoved() ||
            pUnit->getAiMode() != GameEnums::GameAi_Normal)
        {
            continue;
        }
        const qint32 x = pUnit->Unit::getX();
        const qint32 y = pUnit->Unit::getY();
        if (!m_pMap->onMap(x, y) || m_pMap->getTerrain(x, y)->getUnit() != pUnit)
        {
            continue;
        }
        const QStringList actions = pUnit->getActionList();
        const QPoint origin(x, y);
        const Coordinator::MilliFunds actorCost =
            Coordinator::toMilliFunds(std::max<qint32>(0, pUnit->getUnitCosts()));
        const Coordinator::MilliFunds actorCap =
            Coordinator::DEFAULT_CAPITAL_POLICY.bookValue(actorCost, pUnit->getHpRounded());

        if (actions.contains(QLatin1String(ACTION_EXPLODE)))
        {
            Interpreter* pInterpreter = Interpreter::getInstance();
            const QJSValue dmgVal = pInterpreter != nullptr
                ? pInterpreter->doFunction(QLatin1String(ACTION_EXPLODE), QStringLiteral("getDamage")) : QJSValue();
            const QJSValue rngVal = pInterpreter != nullptr
                ? pInterpreter->doFunction(QLatin1String(ACTION_EXPLODE), QStringLiteral("getRange")) : QJSValue();
            const std::int32_t explodeDmg = std::max<std::int32_t>(
                1, static_cast<std::int32_t>(std::llround(dmgVal.isNumber() ? dmgVal.toNumber() : 0.0)));
            const std::int32_t explodeRange = std::max<std::int32_t>(
                1, static_cast<std::int32_t>(std::llround(rngVal.isNumber() ? rngVal.toNumber() : 1.0)));
            Coordinator::SingleTurnMoveMap pfs(m_mobilityFields, *m_pMap, *pUnit, *m_pPlayer);
            for (const QPoint & pt : pfs.getAllNodePointsFast())
            {
                if (!m_pMap->onMap(pt.x(), pt.y()))
                    continue;
                const std::vector<QPoint> path = (pt == origin) ? std::vector<QPoint>{origin} : pfs.getPathFast(pt.x(), pt.y());
                if (path.empty())
                    continue;
                spGameAction probe = MemoryManagement::create<GameAction>(ACTION_EXPLODE, m_pMap);
                probe->setTarget(origin);
                probe->setMovepath(path, pfs.getCosts(path));
                addSelectedFieldData(probe, pt);
                if (!probe->canBePerformed() || !probe->isFinalStep())
                    continue;

                Coordinator::MilliFunds enemyLoss = 0;
                Coordinator::MilliFunds allyLoss = actorCap + Coordinator::visibleLoadedCargoCapital(pUnit, m_pPlayer);
                const qint32 y0 = std::max<qint32>(0, pt.y() - explodeRange);
                const qint32 y1 = std::min<qint32>(height - 1, pt.y() + explodeRange);
                const qint32 x0 = std::max<qint32>(0, pt.x() - explodeRange);
                const qint32 x1 = std::min<qint32>(width - 1, pt.x() + explodeRange);
                for (qint32 ty = y0; ty <= y1; ++ty)
                {
                    for (qint32 tx = x0; tx <= x1; ++tx)
                    {
                        const qint32 md = std::abs(tx - pt.x()) + std::abs(ty - pt.y());
                        if (md < 1 || md > explodeRange)
                            continue;
                        Unit* pVictim = m_pMap->getTerrain(tx, ty)->getUnit();
                        if (pVictim == nullptr || pVictim == pUnit || pVictim->getHpRounded() <= 0 ||
                            pVictim->isStealthed(m_pPlayer))
                            continue;
                        if (m_pPlayer->isEnemyUnit(pVictim) && !m_pPlayer->getFieldVisible(tx, ty))
                            continue;
                        const Coordinator::MilliFunds vCost =
                            Coordinator::toMilliFunds(std::max<qint32>(0, pVictim->getUnitCosts()));
                        const Coordinator::MilliFunds delta = Coordinator::specialDamageCapitalDelta(
                            vCost, pVictim->getHpRounded(), explodeDmg, specialDestruction,
                            pVictim->getHp(), Coordinator::visibleLoadedCargoCapital(pVictim, m_pPlayer));
                        if (m_pPlayer->isEnemyUnit(pVictim))
                            enemyLoss += delta;
                        else
                            allyLoss += delta;
                    }
                }
                const Coordinator::MilliFunds net = enemyLoss - allyLoss;
                if (net > bestNet)
                {
                    bestNet = net;
                    bestAction = probe;
                }
            }
        }

        if (actions.contains(QLatin1String(ACTION_HOELLIUM_WAIT)))
        {
            const auto & boardUnits = ensureBoardUnits();
            std::vector<QVector3D> enemyFields;
            for (const auto & bu : boardUnits)
            {
                if (bu.isEnemy)
                {
                    enemyFields.emplace_back(bu.tile.x, bu.tile.y, 1.0f);
                }
            }
            if (!enemyFields.empty())
            {
                TargetedUnitPathFindingSystem tgtPfs(m_pMap, pUnit, enemyFields, &m_MoveCostMap);
                tgtPfs.explore();
                const qint32 movePts = pUnit->getMovementpoints(origin);
                const QPoint crushTile = tgtPfs.getReachableTargetField(movePts);
                if (m_pMap->onMap(crushTile.x(), crushTile.y()))
                {
                    Unit* pVictim = m_pMap->getTerrain(crushTile.x(), crushTile.y())->getUnit();
                    if (pVictim != nullptr && !pVictim->isStealthed(m_pPlayer) &&
                        m_pPlayer->isEnemyUnit(pVictim) && pVictim->getHpRounded() > 0)
                    {
                        UnitPathFindingSystem turnPfs(m_pMap, pUnit, m_pPlayer);
                        turnPfs.explore();
                        const auto path = turnPfs.getClosestReachableMovePath(crushTile, movePts);
                        if (!path.empty())
                        {
                            spGameAction probe = MemoryManagement::create<GameAction>(ACTION_HOELLIUM_WAIT, m_pMap);
                            probe->setTarget(origin);
                            probe->setMovepath(path, turnPfs.getCosts(path));
                            if (probe->canBePerformed() && probe->isFinalStep())
                            {
                                const Coordinator::MilliFunds vCost =
                                    Coordinator::toMilliFunds(std::max<qint32>(0, pVictim->getUnitCosts()));
                                const Coordinator::MilliFunds net =
                                    Coordinator::DEFAULT_CAPITAL_POLICY.bookValue(vCost, pVictim->getHpRounded()) +
                                    Coordinator::visibleLoadedCargoCapital(pVictim, m_pPlayer);
                                if (net > bestNet)
                                {
                                    bestNet = net;
                                    bestAction = probe;
                                }
                            }
                        }
                    }
                }
            }
        }

        if (actions.contains(QLatin1String(ACTION_SUPPORTSINGLE_FREEREPAIR)))
        {
            Coordinator::SingleTurnMoveMap pfs(m_mobilityFields, *m_pMap, *pUnit, *m_pPlayer);
            for (const QPoint & pt : pfs.getAllNodePointsFast())
            {
                if (!m_pMap->onMap(pt.x(), pt.y()))
                    continue;
                std::vector<QPoint> adjAllies;
                for (const Coordinator::EntryDirection dir : Coordinator::ENTRY_DIRECTIONS)
                {
                    const Coordinator::StepVector step = Coordinator::entryStep(dir);
                    const QPoint adj(pt.x() + step.dx, pt.y() + step.dy);
                    if (!m_pMap->onMap(adj.x(), adj.y()))
                        continue;
                    Unit* pAlly = m_pMap->getTerrain(adj.x(), adj.y())->getUnit();
                    if (pAlly != nullptr && pAlly != pUnit && pAlly->getOwner() == m_pPlayer &&
                        pAlly->getHpRounded() > 0 &&
                        pAlly->getHp() < static_cast<double>(Coordinator::UNIT_HP_STEPS))
                    {
                        adjAllies.push_back(adj);
                    }
                }
                if (adjAllies.empty())
                    continue;
                const std::vector<QPoint> path =
                    (pt == origin) ? std::vector<QPoint>{origin} : pfs.getPathFast(pt.x(), pt.y());
                if (path.empty())
                    continue;
                const qint32 moveCost = pfs.getCosts(path);
                for (const QPoint & adj : adjAllies)
                {
                    Unit* pAlly = m_pMap->getTerrain(adj.x(), adj.y())->getUnit();
                    spGameAction probe = MemoryManagement::create<GameAction>(ACTION_SUPPORTSINGLE_FREEREPAIR, m_pMap);
                    probe->setTarget(origin);
                    probe->setMovepath(path, moveCost);
                    addSelectedFieldData(probe, adj);
                    if (!probe->canBePerformed() || !probe->isFinalStep())
                        continue;
                    const Coordinator::MilliFunds allyCost =
                        Coordinator::toMilliFunds(std::max<qint32>(0, pAlly->getUnitCosts()));
                    const double missingRealHp = std::max(
                        0.0, static_cast<double>(Coordinator::UNIT_HP_STEPS) - pAlly->getHp());
                    const double healRealHp = std::min(1.0, missingRealHp);
                    const Coordinator::MilliFunds gain = static_cast<Coordinator::MilliFunds>(std::llround(
                        static_cast<double>(allyCost) * healRealHp /
                        static_cast<double>(Coordinator::UNIT_HP_STEPS)));
                    if (gain > bestNet)
                    {
                        bestNet = gain;
                        bestAction = probe;
                    }
                }
            }
        }
    }

    if (bestNet > 0 && bestAction.get() != nullptr && bestAction->isFinalStep() && bestAction->canBePerformed())
    {
        invalidateActionCaches();
        emit sigPerformAction(bestAction);
        return true;
    }
    return false;
}

namespace
{
    bool isUnitLowOnDailyFuel(Unit & unit)
    {
        if (unit.getMaxFuel() <= 0)
            return false;
        const auto daily = unit.quoteDawnFuelUpkeep(QPoint(unit.Unit::getX(), unit.Unit::getY()), unit.getHidden()).value_or(0);
        return daily > 0 && unit.getFuel() <= daily;
    }
}

void CoordinatedAi::recordEndOfTurnFriendlies()
{
    m_prevEndOfTurnFriendlies.clear();
    m_prevEndOfTurnVisibleEnemies.clear();
    m_prevEndOfTurnDay = -1;
    if (m_pMap == nullptr || m_pPlayer == nullptr)
        return;
    m_prevEndOfTurnDay = m_pMap->getCurrentDay();
    spQmlVectorUnit pUnits = m_pPlayer->getSpUnits();
    if (pUnits.get() != nullptr)
    {
        for (qint32 i = 0; i < pUnits->size(); ++i)
        {
            Unit * pUnit = pUnits->at(i);
            if (pUnit == nullptr || pUnit->getHpRounded() <= 0)
                continue;
            const qint32 ux = pUnit->Unit::getX();
            const qint32 uy = pUnit->Unit::getY();
            if (!m_pMap->onMap(ux, uy))
                continue;
            m_prevEndOfTurnFriendlies.push_back(PreviousFriendlyUnitSnapshot{
                .engineUnitId = pUnit->getUniqueID(),
                .unitId = pUnit->getUnitID(),
                .tile = {ux, uy},
                .hpRounded = pUnit->getHpRounded(),
                .lowFuel = isUnitLowOnDailyFuel(*pUnit),
            });
        }
    }
    for (qint32 pid = 0; pid < m_pMap->getPlayerCount(); ++pid)
    {
        Player * pOther = m_pMap->getPlayer(pid);
        if (pOther == nullptr || pOther == m_pPlayer || pOther->getIsDefeated() || !m_pPlayer->isEnemy(pOther))
            continue;
        spQmlVectorUnit pEnemyUnits = pOther->getSpUnits();
        if (pEnemyUnits.get() == nullptr)
            continue;
        for (qint32 i = 0; i < pEnemyUnits->size(); ++i)
        {
            Unit * pUnit = pEnemyUnits->at(i);
            if (pUnit == nullptr || pUnit->getHpRounded() <= 0)
                continue;
            const qint32 ux = pUnit->Unit::getX();
            const qint32 uy = pUnit->Unit::getY();
            if (!m_pMap->onMap(ux, uy) || !m_pPlayer->getFieldVisible(ux, uy) || pUnit->isStealthed(m_pPlayer))
                continue;
            m_prevEndOfTurnVisibleEnemies.push_back(PreviousEnemyUnitSnapshot{
                .engineUnitId = pUnit->getUniqueID(),
                .unitId = pUnit->getUnitID(),
                .ownerId = pid,
                .tile = {ux, uy},
                .hpRounded = pUnit->getHpRounded(),
                .movementPoints = effectiveUnpoweredMovement(pUnit, QPoint(ux, uy)),
                .lowFuel = isUnitLowOnDailyFuel(*pUnit),
            });
        }
    }
}

struct CoordinatedAi::StealthUpdateWorkspace
{
    struct VisibleUnitRef
    {
        Unit * pUnit{nullptr};
        qint32 ownerId{Coordinator::NO_OWNER};
        Coordinator::TilePoint tile{Coordinator::INVALID_TILE};
        qint32 minR{1};
        qint32 maxR{1};
        qint32 movementPoints{0};
        qint32 loadingPlace{0};
        QString unitId;
    };

    explicit StealthUpdateWorkspace(const Coordinator::BattlefieldKnowledge & know,
                                    qint32 day,
                                    qint32 hor,
                                    Coordinator::DamageOracle & oracleRef)
        : knowledge(know)
        , currentDay(day)
        , horizon(hor)
        , ambushOracle(oracleRef)
    {
    }

    const Coordinator::BattlefieldKnowledge & knowledge;
    qint32 currentDay{0};
    qint32 horizon{0};
    Coordinator::DamageOracle & ambushOracle;
    std::vector<Coordinator::TilePoint> friendlyAndAlliedTiles;
    std::vector<VisibleUnitRef> visibleEnemies;
    std::vector<VisibleUnitRef> allVisibleUnits;
    std::map<qint32, qint32> currentOwnHpByUid;
    std::map<qint32, std::pair<Coordinator::TilePoint, qint32>> currentVisibleEnemyByUid;
    std::set<qint32> visibleIds;
    std::vector<qint32> matchedMemoryIds;
};

namespace
{
    std::vector<Coordinator::TilePoint> collectLegalAmbushAdjacentTiles(
        const Coordinator::BattlefieldKnowledge & knowledge,
        std::span<const Coordinator::TilePoint> friendlyAndAlliedTiles,
        Coordinator::TilePoint center)
    {
        const qint32 mapW = knowledge.width();
        const qint32 mapH = knowledge.height();
        std::vector<Coordinator::TilePoint> legalAdj;
        for (const Coordinator::EntryDirection dir : Coordinator::ENTRY_DIRECTIONS)
        {
            const Coordinator::StepVector sv = Coordinator::entryStep(dir);
            const Coordinator::TilePoint adj{center.x + sv.dx, center.y + sv.dy};
            if (adj.x < 0 || adj.x >= mapW || adj.y < 0 || adj.y >= mapH)
                continue;
            if (knowledge.unitIndexAt(adj.x, adj.y) != Coordinator::NO_UNIT)
                continue;
            const bool adjToFriendly = std::ranges::any_of(friendlyAndAlliedTiles, [&](Coordinator::TilePoint fp) {
                return Coordinator::manhattanDistance(fp, adj) <= 1;
            });
            if (!adjToFriendly)
                legalAdj.push_back(adj);
        }
        return legalAdj;
    }

    bool isStealthTileVisibleWithAdj(
        GameMap & map,
        Player & viewer,
        bool fogOff,
        Coordinator::TilePoint center)
    {
        if (fogOff)
            return true;
        if (!map.onMap(center.x, center.y) || !viewer.getFieldVisible(center.x, center.y))
            return false;
        for (const Coordinator::EntryDirection dir : Coordinator::ENTRY_DIRECTIONS)
        {
            const Coordinator::StepVector sv = Coordinator::entryStep(dir);
            const qint32 ax = center.x + sv.dx;
            const qint32 ay = center.y + sv.dy;
            if (map.onMap(ax, ay) && !viewer.getFieldVisible(ax, ay))
                return false;
        }
        return true;
    }

    bool hasThirdPartyEnemyFor(
        GameMap & map,
        const Coordinator::BattlefieldKnowledge & knowledge,
        Player & ownPlayer,
        Player & victimOwner)
    {
        for (qint32 pid = 0; pid < map.getPlayerCount(); ++pid)
        {
            if (pid == victimOwner.getPlayerID() || pid == ownPlayer.getPlayerID())
                continue;
            if (knowledge.relation(pid) != Coordinator::Relation::Enemy)
                continue;
            Player * pThird = map.getPlayer(pid);
            if (pThird != nullptr && !pThird->getIsDefeated() && victimOwner.isEnemy(pThird))
                return true;
        }
        return false;
    }

    template <typename VisibleList>
    bool isAttackExplainedByHostileAt(
        GameMap & map,
        Coordinator::DamageOracle & ambushOracle,
        const VisibleList & allVisibleUnits,
        Player & victimOwner,
        Unit & victimProbe,
        Coordinator::TilePoint atTile)
    {
        for (const auto & vu : allVisibleUnits)
        {
            if (vu.pUnit == nullptr || vu.ownerId < 0 || vu.ownerId >= map.getPlayerCount())
                continue;
            Player * pOther = map.getPlayer(vu.ownerId);
            if (pOther == nullptr || !victimOwner.isEnemy(pOther))
                continue;
            const qint32 d = Coordinator::manhattanDistance(vu.tile, atTile);
            if (d < vu.minR || d > vu.maxR)
                continue;
            if (ambushOracle.baseDamageAgainst(*vu.pUnit, victimProbe, d, vu.minR, vu.maxR) > 0.0)
                return true;
        }
        return false;
    }
}

void CoordinatedAi::collectStealthSnapshotUnits(StealthUpdateWorkspace & ws)
{
    for (const auto & known : ws.knowledge.units())
    {
        if (known.carrier != Coordinator::KnownUnit::NO_CARRIER || known.hpRounded <= 0)
            continue;
        const Coordinator::Relation rel = ws.knowledge.relation(known.ownerId);
        if (rel == Coordinator::Relation::Own || rel == Coordinator::Relation::Allied)
        {
            ws.friendlyAndAlliedTiles.push_back({known.x, known.y});
            if (m_pMap->onMap(known.x, known.y))
            {
                if (Unit * pOwn = m_pMap->getTerrain(known.x, known.y)->getUnit())
                {
                    if (rel == Coordinator::Relation::Own)
                        ws.currentOwnHpByUid[pOwn->getUniqueID()] = known.hpRounded;
                    const qint32 vMinR = std::max<qint32>(1, pOwn->getMinRange(QPoint(known.x, known.y)));
                    const qint32 vMaxR = std::max<qint32>(vMinR, pOwn->getMaxRange(QPoint(known.x, known.y)));
                    ws.allVisibleUnits.push_back(StealthUpdateWorkspace::VisibleUnitRef{
                        .pUnit = pOwn,
                        .ownerId = known.ownerId,
                        .tile = {known.x, known.y},
                        .minR = vMinR,
                        .maxR = vMaxR,
                        .movementPoints = effectiveUnpoweredMovement(pOwn, QPoint(known.x, known.y)),
                        .loadingPlace = std::max<qint32>(0, pOwn->getLoadingPlace()),
                        .unitId = known.unitId,
                    });
                }
            }
            continue;
        }
        if (rel != Coordinator::Relation::Enemy)
            continue;
        Terrain * pTerrain = m_pMap->onMap(known.x, known.y) ? m_pMap->getTerrain(known.x, known.y) : nullptr;
        Unit * pUnit = pTerrain != nullptr ? pTerrain->getUnit() : nullptr;
        if (pUnit == nullptr || pUnit->isStealthed(m_pPlayer))
            continue;
        const qint32 uid = pUnit->getUniqueID();
        m_visibleEnemyUnitIdsAtPlanStart.insert(uid);
        ws.visibleIds.insert(uid);
        ws.currentVisibleEnemyByUid[uid] = {{known.x, known.y}, known.hpRounded};
        const qint32 vMinR = std::max<qint32>(1, pUnit->getMinRange(QPoint(known.x, known.y)));
        const qint32 vMaxR = std::max<qint32>(vMinR, pUnit->getMaxRange(QPoint(known.x, known.y)));
        const StealthUpdateWorkspace::VisibleUnitRef vRef{
            .pUnit = pUnit,
            .ownerId = known.ownerId,
            .tile = {known.x, known.y},
            .minR = vMinR,
            .maxR = vMaxR,
            .movementPoints = effectiveUnpoweredMovement(pUnit, QPoint(known.x, known.y)),
            .loadingPlace = std::max<qint32>(0, pUnit->getLoadingPlace()),
            .unitId = known.unitId,
        };
        ws.visibleEnemies.push_back(vRef);
        ws.allVisibleUnits.push_back(vRef);
        if (!pUnit->getActionList().contains(QLatin1String(ACTION_STEALTH)))
            continue;
        const qint32 uType = pUnit->getUnitType();
        const auto daily = pUnit->quoteDawnFuelUpkeep(QPoint(known.x, known.y), true);
        if (!daily)
        {
            m_stealthMemory.erase(uid);
            continue;
        }
        m_stealthMemory[uid] = StealthMemoryEntry{
            .engineUnitId = uid,
            .unitId = known.unitId,
            .ownerId = known.ownerId,
            .lastSeenTile = {known.x, known.y},
            .lastSeenDay = ws.currentDay,
            .lastSeenHp = known.hpRounded,
            .lastSeenFuel = std::max<qint32>(0, known.fuel),
            .movementPoints = effectiveUnpoweredMovement(pUnit, QPoint(known.x, known.y)),
            .unitType = uType,
            .ignoresCollision = pUnit->getIgnoreUnitCollision(),
            .cost = Coordinator::toMilliFunds(std::max<qint32>(0, pUnit->getUnitCosts())),
            .stealthDailyFuel = *daily,
            .beliefTiles = {{known.x, known.y}},
        };
    }
}

void CoordinatedAi::propagateHiddenStealthMemories(StealthUpdateWorkspace & ws)
{
    for (auto it = m_stealthMemory.begin(); it != m_stealthMemory.end();)
    {
        if (ws.visibleIds.contains(it->first))
        {
            ++it;
            continue;
        }
        auto & mem = it->second;
        const qint32 daysMissing = ws.currentDay - mem.lastSeenDay;
        const auto dailyFuel = std::max<qint32>(0, mem.stealthDailyFuel);
        const auto maxStealthDays = dailyFuel > 0
            ? static_cast<std::int64_t>(mem.lastSeenFuel) / dailyFuel + 1 : std::numeric_limits<std::int64_t>::max();
        const auto expiryDays = ws.horizon > 0 ? std::min<std::int64_t>(maxStealthDays, ws.horizon) : maxStealthDays;
        if (daysMissing <= 0 || daysMissing > expiryDays)
        {
            it = m_stealthMemory.erase(it);
            continue;
        }
        mem.beliefTiles.clear();
        Player * pOwner = (mem.ownerId >= 0 && mem.ownerId < m_pMap->getPlayerCount())
            ? m_pMap->getPlayer(mem.ownerId) : nullptr;
        if (pOwner != nullptr && mem.movementPoints > 0 && mem.lastSeenTile != Coordinator::INVALID_TILE)
        {
            const auto & grid = m_mobilityFields.grid(*m_pMap, *pOwner, mem.unitId);
            qint32 firstDayMp = mem.movementPoints;
            if (daysMissing == 1 &&
                ((pOwner->getCO(0) != nullptr && pOwner->getCO(0)->getPowerMode() != GameEnums::PowerMode_Off) ||
                 (pOwner->getCO(1) != nullptr && pOwner->getCO(1)->getPowerMode() != GameEnums::PowerMode_Off)))
            {
                spUnit mpProbe = MemoryManagement::create<Unit>(mem.unitId, pOwner, false, m_pMap);
                if (mpProbe.get() != nullptr)
                {
                    firstDayMp = std::max<qint32>(
                        firstDayMp, mpProbe->getMovementpoints(QPoint(mem.lastSeenTile.x, mem.lastSeenTile.y)));
                }
            }
            const auto remainingFuelAfterUpkeep = std::max<std::int64_t>(
                0, mem.lastSeenFuel - static_cast<std::int64_t>(daysMissing) * dailyFuel);
            const qint32 w = ws.knowledge.width();
            const qint32 h = ws.knowledge.height();
            std::vector<Coordinator::TilePoint> candidateTiles;
            candidateTiles.reserve(static_cast<std::size_t>(w) * static_cast<std::size_t>(h));
            for (qint32 y = 0; y < h; ++y)
            {
                for (qint32 x = 0; x < w; ++x)
                {
                    if (ws.knowledge.unitIndexAt(x, y) != Coordinator::NO_UNIT)
                        continue;
                    const Coordinator::TilePoint candidate{x, y};
                    const bool adjacentToFriendly = std::ranges::any_of(ws.friendlyAndAlliedTiles, [&](Coordinator::TilePoint fp) {
                        return Coordinator::manhattanDistance(fp, candidate) <= 1;
                    });
                    if (!adjacentToFriendly)
                        candidateTiles.push_back(candidate);
                }
            }
            Coordinator::ActivationField actField;
            actField.build(grid, mem.lastSeenTile, firstDayMp, daysMissing, candidateTiles);
            for (const Coordinator::TilePoint candidate : candidateTiles)
            {
                const std::int32_t acts = actField.activations(candidate.x, candidate.y, daysMissing);
                if (acts == Coordinator::UNREACHABLE || acts > daysMissing)
                    continue;
                const std::int32_t pathFuel = actField.routeCost(candidate.x, candidate.y);
                if (pathFuel >= 0 && pathFuel <= remainingFuelAfterUpkeep)
                    mem.beliefTiles.push_back(candidate);
            }
        }
        if (mem.beliefTiles.empty())
            it = m_stealthMemory.erase(it);
        else
            ++it;
    }
}

void CoordinatedAi::inferOwnTurnAmbushMemories(StealthUpdateWorkspace & ws)
{
    std::vector<PreviousFriendlyUnitSnapshot> unexplainedVictims;
    for (const auto & prev : m_prevEndOfTurnFriendlies)
    {
        const auto hpIt = ws.currentOwnHpByUid.find(prev.engineUnitId);
        const qint32 curHp = hpIt != ws.currentOwnHpByUid.end() ? hpIt->second : 0;
        if (curHp >= prev.hpRounded)
            continue;
        if (curHp == 0 && prev.lowFuel)
            continue;
        spUnit victimProbe = MemoryManagement::create<Unit>(prev.unitId, m_pPlayer, false, m_pMap);
        if (victimProbe.get() == nullptr)
            continue;
        bool explainedByVisible = false;
        for (const auto & ve : ws.visibleEnemies)
        {
            if (ve.pUnit == nullptr)
                continue;
            const qint32 d = Coordinator::manhattanDistance(ve.tile, prev.tile);
            if (d < ve.minR || d > ve.maxR)
                continue;
            if (ws.ambushOracle.baseDamageAgainst(*ve.pUnit, *victimProbe, d, ve.minR, ve.maxR) > 0.0)
            {
                explainedByVisible = true;
                break;
            }
        }
        if (!explainedByVisible)
            unexplainedVictims.push_back(prev);
    }

    for (const auto & victim : unexplainedVictims)
    {
        spUnit victimProbe = MemoryManagement::create<Unit>(victim.unitId, m_pPlayer, false, m_pMap);
        if (victimProbe.get() == nullptr)
            continue;
        const std::vector<Coordinator::TilePoint> legalAdj = collectLegalAmbushAdjacentTiles(
            ws.knowledge, ws.friendlyAndAlliedTiles, victim.tile);
        if (legalAdj.empty())
            continue;

        bool matchedExisting = false;
        for (auto & [uid, mem] : m_stealthMemory)
        {
            if (ws.visibleIds.contains(uid) ||
                std::ranges::find(ws.matchedMemoryIds, uid) != ws.matchedMemoryIds.end())
                continue;
            Player * pOwner = (mem.ownerId >= 0 && mem.ownerId < m_pMap->getPlayerCount())
                ? m_pMap->getPlayer(mem.ownerId) : nullptr;
            if (pOwner == nullptr)
                continue;
            const auto & grid = m_mobilityFields.grid(*m_pMap, *pOwner, mem.unitId);
            std::vector<Coordinator::TilePoint> narrowed;
            for (const Coordinator::TilePoint adj : legalAdj)
            {
                if (std::ranges::find(mem.beliefTiles, adj) != mem.beliefTiles.end() &&
                    grid.tileEnterable(adj.x, adj.y))
                    narrowed.push_back(adj);
            }
            if (narrowed.empty())
                continue;
            spUnit memProbe = MemoryManagement::create<Unit>(mem.unitId, pOwner, false, m_pMap);
            if (memProbe.get() == nullptr)
                continue;
            memProbe->setHidden(true);
            const QPoint samplePos(narrowed.front().x, narrowed.front().y);
            const qint32 mMinR = std::max<qint32>(1, memProbe->getMinRange(samplePos));
            const qint32 mMaxR = std::max<qint32>(mMinR, memProbe->getMaxRange(samplePos));
            if (1 < mMinR || 1 > mMaxR ||
                ws.ambushOracle.baseDamageAgainst(*memProbe, *victimProbe, 1, mMinR, mMaxR) <= 0.0)
                continue;
            mem.beliefTiles = std::move(narrowed);
            mem.lastSeenDay = ws.currentDay;
            mem.lastSeenTile = mem.beliefTiles.front();
            ws.matchedMemoryIds.push_back(uid);
            matchedExisting = true;
            break;
        }
        if (matchedExisting)
            continue;

        // Synthesize a remembered stealth entry strictly from public buildable ACTION_STEALTH templates matching terrain and weapon.
        StealthMemoryEntry bestSynth;
        bool foundSynth = false;
        for (qint32 pid = 0; pid < m_pMap->getPlayerCount(); ++pid)
        {
            if (ws.knowledge.relation(pid) != Coordinator::Relation::Enemy)
                continue;
            Player * pEnemy = m_pMap->getPlayer(pid);
            if (pEnemy == nullptr || pEnemy->getIsDefeated())
                continue;
            for (const QString & buildId : pEnemy->getBuildList())
            {
                spUnit tmplProbe = MemoryManagement::create<Unit>(buildId, pEnemy, false, m_pMap);
                if (tmplProbe.get() == nullptr ||
                    !tmplProbe->getActionList().contains(QLatin1String(ACTION_STEALTH)))
                    continue;
                tmplProbe->setHidden(true);
                const QPoint samplePos(legalAdj.front().x, legalAdj.front().y);
                const qint32 sMinR = std::max<qint32>(1, tmplProbe->getMinRange(samplePos));
                const qint32 sMaxR = std::max<qint32>(sMinR, tmplProbe->getMaxRange(samplePos));
                if (1 < sMinR || 1 > sMaxR ||
                    ws.ambushOracle.baseDamageAgainst(*tmplProbe, *victimProbe, 1, sMinR, sMaxR) <= 0.0)
                    continue;
                const auto & grid = m_mobilityFields.grid(*m_pMap, *pEnemy, buildId);
                std::vector<Coordinator::TilePoint> enterableAdj;
                for (const Coordinator::TilePoint adj : legalAdj)
                {
                    if (grid.tileEnterable(adj.x, adj.y))
                        enterableAdj.push_back(adj);
                }
                if (enterableAdj.empty())
                    continue;
                const auto pos = enterableAdj.front();
                const auto daily = tmplProbe->quoteDawnFuelUpkeep(QPoint(pos.x, pos.y), true);
                if (!daily)
                    continue;
                const Coordinator::MilliFunds candCost =
                    Coordinator::toMilliFunds(std::max<qint32>(0, tmplProbe->getUnitCosts()));
                if (!foundSynth || candCost > bestSynth.cost)
                {
                    foundSynth = true;
                    bestSynth = StealthMemoryEntry{
                        .engineUnitId = Coordinator::NO_UNIT,
                        .unitId = buildId,
                        .ownerId = pid,
                        .lastSeenTile = enterableAdj.front(),
                        .lastSeenDay = ws.currentDay,
                        .lastSeenHp = Coordinator::UNIT_HP_STEPS,
                        .lastSeenFuel = std::max<qint32>(0, tmplProbe->getMaxFuel()),
                        .movementPoints = effectiveUnpoweredMovement(
                            tmplProbe.get(), QPoint(enterableAdj.front().x, enterableAdj.front().y)),
                        .unitType = tmplProbe->getUnitType(),
                        .ignoresCollision = tmplProbe->getIgnoreUnitCollision(),
                        .cost = candCost,
                        .stealthDailyFuel = *daily,
                        .beliefTiles = std::move(enterableAdj),
                    };
                }
            }
        }
        if (foundSynth)
        {
            const qint32 synthId = m_nextSyntheticStealthId--;
            bestSynth.engineUnitId = synthId;
            m_stealthMemory[synthId] = std::move(bestSynth);
        }
    }
}

void CoordinatedAi::inferThirdPartyFfaAmbushMemories(StealthUpdateWorkspace & ws)
{
    if (m_prevEndOfTurnVisibleEnemies.empty())
        return;

    const bool fogOff = m_pMap->getGameRules() != nullptr &&
        m_pMap->getGameRules()->getFogMode() == GameEnums::Fog_Off;
    struct ThirdPartyVictim
    {
        PreviousEnemyUnitSnapshot prev;
        Coordinator::TilePoint primaryTile{Coordinator::INVALID_TILE};
        Coordinator::TilePoint fallbackTile{Coordinator::INVALID_TILE};
    };
    std::vector<ThirdPartyVictim> thirdPartyVictims;
    for (const auto & prev : m_prevEndOfTurnVisibleEnemies)
    {
        if (prev.ownerId < 0 || prev.ownerId >= m_pMap->getPlayerCount())
            continue;
        Player * pVictimOwner = m_pMap->getPlayer(prev.ownerId);
        if (pVictimOwner == nullptr || pVictimOwner->getIsDefeated() ||
            !hasThirdPartyEnemyFor(*m_pMap, ws.knowledge, *m_pPlayer, *pVictimOwner))
            continue;
        const auto curIt = ws.currentVisibleEnemyByUid.find(prev.engineUnitId);
        const bool survived = curIt != ws.currentVisibleEnemyByUid.end();
        if (survived)
        {
            const auto [curPos, curHp] = curIt->second;
            if (curHp >= prev.hpRounded ||
                !isStealthTileVisibleWithAdj(*m_pMap, *m_pPlayer, fogOff, curPos))
                continue;
            spUnit victimProbe = MemoryManagement::create<Unit>(prev.unitId, pVictimOwner, false, m_pMap);
            if (victimProbe.get() == nullptr)
                continue;
            if (isAttackExplainedByHostileAt(*m_pMap, ws.ambushOracle, ws.allVisibleUnits,
                                             *pVictimOwner, *victimProbe, curPos))
                continue;
            if (curPos != prev.tile &&
                isAttackExplainedByHostileAt(*m_pMap, ws.ambushOracle, ws.allVisibleUnits,
                                             *pVictimOwner, *victimProbe, prev.tile))
                continue;
            thirdPartyVictims.push_back(ThirdPartyVictim{
                .prev = prev,
                .primaryTile = curPos,
                .fallbackTile = (curPos != prev.tile &&
                                 isStealthTileVisibleWithAdj(*m_pMap, *m_pPlayer, fogOff, prev.tile))
                    ? prev.tile : Coordinator::INVALID_TILE,
            });
        }
        else if (fogOff && !prev.lowFuel)
        {
            bool couldLoadOrJoin = false;
            const auto & prevGrid = m_mobilityFields.grid(*m_pMap, *pVictimOwner, prev.unitId);
            const qint32 prevW = prevGrid.width();
            const qint32 prevH = prevGrid.height();
            std::vector<Coordinator::TilePoint> prevReadTiles;
            prevReadTiles.reserve(static_cast<std::size_t>(prevW) * static_cast<std::size_t>(prevH));
            for (qint32 py = 0; py < prevH; ++py)
            {
                for (qint32 px = 0; px < prevW; ++px)
                {
                    const Coordinator::TilePoint pt{px, py};
                    if (Coordinator::manhattanDistance(prev.tile, pt) <= prev.movementPoints)
                        prevReadTiles.push_back(pt);
                }
            }
            Coordinator::ActivationField prevAct;
            prevAct.build(prevGrid, prev.tile, prev.movementPoints, 1, prevReadTiles);
            std::vector<Coordinator::TilePoint> prevReachable1;
            for (const Coordinator::TilePoint pt : prevReadTiles)
            {
                if (prevAct.activations(pt.x, pt.y, 1) != Coordinator::UNREACHABLE &&
                    prevAct.activations(pt.x, pt.y, 1) <= 1)
                {
                    prevReachable1.push_back(pt);
                }
            }
            for (const auto & vu : ws.allVisibleUnits)
            {
                if (vu.pUnit == nullptr || vu.ownerId < 0 || vu.ownerId >= m_pMap->getPlayerCount())
                    continue;
                Player * pOther = m_pMap->getPlayer(vu.ownerId);
                if (pOther == nullptr || pVictimOwner->isEnemy(pOther))
                    continue;
                const std::int32_t joinActs = prevAct.activations(vu.tile.x, vu.tile.y, 1);
                if (vu.ownerId == prev.ownerId && vu.unitId == prev.unitId &&
                    prev.hpRounded < Coordinator::UNIT_HP_STEPS &&
                    joinActs != Coordinator::UNREACHABLE && joinActs <= 1)
                {
                    couldLoadOrJoin = true;
                    break;
                }
                if (vu.loadingPlace > 0 && !prevReachable1.empty())
                {
                    const auto & vuGrid = m_mobilityFields.grid(*m_pMap, *pOther, vu.unitId);
                    Coordinator::ActivationField vuAct;
                    vuAct.build(vuGrid, vu.tile, vu.movementPoints, 1, prevReachable1);
                    for (const Coordinator::TilePoint pt : prevReachable1)
                    {
                        const std::int32_t vActs = vuAct.activations(pt.x, pt.y, 1);
                        if (vActs != Coordinator::UNREACHABLE && vActs <= 1)
                        {
                            couldLoadOrJoin = true;
                            break;
                        }
                    }
                    if (couldLoadOrJoin)
                        break;
                }
            }
            if (couldLoadOrJoin)
                continue;
            spUnit victimProbe = MemoryManagement::create<Unit>(prev.unitId, pVictimOwner, false, m_pMap);
            if (victimProbe.get() == nullptr)
                continue;
            // A vanished stealth-capable enemy (e.g. diving Sub) is already tracked in m_stealthMemory; never synthesize a second Sub.
            if (victimProbe->getActionList().contains(QLatin1String(ACTION_STEALTH)) ||
                m_stealthMemory.contains(prev.engineUnitId))
                continue;
            if (isAttackExplainedByHostileAt(*m_pMap, ws.ambushOracle, ws.allVisibleUnits,
                                             *pVictimOwner, *victimProbe, prev.tile))
                continue;
            thirdPartyVictims.push_back(ThirdPartyVictim{
                .prev = prev,
                .primaryTile = prev.tile,
                .fallbackTile = Coordinator::INVALID_TILE,
            });
        }
    }

    for (const auto & tv : thirdPartyVictims)
    {
        Player * pVictimOwner = m_pMap->getPlayer(tv.prev.ownerId);
        if (pVictimOwner == nullptr)
            continue;
        spUnit victimProbe = MemoryManagement::create<Unit>(tv.prev.unitId, pVictimOwner, false, m_pMap);
        if (victimProbe.get() == nullptr)
            continue;
        bool narrowedMatch = false;
        for (const Coordinator::TilePoint center : {tv.primaryTile, tv.fallbackTile})
        {
            if (center == Coordinator::INVALID_TILE)
                continue;
            const std::vector<Coordinator::TilePoint> legalAdj = collectLegalAmbushAdjacentTiles(
                ws.knowledge, ws.friendlyAndAlliedTiles, center);
            if (legalAdj.empty())
                continue;
            for (auto & [uid, mem] : m_stealthMemory)
            {
                if (ws.visibleIds.contains(uid) ||
                    std::ranges::find(ws.matchedMemoryIds, uid) != ws.matchedMemoryIds.end() ||
                    mem.ownerId == m_pPlayer->getPlayerID() ||
                    ws.knowledge.relation(mem.ownerId) != Coordinator::Relation::Enemy)
                    continue;
                Player * pMemOwner = (mem.ownerId >= 0 && mem.ownerId < m_pMap->getPlayerCount())
                    ? m_pMap->getPlayer(mem.ownerId) : nullptr;
                if (pMemOwner == nullptr || !pVictimOwner->isEnemy(pMemOwner))
                    continue;
                const auto & grid = m_mobilityFields.grid(*m_pMap, *pMemOwner, mem.unitId);
                std::vector<Coordinator::TilePoint> narrowed;
                for (const Coordinator::TilePoint adj : legalAdj)
                {
                    if (std::ranges::find(mem.beliefTiles, adj) != mem.beliefTiles.end() &&
                        grid.tileEnterable(adj.x, adj.y))
                        narrowed.push_back(adj);
                }
                if (narrowed.empty())
                    continue;
                spUnit memProbe = MemoryManagement::create<Unit>(mem.unitId, pMemOwner, false, m_pMap);
                if (memProbe.get() == nullptr)
                    continue;
                memProbe->setHidden(true);
                const QPoint samplePos(narrowed.front().x, narrowed.front().y);
                const qint32 mMinR = std::max<qint32>(1, memProbe->getMinRange(samplePos));
                const qint32 mMaxR = std::max<qint32>(mMinR, memProbe->getMaxRange(samplePos));
                if (1 < mMinR || 1 > mMaxR ||
                    ws.ambushOracle.baseDamageAgainst(*memProbe, *victimProbe, 1, mMinR, mMaxR) <= 0.0)
                    continue;
                mem.beliefTiles = std::move(narrowed);
                mem.lastSeenDay = ws.currentDay;
                mem.lastSeenTile = mem.beliefTiles.front();
                ws.matchedMemoryIds.push_back(uid);
                narrowedMatch = true;
                break;
            }
            if (narrowedMatch)
                break;
        }
        if (narrowedMatch)
            continue;

        const std::vector<Coordinator::TilePoint> legalAdj = collectLegalAmbushAdjacentTiles(
            ws.knowledge, ws.friendlyAndAlliedTiles, tv.primaryTile);
        if (legalAdj.empty())
            continue;
        StealthMemoryEntry bestSynth;
        bool foundSynth = false;
        for (qint32 pid = 0; pid < m_pMap->getPlayerCount(); ++pid)
        {
            if (pid == m_pPlayer->getPlayerID() || pid == tv.prev.ownerId ||
                ws.knowledge.relation(pid) != Coordinator::Relation::Enemy)
                continue;
            Player * pThird = m_pMap->getPlayer(pid);
            if (pThird == nullptr || pThird->getIsDefeated() || !pVictimOwner->isEnemy(pThird))
                continue;
            for (const QString & buildId : pThird->getBuildList())
            {
                spUnit tmplProbe = MemoryManagement::create<Unit>(buildId, pThird, false, m_pMap);
                if (tmplProbe.get() == nullptr ||
                    !tmplProbe->getActionList().contains(QLatin1String(ACTION_STEALTH)))
                    continue;
                tmplProbe->setHidden(true);
                const QPoint samplePos(legalAdj.front().x, legalAdj.front().y);
                const qint32 sMinR = std::max<qint32>(1, tmplProbe->getMinRange(samplePos));
                const qint32 sMaxR = std::max<qint32>(sMinR, tmplProbe->getMaxRange(samplePos));
                if (1 < sMinR || 1 > sMaxR ||
                    ws.ambushOracle.baseDamageAgainst(*tmplProbe, *victimProbe, 1, sMinR, sMaxR) <= 0.0)
                    continue;
                const auto & grid = m_mobilityFields.grid(*m_pMap, *pThird, buildId);
                std::vector<Coordinator::TilePoint> enterableAdj;
                for (const Coordinator::TilePoint adj : legalAdj)
                {
                    if (grid.tileEnterable(adj.x, adj.y))
                        enterableAdj.push_back(adj);
                }
                if (enterableAdj.empty())
                    continue;
                const auto pos = enterableAdj.front();
                const auto daily = tmplProbe->quoteDawnFuelUpkeep(QPoint(pos.x, pos.y), true);
                if (!daily)
                    continue;
                const Coordinator::MilliFunds candCost =
                    Coordinator::toMilliFunds(std::max<qint32>(0, tmplProbe->getUnitCosts()));
                if (!foundSynth || candCost > bestSynth.cost)
                {
                    foundSynth = true;
                    bestSynth = StealthMemoryEntry{
                        .engineUnitId = Coordinator::NO_UNIT,
                        .unitId = buildId,
                        .ownerId = pid,
                        .lastSeenTile = enterableAdj.front(),
                        .lastSeenDay = ws.currentDay,
                        .lastSeenHp = Coordinator::UNIT_HP_STEPS,
                        .lastSeenFuel = std::max<qint32>(0, tmplProbe->getMaxFuel()),
                        .movementPoints = effectiveUnpoweredMovement(
                            tmplProbe.get(), QPoint(enterableAdj.front().x, enterableAdj.front().y)),
                        .unitType = tmplProbe->getUnitType(),
                        .ignoresCollision = tmplProbe->getIgnoreUnitCollision(),
                        .cost = candCost,
                        .stealthDailyFuel = *daily,
                        .beliefTiles = std::move(enterableAdj),
                    };
                }
            }
        }
        if (foundSynth)
        {
            const qint32 synthId = m_nextSyntheticStealthId--;
            bestSynth.engineUnitId = synthId;
            m_stealthMemory[synthId] = std::move(bestSynth);
        }
    }
}

void CoordinatedAi::updateStealthMemory(const Coordinator::BattlefieldKnowledge & knowledge)
{
    if (m_pMap == nullptr || m_pPlayer == nullptr)
        return;
    const qint32 currentDay = m_pMap->getCurrentDay();
    const qint32 horizon = std::max<qint32>(0, Coordinator::makeValuationContext(*m_pMap).horizonTurns);
    m_visibleEnemyUnitIdsAtPlanStart.clear();

    StealthUpdateWorkspace ws(knowledge, currentDay, horizon, sharedAverageOracle());
    collectStealthSnapshotUnits(ws);
    propagateHiddenStealthMemories(ws);

    // Zero-cheating ambush inference: narrow or seed stealth belief from observed enemy-turn victims unexplained by visible enemies.
    if (m_prevEndOfTurnDay >= 0 && currentDay == m_prevEndOfTurnDay + 1 &&
        (!m_prevEndOfTurnFriendlies.empty() || !m_prevEndOfTurnVisibleEnemies.empty()))
    {
        inferOwnTurnAmbushMemories(ws);
        inferThirdPartyFfaAmbushMemories(ws);
        m_prevEndOfTurnFriendlies.clear();
        m_prevEndOfTurnVisibleEnemies.clear();
        m_prevEndOfTurnDay = -1;
    }
    else if (m_prevEndOfTurnDay >= 0 && currentDay != m_prevEndOfTurnDay)
    {
        m_prevEndOfTurnFriendlies.clear();
        m_prevEndOfTurnVisibleEnemies.clear();
        m_prevEndOfTurnDay = -1;
    }
}

std::vector<Coordinator::RememberedStealthEnemy> CoordinatedAi::rememberedStealthEnemies() const
{
    std::vector<Coordinator::RememberedStealthEnemy> out;
    out.reserve(m_stealthMemory.size());
    for (const auto & [uid, mem] : m_stealthMemory)
    {
        if (m_visibleEnemyUnitIdsAtPlanStart.contains(uid))
            continue;
        if (mem.cost <= 0 || mem.lastSeenHp <= 0 || mem.beliefTiles.empty() || mem.unitId.isEmpty())
            continue;
        Coordinator::RememberedStealthEnemy entry;
        entry.engineUnitId = mem.engineUnitId;
        entry.unitId = mem.unitId;
        entry.ownerId = mem.ownerId;
        entry.unitType = mem.unitType;
        entry.replacementCost = mem.cost;
        entry.lastSeenHp = static_cast<double>(mem.lastSeenHp);
        entry.movement = mem.movementPoints;
        entry.ignoresCollision = mem.ignoresCollision;
        entry.lastSeenTile = mem.lastSeenTile;
        entry.beliefTiles = mem.beliefTiles;
        out.push_back(std::move(entry));
    }
    return out;
}

#ifdef COW_CREEDFISH_COACH
CoordinatedAi::CoachPlanSnapshot CoordinatedAi::computeCoachSnapshot(
    GameMenue* pMenu, Player* pPlayer, bool includeProduction)
{
    CoachPlanSnapshot snap;
    if (m_pMap == nullptr || pMenu == nullptr || pPlayer == nullptr)
        return snap;

    BaseGamemenu* const savedMenu = m_pMenu;
    Player* const savedPlayer = m_pPlayer;
    const bool savedQuiet = m_coachQuietMode;
    m_pMenu = pMenu;
    m_pPlayer = pPlayer;
    m_coachQuietMode = true;

    const auto restore = qScopeGuard([&]() {
        m_pMenu = savedMenu;
        m_pPlayer = savedPlayer;
        m_coachQuietMode = savedQuiet;
    });

    m_factLayersDay = UNBUILT_DAY;
    resetTurnPlanState();
    buildFactLayers();
    buildTurnPlan();

    snap.valid = true;
    snap.day = m_pMap->getCurrentDay();
    snap.playerId = pPlayer->getPlayerID();
    snap.horizon = m_propertyStock.horizonTurns();
    snap.capturePointsToCapture = m_propertyStock.capturePointsToCapture();
    snap.funds = pPlayer->getFunds();
    snap.turnLuckNonce = (m_turnLuckDay == snap.day) ? m_turnLuckNonce : 0;
    snap.baseline = m_lastCoachBaselineScore;
    snap.selected = m_lastCoachSelectedScore;

    qint32 rank = 0;
    for (const qint32 actionIdx : m_assignment.executionOrder)
    {
        const Coordinator::PlannedAction & pa = m_assignment.plan.action(actionIdx);
        CoachOrder ord;
        ord.executionRank = ++rank;
        ord.actionIndex = actionIdx;
        ord.engineUnitId = pa.unitId;
        ord.planned = pa;
        ord.origin = !pa.path.empty() ? pa.path.front() : pa.destination;
        if (Unit* pLive = m_pMap->getUnit(pa.unitId); pLive != nullptr)
        {
            ord.origin = {pLive->Unit::getX(), pLive->Unit::getY()};
            ord.unitTypeId = pLive->getUnitID();
        }
        else if (m_pMap->onMap(ord.origin.x, ord.origin.y))
        {
            if (Unit* pUnit = m_pMap->getTerrain(ord.origin.x, ord.origin.y)->getUnit(); pUnit != nullptr)
                ord.unitTypeId = pUnit->getUnitID();
        }
        ord.isNoOpWait = (pa.kind == Coordinator::PlanBundleKind::Wait &&
                          pa.destination == ord.origin &&
                          pa.actionId == ACTION_WAIT);
        if (const auto itExp = m_expectedFireResults.find(actionIdx); itExp != m_expectedFireResults.end())
        {
            ord.combatActorHpAfter = itExp->second.shooterHp;
            ord.combatTargetHpAfter = itExp->second.targetHp;
        }
        snap.orders.push_back(std::move(ord));
    }

    if (includeProduction)
    {
        snap.openProductionSites = collectOpenProductionSites(m_pMap, pPlayer);
        if (!snap.openProductionSites.empty() && snap.funds > 0)
        {
            const auto liveKnowledge = Coordinator::BattlefieldKnowledge::capture(*m_pMap, *pPlayer);
            const auto liveProperties = Coordinator::buildPropertyEconomics(*m_pMap, liveKnowledge);
            Coordinator::DamageOracle & liveOracle = sharedAverageOracle();
            const auto rememberedStealth = rememberedStealthEnemies();
            const bool sameTurnBudget =
                m_pMap != nullptr && pPlayer == m_pPlayer && m_turnWorkDay == m_pMap->getCurrentDay();
            std::int64_t snapProdWork = sameTurnBudget
                ? std::max<std::int64_t>(0, m_turnWorkRemaining)
                : Coordinator::UNIFIED_FULL_SEARCH_WORK_BUDGET;
            if (snapProdWork > 0)
            {
                const auto model = Coordinator::buildLiveUnifiedProductionModel(
                    *m_pMap, *pPlayer, liveKnowledge, m_mobilityFields, liveOracle, liveProperties, m_propertyStock, false,
                    rememberedStealth, &snapProdWork, &m_enemyProdCache);
                Coordinator::runOffMainThreadWithUiPump([&]() {
                    snap.productionPlan = model.planBuilds(
                        snap.openProductionSites, Coordinator::toMilliFunds(snap.funds), {}, &snapProdWork);
                });
                if (sameTurnBudget)
                {
                    m_turnWorkRemaining = std::max<std::int64_t>(0, snapProdWork);
                }
                snap.productionValid = true;
                snap.nextTurnIncome = model.nextTurnIncome();
            }
        }
    }
    return snap;
}

spGameAction CoordinatedAi::buildCoachActionForOrder(
    GameMenue* pMenu, Player* pPlayer, const Coordinator::PlannedAction & planned)
{
    if (m_pMap == nullptr || pMenu == nullptr || pPlayer == nullptr)
        return spGameAction{};
    BaseGamemenu* const savedMenu = m_pMenu;
    Player* const savedPlayer = m_pPlayer;
    m_pMenu = pMenu;
    m_pPlayer = pPlayer;
    const auto restore = qScopeGuard([&]() {
        m_pMenu = savedMenu;
        m_pPlayer = savedPlayer;
    });
    const std::optional<quint32> luckPeekNonce =
        (m_turnLuckDay == m_pMap->getCurrentDay()) ? std::optional<quint32>(m_turnLuckNonce) : std::nullopt;
    Coordinator::EngineActionBuildResult result =
        Coordinator::buildEngineAction(*m_pMap, *pPlayer, planned, luckPeekNonce);
    if (!result || result.action.get() == nullptr)
        return spGameAction{};
    return result.action;
}

spGameAction CoordinatedAi::buildCoachBuildAction(
    Player* pPlayer, const Coordinator::ProductionBuildOrder & order)
{
    if (m_pMap == nullptr || pPlayer == nullptr)
        return spGameAction{};
    return createBuildUnitGameAction(
        m_pMap, order, [this](spGameAction & act, const QString & id, qint32 cost) { addMenuItemData(act, id, cost); });
}
#endif
