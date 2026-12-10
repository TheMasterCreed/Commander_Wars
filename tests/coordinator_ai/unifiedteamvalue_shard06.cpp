#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/unifiedteamvalue_common.h"

namespace UnifiedTeamValueTests
{
    ProductionUnitTemplate makeAvTmpl(const QString & id, MilliFunds cost, int move, int minR, int maxR, int ammo,
                                      bool moveFire, bool cap, const std::vector<double> & vsTmpl)
    {
        ProductionUnitTemplate t;
        t.unitId = id;
        t.cost = cost;
        t.movementPoints = move;
        t.minRange = minR;
        t.maxRange = maxR;
        t.maxAmmo = ammo;
        t.canMoveAndFire = moveFire;
        t.canCapture = cap;
        t.captureRate = cap ? UNIT_HP_STEPS : 0;
        t.hasWeapons = true;
        t.gridId = 0;
        t.baseDamageVsTemplate = vsTmpl;
        return t;
    }

    std::vector<ProductionUnitTemplate> buildAv20Templates()
    {
        constexpr MilliFunds AV20_INF_COST = 1'000'000;
        constexpr MilliFunds AV20_MECH_COST = 3'000'000;
        constexpr MilliFunds AV20_RECON_COST = 4'000'000;
        constexpr MilliFunds AV20_ARTY_COST = 6'000'000;
        constexpr MilliFunds AV20_TANK_COST = 7'000'000;
        constexpr MilliFunds AV20_FLAK_COST = 8'000'000;
        constexpr MilliFunds AV20_MD_COST = 16'000'000;
        constexpr MilliFunds AV20_NEO_COST = 22'000'000;
        constexpr MilliFunds AV20_MEGA_COST = 28'000'000;
            std::vector<ProductionUnitTemplate> avTmpls{
                makeAvTmpl(QStringLiteral("INFANTRY"), AV20_INF_COST, 3, 1, 1, 0, true, true,
                           {55.0, 45.0, 12.0, 15.0, 5.0, 5.0, 1.0, 1.0, 1.0}),
                makeAvTmpl(QStringLiteral("MECH"), AV20_MECH_COST, 2, 1, 1, 3, true, true,
                           {65.0, 55.0, 85.0, 70.0, 55.0, 65.0, 15.0, 15.0, 10.0}),
                makeAvTmpl(QStringLiteral("RECON"), AV20_RECON_COST, 8, 1, 1, 0, true, false,
                           {70.0, 65.0, 35.0, 45.0, 6.0, 4.0, 1.0, 1.0, 1.0}),
                makeAvTmpl(QStringLiteral("ARTILLERY"), AV20_ARTY_COST, 5, 2, 3, 9, false, false,
                           {90.0, 85.0, 80.0, 75.0, 70.0, 75.0, 45.0, 40.0, 25.0}),
                makeAvTmpl(QStringLiteral("LIGHT_TANK"), AV20_TANK_COST, 6, 1, 1, 9, true, false,
                           {75.0, 70.0, 85.0, 70.0, 55.0, 65.0, 15.0, 15.0, 10.0}),
                makeAvTmpl(QStringLiteral("FLAK"), AV20_FLAK_COST, 6, 1, 1, 9, true, false,
                           {105.0, 105.0, 60.0, 50.0, 25.0, 45.0, 10.0, 5.0, 1.0}),
                makeAvTmpl(QStringLiteral("MD_TANK"), AV20_MD_COST, 5, 1, 1, 8, true, false,
                           {105.0, 95.0, 105.0, 105.0, 85.0, 105.0, 55.0, 45.0, 25.0}),
                makeAvTmpl(QStringLiteral("NEOTANK"), AV20_NEO_COST, 6, 1, 1, 8, true, false,
                           {125.0, 115.0, 125.0, 115.0, 105.0, 115.0, 75.0, 55.0, 35.0}),
                makeAvTmpl(QStringLiteral("MEGATANK"), AV20_MEGA_COST, 4, 1, 1, 3, true, false,
                           {135.0, 125.0, 195.0, 195.0, 180.0, 195.0, 125.0, 115.0, 65.0}),
            };
            // Enemies: 0:Projected LIGHT_TANK(7M at (12,16)), 1:Enemy INF(1M at (5,13)), 2:Enemy INF(1M at (11,14)).
            const std::array<int, 3> enemyTmplIdx{4, 0, 0};
            for (auto & t : avTmpls)
            {
                t.baseDamageVsEnemy.resize(3);
                t.returnDamageFromEnemy.resize(3);
                t.enemyFirstStrikeVsMe.resize(3);
                t.counterDamageWhenStruck.resize(3);
                const std::size_t selfIdx = static_cast<std::size_t>(&t - avTmpls.data());
                for (std::size_t ei = 0; ei < 3; ++ei)
                {
                    const auto & et = avTmpls[static_cast<std::size_t>(enemyTmplIdx[ei])];
                    t.baseDamageVsEnemy[ei] = t.baseDamageVsTemplate[static_cast<std::size_t>(enemyTmplIdx[ei])];
                    t.enemyFirstStrikeVsMe[ei] = et.baseDamageVsTemplate[selfIdx];
                    t.returnDamageFromEnemy[ei] =
                        (t.canMoveAndFire && et.canMoveAndFire) ? et.baseDamageVsTemplate[selfIdx] : 0.0;
                    t.counterDamageWhenStruck[ei] =
                        (t.canMoveAndFire && et.canMoveAndFire) ? t.baseDamageVsEnemy[ei] : 0.0;
                }
            }
        return avTmpls;
    }

    KnownUnit makeKnown(TilePoint t, int owner, int mv, int minR, int maxR, bool weapons, bool moveFire, bool air)
    {
        KnownUnit ku;
        ku.x = t.x;
        ku.y = t.y;
        ku.ownerId = owner;
        ku.hpRounded = UNIT_HP_STEPS;
        ku.hasWeapons = weapons;
        ku.canFire = weapons;
        ku.canMoveAndFire = moveFire;
        ku.ignoresUnitCollision = air;
        ku.minRange = minR;
        ku.maxRange = maxR;
        ku.movementPoints = mv;
        return ku;
    }

    CombatPawn makePawn(qint32 eid, TilePoint t, int mv, MilliFunds cost, bool enemy, bool air, int gridId, int travGrid)
    {
        CombatPawn cp;
        cp.present = true;
        cp.enemy = enemy;
        cp.ignoresCollision = air;
        cp.tile = t;
        cp.movement = mv;
        cp.grid = gridId;
        cp.travelGrid = travGrid;
        cp.engineUnitId = eid;
        cp.realHp = static_cast<double>(UNIT_HP_STEPS);
        cp.replacementCost = cost;
        return cp;
    }

    CandidateBundle makePosCand(int uIdx, TilePoint orig, TilePoint dest, MilliFunds uCost)
    {
        CandidateBundle b;
        b.bundle.unitId = uIdx;
        b.bundle.origin = orig;
        b.bundle.destination = dest;
        b.bundle.path = orig == dest ? std::vector<TilePoint>{orig} : std::vector<TilePoint>{orig, dest};
        b.valuation.valid = true;
        b.actor.hpSteps = UNIT_HP_STEPS;
        b.actor.replacementCost = uCost;
        auto tf = std::make_shared<ReplyTileFacts>();
        tf->target = dest;
        auto rf = std::make_shared<ReplyFacts>();
        rf->tile = tf;
        rf->actorRealHp = static_cast<double>(UNIT_HP_STEPS);
        b.replyFacts = rf;
        return b;
    }

    ProductionModelInput buildAv20D6Input()
    {
            constexpr int AV20_W = 20;
            constexpr int AV20_H = 20;
            constexpr int AV20_HORIZON = 10;
            constexpr MilliFunds AV20_INF_COST = 1'000'000;
            constexpr MilliFunds AV20_MECH_COST = 3'000'000;
            constexpr MilliFunds AV20_RECON_COST = 4'000'000;
            constexpr MilliFunds AV20_ARTY_COST = 6'000'000;
            constexpr MilliFunds AV20_TANK_COST = 7'000'000;
            constexpr MilliFunds AV20_FLAK_COST = 8'000'000;
            constexpr MilliFunds AV20_MD_COST = 16'000'000;
            constexpr MilliFunds AV20_NEO_COST = 22'000'000;
            constexpr MilliFunds AV20_MEGA_COST = 28'000'000;
            constexpr MilliFunds AV20_CITY_INC = 1'000'000;

            MobilityCostGrid av20Grid(AV20_W, AV20_H);
            for (int y = 0; y < AV20_H; ++y)
                for (int x = 0; x < AV20_W; ++x)
                    av20Grid.setTileCost(x, y, 1);
            const std::vector<ProductionUnitTemplate> avTmpls = buildAv20Templates();
            ProductionModelInput avD5;
            avD5.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            avD5.width = AV20_W;
            avD5.height = AV20_H;
            avD5.horizonTurns = AV20_HORIZON;
            avD5.currentFunds = 11'000'000;
            avD5.nextTurnIncome = 9'000'000;
            avD5.friendlyDirectCapital = AV20_RECON_COST;
            avD5.totalFriendlyCombatCapital = AV20_RECON_COST;
            avD5.friendlyCombatUnitCount = 1;
            avD5.friendlyScreenBodies = 8;
            avD5.enemyDirectCapital = AV20_TANK_COST;
            avD5.totalEnemyCombatCapital = AV20_TANK_COST;
            avD5.enemyDirectCount = 1;
            avD5.grids.push_back(av20Grid);
            avD5.enemies = {
                ProductionEnemyUnit{.tile = {12, 16}, .replacementCost = AV20_TANK_COST,
                                    .hp = static_cast<double>(UNIT_HP_STEPS), .movementPoints = 6,
                                    .canMoveAndFire = true, .isProjected = true},
                ProductionEnemyUnit{.tile = {5, 13}, .replacementCost = AV20_INF_COST,
                                    .hp = static_cast<double>(UNIT_HP_STEPS), .movementPoints = 3,
                                    .canMoveAndFire = true, .canCapture = true, .captureRate = UNIT_HP_STEPS},
                ProductionEnemyUnit{.tile = {11, 14}, .replacementCost = AV20_INF_COST,
                                    .hp = static_cast<double>(UNIT_HP_STEPS), .movementPoints = 3,
                                    .canMoveAndFire = true, .canCapture = true, .captureRate = UNIT_HP_STEPS},
            };
            avD5.properties = {
                ProductionCapturableProperty{.tile = {1, 2}, .income = AV20_CITY_INC, .owner = OwnerSign::Neutral, .claimedTurn = 3},
                ProductionCapturableProperty{.tile = {5, 2}, .income = AV20_CITY_INC, .owner = OwnerSign::Neutral, .claimedTurn = 4},
                ProductionCapturableProperty{.tile = {15, 1}, .income = AV20_CITY_INC, .owner = OwnerSign::Neutral, .claimedTurn = 4},
                ProductionCapturableProperty{.tile = {8, 8}, .income = AV20_CITY_INC, .owner = OwnerSign::Neutral, .claimedTurn = AV20_HORIZON},
                ProductionCapturableProperty{.tile = {15, 9}, .income = AV20_CITY_INC, .owner = OwnerSign::Neutral, .claimedTurn = AV20_HORIZON},
            };
            avD5.templates = avTmpls;
            const std::vector<int> allTmplIdx{0, 1, 2, 3, 4, 5, 6, 7, 8};
            avD5.sites = {
                UnifiedProductionSite{.tile = {2, 4}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = allTmplIdx},
                UnifiedProductionSite{.tile = {7, 3}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = allTmplIdx},
                UnifiedProductionSite{.tile = {17, 3}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = allTmplIdx},
                UnifiedProductionSite{.tile = {2, 16}, .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = allTmplIdx, .ownerAvailableFunds = 9'000'000},
                UnifiedProductionSite{.tile = {12, 16}, .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = allTmplIdx, .ownerAvailableFunds = 9'000'000},
                UnifiedProductionSite{.tile = {17, 15}, .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = allTmplIdx, .ownerAvailableFunds = 9'000'000},
            };
            ProductionModelInput avD6 = avD5;
            avD6.currentFunds = 17'000'000;
            avD6.nextTurnIncome = 10'000'000;
            for (auto & p : avD6.properties)
                p.claimedTurn = 3;
            for (auto & s : avD6.sites)
            {
                if (s.owner == OwnerSign::Enemy)
                    s.ownerAvailableFunds = 14'000'000;
            }
            return avD6;
    }

    void runShard06(ExpectFn expect)
    {
        // 32. Amber Valley 20x20 live reproduction: equal-cost/reach opponent counter-exposure avoids hoarding for MEGATANK or spamming 3x INFANTRY on Days 5-6.
        {
            constexpr int AV20_W = 20;
            constexpr int AV20_H = 20;
            constexpr int AV20_HORIZON = 10;
            constexpr MilliFunds AV20_INF_COST = 1'000'000;
            constexpr MilliFunds AV20_MECH_COST = 3'000'000;
            constexpr MilliFunds AV20_RECON_COST = 4'000'000;
            constexpr MilliFunds AV20_ARTY_COST = 6'000'000;
            constexpr MilliFunds AV20_TANK_COST = 7'000'000;
            constexpr MilliFunds AV20_FLAK_COST = 8'000'000;
            constexpr MilliFunds AV20_MD_COST = 16'000'000;
            constexpr MilliFunds AV20_NEO_COST = 22'000'000;
            constexpr MilliFunds AV20_MEGA_COST = 28'000'000;
            constexpr MilliFunds AV20_CITY_INC = 1'000'000;

            MobilityCostGrid av20Grid(AV20_W, AV20_H);
            for (int y = 0; y < AV20_H; ++y)
                for (int x = 0; x < AV20_W; ++x)
                    av20Grid.setTileCost(x, y, 1);

            auto makeAvTmpl = [&](const QString & id, MilliFunds cost, int move, int minR, int maxR, int ammo,
                                  bool moveFire, bool cap, const std::vector<double> & vsTmpl) {
                ProductionUnitTemplate t;
                t.unitId = id;
                t.cost = cost;
                t.movementPoints = move;
                t.minRange = minR;
                t.maxRange = maxR;
                t.maxAmmo = ammo;
                t.canMoveAndFire = moveFire;
                t.canCapture = cap;
                t.captureRate = cap ? UNIT_HP_STEPS : 0;
                t.hasWeapons = true;
                t.gridId = 0;
                t.baseDamageVsTemplate = vsTmpl;
                return t;
            };
            // Indices: 0:INF, 1:MECH, 2:RECON, 3:ARTY, 4:LIGHT_TANK, 5:FLAK, 6:MD_TANK, 7:NEOTANK, 8:MEGATANK.
            std::vector<ProductionUnitTemplate> avTmpls{
                makeAvTmpl(QStringLiteral("INFANTRY"), AV20_INF_COST, 3, 1, 1, 0, true, true,
                           {55.0, 45.0, 12.0, 15.0, 5.0, 5.0, 1.0, 1.0, 1.0}),
                makeAvTmpl(QStringLiteral("MECH"), AV20_MECH_COST, 2, 1, 1, 3, true, true,
                           {65.0, 55.0, 85.0, 70.0, 55.0, 65.0, 15.0, 15.0, 10.0}),
                makeAvTmpl(QStringLiteral("RECON"), AV20_RECON_COST, 8, 1, 1, 0, true, false,
                           {70.0, 65.0, 35.0, 45.0, 6.0, 4.0, 1.0, 1.0, 1.0}),
                makeAvTmpl(QStringLiteral("ARTILLERY"), AV20_ARTY_COST, 5, 2, 3, 9, false, false,
                           {90.0, 85.0, 80.0, 75.0, 70.0, 75.0, 45.0, 40.0, 25.0}),
                makeAvTmpl(QStringLiteral("LIGHT_TANK"), AV20_TANK_COST, 6, 1, 1, 9, true, false,
                           {75.0, 70.0, 85.0, 70.0, 55.0, 65.0, 15.0, 15.0, 10.0}),
                makeAvTmpl(QStringLiteral("FLAK"), AV20_FLAK_COST, 6, 1, 1, 9, true, false,
                           {105.0, 105.0, 60.0, 50.0, 25.0, 45.0, 10.0, 5.0, 1.0}),
                makeAvTmpl(QStringLiteral("MD_TANK"), AV20_MD_COST, 5, 1, 1, 8, true, false,
                           {105.0, 95.0, 105.0, 105.0, 85.0, 105.0, 55.0, 45.0, 25.0}),
                makeAvTmpl(QStringLiteral("NEOTANK"), AV20_NEO_COST, 6, 1, 1, 8, true, false,
                           {125.0, 115.0, 125.0, 115.0, 105.0, 115.0, 75.0, 55.0, 35.0}),
                makeAvTmpl(QStringLiteral("MEGATANK"), AV20_MEGA_COST, 4, 1, 1, 3, true, false,
                           {135.0, 125.0, 195.0, 195.0, 180.0, 195.0, 125.0, 115.0, 65.0}),
            };
            // Enemies: 0:Projected LIGHT_TANK(7M at (12,16)), 1:Enemy INF(1M at (5,13)), 2:Enemy INF(1M at (11,14)).
            const std::array<int, 3> enemyTmplIdx{4, 0, 0};
            for (auto & t : avTmpls)
            {
                t.baseDamageVsEnemy.resize(3);
                t.returnDamageFromEnemy.resize(3);
                t.enemyFirstStrikeVsMe.resize(3);
                t.counterDamageWhenStruck.resize(3);
                const std::size_t selfIdx = static_cast<std::size_t>(&t - avTmpls.data());
                for (std::size_t ei = 0; ei < 3; ++ei)
                {
                    const auto & et = avTmpls[static_cast<std::size_t>(enemyTmplIdx[ei])];
                    t.baseDamageVsEnemy[ei] = t.baseDamageVsTemplate[static_cast<std::size_t>(enemyTmplIdx[ei])];
                    t.enemyFirstStrikeVsMe[ei] = et.baseDamageVsTemplate[selfIdx];
                    t.returnDamageFromEnemy[ei] =
                        (t.canMoveAndFire && et.canMoveAndFire) ? et.baseDamageVsTemplate[selfIdx] : 0.0;
                    t.counterDamageWhenStruck[ei] =
                        (t.canMoveAndFire && et.canMoveAndFire) ? t.baseDamageVsEnemy[ei] : 0.0;
                }
            }

            ProductionModelInput avD5;
            avD5.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            avD5.width = AV20_W;
            avD5.height = AV20_H;
            avD5.horizonTurns = AV20_HORIZON;
            avD5.currentFunds = 11'000'000;
            avD5.nextTurnIncome = 9'000'000;
            avD5.friendlyDirectCapital = AV20_RECON_COST;
            avD5.totalFriendlyCombatCapital = AV20_RECON_COST;
            avD5.friendlyCombatUnitCount = 1;
            avD5.friendlyScreenBodies = 8;
            avD5.enemyDirectCapital = AV20_TANK_COST;
            avD5.totalEnemyCombatCapital = AV20_TANK_COST;
            avD5.enemyDirectCount = 1;
            avD5.grids.push_back(av20Grid);
            avD5.enemies = {
                ProductionEnemyUnit{.tile = {12, 16}, .replacementCost = AV20_TANK_COST,
                                    .hp = static_cast<double>(UNIT_HP_STEPS), .movementPoints = 6,
                                    .canMoveAndFire = true, .isProjected = true},
                ProductionEnemyUnit{.tile = {5, 13}, .replacementCost = AV20_INF_COST,
                                    .hp = static_cast<double>(UNIT_HP_STEPS), .movementPoints = 3,
                                    .canMoveAndFire = true, .canCapture = true, .captureRate = UNIT_HP_STEPS},
                ProductionEnemyUnit{.tile = {11, 14}, .replacementCost = AV20_INF_COST,
                                    .hp = static_cast<double>(UNIT_HP_STEPS), .movementPoints = 3,
                                    .canMoveAndFire = true, .canCapture = true, .captureRate = UNIT_HP_STEPS},
            };
            avD5.properties = {
                ProductionCapturableProperty{.tile = {1, 2}, .income = AV20_CITY_INC, .owner = OwnerSign::Neutral, .claimedTurn = 3},
                ProductionCapturableProperty{.tile = {5, 2}, .income = AV20_CITY_INC, .owner = OwnerSign::Neutral, .claimedTurn = 4},
                ProductionCapturableProperty{.tile = {15, 1}, .income = AV20_CITY_INC, .owner = OwnerSign::Neutral, .claimedTurn = 4},
                ProductionCapturableProperty{.tile = {8, 8}, .income = AV20_CITY_INC, .owner = OwnerSign::Neutral, .claimedTurn = AV20_HORIZON},
                ProductionCapturableProperty{.tile = {15, 9}, .income = AV20_CITY_INC, .owner = OwnerSign::Neutral, .claimedTurn = AV20_HORIZON},
            };
            avD5.templates = avTmpls;
            const std::vector<int> allTmplIdx{0, 1, 2, 3, 4, 5, 6, 7, 8};
            avD5.sites = {
                UnifiedProductionSite{.tile = {2, 4}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = allTmplIdx},
                UnifiedProductionSite{.tile = {7, 3}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = allTmplIdx},
                UnifiedProductionSite{.tile = {17, 3}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = allTmplIdx},
                UnifiedProductionSite{.tile = {2, 16}, .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = allTmplIdx, .ownerAvailableFunds = 9'000'000},
                UnifiedProductionSite{.tile = {12, 16}, .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = allTmplIdx, .ownerAvailableFunds = 9'000'000},
                UnifiedProductionSite{.tile = {17, 15}, .owner = OwnerSign::Enemy, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = allTmplIdx, .ownerAvailableFunds = 9'000'000},
            };

            const std::array<TilePoint, 3> avOwnSites{TilePoint{2, 4}, TilePoint{7, 3}, TilePoint{17, 3}};
            UnifiedProductionModel avD5Model(avD5);
            const ProductionPlan avPlanD5 = avD5Model.planBuilds(avOwnSites, avD5.currentFunds);
            const bool avD5HasArmorOrRecon = std::ranges::any_of(avPlanD5.orders, [](const ProductionBuildOrder & o) {
                return o.unitId == QStringLiteral("LIGHT_TANK") || o.unitId == QStringLiteral("RECON");
            });
            const int avD5Inf = std::ranges::count_if(avPlanD5.orders, [](const ProductionBuildOrder & o) {
                return o.unitId == QStringLiteral("INFANTRY");
            });
            expect(!avPlanD5.choseSave && avPlanD5.orders.size() == 3 && avD5HasArmorOrRecon && avD5Inf <= 2,
                   "Amber Valley 20x20 Day 5 test: spends across all 3 factories with RECON/LIGHT_TANK instead of hoarding or spamming 3x INFANTRY");

            ProductionModelInput avD5Claimed = avD5;
            for (auto & p : avD5Claimed.properties)
                p.claimedTurn = 4;
            UnifiedProductionModel avD5ClaimedModel(avD5Claimed);
            const ProductionPlan avPlanD5Claimed = avD5ClaimedModel.planBuilds(avOwnSites, avD5Claimed.currentFunds);
            const bool avD5ClaimedHasTank = std::ranges::any_of(avPlanD5Claimed.orders, [](const ProductionBuildOrder & o) {
                return o.unitId == QStringLiteral("LIGHT_TANK");
            });
            expect(avD5ClaimedHasTank,
                   "Amber Valley 20x20 Day 5 claimed-cities test: buys LIGHT_TANK immediately");

            ProductionModelInput avD6 = avD5;
            avD6.currentFunds = 17'000'000;
            avD6.nextTurnIncome = 10'000'000;
            for (auto & p : avD6.properties)
                p.claimedTurn = 3;
            for (auto & s : avD6.sites)
            {
                if (s.owner == OwnerSign::Enemy)
                    s.ownerAvailableFunds = 14'000'000;
            }
            UnifiedProductionModel avD6Model(avD6);
            const ProductionPlan avPlanD6 = avD6Model.planBuilds(avOwnSites, avD6.currentFunds);
            const bool avD6HasArmor = std::ranges::any_of(avPlanD6.orders, [](const ProductionBuildOrder & o) {
                return o.unitId == QStringLiteral("LIGHT_TANK") || o.unitId == QStringLiteral("MD_TANK");
            });
            expect(avD6HasArmor && avPlanD6.spentFunds >= 14'000'000,
                   "Amber Valley 20x20 Day 6 test: invests funds into armor instead of spending 3k on INFANTRY to save for MEGATANK");

            // 33. Section 13 special actions: Silos, Lasers, Crystals, and Black Hole Factory zero-cost doors.
            {
                constexpr int SPECIAL_MAP_DIM = 10;
                constexpr TilePoint SILO_ACTOR_ORIGIN{0, 0};
                constexpr TilePoint SILO_PAD{2, 0};
                constexpr MilliFunds INF_COST = 1'000'000;
                constexpr MilliFunds ARTY_COST = 6'000'000;
                constexpr MilliFunds MD_COST = 16'000'000;
                constexpr MilliFunds NEO_COST = 22'000'000;
                constexpr std::int32_t LASER_DAMAGE_STEPS = 5;
                constexpr std::int32_t CRYSTAL_HEAL_DAMAGE_STEPS = -2;
                constexpr std::int32_t DAMAGED_TANK_HP = 8;

                const std::vector<SpecialActionUnit> cluster{
                    {.tile = SILO_ACTOR_ORIGIN, .replacementCost = INF_COST, .hpSteps = UNIT_HP_STEPS, .isEnemy = false},
                    {.tile = {6, 6}, .replacementCost = MD_COST, .hpSteps = UNIT_HP_STEPS, .isEnemy = true},
                    {.tile = {7, 7}, .replacementCost = MD_COST, .hpSteps = UNIT_HP_STEPS, .isEnemy = true},
                    {.tile = {6, 7}, .replacementCost = ARTY_COST, .hpSteps = 2, .isEnemy = true},
                };
                const SiloStrikeQuote nonLethal = evaluateBestSiloStrike(
                    SPECIAL_MAP_DIM, SPECIAL_MAP_DIM, SILO_ACTOR_ORIGIN, SILO_PAD, INF_COST, UNIT_HP_STEPS,
                    cluster, false);
                const SiloStrikeQuote lethal = evaluateBestSiloStrike(
                    SPECIAL_MAP_DIM, SPECIAL_MAP_DIM, SILO_ACTOR_ORIGIN, SILO_PAD, INF_COST, UNIT_HP_STEPS,
                    cluster, true);
                expect(nonLethal.netValue == 10'740'000 && lethal.netValue == 10'800'000,
                       "special action silo test: cluster damage follows exact 0.1 HP non-lethal floor vs lethal kill rule");

                std::vector<SpecialActionUnit> withFriendly = cluster;
                withFriendly.push_back(
                    {.tile = {5, 6}, .replacementCost = NEO_COST, .hpSteps = UNIT_HP_STEPS, .isEnemy = false});
                const SiloStrikeQuote dodgeSplash = evaluateBestSiloStrike(
                    SPECIAL_MAP_DIM, SPECIAL_MAP_DIM, SILO_ACTOR_ORIGIN, SILO_PAD, INF_COST, UNIT_HP_STEPS,
                    withFriendly, false);
                expect(dodgeSplash.friendlyLoss == 0 && dodgeSplash.enemyLoss >= 9'600'000 &&
                           manhattanDistance(dodgeSplash.targetCenter, TilePoint{5, 6}) > UNIFIED_SILO_BLAST_RADIUS,
                       "special action silo test: shifts aim center to avoid splashing high-value friendly NEOTANK");

                constexpr int NARROW_W = 3;
                constexpr int NARROW_H = 1;
                constexpr TilePoint NARROW_ORIGIN{0, 0};
                constexpr TilePoint NARROW_SILO{1, 0};
                constexpr TilePoint NARROW_ENEMY{2, 0};
                const std::vector<SpecialActionUnit> selfSplashBoard{
                    {.tile = NARROW_ORIGIN, .replacementCost = INF_COST, .hpSteps = UNIT_HP_STEPS, .isEnemy = false},
                    {.tile = NARROW_ENEMY, .replacementCost = MD_COST, .hpSteps = UNIT_HP_STEPS, .isEnemy = true},
                };
                const SiloStrikeQuote selfSplash = evaluateBestSiloStrike(
                    NARROW_W, NARROW_H, NARROW_ORIGIN, NARROW_SILO, INF_COST, UNIT_HP_STEPS,
                    selfSplashBoard, false);
                expect(selfSplash.enemyLoss == 4'800'000 && selfSplash.friendlyLoss == 300'000 &&
                           selfSplash.netValue == 4'500'000,
                       "special action silo test: deducts launching unit self-splash on silo tile while origin stays empty");

                const std::vector<TilePoint> laserRay{{1, 0}, {2, 0}, {3, 0}, {4, 0}};
                const std::vector<SpecialActionUnit> mixedRay{
                    {.tile = {2, 0}, .replacementCost = MD_COST, .hpSteps = UNIT_HP_STEPS, .isEnemy = false},
                    {.tile = {3, 0}, .replacementCost = AV20_TANK_COST, .hpSteps = UNIT_HP_STEPS, .isEnemy = true},
                };
                const AreaBuildingActionQuote holdLaser = evaluateAreaBuildingAction(
                    laserRay, mixedRay, LASER_DAMAGE_STEPS, GameEnums::BuildingTarget_All, false);
                const std::vector<SpecialActionUnit> clearRay{
                    {.tile = {2, 1}, .replacementCost = MD_COST, .hpSteps = UNIT_HP_STEPS, .isEnemy = false},
                    {.tile = {3, 0}, .replacementCost = AV20_TANK_COST, .hpSteps = UNIT_HP_STEPS, .isEnemy = true},
                };
                const AreaBuildingActionQuote cleanLaser = evaluateAreaBuildingAction(
                    laserRay, clearRay, LASER_DAMAGE_STEPS, GameEnums::BuildingTarget_All, false);
                expect(holdLaser.netValue < 0 && cleanLaser.netValue == 3'500'000,
                       "special action laser test: blocks friendly-fire ray until friendly unit moves clear");

                const std::vector<SpecialActionUnit> woundedTanks{
                    {.tile = {1, 0}, .replacementCost = MD_COST, .hpSteps = DAMAGED_TANK_HP, .isEnemy = false},
                    {.tile = {2, 0}, .replacementCost = MD_COST, .hpSteps = DAMAGED_TANK_HP, .isEnemy = false},
                };
                const AreaBuildingActionQuote crystal = evaluateAreaBuildingAction(
                    laserRay, woundedTanks, CRYSTAL_HEAL_DAMAGE_STEPS, GameEnums::BuildingTarget_Own, false);
                expect(crystal.netValue == 6'400'000,
                       "special action crystal test: values +2 HP area heal in exact MilliFunds");

                const QStringList doorUnits{
                    QStringLiteral("INFANTRY"), QStringLiteral("LIGHT_TANK"),
                    QStringLiteral("MD_TANK"), QStringLiteral("NEOTANK"), QStringLiteral("MEGATANK")};
                const QString doorPick = selectZeroCostDoorUnit(avD6Model, TilePoint{7, 3}, doorUnits);
                expect(doorPick != QStringLiteral("INFANTRY") && !doorPick.isEmpty(),
                       "special action black hole door test: picks heavy combat armor instead of INFANTRY when free");
            }

            // 34. Mid-turn replan: Artillery fires on enemy tank from range instead of walking into its adjacent blind spot.
            {
                constexpr int REPLAN_W = 12;
                constexpr int REPLAN_H = 12;
                constexpr int HORIZON = 10;
                constexpr int SPENT_TANK_ID = 9500;
                constexpr int ARTY_ID = 9501;
                constexpr int ENEMY_TANK_ID = 9502;
                constexpr int ENEMY_ARTY_ID = 9503;
                constexpr MilliFunds TANK_COST = 7'000'000;
                constexpr MilliFunds ARTY_COST = 6'000'000;
                constexpr TilePoint SPENT_TANK_POS{9, 9};
                constexpr TilePoint ARTY_ORIG{8, 7};
                constexpr TilePoint BLIND_SPOT_CITY{8, 10};
                constexpr TilePoint SAFE_RETREAT{7, 7};
                constexpr TilePoint NEUTRAL_CITY{8, 8};
                constexpr TilePoint ENEMY_TANK_POS{8, 9};
                constexpr TilePoint ENEMY_ARTY_POS{10, 9};
                constexpr std::int32_t WOUNDED_ARTY_HP = 2;

                MobilityCostGrid grid(REPLAN_W, REPLAN_H);
                for (int y = 0; y < REPLAN_H; ++y)
                    for (int x = 0; x < REPLAN_W; ++x)
                        grid.setTileCost(x, y, 1);
                auto localPtr = std::make_shared<CombatTerrain>();
                CombatTerrain & local = *localPtr;
                local.width = REPLAN_W;
                local.height = REPLAN_H;
                local.grids.push_back(grid);

                CombatPawn spentTank;
                spentTank.present = true;
                spentTank.grid = 0;
                spentTank.travelGrid = 0;
                spentTank.movement = 6;
                spentTank.tile = SPENT_TANK_POS;
                spentTank.engineUnitId = SPENT_TANK_ID;
                spentTank.replacementCost = TANK_COST;
                spentTank.realHp = static_cast<double>(UNIT_HP_STEPS);

                CombatPawn artyPawn;
                artyPawn.present = true;
                artyPawn.travelGrid = 0;
                artyPawn.movement = 5;
                artyPawn.tile = ARTY_ORIG;
                artyPawn.engineUnitId = ARTY_ID;
                artyPawn.replacementCost = ARTY_COST;
                artyPawn.realHp = static_cast<double>(UNIT_HP_STEPS);

                CombatPawn enemyTank;
                enemyTank.present = true;
                enemyTank.enemy = true;
                enemyTank.grid = 0;
                enemyTank.travelGrid = 0;
                enemyTank.movement = 6;
                enemyTank.tile = ENEMY_TANK_POS;
                enemyTank.engineUnitId = ENEMY_TANK_ID;
                enemyTank.replacementCost = TANK_COST;
                enemyTank.realHp = static_cast<double>(UNIT_HP_STEPS);

                CombatPawn enemyArty;
                enemyArty.present = true;
                enemyArty.enemy = true;
                enemyArty.travelGrid = 0;
                enemyArty.movement = 5;
                enemyArty.tile = ENEMY_ARTY_POS;
                enemyArty.engineUnitId = ENEMY_ARTY_ID;
                enemyArty.replacementCost = ARTY_COST;
                enemyArty.realHp = static_cast<double>(WOUNDED_ARTY_HP);

                local.units = {spentTank, artyPawn, enemyTank, enemyArty};
                local.weapon = [](int att, int def, int dist) -> double {
                    if (att == 1 && (def == 2 || def == 3) && (dist == 2 || dist == 3)) return 75.0;
                    if (att == 2 && (def == 0 || def == 1) && dist == 1) return 75.0;
                    if (att == 0 && def == 2 && dist == 1) return 55.0;
                    return 0.0;
                };
                local.ownFire = [=](int att, TilePoint from, int def, double actorHp, double, std::array<int, 2>) -> OwnFireReport {
                    if (att == 1 && def == 2 && manhattanDistance(from, ENEMY_TANK_POS) == 2)
                    {
                        return OwnFireReport{.damage = 75.0 * (actorHp / static_cast<double>(UNIT_HP_STEPS)),
                                             .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                    }
                    return OwnFireReport{};
                };

                auto obsTf = std::make_shared<ReplyTileFacts>();
                obsTf->target = SPENT_TANK_POS;
                obsTf->shooters = {ReplyShooterFacts{
                    .shooterIndex = 2, .tile = ENEMY_TANK_POS, .dayStartHpSteps = UNIT_HP_STEPS,
                    .distance = 1, .live = true, .direct = true,
                    .firingTiles = {ENEMY_TANK_POS}, .cost = TANK_COST}};
                auto obsRf = std::make_shared<ReplyFacts>();
                obsRf->tile = obsTf;
                obsRf->shots = {ReplyShotBase{.rawBase = 55.0, .withAmmo = 55.0, .counterRawBase = 55.0}};
                obsRf->actorRealHp = static_cast<double>(UNIT_HP_STEPS);
                local.observedDefenders.push_back(ObservedReplyDefender{
                    .knowledgeIndex = 0, .engineUnitId = SPENT_TANK_ID,
                    .tile = SPENT_TANK_POS, .cost = TANK_COST, .facts = obsRf, .stockRow = NO_STOCK_ROW});

                auto makeArtyMove = [&](TilePoint dest, bool enemyCanShoot) {
                    CandidateBundle b;
                    b.bundle.unitId = 1;
                    b.bundle.origin = ARTY_ORIG;
                    b.bundle.destination = dest;
                    b.bundle.path = (dest == ARTY_ORIG) ? std::vector<TilePoint>{ARTY_ORIG} : std::vector<TilePoint>{ARTY_ORIG, dest};
                    b.valuation.valid = true;
                    b.actor.hpSteps = UNIT_HP_STEPS;
                    b.actor.replacementCost = ARTY_COST;
                    auto tf = std::make_shared<ReplyTileFacts>();
                    tf->target = dest;
                    auto rf = std::make_shared<ReplyFacts>();
                    if (enemyCanShoot)
                    {
                        tf->shooters = {ReplyShooterFacts{
                            .shooterIndex = 2, .tile = ENEMY_TANK_POS, .dayStartHpSteps = UNIT_HP_STEPS,
                            .distance = 1, .live = true, .direct = true,
                            .firingTiles = {BLIND_SPOT_CITY}, .cost = TANK_COST}};
                        rf->shots = {ReplyShotBase{.rawBase = 75.0, .withAmmo = 75.0, .counterRawBase = 0.0}};
                    }
                    rf->tile = tf;
                    rf->actorRealHp = static_cast<double>(UNIT_HP_STEPS);
                    b.replyFacts = rf;
                    return b;
                };
                CandidateBundle artyWait = makeArtyMove(ARTY_ORIG, false);
                CandidateBundle artyBlindSpot = makeArtyMove(BLIND_SPOT_CITY, true);
                CandidateBundle artyRetreat = makeArtyMove(SAFE_RETREAT, false);
                CandidateBundle artyFire = makeArtyMove(ARTY_ORIG, false);
                {
                    FireFacts ff;
                    ff.targetUnitId = 2;
                    ff.targetReplacementCost = TANK_COST;
                    ff.targetHpSteps = UNIT_HP_STEPS;
                    ff.targetRealHp = static_cast<double>(UNIT_HP_STEPS);
                    ff.damageSteps = 7;
                    ff.counterSteps = 0;
                    ff.isolated = OwnFireReport{.damage = 75.0, .counter = 0.0, .weapon = 0, .counterWeapon = -1};
                    artyFire.bundle.components.push_back(fireComponent(ff));
                }

                AssignmentInput input;
                input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                input.unitLinks = {
                    {SPENT_TANK_ID, SPENT_TANK_POS},
                    {ARTY_ID, ARTY_ORIG},
                    {ENEMY_TANK_ID, ENEMY_TANK_POS},
                    {ENEMY_ARTY_ID, ENEMY_ARTY_POS},
                };
                input.actors = {
                    {1, ARTY_ID, {artyWait, artyBlindSpot, artyRetreat, artyFire}},
                };
                TurnPlan plan;
                const auto a0 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, ARTY_ID, artyWait));
                plan.claimDestination(a0, ARTY_ORIG);
                const auto order = plan.executionOrder().order;
                const std::vector<MasterActorSelection> selections{
                    {ARTY_ID, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                };
                const auto built = buildMasterAssignmentProblem(input, {
                    .sessionIdentity = 34,
                    .selections = selections,
                    .pIncumbentPlan = &plan,
                    .incumbentExecutionOrder = order,
                });
                expect(built.valid() && built.problem.has_value(), "mid-turn replan artillery test: problem builds cleanly");

                KnownUnit kSpent;
                kSpent.x = SPENT_TANK_POS.x;
                kSpent.y = SPENT_TANK_POS.y;
                kSpent.ownerId = 0;
                kSpent.hpRounded = UNIT_HP_STEPS;
                kSpent.hasMoved = true;
                kSpent.hasWeapons = true;
                kSpent.canMoveAndFire = true;
                kSpent.movementPoints = 6;
                KnownUnit kArty;
                kArty.x = ARTY_ORIG.x;
                kArty.y = ARTY_ORIG.y;
                kArty.ownerId = 0;
                kArty.hpRounded = UNIT_HP_STEPS;
                kArty.hasWeapons = true;
                kArty.minRange = 2;
                kArty.maxRange = 3;
                kArty.movementPoints = 5;
                KnownUnit kEnemyTank = kSpent;
                kEnemyTank.x = ENEMY_TANK_POS.x;
                kEnemyTank.y = ENEMY_TANK_POS.y;
                kEnemyTank.ownerId = 1;
                kEnemyTank.hasMoved = false;
                KnownUnit kEnemyArty = kArty;
                kEnemyArty.x = ENEMY_ARTY_POS.x;
                kEnemyArty.y = ENEMY_ARTY_POS.y;
                kEnemyArty.ownerId = 1;
                kEnemyArty.hpRounded = WOUNDED_ARTY_HP;
                const BattlefieldKnowledge knowledge = BattlefieldKnowledge::forTest(
                    REPLAN_W, REPLAN_H, {kSpent, kArty, kEnemyTank, kEnemyArty});

                PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                    .width = REPLAN_W,
                    .horizon = HORIZON,
                    .points = 20,
                    .rate = UNIT_HP_STEPS,
                    .movementPoints = 3,
                    .rowX = 5,
                    .carried = 0,
                    .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                    .columns = {
                        {.x = NEUTRAL_CITY.x, .income = UNIFIED_NEUTRAL_PROPERTY_INCOME, .owner = OwnerSign::Neutral},
                    },
                });
                const std::vector<PropertyFacts> props{
                    PropertyFacts{.x = NEUTRAL_CITY.x, .y = NEUTRAL_CITY.y, .ownerId = NO_OWNER, .visible = true, .baseIncome = 1000, .capturable = true},
                };
                const ReplyBoard board{.width = REPLAN_W, .height = REPLAN_H, .combat = localPtr};
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                const std::vector<int> startTeam{0};
                const auto replanRes = optimizeUnifiedTeam(
                    *built.problem, knowledge, field, props, local, board, startTeam, {}, 1, work,
                    [](const ReplyPassEvaluation &) {
                        return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                            {TerminalClass::Unresolved, 0, 0, 0}};
                    },
                    [](const ReplyPassEvaluation &) { return 0; },
                    [](std::span<const int>) { return true; });
                expect(replanRes.bestScore.valid && replanRes.bestTeam.size() == 1 && replanRes.bestTeam[0] == 3,
                       "mid-turn replan artillery test: fires on enemy tank from range instead of walking into its adjacent blind spot");
            }

            // 35. Post-audit formula invariants:
            // (a) nextTurnRepairBill deducts once at t=1 without cutting recurring nextTurnIncome;
            // (b) Undefended enemy city yields exact 2x capture swing vs neutral city with clearTurns == 0;
            // (c) firstStrikeNetTrade / enemyFirstStrikeNetThreat handle indirect fireDist and immobile Rocket counters cleanly;
            // (d) Airport/Port repair sites value damaged air/naval repair in MilliFunds.
            {
                constexpr int P_W = 6;
                constexpr int P_H = 1;
                constexpr int HORIZON = 6;
                constexpr MilliFunds INF_COST = 1'000'000;
                constexpr MilliFunds TANK_COST = 7'000'000;
                constexpr MilliFunds ROCKET_COST = 15'000'000;
                constexpr MilliFunds COPTER_COST = 9'000'000;
                constexpr MilliFunds CITY_INC = 1'000'000;

                MobilityCostGrid lineGrid(P_W, P_H);
                for (int x = 0; x < P_W; ++x)
                    lineGrid.setTileCost(x, 0, 1);

                ProductionUnitTemplate infTmpl;
                infTmpl.unitId = QStringLiteral("INFANTRY");
                infTmpl.cost = INF_COST;
                infTmpl.movementPoints = 3;
                infTmpl.minRange = 1;
                infTmpl.maxRange = 1;
                infTmpl.canMoveAndFire = true;
                infTmpl.canCapture = true;
                infTmpl.captureRate = UNIT_HP_STEPS;
                infTmpl.hasWeapons = true;
                infTmpl.gridId = 0;

                // (a) One-time repair bill preserves recurring nextTurnIncome.
                {
                    ProductionModelInput repIn;
                    repIn.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                    repIn.width = P_W;
                    repIn.height = P_H;
                    repIn.horizonTurns = HORIZON;
                    repIn.currentFunds = 6'000'000;
                    repIn.nextTurnIncome = 2'000'000;
                    repIn.nextTurnRepairBill = 1'000'000;
                    repIn.grids.push_back(lineGrid);
                    repIn.templates.push_back(infTmpl);
                    repIn.sites.push_back(UnifiedProductionSite{
                        .tile = {0, 0}, .owner = OwnerSign::Ours, .buildableTemplateIndices = {0}});
                    repIn.properties.push_back(ProductionCapturableProperty{
                        .tile = {4, 0}, .income = CITY_INC, .owner = OwnerSign::Neutral, .claimedTurn = HORIZON});
                    UnifiedProductionModel repModel(std::move(repIn));
                    expect(repModel.valid() && repModel.nextTurnIncome() == 2'000'000,
                           "repair bill conservation: recurring nextTurnIncome stays intact despite one-time tomorrow repair bill");
                }

                // (b) 2x undefended enemy-city capture swing vs neutral city (clearTurns == 0).
                {
                    auto buildCityCapModel = [&](OwnerSign ownerSign) {
                        ProductionModelInput capIn;
                        capIn.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                        capIn.width = P_W;
                        capIn.height = P_H;
                        capIn.horizonTurns = HORIZON;
                        capIn.currentFunds = INF_COST;
                        capIn.nextTurnIncome = CITY_INC;
                        capIn.grids.push_back(lineGrid);
                        capIn.templates.push_back(infTmpl);
                        capIn.sites.push_back(UnifiedProductionSite{
                            .tile = {0, 0}, .owner = OwnerSign::Ours, .buildableTemplateIndices = {0}});
                        capIn.properties.push_back(ProductionCapturableProperty{
                            .tile = {4, 0}, .income = CITY_INC, .owner = ownerSign, .claimedTurn = HORIZON});
                        capIn.friendlyCombatUnitCount = 1;
                        return UnifiedProductionModel(std::move(capIn));
                    };
                    const auto neutralModel = buildCityCapModel(OwnerSign::Neutral);
                    const auto enemyModel = buildCityCapModel(OwnerSign::Enemy);
                    const TilePoint spawn{0, 0};
                    const auto neutralPlan = neutralModel.planBuilds(std::span<const TilePoint>(&spawn, 1), INF_COST);
                    const auto enemyPlan = enemyModel.planBuilds(std::span<const TilePoint>(&spawn, 1), INF_COST);
                    expect(!neutralPlan.orders.empty() && !enemyPlan.orders.empty() &&
                               enemyPlan.orders.front().capperGain == neutralPlan.orders.front().capperGain * 2,
                           "undefended enemy city test: yields exact 2x capture swing vs neutral city with zero phantom clearTurns");
                }

                // (c) Indirect fireDist disables same-action counter and immobile Rocket never takes mobile first-strike counter.
                {
                    ProductionUnitTemplate tankTmpl = infTmpl;
                    tankTmpl.cost = TANK_COST;
                    tankTmpl.movementPoints = 6;
                    tankTmpl.canCapture = false;
                    ProductionUnitTemplate rocketTmpl = tankTmpl;
                    rocketTmpl.cost = ROCKET_COST;
                    rocketTmpl.minRange = 3;
                    rocketTmpl.maxRange = 5;
                    rocketTmpl.canMoveAndFire = false;
                    ProductionEnemyUnit eRocket{
                        .replacementCost = ROCKET_COST, .hp = UNIFIED_PROD_FULL_HP,
                        .movementPoints = 5, .minRange = 3, .maxRange = 5, .canMoveAndFire = false};
                    const double tradeVsRocket = UnifiedProductionModel::firstStrikeNetTrade(tankTmpl, eRocket, 55.0, 50.0, 1);
                    const double expectedNoCounter = (static_cast<double>(ROCKET_COST) * 5.5) / UNIFIED_PROD_FULL_HP;
                    expect(std::abs(tradeVsRocket - expectedNoCounter) < 1.0,
                           "firstStrikeNetTrade test: immobile Rocket deals zero same-action counter");
                    const double indirectTrade = UnifiedProductionModel::firstStrikeNetTrade(
                        rocketTmpl, ProductionEnemyUnit{.replacementCost = TANK_COST, .hp = UNIFIED_PROD_FULL_HP, .canMoveAndFire = true},
                        80.0, 50.0, 3);
                    const double expectedIndirect = (static_cast<double>(TANK_COST) * 8.0) / UNIFIED_PROD_FULL_HP;
                    expect(std::abs(indirectTrade - expectedIndirect) < 1.0,
                           "firstStrikeNetTrade test: indirect fireDist > 1 draws zero same-action counter");
                }

                // (d) Airport/Port repair sites value damaged Air/Naval healing on factory maps.
                {
                    constexpr int COPTER_ID = 8100;
                    auto airLocalPtr = std::make_shared<CombatTerrain>();
                    CombatTerrain & airLocal = *airLocalPtr;
                    airLocal.width = P_W;
                    airLocal.height = P_H;
                    airLocal.grids.push_back(lineGrid);
                    airLocal.canRepairOnTerrain = [](int, TilePoint site) {
                        return site == TilePoint{2, 0};
                    };
                    CombatPawn copter;
                    copter.present = true;
                    copter.grid = 0;
                    copter.travelGrid = 0;
                    copter.movement = 6;
                    copter.tile = {1, 0};
                    copter.engineUnitId = COPTER_ID;
                    copter.replacementCost = COPTER_COST;
                    copter.realHp = 7.0;
                    airLocal.units = {copter};

                    auto makeAirMove = [&](TilePoint dest) {
                        CandidateBundle b;
                        b.bundle.unitId = 0;
                        b.bundle.origin = {1, 0};
                        b.bundle.destination = dest;
                        b.bundle.path = {TilePoint{1, 0}, dest};
                        b.valuation.valid = true;
                        b.actor.hpSteps = 7;
                        b.actor.replacementCost = COPTER_COST;
                        auto tf = std::make_shared<ReplyTileFacts>();
                        tf->target = dest;
                        auto rf = std::make_shared<ReplyFacts>();
                        rf->tile = tf;
                        rf->actorRealHp = 7.0;
                        b.replyFacts = rf;
                        return b;
                    };
                    AssignmentInput airIn;
                    airIn.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                    airIn.unitLinks = {{COPTER_ID, {1, 0}}};
                    airIn.actors = {{0, COPTER_ID, {makeAirMove({1, 0}), makeAirMove({2, 0})}}};
                    TurnPlan airPlan;
                    const auto actId = airPlan.addAction(plannedActionFrom(airIn.actionIds, airIn.unitLinks, COPTER_ID, airIn.actors[0].candidates[0]));
                    airPlan.claimDestination(actId, {1, 0});
                    const auto airOrder = airPlan.executionOrder().order;
                    const std::vector<MasterActorSelection> airSel{{COPTER_ID, actId, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                    const auto builtAir = buildMasterAssignmentProblem(airIn, {
                        .sessionIdentity = 35, .selections = airSel, .pIncumbentPlan = &airPlan, .incumbentExecutionOrder = airOrder});
                    KnownUnit kCopter;
                    kCopter.x = 1;
                    kCopter.y = 0;
                    kCopter.ownerId = 0;
                    kCopter.hpRounded = 7;
                    kCopter.hasWeapons = true;
                    kCopter.canMoveAndFire = true;
                    kCopter.movementPoints = 6;
                    const BattlefieldKnowledge airKnow = BattlefieldKnowledge::forTest(P_W, P_H, {kCopter});
                    std::vector<PropertyFacts> airProps{
                        PropertyFacts{.x = 0, .y = 0, .ownerId = 0, .visible = true, .capturable = true, .canProduce = true},
                        PropertyFacts{.x = 2, .y = 0, .buildingId = QStringLiteral("AIRPORT"), .ownerId = 0, .visible = true, .capturable = true, .canProduce = true},
                    };
                    PropertyStockField airField;
                    const ReplyBoard airBoard{.width = P_W, .height = P_H, .combat = airLocalPtr};
                    std::int64_t airWork = UNIFIED_SEARCH_WORK_BUDGET;
                    airLocal.workLeft = &airWork;
                    UnifiedTeamEvaluator airEval(
                        *builtAir.problem, airKnow, airField, airProps, airLocal, airBoard, 1, airWork,
                        [](const ReplyPassEvaluation &) {
                            return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                                {TerminalClass::Unresolved, 0, 0, 0}};
                        },
                        [](const ReplyPassEvaluation &) { return 0; });
                    const auto waitAir = evaluateReplyPassPlan(*builtAir.problem, std::vector<int>{0}, airBoard);
                    const auto portAir = evaluateReplyPassPlan(*builtAir.problem, std::vector<int>{1}, airBoard);
                    expect(airEval.testRepairValue(portAir) > airEval.testRepairValue(waitAir),
                           "airport repair test: damaged Air unit earns positive repair value on owned Airport");
                }

                // (e) Terrain-heavy MobilityCostGrid vs Manhattan trap: wall blocks Manhattan-2 melee threat.
                {
                    constexpr int W_W = 5;
                    constexpr int W_H = 3;
                    constexpr int FRIENDLY_MOVE = 1;
                    constexpr int ENEMY_MOVE = 4;
                    constexpr int RIVER_COST = 4;
                    constexpr int WALL_COST = -1;
                    constexpr double MELEE_DMG = 55.0;
                    constexpr double CHIP_DMG = 20.0;
                    constexpr std::int32_t FRIENDLY_WALL_ID = 9100;
                    constexpr std::int32_t ENEMY_CHIP_ID = 9101;
                    constexpr std::int32_t ENEMY_WALL_ID = 9102;
                    constexpr TilePoint ORIGIN_F{1, 1};
                    constexpr TilePoint MOVE_F{1, 0};
                    constexpr TilePoint ORIGIN_CHIP{4, 2};
                    constexpr TilePoint ORIGIN_E{3, 0};

                    auto makeWallGrid = [&](bool openCenter) {
                        MobilityCostGrid g(W_W, W_H);
                        for (int y = 0; y < W_H; ++y)
                        {
                            for (int x = 0; x < W_W; ++x)
                            {
                                int cost = 1;
                                if (!openCenter && x == 2)
                                    cost = (y == 2) ? RIVER_COST : WALL_COST;
                                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                                    g.setCost(x, y, dir, cost);
                            }
                        }
                        return g;
                    };

                    auto runWallScenario = [&](bool openCenter, MilliFunds & outTrap) {
                        auto locPtr = std::make_shared<CombatTerrain>();
                        CombatTerrain & loc = *locPtr;
                        loc.width = W_W;
                        loc.height = W_H;
                        loc.grids.push_back(makeWallGrid(openCenter));
                        CombatPawn fPawn;
                        fPawn.present = true;
                        fPawn.enemy = false;
                        fPawn.tile = ORIGIN_F;
                        fPawn.movement = FRIENDLY_MOVE;
                        fPawn.grid = 0;
                        fPawn.engineUnitId = FRIENDLY_WALL_ID;
                        fPawn.realHp = static_cast<double>(UNIT_HP_STEPS);
                        fPawn.replacementCost = TANK_COST;
                        CombatPawn chipPawn;
                        chipPawn.present = true;
                        chipPawn.enemy = true;
                        chipPawn.tile = ORIGIN_CHIP;
                        chipPawn.movement = 0;
                        chipPawn.grid = 0;
                        chipPawn.engineUnitId = ENEMY_CHIP_ID;
                        chipPawn.realHp = static_cast<double>(UNIT_HP_STEPS);
                        chipPawn.replacementCost = TANK_COST;
                        CombatPawn ePawn;
                        ePawn.present = true;
                        ePawn.enemy = true;
                        ePawn.tile = ORIGIN_E;
                        ePawn.movement = ENEMY_MOVE;
                        ePawn.grid = 0;
                        ePawn.engineUnitId = ENEMY_WALL_ID;
                        ePawn.realHp = static_cast<double>(UNIT_HP_STEPS);
                        ePawn.replacementCost = TANK_COST;
                        loc.units = {fPawn, chipPawn, ePawn};
                        loc.weapon = [](int a, int d, int range) -> double {
                            if (a == 1 && d == 0 && range >= 2 && range <= 5)
                                return CHIP_DMG;
                            if (range == 1 && (a == 2 && d == 0))
                                return MELEE_DMG;
                            return 0.0;
                        };
                        auto makeStep = [&](TilePoint dest) {
                            CandidateBundle b;
                            b.bundle.unitId = 0;
                            b.bundle.origin = ORIGIN_F;
                            b.bundle.destination = dest;
                            b.bundle.path = (dest == ORIGIN_F)
                                ? std::vector<TilePoint>{ORIGIN_F}
                                : std::vector<TilePoint>{ORIGIN_F, dest};
                            b.valuation.valid = true;
                            b.actor.hpSteps = UNIT_HP_STEPS;
                            b.actor.replacementCost = TANK_COST;
                            auto tf = std::make_shared<ReplyTileFacts>();
                            tf->target = dest;
                            auto rf = std::make_shared<ReplyFacts>();
                            rf->tile = tf;
                            rf->actorRealHp = UNIT_HP_STEPS;
                            if (dest == MOVE_F)
                            {
                                tf->shooters.push_back(ReplyShooterFacts{
                                    .shooterIndex = 1, .tile = ORIGIN_CHIP, .dayStartHpSteps = UNIT_HP_STEPS,
                                    .distance = 3, .live = true, .cost = TANK_COST,
                                });
                                rf->shots.push_back(ReplyShotBase{.rawBase = CHIP_DMG, .withAmmo = CHIP_DMG});
                            }
                            b.replyFacts = rf;
                            return b;
                        };
                        AssignmentInput in;
                        in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                        in.unitLinks = {{FRIENDLY_WALL_ID, ORIGIN_F}, {ENEMY_CHIP_ID, ORIGIN_CHIP}, {ENEMY_WALL_ID, ORIGIN_E}};
                        in.actors = {{0, FRIENDLY_WALL_ID, {makeStep(ORIGIN_F), makeStep(MOVE_F)}}};
                        TurnPlan p;
                        const auto act = p.addAction(plannedActionFrom(in.actionIds, in.unitLinks, FRIENDLY_WALL_ID, in.actors[0].candidates[0]));
                        p.claimDestination(act, ORIGIN_F);
                        const auto ord = p.executionOrder().order;
                        const std::vector<MasterActorSelection> sel{{FRIENDLY_WALL_ID, act, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
                        const auto built = buildMasterAssignmentProblem(in, {
                            .sessionIdentity = 39, .selections = sel, .pIncumbentPlan = &p, .incumbentExecutionOrder = ord});
                        KnownUnit kf;
                        kf.x = ORIGIN_F.x;
                        kf.y = ORIGIN_F.y;
                        kf.ownerId = 0;
                        kf.hpRounded = UNIT_HP_STEPS;
                        kf.hasWeapons = true;
                        kf.canMoveAndFire = true;
                        kf.movementPoints = FRIENDLY_MOVE;
                        KnownUnit kchip = kf;
                        kchip.x = ORIGIN_CHIP.x;
                        kchip.y = ORIGIN_CHIP.y;
                        kchip.ownerId = 1;
                        kchip.movementPoints = 0;
                        kchip.minRange = 2;
                        kchip.maxRange = 5;
                        kchip.canMoveAndFire = false;
                        KnownUnit ke = kf;
                        ke.x = ORIGIN_E.x;
                        ke.y = ORIGIN_E.y;
                        ke.ownerId = 1;
                        ke.movementPoints = ENEMY_MOVE;
                        const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(W_W, W_H, {kf, kchip, ke});
                        PropertyStockField fld;
                        const ReplyBoard brd{.width = W_W, .height = W_H, .combat = locPtr};
                        std::int64_t wk = UNIFIED_SEARCH_WORK_BUDGET;
                        loc.workLeft = &wk;
                        UnifiedTeamEvaluator ev(
                            *built.problem, know, fld, {}, loc, brd, 1, wk,
                            [](const ReplyPassEvaluation &) {
                                return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                                    {TerminalClass::Unresolved, 0, 0, 0}};
                            },
                            [](const ReplyPassEvaluation &) { return 0; });
                        const auto moveEval = evaluateReplyPassPlan(*built.problem, std::vector<int>{1}, brd);
                        outTrap = ev.testFollowupTrapLoss(moveEval);
                    };

                    MilliFunds wallTrap = 0;
                    MilliFunds openTrap = 0;
                    runWallScenario(false, wallTrap);
                    runWallScenario(true, openTrap);
                    expect(wallTrap == 0 && openTrap > 0,
                           "terrain mobility test: blocked river/mountain wall has zero Manhattan-2 followup trap while open plain has > 0");
                }

                // (f) Adversarial HQ E0 screening and occupied F1 melee slot limits.
                {
                    constexpr int HQ_W = 5;
                    constexpr int HQ_H = 5;
                    constexpr int HQ_MOVE = 6;
                    constexpr int CAP_MOVE = 3;
                    constexpr int IMPASSABLE = -1;
                    constexpr double INF_DMG = 75.0;
                    constexpr double TANK_DMG = 55.0;
                    constexpr std::int32_t HQ_ID_T1 = 9200;
                    constexpr std::int32_t HQ_ID_T2 = 9201;
                    constexpr std::int32_t HQ_ID_ECAP = 9202;
                    constexpr std::int32_t HQ_ID_ESCREEN = 9203;
                    constexpr TilePoint HQ_TILE{2, 2};
                    constexpr TilePoint LEFT_ADJ{1, 2};
                    constexpr TilePoint RIGHT_ADJ{3, 2};
                    constexpr TilePoint T1_POS{0, 2};
                    constexpr TilePoint T2_POS{4, 2};
                    constexpr TilePoint ECAP_POS{2, 1};
                    constexpr TilePoint ESCREEN_POS{2, 0};

                    auto runHqScenario = [&](bool includeSecondApproachTank) {
                        MobilityCostGrid grid(HQ_W, HQ_H);
                        for (int y = 0; y < HQ_H; ++y)
                        {
                            for (int x = 0; x < HQ_W; ++x)
                            {
                                int c = 1;
                                // Seal top/bottom orthogonal squares (2,1)/(2,3) for direct armor except Infantry row (2,1).
                                if (x == 2 && y == 3)
                                    c = IMPASSABLE;
                                for (const EntryDirection d : ENTRY_DIRECTIONS)
                                    grid.setCost(x, y, d, c);
                            }
                        }
                        MobilityCostGrid eCapGrid(HQ_W, HQ_H);
                        for (int y = 0; y < HQ_H; ++y)
                            for (int x = 0; x < HQ_W; ++x)
                                for (const EntryDirection d : ENTRY_DIRECTIONS)
                                    eCapGrid.setCost(x, y, d, (x == 2 && y == 3) ? IMPASSABLE : 1);

                        auto locPtr = std::make_shared<CombatTerrain>();
                        CombatTerrain & loc = *locPtr;
                        loc.width = HQ_W;
                        loc.height = HQ_H;
                        loc.grids = {grid, eCapGrid};

                        CombatPawn f1;
                        f1.present = true;
                        f1.tile = T1_POS;
                        f1.movement = includeSecondApproachTank ? HQ_MOVE : 2;
                        f1.grid = 0;
                        f1.engineUnitId = HQ_ID_T1;
                        f1.realHp = static_cast<double>(UNIT_HP_STEPS);
                        f1.replacementCost = TANK_COST;

                        CombatPawn f2;
                        f2.present = true;
                        f2.tile = T2_POS;
                        f2.movement = includeSecondApproachTank ? HQ_MOVE : 0;
                        f2.grid = 0;
                        f2.engineUnitId = HQ_ID_T2;
                        f2.realHp = static_cast<double>(UNIT_HP_STEPS);
                        f2.replacementCost = TANK_COST;

                        CombatPawn eCap;
                        eCap.present = true;
                        eCap.enemy = true;
                        eCap.capper = true;
                        eCap.tile = ECAP_POS;
                        eCap.movement = CAP_MOVE;
                        eCap.grid = 1;
                        eCap.engineUnitId = HQ_ID_ECAP;
                        eCap.realHp = static_cast<double>(UNIT_HP_STEPS);
                        eCap.replacementCost = INF_COST;

                        CombatPawn eScr;
                        eScr.present = true;
                        eScr.enemy = true;
                        eScr.tile = ESCREEN_POS;
                        eScr.movement = HQ_MOVE;
                        eScr.grid = 0;
                        eScr.engineUnitId = HQ_ID_ESCREEN;
                        eScr.realHp = static_cast<double>(UNIT_HP_STEPS);
                        eScr.replacementCost = TANK_COST;

                        loc.units = {f1, f2, eCap, eScr};
                        // Block direct tank path from ECAP_POS (2,1) unless indirect/capper, leaving LEFT_ADJ/RIGHT_ADJ.
                        loc.grids[0].setTileCost(ECAP_POS.x, ECAP_POS.y, IMPASSABLE);
                        loc.weapon = [](int a, int d, int range) -> double {
                            if (range != 1)
                                return 0.0;
                            if ((a == 0 || a == 1) && d == 2)
                                return INF_DMG;
                            if ((a == 0 || a == 1) && d == 3)
                                return TANK_DMG;
                            if (a == 3 && (d == 0 || d == 1))
                                return TANK_DMG;
                            return 0.0;
                        };
                        auto makeWait = [&](int uIdx, qint32 eid, TilePoint orig) {
                            CandidateBundle b;
                            b.bundle.unitId = uIdx;
                            b.bundle.origin = orig;
                            b.bundle.destination = orig;
                            b.bundle.path = {orig};
                            b.valuation.valid = true;
                            b.actor.hpSteps = UNIT_HP_STEPS;
                            b.actor.replacementCost = TANK_COST;
                            auto tf = std::make_shared<ReplyTileFacts>();
                            tf->target = orig;
                            auto rf = std::make_shared<ReplyFacts>();
                            rf->tile = tf;
                            rf->actorRealHp = static_cast<double>(UNIT_HP_STEPS);
                            b.replyFacts = rf;
                            Q_UNUSED(eid)
                            return b;
                        };
                        AssignmentInput in;
                        in.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
                        in.unitLinks = {{HQ_ID_T1, T1_POS}, {HQ_ID_T2, T2_POS}, {HQ_ID_ECAP, ECAP_POS}, {HQ_ID_ESCREEN, ESCREEN_POS}};
                        in.actors = {
                            {0, HQ_ID_T1, {makeWait(0, HQ_ID_T1, T1_POS)}},
                            {1, HQ_ID_T2, {makeWait(1, HQ_ID_T2, T2_POS)}},
                        };
                        TurnPlan p;
                        const auto a0 = p.addAction(plannedActionFrom(in.actionIds, in.unitLinks, HQ_ID_T1, in.actors[0].candidates[0]));
                        p.claimDestination(a0, T1_POS);
                        const auto a1 = p.addAction(plannedActionFrom(in.actionIds, in.unitLinks, HQ_ID_T2, in.actors[1].candidates[0]));
                        p.claimDestination(a1, T2_POS);
                        const auto ord = p.executionOrder().order;
                        const std::vector<MasterActorSelection> sel{
                            {HQ_ID_T1, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                            {HQ_ID_T2, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                        };
                        const auto built = buildMasterAssignmentProblem(in, {
                            .sessionIdentity = 40, .selections = sel, .pIncumbentPlan = &p, .incumbentExecutionOrder = ord});

                        KnownUnit k1;
                        k1.x = T1_POS.x;
                        k1.y = T1_POS.y;
                        k1.ownerId = 0;
                        k1.hpRounded = UNIT_HP_STEPS;
                        k1.hasWeapons = true;
                        k1.canMoveAndFire = true;
                        k1.movementPoints = f1.movement;
                        KnownUnit k2 = k1;
                        k2.x = T2_POS.x;
                        k2.y = T2_POS.y;
                        k2.movementPoints = f2.movement;
                        KnownUnit keCap;
                        keCap.x = ECAP_POS.x;
                        keCap.y = ECAP_POS.y;
                        keCap.ownerId = 1;
                        keCap.hpRounded = UNIT_HP_STEPS;
                        keCap.canCapture = true;
                        keCap.captureRate = UNIT_HP_STEPS;
                        keCap.movementPoints = CAP_MOVE;
                        KnownUnit keScr;
                        keScr.x = ESCREEN_POS.x;
                        keScr.y = ESCREEN_POS.y;
                        keScr.ownerId = 1;
                        keScr.hpRounded = UNIT_HP_STEPS;
                        keScr.hasWeapons = true;
                        keScr.canMoveAndFire = true;
                        keScr.movementPoints = HQ_MOVE;
                        const BattlefieldKnowledge know = BattlefieldKnowledge::forTest(
                            HQ_W, HQ_H, {k1, k2, keCap, keScr});

                        PropertyFacts hqProp;
                        hqProp.x = HQ_TILE.x;
                        hqProp.y = HQ_TILE.y;
                        hqProp.ownerId = 0;
                        hqProp.capturable = true;
                        hqProp.objective = ObjectiveKind::Headquarters;
                        hqProp.incomePerTurn = INF_COST;
                        hqProp.baseIncome = INF_COST;
                        std::vector<PropertyFacts> props{hqProp};
                        PropertyStockField fld = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                            .width = HQ_W,
                            .horizon = 10,
                            .points = UNIT_HP_STEPS * 2,
                            .rate = UNIT_HP_STEPS,
                            .movementPoints = CAP_MOVE,
                            .rowX = 0,
                            .carried = 0,
                            .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                            .columns = {},
                        });
                        const ReplyBoard brd{.width = HQ_W, .height = HQ_H, .combat = locPtr};
                        std::int64_t wk = UNIFIED_SEARCH_WORK_BUDGET;
                        loc.workLeft = &wk;
                        UnifiedTeamEvaluator ev(
                            *built.problem, know, fld, props, loc, brd, 1, wk,
                            [](const ReplyPassEvaluation &) {
                                return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                                    {TerminalClass::Unresolved, 0, 0, 0}};
                            },
                            [](const ReplyPassEvaluation &) { return 0; });
                        const auto waitEval = evaluateReplyPassPlan(*built.problem, std::vector<int>{0, 0}, brd);
                        return ev.testOwnPropertyCaptureRisk(waitEval).first;
                    };

                    const bool singleApproachSafe = runHqScenario(false);
                    const bool twoApproachSafe = runHqScenario(true);
                    expect(!singleApproachSafe && twoApproachSafe,
                           "adversarial HQ screen test: single approach blocked by E0 defender marks HQ unsafe; 2 approaches with 1 blocker stay safe");
                }
            }
        }
    }
}
