#ifdef COW_CREEDFISH_COACH

#include "ai/coordinator/creedfishcoach.h"

#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPointer>
#include <QScopeGuard>
#include <QTimer>
#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_set>

#include "3rd_party/oxygine-framework/oxygine/actor/ColorRectSprite.h"
#include "3rd_party/oxygine-framework/oxygine/actor/Sprite.h"
#include "3rd_party/oxygine-framework/oxygine/actor/Stage.h"
#include "ai/coordinator/bundlevaluation.h"
#include "ai/coordinator/damageoracle.h"
#include "ai/coordinator/decisiontrace.h"
#include "ai/coreai.h"
#include "coreengine/mainapp.h"
#include "coreengine/settings.h"
#include "game/building.h"
#include "game/gamemap.h"
#include "game/gamerules.h"
#include "game/player.h"
#include "game/terrain.h"
#include "game/unit.h"
#include "game/unitpathfindingsystem.h"
#include "gameinput/humanplayerinput.h"
#include "menue/gamemenue.h"
#include "resource_management/fontmanager.h"
#include "resource_management/gamemanager.h"
#include "resource_management/objectmanager.h"

namespace Coordinator
{
    namespace
    {
        static constexpr std::uint8_t COACH_BUILD_GHOST_ALPHA = 215;
        static constexpr std::uint8_t COACH_MOVE_GHOST_ALPHA = 120;
        static constexpr std::uint8_t COACH_ARROW_ALPHA = 140;
        static constexpr std::uint8_t COACH_MARK_ALPHA = 140;
        static constexpr std::uint8_t COACH_BADGE_BG_ALPHA = 195;
        static constexpr std::uint8_t COACH_HUD_ALPHA = 220;
        static constexpr std::uint8_t COACH_FULL_CHANNEL = 255;
        static constexpr std::uint8_t COACH_LOW_CHANNEL = 48;
        static constexpr std::uint8_t COACH_MID_CHANNEL = 128;
        static constexpr std::uint8_t COACH_HIGH_CHANNEL = 220;
        static constexpr std::uint8_t COACH_SAVE_R = 245;
        static constexpr std::uint8_t COACH_SAVE_G = 196;
        static constexpr std::uint8_t COACH_SAVE_B = 48;
        static constexpr std::uint8_t COACH_DARK_BG = 18;
        static constexpr float COACH_HUD_X = 240.0f;
        static constexpr float COACH_HUD_Y = 8.0f;
        static constexpr float COACH_HUD_WIDTH = 640.0f;
        static constexpr float COACH_HUD_HEIGHT = 90.0f;
        static constexpr float COACH_HUD_PILL_HEIGHT = 34.0f;
        static constexpr int COACH_OFF_BANNER_MS = 2500;
        static constexpr float COACH_HUD_PAD_X = 10.0f;
        static constexpr float COACH_HUD_PAD_Y = 6.0f;
        static constexpr float COACH_BADGE_W = 24.0f;
        static constexpr float COACH_BADGE_H = 16.0f;
        static constexpr float COACH_TAG_W = 40.0f;
        static constexpr float COACH_TAG_H = 16.0f;
        static constexpr float COACH_BADGE_OFFSET = 2.0f;
        static constexpr qint32 COACH_OVERLAY_PRIORITY = 50;
        static constexpr qint32 COACH_HUD_PRIORITY = 900;
        static constexpr double COACH_MILLI_PER_K = 1'000'000.0;
        static constexpr double COACH_HP_EPS = 0.01;
        static constexpr double COACH_HUD_MIN_MARGIN = 40.0;
        static constexpr double COACH_FONT_SCALE_SMALL = 0.75;

        QString formatDollarK(MilliFunds mf)
        {
            const double k = static_cast<double>(mf) / COACH_MILLI_PER_K;
            return QStringLiteral("%1$%2k").arg(k >= 0.0 ? QStringLiteral("+") : QStringLiteral("")).arg(k, 0, 'f', 1);
        }

        const char* terminalClassLabel(TerminalClass tc)
        {
            switch (tc)
            {
                case TerminalClass::ForcedWin:
                    return "WIN";
                case TerminalClass::ForcedLoss:
                    return "LOSS";
                case TerminalClass::Unresolved:
                    break;
            }
            return "OPEN";
        }

        struct ActionDisplayDescriptor
        {
            QString actionId;
            QLatin1StringView tag;
            QColor tint;
        };

        const ActionDisplayDescriptor * findActionDisplay(const QString & actionId)
        {
            static const ActionDisplayDescriptor kActionDisplays[] = {
                {CoreAI::ACTION_FIRE, QLatin1StringView("FIRE"),
                 QColor(COACH_FULL_CHANNEL, COACH_LOW_CHANNEL, COACH_LOW_CHANNEL, COACH_MARK_ALPHA)},
                {CoreAI::ACTION_CAPTURE, QLatin1StringView("CAP"),
                 QColor(COACH_LOW_CHANNEL, COACH_HIGH_CHANNEL, COACH_MID_CHANNEL, COACH_MARK_ALPHA)},
                {CoreAI::ACTION_LOAD, QLatin1StringView("LOAD"),
                 QColor(COACH_LOW_CHANNEL, COACH_HIGH_CHANNEL, COACH_FULL_CHANNEL, COACH_MARK_ALPHA)},
                {CoreAI::ACTION_UNLOAD, QLatin1StringView("DROP"),
                 QColor(COACH_LOW_CHANNEL, COACH_HIGH_CHANNEL, COACH_FULL_CHANNEL, COACH_MARK_ALPHA)},
                {CoreAI::ACTION_JOIN, QLatin1StringView("JOIN"),
                 QColor(COACH_SAVE_R, COACH_SAVE_G, COACH_SAVE_B, COACH_MARK_ALPHA)},
            };
            for (const auto & desc : kActionDisplays)
            {
                if (actionId == desc.actionId)
                    return &desc;
            }
            return nullptr;
        }

        QString shortActionTag(const QString & actionId)
        {
            const ActionDisplayDescriptor * desc = findActionDisplay(actionId);
            return desc != nullptr ? QString(desc->tag) : QString();
        }

        QColor actionTintColor(const QString & actionId)
        {
            const ActionDisplayDescriptor * desc = findActionDisplay(actionId);
            if (desc != nullptr)
                return desc->tint;
            return QColor(COACH_SAVE_R, COACH_SAVE_G, COACH_SAVE_B, COACH_MARK_ALPHA);
        }

        void addBadgeToLayer(const oxygine::spActor & parent, float x, float y, float w, float h,
                             const QString & text, const QColor & bgColor, const QColor & textColor)
        {
            oxygine::spColorRectSprite bg = MemoryManagement::create<oxygine::ColorRectSprite>();
            bg->setSize(w, h);
            bg->setPosition(x, y);
            bg->setColor(bgColor);
            bg->setEnabled(false);
            parent->addChild(bg);

            oxygine::spTextField label = MemoryManagement::create<oxygine::TextField>();
            oxygine::TextStyle style = oxygine::TextStyle(FontManager::getMainFont16());
            style.hAlign = oxygine::TextStyle::HALIGN_MIDDLE;
            style.multiline = false;
            style.color = textColor;
            label->setStyle(style);
            label->setScale(static_cast<float>(COACH_FONT_SCALE_SMALL));
            label->setSize(w / static_cast<float>(COACH_FONT_SCALE_SMALL),
                           h / static_cast<float>(COACH_FONT_SCALE_SMALL));
            label->setPosition(x, y);
            label->setHtmlText(text);
            label->setEnabled(false);
            parent->addChild(label);
        }

        void addTranslucentArrow(const oxygine::spActor & parent, const std::vector<TilePoint> & path)
        {
            if (path.size() < 2)
                return;
            // PlannedAction::path runs origin -> dest; HumanPlayerInput::createArrow expects dest -> origin.
            std::vector<QPoint> rev;
            rev.reserve(path.size());
            for (auto it = path.rbegin(); it != path.rend(); ++it)
                rev.emplace_back(it->x, it->y);

            GameManager* pGameManager = GameManager::getInstance();
            oxygine::ResAnim* pAnim = pGameManager != nullptr ? pGameManager->getResAnim("arrow+unit") : nullptr;
            if (pAnim == nullptr)
                return;
            const qint32 imgSize = GameMap::getImageSize();
            for (std::size_t i = 0; i + 1 < rev.size(); ++i)
            {
                oxygine::spSprite pSprite = MemoryManagement::create<oxygine::Sprite>();
                pSprite->setResAnim(pAnim);
                pSprite->setAlpha(COACH_ARROW_ALPHA);
                pSprite->setEnabled(false);
                pSprite->setScale(static_cast<float>(imgSize) / static_cast<float>(pAnim->getWidth()));
                pSprite->setPosition(
                    rev[i].x() * imgSize - (pSprite->getScaledWidth() - imgSize) / 2.0f,
                    rev[i].y() * imgSize - (pSprite->getScaledHeight() - imgSize));
                if (i > 0)
                {
                    if ((rev[i].x() < rev[i + 1].x() && rev[i].x() > rev[i - 1].x()) ||
                        (rev[i].x() < rev[i - 1].x() && rev[i].x() > rev[i + 1].x()))
                        pSprite->setColumn(static_cast<qint32>(HumanPlayerInput::Arrows::LeftRight));
                    else if ((rev[i].y() < rev[i + 1].y() && rev[i].y() > rev[i - 1].y()) ||
                             (rev[i].y() < rev[i - 1].y() && rev[i].y() > rev[i + 1].y()))
                        pSprite->setColumn(static_cast<qint32>(HumanPlayerInput::Arrows::UpDown));
                    else if ((rev[i].y() < rev[i + 1].y() && rev[i].x() < rev[i - 1].x()) ||
                             (rev[i].y() < rev[i - 1].y() && rev[i].x() < rev[i + 1].x()))
                        pSprite->setColumn(static_cast<qint32>(HumanPlayerInput::Arrows::DownRight));
                    else if ((rev[i].y() < rev[i + 1].y() && rev[i].x() > rev[i - 1].x()) ||
                             (rev[i].y() < rev[i - 1].y() && rev[i].x() > rev[i + 1].x()))
                        pSprite->setColumn(static_cast<qint32>(HumanPlayerInput::Arrows::DownLeft));
                    else if ((rev[i].y() > rev[i + 1].y() && rev[i].x() < rev[i - 1].x()) ||
                             (rev[i].y() > rev[i - 1].y() && rev[i].x() < rev[i + 1].x()))
                        pSprite->setColumn(static_cast<qint32>(HumanPlayerInput::Arrows::UpRight));
                    else
                        pSprite->setColumn(static_cast<qint32>(HumanPlayerInput::Arrows::UpLeft));
                }
                else
                {
                    if (rev[i].x() < rev[i + 1].x())
                        pSprite->setColumn(static_cast<qint32>(HumanPlayerInput::Arrows::Left));
                    else if (rev[i].x() > rev[i + 1].x())
                        pSprite->setColumn(static_cast<qint32>(HumanPlayerInput::Arrows::Right));
                    else if (rev[i].y() < rev[i + 1].y())
                        pSprite->setColumn(static_cast<qint32>(HumanPlayerInput::Arrows::Up));
                    else
                        pSprite->setColumn(static_cast<qint32>(HumanPlayerInput::Arrows::Down));
                }
                parent->addChild(pSprite);
            }
        }
        bool hasRemainingUnitMoves(const CoordinatedAi::CoachPlanSnapshot & snap)
        {
            return std::ranges::any_of(snap.orders, [](const CoordinatedAi::CoachOrder & o) {
                return !o.isNoOpWait;
            });
        }

        bool tryRebindPlannedOrderToUnit(
            GameMap* pMap, Player* pPlayer, CoordinatedAi* pAdvisor, GameMenue* pMenu,
            Unit* pNewUnit, const PlannedAction & origPlanned, PlannedAction & outRebound)
        {
            if (pMap == nullptr || pPlayer == nullptr || pAdvisor == nullptr || pMenu == nullptr ||
                pNewUnit == nullptr || pNewUnit->getHasMoved() || pNewUnit->getCapturePoints() > 0 ||
                pNewUnit->getLoadedUnitCount() > 0 ||
                !origPlanned.unloadSteps.empty() || origPlanned.cargoSlot >= 0 ||
                origPlanned.actionId == QLatin1String(CoreAI::ACTION_LOAD) ||
                origPlanned.actionId == QLatin1String(CoreAI::ACTION_JOIN))
                return false;
            const GameRules* pRules = pMap->getGameRules();
            if (pRules != nullptr && pRules->getFogMode() != GameEnums::Fog_Off)
                return false;
            UnitPathFindingSystem pfs(pMap, pNewUnit, pPlayer);
            pfs.explore();
            if (!pfs.isReachable(origPlanned.destination.x, origPlanned.destination.y))
                return false;
            const std::vector<QPoint> rawPath = pfs.getPathFast(origPlanned.destination.x, origPlanned.destination.y);
            if (rawPath.empty())
                return false;
            outRebound = origPlanned;
            outRebound.unitId = pNewUnit->getUniqueID();
            outRebound.path.clear();
            outRebound.path.reserve(rawPath.size());
            for (std::size_t i = rawPath.size(); i > 0; --i)
                outRebound.path.push_back({rawPath[i - 1].x(), rawPath[i - 1].y()});
            if (pNewUnit->getMaxFuel() > 0 && pfs.getCosts(rawPath) > pNewUnit->getFuel())
                return false;
            return pAdvisor->buildCoachActionForOrder(pMenu, pPlayer, outRebound).get() != nullptr;
        }

        MilliFunds fowVisibilityCapitalDelta(GameMap* pMap, Player* pPlayer,
                                             const CoachBoardLedger & before,
                                             const CoachBoardLedger & after)
        {
            if (pMap == nullptr || pPlayer == nullptr)
                return 0;
            std::unordered_set<qint32> seenBefore;
            seenBefore.reserve(before.units.size());
            for (const auto & u : before.units)
                seenBefore.insert(u.uniqueId);
            std::unordered_set<qint32> seenAfter;
            seenAfter.reserve(after.units.size());
            for (const auto & u : after.units)
                seenAfter.insert(u.uniqueId);

            MilliFunds delta = 0;
            for (const auto & u : after.units)
            {
                if (seenBefore.contains(u.uniqueId))
                    continue;
                Player* pOwner = pMap->getPlayer(u.ownerId);
                if (pOwner != nullptr && pPlayer->isEnemy(pOwner))
                    delta += DEFAULT_CAPITAL_POLICY.bookValue(u.cost, u.hpSteps);
            }
            for (const auto & u : before.units)
            {
                if (seenAfter.contains(u.uniqueId))
                    continue;
                Player* pOwner = pMap->getPlayer(u.ownerId);
                if (pOwner == nullptr || !pPlayer->isEnemy(pOwner))
                    continue;
                Unit* pLive = pMap->getUnit(u.uniqueId);
                if (pLive != nullptr && pLive->getHpRounded() > 0)
                    delta -= DEFAULT_CAPITAL_POLICY.bookValue(u.cost, u.hpSteps);
            }
            return delta;
        }

        MilliFunds computeSideNetIncomeMilli(GameMap* pMap, Player* pPlayer, bool rivalEconomyHidden)
        {
            if (pMap == nullptr || pPlayer == nullptr)
                return 0;
            MilliFunds total = 0;
            for (qint32 pi = 0; pi < pMap->getPlayerCount(); ++pi)
            {
                Player* pOther = pMap->getPlayer(pi);
                if (pOther == nullptr || pOther->getIsDefeated())
                    continue;
                if (pOther == pPlayer || pPlayer->isAlly(pOther))
                    total += toMilliFunds(pOther->calcIncome());
                else if (!rivalEconomyHidden && pPlayer->isEnemy(pOther))
                    total -= toMilliFunds(pOther->calcIncome());
            }
            return total;
        }
    }

    CreedfishCoach::CreedfishCoach(GameMenue* pMenu, GameMap* pMap)
        : m_pMenu(pMenu),
          m_pMap(pMap)
    {
    }

    CreedfishCoach::~CreedfishCoach()
    {
        m_aliveFlag.reset();
        detachVisuals();
    }

    CreedfishCoach::SeatCoachMode CreedfishCoach::seatModeFor(qint32 playerId) const
    {
        const auto it = m_seatModes.find(playerId);
        return it != m_seatModes.end() ? it->second : SeatCoachMode::SeatOff;
    }

    bool CreedfishCoach::isAllowed() const
    {
        return m_pMenu != nullptr &&
               m_pMap != nullptr &&
               m_pMenu->getNetworkInterface() == nullptr &&
               !m_pMenu->getIsReplay() &&
               !Settings::getInstance()->getAiSlave();
    }

    bool CreedfishCoach::isCurrentHumanTurn() const
    {
        if (!isAllowed())
            return false;
        Player* pCur = m_pMap->getCurrentPlayer();
        if (pCur == nullptr || pCur->getIsDefeated())
            return false;
        BaseGameInputIF* pInput = pCur->getBaseGameInput();
        return pInput != nullptr && pInput->getAiType() == GameEnums::AiTypes_Human;
    }

    CoordinatedAi* CreedfishCoach::advisorFor(qint32 playerId)
    {
        auto it = m_advisors.find(playerId);
        if (it == m_advisors.end() || it->second.get() == nullptr)
        {
            spCoordinatedAi pAi = MemoryManagement::create<CoordinatedAi>(m_pMap);
            it = m_advisors.insert_or_assign(playerId, std::move(pAi)).first;
        }
        return it->second.get();
    }

    namespace
    {
        void appendUnitAndCargoToLedger(CoachBoardLedger & ledger,
                                        Player* pPlayer,
                                        bool rivalEconomyHidden,
                                        Unit* pUnit,
                                        TilePoint hostTile,
                                        bool inTransport,
                                        qint32 carrierId)
        {
            if (pUnit == nullptr || pUnit->getHpRounded() <= 0)
                return;
            const qint32 ownerId = pUnit->getOwner() != nullptr ? pUnit->getOwner()->getPlayerID() : NO_OWNER;
            const MilliFunds cost = toMilliFunds(std::max<qint32>(0, pUnit->getUnitCosts()));
            const qint32 hpSteps = std::clamp<qint32>(pUnit->getHpRounded(), 0, UNIT_HP_STEPS);
            const double hp = std::max(0.0, static_cast<double>(pUnit->getHp()));
            const MilliFunds cap = DEFAULT_CAPITAL_POLICY.bookValue(cost, hpSteps);
            ledger.units.push_back({
                pUnit->getUniqueID(), ownerId, pUnit->getUnitID(), hostTile, hp, hpSteps, cost,
                inTransport, carrierId
            });
            const bool isOwnSide = pUnit->getOwner() != nullptr &&
                (ownerId == ledger.playerId || pPlayer->isAlly(pUnit->getOwner()));
            const bool isEnemySide = pUnit->getOwner() != nullptr && pPlayer->isEnemy(pUnit->getOwner());
            if (isOwnSide)
            {
                ledger.ownUnitCapital += cap;
                ++ledger.ownUnitCount;
            }
            else if (isEnemySide)
            {
                ledger.enemyUnitCapital += cap;
                ++ledger.enemyUnitCount;
            }
            if (isOwnSide || !rivalEconomyHidden)
            {
                const qint32 loadedCount = pUnit->getLoadedUnitCount();
                for (qint32 ci = 0; ci < loadedCount; ++ci)
                {
                    appendUnitAndCargoToLedger(ledger, pPlayer, rivalEconomyHidden, pUnit->getLoadedUnit(ci),
                                               hostTile, true, pUnit->getUniqueID());
                }
            }
        }
    }

    CreedfishCoach::BoardLedger CreedfishCoach::captureBoardLedger(Player* pPlayer) const
    {
        BoardLedger ledger;
        if (m_pMap == nullptr || pPlayer == nullptr)
            return ledger;
        ledger.day = m_pMap->getCurrentDay();
        ledger.playerId = pPlayer->getPlayerID();
        ledger.funds = pPlayer->getFunds();
        // Match unifiedproductionlive.cpp fog visibility gate so rival wallet never leaks under Fog of War.
        const GameRules * pLiveRules = m_pMap->getGameRules();
        const bool rivalEconomyHidden = pLiveRules != nullptr &&
            pLiveRules->getFogMode() != GameEnums::Fog_Off &&
            pLiveRules->getFogMode() != GameEnums::Fog_OfMist;
        ledger.rivalEconomyHidden = rivalEconomyHidden;
        for (qint32 pi = 0; pi < m_pMap->getPlayerCount(); ++pi)
        {
            Player* pOther = m_pMap->getPlayer(pi);
            if (pOther == nullptr || pOther->getIsDefeated())
                continue;
            if (pOther == pPlayer || pPlayer->isAlly(pOther))
                ledger.ownFundsMilli += toMilliFunds(std::max<qint32>(0, pOther->getFunds()));
            else if (!rivalEconomyHidden && pPlayer->isEnemy(pOther))
                ledger.enemyFundsMilli += toMilliFunds(std::max<qint32>(0, pOther->getFunds()));
        }

        const qint32 w = m_pMap->getMapWidth();
        const qint32 h = m_pMap->getMapHeight();
        for (qint32 y = 0; y < h; ++y)
        {
            for (qint32 x = 0; x < w; ++x)
            {
                Terrain* pTerrain = m_pMap->getTerrain(x, y);
                if (pTerrain == nullptr)
                    continue;
                if (Unit* pUnit = pTerrain->getUnit(); pUnit != nullptr && !pUnit->isStealthed(pPlayer))
                {
                    appendUnitAndCargoToLedger(ledger, pPlayer, rivalEconomyHidden, pUnit, {x, y}, false, NO_UNIT);
                }
                if (Building* pBuilding = pTerrain->getBuilding();
                    pBuilding != nullptr && pBuilding->getX() == x && pBuilding->getY() == y &&
                    pPlayer->getFieldVisibleType(x, y) != GameEnums::VisionType_Shrouded)
                {
                    const qint32 ownerId = pBuilding->getOwner() != nullptr ? pBuilding->getOwner()->getPlayerID() : NO_OWNER;
                    Unit* pOccupant = pTerrain->getUnit();
                    const qint32 capPts = (pOccupant != nullptr && !pOccupant->isStealthed(pPlayer))
                        ? pOccupant->getCapturePoints() : 0;
                    ledger.buildings.push_back({
                        {x, y}, ownerId, capPts,
                        pBuilding->isProductionBuilding(), pBuilding->isHq(),
                        isStrategicBuilding(pBuilding), pBuilding->getBuildingID()
                    });
                    if (pBuilding->getOwner() != nullptr && (ownerId == ledger.playerId || pPlayer->isAlly(pBuilding->getOwner())))
                        ++ledger.ownPropertyCount;
                    else if (pBuilding->getOwner() != nullptr && pPlayer->isEnemy(pBuilding->getOwner()))
                        ++ledger.enemyPropertyCount;
                }
            }
        }
        ledger.netVisibleUnitCapital = ledger.ownUnitCapital - ledger.enemyUnitCapital;
        ledger.netBalanceSheetE = (ledger.ownFundsMilli + ledger.ownUnitCapital) -
            (ledger.enemyFundsMilli + ledger.enemyUnitCapital);
        return ledger;
    }

        const char* CreedfishCoach::seatModeLabel(SeatCoachMode mode)
        {
            switch (mode)
            {
                case SeatCoachMode::Full:
                    return "FULL";
                case SeatCoachMode::TopAndFactories:
                    return "TOP+FAC";
                case SeatCoachMode::BlindLog:
                    return "BLIND LOG";
                case SeatCoachMode::SeatOff:
                    return "SEAT OFF";
            }
            return "SEAT OFF";
        }

    void CreedfishCoach::onPreAction(const spGameAction & pAction)
    {
        m_pendingAction.reset();
        if (!isCurrentHumanTurn() || pAction.get() == nullptr)
        {
            m_stepExecuting = false;
            return;
        }
        Player* pCur = m_pMap->getCurrentPlayer();
        const SeatCoachMode curMode = pCur != nullptr ? seatModeFor(pCur->getPlayerID()) : SeatCoachMode::SeatOff;
        if (pCur == nullptr || curMode == SeatCoachMode::SeatOff)
        {
            if (m_pHudBox.get() != nullptr)
                m_pHudBox->setVisible(false);
            m_stepExecuting = false;
            return;
        }
        const QString actionId = pAction->getActionID();
        if (actionId.isEmpty() || actionId == QStringLiteral("ACTION_OPTIONS"))
        {
            m_stepExecuting = false;
            return;
        }

        PendingHumanAction pending;
        pending.day = m_pMap->getCurrentDay();
        pending.playerId = pCur->getPlayerID();
        pending.actionId = actionId;
        const QPoint targetPt = pAction->getTarget();
        pending.origin = {targetPt.x(), targetPt.y()};
        const QVector<QPoint> movePath = pAction->getMovePath();
        if (!movePath.isEmpty())
            pending.dest = {movePath.first().x(), movePath.first().y()};
        else
            pending.dest = pending.origin;
        if (Unit* pTargetUnit = pAction->getTargetUnit(); pTargetUnit != nullptr)
        {
            pending.actorUnitId = pTargetUnit->getUniqueID();
            pending.actorUnitType = pTargetUnit->getUnitID();
        }
        pending.wasStepExecuted = m_stepExecuting;
        m_stepExecuting = false;
        pending.beforeLedger = captureBoardLedger(pCur);
        if (actionId == CoreAI::ACTION_BUILD_UNITS && m_currentPlan.valid && !m_currentPlan.productionValid &&
            m_currentPlan.day == pending.day && m_currentPlan.playerId == pending.playerId)
        {
            const auto prodSnap = runCoachSnapshotGuarded(advisorFor(pending.playerId), pCur, true);
            m_currentPlan.productionValid = prodSnap.productionValid;
            m_currentPlan.openProductionSites = prodSnap.openProductionSites;
            m_currentPlan.productionPlan = prodSnap.productionPlan;
            m_currentPlan.nextTurnIncome = prodSnap.nextTurnIncome;
        }
        if (m_currentPlan.valid &&
            m_currentPlan.day == pending.day &&
            m_currentPlan.playerId == pending.playerId)
        {
            pending.prePlan = m_currentPlan;
            const bool isFieldTargetAct =
                pending.actionId == CoreAI::ACTION_FIRE ||
                pending.actionId == CoreAI::ACTION_MISSILE ||
                pending.actionId == CoreAI::ACTION_SUPPORTSINGLE_REPAIR ||
                pending.actionId == CoreAI::ACTION_SUPPORTSINGLE_FREEREPAIR ||
                pending.actionId == CoreAI::ACTION_SUPPORTSINGLE_SUPPLY ||
                pending.actionId == CoreAI::ACTION_EXPLODE;
            if (isFieldTargetAct)
            {
                pAction->startReading();
                const qint32 tx = pAction->readDataInt32();
                const qint32 ty = pAction->readDataInt32();
                pAction->startReading();
                if (m_pMap->onMap(tx, ty))
                    pending.fireOrServiceTarget = {tx, ty};
            }
            else if (pending.actionId == CoreAI::ACTION_UNLOAD)
            {
                Unit* pTrans = pAction->getTargetUnit();
                const qint32 maxSteps = pTrans != nullptr ? std::max<qint32>(0, pTrans->getLoadedUnitCount()) : 0;
                pAction->startReading();
                for (qint32 si = 0; si < maxSteps; ++si)
                {
                    const QString slotStr = pAction->readDataString();
                    bool ok = false;
                    const qint32 slotIdx = slotStr.toInt(&ok);
                    if (!ok || slotIdx < 0)
                        break;
                    const qint32 ux = pAction->readDataInt32();
                    const qint32 uy = pAction->readDataInt32();
                    if (!m_pMap->onMap(ux, uy))
                        break;
                    const qint32 cid = (pTrans != nullptr && slotIdx < pTrans->getLoadedUnitCount() &&
                                        pTrans->getLoadedUnit(slotIdx) != nullptr)
                        ? pTrans->getLoadedUnit(slotIdx)->getUniqueID() : NO_UNIT;
                    pending.unloadSteps.push_back(PlannedUnloadStep{slotIdx, TilePoint{ux, uy}, cid});
                }
                pAction->startReading();
            }

            if (!pending.wasStepExecuted)
            {
                Unit* pTargetUnit = pAction->getTargetUnit();
                if (pending.actionId == CoreAI::ACTION_FIRE && curMode != SeatCoachMode::BlindLog &&
                    pTargetUnit != nullptr && m_currentPlan.turnLuckNonce != 0 &&
                    pending.fireOrServiceTarget != INVALID_TILE)
                {
                    if (Terrain* pDefTerrain = m_pMap->getTerrain(pending.fireOrServiceTarget.x,
                                                                  pending.fireOrServiceTarget.y);
                        pDefTerrain != nullptr && pDefTerrain->getUnit() != nullptr)
                    {
                        const quint32 shotSeed = computePeekedShotSeed(
                            m_currentPlan.turnLuckNonce, pTargetUnit->getUniqueID(),
                            pending.dest, pending.fireOrServiceTarget,
                            pTargetUnit->getHp(), pDefTerrain->getUnit()->getHp());
                        pAction->setSeed(shotSeed);
                    }
                }
                TilePoint cfDest = INVALID_TILE;
                QString cfActionId;
                std::vector<PlannedUnloadStep> cfUnloadSteps;
                bool actionMatchesCf = false;
                if (pTargetUnit != nullptr)
                {
                    for (const auto & ord : m_currentPlan.orders)
                    {
                        if (ord.engineUnitId == pending.actorUnitId || ord.origin == pending.origin)
                        {
                            cfDest = ord.planned.destination;
                            cfActionId = ord.planned.actionId;
                            cfUnloadSteps = ord.planned.unloadSteps;
                            if (cfActionId == CoreAI::ACTION_UNLOAD && cfUnloadSteps.empty() &&
                                ord.planned.target != INVALID_TILE)
                            {
                                cfUnloadSteps.push_back(PlannedUnloadStep{
                                    ord.planned.cargoSlot, ord.planned.target, ord.planned.targetUnitId});
                            }
                            actionMatchesCf = matchesCurrentPlan(pending, QString{});
                            break;
                        }
                    }
                }
                if (!actionMatchesCf)
                {
                    pending.coPowerStatus = coPowerStatusToJson(pCur);
                    pending.frontClusters = buildFrontClusterPartition(m_pMap, pCur, pending.beforeLedger);
                    std::map<qint32, TilePoint> cfPosOverrides;
                    for (const auto & ord : m_currentPlan.orders)
                    {
                        if (ord.engineUnitId != NO_UNIT && ord.planned.destination != INVALID_TILE)
                            cfPosOverrides[ord.engineUnitId] = ord.planned.destination;
                    }
                    pending.cfFrontEta = computeFrontCaptureSchedule(
                        m_pMap, pCur, pending.day, m_currentPlan.capturePointsToCapture,
                        cfPosOverrides, pending.beforeLedger, pending.frontClusters);
                    pending.cfTeamPhaseSummary = computeTeamPhaseSummary(
                        m_pMap, pCur, cfPosOverrides, pending.beforeLedger, pending.frontClusters);
                    if (pTargetUnit != nullptr)
                    {
                        if (cfDest != INVALID_TILE)
                        {
                            pending.cfRoleFootprint = computeFootprintDiagnostics(
                                m_pMap, pCur, pTargetUnit, cfDest, cfActionId,
                                m_currentPlan.capturePointsToCapture, cfUnloadSteps,
                                pending.beforeLedger);
                        }
                        pending.humanRoleFootprint = computeFootprintDiagnostics(
                            m_pMap, pCur, pTargetUnit, pending.dest, pending.actionId,
                            m_currentPlan.capturePointsToCapture, pending.unloadSteps,
                            pending.beforeLedger);
                    }
                }
            }
        }
        m_pendingAction = std::move(pending);
    }

    bool CreedfishCoach::matchesCurrentPlan(const PendingHumanAction & act,
                                            const QString & builtUnitIdAfter) const
    {
        if (act.wasStepExecuted || !act.prePlan.valid)
            return true;
        if (act.actionId == CoreAI::ACTION_BUILD_UNITS)
        {
            if (!act.prePlan.productionValid)
                return false;
            for (const auto & ord : act.prePlan.productionPlan.orders)
            {
                if (ord.tile == act.origin && ord.unitId == builtUnitIdAfter)
                    return true;
            }
            return false;
        }
        if (act.actionId == CoreAI::ACTION_NEXT_PLAYER)
        {
            const bool anyUnitOrder = std::ranges::any_of(act.prePlan.orders, [](const auto & o) {
                return !o.isNoOpWait;
            });
            const bool anyBuildOrder = act.prePlan.productionValid && !act.prePlan.productionPlan.orders.empty();
            return !anyUnitOrder && !anyBuildOrder;
        }
        for (const auto & ord : act.prePlan.orders)
        {
            if (ord.engineUnitId != act.actorUnitId && ord.origin != act.origin)
                continue;
            if (ord.planned.destination != act.dest || ord.planned.actionId != act.actionId)
                return false;
            if (act.actionId == CoreAI::ACTION_FIRE ||
                act.actionId == CoreAI::ACTION_MISSILE ||
                act.actionId == CoreAI::ACTION_SUPPORTSINGLE_REPAIR ||
                act.actionId == CoreAI::ACTION_SUPPORTSINGLE_FREEREPAIR ||
                act.actionId == CoreAI::ACTION_SUPPORTSINGLE_SUPPLY ||
                act.actionId == CoreAI::ACTION_EXPLODE)
            {
                return act.fireOrServiceTarget == INVALID_TILE || ord.planned.target == act.fireOrServiceTarget;
            }
            if (act.actionId == CoreAI::ACTION_UNLOAD && !act.unloadSteps.empty())
            {
                std::vector<PlannedUnloadStep> cfSteps = ord.planned.unloadSteps;
                if (cfSteps.empty() && ord.planned.target != INVALID_TILE)
                {
                    cfSteps.push_back(PlannedUnloadStep{
                        ord.planned.cargoSlot, ord.planned.target, ord.planned.targetUnitId});
                }
                if (cfSteps.size() != act.unloadSteps.size())
                    return false;
                for (const PlannedUnloadStep & step : act.unloadSteps)
                {
                    const bool found = std::ranges::any_of(cfSteps, [&](const PlannedUnloadStep & c) {
                        return c.unloadTile == step.unloadTile && c.cargoSlot == step.cargoSlot;
                    });
                    if (!found)
                        return false;
                }
            }
            return true;
        }
        return false;
    }

    void CreedfishCoach::onPostAction()
    {
        if (m_replanning)
        {
            m_replanPending = true;
            return;
        }
        if (!isAllowed())
        {
            clearOverlay();
            if (m_pHudBox.get() != nullptr)
                m_pHudBox->setVisible(false);
            return;
        }

        const bool humanNow = isCurrentHumanTurn();
        Player* pCur = m_pMap->getCurrentPlayer();

        // Resolve pre-action human move/build/end-turn before replanning.
        std::optional<PendingHumanAction> resolvedPending = std::move(m_pendingAction);
        m_pendingAction.reset();

        if (resolvedPending.has_value())
        {
            Player* pActingPlayer = m_pMap->getPlayer(resolvedPending->playerId);
            const BoardLedger afterLedger = captureBoardLedger(pActingPlayer);
            QString builtUnitIdAfter;
            if (resolvedPending->actionId == CoreAI::ACTION_BUILD_UNITS &&
                m_pMap->onMap(resolvedPending->origin.x, resolvedPending->origin.y))
            {
                if (Unit* pBuilt = m_pMap->getTerrain(resolvedPending->origin.x, resolvedPending->origin.y)->getUnit();
                    pBuilt != nullptr)
                    builtUnitIdAfter = pBuilt->getUnitID();
            }
            TilePoint firedTargetAfter = INVALID_TILE;
            if (resolvedPending->actionId == CoreAI::ACTION_FIRE)
            {
                for (const auto & preU : resolvedPending->beforeLedger.units)
                {
                    if (preU.ownerId == resolvedPending->playerId)
                        continue;
                    double postHp = 0.0;
                    for (const auto & postU : afterLedger.units)
                    {
                        if (postU.uniqueId == preU.uniqueId)
                        {
                            postHp = postU.hp;
                            break;
                        }
                    }
                    if (postHp + COACH_HP_EPS < preU.hp)
                    {
                        firedTargetAfter = preU.tile;
                        break;
                    }
                }
            }
            bool matched = matchesCurrentPlan(*resolvedPending, builtUnitIdAfter);
            qint32 swappedFulfilledPeerUnitId = NO_UNIT;
            qint32 swappedTargetPeerUnitId = NO_UNIT;
            PlannedAction swappedPeerPlanned;
            if (!matched && humanNow && pCur != nullptr &&
                pCur->getPlayerID() == resolvedPending->playerId &&
                resolvedPending->actorUnitId != NO_UNIT && m_currentPlan.valid &&
                m_currentPlan.day == resolvedPending->day &&
                m_currentPlan.playerId == resolvedPending->playerId)
            {
                const bool actorHadPartialCap = std::ranges::any_of(
                    resolvedPending->beforeLedger.buildings, [&](const auto & b) {
                        return b.tile == resolvedPending->origin && b.capturePoints > 0;
                    });
                const CoordinatedAi::CoachOrder* pSelfOrd = nullptr;
                const CoordinatedAi::CoachOrder* pPeerOrd = nullptr;
                for (const auto & ord : m_currentPlan.orders)
                {
                    if (ord.engineUnitId == resolvedPending->actorUnitId || ord.origin == resolvedPending->origin)
                        pSelfOrd = &ord;
                    else if (ord.planned.destination == resolvedPending->dest &&
                             ord.planned.actionId == resolvedPending->actionId &&
                             (resolvedPending->actionId != CoreAI::ACTION_FIRE ||
                              resolvedPending->fireOrServiceTarget == INVALID_TILE ||
                              ord.planned.target == resolvedPending->fireOrServiceTarget))
                        pPeerOrd = &ord;
                }
                if (!actorHadPartialCap && pSelfOrd != nullptr && pPeerOrd != nullptr &&
                    pSelfOrd->unitTypeId == pPeerOrd->unitTypeId)
                {
                    qint32 preSelfRounded = UNIT_HP_STEPS;
                    for (const auto & preU : resolvedPending->beforeLedger.units)
                    {
                        if (preU.uniqueId == resolvedPending->actorUnitId)
                        {
                            preSelfRounded = preU.hpSteps;
                            break;
                        }
                    }
                    Unit* pSelfUnit = m_pMap->getUnit(resolvedPending->actorUnitId);
                    Unit* pPeerUnit = m_pMap->getUnit(pPeerOrd->engineUnitId);
                    const bool sameUnitState = pPeerUnit != nullptr && pSelfUnit != nullptr &&
                        pPeerUnit->getHpRounded() == preSelfRounded &&
                        pPeerUnit->getLoadedUnitCount() == 0 && pSelfUnit->getLoadedUnitCount() == 0 &&
                        pPeerUnit->getAmmo1() == pSelfUnit->getAmmo1() &&
                        pPeerUnit->getAmmo2() == pSelfUnit->getAmmo2() &&
                        pPeerUnit->getFuel() == pSelfUnit->getFuel() &&
                        pPeerUnit->getUnitRank() == pSelfUnit->getUnitRank() &&
                        pPeerUnit->getHidden() == pSelfUnit->getHidden();
                    if (sameUnitState &&
                        tryRebindPlannedOrderToUnit(
                            m_pMap, pCur, advisorFor(pCur->getPlayerID()), m_pMenu,
                            pPeerUnit, pSelfOrd->planned, swappedPeerPlanned))
                    {
                        matched = true;
                        swappedFulfilledPeerUnitId = resolvedPending->actorUnitId;
                        swappedTargetPeerUnitId = pPeerOrd->engineUnitId;
                    }
                }
            }
            if (!matched && resolvedPending->actionId == CoreAI::ACTION_UNLOAD && pActingPlayer != nullptr)
            {
                std::vector<qint32> droppedIds;
                for (const auto & postU : afterLedger.units)
                {
                    if (postU.ownerId != resolvedPending->playerId || postU.inTransport)
                        continue;
                    const bool wasInTransportBefore = std::ranges::any_of(resolvedPending->beforeLedger.units,
                        [&](const auto & preU) { return preU.uniqueId == postU.uniqueId && preU.inTransport; });
                    if (wasInTransportBefore)
                        droppedIds.push_back(postU.uniqueId);
                }
                enrichUnloadDropDiagnostics(m_pMap, pActingPlayer, droppedIds, afterLedger,
                                            resolvedPending->humanRoleFootprint);
            }
            if (!matched)
            {
                ++m_turnOverrideCount[resolvedPending->playerId];
                QString & summary = m_turnOverrideSummary[resolvedPending->playerId];
                if (!summary.isEmpty())
                    summary += QStringLiteral("; ");
                summary += QStringLiteral("%1(%2,%3)->(%4,%5)")
                    .arg(resolvedPending->actionId)
                    .arg(resolvedPending->origin.x)
                    .arg(resolvedPending->origin.y)
                    .arg(resolvedPending->dest.x)
                    .arg(resolvedPending->dest.y);
            }

            if (resolvedPending->actionId == CoreAI::ACTION_NEXT_PLAYER)
            {
                if (!matched && resolvedPending->prePlan.valid)
                    emitCorrectionRecord(*resolvedPending, afterLedger, builtUnitIdAfter, nullptr);
                if (resolvedPending->prePlan.valid)
                {
                    const auto & endForecast = resolvedPending->prePlan.selected.valid
                        ? resolvedPending->prePlan.selected
                        : resolvedPending->prePlan.baseline;
                    PendingHindsight hs;
                    hs.day = resolvedPending->day;
                    hs.playerId = resolvedPending->playerId;
                    hs.humanOverrideCount = m_turnOverrideCount[resolvedPending->playerId];
                    hs.endOfTurnLedger = resolvedPending->beforeLedger;
                    hs.endOfTurnForecast = endForecast;
                    hs.expectedNetIncomeNextTurn = computeSideNetIncomeMilli(
                        m_pMap, pActingPlayer, resolvedPending->beforeLedger.rivalEconomyHidden);
                    m_pendingHindsight[resolvedPending->playerId] = std::move(hs);
                    pushOpenHorizonAnchor(pActingPlayer, resolvedPending->day,
                                          resolvedPending->prePlan.horizon,
                                          resolvedPending->prePlan.capturePointsToCapture,
                                          resolvedPending->beforeLedger, endForecast);
                }
                m_turnOverrideCount[resolvedPending->playerId] = 0;
                m_turnOverrideSummary[resolvedPending->playerId].clear();
            }
            else if (humanNow && pCur != nullptr && pCur->getPlayerID() == resolvedPending->playerId)
            {
                CoordinatedAi* pAdvisor = advisorFor(pCur->getPlayerID());
                const MilliFunds fowDelta = fowVisibilityCapitalDelta(
                    m_pMap, pActingPlayer, resolvedPending->beforeLedger, afterLedger);
                const MilliFunds keptStepRealizedDelta =
                    (afterLedger.netBalanceSheetE - resolvedPending->beforeLedger.netBalanceSheetE) + fowDelta;
                bool keptJointPlan = false;
                if (matched && m_currentPlan.valid &&
                    m_currentPlan.day == resolvedPending->day &&
                    m_currentPlan.playerId == resolvedPending->playerId)
                {
                    if (resolvedPending->actionId == CoreAI::ACTION_BUILD_UNITS && m_currentPlan.productionValid)
                    {
                        auto & prodOrders = m_currentPlan.productionPlan.orders;
                        const auto buildIt = std::ranges::find_if(prodOrders, [&](const auto & po) {
                            return po.tile == resolvedPending->origin && po.unitId == builtUnitIdAfter;
                        });
                        if (buildIt != prodOrders.end())
                        {
                            prodOrders.erase(buildIt);
                            std::erase(m_currentPlan.openProductionSites, resolvedPending->origin);
                            m_currentPlan.funds = afterLedger.funds;
                            keptJointPlan = true;
                        }
                    }
                    else if (resolvedPending->actorUnitId != NO_UNIT)
                    {
                        const auto enemyIdsOf = [&](const BoardLedger & l) {
                            std::unordered_set<qint32> ids;
                            for (const auto & u : l.units)
                            {
                                if (u.ownerId != resolvedPending->playerId)
                                    ids.insert(u.uniqueId);
                            }
                            return ids;
                        };
                        const bool fogUnchanged =
                            afterLedger.buildings.size() == resolvedPending->beforeLedger.buildings.size() &&
                            enemyIdsOf(afterLedger) == enemyIdsOf(resolvedPending->beforeLedger);
                        const CoordinatedAi::CoachOrder* pMatchedOrd = nullptr;
                        for (const auto & ord : m_currentPlan.orders)
                        {
                            if (ord.engineUnitId == resolvedPending->actorUnitId || ord.origin == resolvedPending->origin)
                            {
                                pMatchedOrd = &ord;
                                break;
                            }
                        }
                        bool combatMatched = true;
                        if (pMatchedOrd != nullptr && resolvedPending->actionId == CoreAI::ACTION_FIRE &&
                            pMatchedOrd->combatTargetHpAfter.has_value() &&
                            pMatchedOrd->combatActorHpAfter.has_value())
                        {
                            double postActorHp = 0.0;
                            double postTargetHp = 0.0;
                            for (const auto & postU : afterLedger.units)
                            {
                                if (postU.uniqueId == resolvedPending->actorUnitId)
                                    postActorHp = postU.hp;
                                if (postU.uniqueId == pMatchedOrd->planned.targetUnitId)
                                    postTargetHp = postU.hp;
                            }
                            const auto hpStep = [](double h) -> qint32 {
                                return h <= COACH_HP_EPS ? 0 : static_cast<qint32>(std::ceil(h - COACH_HP_EPS));
                            };
                            combatMatched =
                                hpStep(postActorHp) == hpStep(*pMatchedOrd->combatActorHpAfter) &&
                                hpStep(postTargetHp) == hpStep(*pMatchedOrd->combatTargetHpAfter);
                        }
                        if (fogUnchanged && combatMatched &&
                            (pMatchedOrd != nullptr || swappedFulfilledPeerUnitId != NO_UNIT))
                        {
                            const qint32 consumedUnitId = swappedFulfilledPeerUnitId != NO_UNIT
                                ? swappedFulfilledPeerUnitId : pMatchedOrd->engineUnitId;
                            std::vector<CoordinatedAi::CoachOrder> remaining;
                            remaining.reserve(m_currentPlan.orders.size());
                            bool allRemainingLegal = true;
                            qint32 nextRank = 0;
                            for (const auto & ord : m_currentPlan.orders)
                            {
                                if (ord.engineUnitId == consumedUnitId)
                                    continue;
                                CoordinatedAi::CoachOrder copy = ord;
                                if (swappedTargetPeerUnitId != NO_UNIT && copy.engineUnitId == swappedTargetPeerUnitId)
                                {
                                    copy.planned = swappedPeerPlanned;
                                    copy.origin = !copy.planned.path.empty()
                                        ? copy.planned.path.front() : copy.planned.destination;
                                    copy.isNoOpWait = (copy.planned.kind == PlanBundleKind::Wait &&
                                                       copy.planned.destination == copy.origin &&
                                                       copy.planned.actionId == CoreAI::ACTION_WAIT);
                                }
                                if (!copy.isNoOpWait &&
                                    pAdvisor->buildCoachActionForOrder(m_pMenu, pCur, copy.planned).get() == nullptr)
                                {
                                    PlannedAction rerouted;
                                    Unit* pRemUnit = m_pMap->getUnit(copy.engineUnitId);
                                    if (tryRebindPlannedOrderToUnit(m_pMap, pCur, pAdvisor, m_pMenu,
                                                                    pRemUnit, copy.planned, rerouted))
                                    {
                                        copy.planned = std::move(rerouted);
                                    }
                                    else
                                    {
                                        allRemainingLegal = false;
                                        break;
                                    }
                                }
                                copy.executionRank = ++nextRank;
                                remaining.push_back(std::move(copy));
                            }
                            const bool stillHasMoves = std::ranges::any_of(remaining, [](const auto & o) {
                                return !o.isNoOpWait;
                            });
                            if (allRemainingLegal && stillHasMoves)
                            {
                                m_currentPlan.orders = std::move(remaining);
                                m_currentPlan.funds = afterLedger.funds;
                                m_currentPlan.productionValid = false;
                                m_currentPlan.openProductionSites.clear();
                                m_currentPlan.productionPlan = {};
                                if (m_currentPlan.selected.valid)
                                {
                                    m_currentPlan.selected.realizedMaterial -= keptStepRealizedDelta;
                                    m_currentPlan.selected.worstEconomicValue -= keptStepRealizedDelta;
                                }
                                if (m_currentPlan.baseline.valid)
                                {
                                    m_currentPlan.baseline.realizedMaterial -= keptStepRealizedDelta;
                                    m_currentPlan.baseline.worstEconomicValue -= keptStepRealizedDelta;
                                }
                                keptJointPlan = true;
                            }
                        }
                    }
                }
                if (!keptJointPlan)
                {
                    m_currentPlan = runCoachSnapshotGuarded(pAdvisor, pCur, true);
                }
                if (!matched && resolvedPending->prePlan.valid)
                {
                    emitCorrectionRecord(*resolvedPending, afterLedger, builtUnitIdAfter, &m_currentPlan);
                }
                rebuildVisuals();
                return;
            }
        }

        if (!humanNow || pCur == nullptr)
        {
            clearOverlay();
            if (m_pHudBox.get() != nullptr)
                m_pHudBox->setVisible(false);
            return;
        }

        const qint32 pid = pCur->getPlayerID();
        if (seatModeFor(pid) == SeatCoachMode::SeatOff)
        {
            clearOverlay();
            if (m_pHudBox.get() != nullptr)
                m_pHudBox->setVisible(false);
            return;
        }
        const BoardLedger curLedger = captureBoardLedger(pCur);
        CoordinatedAi* pAdvisor = advisorFor(pid);
        m_currentPlan = runCoachSnapshotGuarded(pAdvisor, pCur, true);
        recordTurnStartSnapshot(pCur, curLedger.day, curLedger, m_currentPlan);
        maybeEmitHindsightRecord(pCur, curLedger, m_currentPlan);
        advanceOpenHorizonAnchors(pCur, curLedger, m_currentPlan);
        rebuildVisuals();
    }

    void CreedfishCoach::onVictory(qint32 winningTeam)
    {
        if (!isAllowed() || m_openHorizonAnchors.empty())
            return;
        const qint32 endDay = m_pMap->getCurrentDay();
        for (auto & [pid, anchors] : m_openHorizonAnchors)
        {
            Player* pPlayer = m_pMap->getPlayer(pid);
            const BoardLedger finalLedger = captureBoardLedger(pPlayer);
            for (auto & anchor : anchors)
            {
                const qint32 elapsed = std::max<qint32>(0, endDay - anchor.anchorDay);
                const MilliFunds hardDelta = finalLedger.netBalanceSheetE - anchor.startLedgerE;
                updateAnchorRealizedFrontProgress(anchor, pPlayer, endDay, finalLedger);
                if (anchor.trajectorySamples.empty() || anchor.trajectorySamples.back().sampleDay < endDay)
                {
                    anchor.trajectorySamples.push_back({elapsed, endDay, hardDelta, finalLedger.netBalanceSheetE});
                }
                emitHorizonMaturityRecord(anchor, true, winningTeam, elapsed, hardDelta);
            }
        }
        m_openHorizonAnchors.clear();
    }

    void CreedfishCoach::cycleOverlayMode()
    {
        if (m_replanning || !isCurrentHumanTurn())
            return;
        Player* pCur = m_pMap->getCurrentPlayer();
        if (pCur == nullptr)
            return;
        const qint32 pid = pCur->getPlayerID();
        const SeatCoachMode curMode = seatModeFor(pid);
        SeatCoachMode nextMode = SeatCoachMode::Full;
        if (curMode == SeatCoachMode::SeatOff)
            nextMode = SeatCoachMode::Full;
        else if (curMode == SeatCoachMode::Full)
            nextMode = SeatCoachMode::TopAndFactories;
        else if (curMode == SeatCoachMode::TopAndFactories)
            nextMode = SeatCoachMode::BlindLog;
        else
            nextMode = SeatCoachMode::SeatOff;
        m_seatModes[pid] = nextMode;
        const std::uint64_t bannerGen = ++m_offBannerGeneration;

        if (nextMode == SeatCoachMode::SeatOff)
        {
            Mainapp::getInstance()->pauseRendering();
            clearOverlay();
            ensureHud();
            if (m_pHudBox.get() != nullptr && m_pHudText.get() != nullptr)
            {
                m_pHudBox->setSize(COACH_HUD_WIDTH, COACH_HUD_PILL_HEIGHT);
                m_pHudText->setSize(COACH_HUD_WIDTH - 2.0f * COACH_HUD_PAD_X,
                                    COACH_HUD_PILL_HEIGHT - 2.0f * COACH_HUD_PAD_Y);
                m_pHudText->setHtmlText(QStringLiteral("COACH P%1: SEAT OFF [F8 to enable]").arg(pid + 1));
                m_pHudBox->setVisible(true);
            }
            Mainapp::getInstance()->continueRendering();
            const QPointer<GameMenue> menuGuard(m_pMenu);
            const std::weak_ptr<bool> aliveWeak(m_aliveFlag);
            QTimer::singleShot(COACH_OFF_BANNER_MS, m_pMenu, [this, menuGuard, aliveWeak, bannerGen, pid]() {
                if (!menuGuard || aliveWeak.expired())
                    return;
                if (m_offBannerGeneration != bannerGen)
                    return;
                if (seatModeFor(pid) == SeatCoachMode::SeatOff && m_pHudBox.get() != nullptr)
                    m_pHudBox->setVisible(false);
            });
            return;
        }

        if (!m_currentPlan.valid ||
            m_currentPlan.day != m_pMap->getCurrentDay() ||
            m_currentPlan.playerId != pid)
        {
            const BoardLedger curLedger = captureBoardLedger(pCur);
            m_currentPlan = runCoachSnapshotGuarded(advisorFor(pid), pCur, true);
            recordTurnStartSnapshot(pCur, curLedger.day, curLedger, m_currentPlan);
            maybeEmitHindsightRecord(pCur, curLedger, m_currentPlan);
            advanceOpenHorizonAnchors(pCur, curLedger, m_currentPlan);
        }
        rebuildVisuals();
    }

    bool CreedfishCoach::stepExecuteNext()
    {
        if (m_replanning || !isCurrentHumanTurn() || m_pMenu->getActionRunning())
            return false;
        Player* pCur = m_pMap->getCurrentPlayer();
        if (pCur == nullptr || seatModeFor(pCur->getPlayerID()) == SeatCoachMode::SeatOff)
            return false;
        CoordinatedAi* pAdvisor = advisorFor(pCur->getPlayerID());
        if (!m_currentPlan.valid ||
            m_currentPlan.day != m_pMap->getCurrentDay() ||
            m_currentPlan.playerId != pCur->getPlayerID())
        {
            m_currentPlan = runCoachSnapshotGuarded(pAdvisor, pCur, true);
        }

        spGameAction actionToRun;
        for (const auto & ord : m_currentPlan.orders)
        {
            if (ord.isNoOpWait)
                continue;
            actionToRun = pAdvisor->buildCoachActionForOrder(m_pMenu, pCur, ord.planned);
            if (actionToRun.get() != nullptr)
                break;
        }
        if (actionToRun.get() == nullptr && m_currentPlan.productionValid)
        {
            for (const auto & prodOrd : m_currentPlan.productionPlan.orders)
            {
                actionToRun = pAdvisor->buildCoachBuildAction(pCur, prodOrd);
                if (actionToRun.get() != nullptr)
                    break;
            }
        }
        if (actionToRun.get() == nullptr)
            return false;

        m_stepExecuting = true;
        emit m_pMenu->getActionPerformer()->sigPerformAction(actionToRun, false);
        return true;
    }

    void CreedfishCoach::detachVisuals()
    {
        if (m_pCoachOverlay.get() != nullptr)
        {
            m_pCoachOverlay->removeChildren();
            m_pCoachOverlay->detachAndRemove();
            m_pCoachOverlay.reset();
        }
        if (m_pHudBox.get() != nullptr)
        {
            m_pHudBox->detachAndRemove();
            m_pHudBox.reset();
        }
        m_pHudText.reset();
    }

    void CreedfishCoach::ensureOverlayRoot()
    {
        if (m_pMap == nullptr)
            return;
        if (m_pCoachOverlay.get() == nullptr)
        {
            m_pCoachOverlay = MemoryManagement::create<oxygine::Actor>();
            m_pCoachOverlay->setPriority(COACH_OVERLAY_PRIORITY);
            m_pCoachOverlay->setEnabled(false);
            if (auto arrowLayer = m_pMap->getMoveArrowLayer(); arrowLayer.get() != nullptr)
                arrowLayer->addChild(m_pCoachOverlay);
            else
                m_pMap->addChild(m_pCoachOverlay);
        }
    }

    void CreedfishCoach::ensureHud()
    {
        if (m_pMenu == nullptr)
            return;
        if (m_pHudBox.get() == nullptr)
        {
            ObjectManager* pObj = ObjectManager::getInstance();
            oxygine::ResAnim* pPanel = pObj != nullptr ? pObj->getResAnim("panel") : nullptr;
            m_pHudBox = MemoryManagement::create<oxygine::Box9Sprite>();
            if (pPanel != nullptr)
                m_pHudBox->setResAnim(pPanel);
            m_pHudBox->setSize(COACH_HUD_WIDTH, COACH_HUD_HEIGHT);
            const float stageW = oxygine::Stage::getStage() != nullptr
                ? oxygine::Stage::getStage()->getWidth()
                : (COACH_HUD_X + COACH_HUD_WIDTH + static_cast<float>(COACH_HUD_MIN_MARGIN));
            const float clampedX = std::min(COACH_HUD_X, std::max(0.0f, stageW - COACH_HUD_WIDTH - static_cast<float>(COACH_HUD_MIN_MARGIN)));
            m_pHudBox->setPosition(clampedX, COACH_HUD_Y);
            m_pHudBox->setPriority(COACH_HUD_PRIORITY);
            m_pHudBox->setAlpha(COACH_HUD_ALPHA);
            m_pHudBox->setEnabled(false);

            m_pHudText = MemoryManagement::create<oxygine::TextField>();
            oxygine::TextStyle style = oxygine::TextStyle(FontManager::getMainFont16());
            style.hAlign = oxygine::TextStyle::HALIGN_LEFT;
            style.multiline = true;
            m_pHudText->setStyle(style);
            m_pHudText->setPosition(COACH_HUD_PAD_X, COACH_HUD_PAD_Y);
            m_pHudText->setSize(COACH_HUD_WIDTH - 2.0f * COACH_HUD_PAD_X, COACH_HUD_HEIGHT - 2.0f * COACH_HUD_PAD_Y);
            m_pHudText->setEnabled(false);
            m_pHudBox->addChild(m_pHudText);
            m_pMenu->addChild(m_pHudBox);
        }
    }

    void CreedfishCoach::showThinkingHud(qint32 playerId)
    {
        if (m_pMenu == nullptr || seatModeFor(playerId) == SeatCoachMode::SeatOff)
            return;
        Mainapp::getInstance()->pauseRendering();
        ensureHud();
        if (m_pHudBox.get() != nullptr && m_pHudText.get() != nullptr)
        {
            m_pHudBox->setSize(COACH_HUD_WIDTH, COACH_HUD_PILL_HEIGHT);
            m_pHudText->setSize(COACH_HUD_WIDTH - 2.0f * COACH_HUD_PAD_X,
                                COACH_HUD_PILL_HEIGHT - 2.0f * COACH_HUD_PAD_Y);
            m_pHudText->setHtmlText(QStringLiteral("COACH: Thinking..."));
            m_pHudBox->setVisible(true);
        }
        Mainapp::getInstance()->continueRendering();
    }

    CoordinatedAi::CoachPlanSnapshot CreedfishCoach::runCoachSnapshotGuarded(
        CoordinatedAi* pAdvisor, Player* pPlayer, bool includeProduction)
    {
        if (pAdvisor == nullptr || m_pMenu == nullptr || pPlayer == nullptr)
            return {};
        if (m_replanning)
        {
            m_replanPending = true;
            return m_currentPlan;
        }
        m_replanning = true;
        const auto resetGuard = qScopeGuard([this]() { m_replanning = false; });
        showThinkingHud(pPlayer->getPlayerID());
        CoordinatedAi::CoachPlanSnapshot snap = pAdvisor->computeCoachSnapshot(m_pMenu, pPlayer, includeProduction);
        if (m_replanPending)
        {
            m_replanPending = false;
            const QPointer<GameMenue> menuGuard(m_pMenu);
            const std::weak_ptr<bool> aliveWeak(m_aliveFlag);
            QTimer::singleShot(0, m_pMenu, [this, menuGuard, aliveWeak]() {
                if (menuGuard && !aliveWeak.expired())
                    onPostAction();
            });
        }
        return snap;
    }

    void CreedfishCoach::clearOverlay()
    {
        if (m_pCoachOverlay.get() != nullptr)
            m_pCoachOverlay->removeChildren();
    }

    void CreedfishCoach::rebuildVisuals()
    {
        if (!isCurrentHumanTurn() || !m_currentPlan.valid)
            return;
        Player* pCur = m_pMap->getCurrentPlayer();
        if (pCur == nullptr)
            return;
        const SeatCoachMode mode = seatModeFor(pCur->getPlayerID());
        if (mode == SeatCoachMode::SeatOff)
        {
            clearOverlay();
            if (m_pHudBox.get() != nullptr)
                m_pHudBox->setVisible(false);
            return;
        }

        Mainapp::getInstance()->pauseRendering();
        ensureOverlayRoot();
        ensureHud();
        clearOverlay();
        const float hudH = (mode == SeatCoachMode::BlindLog) ? COACH_HUD_PILL_HEIGHT : COACH_HUD_HEIGHT;
        m_pHudBox->setSize(COACH_HUD_WIDTH, hudH);
        m_pHudText->setSize(COACH_HUD_WIDTH - 2.0f * COACH_HUD_PAD_X, hudH - 2.0f * COACH_HUD_PAD_Y);
        m_pHudBox->setVisible(true);

        const qint32 imgSize = GameMap::getImageSize();
        GameManager* pGameManager = GameManager::getInstance();
        oxygine::ResAnim* pMarkAnim = pGameManager != nullptr ? pGameManager->getResAnim("marked+field") : nullptr;

        if (mode == SeatCoachMode::Full || mode == SeatCoachMode::TopAndFactories)
        {
            // 1. End-of-turn open-factory / airport / port semi-transparent spUnit build ghosts & intentional SAVE tags.
            std::vector<TilePoint> builtSites;
            if (!hasRemainingUnitMoves(m_currentPlan) && m_currentPlan.productionValid)
            {
                for (const auto & prodOrd : m_currentPlan.productionPlan.orders)
                {
                    builtSites.push_back(prodOrd.tile);
                    // aquireId=false loads mod/faction unit art without mutating GameMap IDs or Terrain occupancy.
                    spUnit pGhost = MemoryManagement::create<Unit>(prodOrd.unitId, pCur, false, m_pMap);
                    pGhost->setPosition(prodOrd.tile.x * imgSize, prodOrd.tile.y * imgSize);
                    pGhost->setAlpha(COACH_BUILD_GHOST_ALPHA);
                    pGhost->setEnabled(false);
                    m_pCoachOverlay->addChild(pGhost);
                }
                if (m_currentPlan.productionPlan.choseSave)
                {
                    for (const TilePoint site : m_currentPlan.openProductionSites)
                    {
                        if (std::ranges::find(builtSites, site) != builtSites.end())
                            continue;
                        addBadgeToLayer(
                            m_pCoachOverlay,
                            site.x * imgSize + COACH_BADGE_OFFSET,
                            site.y * imgSize + COACH_BADGE_OFFSET,
                            COACH_TAG_W, COACH_TAG_H,
                            QStringLiteral("SAVE"),
                            QColor(COACH_DARK_BG, COACH_DARK_BG, COACH_DARK_BG, COACH_BADGE_BG_ALPHA),
                            QColor(COACH_SAVE_R, COACH_SAVE_G, COACH_SAVE_B, COACH_FULL_CHANNEL));
                    }
                }
            }

            // 2. Numbered unit move arrows, destination spUnit ghosts, and target markers.
            qint32 displayRank = 0;
            for (const auto & ord : m_currentPlan.orders)
            {
                if (ord.isNoOpWait)
                {
                    if (mode == SeatCoachMode::Full && m_pMap->onMap(ord.origin.x, ord.origin.y))
                    {
                        Unit* pHoldUnit = m_pMap->getTerrain(ord.origin.x, ord.origin.y)->getUnit();
                        if (pHoldUnit != nullptr && pHoldUnit->getOwner() == pCur && !pHoldUnit->getHasMoved())
                        {
                            addBadgeToLayer(
                                m_pCoachOverlay,
                                ord.origin.x * imgSize + COACH_BADGE_OFFSET,
                                ord.origin.y * imgSize + imgSize - COACH_TAG_H - COACH_BADGE_OFFSET,
                                COACH_TAG_W, COACH_TAG_H,
                                QStringLiteral("WAIT"),
                                QColor(COACH_DARK_BG, COACH_DARK_BG, COACH_DARK_BG, COACH_BADGE_BG_ALPHA),
                                actionTintColor(CoreAI::ACTION_WAIT));
                        }
                    }
                    continue;
                }
                ++displayRank;
                if (mode == SeatCoachMode::TopAndFactories && displayRank > 1)
                    break;

                addTranslucentArrow(m_pCoachOverlay, ord.planned.path);

                const TilePoint dest = ord.planned.destination;
                if (dest != ord.origin && !ord.unitTypeId.isEmpty() && m_pMap->onMap(dest.x, dest.y))
                {
                    spUnit pGhost = MemoryManagement::create<Unit>(ord.unitTypeId, pCur, false, m_pMap);
                    if (m_pMap->onMap(ord.origin.x, ord.origin.y))
                    {
                        if (Unit* pLive = m_pMap->getTerrain(ord.origin.x, ord.origin.y)->getUnit();
                            pLive != nullptr && pLive->getHp() < static_cast<double>(UNIT_HP_STEPS))
                        {
                            pGhost->setHp(pLive->getHp());
                        }
                    }
                    pGhost->setPosition(dest.x * imgSize, dest.y * imgSize);
                    pGhost->setAlpha(COACH_MOVE_GHOST_ALPHA);
                    pGhost->setEnabled(false);
                    m_pCoachOverlay->addChild(pGhost);
                }

                addBadgeToLayer(
                    m_pCoachOverlay,
                    dest.x * imgSize + COACH_BADGE_OFFSET,
                    dest.y * imgSize + COACH_BADGE_OFFSET,
                    COACH_BADGE_W, COACH_BADGE_H,
                    QStringLiteral("#%1").arg(displayRank),
                    QColor(COACH_DARK_BG, COACH_DARK_BG, COACH_DARK_BG, COACH_BADGE_BG_ALPHA),
                    QColor(COACH_FULL_CHANNEL, COACH_FULL_CHANNEL, COACH_FULL_CHANNEL, COACH_FULL_CHANNEL));

                const QString tag = shortActionTag(ord.planned.actionId);
                if (!tag.isEmpty())
                {
                    const TilePoint markTile = (ord.planned.target != INVALID_TILE) ? ord.planned.target : dest;
                    if (pMarkAnim != nullptr && m_pMap->onMap(markTile.x, markTile.y))
                    {
                        oxygine::spSprite pMark = MemoryManagement::create<oxygine::Sprite>();
                        pMark->setResAnim(pMarkAnim);
                        pMark->setColor(actionTintColor(ord.planned.actionId));
                        pMark->setScale(static_cast<float>(imgSize) / static_cast<float>(pMarkAnim->getWidth()));
                        pMark->setPosition(markTile.x * imgSize, markTile.y * imgSize);
                        pMark->setEnabled(false);
                        m_pCoachOverlay->addChild(pMark);
                    }
                    addBadgeToLayer(
                        m_pCoachOverlay,
                        markTile.x * imgSize + COACH_BADGE_OFFSET,
                        markTile.y * imgSize + imgSize - COACH_TAG_H - COACH_BADGE_OFFSET,
                        COACH_TAG_W, COACH_TAG_H,
                        tag,
                        QColor(COACH_DARK_BG, COACH_DARK_BG, COACH_DARK_BG, COACH_BADGE_BG_ALPHA),
                        actionTintColor(ord.planned.actionId));
                }
            }
        }

        updateHudText();
        Mainapp::getInstance()->continueRendering();
    }

    void CreedfishCoach::updateHudText()
    {
        if (m_pHudText.get() == nullptr)
            return;
        const qint32 pid = m_currentPlan.playerId;
        const SeatCoachMode mode = seatModeFor(pid);
        if (mode == SeatCoachMode::BlindLog)
        {
            m_pHudText->setHtmlText(
                QStringLiteral("COACH P%1 [F8: BLIND LOG] (spoilers hidden, logging active)").arg(pid + 1));
            return;
        }
        const auto & sc = m_currentPlan.selected.valid ? m_currentPlan.selected : m_currentPlan.baseline;
        bool hasUnitMove = false;
        QString nextText = QStringLiteral("All moves done");
        for (const auto & ord : m_currentPlan.orders)
        {
            if (ord.isNoOpWait)
                continue;
            hasUnitMove = true;
            nextText = QStringLiteral("#1 %1 (%2,%3)->(%4,%5) %6")
                .arg(ord.unitTypeId)
                .arg(ord.origin.x)
                .arg(ord.origin.y)
                .arg(ord.planned.destination.x)
                .arg(ord.planned.destination.y)
                .arg(ord.planned.actionId);
            break;
        }
        if (!hasUnitMove && m_currentPlan.productionValid)
        {
            if (!m_currentPlan.productionPlan.orders.empty())
            {
                const auto & b = m_currentPlan.productionPlan.orders.front();
                nextText = QStringLiteral("BUILD %1 @(%2,%3)").arg(b.unitId).arg(b.tile.x).arg(b.tile.y);
            }
            else if (m_currentPlan.productionPlan.choseSave)
            {
                nextText = QStringLiteral("SAVE funds ($%1)").arg(m_currentPlan.funds);
            }
        }
        const QString line1 = QStringLiteral("COACH P%1 [F8: %2 | F9: STEP] | Eval %3 (Mat %4 Stock %5 Cov %6) Z=%7")
            .arg(pid + 1)
            .arg(QString::fromLatin1(seatModeLabel(mode)))
            .arg(formatDollarK(sc.worstEconomicValue))
            .arg(formatDollarK(sc.realizedMaterial))
            .arg(formatDollarK(sc.postReplyStock))
            .arg(formatDollarK(sc.forwardCoverage))
            .arg(QString::fromLatin1(terminalClassLabel(std::get<0>(sc.worstHqRank))));

        QString line3;
        if (auto it = m_openHorizonAnchors.find(m_currentPlan.playerId); it != m_openHorizonAnchors.end())
        {
            for (auto rIt = it->second.rbegin(); rIt != it->second.rend(); ++rIt)
            {
                if (!rIt->hadHumanOverride)
                    continue;
                const qint32 tau = rIt->trajectorySamples.empty()
                    ? std::max<qint32>(0, m_currentPlan.day - rIt->anchorDay)
                    : rIt->trajectorySamples.back().tau;
                const MilliFunds rawDelta = rIt->trajectorySamples.empty()
                    ? 0
                    : rIt->trajectorySamples.back().realizedHardLedgerDelta;
                const MilliFunds normInc = rIt->horizonTurns > 0
                    ? scalePaybackToRelevanceHorizon(rIt->accumulatedNetIncomeMilli, rIt->horizonTurns)
                    : rIt->accumulatedNetIncomeMilli;
                const MilliFunds normalizedDelta =
                    (rawDelta - rIt->accumulatedNetIncomeMilli) + normInc;
                line3 = QStringLiteral("\nOverride D%1 (%2/%3): actual %4 vs pred %5 (CF %6)")
                    .arg(rIt->anchorDay)
                    .arg(tau)
                    .arg(rIt->horizonTurns)
                    .arg(formatDollarK(normalizedDelta))
                    .arg(formatDollarK(rIt->expectedGainHuman))
                    .arg(formatDollarK(rIt->expectedGainCf));
                break;
            }
        }
        m_pHudText->setHtmlText(line1 + QStringLiteral("\n") + nextText + line3);
    }

    void CreedfishCoach::emitCorrectionRecord(const PendingHumanAction & pending,
                                              const BoardLedger & afterLedger,
                                              const QString & builtUnitIdAfter,
                                              const CoordinatedAi::CoachPlanSnapshot * pPostPlan)
    {
        Player* pActingPlayer = m_pMap != nullptr ? m_pMap->getPlayer(pending.playerId) : nullptr;
        // Conserve builds/repairs/joins via netBalanceSheetE while symmetrically backing out FoW visibility shifts.
        const MilliFunds fowDelta = fowVisibilityCapitalDelta(
            m_pMap, pActingPlayer, pending.beforeLedger, afterLedger);
        const MilliFunds stepRealizedDelta =
            (afterLedger.netBalanceSheetE - pending.beforeLedger.netBalanceSheetE) + fowDelta;

        QJsonObject humanActionObj{
            {"actionId", pending.actionId},
            {"actorUnitId", pending.actorUnitId},
            {"actorUnitType", pending.actorUnitType},
            {"origin", QJsonArray{pending.origin.x, pending.origin.y}},
            {"destination", QJsonArray{pending.dest.x, pending.dest.y}},
            {"builtUnitId", builtUnitIdAfter},
            {"fireOrServiceTarget", QJsonArray{pending.fireOrServiceTarget.x, pending.fireOrServiceTarget.y}},
            {"immediateRealizedDeltaMilli", static_cast<qint64>(stepRealizedDelta)},
        };

        QJsonObject recommendedObj;
        for (const auto & ord : pending.prePlan.orders)
        {
            if (ord.engineUnitId == pending.actorUnitId || ord.origin == pending.origin)
            {
                recommendedObj = orderToJson(ord);
                break;
            }
        }
        if (recommendedObj.isEmpty())
        {
            for (const auto & ord : pending.prePlan.orders)
            {
                if (!ord.isNoOpWait)
                {
                    recommendedObj = orderToJson(ord);
                    break;
                }
            }
        }

        UnifiedTeamScore humanTotalScore;
        if (pending.actionId == CoreAI::ACTION_NEXT_PLAYER)
        {
            humanTotalScore = pending.prePlan.baseline;
        }
        else if (pPostPlan != nullptr && pPostPlan->valid)
        {
            humanTotalScore = pPostPlan->selected.valid ? pPostPlan->selected : pPostPlan->baseline;
            humanTotalScore.realizedMaterial += stepRealizedDelta;
            humanTotalScore.worstEconomicValue += stepRealizedDelta;
        }

        const auto & cfScore = pending.prePlan.selected.valid ? pending.prePlan.selected : pending.prePlan.baseline;
        const qint32 terminalClassDelta =
            static_cast<qint32>(std::get<0>(humanTotalScore.worstHqRank)) -
            static_cast<qint32>(std::get<0>(cfScore.worstHqRank));
        const MilliFunds deltaMilli = humanTotalScore.valid && cfScore.valid
            ? (humanTotalScore.worstEconomicValue - cfScore.worstEconomicValue) : 0;

        MilliFunds productionDeltaMilli = 0;
        if (pending.actionId == CoreAI::ACTION_BUILD_UNITS && pending.prePlan.productionValid)
        {
            const MilliFunds cfSiteVal = [&]() -> MilliFunds {
                for (const auto & po : pending.prePlan.productionPlan.orders)
                {
                    if (po.tile == pending.origin)
                        return po.utility;
                }
                return 0;
            }();
            const MilliFunds postProdVal =
                (pPostPlan != nullptr && pPostPlan->productionValid) ? pPostPlan->productionPlan.totalValue : 0;
            productionDeltaMilli = postProdVal - (pending.prePlan.productionPlan.totalValue - cfSiteVal);
        }

        const FrontClusterPartition postFronts = pending.frontClusters.fronts.empty()
            ? buildFrontClusterPartition(m_pMap, pActingPlayer, afterLedger)
            : pending.frontClusters;
        const auto humanFrontEta = computeFrontCaptureSchedule(
            m_pMap, pActingPlayer, pending.day, pending.prePlan.capturePointsToCapture,
            {}, afterLedger, postFronts);
        const auto humanTeamPhase = computeTeamPhaseSummary(
            m_pMap, pActingPlayer, {}, afterLedger, postFronts);

        QJsonObject humanBuildObj;
        if (pending.actionId == CoreAI::ACTION_BUILD_UNITS && !builtUnitIdAfter.isEmpty())
        {
            MilliFunds builtCost = 0;
            if (m_pMap != nullptr && m_pMap->onMap(pending.origin.x, pending.origin.y))
            {
                if (Unit* pBuilt = m_pMap->getTerrain(pending.origin.x, pending.origin.y)->getUnit(); pBuilt != nullptr)
                    builtCost = toMilliFunds(pBuilt->getUnitCosts());
            }
            humanBuildObj = QJsonObject{
                {"tile", QJsonArray{pending.origin.x, pending.origin.y}},
                {"unitId", builtUnitIdAfter},
                {"costMilli", static_cast<qint64>(builtCost)},
            };
        }
        QJsonObject endTurnObj;
        if (pending.actionId == CoreAI::ACTION_NEXT_PLAYER)
        {
            qint32 unmovedPlannable = 0;
            for (const auto & ord : pending.prePlan.orders)
            {
                if (!ord.isNoOpWait)
                    ++unmovedPlannable;
            }
            endTurnObj = QJsonObject{
                {"unmovedPlannableUnitsCount", unmovedPlannable},
                {"unbuiltOpenSitesCount", static_cast<qint32>(pending.prePlan.openProductionSites.size())},
            };
        }

        QJsonObject rec{
            {"event", QStringLiteral("CREEDFISH_HUMAN_CORRECTION")},
            {"day", pending.day},
            {"player", pending.playerId},
            {"horizon", pending.prePlan.horizon},
            {"fundsBefore", pending.beforeLedger.funds},
            {"fundsAfter", afterLedger.funds},
            {"humanAction", humanActionObj},
            {"recommendedAction", recommendedObj},
            {"creedfishScore", scoreToJson(cfScore)},
            {"humanPostContinuationScore", scoreToJson(humanTotalScore)},
            {"terminalClassDelta", terminalClassDelta},
            {"predictedDeltaHumanMinusCfMilli", static_cast<qint64>(deltaMilli)},
            {"productionDeltaHumanMinusCfMilli", static_cast<qint64>(productionDeltaMilli)},
            {"preProduction", prodPlanToJson(pending.prePlan)},
            {"postProduction", pPostPlan != nullptr ? prodPlanToJson(*pPostPlan) : QJsonObject{}},
            {"humanBuildOrder", humanBuildObj},
            {"coPowerStatus", pending.coPowerStatus},
            {"endTurnRemaining", endTurnObj},
            {"cfRoleFootprint", footprintDiagToJson(pending.cfRoleFootprint)},
            {"humanRoleFootprint", footprintDiagToJson(pending.humanRoleFootprint)},
            {"cfFrontEta", frontScheduleToJson(pending.cfFrontEta)},
            {"humanFrontEta", frontScheduleToJson(humanFrontEta)},
            {"cfTeamPhaseSummary", teamPhaseSummaryToJson(pending.cfTeamPhaseSummary)},
            {"humanTeamPhaseSummary", teamPhaseSummaryToJson(humanTeamPhase)},
        };
        appendCoachJsonl(rec);
    }

    void CreedfishCoach::maybeEmitHindsightRecord(Player* pPlayer,
                                                  const BoardLedger & curLedger,
                                                  const CoordinatedAi::CoachPlanSnapshot & curPlan)
    {
        if (pPlayer == nullptr)
            return;
        const qint32 pid = pPlayer->getPlayerID();
        const auto it = m_pendingHindsight.find(pid);
        if (it == m_pendingHindsight.end() || curLedger.day <= it->second.day)
            return;

        const PendingHindsight hs = std::move(it->second);
        m_pendingHindsight.erase(it);

        const auto & realizedScore = curPlan.selected.valid ? curPlan.selected : curPlan.baseline;
        const MilliFunds ownCapDelta = curLedger.ownUnitCapital - hs.endOfTurnLedger.ownUnitCapital;
        const MilliFunds enemyCapDelta = hs.endOfTurnLedger.enemyUnitCapital - curLedger.enemyUnitCapital;
        const MilliFunds realizedMaterialSwing = curLedger.netBalanceSheetE - hs.endOfTurnLedger.netBalanceSheetE;
        const MilliFunds realizedAttritionSwing = realizedMaterialSwing - hs.expectedNetIncomeNextTurn;
        const MilliFunds nextTurnPhi = realizedScore.valid
            ? (realizedScore.worstEconomicValue - realizedScore.realizedMaterial)
            : 0;
        const MilliFunds predictedMilli = hs.endOfTurnForecast.worstEconomicValue;
        const MilliFunds realizedMilli = realizedMaterialSwing + nextTurnPhi;
        const MilliFunds valueSurpriseMilli = realizedMilli - predictedMilli;
        const MilliFunds replyMaterialSurpriseMilli = realizedAttritionSwing - hs.endOfTurnForecast.realizedMaterial;

        const TerminalClass predTc = std::get<0>(hs.endOfTurnForecast.worstHqRank);
        const TerminalClass realTc = std::get<0>(realizedScore.worstHqRank);
        QString verdict = (valueSurpriseMilli == 0 && predTc == realTc)
            ? QStringLiteral("FORECAST_EXACT_MATCH")
            : QStringLiteral("FORECAST_CALIBRATION_DRIFT");
        if (hs.humanOverrideCount > 0)
        {
            if (realTc != predTc)
            {
                verdict = realTc > predTc
                    ? QStringLiteral("HUMAN_OUTPERFORMED_CREEDFISH_TERMINAL")
                    : QStringLiteral("PREDICTED_TERMINAL_LOSS_MATERIALIZED");
            }
            else if (valueSurpriseMilli != 0)
            {
                verdict = valueSurpriseMilli > 0
                    ? QStringLiteral("HUMAN_OUTPERFORMED_CREEDFISH_FORECAST")
                    : QStringLiteral("PREDICTED_PUNISH_MATERIALIZED");
            }
        }

        QJsonObject rec{
            {"event", QStringLiteral("CREEDFISH_COACH_HINDSIGHT")},
            {"fromDay", hs.day},
            {"toDay", curLedger.day},
            {"player", pid},
            {"humanOverrideCount", hs.humanOverrideCount},
            {"predictedEndOfTurnScore", scoreToJson(hs.endOfTurnForecast)},
            {"realizedNextTurnBaselineScore", scoreToJson(curPlan.baseline)},
            {"realizedNextTurnSelectedScore", scoreToJson(curPlan.selected)},
            {"ownUnitCapitalDeltaMilli", static_cast<qint64>(ownCapDelta)},
            {"enemyUnitCapitalLostMilli", static_cast<qint64>(enemyCapDelta)},
            {"ownUnitCountBefore", hs.endOfTurnLedger.ownUnitCount},
            {"ownUnitCountAfter", curLedger.ownUnitCount},
            {"ownPropertyCountBefore", hs.endOfTurnLedger.ownPropertyCount},
            {"ownPropertyCountAfter", curLedger.ownPropertyCount},
            {"predictedMilli", static_cast<qint64>(predictedMilli)},
            {"realizedMilli", static_cast<qint64>(realizedMilli)},
            {"valueSurpriseMilli", static_cast<qint64>(valueSurpriseMilli)},
            {"replyMaterialSurpriseMilli", static_cast<qint64>(replyMaterialSurpriseMilli)},
            {"verdict", verdict},
        };
        appendCoachJsonl(rec);
    }

    void CreedfishCoach::recordTurnStartSnapshot(Player* pPlayer, qint32 day,
                                                 const BoardLedger & ledger,
                                                 const CoordinatedAi::CoachPlanSnapshot & plan)
    {
        if (pPlayer == nullptr)
            return;
        const qint32 playerId = pPlayer->getPlayerID();
        const auto it = m_turnStartDay.find(playerId);
        if (it != m_turnStartDay.end() && it->second == day)
            return;
        m_turnStartDay[playerId] = day;
        m_turnStartLedgerE[playerId] = ledger.netBalanceSheetE;
        const auto & cfScore = plan.selected.valid ? plan.selected : plan.baseline;
        m_turnStartCfExpectedGain[playerId] = cfScore.valid ? cfScore.worstEconomicValue : 0;
        m_turnStartFrontClusters[playerId] = buildFrontClusterPartition(m_pMap, pPlayer, ledger);
        std::map<qint32, TilePoint> cfPosOverrides;
        for (const auto & ord : plan.orders)
        {
            if (ord.engineUnitId != NO_UNIT && ord.planned.destination != INVALID_TILE)
                cfPosOverrides[ord.engineUnitId] = ord.planned.destination;
        }
        m_turnStartCfFrontEta[playerId] = computeFrontCaptureSchedule(
            m_pMap, pPlayer, day, plan.capturePointsToCapture,
            cfPosOverrides, ledger, m_turnStartFrontClusters[playerId]);
    }

    void CreedfishCoach::pushOpenHorizonAnchor(Player* pPlayer, qint32 day, qint32 horizonTurns,
                                               qint32 capturePointsLimit,
                                               const BoardLedger & endLedger,
                                               const UnifiedTeamScore & endForecast)
    {
        if (pPlayer == nullptr)
            return;
        const qint32 playerId = pPlayer->getPlayerID();
        OpenHorizonAnchor anchor;
        anchor.anchorDay = day;
        anchor.playerId = playerId;
        anchor.horizonTurns = std::max<qint32>(0, horizonTurns);
        anchor.humanOverrideCount = m_turnOverrideCount[playerId];
        anchor.hadHumanOverride = (anchor.humanOverrideCount > 0);
        anchor.overrideSummary = m_turnOverrideSummary[playerId];

        const auto ledgerIt = m_turnStartLedgerE.find(playerId);
        const bool sameDayStart = (m_turnStartDay.count(playerId) > 0 && m_turnStartDay[playerId] == day &&
                                   ledgerIt != m_turnStartLedgerE.end());
        anchor.startLedgerE = sameDayStart ? ledgerIt->second : endLedger.netBalanceSheetE;
        const MilliFunds sameTurnDeltaE = endLedger.netBalanceSheetE - anchor.startLedgerE;
        const auto cfIt = m_turnStartCfExpectedGain.find(playerId);
        anchor.expectedGainCf = (sameDayStart && cfIt != m_turnStartCfExpectedGain.end())
            ? cfIt->second
            : (endForecast.valid ? endForecast.worstEconomicValue : 0);
        anchor.expectedGainHuman = sameTurnDeltaE + (endForecast.valid ? endForecast.worstEconomicValue : 0);
        anchor.expectedTerminalClassCf = endForecast.valid
            ? std::get<0>(endForecast.worstHqRank) : TerminalClass::Unresolved;
        anchor.expectedTerminalClassHuman = anchor.expectedTerminalClassCf;
        if (sameDayStart && m_turnStartFrontClusters.count(playerId) > 0)
        {
            anchor.frontClusters = m_turnStartFrontClusters[playerId];
            anchor.cfFrontEta = m_turnStartCfFrontEta[playerId];
        }
        else
        {
            anchor.frontClusters = buildFrontClusterPartition(m_pMap, pPlayer, endLedger);
        }
        anchor.humanFrontEta = computeFrontCaptureSchedule(
            m_pMap, pPlayer, day, capturePointsLimit, {}, endLedger, anchor.frontClusters);
        if (anchor.horizonTurns <= 0)
        {
            emitHorizonMaturityRecord(anchor, false, -1, 0, sameTurnDeltaE);
            return;
        }
        m_openHorizonAnchors[playerId].push_back(std::move(anchor));
    }

    void CreedfishCoach::updateAnchorRealizedFrontProgress(OpenHorizonAnchor & anchor, Player* pPlayer,
                                                           qint32 currentDay, const BoardLedger & curLedger) const
    {
        if (pPlayer == nullptr || m_pMap == nullptr)
            return;
        std::map<std::pair<qint32, qint32>, qint32> ownerByTile;
        for (const auto & b : curLedger.buildings)
            ownerByTile[{b.tile.x, b.tile.y}] = b.ownerId;

        auto isOwnedNow = [&](TilePoint pt) -> bool {
            const auto it = ownerByTile.find({pt.x, pt.y});
            if (it == ownerByTile.end() || it->second < 0)
                return false;
            if (it->second == pPlayer->getPlayerID())
                return true;
            Player* pOther = m_pMap->getPlayer(it->second);
            return pOther != nullptr && pPlayer->isAlly(pOther);
        };

        for (const auto & front : anchor.frontClusters.fronts)
        {
            bool allOwned = !front.propertyTiles.empty();
            for (const TilePoint pt : front.propertyTiles)
            {
                const bool owned = isOwnedNow(pt);
                if (owned)
                    anchor.realizedPropertyCapturedDay.try_emplace({pt.x, pt.y}, currentDay);
                else
                    allOwned = false;
            }
            if (allOwned)
                anchor.realizedFrontControlledDay.try_emplace(front.frontId, currentDay);
        }
    }

    void CreedfishCoach::advanceOpenHorizonAnchors(Player* pPlayer,
                                                   const BoardLedger & curLedger,
                                                   const CoordinatedAi::CoachPlanSnapshot & curPlan)
    {
        if (pPlayer == nullptr)
            return;
        const qint32 pid = pPlayer->getPlayerID();
        auto it = m_openHorizonAnchors.find(pid);
        if (it == m_openHorizonAnchors.end() || it->second.empty())
            return;

        const auto & curScore = curPlan.selected.valid ? curPlan.selected : curPlan.baseline;
        const MilliFunds mtmQ = curLedger.netBalanceSheetE +
            (curScore.valid ? curScore.worstEconomicValue : 0);
        const MilliFunds stepTurnIncomeMilli =
            computeSideNetIncomeMilli(m_pMap, pPlayer, curLedger.rivalEconomyHidden);

        std::vector<OpenHorizonAnchor> remaining;
        remaining.reserve(it->second.size());
        for (auto & anchor : it->second)
        {
            if (curLedger.day <= anchor.anchorDay)
            {
                remaining.push_back(std::move(anchor));
                continue;
            }
            updateAnchorRealizedFrontProgress(anchor, pPlayer, curLedger.day, curLedger);
            const qint32 tau = curLedger.day - anchor.anchorDay;
            const MilliFunds hardDelta = curLedger.netBalanceSheetE - anchor.startLedgerE;
            if (anchor.trajectorySamples.empty() || anchor.trajectorySamples.back().sampleDay < curLedger.day)
            {
                anchor.accumulatedNetIncomeMilli += stepTurnIncomeMilli;
                anchor.accumulatedCapitalAttritionMilli = hardDelta - anchor.accumulatedNetIncomeMilli;
                anchor.trajectorySamples.push_back({tau, curLedger.day, hardDelta, mtmQ});
            }

            if (tau >= anchor.horizonTurns)
                emitHorizonMaturityRecord(anchor, false, -1, tau, hardDelta);
            else
                remaining.push_back(std::move(anchor));
        }
        it->second = std::move(remaining);
    }

    namespace
    {
        QJsonValue optionalIntToJson(std::optional<qint32> v)
        {
            return v.has_value() ? QJsonValue(*v) : QJsonValue(QJsonValue::Null);
        }
    }

    QJsonArray CreedfishCoach::buildFrontTakeoverSummaryJson(const OpenHorizonAnchor & anchor)
    {
        QJsonArray frontArr;
        for (const auto & front : anchor.frontClusters.fronts)
        {
            if (front.unownedProperties <= 0)
                continue;
            std::optional<qint32> cfEarly;
            std::optional<qint32> cfFull;
            for (const auto & e : anchor.cfFrontEta)
            {
                if (e.frontId == front.frontId)
                {
                    cfEarly = e.earliestCaptureDay;
                    cfFull = e.fullControlDay;
                    break;
                }
            }
            std::optional<qint32> huEarly;
            std::optional<qint32> huFull;
            for (const auto & e : anchor.humanFrontEta)
            {
                if (e.frontId == front.frontId)
                {
                    huEarly = e.earliestCaptureDay;
                    huFull = e.fullControlDay;
                    break;
                }
            }
            std::optional<qint32> realizedFirst;
            qint32 realizedCapCount = 0;
            for (const TilePoint pt : front.propertyTiles)
            {
                if (auto capIt = anchor.realizedPropertyCapturedDay.find({pt.x, pt.y});
                    capIt != anchor.realizedPropertyCapturedDay.end())
                {
                    ++realizedCapCount;
                    if (!realizedFirst || capIt->second < *realizedFirst)
                        realizedFirst = capIt->second;
                }
            }
            std::optional<qint32> realizedFull;
            if (const auto ctrlIt = anchor.realizedFrontControlledDay.find(front.frontId);
                ctrlIt != anchor.realizedFrontControlledDay.end())
            {
                realizedFull = ctrlIt->second;
            }
            frontArr.append(QJsonObject{
                {"frontId", front.frontId},
                {"totalProperties", front.totalProperties},
                {"unownedAtAnchor", front.unownedProperties},
                {"unownedProdAtAnchor", front.unownedProductionSites},
                {"cfPredictedEarliestDay", optionalIntToJson(cfEarly)},
                {"cfPredictedFullControlDay", optionalIntToJson(cfFull)},
                {"humanPredictedEarliestDay", optionalIntToJson(huEarly)},
                {"humanPredictedFullControlDay", optionalIntToJson(huFull)},
                {"realizedFirstCaptureDay", optionalIntToJson(realizedFirst)},
                {"realizedFullControlDay", optionalIntToJson(realizedFull)},
                {"realizedCapturedCount", realizedCapCount},
            });
        }
        return frontArr;
    }

    void CreedfishCoach::emitHorizonMaturityRecord(const OpenHorizonAnchor & anchor,
                                                   bool settledByVictory,
                                                   qint32 winningTeam,
                                                   qint32 elapsedTurns,
                                                   MilliFunds finalHardLedgerDelta)
    {
        Player* pPlayer = m_pMap != nullptr ? m_pMap->getPlayer(anchor.playerId) : nullptr;
        const bool wonBeforeHorizon = settledByVictory && pPlayer != nullptr &&
            winningTeam >= 0 && pPlayer->getTeam() == winningTeam;
        // Scale only Class-2 recurring income to P_horizon; Class-1 capital attrition stays undiscounted (1x).
        const MilliFunds realizedNetIncomeMilli = anchor.accumulatedNetIncomeMilli;
        const MilliFunds realizedCapitalAttritionMilli = finalHardLedgerDelta - realizedNetIncomeMilli;
        const MilliFunds normalizedNetIncome = anchor.horizonTurns > 0
            ? scalePaybackToRelevanceHorizon(realizedNetIncomeMilli, anchor.horizonTurns)
            : realizedNetIncomeMilli;
        const MilliFunds normalizedHardDelta = realizedCapitalAttritionMilli + normalizedNetIncome;
        const MilliFunds surpriseVsHuman = normalizedHardDelta - anchor.expectedGainHuman;
        const MilliFunds surpriseVsCf = normalizedHardDelta - anchor.expectedGainCf;

        QString verdict = surpriseVsHuman == 0
            ? QStringLiteral("HORIZON_EXACT_MATCH")
            : QStringLiteral("HORIZON_CALIBRATION_DRIFT");
        if (wonBeforeHorizon)
        {
            verdict = QStringLiteral("OUTRIGHT_VICTORY_IN_TAU_TURNS");
        }
        else if (settledByVictory)
        {
            verdict = QStringLiteral("DEFEAT_BEFORE_HORIZON");
        }
        else if (anchor.hadHumanOverride && surpriseVsHuman != 0)
        {
            verdict = surpriseVsHuman > 0
                ? QStringLiteral("HUMAN_OUTPERFORMED_CREEDFISH_HORIZON")
                : QStringLiteral("PREDICTED_PUNISH_MATERIALIZED_HORIZON");
        }

        QJsonArray samplesArr;
        for (const auto & s : anchor.trajectorySamples)
        {
            samplesArr.append(QJsonObject{
                {"tau", s.tau},
                {"day", s.sampleDay},
                {"realizedHardLedgerDeltaMilli", static_cast<qint64>(s.realizedHardLedgerDelta)},
                {"markToMarketQMilli", static_cast<qint64>(s.markToMarketQ)},
            });
        }

        const qint32 settledDay = m_pMap != nullptr ? m_pMap->getCurrentDay() : (anchor.anchorDay + elapsedTurns);
        QJsonObject rec{
            {"event", QStringLiteral("CREEDFISH_COACH_HORIZON_MATURITY")},
            {"anchorDay", anchor.anchorDay},
            {"settledDay", settledDay},
            {"player", anchor.playerId},
            {"horizonTurns", anchor.horizonTurns},
            {"elapsedTurns", elapsedTurns},
            {"settledByVictory", settledByVictory},
            {"winningTeam", winningTeam},
            {"wonBeforeHorizon", wonBeforeHorizon},
            {"hadHumanOverride", anchor.hadHumanOverride},
            {"humanOverrideCount", anchor.humanOverrideCount},
            {"overrideSummary", anchor.overrideSummary},
            {"startLedgerEMilli", static_cast<qint64>(anchor.startLedgerE)},
            {"expectedGainCfMilli", static_cast<qint64>(anchor.expectedGainCf)},
            {"expectedHorizonGainCfMilli", static_cast<qint64>(anchor.expectedGainCf)},
            {"expectedHorizonGainHumanMilli", static_cast<qint64>(anchor.expectedGainHuman)},
            {"realizedCapitalAttritionMilli", static_cast<qint64>(realizedCapitalAttritionMilli)},
            {"realizedNetIncomeMilli", static_cast<qint64>(realizedNetIncomeMilli)},
            {"actualRealizedGainAtMaturityMilli", static_cast<qint64>(finalHardLedgerDelta)},
            {"normalizedRealizedGainAtMaturityMilli", static_cast<qint64>(normalizedHardDelta)},
            {"horizonSurpriseVsHumanPredMilli", static_cast<qint64>(surpriseVsHuman)},
            {"horizonSurpriseVsCfPredMilli", static_cast<qint64>(surpriseVsCf)},
            {"verdict", verdict},
            {"trajectorySamples", samplesArr},
            {"frontTakeoverSummary", buildFrontTakeoverSummaryJson(anchor)},
        };
        appendCoachJsonl(rec);
    }

    void CreedfishCoach::appendCoachJsonl(const QJsonObject & record) const
    {
        const QString path = Settings::getInstance()->getUserPath() + QStringLiteral("coordinated-ai-coach.jsonl");
        if (!appendTraceRecords(path, {QString::fromUtf8(QJsonDocument(record).toJson(QJsonDocument::Compact))}))
        {
            qWarning() << "CreedfishCoach JSONL write failed:" << path;
        }
    }

    QJsonObject CreedfishCoach::scoreToJson(const UnifiedTeamScore & s)
    {
        return QJsonObject{
            {"valid", s.valid},
            {"terminalClass", static_cast<qint32>(std::get<0>(s.worstHqRank))},
            {"worstEconomicValue", static_cast<qint64>(s.worstEconomicValue)},
            {"realizedMaterial", static_cast<qint64>(s.realizedMaterial)},
            {"postReplyStock", static_cast<qint64>(s.postReplyStock)},
            {"forwardCoverage", static_cast<qint64>(s.forwardCoverage)},
            {"enemyDenial", static_cast<qint64>(s.enemyDenial)},
            {"ownCaptureRisk", static_cast<qint64>(s.ownCaptureRisk)},
            {"factoryValue", static_cast<qint64>(s.factoryValue)},
            {"transportValue", static_cast<qint64>(s.transportValue)},
            {"geodesicProgress", static_cast<qint64>(s.geodesicProgress)},
        };
    }

    QJsonObject CreedfishCoach::orderToJson(const CoordinatedAi::CoachOrder & ord)
    {
        return QJsonObject{
            {"rank", ord.executionRank},
            {"unit", ord.engineUnitId},
            {"unitType", ord.unitTypeId},
            {"actionId", ord.planned.actionId},
            {"origin", QJsonArray{ord.origin.x, ord.origin.y}},
            {"destination", QJsonArray{ord.planned.destination.x, ord.planned.destination.y}},
            {"target", QJsonArray{ord.planned.target.x, ord.planned.target.y}},
            {"targetUnit", ord.planned.targetUnitId},
        };
    }

    QJsonObject CreedfishCoach::prodPlanToJson(const CoordinatedAi::CoachPlanSnapshot & snap)
    {
        QJsonArray orderArr;
        for (const auto & ord : snap.productionPlan.orders)
        {
            orderArr.append(QJsonObject{
                {"tile", QJsonArray{ord.tile.x, ord.tile.y}},
                {"unitId", ord.unitId},
                {"cost", static_cast<qint64>(ord.cost)},
                {"utility", static_cast<qint64>(ord.utility)},
            });
        }
        return QJsonObject{
            {"valid", snap.productionValid},
            {"choseSave", snap.productionPlan.choseSave},
            {"todayUtility", static_cast<qint64>(snap.productionPlan.todayUtility)},
            {"tomorrowUtility", static_cast<qint64>(snap.productionPlan.tomorrowUtility)},
            {"totalValue", static_cast<qint64>(snap.productionPlan.totalValue)},
            {"saveOnlyValue", static_cast<qint64>(snap.productionPlan.saveOnlyValue)},
            {"spentFunds", static_cast<qint64>(snap.productionPlan.spentFunds)},
            {"orders", orderArr},
        };
    }
}

#endif
