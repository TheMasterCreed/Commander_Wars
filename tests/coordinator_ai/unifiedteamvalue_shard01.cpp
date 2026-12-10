#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O0,no-var-tracking,no-var-tracking-assignments")
#endif
#include "tests/coordinator_ai/unifiedteamvalue_common.h"
#include "tests/coordinator_ai/v422regressiontests.h"

namespace UnifiedTeamValueTests
{
    void runShard01(ExpectFn expect)
    {
        // 1. Pure 3-key Section 13 lexicographic ordering: HQ rank > Economic value > Geodesic progress.
        {
            UnifiedTeamScore safeEcon;
            safeEcon.valid = true;
            safeEcon.worstHqRank = {TerminalClass::Unresolved, 0, 0, 0};
            safeEcon.worstEconomicValue = 1'000'000;
            safeEcon.geodesicProgress = -10;

            UnifiedTeamScore lowerEconHigherGeo = safeEcon;
            lowerEconHigherGeo.worstEconomicValue = 999'999;
            lowerEconHigherGeo.geodesicProgress = 0;
            expect(safeEcon.strictlyBetterThan(lowerEconHigherGeo),
                   "unified score: 1 MilliFund of economic value strictly beats geodesic tie-breaking");
            expect(lowerEconHigherGeo.notBetterThan(safeEcon),
                   "unified score: exact Economic-first pruning identifies dominated lower-economic team");

            UnifiedTeamScore equalEconForward = safeEcon;
            equalEconForward.geodesicProgress = -5;
            expect(equalEconForward.strictlyBetterThan(safeEcon),
                   "unified score: geodesic path progress breaks exact economic ties without weights");

            UnifiedTeamScore hqLoss = safeEcon;
            hqLoss.worstHqRank = {TerminalClass::ForcedLoss, 0, 0, 0};
            hqLoss.worstEconomicValue = 100'000'000;
            expect(safeEcon.strictlyBetterThan(hqLoss),
                   "unified score: HQ survival strictly beats arbitrary economic gain");

            UnifiedTeamScore farHqApproachHigherEcon = safeEcon;
            farHqApproachHigherEcon.worstHqRank = {TerminalClass::Unresolved, -1, 0, 0};
            farHqApproachHigherEcon.worstEconomicValue = safeEcon.worstEconomicValue + 1;
            expect(farHqApproachHigherEcon.strictlyBetterThan(safeEcon),
                   "unified score: non-lethal far HQ approach never glues a unit to HQ over real economic gain");
        }

        // 2. Post-reply open stock drops when capper dies on E0 and preserves completion flag on F0.
        {
            PropertyStockField field = PropertyStockDiagnosticFixture::make(1, 2);
            const PlanRowAction stayAlive{.row = 0, .destination = {0, 0}, .captures = true, .stepsLost = 0, .destroyed = false};
            const PlanRowAction finishThenDie{.row = 0, .destination = {0, 0}, .captures = true, .stepsLost = 2, .destroyed = true};
            const PlanRowAction startThenDie{.row = 0, .destination = {0, 0}, .captures = false, .stepsLost = 2, .destroyed = true};
            const PlanRowAction startAlive{.row = 0, .destination = {0, 0}, .captures = false, .stepsLost = 0, .destroyed = false};
            expect(field.actionCompletesCapture(stayAlive),
                   "unified stock: ready capture completes ownership on F0");
            expect(field.actionCompletesCapture(finishThenDie),
                   "unified stock: ready capture still completes ownership on F0 even if capper dies on E0");
            expect(!field.actionCompletesCapture(startThenDie),
                   "unified stock: waiting without capturing does not complete ownership");
            const MilliFunds openAlive = field.diagnosticOpenOptimum(std::span<const PlanRowAction>(&startAlive, 1), nullptr);
            const MilliFunds openDead = field.diagnosticOpenOptimum(std::span<const PlanRowAction>(&startThenDie, 1), nullptr);
            expect(openAlive > openDead,
                   "unified stock: surviving capper retains strictly more future property stock than a killed capper");
        }

        // 3. Ready capture continuation over H=10.
        {
            const MasterCaptureConsequence readyCapture{
                .income = {1'000'000, 1'000'000},
                .ownerBefore = OwnerSign::Neutral,
                .ownerAfter = OwnerSign::Ours,
                .turnsUntilOwned = 0,
            };
            expect(openRefinementCaptureContinuation(readyCapture, 10) == 10'000'000,
                   "capture continuation: ready neutral capture over H=10 is +10M");
            const MasterCaptureConsequence enemyCapture{
                .income = {1'000'000, 1'000'000},
                .ownerBefore = OwnerSign::Enemy,
                .ownerAfter = OwnerSign::Ours,
                .turnsUntilOwned = 0,
            };
            expect(openRefinementCaptureContinuation(enemyCapture, 10) == 20'000'000,
                   "capture continuation: ready enemy capture over H=10 is +20M");
        }

        // 4. Neutral factory forward-spawn acceleration strictly rewards earlier factory capture.
        {
            PropertyStockField field = PropertyStockDiagnosticFixture::make(1, 2);
            ReplyStockContext ctx(field);
            expect(ctx.valid(), "factory spawn test: ReplyStockContext builds cleanly");
            std::vector<PropertyFacts> props(2);
            props[0].x = 0;
            props[0].y = 0;
            props[0].visible = true;
            props[0].capturable = true;
            props[0].ownerId = NO_OWNER;
            props[0].incomePerTurn = 1000;
            props[0].canProduce = true;
            props[0].productionList = QStringList{QStringLiteral("INFANTRY")};
            props[1].x = PropertyStockDiagnosticFixture::WIDTH - 1;
            props[1].y = 0;
            props[1].visible = true;
            props[1].capturable = true;
            props[1].ownerId = NO_OWNER;
            props[1].incomePerTurn = 1000;
            const ContinuationKey earlyKey{CanonicalPlanActionKey::fromAction(0, 0, 0, true)};
            const ContinuationKey lateKey{CanonicalPlanActionKey::fromAction(
                0, PropertyStockDiagnosticFixture::WIDTH - 1, 0, false)};
            const auto earlyTune = ctx.tune(earlyKey, UNIFIED_STOCK_TUNE_ROUNDS);
            const auto earlyFloor = ctx.floor(earlyKey, &earlyTune.floor);
            const auto lateFloor = ctx.floor(lateKey, &earlyTune.floor);
            expect(earlyFloor.status == ReplyStockStatus::Valid && lateFloor.status == ReplyStockStatus::Valid,
                   "factory spawn test: sequential floors evaluate cleanly");
            const MilliFunds earlySpawn = ctx.futureFactorySpawnGain(earlyKey, earlyFloor, props, 1);
            const MilliFunds lateSpawn = ctx.futureFactorySpawnGain(lateKey, lateFloor, props, 1);
            expect(earlySpawn >= lateSpawn,
                   "factory spawn test: completing neutral factory capture earlier never loses spawn acceleration");
            // Masking a defended future node excludes it from sequential floor credit and factory spawn gain.
            std::vector<std::uint8_t> blocked(ctx.nodeCount(), 0);
            if (ctx.nodeCount() > 1)
            {
                blocked[1] = 1;
                const auto maskedFloor = ctx.floor(earlyKey, &earlyTune.floor, blocked);
                expect(maskedFloor.status == ReplyStockStatus::Valid && maskedFloor.floor < earlyFloor.floor,
                       "deliverability mask: blocking a defended future property removes its unopposed stock credit");
                std::vector<PropertyFacts> blockedEnemyFactory = props;
                blockedEnemyFactory[0].canProduce = false;
                blockedEnemyFactory[1].canProduce = true;
                blockedEnemyFactory[1].productionList = QStringList{QStringLiteral("INFANTRY")};
                expect(ctx.futureFactorySpawnGain(lateKey, maskedFloor, blockedEnemyFactory, 1, blocked) == 0,
                       "deliverability mask: blocked uncaptured factory never awards phantom spawn gain");
            }
        }

        // 5. Enemy-side neutral masking ignores cities enemy finishes before we arrive, unless killer removes enemy.
        {
            constexpr std::int32_t CORRIDOR_WIDTH = 7;
            constexpr std::int32_t ENEMY_KNOWLEDGE = 10;
            PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                .width = CORRIDOR_WIDTH,
                .horizon = 10,
                .points = 4,
                .rate = 2,
                .movementPoints = 1,
                .rowX = 0,
                .carried = 0,
                .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                .columns = {
                    {.x = 1, .income = 1'000'000, .owner = OwnerSign::Neutral},
                    {.x = 3, .income = 1'000'000, .owner = OwnerSign::Neutral},
                    {.x = 6, .income = 1'000'000, .owner = OwnerSign::Neutral},
                },
            });
            PropertyStockDiagnosticFixture::addEnemyRow(field, ENEMY_KNOWLEDGE, CORRIDOR_WIDTH - 1);
            ReplyStockContext ctx(field);
            expect(ctx.valid(), "enemy neutral race test: ReplyStockContext builds cleanly");
            expect(!ctx.enemyClaimsNeutralBeforeUs(0),
                   "enemy neutral race test: friendly-side neutral stays active");
            expect(!ctx.enemyClaimsNeutralBeforeUs(1),
                   "enemy neutral race test: symmetric mid-map neutral stays active");
            expect(ctx.enemyClaimsNeutralBeforeUs(2),
                   "enemy neutral race test: enemy-side neutral claimed far ahead of us is masked");
            const std::array<std::int32_t, 1> killed{ENEMY_KNOWLEDGE};
            expect(!ctx.enemyClaimsNeutralBeforeUs(2, killed),
                   "enemy neutral race test: killing the enemy capper in F0 unmasks that neutral");
        }

        // 6. Pair pass budget reserves and 50v50 scaling constants stay consistent.
        {
            constexpr int LARGE_ARMY_ACTORS = 50;
            expect(UNIFIED_SEARCH_WORK_BUDGET > UNIFIED_PAIR_PASS_WORK_RESERVE,
                   "unified budget: work budget strictly exceeds pair-pass reserve");
            expect(UNIFIED_SEARCH_MAX_EVALS > UNIFIED_PAIR_PASS_EVAL_RESERVE,
                   "unified budget: eval budget strictly exceeds pair-pass reserve");
            expect(LARGE_ARMY_ACTORS * UNIFIED_EVALS_PER_ACTOR > UNIFIED_SEARCH_MAX_EVALS,
                   "unified 50v50 budget: actor-scaled eval budget grows for 50-unit armies");
        }

        // 6b. UnifiedProductionModel: AA counters uncovered B-Copter, Fighter risk deters Bomber, SAVE beats weak spend, Com Tower & Airport surplus.
        {
            constexpr int PROD_W = 10;
            constexpr int PROD_H = 3;
            MobilityCostGrid openGrid(PROD_W, PROD_H);
            for (int y = 0; y < PROD_H; ++y)
                for (int x = 0; x < PROD_W; ++x)
                    openGrid.setTileCost(x, y, 1);

            ProductionModelInput inp;
            inp.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            inp.width = PROD_W;
            inp.height = PROD_H;
            inp.horizonTurns = 10;
            inp.capturePointsToCapture = 20;
            inp.currentFunds = 8'000'000;
            inp.nextTurnIncome = 8'000'000;
            inp.friendlyDirectCapital = 0;
            inp.enemyDirectCapital = 9'000'000;
            inp.totalFriendlyCombatCapital = 20'000'000;
            inp.totalEnemyCombatCapital = 20'000'000;
            inp.grids.push_back(openGrid);

            // Enemy 0: uncovered B-Copter (9M) at (8, 1).
            ProductionEnemyUnit bCopter;
            bCopter.tile = {8, 1};
            bCopter.replacementCost = 9'000'000;
            bCopter.hp = 10.0;
            bCopter.movementPoints = 6;
            bCopter.minRange = 1;
            bCopter.maxRange = 1;
            bCopter.canMoveAndFire = true;
            inp.enemies.push_back(bCopter);

            // Template 0: Infantry (1M), Template 1: Tank (7M), Template 2: Anti-Air (8M), Template 3: B-Copter (9M).
            ProductionUnitTemplate inf;
            inf.unitId = QStringLiteral("INFANTRY");
            inf.cost = 1'000'000;
            inf.movementPoints = 3;
            inf.canCapture = true;
            inf.captureRate = 10;
            inf.hasWeapons = true;
            inf.gridId = 0;
            inf.baseDamageVsEnemy = {7.0};
            inf.returnDamageFromEnemy = {75.0};
            inf.enemyFirstStrikeVsMe = {75.0};
            inf.counterDamageWhenStruck = {7.0};

            ProductionUnitTemplate tank;
            tank.unitId = QStringLiteral("LIGHT_TANK");
            tank.cost = 7'000'000;
            tank.movementPoints = 6;
            tank.hasWeapons = true;
            tank.gridId = 0;
            tank.baseDamageVsEnemy = {6.0};
            tank.returnDamageFromEnemy = {55.0};
            tank.enemyFirstStrikeVsMe = {55.0};
            tank.counterDamageWhenStruck = {6.0};

            ProductionUnitTemplate aa;
            aa.unitId = QStringLiteral("FLAK");
            aa.cost = 8'000'000;
            aa.movementPoints = 6;
            aa.hasWeapons = true;
            aa.gridId = 0;
            aa.baseDamageVsEnemy = {120.0};
            aa.returnDamageFromEnemy = {25.0};
            aa.enemyFirstStrikeVsMe = {25.0};
            aa.counterDamageWhenStruck = {120.0};

            ProductionUnitTemplate air;
            air.unitId = QStringLiteral("K_HELI");
            air.cost = 9'000'000;
            air.movementPoints = 6;
            air.hasWeapons = true;
            air.gridId = 0;
            air.baseDamageVsEnemy = {65.0};
            air.returnDamageFromEnemy = {65.0};
            air.enemyFirstStrikeVsMe = {65.0};
            air.counterDamageWhenStruck = {65.0};

            inp.templates = {inf, tank, aa, air};

            UnifiedProductionSite ownFactory;
            ownFactory.tile = {1, 1};
            ownFactory.owner = OwnerSign::Ours;
            ownFactory.buildingId = QStringLiteral("FACTORY");
            ownFactory.buildableTemplateIndices = {0, 1, 2};
            inp.sites.push_back(ownFactory);

            UnifiedProductionSite neutralAirport;
            neutralAirport.tile = {3, 1};
            neutralAirport.owner = OwnerSign::Neutral;
            neutralAirport.buildingId = QStringLiteral("AIRPORT");
            neutralAirport.buildableTemplateIndices = {3};
            inp.sites.push_back(neutralAirport);

            ProductionCapturableProperty comTower;
            comTower.tile = {4, 1};
            comTower.income = 0;
            comTower.owner = OwnerSign::Neutral;
            comTower.offensiveBonus = 10;
            inp.properties.push_back(comTower);

            UnifiedProductionModel prodModel(inp);
            const std::array<TilePoint, 1> openSites{TilePoint{1, 1}};
            const ProductionPlan plan = prodModel.planBuilds(openSites, 8'000'000);
            expect(!plan.orders.empty() && plan.orders.front().unitId == QStringLiteral("FLAK"),
                   "unified production: Anti-Air beats Tank against uncovered enemy B-Copter");
            expect(prodModel.combatBonusCaptureValue({4, 1}, 2, 10) > 0 &&
                       prodModel.combatBonusCaptureValue({4, 1}, 2, 10) > prodModel.combatBonusCaptureValue({4, 1}, 5, 10),
                   "unified production: Com Tower capture value is positive and strictly decreases with delay");

            // SAVE check: with 6M today and 6M tomorrow (12M tomorrow) vs only 10M Heavy Tank counter, AI saves cash.
            ProductionModelInput saveInp = inp;
            saveInp.currentFunds = 6'000'000;
            saveInp.nextTurnIncome = 6'000'000;
            saveInp.properties.clear();
            saveInp.sites = {ownFactory};
            saveInp.sites[0].buildableTemplateIndices = {0, 2};
            // Infantry cannot hurt B-Copter profitably (negative trade); AA costs 8M (unaffordable today, affordable tomorrow).
            UnifiedProductionModel saveModel(saveInp);
            const ProductionPlan savePlan = saveModel.planBuilds(openSites, 6'000'000);
            expect(savePlan.orders.empty() && savePlan.choseSave && savePlan.saveOnlyValue > 0,
                   "unified production: chooses SAVE when today's affordable units have no positive trade and tomorrow unlocks AA");
        }

        // 7. Combat path distance routes armor around impassable obstacles instead of stalling on Manhattan ties.
        {
            constexpr int GRID_W = 5;
            constexpr int GRID_H = 3;
            MobilityCostGrid grid(GRID_W, GRID_H);
            for (int y = 0; y < GRID_H; ++y)
            {
                for (int x = 0; x < GRID_W; ++x)
                    grid.setTileCost(x, y, 1);
            }
            grid.setTileCost(2, 0, IMPASSABLE_COST);
            grid.setTileCost(2, 1, IMPASSABLE_COST);
            CombatTerrain terrain;
            terrain.width = GRID_W;
            terrain.height = GRID_H;
            terrain.grids.push_back(std::move(grid));
            CombatPawn armor;
            armor.present = true;
            armor.enemy = false;
            armor.capper = false;
            armor.tile = {1, 0};
            armor.grid = 0;
            CombatPawn indirect;
            indirect.present = true;
            indirect.enemy = false;
            indirect.capper = false;
            indirect.tile = {1, 0};
            indirect.grid = -1;
            indirect.travelGrid = 0;
            CombatPawn foe;
            foe.present = true;
            foe.enemy = true;
            foe.capper = false;
            foe.tile = {3, 0};
            foe.grid = 0;
            terrain.units.push_back(armor);
            terrain.units.push_back(indirect);
            terrain.units.push_back(foe);
            TurnPlan emptyPlan;
            AssignmentInput emptyInput;
            emptyInput.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"),
                                    QStringLiteral("ACTION_CAPTURE")};
            auto built = buildMasterAssignmentProblem(emptyInput, {
                .sessionIdentity = 1, .pIncumbentPlan = &emptyPlan,
            });
            expect(built.valid() && built.problem.has_value(),
                   "combat path distance: empty assignment problem builds cleanly");
            if (built.valid() && built.problem.has_value())
            {
                BattlefieldKnowledge emptyKnowledge;
                PropertyStockField emptyField;
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                const ReplyBoard board{.width = GRID_W, .height = GRID_H};
                const auto dummyHq = [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                };
                const auto dummySlots = [](const ReplyPassEvaluation &) { return 0; };
                UnifiedTeamEvaluator evaluator(
                    *built.problem, emptyKnowledge, emptyField, {}, terrain, board, 1, work, dummyHq, dummySlots);
                const int behindWall = evaluator.enemyPathDistance(0, {1, 0});
                const int towardGap = evaluator.enemyPathDistance(0, {1, 2});
                const int throughGap = evaluator.enemyPathDistance(0, {2, 2});
                expect(towardGap < behindWall && throughGap < towardGap,
                       "combat path distance: stepping toward and through obstacle gap beats stalling behind wall");
                const int indBehind = evaluator.enemyPathDistance(1, {1, 0});
                const int indThrough = evaluator.enemyPathDistance(1, {2, 2});
                expect(indThrough < indBehind,
                       "combat path distance: indirect units with travelGrid and grid=-1 route around obstacle walls");
            }
        }

        // 8. Partial capture by a changed row claims its target node ahead of a stale reference witness.
        {
            constexpr std::int32_t CORRIDOR_WIDTH = 3;
            constexpr std::int32_t HORIZON = 10;
            constexpr std::int32_t CAP_POINTS = 4;
            constexpr std::int32_t CAP_RATE = 2;
            PropertyStockField field = PropertyStockDiagnosticFixture::line(PropertyStockDiagnosticFixture::LineSpec{
                .width = CORRIDOR_WIDTH,
                .horizon = HORIZON,
                .points = CAP_POINTS,
                .rate = CAP_RATE,
                .movementPoints = 1,
                .rowX = 1,
                .carried = 0,
                .wallX = PropertyStockDiagnosticFixture::NO_WALL,
                .columns = {
                    {.x = 0, .income = UNIFIED_NEUTRAL_PROPERTY_INCOME, .owner = OwnerSign::Neutral},
                },
            });
            PropertyStockDiagnosticFixture::addFriendlyRow(field, 1, 0);
            ReplyStockContext ctx(field);
            expect(ctx.valid(), "partial capture floor test: ReplyStockContext builds cleanly");
            const ContinuationKey waitKey{
                CanonicalPlanActionKey::fromAction(0, 1, 0, false),
                CanonicalPlanActionKey::fromAction(1, 0, 0, false),
            };
            const auto tuned = ctx.tune(waitKey, UNIFIED_STOCK_TUNE_ROUNDS);
            const ContinuationKey partialCapKey{
                CanonicalPlanActionKey::fromAction(0, 0, 0, true),
                CanonicalPlanActionKey::fromAction(1, 0, 0, false),
            };
            const auto waitFloor = ctx.floor(waitKey, &tuned.floor, {}, true);
            const auto partialFloor = ctx.floor(partialCapKey, &tuned.floor, {}, true);
            expect(waitFloor.status == ReplyStockStatus::Valid &&
                       partialFloor.status == ReplyStockStatus::Valid &&
                       partialFloor.floor > waitFloor.floor,
                   "partial capture floor test: starting capture strictly beats stale reference wait floor");
        }

        // 9. E0 vacate-for-enemy retaliation prices an enemy Tank stepping onto a vacated Artillery tile.
        {
            constexpr int MAP_W = 6;
            constexpr int MAP_H = 3;
            constexpr MilliFunds TANK_COST = 7'000'000;
            constexpr MilliFunds ARTY_COST = 6'000'000;
            constexpr double TANK_VS_TANK_DMG = 55.0;
            constexpr int TANK_MOVE = 6;
            constexpr int ARTY_MOVE = 5;
            constexpr std::int32_t FRIENDLY_UNIT_ID = 100;
            constexpr std::int32_t ENEMY_ARTY_ID = 200;
            constexpr std::int32_t ENEMY_TANK_ID = 201;

            // Corridor along y=1 with a single pocket at (3,0) so only vacating (3,1) lets Tank reach (2,1).
            MobilityCostGrid plainGrid(MAP_W, MAP_H);
            for (int x = 0; x < MAP_W; ++x)
            {
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    plainGrid.setCost(x, 1, dir, 1);
            }
            for (const EntryDirection dir : ENTRY_DIRECTIONS)
                plainGrid.setCost(3, 0, dir, 1);

            CombatTerrain terrain;
            terrain.width = MAP_W;
            terrain.height = MAP_H;
            terrain.grids.push_back(plainGrid);
            CombatPawn pFriendly;
            pFriendly.present = true;
            pFriendly.enemy = false;
            pFriendly.tile = {1, 1};
            pFriendly.movement = TANK_MOVE;
            pFriendly.grid = 0;
            pFriendly.realHp = static_cast<double>(UNIT_HP_STEPS);
            pFriendly.replacementCost = TANK_COST;
            CombatPawn pEnemyArty;
            pEnemyArty.present = true;
            pEnemyArty.enemy = true;
            pEnemyArty.tile = {3, 1};
            pEnemyArty.movement = ARTY_MOVE;
            pEnemyArty.grid = 0;
            pEnemyArty.realHp = static_cast<double>(UNIT_HP_STEPS);
            pEnemyArty.replacementCost = ARTY_COST;
            CombatPawn pEnemyTank;
            pEnemyTank.present = true;
            pEnemyTank.enemy = true;
            pEnemyTank.tile = {4, 1};
            pEnemyTank.movement = TANK_MOVE;
            pEnemyTank.grid = 0;
            pEnemyTank.realHp = static_cast<double>(UNIT_HP_STEPS);
            pEnemyTank.replacementCost = TANK_COST;
            terrain.units = {pFriendly, pEnemyArty, pEnemyTank};
            terrain.weapon = [](int attKi, int defKi, int range) -> double {
                if (range == 1 && ((attKi == 0 && defKi == 2) || (attKi == 2 && defKi == 0)))
                    return TANK_VS_TANK_DMG;
                return 0.0;
            };

            const auto makeWaitBundle = [&](TilePoint dest) {
                CandidateBundle b;
                b.bundle.unitId = 0;
                b.bundle.origin = {1, 1};
                b.bundle.destination = dest;
                b.bundle.path = (dest == TilePoint{1, 1})
                    ? std::vector<TilePoint>{{1, 1}}
                    : std::vector<TilePoint>{{1, 1}, dest};
                b.valuation.valid = true;
                b.actor.hpSteps = UNIT_HP_STEPS;
                b.actor.replacementCost = TANK_COST;
                auto tile = std::make_shared<ReplyTileFacts>();
                tile->target = dest;
                auto facts = std::make_shared<ReplyFacts>();
                facts->tile = tile;
                facts->actorRealHp = UNIT_HP_STEPS;
                b.replyFacts = facts;
                return b;
            };

            AssignmentInput input;
            input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            input.unitLinks = {{FRIENDLY_UNIT_ID, {1, 1}}, {ENEMY_ARTY_ID, {3, 1}}, {ENEMY_TANK_ID, {4, 1}}};
            input.actors = {{0, FRIENDLY_UNIT_ID, {makeWaitBundle({1, 1}), makeWaitBundle({2, 1})}}};

            TurnPlan plan;
            const auto actIdx = plan.addAction(
                plannedActionFrom(input.actionIds, input.unitLinks, FRIENDLY_UNIT_ID, input.actors[0].candidates[0]));
            const auto claimed = claimFor(plan, actIdx, input.actors[0].candidates[0], std::nullopt);
            const auto order = plan.executionOrder().order;
            const std::vector<MasterActorSelection> selections{
                {FRIENDLY_UNIT_ID, actIdx, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            auto built = buildMasterAssignmentProblem(input, {
                .sessionIdentity = 1,
                .selections = selections,
                .pIncumbentPlan = &plan,
                .incumbentExecutionOrder = order,
            });
            expect(claimed == ReservationResult::Granted && built.valid() && built.problem.has_value(),
                   "vacate retaliation test: problem builds cleanly");
            if (built.valid() && built.problem.has_value())
            {
                BattlefieldKnowledge emptyKnowledge;
                PropertyStockField emptyField;
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                const ReplyBoard board{.width = MAP_W, .height = MAP_H};
                const auto dummyHq = [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                };
                const auto dummySlots = [](const ReplyPassEvaluation &) { return 0; };
                UnifiedTeamEvaluator evaluator(
                    *built.problem, emptyKnowledge, emptyField, {}, terrain, board, 1, work, dummyHq, dummySlots);
                const std::array<int, 1> safeChoice{0};
                const std::array<int, 1> baitChoice{1};
                const auto safeEval = evaluateReplyPassPlan(*built.problem, safeChoice, board);
                const auto baitEval = evaluateReplyPassPlan(*built.problem, baitChoice, board);
                const MilliFunds safeLoss = evaluator.testVacateRetaliationLoss(safeEval);
                const MilliFunds baitLoss = evaluator.testVacateRetaliationLoss(baitEval);
                expect(safeEval.valued() && baitEval.valued() && safeLoss == 0 && baitLoss > 0,
                       "vacate retaliation test: stepping adjacent to vacatable Artillery prices Tank follow-up strike");
            }
        }

        // 10. Blocking an enemy production site with a surviving unit credits exact enemySiteBlockDenial.
        {
            constexpr int MAP_W = 4;
            constexpr int MAP_H = 2;
            constexpr MilliFunds TANK_COST = 7'000'000;
            constexpr MilliFunds BLOCK_DENIAL = 1'400'000;
            constexpr std::int32_t UNIT_ID = 300;
            constexpr TilePoint ENEMY_FACTORY{2, 0};

            ProductionModelInput prodIn;
            prodIn.planWorkBudget = Coordinator::UNIFIED_SEARCH_WORK_PER_ACTOR;
            prodIn.width = MAP_W;
            prodIn.height = MAP_H;
            prodIn.horizonTurns = 10;
            prodIn.enemySiteBlockValue.emplace(std::pair{ENEMY_FACTORY.x, ENEMY_FACTORY.y}, BLOCK_DENIAL);
            UnifiedProductionModel prodModel(prodIn);

            PropertyFacts ef;
            ef.visible = true;
            ef.canProduce = true;
            ef.capturable = true;
            ef.x = ENEMY_FACTORY.x;
            ef.y = ENEMY_FACTORY.y;
            ef.ownerId = 1;
            const std::array<PropertyFacts, 1> props{ef};

            CombatTerrain terrain;
            terrain.width = MAP_W;
            terrain.height = MAP_H;
            MobilityCostGrid mapGrid(MAP_W, MAP_H);
            for (int y = 0; y < MAP_H; ++y)
                for (int x = 0; x < MAP_W; ++x)
                    mapGrid.setTileCost(x, y, 1);
            terrain.grids.push_back(std::move(mapGrid));
            CombatPawn pawn;
            pawn.present = true;
            pawn.enemy = false;
            pawn.travelGrid = 0;
            pawn.tile = {1, 0};
            pawn.movement = 6;
            pawn.realHp = static_cast<double>(UNIT_HP_STEPS);
            pawn.replacementCost = TANK_COST;
            terrain.units = {pawn};

            const auto makeWait = [&](TilePoint dest) {
                CandidateBundle b;
                b.bundle.unitId = 0;
                b.bundle.origin = {1, 0};
                b.bundle.destination = dest;
                b.bundle.path = (dest == TilePoint{1, 0})
                    ? std::vector<TilePoint>{{1, 0}}
                    : std::vector<TilePoint>{{1, 0}, dest};
                b.valuation.valid = true;
                b.actor.hpSteps = UNIT_HP_STEPS;
                b.actor.replacementCost = TANK_COST;
                auto tile = std::make_shared<ReplyTileFacts>();
                tile->target = dest;
                auto facts = std::make_shared<ReplyFacts>();
                facts->tile = tile;
                facts->actorRealHp = UNIT_HP_STEPS;
                b.replyFacts = facts;
                return b;
            };

            AssignmentInput input;
            input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            input.unitLinks = {{UNIT_ID, {1, 0}}};
            input.actors = {{0, UNIT_ID, {makeWait({1, 0}), makeWait(ENEMY_FACTORY)}}};

            TurnPlan plan;
            const auto actIdx = plan.addAction(
                plannedActionFrom(input.actionIds, input.unitLinks, UNIT_ID, input.actors[0].candidates[0]));
            const auto claimed = claimFor(plan, actIdx, input.actors[0].candidates[0], std::nullopt);
            const auto order = plan.executionOrder().order;
            const std::vector<MasterActorSelection> selections{
                {UNIT_ID, actIdx, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            auto built = buildMasterAssignmentProblem(input, {
                .sessionIdentity = 2,
                .selections = selections,
                .pIncumbentPlan = &plan,
                .incumbentExecutionOrder = order,
            });
            expect(claimed == ReservationResult::Granted && built.valid() && built.problem.has_value(),
                   "enemy factory block test: problem builds cleanly");
            if (built.valid() && built.problem.has_value())
            {
                BattlefieldKnowledge emptyKnowledge;
                PropertyStockField emptyField;
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                const ReplyBoard board{.width = MAP_W, .height = MAP_H};
                const auto dummyHq = [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                };
                const auto dummySlots = [](const ReplyPassEvaluation &) { return 0; };
                UnifiedTeamEvaluator evaluator(
                    *built.problem, emptyKnowledge, emptyField, props, terrain, board, 1, work, dummyHq, dummySlots,
                    &prodModel);
                const std::array<int, 1> stayChoice{0};
                const std::array<int, 1> blockChoice{1};
                const auto stayEval = evaluateReplyPassPlan(*built.problem, stayChoice, board);
                const auto blockEval = evaluateReplyPassPlan(*built.problem, blockChoice, board);
                const MilliFunds stayVal = evaluator.testProductionOpenSiteValue(stayEval);
                const MilliFunds blockVal = evaluator.testProductionOpenSiteValue(blockEval);
                expect(stayEval.valued() && blockEval.valued() && stayVal == 0 && blockVal == BLOCK_DENIAL,
                       "enemy factory block test: surviving on enemy factory credits exact enemySiteBlockDenial");
            }
        }

        // 11. E0 kill-through prices breaking a fragile 3-HP Infantry screen to hit an Artillery behind it.
        {
            constexpr int MAP_W = 6;
            constexpr int MAP_H = 3;
            constexpr MilliFunds ARTY_COST = 6'000'000;
            constexpr MilliFunds INF_COST = 1'000'000;
            constexpr MilliFunds TANK_COST = 7'000'000;
            constexpr double TANK_VS_INF_DMG = 75.0;
            constexpr double TANK_VS_ARTY_DMG = 70.0;
            constexpr double FRAGILE_HP = 3.0;
            constexpr int TANK_MOVE = 6;

            // Narrow y=1 corridor: Artillery at (1,1), 3-HP Infantry screen at (2,1), Enemy Tank 1 at (3,1), Enemy Tank 2 at (4,1).
            MobilityCostGrid corridor(MAP_W, MAP_H);
            for (int x = 0; x < MAP_W; ++x)
            {
                for (const EntryDirection dir : ENTRY_DIRECTIONS)
                    corridor.setCost(x, 1, dir, 1);
            }

            CombatTerrain terrain;
            terrain.width = MAP_W;
            terrain.height = MAP_H;
            terrain.grids.push_back(corridor);

            CombatPawn pArty;
            pArty.present = true;
            pArty.enemy = false;
            pArty.tile = {1, 1};
            pArty.movement = 0;
            pArty.grid = 0;
            pArty.realHp = static_cast<double>(UNIT_HP_STEPS);
            pArty.replacementCost = ARTY_COST;

            CombatPawn pScreen;
            pScreen.present = true;
            pScreen.enemy = false;
            pScreen.tile = {2, 1};
            pScreen.movement = 3;
            pScreen.grid = 0;
            pScreen.realHp = FRAGILE_HP;
            pScreen.replacementCost = INF_COST;

            CombatPawn pEnemy1;
            pEnemy1.present = true;
            pEnemy1.enemy = true;
            pEnemy1.tile = {3, 1};
            pEnemy1.movement = TANK_MOVE;
            pEnemy1.grid = 0;
            pEnemy1.realHp = static_cast<double>(UNIT_HP_STEPS);
            pEnemy1.replacementCost = TANK_COST;

            CombatPawn pEnemy2 = pEnemy1;
            pEnemy2.tile = {4, 1};

            terrain.units = {pArty, pScreen, pEnemy1, pEnemy2};
            terrain.weapon = [](int attKi, int defKi, int range) -> double {
                if (range == 1 && (attKi == 2 || attKi == 3))
                {
                    if (defKi == 1) return TANK_VS_INF_DMG;
                    if (defKi == 0) return TANK_VS_ARTY_DMG;
                }
                return 0.0;
            };

            const auto makeWait = [](int ki, TilePoint pos, double hp, MilliFunds cost) {
                CandidateBundle b;
                b.bundle.unitId = ki;
                b.bundle.origin = pos;
                b.bundle.destination = pos;
                b.bundle.path = {pos};
                b.valuation.valid = true;
                b.actor.hpSteps = ceilHpSteps(hp);
                b.actor.replacementCost = cost;
                auto tile = std::make_shared<ReplyTileFacts>();
                tile->target = pos;
                auto facts = std::make_shared<ReplyFacts>();
                facts->tile = tile;
                facts->actorRealHp = hp;
                b.replyFacts = facts;
                return b;
            };

            AssignmentInput input;
            input.actionIds = {QStringLiteral("ACTION_WAIT"), QStringLiteral("ACTION_FIRE"), QStringLiteral("ACTION_CAPTURE")};
            input.unitLinks = {{400, {1, 1}}, {401, {2, 1}}, {402, {3, 1}}, {403, {4, 1}}};
            input.actors = {
                {0, 400, {makeWait(0, {1, 1}, static_cast<double>(UNIT_HP_STEPS), ARTY_COST)}},
                {1, 401, {makeWait(1, {2, 1}, FRAGILE_HP, INF_COST)}},
            };

            TurnPlan plan;
            const auto a0 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, 400, input.actors[0].candidates[0]));
            const auto a1 = plan.addAction(plannedActionFrom(input.actionIds, input.unitLinks, 401, input.actors[1].candidates[0]));
            const auto c0 = claimFor(plan, a0, input.actors[0].candidates[0], std::nullopt);
            const auto c1 = claimFor(plan, a1, input.actors[1].candidates[0], std::nullopt);
            const auto order = plan.executionOrder().order;
            const std::vector<MasterActorSelection> selections{
                {400, a0, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
                {401, a1, 0, MasterActorRole::Mutable, NO_STOCK_ROW},
            };
            auto built = buildMasterAssignmentProblem(input, {
                .sessionIdentity = 3,
                .selections = selections,
                .pIncumbentPlan = &plan,
                .incumbentExecutionOrder = order,
            });
            expect(c0 == ReservationResult::Granted && c1 == ReservationResult::Granted &&
                       built.valid() && built.problem.has_value(),
                   "kill-through screen test: problem builds cleanly");
            if (built.valid() && built.problem.has_value())
            {
                BattlefieldKnowledge emptyKnowledge;
                PropertyStockField emptyField;
                std::int64_t work = UNIFIED_SEARCH_WORK_BUDGET;
                const ReplyBoard board{.width = MAP_W, .height = MAP_H};
                const auto dummyHq = [](const ReplyPassEvaluation &) {
                    return std::optional<std::tuple<TerminalClass, int, int, MilliFunds>>{
                        {TerminalClass::Unresolved, 0, 0, 0}};
                };
                const auto dummySlots = [](const ReplyPassEvaluation &) { return 0; };
                UnifiedTeamEvaluator evaluator(
                    *built.problem, emptyKnowledge, emptyField, {}, terrain, board, 1, work, dummyHq, dummySlots);
                const std::array<int, 2> holdChoice{0, 0};
                const auto eval = evaluateReplyPassPlan(*built.problem, holdChoice, board);
                const MilliFunds loss = evaluator.testVacateRetaliationLoss(eval);
                // Killing 3-HP Infantry (0.3M) + hitting Artillery for 70% (4.2M) = 4.5M loss!
                expect(eval.valued() && loss >= 4'000'000,
                       "kill-through screen test: 3-HP Infantry screen prices Enemy 1 kill + Enemy 2 strike on Artillery");
            }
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
        V422RegressionTests::run(expect);
    }
}
