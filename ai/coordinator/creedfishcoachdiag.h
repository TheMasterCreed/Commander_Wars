#pragma once

#ifdef COW_CREEDFISH_COACH

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <vector>

#include "ai/coordinatedai.h"

class Building;
class GameMap;
class Player;
class Unit;

namespace Coordinator
{
    enum class UnitDomain : std::uint8_t
    {
        Ground = 0,
        Air = 1,
        Naval = 2,
    };

    struct CoachUnitLedgerEntry
    {
        qint32 uniqueId{NO_UNIT};
        qint32 ownerId{NO_OWNER};
        QString unitId;
        TilePoint tile{INVALID_TILE};
        double hp{0.0};
        qint32 hpSteps{0};
        MilliFunds cost{0};
        bool inTransport{false};
        qint32 carrierUnitId{NO_UNIT};
    };

    struct CoachBuildingLedgerEntry
    {
        TilePoint tile{INVALID_TILE};
        qint32 ownerId{NO_OWNER};
        qint32 capturePoints{0};
        bool isProductionSite{false};
        bool isHq{false};
        bool isStrategicStructure{false};
        QString buildingId;
    };

    struct CoachBoardLedger
    {
        qint32 day{0};
        qint32 playerId{NO_OWNER};
        qint32 funds{0};
        bool rivalEconomyHidden{false};
        MilliFunds ownFundsMilli{0};
        MilliFunds enemyFundsMilli{0};
        std::vector<CoachUnitLedgerEntry> units;
        std::vector<CoachBuildingLedgerEntry> buildings;
        MilliFunds ownUnitCapital{0};
        MilliFunds enemyUnitCapital{0};
        MilliFunds netVisibleUnitCapital{0};
        MilliFunds netBalanceSheetE{0};
        qint32 ownUnitCount{0};
        qint32 enemyUnitCount{0};
        qint32 ownPropertyCount{0};
        qint32 enemyPropertyCount{0};
    };

    struct FrontClusterInfo
    {
        qint32 frontId{0};
        qint32 totalProperties{0};
        qint32 unownedProperties{0};
        qint32 totalProductionSites{0};
        qint32 unownedProductionSites{0};
        std::vector<TilePoint> propertyTiles;
    };

    struct FrontClusterPartition
    {
        qint32 width{0};
        qint32 height{0};
        std::vector<qint32> tileFrontId;
        std::vector<FrontClusterInfo> fronts;

        qint32 frontAt(TilePoint pt) const;
    };

    struct FerryAssignmentDiag
    {
        qint32 transportId{NO_UNIT};
        qint32 passengerId{NO_UNIT};
        qint32 targetFrontId{0};
        std::optional<qint32> walkEta;
        std::optional<qint32> ferryDropEta;
        qint32 ferryTurnsSaved{0};
    };

    struct FrontCaptureScheduleEntry
    {
        qint32 frontId{0};
        qint32 totalProperties{0};
        qint32 unownedProperties{0};
        qint32 unownedProductionSites{0};
        std::optional<qint32> earliestCaptureDay;
        std::optional<qint32> fullControlDay;
        std::vector<FerryAssignmentDiag> ferryAssignments;
    };

    struct FootprintDiagnostics
    {
        bool valid{false};
        QString unitType;
        UnitDomain unitDomain{UnitDomain::Ground};
        TilePoint dest{INVALID_TILE};

        // Direct & indirect threat, screening, chokepoint, exposure
        bool canMoveAndFire{false};
        qint32 minRange{0};
        qint32 maxRange{0};
        qint32 terrainDefenseStarsAtDest{0};
        bool onRepairBuilding{false};
        qint32 coveredBoardTilesCount{0};
        qint32 threatenedTilesCount{0};
        qint32 threatenedEnemiesCount{0};
        MilliFunds threatenedEnemyCapitalMilli{0};
        qint32 contestedPropsCoveredCount{0};
        qint32 friendlyUnitsScreenedCount{0};
        MilliFunds friendlyScreenedCapitalMilli{0};
        qint32 orthogonalPassableNeighbors{0};
        bool blocksEnemyPathToOwnPropOrIndirect{false};
        qint32 enemyStrikersReachingDestCount{0};
        MilliFunds enemyStrikersTotalCapitalMilli{0};

        // Capture phase
        bool canCapture{false};
        QString destBuildingId;
        qint32 destBuildingOwner{NO_OWNER};
        bool destIsProductionSite{false};
        bool destIsHq{false};
        bool destIsStrategicStructure{false};
        qint32 destRemainingCapPoints{0};
        qint32 abandonedPartialCapPoints{0};
        std::optional<qint32> nearestUnownedFactoryTurnSteppedEta;
        std::optional<qint32> nearestUnownedPropTurnSteppedEta;

        // Transport, cargo, resupply, staging & drops
        bool isTransporter{false};
        qint32 loadingPlace{0};
        qint32 cargoCount{0};
        std::vector<qint32> loadedPassengerIds;
        MilliFunds loadedCargoCapitalMilli{0};
        bool canResupply{false};
        qint32 adjacentCompatibleCappersOrCargo{0};
        qint32 adjacentResuppliedAlliesCount{0};
        MilliFunds resuppliedAlliesCapitalMilli{0};
        std::optional<qint32> minTurnSteppedEtaToUnownedFront;
        std::optional<qint32> passengerWalkEtaToNearestUnownedProp;
        std::optional<qint32> transportDropEtaToNearestUnownedProp;
        qint32 ferryTurnsSaved{0};
        std::vector<TilePoint> dropTilesSelected;
        std::optional<qint32> droppedPassengerTurnSteppedEtaToTargetProp;
        qint32 dropTileEnemyStrikersCount{0};
        std::optional<qint32> turnSteppedEtaFromDestToNearestFriendlyCapper;
        std::optional<qint32> turnSteppedEtaFromDestToNearestOpenFactory;
        bool onChokepointOrExposedCoast{false};
    };

    struct DomainWaveSummary
    {
        qint32 safeStagedCount{0};
        MilliFunds safeStagedCapitalMilli{0};
        qint32 exposedCount{0};
        MilliFunds exposedCapitalMilli{0};
    };

    struct TeamPhaseSummary
    {
        bool valid{false};
        DomainWaveSummary groundWave;
        DomainWaveSummary airWave;
        DomainWaveSummary navalWave;
        qint32 maxSynchronizedWaveUnitsOnTargetCluster{0};
        MilliFunds synchronizedWaveCapitalMilli{0};
        std::optional<qint32> topTargetFrontId;

        qint32 transportsInThreatTotal{0};
        qint32 transportsEscortedCount{0};
        qint32 transportsUnescortedCount{0};
        MilliFunds transportsUnescortedCapitalMilli{0};
        qint32 highValueStrikeInThreatTotal{0};
        qint32 highValueStrikeEscortedCount{0};
        qint32 highValueStrikeUnescortedCount{0};
        MilliFunds highValueStrikeUnescortedCapitalMilli{0};
    };

    bool isStrategicBuilding(Building* pBuilding);

    FrontClusterPartition buildFrontClusterPartition(GameMap* pMap, Player* pPlayer,
                                                     const CoachBoardLedger & ledger,
                                                     bool forEnemy = false);

    FootprintDiagnostics computeFootprintDiagnostics(
        GameMap* pMap, Player* pPlayer, Unit* pUnit, TilePoint dest,
        const QString & actionId, qint32 capturePointsLimit,
        std::span<const PlannedUnloadStep> plannedUnloadSteps,
        const CoachBoardLedger & ledger);

    void enrichUnloadDropDiagnostics(GameMap* pMap, Player* pPlayer,
                                     const std::vector<qint32> & droppedUnitIds,
                                     const CoachBoardLedger & afterLedger,
                                     FootprintDiagnostics & diag);

    std::vector<FrontCaptureScheduleEntry> computeFrontCaptureSchedule(
        GameMap* pMap, Player* pPlayer, qint32 currentDay, qint32 capturePointsLimit,
        const std::map<qint32, TilePoint> & unitPosOverrides,
        const CoachBoardLedger & ledger, const FrontClusterPartition & fronts,
        bool forEnemy = false);

    TeamPhaseSummary computeTeamPhaseSummary(
        GameMap* pMap, Player* pPlayer,
        const std::map<qint32, TilePoint> & unitPosOverrides,
        const CoachBoardLedger & ledger, const FrontClusterPartition & fronts,
        bool forEnemy = false);

    QJsonArray coPowerStatusToJson(Player* pPlayer);
    QJsonObject footprintDiagToJson(const FootprintDiagnostics & diag);
    QJsonArray frontScheduleToJson(const std::vector<FrontCaptureScheduleEntry> & schedule);
    QJsonObject teamPhaseSummaryToJson(const TeamPhaseSummary & summary);
}

#endif
