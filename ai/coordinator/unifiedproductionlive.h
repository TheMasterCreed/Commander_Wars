#pragma once

#include "ai/coordinator/battlefieldknowledge.h"
#include "ai/coordinator/combatforecast.h"
#include "ai/coordinator/coordinatorcommon.h"
#include "ai/coordinator/damageoracle.h"
#include "ai/coordinator/mobilityfieldcache.h"
#include "ai/coordinator/propertystockfield.h"
#include "ai/coordinator/unifiedproduction.h"
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

class GameMap;
class Player;

namespace Coordinator
{
    struct CachedEnemyProdSnapshot
    {
        qint32 viewerPlayerId{NO_OWNER};
        qint32 enemyPlayerId{NO_OWNER};
        std::uint64_t inputFingerprint{0};
        ProductionModelInput input;
        std::vector<TilePoint> openWave0Tiles;
        std::vector<TilePoint> ownSiteTiles;
        MilliFunds wave0Budget{0};
        MilliFunds income{0};
        bool hasSideWork{false};
        std::int64_t cachedSideBudget{0};
        std::int64_t requiredWaveSideBudget{0};
        bool anyWaveBudgetExhausted{false};
        std::int64_t waveWorkUsed{0};
        std::shared_ptr<UnifiedProductionModel> model0;
        ProductionPlan plan0;
        std::vector<ProductionPlan> tauPlans;
        std::vector<MilliFunds> rolledCap;
        MilliFunds liveBase{0};
        bool hasBlockDenial{false};
        bool blockDenialBudgetExhausted{false};
        std::int64_t requiredBlockSideBudget{0};
        std::int64_t blockDenialWorkUsed{0};
        std::vector<std::uint8_t> blockDenialSiteFlags;
        std::vector<std::pair<TilePoint, MilliFunds>> blockDenialEntries;
    };

    class EnemyProdRolloutCache
    {
    public:
        void clear();
        bool empty() const;
        std::vector<CachedEnemyProdSnapshot> & entries();
        const std::vector<CachedEnemyProdSnapshot> & entries() const;

    private:
        std::vector<CachedEnemyProdSnapshot> m_entries;
    };

    // Builds a live UnifiedProductionModel from the current board for any player count (2p, 3p, 4p, FFA, teams).
    UnifiedProductionModel buildLiveUnifiedProductionModel(
        GameMap & map, Player & player, const BattlefieldKnowledge & knowledge,
        MobilityFieldCache & mobilityFields, DamageOracle & oracle,
        std::span<const PropertyFacts> properties, const PropertyStockField & stockField,
        bool computeEnemyBlockDenial = true,
        std::span<const RememberedStealthEnemy> rememberedStealthEnemies = {},
        std::int64_t * workLeft = nullptr,
        EnemyProdRolloutCache * pEnemyRolloutCache = nullptr);
}
