#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/unifiedteamvalue_common.h"

namespace UnifiedTeamValueTests
{
    void runShard02(ExpectFn expect)
    {
        // 12. Conserved action-economy coverage: two open factories fill both slots against multi-unit army instead of base-skipping.
        {
            constexpr int PROD_W = 8;
            constexpr int PROD_H = 2;
            MobilityCostGrid grid(PROD_W, PROD_H);
            for (int y = 0; y < PROD_H; ++y)
                for (int x = 0; x < PROD_W; ++x)
                    grid.setTileCost(x, y, 1);

            ProductionModelInput inp;
            inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            inp.width = PROD_W;
            inp.height = PROD_H;
            inp.horizonTurns = 10;
            inp.currentFunds = 14'000'000;
            inp.nextTurnIncome = 14'000'000;
            inp.totalFriendlyCombatCapital = 20'000'000;
            inp.totalEnemyCombatCapital = 20'000'000;
            inp.grids.push_back(grid);

            for (int i = 0; i < 3; ++i)
            {
                ProductionEnemyUnit tank;
                tank.tile = {6, i % PROD_H};
                tank.replacementCost = 7'000'000;
                tank.hp = 10.0;
                tank.movementPoints = 6;
                inp.enemies.push_back(tank);
            }
            for (int i = 0; i < 4; ++i)
            {
                ProductionEnemyUnit inf;
                inf.tile = {5, i % PROD_H};
                inf.replacementCost = 1'000'000;
                inf.hp = 10.0;
                inf.movementPoints = 3;
                inp.enemies.push_back(inf);
            }

            ProductionUnitTemplate lightTank;
            lightTank.unitId = QStringLiteral("LIGHT_TANK");
            lightTank.cost = 7'000'000;
            lightTank.movementPoints = 6;
            lightTank.maxAmmo = 9;
            lightTank.hasWeapons = true;
            lightTank.gridId = 0;
            lightTank.baseDamageVsEnemy = {55.0, 55.0, 55.0, 75.0, 75.0, 75.0, 75.0};
            lightTank.returnDamageFromEnemy = {55.0, 55.0, 55.0, 5.0, 5.0, 5.0, 5.0};
            lightTank.enemyFirstStrikeVsMe = {55.0, 55.0, 55.0, 5.0, 5.0, 5.0, 5.0};
            lightTank.counterDamageWhenStruck = {55.0, 55.0, 55.0, 75.0, 75.0, 75.0, 75.0};

            ProductionUnitTemplate neoTank;
            neoTank.unitId = QStringLiteral("NEOTANK");
            neoTank.cost = 22'000'000;
            neoTank.movementPoints = 6;
            neoTank.maxAmmo = 9;
            neoTank.hasWeapons = true;
            neoTank.gridId = 0;
            neoTank.baseDamageVsEnemy = {105.0, 105.0, 105.0, 125.0, 125.0, 125.0, 125.0};
            neoTank.returnDamageFromEnemy = {15.0, 15.0, 15.0, 1.0, 1.0, 1.0, 1.0};
            neoTank.enemyFirstStrikeVsMe = {15.0, 15.0, 15.0, 1.0, 1.0, 1.0, 1.0};
            neoTank.counterDamageWhenStruck = {105.0, 105.0, 105.0, 125.0, 125.0, 125.0, 125.0};

            inp.templates = {lightTank, neoTank};
            inp.sites = {
                UnifiedProductionSite{.tile = {0, 0}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}},
                UnifiedProductionSite{.tile = {0, 1}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1}},
            };
            inp.ownStrategicLoss.emplace(std::pair{1, 0}, 4'000'000);

            UnifiedProductionModel prodModel(inp);
            const std::array<TilePoint, 2> openSites{TilePoint{0, 0}, TilePoint{0, 1}};
            const ProductionPlan plan = prodModel.planBuilds(openSites, 14'000'000);
            expect(plan.orders.size() == 2 &&
                       plan.orders[0].unitId == QStringLiteral("LIGHT_TANK") &&
                       plan.orders[1].unitId == QStringLiteral("LIGHT_TANK"),
                   "conserved coverage test: fills both open factories with 2x LIGHT_TANK instead of base-skipping for NEOTANK");
            expect(prodModel.ownStrategicCaptureLoss({1, 0}, 10) > 0 &&
                       prodModel.enemyCaptureInterruptStrategicValue({1, 0}, 2, 10) > 0,
                   "strategic capture mirror test: own Com Tower loss and interrupt denial are positive");
        }

        // 13. Amber Valley awds_unit 3-factory test: fills all 3 factories instead of base-skipping for 1x NEOTANK,
        // and fills spare factory with INFANTRY screen/contested capper even when all neutral properties are claimed.
        {
            ProductionModelInput inp;
            inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            inp.width = 16;
            inp.height = 12;
            inp.horizonTurns = 10;
            inp.currentFunds = 24'000'000;
            inp.nextTurnIncome = 15'000'000;
            inp.friendlyDirectCapital = 7'000'000;
            inp.enemyDirectCapital = 16'000'000;
            inp.totalFriendlyCombatCapital = 13'000'000;
            inp.totalEnemyCombatCapital = 22'000'000;
            inp.friendlyScreenBodies = 2;
            inp.enemyDirectCount = 2;
            inp.friendlyCombatUnitCount = 2;
            MobilityCostGrid amberGrid(16, 12);
            for (int y = 0; y < 12; ++y)
                for (int x = 0; x < 16; ++x)
                    amberGrid.setTileCost(x, y, 1);
            inp.grids.push_back(amberGrid);
            inp.enemies = {
                ProductionEnemyUnit{.tile = {2, 2}, .replacementCost = 9'000'000, .hp = 10.0, .movementPoints = 6, .canMoveAndFire = true},
                ProductionEnemyUnit{.tile = {13, 2}, .replacementCost = 7'000'000, .hp = 10.0, .movementPoints = 6, .canMoveAndFire = true},
                ProductionEnemyUnit{.tile = {8, 3}, .replacementCost = 6'000'000, .hp = 10.0, .movementPoints = 5, .minRange = 2, .maxRange = 3, .canMoveAndFire = false},
                ProductionEnemyUnit{.tile = {3, 4}, .replacementCost = 1'000'000, .hp = 10.0, .movementPoints = 3, .canMoveAndFire = true},
                ProductionEnemyUnit{.tile = {12, 4}, .replacementCost = 1'000'000, .hp = 10.0, .movementPoints = 3, .canMoveAndFire = true},
            };
            inp.properties = {
                ProductionCapturableProperty{.tile = {2, 6}, .income = 1'000'000, .owner = OwnerSign::Enemy, .claimedTurn = 10},
                ProductionCapturableProperty{.tile = {13, 6}, .income = 1'000'000, .owner = OwnerSign::Enemy, .claimedTurn = 10},
            };

            ProductionUnitTemplate inf;
            inf.unitId = QStringLiteral("INFANTRY");
            inf.cost = 1'000'000;
            inf.movementPoints = 3;
            inf.canCapture = true;
            inf.captureRate = 10;
            inf.hasWeapons = true;
            inf.gridId = 0;
            inf.baseDamageVsEnemy = {7.0, 5.0, 15.0, 55.0, 55.0};
            inf.returnDamageFromEnemy = {75.0, 75.0, 0.0, 55.0, 55.0};
            inf.enemyFirstStrikeVsMe = {75.0, 75.0, 90.0, 55.0, 55.0};
            inf.counterDamageWhenStruck = {7.0, 5.0, 0.0, 55.0, 55.0};

            ProductionUnitTemplate arty;
            arty.unitId = QStringLiteral("ARTILLERY");
            arty.cost = 6'000'000;
            arty.movementPoints = 5;
            arty.minRange = 2;
            arty.maxRange = 3;
            arty.maxAmmo = 9;
            arty.canMoveAndFire = false;
            arty.hasWeapons = true;
            arty.gridId = 0;
            arty.baseDamageVsEnemy = {-1.0, 70.0, 75.0, 90.0, 90.0};
            arty.returnDamageFromEnemy = {0.0, 0.0, 0.0, 0.0, 0.0};
            arty.enemyFirstStrikeVsMe = {65.0, 70.0, 75.0, 15.0, 15.0};
            arty.counterDamageWhenStruck = {0.0, 0.0, 0.0, 0.0, 0.0};

            ProductionUnitTemplate tank;
            tank.unitId = QStringLiteral("LIGHT_TANK");
            tank.cost = 7'000'000;
            tank.movementPoints = 6;
            tank.maxAmmo = 9;
            tank.hasWeapons = true;
            tank.gridId = 0;
            tank.baseDamageVsEnemy = {-1.0, 55.0, 70.0, 75.0, 75.0};
            tank.returnDamageFromEnemy = {0.0, 55.0, 0.0, 5.0, 5.0};
            tank.enemyFirstStrikeVsMe = {55.0, 55.0, 70.0, 5.0, 5.0};
            tank.counterDamageWhenStruck = {6.0, 55.0, 0.0, 75.0, 75.0};

            ProductionUnitTemplate flak;
            flak.unitId = QStringLiteral("FLAK");
            flak.cost = 8'000'000;
            flak.movementPoints = 6;
            flak.maxAmmo = 9;
            flak.hasWeapons = true;
            flak.gridId = 0;
            flak.baseDamageVsEnemy = {120.0, 25.0, 50.0, 105.0, 105.0};
            flak.returnDamageFromEnemy = {25.0, 65.0, 0.0, 5.0, 5.0};
            flak.enemyFirstStrikeVsMe = {25.0, 65.0, 70.0, 5.0, 5.0};
            flak.counterDamageWhenStruck = {120.0, 25.0, 0.0, 105.0, 105.0};

            ProductionUnitTemplate neo;
            neo.unitId = QStringLiteral("NEOTANK");
            neo.cost = 22'000'000;
            neo.movementPoints = 6;
            neo.maxAmmo = 8;
            neo.hasWeapons = true;
            neo.gridId = 0;
            neo.baseDamageVsEnemy = {22.0, 105.0, 115.0, 125.0, 125.0};
            neo.returnDamageFromEnemy = {25.0, 15.0, 0.0, 1.0, 1.0};
            neo.enemyFirstStrikeVsMe = {25.0, 15.0, 40.0, 1.0, 1.0};
            neo.counterDamageWhenStruck = {22.0, 105.0, 0.0, 125.0, 125.0};

            inp.templates = {inf, arty, tank, flak, neo};
            inp.sites = {
                UnifiedProductionSite{.tile = {2, 10}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1, 2, 3, 4}},
                UnifiedProductionSite{.tile = {8, 10}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1, 2, 3, 4}},
                UnifiedProductionSite{.tile = {13, 10}, .owner = OwnerSign::Ours, .buildingId = QStringLiteral("FACTORY"), .buildableTemplateIndices = {0, 1, 2, 3, 4}},
            };
            UnifiedProductionModel amberModel(inp);
            const std::array<TilePoint, 3> allThree{TilePoint{2, 10}, TilePoint{8, 10}, TilePoint{13, 10}};
            const ProductionPlan plan24k = amberModel.planBuilds(allThree, 24'000'000);
            expect(plan24k.orders.size() == 3,
                   "amber valley awds_unit 24k test: fills all 3 ground factories with combined arms instead of base-skipping for 1x NEOTANK");
            const ProductionPlan plan9k = amberModel.planBuilds(allThree, 9'000'000);
            expect(plan9k.orders.size() >= 2,
                   "amber valley awds_unit 9k test: uses spare factories for screen/capper infantry instead of idling");

            // Day 5 pre-tank test: with 0 friendly direct armor, 12k cash, 1 projected enemy Tank + 6 enemy Inf + 3 distant neutrals,
            // AI builds its first LIGHT_TANK on Day 5 instead of spamming 3x INF or 2x unscreened ARTILLERY.
            ProductionModelInput d5Inp = inp;
            d5Inp.currentFunds = 12'000'000;
            d5Inp.nextTurnIncome = 8'000'000;
            d5Inp.friendlyDirectCapital = 0;
            d5Inp.totalFriendlyCombatCapital = 0;
            d5Inp.friendlyCombatUnitCount = 0;
            d5Inp.friendlyScreenBodies = 8;
            d5Inp.enemyDirectCapital = 7'000'000;
            d5Inp.totalEnemyCombatCapital = 7'000'000;
            d5Inp.enemyDirectCount = 1;
            d5Inp.enemies = {
                ProductionEnemyUnit{.tile = {13, 1}, .replacementCost = 7'000'000, .hp = 10.0, .movementPoints = 6, .canMoveAndFire = true, .isProjected = true},
                ProductionEnemyUnit{.tile = {3, 5}, .replacementCost = 1'000'000, .hp = 10.0, .movementPoints = 3, .canMoveAndFire = true, .canCapture = true, .captureRate = 10},
                ProductionEnemyUnit{.tile = {5, 5}, .replacementCost = 1'000'000, .hp = 10.0, .movementPoints = 3, .canMoveAndFire = true, .canCapture = true, .captureRate = 10},
                ProductionEnemyUnit{.tile = {8, 5}, .replacementCost = 1'000'000, .hp = 10.0, .movementPoints = 3, .canMoveAndFire = true, .canCapture = true, .captureRate = 10},
                ProductionEnemyUnit{.tile = {11, 5}, .replacementCost = 1'000'000, .hp = 10.0, .movementPoints = 3, .canMoveAndFire = true, .canCapture = true, .captureRate = 10},
                ProductionEnemyUnit{.tile = {13, 5}, .replacementCost = 1'000'000, .hp = 10.0, .movementPoints = 3, .canMoveAndFire = true, .canCapture = true, .captureRate = 10},
            };
            d5Inp.properties = {
                ProductionCapturableProperty{.tile = {2, 6}, .income = 1'000'000, .owner = OwnerSign::Neutral, .claimedTurn = 10},
                ProductionCapturableProperty{.tile = {13, 6}, .income = 1'000'000, .owner = OwnerSign::Neutral, .claimedTurn = 10},
                ProductionCapturableProperty{.tile = {8, 3}, .income = 1'000'000, .owner = OwnerSign::Neutral, .claimedTurn = 10},
            };
            for (auto & tmpl : d5Inp.templates)
            {
                if (tmpl.unitId == QStringLiteral("INFANTRY"))
                {
                    tmpl.baseDamageVsEnemy = {5.0, 55.0, 55.0, 55.0, 55.0, 55.0};
                    tmpl.returnDamageFromEnemy = {75.0, 55.0, 55.0, 55.0, 55.0, 55.0};
                    tmpl.enemyFirstStrikeVsMe = {75.0, 55.0, 55.0, 55.0, 55.0, 55.0};
                    tmpl.counterDamageWhenStruck = {5.0, 55.0, 55.0, 55.0, 55.0, 55.0};
                }
                else if (tmpl.unitId == QStringLiteral("ARTILLERY"))
                {
                    tmpl.baseDamageVsEnemy = {70.0, 90.0, 90.0, 90.0, 90.0, 90.0};
                    tmpl.returnDamageFromEnemy = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
                    tmpl.enemyFirstStrikeVsMe = {70.0, 15.0, 15.0, 15.0, 15.0, 15.0};
                    tmpl.counterDamageWhenStruck = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
                }
                else if (tmpl.unitId == QStringLiteral("LIGHT_TANK"))
                {
                    tmpl.baseDamageVsEnemy = {55.0, 75.0, 75.0, 75.0, 75.0, 75.0};
                    tmpl.returnDamageFromEnemy = {55.0, 5.0, 5.0, 5.0, 5.0, 5.0};
                    tmpl.enemyFirstStrikeVsMe = {55.0, 5.0, 5.0, 5.0, 5.0, 5.0};
                    tmpl.counterDamageWhenStruck = {55.0, 75.0, 75.0, 75.0, 75.0, 75.0};
                }
                else if (tmpl.unitId == QStringLiteral("FLAK"))
                {
                    tmpl.baseDamageVsEnemy = {25.0, 105.0, 105.0, 105.0, 105.0, 105.0};
                    tmpl.returnDamageFromEnemy = {65.0, 5.0, 5.0, 5.0, 5.0, 5.0};
                    tmpl.enemyFirstStrikeVsMe = {65.0, 5.0, 5.0, 5.0, 5.0, 5.0};
                    tmpl.counterDamageWhenStruck = {25.0, 105.0, 105.0, 105.0, 105.0, 105.0};
                }
                else if (tmpl.unitId == QStringLiteral("NEOTANK"))
                {
                    tmpl.baseDamageVsEnemy = {105.0, 125.0, 125.0, 125.0, 125.0, 125.0};
                    tmpl.returnDamageFromEnemy = {15.0, 1.0, 1.0, 1.0, 1.0, 1.0};
                    tmpl.enemyFirstStrikeVsMe = {15.0, 1.0, 1.0, 1.0, 1.0, 1.0};
                    tmpl.counterDamageWhenStruck = {105.0, 125.0, 125.0, 125.0, 125.0, 125.0};
                }
            }
            UnifiedProductionModel d5Model(d5Inp);
            const ProductionPlan planD5 = d5Model.planBuilds(allThree, 12'000'000);
            const bool builtTankD5 = std::ranges::any_of(planD5.orders, [](const ProductionBuildOrder & o) {
                return o.unitId == QStringLiteral("LIGHT_TANK");
            });
            const bool builtArtyWithoutFrontline = std::ranges::any_of(planD5.orders, [](const ProductionBuildOrder & o) {
                return o.unitId == QStringLiteral("ARTILLERY");
            });
            expect(planD5.orders.size() == 3 && builtTankD5 && !builtArtyWithoutFrontline,
                   "amber valley Day 5 test: builds first LIGHT_TANK + 2x INF instead of 3x INF or unscreened ARTILLERY");
        }

        // 14. Conserved matchup-aware front routing: Anti-Air routes toward B-Copter over closer Infantry,
        // and two Tanks split across uncovered Left and Right enemy Tank fronts.
        {
            constexpr int ROUTE_W = 16;
            constexpr int ROUTE_H = 10;
            BattlefieldKnowledge knowledge;
            CombatTerrain local;
            local.width = ROUTE_W;
            local.height = ROUTE_H;
            MobilityCostGrid routeGrid(ROUTE_W, ROUTE_H);
            for (int y = 0; y < ROUTE_H; ++y)
                for (int x = 0; x < ROUTE_W; ++x)
                    routeGrid.setTileCost(x, y, 1);
            local.grids.push_back(routeGrid);

            const auto makePawn = [](bool enemy, bool capper, int move, TilePoint tile, int id, MilliFunds cost) {
                CombatPawn p;
                p.present = true;
                p.enemy = enemy;
                p.capper = capper;
                p.grid = 0;
                p.travelGrid = 0;
                p.movement = move;
                p.tile = tile;
                p.engineUnitId = id;
                p.replacementCost = cost;
                p.realHp = static_cast<double>(UNIT_HP_STEPS);
                return p;
            };
            // 0: friendly AA, 1: Tank A, 2: Tank B; 3: enemy Inf (closer), 4: enemy B-Copter (far left), 5: Left Tank, 6: Right Tank.
            local.units = {
                makePawn(false, false, 6, {7, 8}, 100, 8'000'000),
                makePawn(false, false, 6, {7, 8}, 101, 7'000'000),
                makePawn(false, false, 6, {7, 8}, 102, 7'000'000),
                makePawn(true, true, 3, {7, 6}, 200, 1'000'000),
                makePawn(true, false, 6, {1, 2}, 201, 9'000'000),
                makePawn(true, false, 6, {1, 3}, 202, 7'000'000),
                makePawn(true, false, 6, {14, 3}, 203, 7'000'000),
            };
            local.weapon = [](int attacker, int defender, int) -> double {
                if (attacker == 0)
                {
                    if (defender == 4) return 120.0;
                    if (defender == 3) return 105.0;
                    if (defender == 5 || defender == 6) return 25.0;
                }
                if (attacker == 1 || attacker == 2)
                {
                    if (defender == 5 || defender == 6) return 55.0;
                    if (defender == 3) return 75.0;
                    return 0.0;
                }
                if (attacker == 4 && (defender == 1 || defender == 2)) return 55.0;
                if ((attacker == 5 || attacker == 6) && defender == 0) return 65.0;
                if ((attacker == 5 || attacker == 6) && (defender == 1 || defender == 2)) return 55.0;
                return 0.0;
            };
            AssignmentInput routeInput;
            routeInput.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            routeInput.unitLinks = {{100, {7, 8}}};
            CandidateBundle w0;
            w0.bundle.unitId = 0;
            w0.bundle.origin = {7, 8};
            w0.bundle.destination = {7, 8};
            w0.bundle.path = {{7, 8}};
            w0.valuation.valid = true;
            w0.actor.hpSteps = UNIT_HP_STEPS;
            w0.actor.replacementCost = 8'000'000;
            routeInput.actors = {{0, 100, {w0}}};
            TurnPlan routePlan;
            const auto ra0 = routePlan.addAction(plannedActionFrom(routeInput.actionIds, routeInput.unitLinks, 100, w0));
            const auto rc0 = claimFor(routePlan, ra0, w0, std::nullopt);
            const auto routeOrder = routePlan.executionOrder().order;
            const std::vector<MasterActorSelection> routeSelections{
                {100, ra0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto routeBuilt = buildMasterAssignmentProblem(routeInput, {
                .sessionIdentity = 4,
                .selections = routeSelections,
                .pIncumbentPlan = &routePlan,
                .incumbentExecutionOrder = routeOrder,
            });
            expect(rc0 == ReservationResult::Granted && routeBuilt.valid() && routeBuilt.problem.has_value(),
                   "conserved front routing: problem builds cleanly");
            PropertyStockField field;
            std::vector<PropertyFacts> props;
            const ReplyBoard board{.width = ROUTE_W, .height = ROUTE_H};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            local.workLeft = &work;
            UnifiedTeamEvaluator eval(
                *routeBuilt.problem, knowledge, field, props, local, board, 1, work,
                [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                },
                [](const ReplyPassEvaluation &) { return 0; });
            // AA (ki=0) should step left toward B-Copter (1,2) rather than straight up to closer Inf (7,6).
            expect(eval.testEnemyPathDistance(0, {5, 7}) < eval.testEnemyPathDistance(0, {7, 6}),
                   "conserved front routing: AA pulls toward high-value B-Copter over closer Infantry");
            // Two Tanks (ki=1, ki=2) should split across Left (1,3) and Right (14,3) uncovered fronts.
            const bool t1Left = eval.testEnemyPathDistance(1, {3, 5}) < eval.testEnemyPathDistance(1, {12, 5});
            const bool t2Left = eval.testEnemyPathDistance(2, {3, 5}) < eval.testEnemyPathDistance(2, {12, 5});
            expect(t1Left != t2Left,
                   "conserved front routing: two Tanks split across uncovered Left and Right fronts");
        }

        // 15. Active HQ capture defense ordering: a valid ForcedLoss baseline strictly loses to any
        // Unresolved plan that interrupts the enemy HQ capper, even if the defender takes heavy material loss.
        {
            constexpr int HQ_LOSS_SECURITY = -3;
            constexpr MilliFunds BIG_PROFIT = 50'000'000;
            constexpr MilliFunds SACRIFICE_LOSS = -10'000'000;

            UnifiedTeamScore hqLossBaseline;
            hqLossBaseline.valid = true;
            hqLossBaseline.worstHqRank = {TerminalClass::ForcedLoss, HQ_LOSS_SECURITY, 0, 0};
            hqLossBaseline.worstEconomicValue = BIG_PROFIT;

            UnifiedTeamScore hqSavedSacrifice;
            hqSavedSacrifice.valid = true;
            hqSavedSacrifice.worstHqRank = {TerminalClass::Unresolved, 0, 0, 0};
            hqSavedSacrifice.worstEconomicValue = SACRIFICE_LOSS;

            UnifiedTeamScore invalidScore;
            expect(hqLossBaseline.strictlyBetterThan(invalidScore),
                   "hq capture defense: ForcedLoss baseline stays valid so search seeds do not abort before sweeps");
            expect(hqSavedSacrifice.strictlyBetterThan(hqLossBaseline) &&
                       !hqLossBaseline.strictlyBetterThan(hqSavedSacrifice),
                   "hq capture defense: interrupting active HQ capture strictly beats ForcedLoss regardless of material");
        }

        // 16. Indirect stock cover: an exposed Artillery inside Enemy Tank reach/blind spot never unblocks an enemy city.
        {
            constexpr int COV_W = 8;
            constexpr int COV_H = 6;
            constexpr MilliFunds ARTY_COST = 6'000'000;
            constexpr MilliFunds TANK_COST = 7'000'000;
            constexpr double ARTY_VS_TANK_DMG = 70.0;
            constexpr double TANK_VS_ARTY_DMG = 70.0;
            constexpr double TANK_VS_INF_DMG = 75.0;
            constexpr TilePoint EXPOSED_ARTY_TILE{4, 3};
            constexpr TilePoint SAFE_ARTY_TILE{3, 4};
            constexpr TilePoint ENEMY_CITY{5, 4};
            constexpr TilePoint ENEMY_TANK_TILE{5, 3};
            constexpr TilePoint ENEMY_INF_TILE{6, 4};

            BattlefieldKnowledge knowledge;
            CombatTerrain local;
            local.width = COV_W;
            local.height = COV_H;
            MobilityCostGrid grid(COV_W, COV_H);
            for (int y = 0; y < COV_H; ++y)
                for (int x = 0; x < COV_W; ++x)
                    grid.setTileCost(x, y, 1);
            local.grids.push_back(grid);

            // 0: friendly Artillery, 1: enemy Tank, 2: enemy Inf.
            CombatPawn pArty;
            pArty.present = true;
            pArty.enemy = false;
            pArty.tile = EXPOSED_ARTY_TILE;
            pArty.movement = 5;
            pArty.grid = 0;
            pArty.realHp = static_cast<double>(UNIT_HP_STEPS);
            pArty.replacementCost = ARTY_COST;
            CombatPawn pTank;
            pTank.present = true;
            pTank.enemy = true;
            pTank.tile = ENEMY_TANK_TILE;
            pTank.movement = 6;
            pTank.grid = 0;
            pTank.realHp = static_cast<double>(UNIT_HP_STEPS);
            pTank.replacementCost = TANK_COST;
            CombatPawn pInf;
            pInf.present = true;
            pInf.enemy = true;
            pInf.capper = true;
            pInf.tile = ENEMY_INF_TILE;
            pInf.movement = 3;
            pInf.grid = 0;
            pInf.realHp = static_cast<double>(UNIT_HP_STEPS);
            pInf.replacementCost = 1'000'000;
            constexpr double INF_VS_ARTY_DMG = 15.0;
            constexpr int ARTY_MIN_RANGE = 2;
            constexpr int ARTY_MAX_RANGE = 3;
            constexpr int TANK_MOVE = 6;
            local.units = {pArty, pTank, pInf};
            local.weapon = [=](int att, int def, int range) -> double {
                if (att == 0 && (def == 1 || def == 2) && range >= ARTY_MIN_RANGE && range <= ARTY_MAX_RANGE)
                    return ARTY_VS_TANK_DMG;
                if (att == 1 && range == 1)
                    return def == 0 ? TANK_VS_ARTY_DMG : TANK_VS_INF_DMG;
                if (att == 2 && def == 0 && range == 1)
                    return INF_VS_ARTY_DMG;
                return 0.0;
            };

            CandidateBundle w;
            w.bundle.unitId = 0;
            w.bundle.origin = EXPOSED_ARTY_TILE;
            w.bundle.destination = EXPOSED_ARTY_TILE;
            w.bundle.path = {EXPOSED_ARTY_TILE};
            w.valuation.valid = true;
            w.actor.hpSteps = UNIT_HP_STEPS;
            w.actor.replacementCost = ARTY_COST;
            AssignmentInput input;
            input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            input.unitLinks = {{700, EXPOSED_ARTY_TILE}, {701, ENEMY_TANK_TILE}, {702, ENEMY_INF_TILE}};
            input.actors = {{0, 700, {w}}};
            TurnPlan plan;
            const auto a0 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, 700, w));
            const auto r0 = claimFor(plan, a0, w, std::nullopt);
            const auto order = plan.executionOrder().order;
            const std::vector<MasterActorSelection> selections{{700, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW}};
            const auto built = buildMasterAssignmentProblem(input, {
                .sessionIdentity = 6,
                .selections = selections,
                .pIncumbentPlan = &plan,
                .incumbentExecutionOrder = order,
            });
            expect(r0 == ReservationResult::Granted && built.valid() && built.problem.has_value(),
                   "indirect stock cover: problem builds cleanly");
            PropertyStockField field;
            std::vector<PropertyFacts> props;
            const ReplyBoard board{.width = COV_W, .height = COV_H};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            local.workLeft = &work;
            UnifiedTeamEvaluator eval(
                *built.problem, knowledge, field, props, local, board, 1, work,
                [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                },
                [](const ReplyPassEvaluation &) { return 0; });

            using CoverActor = std::decay_t<decltype(eval)>::CaptureCoverActor;
            const CoverActor exposedArty{0, EXPOSED_ARTY_TILE, static_cast<double>(UNIT_HP_STEPS), 0, ARTY_MIN_RANGE, ARTY_MAX_RANGE, ARTY_COST};
            const CoverActor safeArty{0, SAFE_ARTY_TILE, static_cast<double>(UNIT_HP_STEPS), 0, ARTY_MIN_RANGE, ARTY_MAX_RANGE, ARTY_COST};
            const CoverActor enemyTank{1, ENEMY_TANK_TILE, static_cast<double>(UNIT_HP_STEPS), TANK_MOVE, 1, 1, TANK_COST};
            const CoverActor slowInf{2, ENEMY_INF_TILE, static_cast<double>(UNIT_HP_STEPS), 1, 1, 1, 1'000'000};
            expect(!eval.testCaptureTileCovered(exposedArty, enemyTank, ENEMY_CITY),
                   "indirect stock cover: exposed Artillery adjacent to Enemy Tank cannot cover city (5,4)");
            expect(eval.testCaptureTileCovered(safeArty, slowInf, ENEMY_CITY),
                   "indirect stock cover: screened Artillery outside slow defender reach covers city (5,4)");
        }

        // 17. Attack ordering: Artillery fires before Mech even when greedy Mech -> Artillery CombinedFire edge exists.
        {
            constexpr int ORD_W = 6;
            constexpr int ORD_H = 3;
            constexpr MilliFunds MECH_COST = 3'000'000;
            constexpr MilliFunds ARTY_COST = 6'000'000;
            constexpr std::int32_t MECH_ID = 5;
            constexpr std::int32_t ARTY_ID = 18;
            constexpr std::int32_t ENEMY_MECH_ID = 20;
            constexpr TilePoint MECH_ORIGIN{4, 1};
            constexpr TilePoint MECH_DEST{3, 1};
            constexpr TilePoint ARTY_POS{5, 1};
            constexpr TilePoint ENEMY_POS{2, 1};

            MobilityCostGrid plain(ORD_W, ORD_H);
            for (int y = 0; y < ORD_H; ++y)
                for (int x = 0; x < ORD_W; ++x)
                    plain.setTileCost(x, y, 1);

            auto localPtr = std::make_shared<CombatTerrain>();
            CombatTerrain & local = *localPtr;
            local.width = ORD_W;
            local.height = ORD_H;
            local.grids.push_back(plain);

            auto makeUnit = [](bool enemy, int move, TilePoint tile, int id, MilliFunds cost) {
                CombatPawn p;
                p.present = true;
                p.enemy = enemy;
                p.grid = 0;
                p.travelGrid = 0;
                p.movement = move;
                p.tile = tile;
                p.engineUnitId = id;
                p.replacementCost = cost;
                p.realHp = static_cast<double>(UNIT_HP_STEPS);
                return p;
            };
            // 0: Friendly Mech, 1: Friendly Artillery, 2: Enemy Mech.
            local.units = {
                makeUnit(false, 2, MECH_ORIGIN, MECH_ID, MECH_COST),
                makeUnit(false, 5, ARTY_POS, ARTY_ID, ARTY_COST),
                makeUnit(true, 2, ENEMY_POS, ENEMY_MECH_ID, MECH_COST),
            };
            local.ownFire = [](int a, TilePoint, int b, double actorHp, double targetHp, std::array<int, 2>) {
                constexpr double ARTY_DMG = 70.0;
                constexpr double MECH_DMG = 55.0;
                constexpr double MECH_COUNTER = 50.0;
                if (a == 1 && b == 2)
                    return OwnFireReport{ARTY_DMG, -1.0, 0, -1};
                if (a == 0 && b == 2)
                {
                    const double dmg = MECH_DMG * (ceilHpSteps(actorHp) / static_cast<double>(UNIT_HP_STEPS));
                    const double rem = targetHp - dmg / 10.0;
                    const double ctr = rem > 0.0 ? MECH_COUNTER * (ceilHpSteps(rem) / static_cast<double>(UNIT_HP_STEPS)) : -1.0;
                    return OwnFireReport{dmg, ctr, 0, ctr > 0.0 ? 0 : -1};
                }
                return OwnFireReport{};
            };

            auto makeWaitOpt = [](int ki, TilePoint tile, MilliFunds cost) {
                CandidateBundle b;
                b.bundle.unitId = ki;
                b.bundle.origin = tile;
                b.bundle.destination = tile;
                b.bundle.path = {tile};
                b.valuation.valid = true;
                b.actor.hpSteps = UNIT_HP_STEPS;
                b.actor.replacementCost = cost;
                auto tf = std::make_shared<ReplyTileFacts>();
                tf->target = tile;
                auto rf = std::make_shared<ReplyFacts>();
                rf->tile = tf;
                rf->actorRealHp = UNIT_HP_STEPS;
                b.replyFacts = rf;
                return b;
            };
            auto makeFireOpt = [](int ki, TilePoint origin, TilePoint dest, std::vector<TilePoint> path,
                                  MilliFunds cost, int dmgSteps, int counterSteps, double rawDmg, double rawCtr) {
                CandidateBundle b;
                b.bundle.unitId = ki;
                b.bundle.origin = origin;
                b.bundle.destination = dest;
                b.bundle.path = std::move(path);
                FireFacts fire;
                fire.targetUnitId = 2;
                fire.targetReplacementCost = MECH_COST;
                fire.targetHpSteps = UNIT_HP_STEPS;
                fire.damageSteps = dmgSteps;
                fire.counterSteps = counterSteps;
                fire.targetRealHp = static_cast<double>(UNIT_HP_STEPS);
                fire.isolated = OwnFireReport{rawDmg, rawCtr, 0, rawCtr > 0.0 ? 0 : -1};
                b.bundle.components.push_back(fireComponent(fire));
                b.valuation.valid = true;
                b.actor.hpSteps = UNIT_HP_STEPS;
                b.actor.replacementCost = cost;
                auto tf = std::make_shared<ReplyTileFacts>();
                tf->target = dest;
                auto rf = std::make_shared<ReplyFacts>();
                rf->tile = tf;
                rf->actorRealHp = UNIT_HP_STEPS;
                b.replyFacts = rf;
                return b;
            };

            const CandidateBundle mechWait = makeWaitOpt(0, MECH_ORIGIN, MECH_COST);
            const CandidateBundle mechFire = makeFireOpt(0, MECH_ORIGIN, MECH_DEST, {MECH_ORIGIN, MECH_DEST}, MECH_COST, 6, 5, 55.0, 50.0);
            const CandidateBundle artyWait = makeWaitOpt(1, ARTY_POS, ARTY_COST);
            const CandidateBundle artyFire = makeFireOpt(1, ARTY_POS, ARTY_POS, {ARTY_POS}, ARTY_COST, 7, 0, 70.0, -1.0);

            AssignmentInput input;
            input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            input.unitLinks = {{MECH_ID, MECH_ORIGIN}, {ARTY_ID, ARTY_POS}, {ENEMY_MECH_ID, ENEMY_POS}};
            input.actors = {
                {0, MECH_ID, {mechFire, mechWait}},
                {1, ARTY_ID, {artyFire, artyWait}},
            };

            TurnPlan plan;
            const auto aMech = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, MECH_ID, mechFire));
            const auto rMech = claimFor(plan, aMech, mechFire, std::nullopt);
            const auto aArty = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, ARTY_ID, artyFire));
            const auto rArty = claimFor(plan, aArty, artyFire, std::nullopt);
            // Seed greedy Mech -> Artillery ordering edge just like Day 10 plan 14.
            const bool edgeAdded = plan.addEdge(aMech, aArty, PlanEdgeKind::CombinedFire);
            const auto incOrder = plan.executionOrder().order;
            const std::vector<MasterActorSelection> selections{
                {MECH_ID, aMech, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {ARTY_ID, aArty, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            const auto built = buildMasterAssignmentProblem(input, {
                .sessionIdentity = 7,
                .selections = selections,
                .pIncumbentPlan = &plan,
                .incumbentExecutionOrder = incOrder,
            });
            expect(rMech == ReservationResult::Granted && rArty == ReservationResult::Granted &&
                       edgeAdded && built.valid() && built.problem.has_value(),
                   "attack order test: greedy Mech -> Artillery problem builds cleanly");

            BattlefieldKnowledge knowledge;
            PropertyStockField field;
            std::vector<PropertyFacts> props;
            const ReplyBoard board{.width = ORD_W, .height = ORD_H, .combat = localPtr};
            std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
            local.workLeft = &work;
            const std::vector<int> baselineChoices{0, 0};
            UnifiedTeamEvaluator eval(
                *built.problem, knowledge, field, props, local, board, 1, work,
                [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                },
                [](const ReplyPassEvaluation &) { return 0; });
            const auto defaultOrders = eval.buildDefaultFireOrders(baselineChoices);
            expect(!defaultOrders.empty() && defaultOrders.front() == CombatFireOrder{ARTY_ID, MECH_ID},
                   "attack order test: buildDefaultFireOrders puts zero-counter Artillery before Mech");
            const auto artyFirst = evaluateReplyPassPlan(
                *built.problem, baselineChoices, board, defaultOrders.front());
            const auto mechFirst = evaluateReplyPassPlan(
                *built.problem, baselineChoices, board, CombatFireOrder{MECH_ID, ARTY_ID});
            const auto artyPos = std::find(artyFirst.replay.ordering.order.begin(), artyFirst.replay.ordering.order.end(), aArty);
            const auto mechPos = std::find(artyFirst.replay.ordering.order.begin(), artyFirst.replay.ordering.order.end(), aMech);
            const auto findMechActor = [&](const ReplyPassEvaluation & ev) {
                return std::ranges::find_if(ev.actors, [&](const ReplyPassActor & a) {
                    return a.engineUnitId == MECH_ID;
                });
            };
            const auto mechInArtyFirst = findMechActor(artyFirst);
            const auto mechInMechFirst = findMechActor(mechFirst);
            expect(artyFirst.valued() && artyPos < mechPos &&
                       mechInArtyFirst != artyFirst.actors.end() &&
                       mechInArtyFirst->stepsAfterOwnActions == UNIT_HP_STEPS &&
                       mechInArtyFirst->ownShot.counterCapital == 0 &&
                       mechFirst.valued() &&
                       mechInMechFirst != mechFirst.actors.end() &&
                       mechInMechFirst->stepsAfterOwnActions < UNIT_HP_STEPS &&
                       mechInMechFirst->ownShot.counterCapital > 0,
                   "attack order test: firing Artillery before Mech replaces conflicting edge and avoids counterfire");
        }
    }
}
