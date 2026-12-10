#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/v422regression_common.h"

namespace V422RegressionTests
{
    KnownUnit makeKnownUnit(TilePoint t, int owner, int mv, int minR, int maxR,
                                   bool weapons, bool moveFire, int hpSteps)
    {
        KnownUnit ku;
        ku.x = t.x;
        ku.y = t.y;
        ku.ownerId = owner;
        ku.hpRounded = hpSteps;
        ku.hasWeapons = weapons;
        ku.canFire = weapons;
        ku.canMoveAndFire = moveFire;
        ku.minRange = minR;
        ku.maxRange = maxR;
        ku.movementPoints = mv;
        return ku;
    }

    CombatPawn makePawn(int uid, TilePoint t, int mv, MilliFunds cost, bool enemy,
                               double realHp)
    {
        CombatPawn p;
        p.present = true;
        p.enemy = enemy;
        p.grid = 0;
        p.travelGrid = 0;
        p.movement = mv;
        p.tile = t;
        p.engineUnitId = uid;
        p.replacementCost = cost;
        p.realHp = realHp;
        return p;
    }

    CandidateBundle makePosBundle(int uid, TilePoint orig, TilePoint dst, MilliFunds cost,
                                         double realHp, MilliFunds exposure,
                                         std::vector<int> shooters)
    {
        CandidateBundle b;
        b.bundle.unitId = uid;
        b.bundle.origin = orig;
        b.bundle.destination = dst;
        b.bundle.path = orig == dst ? std::vector<TilePoint>{orig} : std::vector<TilePoint>{orig, dst};
        b.valuation.valid = true;
        b.valuation.continuation.exposure = exposure;
        b.actor.hpSteps = ceilHpSteps(realHp);
        b.actor.replacementCost = cost;
        auto tf = std::make_shared<ReplyTileFacts>();
        tf->target = dst;
        for (const int sKi : shooters)
        {
            ReplyShooterFacts sh;
            sh.shooterIndex = sKi;
            sh.live = true;
            sh.direct = true;
            tf->shooters.push_back(sh);
        }
        auto rf = std::make_shared<ReplyFacts>();
        rf->tile = tf;
        rf->actorRealHp = realHp;
        rf->shots.resize(tf->shooters.size());
        b.replyFacts = rf;
        return b;
    }

    void runShard01(ExpectFn expect)
    {
        constexpr int MAP_W = 16;
        constexpr int MAP_H = 12;
        constexpr int HORIZON = 10;
        constexpr int SITE_COUNT_THREE = 3;
        constexpr MilliFunds INF_COST = 1'000'000;
        constexpr MilliFunds TANK_COST = 7'000'000;
        constexpr MilliFunds FLAK_COST = 8'000'000;
        constexpr MilliFunds HELI_COST = 9'000'000;
        constexpr MilliFunds MD_COST = 16'000'000;
        constexpr int INF_MOVE = 3;
        constexpr int TANK_MOVE = 6;
        constexpr int MAX_AMMO = 9;
        constexpr double FULL_HP = 10.0;
        constexpr double INF_VS_INF = 55.0;
        constexpr double INF_VS_TANK = 5.0;
        constexpr double INF_VS_HELI = 7.0;
        constexpr double TANK_VS_INF = 75.0;
        constexpr double TANK_VS_TANK = 55.0;
        constexpr double TANK_VS_MD = 15.0;
        constexpr double FLAK_VS_INF = 105.0;
        constexpr double FLAK_VS_TANK = 25.0;
        constexpr double FLAK_VS_HELI = 120.0;
        constexpr double TANK_VS_FLAK = 65.0;
        constexpr double HELI_VS_TANK = 55.0;
        constexpr double HELI_VS_FLAK = 25.0;
        constexpr double HELI_VS_INF = 75.0;
        constexpr double MD_VS_TANK = 85.0;
        constexpr double MD_VS_INF = 105.0;

        MobilityCostGrid grid(MAP_W, MAP_H);
        for (int y = 0; y < MAP_H; ++y)
            for (int x = 0; x < MAP_W; ++x)
                grid.setTileCost(x, y, 1);

        // 1. Clover Keys Day 9/12 price-cliff check: 10.7M cash + 12M income fills all 3 factories instead of base-skipping for 14M tomorrow.
        {
            constexpr MilliFunds CLOVER_FUNDS = 10'700'000;
            constexpr MilliFunds CLOVER_INCOME = 12'000'000;
            constexpr int CAPPER_COUNT = 5;
            constexpr int COMBAT_COUNT = 4;
            constexpr int SCREEN_COUNT = 4;
            constexpr int SITE_A_X = 2;
            constexpr int SITE_B_X = 4;
            constexpr int SITE_C_X = 5;
            constexpr int SITE_Y = 6;
            constexpr int ENEMY_X = 11;
            constexpr int ENEMY_Y = 5;
            constexpr int CITY_X = 7;
            constexpr int CITY_Y = 4;
            constexpr int CITY_X2 = 9;

            ProductionModelInput inp;
            inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            inp.width = MAP_W;
            inp.height = MAP_H;
            inp.horizonTurns = HORIZON;
            inp.currentFunds = CLOVER_FUNDS;
            inp.nextTurnIncome = CLOVER_INCOME;
            inp.friendlyDirectCapital = 2 * TANK_COST;
            inp.totalFriendlyCombatCapital = 2 * TANK_COST;
            inp.friendlyCombatUnitCount = COMBAT_COUNT;
            inp.friendlyScreenBodies = SCREEN_COUNT;
            inp.friendlyCapperCount = CAPPER_COUNT;
            inp.enemyDirectCapital = 2 * TANK_COST;
            inp.totalEnemyCombatCapital = 2 * TANK_COST + 2 * INF_COST;
            inp.enemyDirectCount = 2;
            inp.grids.push_back(grid);
            inp.enemies = {
                ProductionEnemyUnit{.tile = {ENEMY_X, ENEMY_Y}, .replacementCost = TANK_COST, .hp = FULL_HP,
                                    .movementPoints = TANK_MOVE, .canMoveAndFire = true},
                ProductionEnemyUnit{.tile = {ENEMY_X, ENEMY_Y + 2}, .replacementCost = TANK_COST, .hp = FULL_HP,
                                    .movementPoints = TANK_MOVE, .canMoveAndFire = true},
                ProductionEnemyUnit{.tile = {ENEMY_X - 1, ENEMY_Y + 1}, .replacementCost = INF_COST, .hp = FULL_HP,
                                    .movementPoints = INF_MOVE, .canMoveAndFire = true, .canCapture = true,
                                    .captureRate = UNIT_HP_STEPS},
            };
            inp.properties = {
                ProductionCapturableProperty{.tile = {CITY_X, CITY_Y}, .income = INF_COST,
                                             .owner = OwnerSign::Neutral, .claimedTurn = HORIZON},
                ProductionCapturableProperty{.tile = {CITY_X2, CITY_Y}, .income = INF_COST,
                                             .owner = OwnerSign::Enemy, .claimedTurn = HORIZON},
            };

            ProductionUnitTemplate inf;
            inf.unitId = QStringLiteral("INFANTRY");
            inf.cost = INF_COST;
            inf.movementPoints = INF_MOVE;
            inf.canCapture = true;
            inf.captureRate = UNIT_HP_STEPS;
            inf.hasWeapons = true;
            inf.gridId = 0;
            inf.baseDamageVsEnemy = {INF_VS_TANK, INF_VS_TANK, INF_VS_INF};
            inf.returnDamageFromEnemy = {TANK_VS_INF, TANK_VS_INF, INF_VS_INF};
            inf.enemyFirstStrikeVsMe = {TANK_VS_INF, TANK_VS_INF, INF_VS_INF};
            inf.counterDamageWhenStruck = {INF_VS_TANK, INF_VS_TANK, INF_VS_INF};

            ProductionUnitTemplate tank;
            tank.unitId = QStringLiteral("LIGHT_TANK");
            tank.cost = TANK_COST;
            tank.movementPoints = TANK_MOVE;
            tank.maxAmmo = MAX_AMMO;
            tank.hasWeapons = true;
            tank.gridId = 0;
            tank.baseDamageVsEnemy = {TANK_VS_TANK, TANK_VS_TANK, TANK_VS_INF};
            tank.returnDamageFromEnemy = {TANK_VS_TANK, TANK_VS_TANK, INF_VS_TANK};
            tank.enemyFirstStrikeVsMe = {TANK_VS_TANK, TANK_VS_TANK, INF_VS_TANK};
            tank.counterDamageWhenStruck = {TANK_VS_TANK, TANK_VS_TANK, TANK_VS_INF};

            ProductionUnitTemplate md;
            md.unitId = QStringLiteral("MD_TANK");
            md.cost = MD_COST;
            md.movementPoints = TANK_MOVE - 1;
            md.maxAmmo = MAX_AMMO;
            md.hasWeapons = true;
            md.gridId = 0;
            md.baseDamageVsEnemy = {MD_VS_TANK, MD_VS_TANK, MD_VS_INF};
            md.returnDamageFromEnemy = {TANK_VS_MD, TANK_VS_MD, 1.0};
            md.enemyFirstStrikeVsMe = {TANK_VS_MD, TANK_VS_MD, 1.0};
            md.counterDamageWhenStruck = {MD_VS_TANK, MD_VS_TANK, MD_VS_INF};

            inp.templates = {inf, tank, md};
            const std::array<TilePoint, SITE_COUNT_THREE> sites3{
                TilePoint{SITE_A_X, SITE_Y}, TilePoint{SITE_B_X, SITE_Y}, TilePoint{SITE_C_X, SITE_Y}};
            for (const TilePoint st : sites3)
            {
                inp.sites.push_back(UnifiedProductionSite{
                    .tile = st, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"),
                    .buildableTemplateIndices = {0, 1, 2}});
            }
            UnifiedProductionModel model(inp);
            const ProductionPlan plan = model.planBuilds(sites3, CLOVER_FUNDS);
            expect(plan.orders.size() == sites3.size(),
                   "v4.22 prod price-cliff test: 10.7M funds + 12M income fills all 3 factories without base-skipping");
        }

        // 2. Continuous per-enemy coverage monotonicity: covering an uncovered enemy never causes an upward value cliff on an already-covered ground enemy.
        {
            constexpr int SITE_X = 2;
            constexpr int SITE_Y = 5;
            constexpr int E0_X = 8;
            constexpr int E1_X = 9;
            constexpr double COV_NEAR_ONE = 0.9;
            ProductionModelInput baseInp;
            baseInp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            baseInp.width = MAP_W;
            baseInp.height = MAP_H;
            baseInp.horizonTurns = HORIZON;
            baseInp.currentFunds = TANK_COST;
            baseInp.nextTurnIncome = TANK_COST;
            baseInp.friendlyDirectCapital = TANK_COST;
            baseInp.totalFriendlyCombatCapital = TANK_COST;
            baseInp.friendlyCombatUnitCount = 1;
            baseInp.friendlyScreenBodies = 2;
            baseInp.grids.push_back(grid);
            baseInp.enemies = {
                ProductionEnemyUnit{.tile = {E0_X, SITE_Y}, .replacementCost = TANK_COST, .hp = FULL_HP,
                                    .movementPoints = TANK_MOVE, .canMoveAndFire = true,
                                    .initialFriendlyCoverage = COV_NEAR_ONE},
                ProductionEnemyUnit{.tile = {E1_X, SITE_Y}, .replacementCost = TANK_COST, .hp = FULL_HP,
                                    .movementPoints = TANK_MOVE, .canMoveAndFire = true,
                                    .initialFriendlyCoverage = 1.0},
            };
            ProductionUnitTemplate tank;
            tank.unitId = QStringLiteral("LIGHT_TANK");
            tank.cost = TANK_COST;
            tank.movementPoints = TANK_MOVE;
            tank.maxAmmo = MAX_AMMO;
            tank.hasWeapons = true;
            tank.gridId = 0;
            tank.baseDamageVsEnemy = {TANK_VS_TANK, TANK_VS_TANK};
            tank.returnDamageFromEnemy = {TANK_VS_TANK, TANK_VS_TANK};
            tank.enemyFirstStrikeVsMe = {TANK_VS_TANK, TANK_VS_TANK};
            tank.counterDamageWhenStruck = {TANK_VS_TANK, TANK_VS_TANK};
            baseInp.templates = {tank};
            baseInp.sites = {
                UnifiedProductionSite{.tile = {SITE_X, SITE_Y}, .owner = OwnerSign::Ours,
                                      .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}},
            };
            const std::array<TilePoint, 1> openSite{TilePoint{SITE_X, SITE_Y}};
            UnifiedProductionModel mBefore(baseInp);
            const ProductionPlan pBefore = mBefore.planBuilds(openSite, TANK_COST);

            ProductionModelInput coveredInp = baseInp;
            coveredInp.enemies[0].initialFriendlyCoverage = 1.0;
            UnifiedProductionModel mAfter(coveredInp);
            const ProductionPlan pAfter = mAfter.planBuilds(openSite, TANK_COST);
            expect(!pBefore.orders.empty() && !pAfter.orders.empty() &&
                       pAfter.todayUtility <= pBefore.todayUtility,
                   "v4.22 prod coverage continuity test: raising coverage from 0.9 to 1.0 never causes an upward reinforceMode utility cliff");
        }

        // 3. Combat-role ground screen-body accounting: ground Infantry winning Combat role increments friendlyScreenBodies.
        {
            constexpr int SITE_X = 2;
            constexpr int SITE_Y = 2;
            constexpr int ENEMY_X = 5;
            constexpr int ENEMY_Y = 2;
            ProductionModelInput inp;
            inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            inp.width = MAP_W;
            inp.height = MAP_H;
            inp.horizonTurns = HORIZON;
            inp.currentFunds = INF_COST;
            inp.nextTurnIncome = INF_COST;
            inp.friendlyDirectCapital = TANK_COST;
            inp.friendlyDirectVehicleCount = 1;
            inp.totalFriendlyCombatCapital = TANK_COST;
            inp.friendlyCombatUnitCount = 1;
            inp.friendlyScreenBodies = 0;
            inp.grids.push_back(grid);
            inp.enemies = {
                ProductionEnemyUnit{.tile = {ENEMY_X, ENEMY_Y}, .replacementCost = INF_COST, .hp = FULL_HP,
                                    .movementPoints = INF_MOVE, .canMoveAndFire = true, .canCapture = true,
                                    .captureRate = UNIT_HP_STEPS},
            };
            ProductionUnitTemplate inf;
            inf.unitId = QStringLiteral("INFANTRY");
            inf.cost = INF_COST;
            inf.movementPoints = INF_MOVE;
            inf.canCapture = true;
            inf.captureRate = UNIT_HP_STEPS;
            inf.hasWeapons = true;
            inf.gridId = 0;
            inf.baseDamageVsEnemy = {INF_VS_INF};
            inf.returnDamageFromEnemy = {INF_VS_INF};
            inf.enemyFirstStrikeVsMe = {INF_VS_INF};
            inf.counterDamageWhenStruck = {INF_VS_INF};
            inp.templates = {inf};
            inp.sites = {
                UnifiedProductionSite{.tile = {SITE_X, SITE_Y}, .owner = OwnerSign::Ours,
                                      .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}},
            };
            UnifiedProductionModel model(inp);
            const std::array<TilePoint, 1> openSite{TilePoint{SITE_X, SITE_Y}};
            const ProductionPlan plan = model.planBuilds(openSite, INF_COST);
            ProductionModelInput nextInp = inp;
            model.carryPurchasesForward(nextInp, plan);
            expect(!plan.orders.empty() && nextInp.friendlyScreenBodies == 1,
                   "v4.22 prod screen-body test: ground Infantry built in Combat role still increments friendlyScreenBodies");
        }

        // 4. No speculative unbuilt air dE book-kill credit (Day 12 Flak): projected K_HELI with 0 live air must not make FLAK beat TANK vs live ground Tank.
        {
            constexpr int SITE_X = 2;
            constexpr int SITE_Y = 5;
            constexpr int LIVE_TANK_X = 8;
            constexpr int PROJ_AIR_X = 14;
            ProductionModelInput inp;
            inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            inp.width = MAP_W;
            inp.height = MAP_H;
            inp.horizonTurns = HORIZON;
            inp.currentFunds = FLAK_COST;
            inp.nextTurnIncome = FLAK_COST;
            inp.friendlyDirectCapital = TANK_COST;
            inp.totalFriendlyCombatCapital = TANK_COST;
            inp.friendlyCombatUnitCount = 1;
            inp.friendlyScreenBodies = 2;
            inp.enemyDirectCapital = TANK_COST;
            inp.totalEnemyCombatCapital = TANK_COST;
            inp.enemyDirectCount = 1;
            inp.enemyAirCapital = 0;
            inp.grids.push_back(grid);
            inp.enemies = {
                ProductionEnemyUnit{.tile = {PROJ_AIR_X, SITE_Y}, .replacementCost = HELI_COST, .hp = FULL_HP,
                                    .movementPoints = TANK_MOVE, .canMoveAndFire = true,
                                    .spawnDelayTurns = 1, .bypassesGroundScreen = true, .isProjected = true},
                ProductionEnemyUnit{.tile = {LIVE_TANK_X, SITE_Y}, .replacementCost = TANK_COST, .hp = FULL_HP,
                                    .movementPoints = TANK_MOVE, .canMoveAndFire = true,
                                    .bypassesGroundScreen = false, .isProjected = false},
            };
            ProductionUnitTemplate tank;
            tank.unitId = QStringLiteral("LIGHT_TANK");
            tank.cost = TANK_COST;
            tank.movementPoints = TANK_MOVE;
            tank.maxAmmo = MAX_AMMO;
            tank.hasWeapons = true;
            tank.gridId = 0;
            tank.baseDamageVsEnemy = {INF_VS_HELI, TANK_VS_TANK};
            tank.returnDamageFromEnemy = {HELI_VS_TANK, TANK_VS_TANK};
            tank.enemyFirstStrikeVsMe = {HELI_VS_TANK, TANK_VS_TANK};
            tank.counterDamageWhenStruck = {INF_VS_HELI, TANK_VS_TANK};

            ProductionUnitTemplate flak;
            flak.unitId = QStringLiteral("FLAK");
            flak.cost = FLAK_COST;
            flak.movementPoints = TANK_MOVE;
            flak.maxAmmo = MAX_AMMO;
            flak.hasWeapons = true;
            flak.gridId = 0;
            flak.baseDamageVsEnemy = {FLAK_VS_HELI, FLAK_VS_TANK};
            flak.returnDamageFromEnemy = {HELI_VS_FLAK, TANK_VS_FLAK};
            flak.enemyFirstStrikeVsMe = {HELI_VS_FLAK, TANK_VS_FLAK};
            flak.counterDamageWhenStruck = {FLAK_VS_HELI, FLAK_VS_TANK};

            inp.templates = {tank, flak};
            inp.sites = {
                UnifiedProductionSite{.tile = {SITE_X, SITE_Y}, .owner = OwnerSign::Ours,
                                      .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}},
            };
            UnifiedProductionModel model(inp);
            const std::array<TilePoint, 1> openSite{TilePoint{SITE_X, SITE_Y}};
            const ProductionPlan plan = model.planBuilds(openSite, FLAK_COST);
            expect(!plan.orders.empty() && plan.orders.front().unitId == QStringLiteral("LIGHT_TANK"),
                   "v4.22 Day 12 Flak test: speculative unbuilt air enemy with 0 live air never awards phantom dE kill credit over live ground Tank");
        }

        // 5. No exponential m_captureSitePerTurnSurplus cascade across many neutral factories at H=21 (Terretoriale Day 1).
        {
            constexpr int LONG_H = 21;
            constexpr int SITE_COUNT = 6;
            constexpr int PROP_Y = 2;
            constexpr MilliFunds CITY_INC = 1'000'000;
            constexpr MilliFunds BUDGET_7K = 7'000'000;
            constexpr MilliFunds MAX_LINEAR_CAP_GAIN = 500'000'000;
            ProductionModelInput inp;
            inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            inp.width = MAP_W;
            inp.height = MAP_H;
            inp.horizonTurns = LONG_H;
            inp.currentFunds = BUDGET_7K;
            inp.nextTurnIncome = BUDGET_7K;
            inp.grids.push_back(grid);
            ProductionUnitTemplate inf;
            inf.unitId = QStringLiteral("INFANTRY");
            inf.cost = INF_COST;
            inf.movementPoints = INF_MOVE;
            inf.canCapture = true;
            inf.captureRate = UNIT_HP_STEPS;
            inf.hasWeapons = true;
            inf.gridId = 0;
            inp.templates = {inf};
            inp.sites.push_back(UnifiedProductionSite{
                .tile = {1, PROP_Y}, .owner = OwnerSign::Ours,
                .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}});
            for (int k = 0; k < SITE_COUNT; ++k)
            {
                const TilePoint ft{3 + k * 2, PROP_Y};
                inp.sites.push_back(UnifiedProductionSite{
                    .tile = ft, .owner = OwnerSign::Neutral,
                    .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}});
                inp.properties.push_back(ProductionCapturableProperty{
                    .tile = ft, .income = CITY_INC,
                    .owner = OwnerSign::Neutral, .claimedTurn = LONG_H});
            }
            UnifiedProductionModel model(inp);
            const std::array<TilePoint, 1> openSite{TilePoint{1, PROP_Y}};
            const ProductionPlan plan = model.planBuilds(openSite, BUDGET_7K);
            expect(!plan.orders.empty() && plan.orders.front().capperGain > 0 &&
                       plan.orders.front().capperGain < MAX_LINEAR_CAP_GAIN,
                   "v4.22 site-surplus cascade test: neutral factories precompute independently without 10^N capperGain explosion");
        }

        // 11a. Naval indirect screen parity & anti-sub parity (including remembered submerged Sub capital).
        {
            constexpr int NAV_W = 12;
            constexpr int NAV_H = 8;
            constexpr int UNIT_TYPE_NAVAL = 16;
            constexpr int NAV_MOVE = 6;
            constexpr int BSHIP_MOVE = 5;
            constexpr int BSHIP_MAX_R = 6;
            constexpr MilliFunds SUB_COST = 20'000'000;
            constexpr MilliFunds CRUISER_COST = 18'000'000;
            constexpr MilliFunds BSHIP_COST = 28'000'000;
            constexpr MilliFunds BUDGET_30K = 30'000'000;
            constexpr MilliFunds INCOME_20K = 20'000'000;
            constexpr double CRUISER_VS_SUB = 90.0;
            constexpr double SUB_VS_CRUISER = 25.0;
            constexpr double BSHIP_VS_CRUISER = 95.0;
            constexpr double CRUISER_VS_BSHIP = 5.0;
            constexpr TilePoint PORT_TILE{0, 3};
            constexpr TilePoint ESUB_TILE{6, 3};

            MobilityCostGrid seaGrid(NAV_W, NAV_H);
            for (int y = 0; y < NAV_H; ++y)
                for (int x = 0; x < NAV_W; ++x)
                    seaGrid.setTileCost(x, y, 1);

            ProductionModelInput inp;
            inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            inp.width = NAV_W;
            inp.height = NAV_H;
            inp.horizonTurns = HORIZON;
            inp.currentFunds = BUDGET_30K;
            inp.nextTurnIncome = INCOME_20K;
            inp.enemySubCapital = SUB_COST;
            inp.enemyNavalDirectCapital = SUB_COST;
            inp.enemyNavalDirectCount = 1;
            inp.totalEnemyCombatCapital = SUB_COST;
            inp.grids.push_back(seaGrid);

            ProductionUnitTemplate sub;
            sub.unitId = QStringLiteral("SUB");
            sub.cost = SUB_COST;
            sub.movementPoints = BSHIP_MOVE;
            sub.maxAmmo = MAX_AMMO;
            sub.hasWeapons = true;
            sub.isStealthCapable = true;
            sub.unitType = UNIT_TYPE_NAVAL;
            sub.gridId = 0;
            sub.baseDamageVsTemplate = {55.0, SUB_VS_CRUISER, 55.0};
            sub.baseDamageVsEnemy = {55.0};
            sub.returnDamageFromEnemy = {55.0};
            sub.enemyFirstStrikeVsMe = {55.0};
            sub.counterDamageWhenStruck = {55.0};

            ProductionUnitTemplate cruiser;
            cruiser.unitId = QStringLiteral("CRUISER");
            cruiser.cost = CRUISER_COST;
            cruiser.movementPoints = NAV_MOVE;
            cruiser.maxAmmo = MAX_AMMO;
            cruiser.hasWeapons = true;
            cruiser.unitType = UNIT_TYPE_NAVAL;
            cruiser.gridId = 0;
            cruiser.baseDamageVsTemplate = {CRUISER_VS_SUB, 0.0, CRUISER_VS_BSHIP};
            cruiser.baseDamageVsEnemy = {CRUISER_VS_SUB};
            cruiser.returnDamageFromEnemy = {SUB_VS_CRUISER};
            cruiser.enemyFirstStrikeVsMe = {SUB_VS_CRUISER};
            cruiser.counterDamageWhenStruck = {CRUISER_VS_SUB};

            ProductionUnitTemplate bship;
            bship.unitId = QStringLiteral("BATTLESHIP");
            bship.cost = BSHIP_COST;
            bship.movementPoints = BSHIP_MOVE;
            bship.minRange = 2;
            bship.maxRange = BSHIP_MAX_R;
            bship.maxAmmo = MAX_AMMO;
            bship.canMoveAndFire = false;
            bship.hasWeapons = true;
            bship.unitType = UNIT_TYPE_NAVAL;
            bship.gridId = 0;
            bship.baseDamageVsTemplate = {0.0, BSHIP_VS_CRUISER, 50.0};
            bship.baseDamageVsEnemy = {-1.0};
            bship.returnDamageFromEnemy = {0.0};
            bship.enemyFirstStrikeVsMe = {55.0};
            bship.counterDamageWhenStruck = {0.0};

            inp.templates = {sub, cruiser, bship};
            ProductionEnemyUnit esub;
            esub.knowledgeUnitIndex = 0;
            esub.tile = ESUB_TILE;
            esub.gridId = 0;
            esub.replacementCost = SUB_COST;
            esub.hp = FULL_HP;
            esub.movementPoints = BSHIP_MOVE;
            esub.unitType = UNIT_TYPE_NAVAL;
            esub.isStealthCapable = true;
            inp.enemies.push_back(esub);
            inp.sites.push_back(UnifiedProductionSite{
                .tile = PORT_TILE, .owner = OwnerSign::Ours,
                .buildingId = QStringLiteral("HARBOUR"), .buildableTemplateIndices = {0, 1, 2}});

            UnifiedProductionModel model(inp);
            const std::array<TilePoint, 1> openPort{PORT_TILE};
            const ProductionPlan plan = model.planBuilds(openPort, BUDGET_30K);
            expect(!plan.orders.empty() && plan.orders.front().unitId == QStringLiteral("CRUISER"),
                   "v4.22 M3 naval anti-sub parity test: Port builds Cruiser against enemy Sub over unscreened Battleship");
        }

        // 11b. Island transport unlock & live transport saturation in UnifiedProductionModel.
        {
            constexpr int ISL_W = 12;
            constexpr int ISL_H = 5;
            constexpr int SEA_MIN_X = 4;
            constexpr int SEA_MAX_X = 6;
            constexpr int SHOAL_X = 7;
            constexpr int PORT_X = 3;
            constexpr int LANDER_MOVE = 6;
            constexpr int UNIT_TYPE_INF = 4;
            constexpr int UNIT_TYPE_NAVAL = 16;
            constexpr MilliFunds LANDER_COST = 12'000'000;
            constexpr MilliFunds CITY_INC = 1'000'000;
            constexpr MilliFunds BUDGET_15K = 15'000'000;
            constexpr MilliFunds INCOME_12K = 12'000'000;
            constexpr int ROW_Y = 2;
            constexpr int OUTER_CITY_COUNT = 3;

            MobilityCostGrid footGrid(ISL_W, ISL_H);
            MobilityCostGrid seaGrid(ISL_W, ISL_H);
            for (int y = 0; y < ISL_H; ++y)
            {
                for (int x = 0; x < ISL_W; ++x)
                {
                    const bool isSea = x >= SEA_MIN_X && x <= SEA_MAX_X;
                    const bool isPortOrShoal = x == PORT_X || x == SHOAL_X;
                    footGrid.setTileCost(x, y, isSea ? IMPASSABLE_COST : 1);
                    seaGrid.setTileCost(x, y, (isSea || isPortOrShoal) ? 1 : IMPASSABLE_COST);
                }
            }

            ProductionModelInput inp;
            inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            inp.width = ISL_W;
            inp.height = ISL_H;
            inp.horizonTurns = HORIZON;
            inp.currentFunds = BUDGET_15K;
            inp.nextTurnIncome = INCOME_12K;
            inp.friendlyCapperCount = 1;
            inp.grids = {footGrid, seaGrid};

            ProductionUnitTemplate inf;
            inf.unitId = QStringLiteral("INFANTRY");
            inf.cost = INF_COST;
            inf.movementPoints = INF_MOVE;
            inf.canCapture = true;
            inf.captureRate = UNIT_HP_STEPS;
            inf.hasWeapons = true;
            inf.unitType = UNIT_TYPE_INF;
            inf.gridId = 0;

            ProductionUnitTemplate lander;
            lander.unitId = QStringLiteral("LANDER");
            lander.cost = LANDER_COST;
            lander.movementPoints = LANDER_MOVE;
            lander.isTransporter = true;
            lander.loadingPlace = 2;
            lander.transportableTemplateIndices = {0};
            lander.unitType = UNIT_TYPE_NAVAL;
            lander.gridId = 1;

            inp.templates = {inf, lander};
            inp.sites.push_back(UnifiedProductionSite{
                .tile = {PORT_X, ROW_Y}, .owner = OwnerSign::Ours,
                .buildingId = QStringLiteral("HARBOUR"), .buildableTemplateIndices = {1}});
            inp.friendlyPassengers.push_back(ProductionFriendlyPassenger{
                .tile = {1, ROW_Y}, .gridId = 0, .movementPoints = INF_MOVE,
                .canCapture = true, .captureRate = UNIT_HP_STEPS, .hasWeapons = true,
                .liveCapital = INF_COST, .templateIndex = 0});
            for (int k = 0; k < OUTER_CITY_COUNT; ++k)
            {
                inp.properties.push_back(ProductionCapturableProperty{
                    .tile = {SHOAL_X + 1 + k, ROW_Y}, .income = CITY_INC,
                    .owner = OwnerSign::Neutral, .claimedTurn = HORIZON});
            }

            const std::array<TilePoint, 1> openPort{TilePoint{PORT_X, ROW_Y}};
            UnifiedProductionModel modelNoLander(inp);
            const ProductionPlan planBuild = modelNoLander.planBuilds(openPort, BUDGET_15K);
            expect(!planBuild.orders.empty() && planBuild.orders.front().unitId == QStringLiteral("LANDER") &&
                       planBuild.orders.front().transportGain > 0,
                   "v4.22 M3 island unlock test: Port builds Lander with positive transportGain to unlock unreachable island");

            // Add an existing live Lander at the port; a redundant second Lander should not claim the same cities again.
            ProductionModelInput inpSaturated = inp;
            inpSaturated.friendlyTransports.push_back(ProductionFriendlyTransport{
                .tile = {PORT_X, ROW_Y - 1}, .templateIndex = 1, .loadingPlace = 2, .loadedCount = 0});
            UnifiedProductionModel modelWithLander(inpSaturated);
            const ProductionPlan planSat = modelWithLander.planBuilds(openPort, BUDGET_15K);
            const MilliFunds satGain = planSat.orders.empty() ? 0 : planSat.orders.front().transportGain;
            expect(satGain < planBuild.orders.front().transportGain,
                   "v4.22 M3 transport saturation test: live Lander reduces marginal transportGain of a second Lander");

            // 12i. Bead Islands unmanned Black Boat spam regression: with 1 live empty Black Boat and 0 Infantry,
            // build Infantry to board the waiting boat instead of spamming a 2nd Black Boat, and reject negative-NPV boats.
            {
                constexpr MilliFunds BBOAT_COST = 7'500'000;
                constexpr MilliFunds BUDGET_8500 = 8'500'000;
                constexpr int BBOAT_MOVE = 7;
                constexpr int FAC_X = 0;

                ProductionModelInput inpBead = inp;
                inpBead.currentFunds = BUDGET_8500;
                inpBead.nextTurnIncome = BUDGET_8500;
                inpBead.friendlyCapperCount = 0;
                inpBead.friendlyPassengers.clear();
                inpBead.templates[1].unitId = QStringLiteral("BLACK_BOAT");
                inpBead.templates[1].cost = BBOAT_COST;
                inpBead.templates[1].movementPoints = BBOAT_MOVE;
                inpBead.sites.push_back(UnifiedProductionSite{
                    .tile = {FAC_X, ROW_Y}, .owner = OwnerSign::Ours,
                    .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0}});
                inpBead.friendlyTransports.push_back(ProductionFriendlyTransport{
                    .tile = {PORT_X, ROW_Y - 1}, .templateIndex = 1, .loadingPlace = 2, .loadedCount = 0});

                const std::array<TilePoint, 2> openSites{TilePoint{FAC_X, ROW_Y}, TilePoint{PORT_X, ROW_Y}};
                UnifiedProductionModel beadModel(inpBead);
                const ProductionPlan beadPlan = beadModel.planBuilds(openSites, BUDGET_8500);
                const bool builtInfantry = std::ranges::any_of(beadPlan.orders, [](const ProductionBuildOrder & o) {
                    return o.unitId == QStringLiteral("INFANTRY") && o.capperGain > 0;
                });
                const bool builtSecondBoat = std::ranges::any_of(beadPlan.orders, [](const ProductionBuildOrder & o) {
                    return o.unitId == QStringLiteral("BLACK_BOAT");
                });
                expect(builtInfantry && !builtSecondBoat,
                       "v4.22 M3 Bead Islands regression: 1 live empty Black Boat + 0 Infantry builds Infantry to board it instead of spamming a 2nd Black Boat");

                // With 1 live Black Boat (loadingPlace=2) and only 2 live Infantry, 0 excess passengers exist so no 2nd Black Boat is built.
                ProductionModelInput inpPaired = inpBead;
                inpPaired.friendlyCapperCount = 2;
                for (int k = 0; k < 2; ++k)
                {
                    inpPaired.friendlyPassengers.push_back(ProductionFriendlyPassenger{
                        .tile = {1, ROW_Y}, .gridId = 0, .movementPoints = INF_MOVE,
                        .canCapture = true, .captureRate = UNIT_HP_STEPS, .hasWeapons = true,
                        .liveCapital = INF_COST, .templateIndex = 0});
                }
                UnifiedProductionModel pairedModel(inpPaired);
                const std::array<TilePoint, 1> onlyPort{TilePoint{PORT_X, ROW_Y}};
                const ProductionPlan pairedPlan = pairedModel.planBuilds(onlyPort, BUDGET_8500);
                expect(pairedPlan.orders.empty(),
                       "v4.22 M3 passenger-transport supply conservation: 1 live Black Boat (2 slots) + 2 live Infantry does not spawn a 2nd unmanned Black Boat");
            }
        }

        // 13a. A Kind of Home Day 1-7 indirect approach-fire & escape physics: Infantry cannot farm a 5-move Rocket for 15x combatGain.
        {
            constexpr int RK_W = 14;
            constexpr int RK_H = 5;
            constexpr int ROW_Y = 2;
            constexpr int RKT_MOVE = 5;
            constexpr int RKT_MIN_R = 3;
            constexpr int RKT_MAX_R = 5;
            constexpr int FAC_X = 1;
            constexpr int RKT_X = 11;
            constexpr MilliFunds RKT_COST = 15'000'000;
            constexpr MilliFunds RKT_THREAT = 2'500'000;
            constexpr MilliFunds BUDGET_8K = 8'000'000;
            constexpr MilliFunds INCOME_8K = 8'000'000;
            constexpr double INF_VS_RKT = 25.0;
            constexpr double RKT_VS_INF = 95.0;
            constexpr double RKT_VS_FLAK = 85.0;
            constexpr double FLAK_VS_RKT = 55.0;
            constexpr MilliFunds MAX_SANE_INF_COMBAT = 2'000'000;

            MobilityCostGrid flatGrid(RK_W, RK_H);
            for (int y = 0; y < RK_H; ++y)
                for (int x = 0; x < RK_W; ++x)
                    flatGrid.setTileCost(x, y, 1);

            ProductionModelInput inp;
            inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            inp.width = RK_W;
            inp.height = RK_H;
            inp.horizonTurns = HORIZON;
            inp.currentFunds = BUDGET_8K;
            inp.nextTurnIncome = INCOME_8K;
            inp.totalEnemyCombatCapital = RKT_COST;
            inp.grids.push_back(flatGrid);

            ProductionUnitTemplate inf;
            inf.unitId = QStringLiteral("INFANTRY");
            inf.cost = INF_COST;
            inf.movementPoints = INF_MOVE;
            inf.canCapture = true;
            inf.captureRate = UNIT_HP_STEPS;
            inf.hasWeapons = true;
            inf.gridId = 0;
            inf.baseDamageVsEnemy = {INF_VS_RKT};
            inf.returnDamageFromEnemy = {0.0};
            inf.enemyFirstStrikeVsMe = {RKT_VS_INF};
            inf.counterDamageWhenStruck = {0.0};

            ProductionUnitTemplate flak;
            flak.unitId = QStringLiteral("FLAK");
            flak.cost = FLAK_COST;
            flak.movementPoints = TANK_MOVE;
            flak.maxAmmo = MAX_AMMO;
            flak.hasWeapons = true;
            flak.gridId = 0;
            flak.baseDamageVsEnemy = {FLAK_VS_RKT};
            flak.returnDamageFromEnemy = {0.0};
            flak.enemyFirstStrikeVsMe = {RKT_VS_FLAK};
            flak.counterDamageWhenStruck = {0.0};

            inp.templates = {inf, flak};
            ProductionEnemyUnit erkt;
            erkt.knowledgeUnitIndex = 0;
            erkt.tile = {RKT_X, ROW_Y};
            erkt.gridId = 0;
            erkt.replacementCost = RKT_COST;
            erkt.hp = FULL_HP;
            erkt.movementPoints = RKT_MOVE;
            erkt.minRange = RKT_MIN_R;
            erkt.maxRange = RKT_MAX_R;
            erkt.canMoveAndFire = false;
            erkt.perTurnThreat = RKT_THREAT;
            inp.enemies.push_back(erkt);
            inp.sites.push_back(UnifiedProductionSite{
                .tile = {FAC_X, ROW_Y}, .owner = OwnerSign::Ours,
                .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}});

            UnifiedProductionModel model(inp);
            const std::array<TilePoint, 1> openFac{TilePoint{FAC_X, ROW_Y}};
            const ProductionPlan plan = model.planBuilds(openFac, BUDGET_8K);
            const bool infPhantom = !plan.orders.empty() &&
                plan.orders.front().unitId == QStringLiteral("INFANTRY") &&
                plan.orders.front().combatGain > MAX_SANE_INF_COMBAT;
            expect(!infPhantom && (plan.orders.empty() || plan.orders.front().unitId == QStringLiteral("FLAK")),
                   "v4.22 indirect approach-fire test: Infantry cannot claim 15x phantom combatGain marching through Rocket ring");
        }

        // 13p1. Phase B P1 combat-ferry: Harbour + Factory unlocks guarded outer island with Lander + Tank combo.
        {
            constexpr int ISL_W = 10;
            constexpr int ISL_H = 3;
            constexpr int ROW_Y = 1;
            constexpr int HOME_END_X = 2;
            constexpr int OUTER_START_X = 6;
            constexpr int SEA_GRID = 1;
            constexpr int IMPASSABLE = 9999;
            constexpr int LANDER_MOVE = 6;
            constexpr MilliFunds LANDER_COST = 12'000'000;
            constexpr MilliFunds BUDGET_22K = 22'000'000;
            constexpr MilliFunds INC_10K = 10'000'000;
            constexpr double TANK_VS_GUARD = 85.0;
            constexpr double GUARD_VS_TANK = 15.0;
            constexpr TilePoint FAC_TILE{0, ROW_Y};
            constexpr TilePoint HARB_TILE{HOME_END_X, ROW_Y};
            constexpr TilePoint GUARD_TILE{OUTER_START_X, ROW_Y};
            constexpr TilePoint CITY1_TILE{OUTER_START_X + 1, ROW_Y};
            constexpr TilePoint CITY2_TILE{OUTER_START_X + 2, ROW_Y};
            constexpr TilePoint CITY3_TILE{OUTER_START_X + 1, 0};

            MobilityCostGrid landG(ISL_W, ISL_H);
            MobilityCostGrid seaG(ISL_W, ISL_H);
            for (int y = 0; y < ISL_H; ++y)
            {
                for (int x = 0; x < ISL_W; ++x)
                {
                    const bool isLand = (x <= HOME_END_X) || (x >= OUTER_START_X);
                    const bool isSea = (x >= HOME_END_X) && (x <= OUTER_START_X);
                    landG.setTileCost(x, y, isLand ? 1 : IMPASSABLE);
                    seaG.setTileCost(x, y, isSea ? 1 : IMPASSABLE);
                }
            }

            ProductionModelInput inp;
            inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            inp.width = ISL_W;
            inp.height = ISL_H;
            inp.horizonTurns = HORIZON;
            inp.currentFunds = BUDGET_22K;
            inp.nextTurnIncome = INC_10K;
            inp.grids = {landG, seaG};

            ProductionUnitTemplate inf;
            inf.unitId = QStringLiteral("INFANTRY");
            inf.cost = INF_COST;
            inf.movementPoints = INF_MOVE;
            inf.canCapture = true;
            inf.captureRate = UNIT_HP_STEPS;
            inf.hasWeapons = true;
            inf.gridId = 0;
            inf.baseDamageVsEnemy = {INF_VS_INF};
            inf.returnDamageFromEnemy = {INF_VS_INF};
            inf.enemyFirstStrikeVsMe = {INF_VS_INF};
            inf.counterDamageWhenStruck = {INF_VS_INF};

            ProductionUnitTemplate tank;
            tank.unitId = QStringLiteral("LIGHT_TANK");
            tank.cost = TANK_COST;
            tank.movementPoints = TANK_MOVE;
            tank.maxAmmo = MAX_AMMO;
            tank.hasWeapons = true;
            tank.gridId = 0;
            tank.baseDamageVsEnemy = {TANK_VS_GUARD};
            tank.returnDamageFromEnemy = {GUARD_VS_TANK};
            tank.enemyFirstStrikeVsMe = {GUARD_VS_TANK};
            tank.counterDamageWhenStruck = {TANK_VS_GUARD};

            ProductionUnitTemplate lander;
            lander.unitId = QStringLiteral("LANDER");
            lander.cost = LANDER_COST;
            lander.movementPoints = LANDER_MOVE;
            lander.isTransporter = true;
            lander.loadingPlace = 2;
            lander.gridId = SEA_GRID;
            lander.transportableTemplateIndices = {0, 1};

            inp.templates = {inf, tank, lander};
            inp.enemies = {
                ProductionEnemyUnit{.knowledgeUnitIndex = 0, .tile = GUARD_TILE, .gridId = 0,
                                    .replacementCost = TANK_COST, .hp = FULL_HP,
                                    .movementPoints = TANK_MOVE, .canMoveAndFire = true},
            };
            inp.properties = {
                ProductionCapturableProperty{.tile = CITY1_TILE, .income = INF_COST,
                                             .owner = OwnerSign::Enemy, .claimedTurn = HORIZON},
                ProductionCapturableProperty{.tile = CITY2_TILE, .income = INF_COST,
                                             .owner = OwnerSign::Enemy, .claimedTurn = HORIZON},
                ProductionCapturableProperty{.tile = CITY3_TILE, .income = INF_COST,
                                             .owner = OwnerSign::Enemy, .claimedTurn = HORIZON},
            };
            inp.friendlyPassengers = {
                ProductionFriendlyPassenger{.tile = {1, ROW_Y}, .gridId = 0, .movementPoints = INF_MOVE,
                                            .canCapture = true, .captureRate = UNIT_HP_STEPS,
                                            .liveCapital = INF_COST, .templateIndex = 0},
            };
            inp.sites = {
                UnifiedProductionSite{.tile = FAC_TILE, .owner = OwnerSign::Ours,
                                      .buildingId = QStringLiteral("FACTORY"),
                                      .buildableTemplateIndices = {0, 1}},
                UnifiedProductionSite{.tile = HARB_TILE, .owner = OwnerSign::Ours,
                                      .buildingId = QStringLiteral("HARBOUR"),
                                      .buildableTemplateIndices = {2}},
            };

            UnifiedProductionModel model(inp);
            const std::array<TilePoint, 2> openSites{FAC_TILE, HARB_TILE};
            const ProductionPlan plan = model.planBuilds(openSites, BUDGET_22K);
            bool builtLander = false;
            bool builtTank = false;
            for (const auto & o : plan.orders)
            {
                if (o.unitId == QStringLiteral("LANDER"))
                    builtLander = true;
                if (o.unitId == QStringLiteral("LIGHT_TANK"))
                    builtTank = true;
            }
            expect(builtLander && builtTank && plan.totalValue > 0,
                   "Phase B 13p1 combat-ferry: Harbour + Factory builds Lander + Tank to clear guarded outer island");
        }

        // 13p2. Phase B P3 domain-agnostic combined-arms island unlock: Air attacker clearing outer island guard credits guarded properties.
        {
            constexpr int AIR_W = 10;
            constexpr int AIR_H = 3;
            constexpr int ROW_Y = 1;
            constexpr int HOME_END_X = 2;
            constexpr int OUTER_START_X = 6;
            constexpr int AIR_GRID = 1;
            constexpr int IMPASSABLE = 9999;
            constexpr int AIR_MOVE = 6;
            constexpr MilliFunds BUDGET_10K = 10'000'000;
            constexpr MilliFunds INC_10K = 10'000'000;
            constexpr TilePoint AIRP_TILE{1, ROW_Y};
            constexpr TilePoint GUARD_TILE{OUTER_START_X, ROW_Y};
            constexpr TilePoint CITY1_TILE{OUTER_START_X + 1, ROW_Y};
            constexpr TilePoint CITY2_TILE{OUTER_START_X + 2, ROW_Y};

            MobilityCostGrid landG(AIR_W, AIR_H);
            MobilityCostGrid airG(AIR_W, AIR_H);
            for (int y = 0; y < AIR_H; ++y)
            {
                for (int x = 0; x < AIR_W; ++x)
                {
                    const bool isLand = (x <= HOME_END_X) || (x >= OUTER_START_X);
                    landG.setTileCost(x, y, isLand ? 1 : IMPASSABLE);
                    airG.setTileCost(x, y, 1);
                }
            }

            const auto evalAirPlan = [&](bool includeGuardedCities) -> ProductionPlan {
                ProductionModelInput inp;
                inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
                inp.width = AIR_W;
                inp.height = AIR_H;
                inp.horizonTurns = HORIZON;
                inp.currentFunds = BUDGET_10K;
                inp.nextTurnIncome = INC_10K;
                inp.grids = {landG, airG};

                ProductionUnitTemplate heli;
                heli.unitId = QStringLiteral("K_HELI");
                heli.cost = HELI_COST;
                heli.movementPoints = AIR_MOVE;
                heli.maxAmmo = MAX_AMMO;
                heli.hasWeapons = true;
                heli.bypassesGroundDefense = true;
                heli.gridId = AIR_GRID;
                heli.baseDamageVsEnemy = {HELI_VS_INF};
                heli.returnDamageFromEnemy = {INF_VS_HELI};
                heli.enemyFirstStrikeVsMe = {INF_VS_HELI};
                heli.counterDamageWhenStruck = {HELI_VS_INF};

                inp.templates = {heli};
                inp.enemies = {
                    ProductionEnemyUnit{.knowledgeUnitIndex = 0, .tile = GUARD_TILE, .gridId = 0,
                                        .replacementCost = INF_COST, .hp = FULL_HP,
                                        .movementPoints = INF_MOVE, .canMoveAndFire = true,
                                        .canCapture = true, .captureRate = UNIT_HP_STEPS},
                };
                if (includeGuardedCities)
                {
                    inp.properties = {
                        ProductionCapturableProperty{.tile = CITY1_TILE, .income = INF_COST,
                                                     .owner = OwnerSign::Neutral, .claimedTurn = HORIZON},
                        ProductionCapturableProperty{.tile = CITY2_TILE, .income = INF_COST,
                                                     .owner = OwnerSign::Neutral, .claimedTurn = HORIZON},
                    };
                }
                inp.sites = {
                    UnifiedProductionSite{.tile = AIRP_TILE, .owner = OwnerSign::Ours,
                                          .buildingId = QStringLiteral("AIRPORT"),
                                          .buildableTemplateIndices = {0}},
                };
                UnifiedProductionModel model(inp);
                const std::array<TilePoint, 1> openAir{AIRP_TILE};
                return model.planBuilds(openAir, BUDGET_10K);
            };

            const ProductionPlan withCities = evalAirPlan(true);
            const ProductionPlan withoutCities = evalAirPlan(false);
            expect(!withCities.orders.empty() && withCities.totalValue > withoutCities.totalValue,
                   "Phase B 13p2 combined-arms Air unlock: clearing outer island guard credits guarded cities for Air attacker");
        }

        // 13p3. Phase B P4 generic resupply production credit: building resupply unit saves endangered high-value ally.
        {
            constexpr int RES_W = 10;
            constexpr int RES_H = 3;
            constexpr int ROW_Y = 1;
            constexpr int SUPP_MOVE = 6;
            constexpr MilliFunds SUPP_COST = 5'000'000;
            constexpr MilliFunds ENDANGERED_CAP = 20'000'000;
            constexpr MilliFunds BUDGET_6K = 6'000'000;
            constexpr MilliFunds INC_6K = 6'000'000;
            constexpr int CRASH_DAY_THREE = 3;
            constexpr TilePoint FAC_TILE{1, ROW_Y};
            constexpr TilePoint ALLY_TILE{5, ROW_Y};

            MobilityCostGrid openG(RES_W, RES_H);
            for (int y = 0; y < RES_H; ++y)
                for (int x = 0; x < RES_W; ++x)
                    openG.setTileCost(x, y, 1);

            ProductionModelInput inp;
            inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            inp.width = RES_W;
            inp.height = RES_H;
            inp.horizonTurns = HORIZON;
            inp.currentFunds = BUDGET_6K;
            inp.nextTurnIncome = INC_6K;
            inp.grids = {openG};

            ProductionUnitTemplate supp;
            supp.unitId = QStringLiteral("SUPPORT_UNIT");
            supp.cost = SUPP_COST;
            supp.movementPoints = SUPP_MOVE;
            supp.canResupplyUnits = true;
            supp.gridId = 0;

            inp.templates = {supp};
            inp.fuelEndangeredUnits = {
                ProductionFuelEndangeredUnit{.tile = ALLY_TILE, .liveCapital = ENDANGERED_CAP, .crashDay = CRASH_DAY_THREE},
            };
            inp.sites = {
                UnifiedProductionSite{.tile = FAC_TILE, .owner = OwnerSign::Ours,
                                      .buildingId = QStringLiteral("FACTORY"),
                                      .buildableTemplateIndices = {0}},
            };

            UnifiedProductionModel model(inp);
            const std::array<TilePoint, 1> openFac{FAC_TILE};
            const ProductionPlan plan = model.planBuilds(openFac, BUDGET_6K);
            expect(!plan.orders.empty() &&
                       plan.orders.front().unitId == QStringLiteral("SUPPORT_UNIT") &&
                       plan.orders.front().resupplyGain > 0 &&
                       plan.totalValue > 0,
                   "Phase B 13p3 generic resupply production: building support unit saves fuel-endangered ally with positive resupplyGain");
        }
    }

    void run(ExpectFn expect)
    {
        runShard01(expect);
        runShard02(expect);
        runShard03(expect);
        runShard04(expect);
        runShard05(expect);
        runShard06(expect);
        runShard07(expect);
        runShard08(expect);
        runShard09(expect);
        runShard10(expect);
        runShard11(expect);
        runShard12(expect);
    }
}
