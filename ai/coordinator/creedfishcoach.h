#pragma once

#ifdef COW_CREEDFISH_COACH

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "3rd_party/oxygine-framework/oxygine/actor/Actor.h"
#include "3rd_party/oxygine-framework/oxygine/actor/Box9Sprite.h"
#include "3rd_party/oxygine-framework/oxygine/actor/TextField.h"
#include "ai/coordinatedai.h"
#include "ai/coordinator/creedfishcoachdiag.h"
#include "game/gameaction.h"

class GameMap;
class GameMenue;
class Player;

namespace Coordinator
{
    class CreedfishCoach final
    {
    public:
        enum class OverlayMode : std::uint8_t
        {
            Full = 0,
            TopAndFactories = 1,
            Hidden = 2,
        };

        explicit CreedfishCoach(GameMenue* pMenu, GameMap* pMap);
        ~CreedfishCoach();

        void onPreAction(const spGameAction & pAction);
        void onPostAction();
        void onVictory(qint32 winningTeam);
        void cycleOverlayMode();
        bool stepExecuteNext();
        void detachVisuals();

    private:
        using BoardLedger = CoachBoardLedger;

        struct TrajectorySample
        {
            qint32 tau{0};
            qint32 sampleDay{0};
            MilliFunds realizedHardLedgerDelta{0};
            MilliFunds markToMarketQ{0};
        };

        struct OpenHorizonAnchor
        {
            qint32 anchorDay{0};
            qint32 playerId{NO_OWNER};
            qint32 horizonTurns{0};
            bool hadHumanOverride{false};
            qint32 humanOverrideCount{0};
            QString overrideSummary;
            MilliFunds startLedgerE{0};
            MilliFunds expectedGainCf{0};
            MilliFunds expectedGainHuman{0};
            std::vector<TrajectorySample> trajectorySamples;
            FrontClusterPartition frontClusters;
            std::vector<FrontCaptureScheduleEntry> cfFrontEta;
            std::vector<FrontCaptureScheduleEntry> humanFrontEta;
            std::map<std::pair<qint32, qint32>, qint32> realizedPropertyCapturedDay;
            std::map<qint32, qint32> realizedFrontControlledDay;
        };

        struct PendingHumanAction
        {
            qint32 day{0};
            qint32 playerId{NO_OWNER};
            QString actionId;
            TilePoint origin{INVALID_TILE};
            TilePoint dest{INVALID_TILE};
            qint32 actorUnitId{NO_UNIT};
            QString actorUnitType;
            bool wasStepExecuted{false};
            bool matchedRecommendation{false};
            BoardLedger beforeLedger;
            CoordinatedAi::CoachPlanSnapshot prePlan;
            FrontClusterPartition frontClusters;
            FootprintDiagnostics cfRoleFootprint;
            FootprintDiagnostics humanRoleFootprint;
            std::vector<FrontCaptureScheduleEntry> cfFrontEta;
            TeamPhaseSummary cfTeamPhaseSummary;
            QJsonArray coPowerStatus;
        };

        struct PendingHindsight
        {
            qint32 day{0};
            qint32 playerId{NO_OWNER};
            qint32 humanOverrideCount{0};
            BoardLedger endOfTurnLedger;
            CoordinatedAi::CoachScoreSummary endOfTurnForecast;
            MilliFunds endOfTurnProdValue{0};
        };

        bool isAllowed() const;
        bool isCurrentHumanTurn() const;
        CoordinatedAi* advisorFor(qint32 playerId);
        BoardLedger captureBoardLedger(Player* pPlayer) const;
        bool matchesCurrentPlan(const PendingHumanAction & act,
                                const QString & builtUnitIdAfter,
                                TilePoint firedTargetAfter) const;
        void emitCorrectionRecord(const PendingHumanAction & pending,
                                  const BoardLedger & afterLedger,
                                  const QString & builtUnitIdAfter,
                                  TilePoint firedTargetAfter,
                                  const CoordinatedAi::CoachPlanSnapshot * pPostPlan);
        void maybeEmitHindsightRecord(Player* pPlayer,
                                      const BoardLedger & curLedger,
                                      const CoordinatedAi::CoachPlanSnapshot & curPlan);
        void recordTurnStartSnapshot(Player* pPlayer, qint32 day,
                                     const BoardLedger & ledger,
                                     const CoordinatedAi::CoachPlanSnapshot & plan);
        void pushOpenHorizonAnchor(Player* pPlayer, qint32 day, qint32 horizonTurns,
                                   qint32 capturePointsLimit,
                                   const BoardLedger & endLedger,
                                   const CoordinatedAi::CoachScoreSummary & endForecast);
        void updateAnchorRealizedFrontProgress(OpenHorizonAnchor & anchor, Player* pPlayer,
                                               qint32 currentDay, const BoardLedger & curLedger) const;
        void advanceOpenHorizonAnchors(Player* pPlayer,
                                       const BoardLedger & curLedger,
                                       const CoordinatedAi::CoachPlanSnapshot & curPlan);
        void emitHorizonMaturityRecord(const OpenHorizonAnchor & anchor,
                                       bool settledByVictory,
                                       qint32 winningTeam,
                                       qint32 elapsedTurns,
                                       MilliFunds finalHardLedgerDelta);
        void ensureOverlayRoot();
        void ensureHud();
        void clearOverlay();
        void rebuildVisuals();
        void updateHudText();
        void appendCoachJsonl(const QJsonObject & record) const;
        static QJsonObject scoreToJson(const CoordinatedAi::CoachScoreSummary & s);
        static QJsonObject orderToJson(const CoordinatedAi::CoachOrder & ord);
        static QJsonObject prodPlanToJson(const CoordinatedAi::CoachPlanSnapshot & snap);

        GameMenue* m_pMenu{nullptr};
        GameMap* m_pMap{nullptr};
        OverlayMode m_overlayMode{OverlayMode::Full};
        bool m_stepExecuting{false};
        std::map<qint32, spCoordinatedAi> m_advisors;
        std::map<qint32, PendingHindsight> m_pendingHindsight;
        std::map<qint32, qint32> m_turnOverrideCount;
        std::map<qint32, QString> m_turnOverrideSummary;
        std::map<qint32, qint32> m_turnStartDay;
        std::map<qint32, MilliFunds> m_turnStartLedgerE;
        std::map<qint32, MilliFunds> m_turnStartCfExpectedGain;
        std::map<qint32, FrontClusterPartition> m_turnStartFrontClusters;
        std::map<qint32, std::vector<FrontCaptureScheduleEntry>> m_turnStartCfFrontEta;
        std::map<qint32, std::vector<OpenHorizonAnchor>> m_openHorizonAnchors;
        std::optional<PendingHumanAction> m_pendingAction;
        CoordinatedAi::CoachPlanSnapshot m_currentPlan;
        oxygine::spActor m_pCoachOverlay;
        oxygine::spBox9Sprite m_pHudBox;
        oxygine::spTextField m_pHudText;
    };
}

#endif
