#include "tests/arena/captureaccelerationprobe.h"

#include <array>
#include <optional>
#include <vector>
#include <QString>
#include <QVariantList>

#include "ai/coreai.h"
#include "ai/coordinator/battlefieldknowledge.h"
#include "ai/coordinator/bundlevaluation.h"
#include "ai/coordinator/mobilityfieldcache.h"
#include "ai/coordinator/planidentity.h"
#include "ai/coordinator/propertyeconomicsbuilder.h"
#include "ai/coordinator/propertystockbuilder.h"
#include "ai/coordinator/propertystockfield.h"
#include "ai/coordinator/turnplan.h"
#include "coreengine/memorymanagement.h"
#include "game/building.h"
#include "game/gamemap.h"
#include "game/gamerules.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"
#include "tests/arena/arenatestsupport.h"

namespace
{
using Coordinator::JointStockDecomposition;
using Coordinator::MilliFunds;
using Coordinator::PlanBundleKind;
using Coordinator::PlanRowAction;
using Coordinator::PropertyStockField;
using Coordinator::TilePoint;

constexpr qint32 MAP_WIDTH = 32;
constexpr qint32 MAP_HEIGHT = 3;
constexpr qint32 MAP_PLAYER_COUNT = 2;
constexpr qint32 OBSERVER_PLAYER = 0;
constexpr qint32 ENEMY_PLAYER = 1;
constexpr qint32 SPAWN_RANGE_EXACT = 0;
constexpr bool SPAWN_IGNORE_MOVEMENT = true;
constexpr bool SKIP_CAPTURE_VISUALS = false;
constexpr qint32 TOWN_X = 1;
constexpr qint32 TOWN_Y = 1;
// One more capture action completes ownership.
constexpr qint32 CARRIED_CAPTURE_POINTS = Unit::MAX_CAPTURE_POINTS / 2;
// The last distance puts the enemy's ownership past the relevance horizon.
constexpr std::array<qint32, 10> ENEMY_DISTANCES{3, 6, 9, 12, 15, 18, 21, 24, 27, 30};

const QString OBSERVER_CO = QStringLiteral("CO_ANDY");
const QString ENEMY_CO = QStringLiteral("CO_JESS");
const QString TOWN_ID = QStringLiteral("TOWN");

struct Fixture
{
    spGameMap pMap;
    std::optional<PropertyStockField> field;
    std::int32_t row{Coordinator::NO_STOCK_ROW};
    std::vector<Coordinator::KnownUnitLink> unitLinks;
    std::int32_t capturerUnitId{Coordinator::NO_UNIT};
};

bool buildFixture(qint32 enemyDistance, Fixture & fixture)
{
    fixture.pMap = MemoryManagement::create<GameMap>(MAP_WIDTH, MAP_HEIGHT, MAP_PLAYER_COUNT);
    GameMap & map = *fixture.pMap;
    GameRules* pRules = map.getGameRules();
    Player* pObserver = map.getPlayer(OBSERVER_PLAYER);
    Player* pEnemy = map.getPlayer(ENEMY_PLAYER);
    Terrain* pTownTerrain = map.getTerrain(TOWN_X, TOWN_Y);
    if (pRules == nullptr || pObserver == nullptr || pEnemy == nullptr || pTownTerrain == nullptr)
    {
        return false;
    }
    pRules->setFogMode(GameEnums::Fog_Off);
    map.setCurrentPlayer(OBSERVER_PLAYER);
    for (qint32 player = 0; player < MAP_PLAYER_COUNT; ++player)
    {
        Player* pOwner = map.getPlayer(player);
        pOwner->setTeam(player);
        pOwner->setCO(player == OBSERVER_PLAYER ? OBSERVER_CO : ENEMY_CO, 0);
        pOwner->defineArmy();
        pOwner->loadVisionFields();
    }
    pTownTerrain->setBuilding(MemoryManagement::create<Building>(TOWN_ID, &map));
    Unit* pCapturer = map.spawnUnit(TOWN_X, TOWN_Y, CoreAI::UNIT_INFANTRY, pObserver,
                                    SPAWN_RANGE_EXACT, SPAWN_IGNORE_MOVEMENT);
    Unit* pThreat = map.spawnUnit(TOWN_X + enemyDistance, TOWN_Y, CoreAI::UNIT_INFANTRY, pEnemy,
                                  SPAWN_RANGE_EXACT, SPAWN_IGNORE_MOVEMENT);
    if (pCapturer == nullptr || pThreat == nullptr || !pObserver->isEnemy(pEnemy))
    {
        return false;
    }
    pCapturer->setCapturePoints(CARRIED_CAPTURE_POINTS, SKIP_CAPTURE_VISUALS);
    const auto knowledge = Coordinator::BattlefieldKnowledge::capture(map, *pObserver);
    const auto properties = Coordinator::buildPropertyEconomics(map, knowledge);
    Coordinator::MobilityFieldCache mobility;
    fixture.field = Coordinator::buildPropertyStockField(
        map, knowledge, properties, mobility, Coordinator::DEFAULT_ECONOMIC_RELEVANCE_HORIZON);
    const qint32 capturerIndex = knowledge.unitIndexAt(TOWN_X, TOWN_Y);
    if (capturerIndex < 0)
    {
        return false;
    }
    fixture.row = fixture.field->ourRowOf(capturerIndex);
    fixture.capturerUnitId = pCapturer->getUniqueID();
    fixture.unitLinks.assign(static_cast<std::size_t>(capturerIndex) + 1, Coordinator::KnownUnitLink{});
    fixture.unitLinks.back() = {fixture.capturerUnitId, TilePoint{TOWN_X, TOWN_Y}};
    return fixture.row != Coordinator::NO_STOCK_ROW &&
        fixture.field->columnSlotAt(TilePoint{TOWN_X, TOWN_Y}) != Coordinator::NO_STOCK_COLUMN;
}

QVariantMap decompositionRecord(const JointStockDecomposition & stock)
{
    return {
        {"capturedColumns", static_cast<qint32>(stock.capturedColumns.size())},
        {"ownedBaseline", QString::number(stock.ownedBaseline)},
        {"ownershipFlipSwing", QString::number(stock.ownershipFlipSwingTotal)},
        {"ourOpenOptimum", QString::number(stock.ourOpenOptimum)},
        {"enemyOptimum", QString::number(stock.jointEnemyOptimum)},
        {"stock", QString::number(stock.stockAbsolute)},
    };
}

Coordinator::TurnPlan singleActionPlan(const Fixture & fixture, PlanBundleKind kind)
{
    Coordinator::TurnPlan plan;
    plan.addAction({.unitId = fixture.capturerUnitId, .kind = kind, .destination = TilePoint{TOWN_X, TOWN_Y}});
    return plan;
}

struct CaseResult
{
    QVariantMap record;
    bool valid{false};
    bool ruleHolds{false};
    bool enemyPricesTown{false};
};

CaseResult checkDistance(qint32 enemyDistance)
{
    CaseResult result;
    Fixture fixture;
    if (!buildFixture(enemyDistance, fixture))
    {
        result.record = {{"enemyDistance", enemyDistance}, {"error", QStringLiteral("fixture")}};
        return result;
    }
    const TilePoint town{TOWN_X, TOWN_Y};
    const std::array<PlanRowAction, 1> waiting{PlanRowAction{.row = fixture.row, .destination = town, .captures = false}};
    const std::array<PlanRowAction, 1> capturing{PlanRowAction{.row = fixture.row, .destination = town, .captures = true}};
    const auto wait = fixture.field->jointStockDecomposition(waiting);
    const auto capture = fixture.field->jointStockDecomposition(capturing);
    const std::int32_t horizon = fixture.field->horizonTurns();
    const MilliFunds oneTurnIncome = horizon > 0 ? capture.ownershipFlipSwingTotal / horizon : 0;
    const MilliFunds acceleration = capture.stockAbsolute - wait.stockAbsolute;
    const MilliFunds friendlyGain = capture.ownedBaseline + capture.ownershipFlipSwingTotal + capture.ourOpenOptimum -
        (wait.ownedBaseline + wait.ownershipFlipSwingTotal + wait.ourOpenOptimum);
    const MilliFunds enemyGain = capture.jointEnemyOptimum - wait.jointEnemyOptimum;
    // The planner scores plans through the sequential tier, which solves the enemy on its own path.
    Coordinator::JointPlanStockValuer valuer(*fixture.field, fixture.unitLinks);
    const MilliFunds sequentialAcceleration = valuer.planStock(singleActionPlan(fixture, PlanBundleKind::Capture)) -
        valuer.planStock(singleActionPlan(fixture, PlanBundleKind::Wait));
    // Waiting must book the same capture one turn later, or the two plans are not one turn apart.
    result.valid = oneTurnIncome > 0 && capture.capturedColumns.size() == 1 && wait.capturedColumns.empty() &&
        friendlyGain == oneTurnIncome;
    result.ruleHolds = acceleration == oneTurnIncome && sequentialAcceleration == oneTurnIncome;
    result.enemyPricesTown = wait.jointEnemyOptimum > 0;
    result.record = {
        {"enemyDistance", enemyDistance},
        {"horizon", horizon},
        {"oneTurnIncome", QString::number(oneTurnIncome)},
        {"acceleration", QString::number(acceleration)},
        {"sequentialAcceleration", QString::number(sequentialAcceleration)},
        {"friendlyGain", QString::number(friendlyGain)},
        {"enemyGain", QString::number(enemyGain)},
        {"ruleHolds", result.ruleHolds},
        {"valid", result.valid},
        {"wait", decompositionRecord(wait)},
        {"capture", decompositionRecord(capture)},
    };
    return result;
}
}

QVariantMap CaptureAccelerationProbe::run(QObject*, const QVariantMap &)
{
    QVariantList cases;
    bool valid = true;
    bool ruleHolds = true;
    qint32 threatened = 0;
    qint32 violations = 0;
    for (const qint32 distance : ENEMY_DISTANCES)
    {
        const CaseResult result = checkDistance(distance);
        cases.append(result.record);
        valid = valid && result.valid;
        ruleHolds = ruleHolds && result.ruleHolds;
        if (result.enemyPricesTown)
        {
            ++threatened;
        }
        if (!result.ruleHolds)
        {
            ++violations;
        }
    }
    // Both a reachable and an unreachable town must be present for the sweep to mean anything.
    const bool covered = threatened > 0 && threatened < static_cast<qint32>(ENEMY_DISTANCES.size());
    return {
        {"ok", valid && covered && ruleHolds},
        {"valid", valid},
        {"covered", covered},
        {"ruleHolds", ruleHolds},
        {"threatenedCases", threatened},
        {"violations", violations},
        {"cases", cases},
    };
}

namespace
{
[[maybe_unused]] const bool REGISTERED = AiArenaTestSupport::registerOperation(
    QStringLiteral("captureAcceleration"), CaptureAccelerationProbe::run);
}
