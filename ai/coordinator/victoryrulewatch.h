#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "ai/coordinator/combatforecast.h"
#include "ai/coordinator/coordinatorcommon.h"
#include "ai/coordinator/headquartersdefense.h"
#include "ai/coordinator/masterassignmentproblem.h"
#include "ai/coordinator/mobilityfield.h"
#include "ai/coordinator/opentacticalrefinement.h"
#include "ai/coordinator/propertystockfield.h"
#include "ai/coordinator/replypassevaluation.h"

class GameMap;

namespace Coordinator
{
    class BattlefieldKnowledge;

    struct HeadquartersWatch
    {
        TilePoint home{INVALID_TILE};
        TilePoint away{INVALID_TILE};
        std::set<int> approaching;
        std::vector<TilePoint> sites;
        int standing{NO_UNIT};
        HeadquartersTerrainTurn standingTerrain;
        std::vector<TilePoint> ownHqs;
        std::map<std::pair<int, int>, HeadquartersTerrainTurn> standingTerrainByHq;
        std::vector<TilePoint> winningEnemyHqs;
        bool hasHqVictoryRule{false};
        bool hasFirstHqRule{false};
        bool hasNoUnitsRule{false};
        bool noUnitsIgnoreWatermines{false};
        int unitsDominationThreshold{0};
        bool unitsDominationIgnoreWatermines{false};
        int ownNoUnitsStart{0};
        bool ownUnitsDomQualified{false};
        int ownUnitsDomStart{0};
        std::map<int, int> enemyNoUnitsStartBySeat;
        std::map<int, int> enemyUnitsDomStartBySeat;
        std::map<int, bool> enemyUnitsDomQualifiedBySeat;
        std::vector<std::uint8_t> isWatermine;
        int buildingLimit{0};
        bool buildingLimitTeamVictory{false};
        int ownBuildings{0};
        int maxEnemyBuildings{0};
        std::map<int, int> enemyBuildingsByKey;
        std::map<int, int> playerTeamById;
        int observerTeam{0};
        int killLimit{0};
        int ownKills{0};
        int maxEnemyKills{0};
        int coUnitLimit{0};
        int ownCoLost{0};
        int minEnemyCoLost{0};
        std::vector<std::uint8_t> isCoUnit;
        bool captureRaceFinalTurn{false};
        bool captureRaceTeamVictory{false};
        int captureRaceOwnBuildings{0};
        int captureRaceMaxEnemyBuildings{0};
        std::map<int, int> captureRaceEnemyBuildingsByKey;
        std::map<std::pair<int, int>, int> buildingOwnerByTile;
        bool turnLimitLossOnFinalTurn{false};
    };

    using CombatRank = std::tuple<TerminalClass, int, int, MilliFunds>;

    struct HqReachMemo
    {
        struct UnblockedKey
        {
            int gridIdx{-1};
            int sx{0};
            int sy{0};
            int movement{0};
            int maxActs{0};

            bool operator==(const UnblockedKey &) const = default;
        };

        struct UnblockedKeyHash
        {
            std::size_t operator()(const UnblockedKey & k) const noexcept
            {
                std::size_t h = hashCombine(0, static_cast<std::size_t>(k.gridIdx));
                h = hashCombine(h, static_cast<std::size_t>(k.sx));
                h = hashCombine(h, static_cast<std::size_t>(k.sy));
                h = hashCombine(h, static_cast<std::size_t>(k.movement));
                return hashCombine(h, static_cast<std::size_t>(k.maxActs));
            }
        };

        struct UnblockedEntry
        {
            int homeArrival{UNREACHABLE};
            std::vector<std::int8_t> activationsByCell;
        };

        int width{0};
        int height{0};
        TilePoint home{INVALID_TILE};
        std::vector<TilePoint> allGridTiles;
        std::vector<TilePoint> homeTargets;
        ActivationField reach;
        std::unordered_map<UnblockedKey, UnblockedEntry, UnblockedKeyHash> unblockedCache;
        std::vector<TilePoint> blockersBuf;
        std::vector<TilePoint> beforeCacheBuf;
        std::vector<std::uint8_t> spentBuf;
        std::vector<std::uint8_t> actorSeenBuf;

        HqReachMemo(int w, int h, TilePoint hqHome);

        const UnblockedEntry & getUnblocked(int gridIdx, const MobilityCostGrid & grid,
                                            TilePoint start, int movement, int maxActs);
        int arrivalWithBlockers(int gridIdx, const MobilityCostGrid & grid,
                                TilePoint start, int movement, int maxActs,
                                bool ignoresCollision, const std::vector<TilePoint> & blockers);
    };

    HeadquartersWatch buildHeadquartersWatch(GameMap & map, const BattlefieldKnowledge & knowledge,
                                             const CombatTerrain & terrain);

    std::optional<CombatRank> unifiedHqRank(
        const HeadquartersWatch & watch, const CombatTerrain & terrain,
        const BattlefieldKnowledge & knowledge, const MasterAssignmentProblem & problem,
        const PropertyStockField & field, const ReplyPassEvaluation & eval,
        HqReachMemo * reachMemo = nullptr, std::int64_t * workLeftOverride = nullptr);
}
