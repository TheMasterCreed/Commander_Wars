#ifndef COORDINATEDAI_H
#define COORDINATEDAI_H

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "ai/normalai.h"
#include "ai/coordinator/attackopportunityfield.h"
#include "ai/coordinator/battlefieldknowledge.h"
#include "ai/coordinator/bundleassignment.h"
#include "ai/coordinator/damageoracle.h"
#include "ai/coordinator/mobilityfieldcache.h"
#include "ai/coordinator/propertyeconomics.h"
#include "ai/coordinator/propertystockbuilder.h"
#include "ai/coordinator/unifiedproduction.h"
#include "ai/coordinator/unifiedproductionlive.h"
#include "ai/coordinator/unifiedteamvalue.h"

#ifdef COW_CREEDFISH_COACH
class GameMenue;
#endif

class QDataStream;
class CoordinatedAi;
using spCoordinatedAi = std::shared_ptr<CoordinatedAi>;

namespace Coordinator
{
    struct RememberedStealthEnemy;
    class ReplyFactsBuilder;
}

class CoordinatedAi final : public NormalAi
{
    Q_OBJECT
public:
    explicit CoordinatedAi(GameMap* pMap);
    ~CoordinatedAi() override = default;

    qint32 getVersion() const override;
    void serializeObject(QDataStream& pStream) const override;
    void deserializeObject(QDataStream& pStream) override;

#ifdef COW_CREEDFISH_COACH
    struct CoachOrder
    {
        qint32 executionRank{0};
        qint32 actionIndex{Coordinator::NO_ACTION};
        qint32 engineUnitId{Coordinator::NO_UNIT};
        Coordinator::TilePoint origin{Coordinator::INVALID_TILE};
        QString unitTypeId;
        Coordinator::PlannedAction planned;
        bool isNoOpWait{false};
        std::optional<double> combatActorHpAfter;
        std::optional<double> combatTargetHpAfter;
    };
    struct CoachPlanSnapshot
    {
        bool valid{false};
        qint32 day{0};
        qint32 playerId{Coordinator::NO_OWNER};
        qint32 horizon{0};
        qint32 capturePointsToCapture{0};
        qint32 funds{0};
        quint32 turnLuckNonce{0};
        Coordinator::UnifiedTeamScore baseline;
        Coordinator::UnifiedTeamScore selected;
        std::vector<CoachOrder> orders;
        Coordinator::ProductionPlan productionPlan;
        std::vector<Coordinator::TilePoint> openProductionSites;
        bool productionValid{false};
        Coordinator::MilliFunds nextTurnIncome{0};
    };
    CoachPlanSnapshot computeCoachSnapshot(GameMenue* pMenu, Player* pPlayer, bool includeProduction);
    spGameAction buildCoachActionForOrder(GameMenue* pMenu, Player* pPlayer, const Coordinator::PlannedAction & planned);
    spGameAction buildCoachBuildAction(Player* pPlayer, const Coordinator::ProductionBuildOrder & order);
#endif

#ifdef COW_COORDINATED_REFINEMENT_TESTING
    std::uint64_t testPlanSequence() const
    {
        return m_planSequence;
    }

    bool testTierAuditEnabled() const
    {
        return true;
    }
#endif

public slots:
    void process() override;

private:
    static constexpr qint32 UNBUILT_DAY = -1;
    static constexpr qint32 COORDINATED_STEALTH_MEMORY_VERSION = 11;
    static constexpr qint32 COORDINATED_STEALTH_COLLISION_VERSION = 12;
    static constexpr qint32 COORDINATED_SERIALIZE_VERSION = 12;
    static constexpr qint32 DEFAULT_STEALTH_DAILY_FUEL = 1;

    void resetTurnPlanState();
    bool ensureFactLayers();
    void buildFactLayers();
    void ensureTurnPlan();
    struct TurnPlanWorkspace;
    void recordPropertyDecisionTrace() const;
    void ensureTurnLuckNonce();
    void buildAssignmentActors(TurnPlanWorkspace & ws);
    bool runBreakthroughCandidatePasses(TurnPlanWorkspace & ws);
    void seedAndSolveUnifiedAssignment(TurnPlanWorkspace & ws);
    void buildTurnPlan();
    bool localSessionMenu() const;
    Unit* plannableUnit(const Coordinator::KnownUnit & known, bool changesHeadquartersRoute = false) const;
    std::vector<Coordinator::KnownUnitLink> linkKnownUnits(
        const Coordinator::BattlefieldKnowledge & knowledge) const;
    std::vector<Coordinator::CandidateBundle> candidatesFor(
        const Coordinator::BattlefieldKnowledge & knowledge,
        const Coordinator::AttackOpportunityField & enemyReach,
        std::span<const Coordinator::PropertyFacts> properties,
        const Coordinator::PropertyStockField & propertyStock,
        Coordinator::DamageOracle & oracle,
        qint32 actorUnitIndex,
        Coordinator::BundleBuildStats & stats,
        Coordinator::ReplyFactsBuilder* pReplyFacts,
        std::span<const Coordinator::TilePoint> followTiles = {},
        std::optional<std::size_t>* pTodayCount = nullptr,
        Coordinator::BundleBuildCache* pCache = nullptr);
    bool useStartOfDayCoPower();
    bool executeNextPlannedAction();
    bool buildUnits(spQmlVectorBuilding & pBuildings, spQmlVectorUnit & pUnits,
                    spQmlVectorUnit & pEnemyUnits, spQmlVectorBuilding & pEnemyBuildings) override;
    void invalidateSelectedTeam(qint32 actionIndex,qint32 unit,const QString &reason,bool &replanAllowed);
    bool performPlannedAction(qint32 actionIndex, bool & replanAllowed);
    void recordCaptureDecisions(const Coordinator::AssignmentInput & input);
    const Coordinator::AssignmentResult::Selection* selectionForAction(
        qint32 actionIndex) const;
    bool useBuildingActions(spQmlVectorBuilding & pBuildings, spQmlVectorUnit & pUnits) override;
    bool strictCoordinatedFailureMode() const;
    bool unifiedSpecialActionsActive() const;
    bool tryPrePlanSpecialActions();
    bool tryPostPlanSpecialActions();
    bool tryExecuteUnifiedBuildingActions(bool allowFriendlySplash);
    bool tryExecuteUnifiedSiloAction(bool allowUnmovedFriendlySplash);
    struct CounterfactualCoPlanSnapshot;
    class ScopedCoBoardingStateGuard;
    struct CounterfactualCoEval
    {
        bool valid{false};
        std::tuple<Coordinator::TerminalClass, int, int, Coordinator::MilliFunds> worstHqRank{};
        Coordinator::MilliFunds combinedEconomicValue{0};
    };
    CounterfactualCoEval evaluateCounterfactualCoBoarding(
        CO* pCo, Unit* pCandidateUnit, qint32 boardFunds, std::int64_t probeWorkBudget,
        CounterfactualCoPlanSnapshot* baselinePlanOut = nullptr);
    bool tryExecuteUnifiedCoBoarding();
    bool tryExecuteUnifiedUnitSpecialActions();
    std::int64_t & ensureTurnWorkPool(bool * freshlySeededOut = nullptr);
    Coordinator::DamageOracle & sharedAverageOracle();
    Coordinator::DamageOracle & sharedLuckOracle();
    void invalidateActionCaches();
    void recordEndOfTurnFriendlies();
    struct StealthUpdateWorkspace;
    void collectStealthSnapshotUnits(StealthUpdateWorkspace & ws);
    void propagateHiddenStealthMemories(StealthUpdateWorkspace & ws);
    void inferOwnTurnAmbushMemories(StealthUpdateWorkspace & ws);
    void inferThirdPartyFfaAmbushMemories(StealthUpdateWorkspace & ws);
    void updateStealthMemory(const Coordinator::BattlefieldKnowledge & knowledge);
    std::vector<Coordinator::RememberedStealthEnemy> rememberedStealthEnemies() const;

    static constexpr qint32 SYNTHETIC_STEALTH_UNIT_ID_START = -1000;
    struct PreviousFriendlyUnitSnapshot
    {
        qint32 engineUnitId{Coordinator::NO_UNIT};
        QString unitId;
        Coordinator::TilePoint tile{Coordinator::INVALID_TILE};
        qint32 hpRounded{0};
        bool lowFuel{false};
    };
    struct PreviousEnemyUnitSnapshot
    {
        qint32 engineUnitId{Coordinator::NO_UNIT};
        QString unitId;
        qint32 ownerId{Coordinator::NO_OWNER};
        Coordinator::TilePoint tile{Coordinator::INVALID_TILE};
        qint32 hpRounded{0};
        qint32 movementPoints{0};
        bool lowFuel{false};
    };
    struct StealthMemoryEntry
    {
        qint32 engineUnitId{Coordinator::NO_UNIT};
        QString unitId;
        qint32 ownerId{Coordinator::NO_OWNER};
        Coordinator::TilePoint lastSeenTile{Coordinator::INVALID_TILE};
        qint32 lastSeenDay{0};
        qint32 lastSeenHp{Coordinator::UNIT_HP_STEPS};
        qint32 lastSeenFuel{0};
        qint32 movementPoints{0};
        qint32 unitType{0};
        bool ignoresCollision{false};
        Coordinator::MilliFunds cost{0};
        qint32 stealthDailyFuel{DEFAULT_STEALTH_DAILY_FUEL};
        std::vector<Coordinator::TilePoint> beliefTiles;
    };
    std::map<qint32, StealthMemoryEntry> m_stealthMemory;
    std::set<qint32> m_visibleEnemyUnitIdsAtPlanStart;
    std::vector<PreviousFriendlyUnitSnapshot> m_prevEndOfTurnFriendlies;
    std::vector<PreviousEnemyUnitSnapshot> m_prevEndOfTurnVisibleEnemies;
    qint32 m_prevEndOfTurnDay{-1};
    qint32 m_nextSyntheticStealthId{SYNTHETIC_STEALTH_UNIT_ID_START};

    Coordinator::BattlefieldKnowledge m_dayStartKnowledge;
    mutable Coordinator::MobilityFieldCache m_mobilityFields;
    std::optional<Coordinator::DamageOracle> m_sharedAverageOracle;
    std::optional<Coordinator::DamageOracle> m_sharedLuckOracle;
    Coordinator::EnemyProdRolloutCache m_enemyProdCache;
    Coordinator::AttackOpportunityField m_attackOpportunities;
    std::vector<Coordinator::PropertyFacts> m_properties;
    Coordinator::PropertyStockField m_propertyStock;
    Coordinator::AssignmentResult m_assignment;
    std::size_t m_executionCursor{0};
    enum class TurnPlanState : std::uint8_t { Unbuilt, UnifiedReady };
    TurnPlanState m_teamSelection{TurnPlanState::Unbuilt};
    struct ExpectedFireResult
    {
        qint32 shooter, target;
        double shooterHp, targetHp;
    };
    struct ExpectedTerrainFire
    {
        Coordinator::TilePoint tile{Coordinator::INVALID_TILE};
        qint32 shooter{Coordinator::NO_UNIT};
    };
    std::map<qint32,ExpectedFireResult> m_expectedFireResults;
    std::optional<qint32> m_pendingExpectedFire;
    std::optional<ExpectedTerrainFire> m_pendingTerrainFire;
    bool m_pendingUnload{false};
    qint32 m_factLayersDay{UNBUILT_DAY};
    qint32 m_planDay{UNBUILT_DAY};
    qint32 m_turnWorkDay{UNBUILT_DAY};
    std::int64_t m_turnWorkRemaining{0};
    qint32 m_turnLuckDay{UNBUILT_DAY};
    quint32 m_turnLuckNonce{0};
    bool m_directUnifiedTurnActive{false};
    bool m_planHasOmniscientPostKill{false};
    qint32 m_coPowerDay{UNBUILT_DAY};
    qint32 m_coBoardCheckedDay{UNBUILT_DAY};
    qint32 m_unifiedProductionDay{UNBUILT_DAY};
    qint32 m_unifiedProductionFunds{0};
    std::vector<Coordinator::TilePoint> m_unifiedOpenSites;
    std::vector<Coordinator::ProductionBuildOrder> m_unifiedBuildQueue;
    std::size_t m_unifiedBuildCursor{0};
    std::unique_ptr<Coordinator::DecisionTrace> m_decisionTrace;
    std::uint64_t m_planSequence{0};
    std::int64_t m_factLayersNanos{0};
    std::int64_t m_propertyStockBuildNanos{0};
    std::int64_t m_coPowerCheckNanos{0};
    bool m_coachQuietMode{false};
    Coordinator::UnifiedTeamScore m_lastCoachBaselineScore;
    Coordinator::UnifiedTeamScore m_lastCoachSelectedScore;
};

#endif // COORDINATEDAI_H
